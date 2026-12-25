/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle/hle.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

// High-level graphics (N64_ACCURACY=hle): a graphics task's display list run here instead of by its
// microcode, for the Fast3D family (Fast3D, F3DEX, F3DEX2), with the triangles and other commands
// it makes drawn by the RDP as usual. Microcodes it doesn't know run on the RSP. S2DEX and S2DEX2 are
// the 2D microcodes (F3DEX's and F3DEX2's command numbers for what they share). The modules in hle/
// run the others (hle/hle.h).

// A FIFO microcode's commands go through its output buffer in RDRAM, the RDP's registers pointing
// at them, where programs can see them (DPC_CURRENT, the buffer); a list longer than the buffer goes
// round it, the RDP taking each fill. A frozen RDP takes none, so the microcode waits before writing
// over a fill (one game's intro): the commands sent before that.
static size_t fifoSend(struct N64* n, struct Hle* h, const uint64_t* list, size_t count, bool canStall) {
	size_t const capacity = (h->fifoEnd - h->fifoStart) / 8;
	for (size_t done = 0; done < count;) {
		if (canStall && (n->dp.status & 2) && n->dp.current < n->dp.end) {
			h->stalled = true;
			return done;
		}
		size_t end = done;
		while (end < count && end - done + hleCommandWords(list[end]) <= capacity) {
			end += hleCommandWords(list[end]);
		}
		if (end == done) {
			break;
		}
		end = end > count ? count : end;
		n64RdramWrite(n, h->fifoStart, (uint32_t) (end - done) * 8);
		for (size_t i = done; i < end; ++i) {
			uint8_t* p = &n->rdram[h->fifoStart + (i - done) * 8];
			for (int b = 0; b < 8; ++b) {
				p[b] = (uint8_t) (list[i] >> (56 - 8 * b));
			}
		}
		n->dp.status &= ~1u;
		n->dp.start = n->dp.current = h->fifoStart;
		n->dp.end = h->fifoStart + (uint32_t) (end - done) * 8;
		rdpRun(n);
		done = end;
	}
	return count;
}

// A FIFO microcode's buffer and the RDP's registers as a flush of count words leaves them, its
// commands taken (hleThreadFeed runs them).
static void fifoFill(struct N64* n, struct Hle* h, const uint64_t* list, size_t count) {
	size_t const capacity = (h->fifoEnd - h->fifoStart) / 8;
	for (size_t done = 0; done < count;) {
		size_t end = done;
		while (end < count && end - done + hleCommandWords(list[end]) <= capacity) {
			end += hleCommandWords(list[end]);
		}
		if (end == done) {
			break;
		}
		end = end > count ? count : end;
		n64RdramWrite(n, h->fifoStart, (uint32_t) (end - done) * 8);
		for (size_t i = done; i < end; ++i) {
			uint8_t* p = &n->rdram[h->fifoStart + (i - done) * 8];
			for (int b = 0; b < 8; ++b) {
				p[b] = (uint8_t) (list[i] >> (56 - 8 * b));
			}
		}
		n->dp.status &= ~1u;
		n->dp.start = h->fifoStart;
		n->dp.current = n->dp.end = h->fifoStart + (uint32_t) (end - done) * 8;
		done = end;
	}
}

// The commands of the flushes made on the RSP's thread, from flush *flush and word *fed to about
// upTo (whole commands), on the main thread as the task goes on; the last flush's are drawn knowing
// the task's end.
void hleThreadFeed(struct N64* n, const uint64_t* words, const size_t* flushes, size_t flushCount, size_t* flush, size_t* fed, size_t upTo, uint64_t end) {
	struct Hle* h = n->hle;
	while (*flush < flushCount && *fed < upTo) {
		size_t const from = *flush ? flushes[*flush - 1] : 0, to = flushes[*flush];
		if (*fed == from && h->fifoEnd > h->fifoStart && to > from) {
			fifoFill(n, h, words + from, to - from);
		}
		size_t stop = *fed;
		while (stop < to && stop < upTo) {
			stop += hleCommandWords(words[stop]);
		}
		stop = stop > to ? to : stop;
		n->sp.hleDoneAt = *flush + 1 == flushCount ? end : 0;
		rdpCommands(n, words + *fed, stop - *fed);
		*fed = stop;
		if (stop == to) {
			++*flush;
		}
	}
}

static void flush(struct N64* n, struct Hle* h, bool canStall) {
	// A FIFO microcode waiting on a frozen RDP keeps waiting, its list as it is.
	if (!h->dry && canStall && h->fifoEnd > h->fifoStart && h->count && (n->dp.status & 2) && n->dp.current < n->dp.end) {
		h->stalled = true;
		return;
	}
	// Whole commands only: a full list may end inside one, which waits for the next flush.
	size_t total = h->count, whole = 0, sent;
	while (whole < total && whole + hleCommandWords(h->list[whole]) <= total) {
		whole += hleCommandWords(h->list[whole]);
	}
	h->count = sent = whole;
	h->stalled = false;
	if (!h->dry && rspThreadQueue(n, h->list, h->count)) {
		// On the RSP's thread: sent at the task's end (hleThreadWords).
	} else if (!h->dry && h->fifoEnd > h->fifoStart && h->count) {
		sent = fifoSend(n, h, h->list, h->count, canStall);
	} else if (!h->dry) {
		rdpCommands(n, h->list, h->count);
	} else {
		for (size_t i = 0; i < h->count;) {
			int op = (h->list[i] >> 56) & 0x3F;
			++n->checkCounts[1][op];
			if (n->checkLen[1] < 4096) {
				n->checkSeq[1][n->checkLen[1]++] = h->list[i];
			}
			i += hleCommandWords(h->list[i]);
		}
	}
	memmove(h->list, h->list + sent, (total - sent) * sizeof(h->list[0]));
	h->count = total - sent;
}

// A display list command's cost by its kind.
static void chargeCommand(struct N64* n, struct Hle* h, int op) {
	if (!hleCosted(n, h)) {
		return;
	}
	bool const two = h->family == FAMILY_F3DEX2;
	if (two ? op >= 0x05 && op <= 0x07 : op == 0xBF || (h->family == FAMILY_F3DEX && (op == 0xB1 || op == 0xB5))) {
		return;
	}
	hleCharge(n, h, op >= 0xE4 ? COST_RDP : op == (two ? 0xDA : 0x01) ? COST_MATRIX : COST_COMMAND, 1);
}

// ---- Matrices (row vectors: v' = v M)

static void multiply(float* out, const float* a, const float* b) {
	float r[16];
	for (int i = 0; i < 4; ++i) {
		for (int j = 0; j < 4; ++j) {
			r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
		}
	}
	memcpy(out, r, sizeof(r));
}

// An s15.16 matrix: the integer halves, then the fractions.
static void readMatrix(struct N64* n, uint32_t a, float* m) {
	for (int i = 0; i < 16; ++i) {
		int16_t whole = hleRd16(n, a + i * 2);
		uint16_t frac = (uint16_t) hleRd16(n, a + 32 + i * 2);
		m[i] = (float) ((int32_t) ((uint32_t) (uint16_t) whole << 16 | frac)) / 65536.0f;
	}
}

static void updateMvp(struct Hle* h) {
	multiply(h->mvp, h->modelview[h->depth], h->projection);
}

static void matrix(struct N64* n, struct Hle* h, uint32_t a, bool projection, bool load, bool push) {
	float m[16];
	readMatrix(n, hleAddress(h, a), m);
	if (projection) {
		if (load) {
			memcpy(h->projection, m, sizeof(m));
		} else {
			multiply(h->projection, m, h->projection);
		}
	} else {
		if (push && h->depth < MATRICES - 1) {
			memcpy(h->modelview[h->depth + 1], h->modelview[h->depth], sizeof(m));
			++h->depth;
		}
		if (load) {
			memcpy(h->modelview[h->depth], m, sizeof(m));
		} else {
			multiply(h->modelview[h->depth], m, h->modelview[h->depth]);
		}
	}
	updateMvp(h);
}

static void popMatrix(struct Hle* h, int count) {
	h->depth = count > h->depth ? 0 : h->depth - count;
	updateMvp(h);
}

// ---- Vertices

// c / 255.0f for each byte c, worked out by the compiler so each is the correctly rounded quotient of a
// real division, without dividing for every vertex's colour.
#define UNIT255_1(c) (float) (c) / 255.0f
#define UNIT255_4(c) UNIT255_1(c), UNIT255_1((c) + 1), UNIT255_1((c) + 2), UNIT255_1((c) + 3)
#define UNIT255_16(c) UNIT255_4(c), UNIT255_4((c) + 4), UNIT255_4((c) + 8), UNIT255_4((c) + 12)
#define UNIT255_64(c) UNIT255_16(c), UNIT255_16((c) + 16), UNIT255_16((c) + 32), UNIT255_16((c) + 48)
const float hleUnit255[256] = { UNIT255_64(0), UNIT255_64(64), UNIT255_64(128), UNIT255_64(192) };
#undef UNIT255_64
#undef UNIT255_16
#undef UNIT255_4
#undef UNIT255_1

// Lighting in model space, as the microcodes light: the lights' and lookat's directions through
// the modelview's transpose, against the normal as it is.
static inline void lightDirs(const struct Hle* h, float dirs[][3]) {
	if (!(h->geometry & (GEOM_LIGHTING | GEOM_TEXTURE_GEN))) {
		return;
	}
	const float* mv = h->modelview[h->depth];
	for (int l = 0; l < h->lights + 2; ++l) {
		const float* d = l < h->lights ? h->lightDir[l] : h->lookat[l - h->lights];
		for (int k = 0; k < 3; ++k) {
			dirs[l][k] = mv[k * 4] * d[0] + mv[k * 4 + 1] * d[1] + mv[k * 4 + 2] * d[2];
		}
		hleNormalize(dirs[l]);
	}
}

// The combined matrix as the position's transform takes it.
struct Mvp {
#if defined(__ARM_NEON)
	float32x4_t m0, m4, m8, m12;
#else
	const float* m;
#endif
};

static inline struct Mvp mvpOf(const struct Hle* h) {
#if defined(__ARM_NEON)
	return (struct Mvp) { vld1q_f32(h->mvp), vld1q_f32(h->mvp + 4), vld1q_f32(h->mvp + 8), vld1q_f32(h->mvp + 12) };
#else
	return (struct Mvp) { h->mvp };
#endif
}

// A vertex's position (x, y and z halfwords at a) through the combined matrix.
static inline void position(struct N64* n, struct Mvp mvp, uint32_t a, struct Vertex* v) {
#if defined(__ARM_NEON)
	// All of the matrix's columns at once, computing ((x * m[0] + y * m[4]) + z * m[8]) + m[12] in each
	// lane. Each step rounds the way the scalar sum does, with no fused multiply-adds (-ffp-contract=off).
	float32x4_t xyz;
	if (!(a & 1) && a <= RDRAM_SIZE - 8) {
		// x, y and z are big-endian in the vertex's first eight bytes, read the way rd16 reads them.
		xyz = vcvtq_f32_s32(vmovl_s16(vreinterpret_s16_u8(vrev16_u8(vld1_u8(&n->rdram[a])))));
	} else {
		const float w3[4] = { hleRd16(n, a), hleRd16(n, a + 2), hleRd16(n, a + 4), 0 };
		xyz = vld1q_f32(w3);
	}
	float32x4_t p = vmulq_laneq_f32(mvp.m0, xyz, 0);
	p = vaddq_f32(p, vmulq_laneq_f32(mvp.m4, xyz, 1));
	p = vaddq_f32(p, vmulq_laneq_f32(mvp.m8, xyz, 2));
	vst1q_f32(&v->x, vaddq_f32(p, mvp.m12));
#else
	float x = hleRd16(n, a), y = hleRd16(n, a + 2), z = hleRd16(n, a + 4);
	const float* m = mvp.m;
	v->x = x * m[0] + y * m[4] + z * m[8] + m[12];
	v->y = x * m[1] + y * m[5] + z * m[9] + m[13];
	v->z = x * m[2] + y * m[6] + z * m[10] + m[14];
	v->w = x * m[3] + y * m[7] + z * m[11] + m[15];
#endif
}

// Whether a vertex's texture coordinates are generated: the microcodes generate them in their lighting
// code, so G_TEXTURE_GEN does nothing with lighting off (a fighting game's title logo, unlit strips
// drawn with it left on from the shiny metal behind, kept its own coordinates). F3DFLX's makes alpha.
static inline bool generated(const struct Hle* h) {
	return (h->geometry & GEOM_TEXTURE_GEN) && (h->geometry & GEOM_LIGHTING) && !h->flx;
}

// A vertex's colour from the four bytes at ca (or its normal, lit), and texture coordinates generated
// (hleTexGen) or F3DFLX's alpha (hleFlxAlpha).
static inline void colour(struct N64* n, const struct Hle* h, struct Vertex* v, uint32_t ca, float dirs[][3], float* s, float* t) {
	uint8_t c[4] = { n->rdram[ca & (RDRAM_SIZE - 1)], n->rdram[(ca + 1) & (RDRAM_SIZE - 1)], n->rdram[(ca + 2) & (RDRAM_SIZE - 1)], n->rdram[(ca + 3) & (RDRAM_SIZE - 1)] };
	v->a = hleUnit255[c[3]];
	if (h->geometry & (GEOM_LIGHTING | GEOM_TEXTURE_GEN)) {
		float e[3] = { hleRd8(n, ca), hleRd8(n, ca + 1), hleRd8(n, ca + 2) };
		hleNormalize(e);
		if (h->geometry & GEOM_LIGHTING) {
			float rgb[3] = { h->lightColor[h->lights][0], h->lightColor[h->lights][1], h->lightColor[h->lights][2] };
			for (int l = 0; l < h->lights; ++l) {
				float d = e[0] * dirs[l][0] + e[1] * dirs[l][1] + e[2] * dirs[l][2];
				if (d > 0) {
					rgb[0] += d * h->lightColor[l][0], rgb[1] += d * h->lightColor[l][1], rgb[2] += d * h->lightColor[l][2];
				}
			}
			v->r = rgb[0] > 1 ? 1 : rgb[0];
			v->g = rgb[1] > 1 ? 1 : rgb[1];
			v->b = rgb[2] > 1 ? 1 : rgb[2];
		} else {
			v->r = hleUnit255[c[0]], v->g = hleUnit255[c[1]], v->b = hleUnit255[c[2]];
		}
		if ((h->geometry & GEOM_TEXTURE_GEN) && h->flx) {
			v->a = hleFlxAlpha(n, h, e);
		} else if (generated(h)) {
			const float* lx = dirs[h->lights], * ly = dirs[h->lights + 1];
			float gx = e[0] * lx[0] + e[1] * lx[1] + e[2] * lx[2];
			float gy = e[0] * ly[0] + e[1] * ly[1] + e[2] * ly[2];
			hleTexGen(h, gx, gy, s, t);
		}
	} else {
		v->r = hleUnit255[c[0]], v->g = hleUnit255[c[1]], v->b = hleUnit255[c[2]];
	}
}

// Texture coordinates are s10.5 (generated ones texels), scaled by G_TEXTURE; then fog.
static inline void finish(const struct Hle* h, struct Vertex* v, float s, float t) {
	float unit = generated(h) ? 1 : 1 / 32.0f;
	v->s = s * h->texScaleS * unit;
	v->t = t * h->texScaleT * unit;
	if (h->geometry & GEOM_FOG) {
		v->a = hleFogAlpha(h, v);
	}
}

static void loadVertices(struct N64* n, struct Hle* h, uint32_t a, int first, int count) {
	hleCharge(n, h, COST_VERTEX, count);
	a = hleAddress(h, a);
	// Vertices before the buffer (a start the list can't mean) go nowhere.
	if (first < 0) {
		a += (uint32_t) -first * 16;
		count += first, first = 0;
	}
	float dirs[LIGHTS + 2][3];
	lightDirs(h, dirs);
	struct Mvp const m = mvpOf(h);
	for (int i = 0; i < count && first + i < VERTICES; ++i, a += 16) {
		struct Vertex* v = &h->v[first + i];
		position(n, m, a, v);
		float s = hleRd16(n, a + 8), t = hleRd16(n, a + 10);
		colour(n, h, v, a + 12, dirs, &s, &t);
		finish(h, v, s, t);
	}
}

// G_MODIFYVTX (and F3DEX's G_MOVEWORD to the points): a loaded vertex's colour, texture
// coordinates (already scaled) or position on screen (x and y s13.2, z 16.16 in the viewport's range,
// kept by moving it in clip space at its own w).
// G_MW_MATRIX: a word into the combined matrix as the microcode keeps it (16 s15.16 elements, their
// integer halves then their fractions): two elements' integer or fraction halves.
// G_MW_CLIP's words, one a plane: -x at 0x04, -y at 0x0C, +x at 0x14, +y at 0x1C (the negative planes'
// ratios as they are, the positive ones' negated; the other words between them are their high halves).
static void clipWord(struct Hle* h, int offset, uint32_t w1) {
	int const value = offset >= 0x14 ? -(int16_t) w1 : (int16_t) w1;
	float const ratio = (float) (value > 0 ? value : 1);
	if (offset == 0x04) {
		h->clipRatios[0] = ratio;
	} else if (offset == 0x0C) {
		h->clipRatios[1] = ratio;
	} else if (offset == 0x14) {
		h->clipRatio = ratio;
	} else if (offset == 0x1C) {
		h->clipRatios[2] = ratio;
	}
}

static void insertMatrix(struct Hle* h, int where, uint32_t value) {
	if ((where & 3) || where > 0x3C) {
		return;
	}
	int const e = (where & 0x1F) >> 1;
	for (int k = 0; k < 2; ++k) {
		uint32_t const half = k ? value & 0xFFFF : value >> 16;
		int32_t fixed = (int32_t) lrintf(h->mvp[e + k] * 65536.0f);
		fixed = where < 0x20 ? (int32_t) (half << 16 | (fixed & 0xFFFF)) : (int32_t) (((uint32_t) fixed & 0xFFFF0000u) | half);
		h->mvp[e + k] = fixed / 65536.0f;
	}
}

static void modifyVertex(struct Hle* h, int index, int where, uint32_t value) {
	if (index >= VERTICES) {
		return;
	}
	struct Vertex* v = &h->v[index];
	switch (where) {
	case 0x10:
		v->r = (value >> 24) / 255.0f, v->g = ((value >> 16) & 0xFF) / 255.0f;
		v->b = ((value >> 8) & 0xFF) / 255.0f, v->a = (value & 0xFF) / 255.0f;
		break;
	case 0x14:
		v->s = (int16_t) (value >> 16) / 32.0f, v->t = (int16_t) value / 32.0f;
		break;
	case 0x18:
		if (h->vscale[0] != 0 && h->vscale[1] != 0) {
			v->x = ((int16_t) (value >> 16) / 4.0f - h->vtrans[0]) / h->vscale[0] * v->w / h->squeeze;
			v->y = -((int16_t) value / 4.0f - h->vtrans[1]) / h->vscale[1] * v->w;
		}
		break;
	case 0x1C:
		if (h->vscale[2] != 0) {
			v->z = ((int32_t) value / 65536.0f - h->vtrans[2]) / h->vscale[2] * v->w;
		}
		break;
	}
}

// ---- Triangles

static int32_t fixed16(float f) {
	if (f >= 32768.0f) {
		return 0x7FFFFFFF;
	}
	if (f < -32768.0f) {
		return (int32_t) 0x80000000u;
	}
	return (int32_t) floorf(f * 65536.0f);
}

// The edge setup of an RDP triangle: the corners sorted top to bottom, the command's first four
// words, and what the coefficients need from them.
struct EdgeSetup {
	const struct ScreenVertex *a, *b, *c;
	uint64_t w[4];
	float hx, hy, mx, my, attr, ish, fy;
};

static void edgeSetup(const struct Hle* h, const struct ScreenVertex* a, const struct ScreenVertex* b, const struct ScreenVertex* c, struct EdgeSetup* e) {
	if (a->y > b->y) {
		const struct ScreenVertex* t = a; a = b; b = t;
	}
	if (b->y > c->y) {
		const struct ScreenVertex* t = b; b = c; c = t;
	}
	if (a->y > b->y) {
		const struct ScreenVertex* t = a; a = b; b = t;
	}
	bool shade = h->geometry & GEOM_SHADE, tex = h->texOn, z = h->geometry & GEOM_ZBUFFER;
	int op = 0x08 | (shade ? 4 : 0) | (tex ? 2 : 0) | (z ? 1 : 0);
	float y1 = floorf(a->y * 4) / 4, y2 = floorf(b->y * 4) / 4, y3 = floorf(c->y * 4) / 4;
	int32_t y1f = (int32_t) floorf(a->y * 4), y2f = (int32_t) floorf(b->y * 4), y3f = (int32_t) floorf(c->y * 4);
	y1f = y1f < -16384 ? -16384 : y1f > 16380 ? 16380 : y1f;
	y2f = y2f < -16384 ? -16384 : y2f > 16380 ? 16380 : y2f;
	y3f = y3f < -16384 ? -16384 : y3f > 16380 ? 16380 : y3f;
	float hx = c->x - a->x, hy = y3 - y1, mx = b->x - a->x, my = y2 - y1, lx = c->x - b->x, ly = y3 - y2;
	float nz = hx * my - hy * mx;
	uint32_t lft = nz < 0;
	float ish = fabsf(hy) > 1e-20f ? hx / hy : 0, ism = fabsf(my) > 1e-20f ? mx / my : 0, isl = fabsf(ly) > 1e-20f ? lx / ly : 0;
	float fy = floorf(y1) - y1;
	float xh = a->x + fy * ish, xm = a->x + fy * ism, xl = b->x;
	*e = (struct EdgeSetup) { a, b, c, { 0 }, hx, hy, mx, my, fabsf(nz) > 1e-20f ? -1.0f / nz : 0, ish, fy };
	e->w[0] = (uint64_t) ((uint32_t) op << 24 | lft << 23 | (uint32_t) (h->texLevel & 7) << 19 | (uint32_t) (h->texTile & 7) << 16 | (y3f & 0x3FFF)) << 32 | (uint32_t) ((y2f & 0x3FFF) << 16 | (y1f & 0x3FFF));
	e->w[1] = (uint64_t) (uint32_t) fixed16(xl) << 32 | (uint32_t) fixed16(isl);
	e->w[2] = (uint64_t) (uint32_t) fixed16(xh) << 32 | (uint32_t) fixed16(ish);
	e->w[3] = (uint64_t) (uint32_t) fixed16(xm) << 32 | (uint32_t) fixed16(ism);
}

// One RDP triangle (after libdragon's rdpq_triangle_cpu): edges, then shade, texture and depth
// coefficients as the command asks for them.
static void triangle(struct N64* n, struct Hle* h, const struct ScreenVertex* a, const struct ScreenVertex* b, const struct ScreenVertex* c, const struct ScreenVertex* flat) {
	// The microcodes scale 1/w so the corners' largest is a half (S2DEX's objects: whole), and send S
	// and T times it: the RDP divides that out with perspective correction and takes S and T as they
	// are without.
	float maxW = a->invW > b->invW ? (a->invW > c->invW ? a->invW : c->invW) : (b->invW > c->invW ? b->invW : c->invW);
	float k = maxW > 0 ? (h->objTriangles ? 1.0f : 0.5f) / maxW : 0.5f;
	struct EdgeSetup edge;
	edgeSetup(h, a, b, c, &edge);
	// FLE with the GL renderer: the GL draws from the corners, so the RDP gets the edges only (a
	// triangle without shade, texture or depth coefficients).
	bool const lean = n->fle && n->rdpGl && !h->image8 && !h->dry;
	if (lean) {
		edge.w[0] &= ~(7ull << 56);
	}
	if (n->rdpGl && !h->image8 && !h->dry) {
		// For the GL renderer: the corners as they are (flat shading takes the one colour), beside
		// the RDP triangle, which keeps the list and its time the same.
		bool persp = h->modeH & 0x80000;
		struct GlrCorners q = { { edge.w[0], edge.w[1], edge.w[2], edge.w[3] },
		                        (uint32_t) ((h->geometry & GEOM_SHADE ? 4 : 0) | (h->texOn ? 2 : 0) | (h->geometry & GEOM_ZBUFFER ? 1 : 0)) |
		                        (uint32_t) (h->texTile & 7) << 8 | (uint32_t) (h->texLevel & 7) << 12 | (uint32_t) persp << 16, { { 0 } } };
		const struct ScreenVertex* corners[3] = { a, b, c };
		for (int j = 0; j < 3; ++j) {
			struct ScreenVertex v = *corners[j];
			if (flat) {
				v.r = flat->r, v.g = flat->g, v.b = flat->b, v.a = h->geometry & GEOM_FOG ? v.a : flat->a;
			}
			if (!persp) {
				v.s *= v.invW * k, v.t *= v.invW * k;
			}
			const float f[10] = { v.x, v.y, v.z, v.invW, v.r, v.g, v.b, v.a, v.s, v.t };
			memcpy(q.v[j], f, sizeof(f));
		}
		glrQueue(n, &q);
	}
	a = edge.a, b = edge.b, c = edge.c;
	bool shade = h->geometry & GEOM_SHADE, tex = h->texOn, z = h->geometry & GEOM_ZBUFFER;
	float hx = edge.hx, hy = edge.hy, mx = edge.mx, my = edge.my, attr = edge.attr, ish = edge.ish, fy = edge.fy;
	hleCharge(n, h, COST_SENT, 1);
	++h->taskSent;
	for (int i = 0; i < 4; ++i) {
		hleEmit(n, h, edge.w[i]);
	}
	if (lean) {
		return;
	}
	// One attribute's start, x and edge (y) slopes in s15.16 from its values at the three corners.
	#define GRADIENT(v1, v2, v3, start, dx, de, dy) do { \
		float m_ = (v2) - (v1), h_ = (v3) - (v1); \
		float dx_ = (hy * m_ - my * h_) * attr, dy_ = (mx * h_ - hx * m_) * attr; \
		float de_ = dy_ + dx_ * ish; \
		start = fixed16((v1) + fy * de_), dx = fixed16(dx_), de = fixed16(de_), dy = fixed16(dy_); \
	} while (0)
	if (shade) {
		const struct ScreenVertex* s1 = flat ? flat : a, * s2 = flat ? flat : b, * s3 = flat ? flat : c;
		int32_t st[4], dx[4], de[4], dy[4];
		GRADIENT(s1->r * 255, s2->r * 255, s3->r * 255, st[0], dx[0], de[0], dy[0]);
		GRADIENT(s1->g * 255, s2->g * 255, s3->g * 255, st[1], dx[1], de[1], dy[1]);
		GRADIENT(s1->b * 255, s2->b * 255, s3->b * 255, st[2], dx[2], de[2], dy[2]);
		// Fog's alpha stays each corner's own, as the microcodes keep it with flat shading.
		const struct ScreenVertex* f1 = h->geometry & GEOM_FOG ? a : s1, * f2 = h->geometry & GEOM_FOG ? b : s2, * f3 = h->geometry & GEOM_FOG ? c : s3;
		GRADIENT(f1->a * 255, f2->a * 255, f3->a * 255, st[3], dx[3], de[3], dy[3]);
		const int32_t* rows[4] = { st, dx, de, dy };
		for (int r = 0; r < 4; r += 2) {
			const int32_t* p = rows[r], * q = rows[r + 1];
			hleEmit(n, h, (uint64_t) (((uint32_t) p[0] & 0xFFFF0000u) | ((uint32_t) p[1] >> 16)) << 32 | (((uint32_t) p[2] & 0xFFFF0000u) | ((uint32_t) p[3] >> 16)));
			hleEmit(n, h, (uint64_t) (((uint32_t) q[0] & 0xFFFF0000u) | ((uint32_t) q[1] >> 16)) << 32 | (((uint32_t) q[2] & 0xFFFF0000u) | ((uint32_t) q[3] >> 16)));
			hleEmit(n, h, (uint64_t) ((uint32_t) p[0] << 16 | ((uint32_t) p[1] & 0xFFFF)) << 32 | ((uint32_t) p[2] << 16 | ((uint32_t) p[3] & 0xFFFF)));
			hleEmit(n, h, (uint64_t) ((uint32_t) q[0] << 16 | ((uint32_t) q[1] & 0xFFFF)) << 32 | ((uint32_t) q[2] << 16 | ((uint32_t) q[3] & 0xFFFF)));
		}
	}
	if (tex) {
		float w1 = a->invW * k, w2 = b->invW * k, w3 = c->invW * k;
		int32_t st[3], dx[3], de[3], dy[3];
		GRADIENT(a->s * 32 * w1, b->s * 32 * w2, c->s * 32 * w3, st[0], dx[0], de[0], dy[0]);
		GRADIENT(a->t * 32 * w1, b->t * 32 * w2, c->t * 32 * w3, st[1], dx[1], de[1], dy[1]);
		GRADIENT(w1 * 0x7FFF, w2 * 0x7FFF, w3 * 0x7FFF, st[2], dx[2], de[2], dy[2]);
		const int32_t* rows[4] = { st, dx, de, dy };
		for (int r = 0; r < 4; r += 2) {
			const int32_t* p = rows[r], * q = rows[r + 1];
			hleEmit(n, h, (uint64_t) (((uint32_t) p[0] & 0xFFFF0000u) | ((uint32_t) p[1] >> 16)) << 32 | ((uint32_t) p[2] & 0xFFFF0000u));
			hleEmit(n, h, (uint64_t) (((uint32_t) q[0] & 0xFFFF0000u) | ((uint32_t) q[1] >> 16)) << 32 | ((uint32_t) q[2] & 0xFFFF0000u));
			hleEmit(n, h, (uint64_t) ((uint32_t) p[0] << 16 | ((uint32_t) p[1] & 0xFFFF)) << 32 | ((uint32_t) p[2] << 16));
			hleEmit(n, h, (uint64_t) ((uint32_t) q[0] << 16 | ((uint32_t) q[1] & 0xFFFF)) << 32 | ((uint32_t) q[2] << 16));
		}
	}
	if (z) {
		int32_t st, dx, de, dy;
		GRADIENT(a->z * 0x7FFF, b->z * 0x7FFF, c->z * 0x7FFF, st, dx, de, dy);
		hleEmit(n, h, (uint64_t) (uint32_t) st << 32 | (uint32_t) dx);
		hleEmit(n, h, (uint64_t) (uint32_t) de << 32 | (uint32_t) dy);
	}
	#undef GRADIENT
}

// A vertex's depth on screen as F3DEX keeps it for G_BRANCH_Z, in the viewport's range (0-1023): one behind
// the eye is as near as can be.
static float screenDepth(const struct Hle* h, const struct Vertex* v) {
	if (!(v->w > 0)) {
		return 0;
	}
	float const z = v->z / v->w * h->vscale[2] + h->vtrans[2];
	return z < 0 ? 0 : z > 1023 ? 1023 : z;
}

static struct ScreenVertex project(struct Hle* h, const struct Vertex* v) {
	struct ScreenVertex s;
	float iw = 1 / v->w;
	// On screen in quarter pixels, as the microcodes keep it.
	s.x = floorf((v->x * h->squeeze * iw * h->vscale[0] + h->vtrans[0]) * 4) / 4;
	s.y = floorf((-v->y * iw * h->vscale[1] + h->vtrans[1]) * 4) / 4;
	float z = (v->z * iw * h->vscale[2] + h->vtrans[2]) * 32 / 0x7FFF;
	s.z = z < 0 ? 0 : z > 1 ? 1 : z;
	s.invW = iw;
	s.r = v->r, s.g = v->g, s.b = v->b, s.a = v->a;
	s.s = v->s, s.t = v->t;
	return s;
}

static struct Vertex lerp(const struct Vertex* a, const struct Vertex* b, float t) {
	struct Vertex v;
	const float* p = &a->x, * q = &b->x;
	float* o = &v.x;
	for (int i = 0; i < 10; ++i) {
		o[i] = p[i] + (q[i] - p[i]) * t;
	}
	return v;
}

// Clips against the near plane and a wide guard band, culls by facing on screen, and draws the
// rest as a fan.
static void drawTriangle(struct N64* n, struct Hle* h, int i0, int i1, int i2) {
	hleCharge(n, h, COST_TRIANGLE, 1);
	if (n->skip.hleSkipping) {
		// Not drawn: as many sent as in the last task that was.
		if (hleCosted(n, h)) {
			h->timeCount += (size_t) lroundf(h->sentShare * (float) hleCostOf(h, COST_SENT));
		}
		return;
	}
	++h->taskTriangles;
	if (i0 >= VERTICES || i1 >= VERTICES || i2 >= VERTICES) {
		return;
	}
	// All three outside the same side of the view (Widescreen's wider in x): rejected, as the
	// microcodes do.
	float const wide = 1 / h->squeeze;
	uint32_t outside = 0x3F;
	for (int k = 0; k < 3; ++k) {
		const struct Vertex* v = &h->v[k == 0 ? i0 : k == 1 ? i1 : i2];
		outside &= (v->x < -v->w * wide) | (v->x > v->w * wide) << 1 | (v->y < -v->w) << 2 | (v->y > v->w) << 3 | (v->z < -v->w) << 4 | (v->z > v->w) << 5;
	}
	if (outside & 0xF) {
		return;
	}
	struct Vertex poly[2][9];
	int count = 3;
	poly[0][0] = h->v[i0], poly[0][1] = h->v[i1], poly[0][2] = h->v[i2];
	int cur = 0;
	// Planes as (x, y, z, w) weights: near, then x and y within the clip ratio's screens.
	float const nx = h->clipRatios[0] > wide ? h->clipRatios[0] : wide, px = h->clipRatio > wide ? h->clipRatio : wide;
	float const ny = h->clipRatios[1], py = h->clipRatios[2];
	float const planes[5][4] = { { 0, 0, 1, 1 }, { 1, 0, 0, nx }, { -1, 0, 0, px }, { 0, 1, 0, ny }, { 0, -1, 0, py } };
	// NoN skips the near plane only for a triangle wholly in front of the eye (one reaching behind it is
	// clipped there as usual: one game's floors).
	bool const noNear = h->noNear && poly[0][0].w > 0 && poly[0][1].w > 0 && poly[0][2].w > 0;
	// Corners inside every plane leave nothing to clip.
	bool inside = true;
	for (int k = 0; k < 3 && inside; ++k) {
		const struct Vertex* v = &poly[0][k];
		inside = isfinite(v->z) && (noNear || v->z + v->w + 1e-4f * fabsf(v->w) >= 0) && -v->x <= nx * v->w && v->x <= px * v->w && -v->y <= ny * v->w && v->y <= py * v->w;
	}
	for (int p = inside ? 5 : 0; p < 5 && count >= 3; ++p) {
		const float* pl = planes[p];
		int out = 0;
		for (int i = 0; i < count; ++i) {
			const struct Vertex* a = &poly[cur][i], * b = &poly[cur][(i + 1) % count];
			// The near plane keeps what lies on it (2D layers at z = -w), give or take rounding.
			float da = a->x * pl[0] + a->y * pl[1] + a->z * pl[2] + a->w * pl[3] + (p == 0 ? 1e-4f * fabsf(a->w) : 0);
			float db = b->x * pl[0] + b->y * pl[1] + b->z * pl[2] + b->w * pl[3] + (p == 0 ? 1e-4f * fabsf(b->w) : 0);
			if (p == 0 && noNear) {
				da = db = 1;
			}
			if (da >= 0) {
				poly[cur ^ 1][out++] = *a;
			}
			if ((da >= 0) != (db >= 0) && out < 9) {
				// From the corner inside to the one outside, so that a triangle next to this one, going
				// round their shared edge the other way, cuts it at the same point.
				poly[cur ^ 1][out++] = da >= 0 ? lerp(a, b, da / (da - db)) : lerp(b, a, db / (db - da));
				// A new corner's fog comes from its own depth, as the microcodes work it out.
				if (h->geometry & GEOM_FOG) {
					poly[cur ^ 1][out - 1].a = hleFogAlpha(h, &poly[cur ^ 1][out - 1]);
				}
			}
		}
		count = out;
		cur ^= 1;
	}
	if (count < 3) {
		return;
	}
	struct ScreenVertex s[9];
	for (int i = 0; i < count; ++i) {
		s[i] = project(h, &poly[cur][i]);
	}
	float area = 0;
	for (int i = 1; i + 1 < count; ++i) {
		area += (s[i].x - s[0].x) * (s[i + 1].y - s[0].y) - (s[i + 1].x - s[0].x) * (s[i].y - s[0].y);
	}
	// Fast3D and F3DEX cull nothing with both faces' bits set.
	uint32_t cull = h->geometry & (GEOM_CULL_FRONT | GEOM_CULL_BACK);
	if (h->family != FAMILY_F3DEX2 && cull == (GEOM_CULL_FRONT | GEOM_CULL_BACK)) {
		cull = 0;
	}
	if ((area > 0 && (cull & GEOM_CULL_BACK)) || (area < 0 && (cull & GEOM_CULL_FRONT)) || area == 0) {
		return;
	}
	// Flat shading takes the colour of the triangle's first vertex.
	struct ScreenVertex flat;
	const struct ScreenVertex* f = NULL;
	if (!(h->geometry & GEOM_SHADING_SMOOTH)) {
		flat = project(h, &h->v[h->family == FAMILY_F3DEX2 ? i0 : i0]);
		f = &flat;
	}
	for (int i = 1; i + 1 < count; ++i) {
		triangle(n, h, &s[0], &s[i], &s[i + 1], f);
	}
}

// ---- Display lists

static void setGeometry(struct Hle* h, uint32_t clear, uint32_t set, bool f3dex2) {
	if (!f3dex2) {
		// Fast3D and F3DEX bits to F3DEX2's.
		uint32_t bits[2] = { clear, set };
		for (int i = 0; i < 2; ++i) {
			uint32_t v = bits[i];
			bits[i] = (v & 0x1) | (v & 0x4) | (v & 0x1000 ? GEOM_CULL_FRONT : 0) | (v & 0x2000 ? GEOM_CULL_BACK : 0) |
			          (v & 0xF0000) | (v & 0x200 ? GEOM_SHADING_SMOOTH : 0);
		}
		clear = bits[0], set = bits[1];
	}
	h->geometry = (h->geometry & ~clear) | set;
}

static void readLight(struct N64* n, struct Hle* h, uint32_t a, int index) {
	if (index > LIGHTS) {
		return;
	}
	for (int i = 0; i < 3; ++i) {
		h->lightColor[index][i] = n->rdram[(a + i) & (RDRAM_SIZE - 1)] / 255.0f;
		h->lightDir[index][i] = hleRd8(n, a + 8 + i);
	}
	hleNormalize(h->lightDir[index]);
}

static void readLookat(struct N64* n, struct Hle* h, uint32_t a, int index);

// G_MW_LIGHTCOL: a light's colour (the ambient one after the last light) replaced.
static void setLightColor(struct Hle* h, int index, uint32_t rgb) {
	if (index > LIGHTS) {
		return;
	}
	for (int i = 0; i < 3; ++i) {
		h->lightColor[index][i] = ((rgb >> (24 - 8 * i)) & 0xFF) / 255.0f;
	}
}

// The lookats and lights each task starts with: Fast3D's and F3DEX's data (DMEM from 0) as the
// microcode loads it, found by its G_MOVEMEM table's lookat Y, X and light places, ten 0x20 apart
// (one game's title logo is lit and mapped by these alone).
static void defaultLights(struct N64* n, struct Hle* h, uint32_t data, uint32_t size) {
	for (uint32_t i = 0; i + 20 <= size; i += 2) {
		int k = 1;
		while (k < 10 && (uint16_t) hleRd16(n, data + i + 2 * k) == (uint16_t) hleRd16(n, data + i + 2 * k - 2) + 0x20) {
			++k;
		}
		uint32_t const last = (uint16_t) hleRd16(n, data + i + 18);
		if (k == 10 && last + 16 <= size) {
			readLookat(n, h, data + (uint16_t) hleRd16(n, data + i), 1);
			readLookat(n, h, data + (uint16_t) hleRd16(n, data + i + 2), 0);
			for (int l = 0; l < 8; ++l) {
				readLight(n, h, data + (uint16_t) hleRd16(n, data + i + 4 + 2 * l), l);
			}
			return;
		}
	}
}

static void readLookat(struct N64* n, struct Hle* h, uint32_t a, int index) {
	for (int i = 0; i < 3; ++i) {
		h->lookat[index][i] = hleRd8(n, a + 8 + i);
	}
	hleNormalize(h->lookat[index]);
}

static void viewport(struct N64* n, struct Hle* h, uint32_t a) {
	for (int i = 0; i < 3; ++i) {
		h->vscale[i] = hleRd16(n, a + i * 2) / (i < 2 ? 4.0f : 1.0f);
		h->vtrans[i] = hleRd16(n, a + 8 + i * 2) / (i < 2 ? 4.0f : 1.0f);
	}
}

// The mask's bits cleared, then the data put in as it is (the microcodes don't mask it).
static void otherModeMask(struct N64* n, struct Hle* h, bool high, uint32_t mask, uint32_t bits) {
	uint32_t* m = high ? &h->modeH : &h->modeL;
	*m = (*m & ~mask) | bits;
	hleEmit(n, h, (uint64_t) (0xEF000000u | (h->modeH & 0xFFFFFF)) << 32 | h->modeL);
}

// The shift is the list's, taken modulo 32 as the RSP's shifts take theirs.
static void otherMode(struct N64* n, struct Hle* h, bool high, int shift, int len, uint32_t bits) {
	otherModeMask(n, h, high, (len >= 32 ? 0xFFFFFFFFu : ((1u << len) - 1)) << (shift & 31), bits);
}

// The RDP commands a display list passes on as they are, with segmented image addresses resolved.
// A texture rectangle as gSPTextureRectangle makes it takes its second word from the next two
// commands, RDP halves (Fast3D's G_RDPHALF_2 and G_RDPHALF_CONT, 0xB3 and 0xB2, or G_RDPHALF_1,
// 0xB4; F3DEX2's 0xE1 and 0xF1); as gDPTextureRectangle makes it, the RDP's own command, its second
// word follows it as it is (a 1998 baseball game's text).
static uint32_t rdpCommand(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1) {
	int op = w0 >> 24;
	if (op == 0xE4 || op == 0xE5) {
		uint32_t const half = hleRd32(n, pc + 8) >> 24;
		hleEmit(n, h, (uint64_t) w0 << 32 | w1);
		if (half != 0xB2 && half != 0xB3 && half != 0xB4 && half != 0xE1 && half != 0xF1) {
			hleEmit(n, h, (uint64_t) hleRd32(n, pc + 8) << 32 | hleRd32(n, pc + 12));
			return pc + 16;
		}
		hleEmit(n, h, (uint64_t) hleRd32(n, pc + 12) << 32 | hleRd32(n, pc + 20));
		return pc + 24;
	}
	if (op == 0xFD || op == 0xFE || op == 0xFF) {
		w1 = hleAddress(h, w1);
	}
	// Frame Skip: HLE leaves a skipped frame's drawing out itself.
	if (op == 0xFF && n->skip.on) {
		n->skip.hleDecides = true;
		n->skip.hleSkipping = frameSkipImage(n, w1 & 0xFFFFFF);
	}
	if (h->rare) {
		hleRdpHook(n, h, &w0, &w1);
	}
	if (op == 0xFF) {
		h->image8 = ((w0 >> 19) & 3) == 1;
	}
	if (op == 0xEF) {
		h->modeH = w0 & 0xFFFFFF, h->modeL = w1;
	}
	hleEmit(n, h, (uint64_t) w0 << 32 | w1);
	return pc + 8;
}

static void cullOrEnd(struct Hle* h, int first, int last, bool* end) {
	if (first < 0 || last >= VERTICES || first > last) {
		return;
	}
	// Ends the list when every vertex is outside the same side of the view (NoN draws what lies
	// nearer than the near plane, so on that side only what is behind the eye counts).
	uint32_t all = 0x3F;
	for (int i = first; i <= last; ++i) {
		const struct Vertex* v = &h->v[i];
		bool const near = h->noNear ? v->w < 0 : v->z < -v->w;
		uint32_t code = (v->x < -v->w) | (v->x > v->w) << 1 | (v->y < -v->w) << 2 | (v->y > v->w) << 3 | near << 4 | (v->z > v->w) << 5;
		all &= code;
	}
	if (all) {
		*end = true;
	}
}

// A Sprite2D sprite (image, palette, stride, width, height, format, size) from its first S and T,
// at x, y (10.2): its rows loaded in bands TMEM holds, each drawn as a texture rectangle.
static void spriteDraw(struct N64* n, struct Hle* h, int s0, int t0, int x, int y, bool older) {
	uint32_t a = h->sprite, w8 = hleRd32(n, a + 8), w12 = hleRd32(n, a + 12);
	uint32_t image = hleAddress(h, hleRd32(n, a)), tlut = hleRd32(n, a + 4) ? hleAddress(h, hleRd32(n, a + 4)) : 0;
	int stride = (int16_t) (w8 >> 16), width = (int16_t) w8, height = (int16_t) (w12 >> 16);
	int format = (w12 >> 8) & 0xFF, size = w12 & 0xFF;
	if (width <= 0 || height <= 0 || stride <= 0 || format > 4 || size > 3 || x < 0 || y < 0) {
		return;
	}
	// 4-bit texels load as 8-bit pairs; 32-bit ones fill both halves of TMEM.
	int loadSize = size ? size : 1, loadStride = size ? stride : stride / 2;
	int loadS0 = size ? s0 : s0 / 2, loadS1 = size ? s0 + width - 1 : (s0 + width - 1) / 2;
	uint32_t line = (uint32_t) ((loadS1 - loadS0 + 1) * (size == 3 ? 2 : 1 << (loadSize - 1)) + 7) / 8;
	uint32_t room = format == 2 || size == 3 ? 256 : 512;
	int band = (int) (room / line);
	if (band < 1) {
		return;
	}
	// A color-indexed sprite's palette, then RGBA16 colors looked up in it; other sprites without the
	// lookup (the older sprite command sets that only when it differs), as the microcode does.
	if (format == 2 && tlut) {
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) 2 << 51 | tlut);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) 0x100 << 32 | (uint64_t) 7 << 24);
		hleEmit(n, h, (uint64_t) 0x30 << 56 | (uint64_t) 7 << 24 | (uint64_t) ((size ? 255 : 15) << 2) << 12);
	}
	uint32_t lookup = format == 2 ? 2u << 14 : 0;
	if (format == 2 || !older || (h->modeH & (3u << 14)) != lookup) {
		otherMode(n, h, true, 14, 2, lookup);
	}
	bool copy = ((h->modeH >> 20) & 3) == 2;
	// The scales are texels per pixel.
	int dsdx = copy ? 4 << 10 : (int) (1024 * h->spriteScaleX), dtdy = copy ? 1 << 10 : (int) (1024 * h->spriteScaleY);
	float stepX = copy ? 1 : 1 / h->spriteScaleX, stepY = copy ? 1 : 1 / h->spriteScaleY;
	for (int t = 0; t < height; t += band) {
		int rows = height - t < band ? height - t : band;
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) format << 53 | (uint64_t) loadSize << 51 | (uint64_t) (loadStride - 1) << 32 | image);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) loadSize << 51 | (uint64_t) line << 41 | (uint64_t) 7 << 24 | 2 << 18 | 2 << 8);
		// 4-bit texels' columns as halves of the 8-bit ones (10.2), as the microcode gives them.
		int sl = size ? loadS0 << 2 : s0 * 2, sh = size ? loadS1 << 2 : (s0 + width - 1) * 2;
		// Flipped upside down, the band on screen holds the image's rows from the bottom.
		int const from = t0 + (h->spriteFlipT ? height - t - rows : t);
		hleEmit(n, h, (uint64_t) 0x34 << 56 | (uint64_t) sl << 44 | (uint64_t) (from << 2) << 32 | (uint64_t) 7 << 24 | (uint64_t) sh << 12 |
		           (uint64_t) ((from + rows - 1) << 2));
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) size << 51 | (uint64_t) line << 41 | 2 << 18 | 2 << 8);
		// The tile from the band's first texel (the loaded pair's first for 4-bit ones), as the
		// microcode makes it.
		int first = size ? 0 : s0 & 1;
		hleEmit(n, h, (uint64_t) 0x32 << 56 | (uint64_t) ((width - 1) << 2) << 12 | (uint64_t) ((rows - 1) << 2));
		int yh = y + (int) (t * stepY * 4), yl = y + (int) ((t + rows) * stepY * 4) - (copy ? 4 : 0);
		int xh = x, xl = x + (int) (width * stepX * 4) - (copy ? 4 : 0);
		int s = (h->spriteFlipS ? first + width - 1 : first) << 5, tt = (h->spriteFlipT ? rows - 1 : 0) << 5;
		int ds = h->spriteFlipS ? -dsdx : dsdx, dt = h->spriteFlipT ? -dtdy : dtdy;
		hleEmit(n, h, (uint64_t) 0x24 << 56 | (uint64_t) (xl & 0xFFF) << 44 | (uint64_t) (yl & 0xFFF) << 32 | (uint64_t) (xh & 0xFFF) << 12 | (uint64_t) (yh & 0xFFF));
		hleEmit(n, h, (uint64_t) (s & 0xFFFF) << 48 | (uint64_t) (tt & 0xFFFF) << 32 | (uint64_t) (ds & 0xFFFF) << 16 | (uint64_t) (dt & 0xFFFF));
	}
}

// An S2DEX background (uObjBg at a): the image from (imageX, imageY) into the frame, wrapping round at
// the image's height; copy mode, or scaled (one cycle, scaleW and scaleH texels a pixel, 5.10). Rows
// of the image go through TMEM in bands, each drawn with a texture rectangle.
static void bgDraw(struct N64* n, struct Hle* h, uint32_t a, bool scaled) {
	a = hleAddress(h, a);
	int const imageX = (uint16_t) hleRd16(n, a), imageW = (uint16_t) hleRd16(n, a + 2), frameX = hleRd16(n, a + 4), frameW = (uint16_t) hleRd16(n, a + 6);
	int const imageY = (uint16_t) hleRd16(n, a + 8), imageH = (uint16_t) hleRd16(n, a + 10), frameY = hleRd16(n, a + 12), frameH = (uint16_t) hleRd16(n, a + 14);
	uint32_t const image = hleAddress(h, hleRd32(n, a + 16));
	int const format = (uint8_t) hleRd8(n, a + 22), size = (uint8_t) hleRd8(n, a + 23), pal = (uint16_t) hleRd16(n, a + 24) & 15;
	bool const flipS = hleRd16(n, a + 26) & 1;
	int const scaleW = scaled ? (uint16_t) hleRd16(n, a + 28) : 1024, scaleH = scaled ? (uint16_t) hleRd16(n, a + 30) : 1024;
	// Texels (the image's 10.2 sizes, its 10.5 position) and pixels (the frame's 10.2).
	int const width = imageW >> 2, height = imageH >> 2, cols = frameW >> 2, lines = frameH >> 2, s0 = imageX >> 5;
	if (width <= 0 || height <= 0 || cols <= 0 || lines <= 0 || format > 4 || size > 3 || !scaleW || !scaleH || s0 >= width) {
		return;
	}
	int texCols = (int) (((int64_t) cols * scaleW + 1023) >> 10) + (scaled ? 1 : 0);
	texCols = s0 + texCols > width ? width - s0 : texCols;
	// 4-bit texels load as 8-bit pairs; 32-bit and color-indexed ones have half of TMEM. A row of the
	// image is its bytes rounded down to a whole 8 (the microcode's step; a 1-cycle image's width has a
	// texel more for the filter).
	int const loadSize = size ? size : 1, loadStride = ((((width << size) >> 1) & ~7) >> (loadSize - 1));
	int const loadS0 = size ? s0 : s0 / 2, loadS1 = size ? s0 + texCols - 1 : (s0 + texCols - 1) / 2;
	uint32_t const line = (uint32_t) ((loadS1 - loadS0 + 1) * (size == 3 ? 2 : 1 << (loadSize - 1)) + 7) / 8;
	// A scaled band loads a row more for the filter, which has to fit too (or a palette is overwritten).
	int const band = (int) ((format == 2 || size == 3 ? 256u : 512u) / line) - (scaled ? 1 : 0);
	if (band < 1) {
		return;
	}
	bool const copy = ((h->modeH >> 20) & 3) == 2;
	int const dsdx = copy ? 4 << 10 : scaleW;
	// Down the frame: each band of image rows from where the frame has got to, up to the image's end.
	int64_t t = (int64_t) imageY << 5;
	for (int y = 0; y < lines;) {
		int64_t const tWrapped = t % ((int64_t) height << 10);
		int const row = (int) (tWrapped >> 10);
		int rows = height - row < band ? height - row : band;
		// The pixels this band covers (the next band takes over at its first row).
		int screen = (int) ((((int64_t) rows << 10) - (tWrapped & 1023) + scaleH - 1) / scaleH);
		screen = screen < 1 ? 1 : y + screen > lines ? lines - y : screen;
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) format << 53 | (uint64_t) loadSize << 51 | (uint64_t) (loadStride - 1) << 32 | image);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) loadSize << 51 | (uint64_t) line << 41 | (uint64_t) 7 << 24 | 2 << 18 | 2 << 8);
		int const sl = size ? loadS0 << 2 : s0 * 2, sh = size ? loadS1 << 2 : (s0 + texCols - 1) * 2;
		int const rowsLoaded = rows + (scaled && row + rows < height ? 1 : 0);
		hleEmit(n, h, (uint64_t) 0x34 << 56 | (uint64_t) sl << 44 | (uint64_t) (row << 2) << 32 | (uint64_t) 7 << 24 | (uint64_t) sh << 12 |
		           (uint64_t) ((row + rowsLoaded - 1) << 2));
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) size << 51 | (uint64_t) line << 41 | (uint64_t) pal << 20 | 2 << 18 | 2 << 8);
		hleEmit(n, h, (uint64_t) 0x32 << 56 | (uint64_t) ((texCols - 1) << 2) << 12 | (uint64_t) ((rowsLoaded - 1) << 2));
		int const first = size ? 0 : s0 & 1;
		int xh = frameX, yh = frameY + (y << 2);
		int const xl = frameX + (cols << 2) - (copy ? 4 : 0), yl = frameY + ((y + screen) << 2) - (copy ? 4 : 0);
		int s = (flipS ? first + texCols - 1 : first) << 5, tt = (int) ((tWrapped & 1023) >> 5);
		int const ds = flipS ? -dsdx : dsdx, dt = copy ? 1 << 10 : scaleH;
		// A frame starting left of or above the screen: the rectangle from the edge, its texture as far on.
		if (xh < 0) {
			s += -xh * ds / 128, xh = 0;
		}
		if (yh < 0) {
			tt += -yh * dt / 128, yh = 0;
		}
		if (xl <= xh || yl < yh) {
			y += screen;
			t += (int64_t) screen * (copy ? 1024 : scaleH);
			continue;
		}
		hleEmit(n, h, (uint64_t) 0x24 << 56 | (uint64_t) (xl & 0xFFF) << 44 | (uint64_t) (yl & 0xFFF) << 32 | (uint64_t) (xh & 0xFFF) << 12 | (uint64_t) (yh & 0xFFF));
		hleEmit(n, h, (uint64_t) (s & 0xFFFF) << 48 | (uint64_t) (tt & 0xFFFF) << 32 | (uint64_t) (ds & 0xFFFF) << 16 | (uint64_t) (dt & 0xFFFF));
		y += screen;
		t += (int64_t) screen * (copy ? 1024 : scaleH);
	}
}

// S2DEX's texture load (uObjTxtr at a): a block, tile or palette into TMEM, unless the state word says
// it is there already.
static void objLoad(struct N64* n, struct Hle* h, uint32_t a) {
	a = hleAddress(h, a);
	uint32_t const type = hleRd32(n, a), image = hleAddress(h, hleRd32(n, a + 4)), sid = (uint16_t) hleRd16(n, a + 14) & 12;
	uint32_t const flag = hleRd32(n, a + 16), mask = hleRd32(n, a + 20), w8 = (uint16_t) hleRd16(n, a + 8);
	uint32_t const w10 = (uint16_t) hleRd16(n, a + 10), w12 = (uint16_t) hleRd16(n, a + 12);
	uint32_t* status = &h->objStatus[sid >> 2];
	if ((*status & mask) == flag) {
		return;
	}
	if (type == 0x1033) {
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) 2 << 51 | (uint64_t) w10 << 32 | image);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) 2 << 51 | (uint64_t) w8 << 32 | (uint64_t) 7 << 24);
		// tsize counts 16-bit texels in fours.
		hleEmit(n, h, (uint64_t) 0x33 << 56 | (uint64_t) 7 << 24 | (uint64_t) ((w10 << 2) & 0xFFF) << 12 | (w12 & 0xFFF));
	} else if (type == 0xFC1034) {
		// A tile: twidth + 1 16-bit texels a row (a line of a quarter of that), theight its 10.2 height.
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) 2 << 51 | (uint64_t) (w10 & 0x3FF) << 32 | image);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) 2 << 51 | (uint64_t) ((w10 + 1) >> 2) << 41 | (uint64_t) w8 << 32 | (uint64_t) 7 << 24);
		hleEmit(n, h, (uint64_t) 0x34 << 56 | (uint64_t) 7 << 24 | (uint64_t) ((w10 << 2) & 0xFFF) << 12 | (w12 & 0xFFF));
	} else if (type == 0x30) {
		hleEmit(n, h, (uint64_t) 0x3D << 56 | (uint64_t) 2 << 51 | image);
		hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) w8 << 32 | (uint64_t) 7 << 24);
		hleEmit(n, h, (uint64_t) 0x30 << 56 | (uint64_t) 7 << 24 | (uint64_t) ((w10 << 2) & 0xFFF) << 12);
	}
	*status = (*status & ~mask) | (flag & mask);
}

// An S2DEX object (uObjSprite at a) drawn from TMEM with a texture rectangle: at its place and scale,
// or through the 2D matrix (sub: its offset and base scales; full: also A and D, when it doesn't
// rotate; hleObjRotated draws one that does). False when it can't be drawn.
static bool objDraw(struct N64* n, struct Hle* h, uint32_t a, int matrix) {
	a = hleAddress(h, a);
	float const objX = hleRd16(n, a) / 4.0f, objY = hleRd16(n, a + 8) / 4.0f;
	int const scaleW = (uint16_t) hleRd16(n, a + 2) ? (uint16_t) hleRd16(n, a + 2) : 1, scaleH = (uint16_t) hleRd16(n, a + 10) ? (uint16_t) hleRd16(n, a + 10) : 1;
	int const width = (uint16_t) hleRd16(n, a + 4) >> 5, height = (uint16_t) hleRd16(n, a + 12) >> 5;
	int const stride = (uint16_t) hleRd16(n, a + 16), tmem = (uint16_t) hleRd16(n, a + 18);
	int const format = (uint8_t) hleRd8(n, a + 20), size = (uint8_t) hleRd8(n, a + 21), pal = (uint8_t) hleRd8(n, a + 22) & 15, flags = (uint8_t) hleRd8(n, a + 23);
	if (width <= 0 || height <= 0) {
		return true;
	}
	// Texels a pixel (5.10) and the upper-left corner in pixels.
	float dsdx = scaleW / 1024.0f, dtdy = scaleH / 1024.0f, x = objX, y = objY;
	if (matrix == 1) {
		x = objX * 1024.0f / h->objBaseX + h->objX, y = objY * 1024.0f / h->objBaseY + h->objY;
		dsdx *= h->objBaseX / 1024.0f, dtdy *= h->objBaseY / 1024.0f;
	} else if (matrix == 2) {
		if (h->objB != 0 || h->objC != 0 || h->objA <= 0 || h->objD <= 0) {
			return hleObjRotated(n, h, objX, objY, width, height, dsdx, dtdy, stride, tmem, format, size, pal, flags);
		}
		x = objX * h->objA + h->objX, y = objY * h->objD + h->objY;
		dsdx /= h->objA, dtdy /= h->objD;
	}
	bool const clamp = !(h->objMode & 0x01), copy = ((h->modeH >> 20) & 3) == 2;
	hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) size << 51 | (uint64_t) stride << 41 | (uint64_t) tmem << 32 |
	           (uint64_t) pal << 20 | (uint64_t) clamp << 19 | (uint64_t) clamp << 9);
	hleEmit(n, h, (uint64_t) 0x32 << 56 | (uint64_t) ((width - 1) << 2) << 12 | (uint64_t) ((height - 1) << 2));
	int const xh = (int) (x * 4), yh = (int) (y * 4);
	int const xl = (int) ((x + width / dsdx) * 4) - (copy ? 4 : 0), yl = (int) ((y + height / dtdy) * 4) - (copy ? 4 : 0);
	bool const flipS = flags & 0x01, flipT = flags & 0x10;
	int const s = flipS ? (width - 1) << 5 : 0, t = flipT ? (height - 1) << 5 : 0;
	int const ds = (int) ((copy ? 4 : dsdx) * 1024) * (flipS ? -1 : 1), dt = (int) ((copy ? 1 : dtdy) * 1024) * (flipT ? -1 : 1);
	hleEmit(n, h, (uint64_t) 0x24 << 56 | (uint64_t) (xl & 0xFFF) << 44 | (uint64_t) (yl & 0xFFF) << 32 | (uint64_t) (xh & 0xFFF) << 12 | (uint64_t) (yh & 0xFFF));
	hleEmit(n, h, (uint64_t) (s & 0xFFFF) << 48 | (uint64_t) (t & 0xFFFF) << 32 | (uint64_t) (ds & 0xFFFF) << 16 | (uint64_t) (dt & 0xFFFF));
	return true;
}

// The task's microcode left to the RSP, this task (from the start) and later ones.
static void reject(struct Hle* h) {
	if (h->rejectedCount < 8) {
		h->rejected[h->rejectedCount++] = h->ucode;
	}
	h->rejectedNow = true;
}

// What a microcode's name makes of it (family, ucodeFlags and the modules' flags), kept for later
// tasks and loads of the same code and data while their bytes stay the same.
struct UcodeSeen {
	uint32_t code, data, size;
	int family;
	bool noNear;
	uint32_t flags;
	// The clip ratios the microcode's data starts with: -x, -y, +x, +y.
	float clip[4];
	uint8_t bytes[0x1000 + 1024];
};

static const struct UcodeSeen* ucodeSeen(struct N64* n, uint32_t code, uint32_t data, uint32_t size);
static void useUcode(struct Hle* h, const struct UcodeSeen* s);
static void clipPlanes(struct UcodeSeen* s, uint32_t length, const char* name);
static void ucodeName(struct N64* n, uint32_t code, uint32_t data, uint32_t dataSize, char* out, size_t size);

// G_LOAD_UCODE: the list goes on in another microcode (its data named by G_RDPHALF_1); F3DEX's takes
// the new data's other modes with it, F3DEX2's and S2DEX2's keep their own (one game's menus). One of
// no family here leaves the task to the RSP.
static bool loadMicrocode(struct N64* n, struct Hle* h, uint32_t code, uint32_t dataSize) {
	const struct UcodeSeen* seen = ucodeSeen(n, hleAddress(h, code), hleAddress(h, h->half1), dataSize);
	int f = seen->family;
	useUcode(h, seen);
	if (f == FAMILY_NONE) {
		char name[40];
		ucodeName(n, hleAddress(h, code), hleAddress(h, h->half1), dataSize, name, sizeof(name));
		snprintf(h->why, sizeof(h->why), "to %s", name);
		reject(h);
		return false;
	}
	if (h->family != FAMILY_F3DEX2 && h->family != FAMILY_S2DEX2) {
		h->modeH = 0x080CFF, h->modeL = 0;
	}
	h->family = f;
	return true;
}

static void runList(struct N64* n, struct Hle* h, uint32_t pc) {
	uint32_t* stack = h->stack;
	int sp = h->sp;
	h->waiting = false;
	bool f3dex2 = h->family == FAMILY_F3DEX2 || h->family == FAMILY_S2DEX2, f3dex = h->family == FAMILY_F3DEX || h->family == FAMILY_S2DEX;
	bool hooks = hleHooksCommands(h);
	// F3DEX2's 0xD5: so many commands from an address, then back.
	int counted = -1;
	uint32_t countedReturn = 0;
	for (int guard = 0; guard < 1 << 22; ++guard) {
		if (counted == 0) {
			pc = countedReturn;
		}
		counted -= counted >= 0;
		uint32_t w0 = hleRd32(n, pc), w1 = hleRd32(n, pc + 4);
		int op = w0 >> 24;
		uint32_t next = pc + 8;
		bool end = false;
		chargeCommand(n, h, op);
		bool const s2dex = h->family == FAMILY_S2DEX || h->family == FAMILY_S2DEX2, two = h->family == FAMILY_S2DEX2;
		// S2DEX's G_RDPHALF_0, half of a G_SELECT_DL (0xE4, otherwise a texture rectangle).
		if (s2dex && op == 0xE4 && hleRd32(n, next) >> 24 == (two ? 0x04u : 0xB0u)) {
			h->half0w0 = w0, h->half0w1 = w1;
			pc = next;
			continue;
		}
		if (op >= 0xE4 && !(f3dex2 && op == 0xF1)) {
			pc = rdpCommand(n, h, pc, w0, w1);
			continue;
		}
		// S2DEX's own commands, what it shares with F3DEX or F3DEX2 as they have it.
		if (s2dex) {
			bool handled = true, drawn = true;
			if (op == (two ? 0x0A : 0x02) || op == (two ? 0x09 : 0x01)) {
				bgDraw(n, h, w1, op == (two ? 0x09 : 0x01));
			} else if (op == (two ? 0x0B : 0xB1)) {
				h->objMode = w1;
			} else if (op == (two ? 0x05 : 0xC1)) {
				objLoad(n, h, w1);
			} else if (op == (two ? 0x01 : 0x03) || op == (two ? 0xDA : 0xB2) || op == (two ? 0x02 : 0x04)) {
				drawn = objDraw(n, h, w1, op == (two ? 0x01 : 0x03) ? 0 : op == (two ? 0x02 : 0x04) ? 2 : 1);
			} else if (op == (two ? 0x07 : 0xC3) || op == (two ? 0x08 : 0xC4) || op == (two ? 0x06 : 0xC2)) {
				// A texture load, then the object after it (uObjTxtr is 24 bytes).
				objLoad(n, h, w1);
				drawn = objDraw(n, h, w1 + 24, op == (two ? 0x07 : 0xC3) ? 0 : op == (two ? 0x06 : 0xC2) ? 2 : 1);
			} else if (op == (two ? 0xDC : 0x05)) {
				// The 2D matrix (index 0, in the low half; the size above it) or its offset and base
				// scales alone (2).
				uint32_t const m = hleAddress(h, w1);
				if ((w0 & 0xFFFF) == 0) {
					h->objA = (int32_t) hleRd32(n, m) / 65536.0f, h->objB = (int32_t) hleRd32(n, m + 4) / 65536.0f;
					h->objC = (int32_t) hleRd32(n, m + 8) / 65536.0f, h->objD = (int32_t) hleRd32(n, m + 12) / 65536.0f;
					h->objX = hleRd16(n, m + 16) / 4.0f, h->objY = hleRd16(n, m + 18) / 4.0f;
					h->objBaseX = (uint16_t) hleRd16(n, m + 20), h->objBaseY = (uint16_t) hleRd16(n, m + 22);
				} else {
					h->objX = hleRd16(n, m) / 4.0f, h->objY = hleRd16(n, m + 2) / 4.0f;
					h->objBaseX = (uint16_t) hleRd16(n, m + 4), h->objBaseY = (uint16_t) hleRd16(n, m + 6);
				}
				h->objBaseX = h->objBaseX ? h->objBaseX : 1024, h->objBaseY = h->objBaseY ? h->objBaseY : 1024;
			} else if (op == (two ? 0x04 : 0xB0)) {
				// G_SELECT_DL: the list (its halves in both commands) runs when the state word doesn't
				// already hold flag, which it then does.
				uint32_t const sid = (h->half0w0 >> 16) & 12, flag = h->half0w1, mask = w1;
				uint32_t* status = &h->objStatus[sid >> 2];
				if ((*status & mask) != flag) {
					*status = (*status & ~mask) | (flag & mask);
					if (!((w0 >> 16) & 0xFF) && sp < DL_DEPTH) {
						stack[sp++] = next;
					}
					next = hleAddress(h, (w0 & 0xFFFF) << 16 | (h->half0w0 & 0xFFFF));
				}
			} else if ((two ? op == 0xDB && ((w0 >> 16) & 0xFF) == 8 : op == 0xBC && (w0 & 0xFF) == 8)) {
				// G_MW_GENSTAT: a state word set.
				h->objStatus[((two ? w0 & 0xFFFF : (w0 >> 8) & 0xFFFF) >> 2) & 3] = w1;
			} else {
				handled = false;
			}
			if (!drawn) {
				snprintf(h->why, sizeof(h->why), "S2DEX%s rotated sprite", two ? "2" : "");
				reject(h);
				return;
			}
			if (handled) {
				pc = next;
				continue;
			}
			// The 3D microcodes' geometry mode and texture commands: S2DEX has nothing they set.
			if (two ? op == 0xD7 || op == 0xD9 : op == 0xB6 || op == 0xB7 || op == 0xBB) {
				pc = next;
				continue;
			}
			bool const shared = two ? op == 0x00 || (op >= 0xDB && op <= 0xDF && op != 0xDC) || op == 0xE1 || op == 0xE2 || op == 0xE3
			                        : op == 0x00 || op == 0x06 || op == 0xAF || op == 0xB4 || op == 0xB8 || op == 0xB9 || op == 0xBA || op == 0xBC || op == 0xC0;
			if (!shared) {
				snprintf(h->why, sizeof(h->why), "S2DEX%s op %02X", two ? "2" : "", op);
				reject(h);
				return;
			}
		}
		// The modules' changes to the list's commands.
		if (hooks) {
			struct HleCommand c = { .pc = pc, .w0 = w0, .w1 = w1, .next = next, .countedReturn = countedReturn, .counted = counted };
			if (hleCommand(n, h, &c)) {
				if (c.stop) {
					return;
				}
				counted = c.counted, countedReturn = c.countedReturn, next = c.next;
				if (c.end) {
					if (sp == 0) {
						return;
					}
					next = stack[--sp];
				}
				pc = next;
				continue;
			}
		}
		if (f3dex2) {
			switch (op) {
			case 0x00:
				hleEmit(n, h, 0);
				break;
			case 0x01: {
				int count = (w0 >> 12) & 0xFF, last = (w0 >> 1) & 0x7F;
				loadVertices(n, h, w1, last - count, count);
				break;
			}
			case 0x03:
				cullOrEnd(h, (w0 & 0xFFFF) / 2, (w1 & 0xFFFF) / 2, &end);
				break;
			case 0x04:
				if (hleBranchZ(h, ((w0 >> 1) & 0x7FF) % VERTICES, w1)) {
					next = hleAddress(h, h->half1);
				}
				break;
			case 0x05:
				drawTriangle(n, h, ((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
				break;
			case 0x06:
			case 0x07:
				// The microcode sends the second triangle first.
				drawTriangle(n, h, ((w1 >> 16) & 0xFF) / 2, ((w1 >> 8) & 0xFF) / 2, (w1 & 0xFF) / 2);
				drawTriangle(n, h, ((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
				break;
			case 0xD7:
				h->texScaleS = (w1 >> 16) / 65536.0f, h->texScaleT = (w1 & 0xFFFF) / 65536.0f;
				h->texLevel = (w0 >> 11) & 7, h->texTile = (w0 >> 8) & 7, h->texOn = (w0 >> 1) & 1;
				break;
			case 0xD8:
				popMatrix(h, (int) (w1 / 64));
				break;
			case 0xD9:
				setGeometry(h, ~(w0 & 0xFFFFFF), w1, true);
				break;
			case 0xDA: {
				int p = (w0 & 0xFF) ^ 1;
				matrix(n, h, w1, p & 4, p & 2, p & 1);
				break;
			}
			case 0xDB: {
				int index = (w0 >> 16) & 0xFF, offset = w0 & 0xFFFF;
				if (index == 0) {
					insertMatrix(h, offset, w1);
				} else if (index == 2) {
					int const l = (int) (w1 / 24);
					h->lights = l > LIGHTS ? LIGHTS : l;
				} else if (index == 0x0A && offset % 24 == 0) {
					setLightColor(h, offset / 24, w1);
				} else if (index == 4) {
					clipWord(h, offset, w1);
				} else if (index == 6) {
					h->segments[(offset / 4) & 15] = w1 & 0xFFFFFF;
				} else if (index == 8) {
					h->fogMul = (int16_t) (w1 >> 16), h->fogOffset = (int16_t) w1;
				}
				break;
			}
			case 0xDC: {
				int index = w0 & 0xFF, offset = ((w0 >> 8) & 0xFF) * 8;
				uint32_t a = hleAddress(h, w1);
				if (index == 8) {
					viewport(n, h, a);
				} else if (index == 14) {
					// gSPForceMatrix: the combined matrix itself, until the next matrix command.
					readMatrix(n, a, h->mvp);
				} else if (index == 10) {
					int const l = offset / 24;
					if (l < 2) {
						readLookat(n, h, a, l);
					} else {
						readLight(n, h, a, l - 2);
					}
				}
				break;
			}
			case 0xD6:
				h->dmaIo = hleAddress(h, w1);
				break;
			case 0xDE:
				if (!((w0 >> 16) & 0xFF) && sp < DL_DEPTH) {
					stack[sp++] = next;
				} else if (hleAddress(h, w1) == pc) {
					h->waiting = true, h->waitPc = pc, h->sp = sp;
					return;
				}
				next = hleAddress(h, w1);
				break;
			case 0x02:
				modifyVertex(h, (int) (w0 & 0xFFFF) / 2, (w0 >> 16) & 0xFF, w1);
				break;
			case 0xD5:
				if (counted < 0) {
					counted = w0 & 0xFF;
					countedReturn = next;
					next = hleAddress(h, w1);
				}
				break;
			case 0xDF:
				end = true;
				break;
			case 0xE1:
				h->half1 = w1;
				break;
			case 0xDD:
				if (!loadMicrocode(n, h, w1, (w0 & 0xFFFF) + 1)) {
					return;
				}
				f3dex2 = h->family == FAMILY_F3DEX2 || h->family == FAMILY_S2DEX2, f3dex = h->family == FAMILY_F3DEX || h->family == FAMILY_S2DEX;
				hooks = hleHooksCommands(h);
				break;
			case 0xE2:
			case 0xE3:
				// The mask as the microcode makes it: the top bit shifted right by len - 1, with sign,
				// then by 32 - shift - len (shift and len give no mask past bit 0).
				otherModeMask(n, h, op == 0xE3, (uint32_t) ((int32_t) 0x80000000 >> (w0 & 31)) >> ((w0 >> 8) & 31), w1);
				break;
			}
		} else {
			int scale = f3dex ? 2 : 10;
			switch (op) {
			case 0xC0:
				hleEmit(n, h, 0);
				break;
			case 0x01: {
				int p = (w0 >> 16) & 0xFF;
				matrix(n, h, w1, p & 1, p & 2, p & 4);
				break;
			}
			case 0x03: {
				int index = (w0 >> 16) & 0xFF;
				uint32_t a = hleAddress(h, w1);
				if (index == 0x80) {
					viewport(n, h, a);
				} else if (index == 0x9E) {
					// gSPForceMatrix sends the combined matrix in four parts from one place; the first
					// takes all of it, until the next matrix command.
					readMatrix(n, a, h->mvp);
				} else if (index == 0x82 || index == 0x84) {
					readLookat(n, h, a, index == 0x84 ? 0 : 1);
				} else if (index >= 0x86 && index <= 0x94) {
					readLight(n, h, a, (index - 0x86) / 2);
				}
				break;
			}
			case 0x04:
				if (f3dex) {
					loadVertices(n, h, w1, ((w0 >> 16) & 0xFF) / 2, (w0 >> 10) & 0x3F);
				} else {
					loadVertices(n, h, w1, (w0 >> 16) & 0xF, ((w0 >> 20) & 0xF) + 1);
				}
				break;
			case 0x09:
				if (h->family == FAMILY_F3D) {
					h->sprite = hleAddress(h, w1);
					h->spriteMode = true;
					h->spriteScaleX = h->spriteScaleY = 1;
					h->spriteFlipS = h->spriteFlipT = false;
					// The older 32-byte sprite draws at once: after the uSprite fields its scales
					// (5.10), first S and T, and x and y (10.2).
					if ((w0 & 0xFFFF) == 0x20) {
						uint32_t a = h->sprite, w16 = hleRd32(n, a + 16), w20 = hleRd32(n, a + 20), w24 = hleRd32(n, a + 24), w28 = hleRd32(n, a + 28);
						h->spriteScaleX = (w16 >> 16) ? (w16 >> 16) / 1024.0f : 1, h->spriteScaleY = (w16 & 0xFFFF) ? (w16 & 0xFFFF) / 1024.0f : 1;
						spriteDraw(n, h, (int16_t) w20, (int16_t) (w24 >> 16), (int16_t) w24, (int16_t) (w28 >> 16), true);
						h->spriteMode = false;
					}
				}
				break;
			case 0x06:
				if (!((w0 >> 16) & 0xFF) && sp < DL_DEPTH) {
					stack[sp++] = next;
				} else if (hleAddress(h, w1) == pc) {
					h->waiting = true, h->waitPc = pc, h->sp = sp;
					return;
				}
				next = hleAddress(h, w1);
				break;
			case 0xB0:
				if (f3dex && screenDepth(h, &h->v[((w0 >> 1) & 0x7FF) % VERTICES]) <= (float) (int32_t) w1 / 65536.0f) {
					next = hleAddress(h, h->half1);
				}
				break;
			case 0xB1:
				if (f3dex) {
					drawTriangle(n, h, ((w0 >> 16) & 0xFF) / 2, ((w0 >> 8) & 0xFF) / 2, (w0 & 0xFF) / 2);
					drawTriangle(n, h, ((w1 >> 16) & 0xFF) / 2, ((w1 >> 8) & 0xFF) / 2, (w1 & 0xFF) / 2);
				}
				break;
			case 0xB4:
				h->half1 = w1;
				break;
			case 0xB3:
				// Fast3D's G_RDPHALF_2 and G_RDPHALF_CONT send both halves to the RDP.
				if (!f3dex && !f3dex2) {
					hleEmit(n, h, (uint64_t) h->half1 << 32 | w1);
				}
				break;
			case 0xB2:
				// F3DEX's G_MODIFYVTX.
				if (f3dex) {
					modifyVertex(h, (int) (w0 & 0xFFFF) / 2, (w0 >> 16) & 0xFF, w1);
				} else if (!f3dex2) {
					hleEmit(n, h, (uint64_t) h->half1 << 32 | w1);
				}
				break;
			case 0xAF:
				// Fast3D has no G_LOAD_UCODE: its microcode passes over the command.
				if (h->family == FAMILY_F3D) {
					break;
				}
				if (!loadMicrocode(n, h, w1, (w0 & 0xFFFF) + 1)) {
					return;
				}
				f3dex2 = h->family == FAMILY_F3DEX2 || h->family == FAMILY_S2DEX2, f3dex = h->family == FAMILY_F3DEX || h->family == FAMILY_S2DEX;
				hooks = hleHooksCommands(h);
				break;
			case 0xB5:
				// F3DEX's G_QUAD.
				if (f3dex) {
					int v0 = ((w1 >> 24) & 0xFF) / scale, v1 = ((w1 >> 16) & 0xFF) / scale, v2 = ((w1 >> 8) & 0xFF) / scale, v3 = (w1 & 0xFF) / scale;
					drawTriangle(n, h, v0, v1, v2);
					drawTriangle(n, h, v0, v2, v3);
				}
				break;
			case 0xB6:
				setGeometry(h, w1, 0, false);
				break;
			case 0xB7:
				setGeometry(h, 0, w1, false);
				break;
			case 0xB8:
				end = true;
				break;
			case 0xB9:
			case 0xBA:
				otherMode(n, h, op == 0xBA, (w0 >> 8) & 0xFF, w0 & 0xFF, w1);
				break;
			case 0xBB:
				h->texScaleS = (w1 >> 16) / 65536.0f, h->texScaleT = (w1 & 0xFFFF) / 65536.0f;
				h->texLevel = (w0 >> 11) & 7, h->texTile = (w0 >> 8) & 7, h->texOn = w0 & 0xFF;
				break;
			case 0xBC: {
				int index = w0 & 0xFF, offset = (w0 >> 8) & 0xFFFF;
				if (index == 0) {
					insertMatrix(h, offset, w1);
				} else if (index == 2) {
					int l = (int) (((w1 - 0x80000000u) >> 5) - 1);
					h->lights = l < 0 ? 0 : l > LIGHTS ? LIGHTS : l;
				} else if (index == 4) {
					clipWord(h, offset, w1);
				} else if (index == 6) {
					h->segments[(offset / 4) & 15] = w1 & 0xFFFFFF;
				} else if (index == 8) {
					h->fogMul = (int16_t) (w1 >> 16), h->fogOffset = (int16_t) w1;
				} else if (index == 0x0A && offset % 32 == 0) {
					setLightColor(h, offset / 32, w1);
				} else if (index == 0x0C) {
					modifyVertex(h, offset / 40, offset % 40, w1);
				}
				break;
			}
			case 0xBD:
				if (h->spriteMode) {
					uint32_t w16 = hleRd32(n, h->sprite + 16);
					spriteDraw(n, h, (int16_t) (w16 >> 16), (int16_t) w16, (int16_t) (w1 >> 16), (int16_t) w1, false);
					h->spriteMode = false;
				} else {
					popMatrix(h, 1);
				}
				break;
			case 0xBE:
				if (h->spriteMode) {
					h->spriteScaleX = (w1 >> 16) ? (w1 >> 16) / 1024.0f : 1, h->spriteScaleY = (w1 & 0xFFFF) ? (w1 & 0xFFFF) / 1024.0f : 1;
					h->spriteFlipS = (w0 >> 8) & 0xFF, h->spriteFlipT = w0 & 0xFF;
				} else {
					// Fast3D's end is one past the last vertex, F3DEX's the last.
					cullOrEnd(h, (w0 & 0xFFFF) / (f3dex ? 2 : scale * 4), (w1 & 0xFFFF) / (f3dex ? 2 : scale * 4) - !f3dex, &end);
				}
				break;
			case 0xBF:
				// Fast3D's indices are vertex numbers times 10: other ones are another microcode's. A few
				// (a hack's slip, read from the middle of a vertex) are left out.
				if (!f3dex && (((w1 >> 16) & 0xFF) % scale || ((w1 >> 8) & 0xFF) % scale || (w1 & 0xFF) % scale)) {
					if (++h->oddTriangles <= 4) {
						break;
					}
					snprintf(h->why, sizeof(h->why), "Fast3D-like %08x", h->ucode);
					reject(h);
					return;
				}
				drawTriangle(n, h, ((w1 >> 16) & 0xFF) / scale, ((w1 >> 8) & 0xFF) / scale, (w1 & 0xFF) / scale);
				break;
			}
		}
		if (end) {
			if (sp == 0) {
				return;
			}
			next = stack[--sp];
		}
		pc = next;
	}
}

// The name in a microcode's ID string: "RSP Gfx ucode NAME", or a tag in place of "ucode" (as in
// "RSP Gfx[Safe] S2DEX").
static const char* gfxName(const char* text) {
	const char* id = strstr(text, "RSP Gfx");
	const char* name = id && (id[7] == ' ' || id[7] == '[') ? strchr(id + 8, ' ') : NULL;
	return name ? name + 1 : NULL;
}

// The name a microcode's data gives, where a patch blanked it (a fan translation, a ROM hack), known
// by the hash of its first code.
static const char* knownName(struct N64* n, uint32_t code) {
	uint32_t hash = 2166136261u;
	for (uint32_t i = 0; i < 1024; ++i) {
		hash = (hash ^ n->rdram[(code + i) & (RDRAM_SIZE - 1)]) * 16777619u;
	}
	static const struct {
		uint32_t hash;
		const char* name;
	} known[] = {
		{ 0x732CC90Fu, "RSP Gfx ucode F3DZEX.NoN  fifo 2.08J Yoshitaka Yasumoto/Kawasedo 1999." },
		{ 0xCDD276A8u, "RSP SW Version: 2.0G, 09-30-96" },
		{ 0xF5216367u, "RSP Gfx ucode F3DEX       fifo 2.08  Yoshitaka Yasumoto 1999 Nintendo." },
	};
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); ++i) {
		if (known[i].hash == hash) {
			return known[i].name;
		}
	}
	return NULL;
}

// The microcode family from the first ID string in its data (the block may run on into the next
// microcode's data, and its string).
// A microcode by the name its data gives (a Fast3D or F3DEX family line), else by the hash of its
// first code.
static void ucodeName(struct N64* n, uint32_t code, uint32_t data, uint32_t dataSize, char* out, size_t size) {
	char text[0x1001];
	uint32_t length = dataSize < 0x1000 ? dataSize : 0x1000;
	for (uint32_t i = 0; i < length; ++i) {
		uint8_t c = n->rdram[(data + i) & (RDRAM_SIZE - 1)];
		text[i] = c >= 32 && c < 127 ? (char) c : ' ';
	}
	text[length] = 0;
	const char* name = gfxName(text) ? strstr(text, "RSP Gfx") : strstr(text, "RSP SW Version");
	if (!name) {
		name = knownName(n, code);
	}
	if (name) {
		snprintf(out, size, "%.*s", (int) (size - 1), name);
		return;
	}
	uint32_t hash = 2166136261u;
	for (uint32_t i = 0; i < 1024; ++i) {
		hash = (hash ^ n->rdram[(code + i) & (RDRAM_SIZE - 1)]) * 16777619u;
	}
	snprintf(out, size, "unnamed %08x", hash);
}

// The graphics task's microcode, and why HLE left it to the RSP when it did.
void hleUcodeName(struct N64* n, char* out, size_t size) {
	const uint8_t* task = &n->sp.mem[0xFC0];
	if (n->hle && n->hle->rejectedNow && n->hle->why[0]) {
		snprintf(out, size, "%s", n->hle->why);
		return;
	}
	ucodeName(n, be32(task + 0x10) & 0xFFFFFF, be32(task + 0x18) & 0xFFFFFF, be32(task + 0x1C), out, size);
}

// The NoN microcodes, the clip ratios their data starts with, and the modules' flags, by name.
static void ucodeFlags(struct N64* n, struct UcodeSeen* s, uint32_t code, uint32_t data, uint32_t size) {
	char text[48];
	ucodeName(n, code, data, size, text, sizeof(text));
	const char* name = gfxName(text);
	s->flags = name ? hleNamedFlags(name) : 0;
	s->noNear = name && strstr(name, ".NoN");
	clipPlanes(s, size < 0x1000 ? size : 0x1000, name);
}

static int family(struct N64* n, uint32_t code, uint32_t data, uint32_t size);

static bool sameBytes(const struct N64* n, uint32_t addr, const uint8_t* bytes, uint32_t length) {
	addr &= RDRAM_SIZE - 1;
	if (addr + length <= RDRAM_SIZE) {
		return !memcmp(&n->rdram[addr], bytes, length);
	}
	for (uint32_t i = 0; i < length; ++i) {
		if (n->rdram[(addr + i) & (RDRAM_SIZE - 1)] != bytes[i]) {
			return false;
		}
	}
	return true;
}

// The clip ratios an F3DEX 1.x microcode (F3DEX, F3DLX, F3DLP) starts with: its data holds the clip
// planes at 0x70 as (x, y, z, w) weights of a vertex inside when their sum is not negative: -x
// (1, 0, 0, ratio), -y (0, 1, 0, ratio), +x (1, 0, 0, -ratio), +y (0, 1, 0, -ratio), where G_MW_CLIP's
// words land (their low halves, at 0x76, 0x7E, 0x86 and 0x8E), and its vertices' guard band is w
// times the -x plane's ratio. Most builds start with ratio 2; a 1997 racer's F3DLX starts with 1, so
// its triangles end at the screen's edges and none reach past its color image. Fast3D's data and the
// others' are laid out otherwise, and the .Rej builds reject what they would clip: 2 for them.
static void clipPlanes(struct UcodeSeen* s, uint32_t length, const char* name) {
	s->clip[0] = s->clip[1] = s->clip[2] = s->clip[3] = 2;
	if (s->family != FAMILY_F3DEX || length < 0x90 || (name && strstr(name, ".Rej"))) {
		return;
	}
	int16_t h[16];
	for (int i = 0; i < 16; ++i) {
		h[i] = (int16_t) (s->bytes[0x70 + 2 * i] << 8 | s->bytes[0x70 + 2 * i + 1]);
	}
	static const int16_t xyz[12] = { 1, 0, 0, 0, 1, 0, 1, 0, 0, 0, 1, 0 };
	bool match = h[3] > 0 && h[7] > 0 && h[11] < 0 && h[15] < 0;
	for (int i = 0; i < 4 && match; ++i) {
		match = h[4 * i] == xyz[3 * i] && h[4 * i + 1] == xyz[3 * i + 1] && h[4 * i + 2] == xyz[3 * i + 2];
	}
	if (match) {
		s->clip[0] = h[3], s->clip[1] = h[7], s->clip[2] = -h[11], s->clip[3] = -h[15];
	}
}

static const struct UcodeSeen* ucodeSeen(struct N64* n, uint32_t code, uint32_t data, uint32_t size) {
	static _Thread_local struct UcodeSeen seen[4];
	static _Thread_local int count, next;
	uint32_t const length = size < 0x1000 ? size : 0x1000;
	for (int i = 0; i < count; ++i) {
		struct UcodeSeen* s = &seen[i];
		if (s->code == code && s->data == data && s->size == size && sameBytes(n, data, s->bytes, length) &&
		    sameBytes(n, code, s->bytes + length, 1024)) {
			return s;
		}
	}
	struct UcodeSeen* s = &seen[next];
	next = (next + 1) % 4, count += count < 4;
	s->code = code, s->data = data, s->size = size;
	for (uint32_t i = 0; i < length; ++i) {
		s->bytes[i] = n->rdram[(data + i) & (RDRAM_SIZE - 1)];
	}
	for (uint32_t i = 0; i < 1024; ++i) {
		s->bytes[length + i] = n->rdram[(code + i) & (RDRAM_SIZE - 1)];
	}
	s->family = family(n, code, data, size);
	ucodeFlags(n, s, code, data, size);
	return s;
}

static void useUcode(struct Hle* h, const struct UcodeSeen* s) {
	h->noNear = s->noNear;
	hleUseFlags(h, s->flags);
}

static int family(struct N64* n, uint32_t code, uint32_t data, uint32_t size) {
	if (size > 0x1000) {
		size = 0x1000;
	}
	char text[0x1001];
	for (uint32_t i = 0; i < size; ++i) {
		uint8_t c = n->rdram[(data + i) & (RDRAM_SIZE - 1)];
		text[i] = c >= 32 && c < 127 ? (char) c : ' ';
	}
	text[size] = 0;
	if (!strstr(text, "RSP Gfx") && !strstr(text, "RSP SW Version") && knownName(n, code)) {
		snprintf(text, sizeof(text), "%s", knownName(n, code));
	}
	const char* name = gfxName(text);
	const char* sw = strstr(text, "RSP SW Version");
	if (sw && (!name || sw < name)) {
		return FAMILY_F3D;
	}
	if (!name) {
		return FAMILY_NONE;
	}
	// The modules' names first.
	int const named = hleNamedFamily(name);
	if (named != FAMILY_NONE) {
		return named;
	}
	if (!strncmp(name, "S2DEX", 5) && (name[5] == ' ' || name[5] == '.' || name[5] == '_')) {
		for (const char* c = name; *c && c < name + 48; ++c) {
			if (c[0] == ' ' && c[1] >= '0' && c[1] <= '9' && c[2] == '.' && c[3] >= '0' && c[3] <= '9') {
				return c[1] >= '2' ? FAMILY_S2DEX2 : FAMILY_S2DEX;
			}
		}
		return FAMILY_S2DEX;
	}
	if ((!strncmp(name, "F3DEX2", 6) || !strncmp(name, "F3DZEX", 6) || !strncmp(name, "F3DLX2", 6) || !strncmp(name, "F3DLP2", 6) ||
	     !strncmp(name, "F3DFLX", 6) || !strncmp(name, "F3DPEX", 6)) &&
	    (name[6] == ' ' || name[6] == '.' || name[6] == '_')) {
		return FAMILY_F3DEX2;
	}
	if (strncmp(name, "F3DEX", 5) && strncmp(name, "F3DLX", 5) && strncmp(name, "F3DLP", 5)) {
		return FAMILY_NONE;
	}
	// Variants with their own names (F3DEX3, F3DEXBG...) are other microcodes.
	if (name[5] != ' ' && name[5] != '.' && name[5] != '_') {
		return FAMILY_NONE;
	}
	// F3DEX2's builds also call themselves F3DEX (F3DLX, F3DLP), with versions from 2.0; F3DEX's
	// are 0.x and 1.x.
	for (const char* c = name; *c && c < name + 48; ++c) {
		if (c[0] == ' ' && c[1] >= '0' && c[1] <= '9' && c[2] == '.' && c[3] >= '0' && c[3] <= '9') {
			return c[1] >= '2' ? FAMILY_F3DEX2 : FAMILY_F3DEX;
		}
	}
	return FAMILY_F3DEX;
}

// Runs the graphics task in DMEM at high level when its microcode is one of the known families;
// A task's list run (or run until it waits): the RSP's time for it, roughly. The RDP draws while
// the RSP makes its commands, so it can't be done before the RSP is; waiting, it looks again a
// little later.
// gb64's Game Boy picture processor (its rsp/ppu.s, MIT): the CPU signals each line's mode 2 (SIG1:
// the sprites) and mode 3 (SIG0: the line), or SIG2 to stop; each line goes to the output as 160
// palette indices (the background's 0-31, the sprites' 32-63).
enum { GB_COLOR = 1, GB_BG = 0x01, GB_OBJ = 0x02, GB_OBJ16 = 0x04, GB_BG_MAP = 0x08, GB_TILE_DATA = 0x10, GB_WINDOW = 0x20, GB_WINDOW_MAP = 0x40 };

static uint8_t gbLcdc(struct Hle* h) {
	return h->gbTask[14];
}

static bool gbColor(struct Hle* h) {
	return h->gbTask[13] & GB_COLOR;
}

static void gbRead(struct N64* n, uint8_t* to, uint32_t from, uint32_t length) {
	for (uint32_t i = 0; i < length; ++i) {
		to[i] = n->rdram[((from & 0xFFFFF8) + i) & (RDRAM_SIZE - 1)];
	}
}

// The next tile of the cache holds the tile at this offset (read again only when it held another).
static void gbRequestTile(struct N64* n, struct Hle* h, uint32_t tile) {
	int slot = h->gbTile++ & 31;
	if (h->gbTileIds[slot] != (uint16_t) tile) {
		h->gbTileIds[slot] = (uint16_t) tile;
		gbRead(n, h->gbTiles[slot], be32(&h->gbTask[8]) + tile, 16);
	}
}

// A tilemap row (and its attributes on the Game Boy Color).
static void gbPrecacheLine(struct N64* n, struct Hle* h, uint8_t* row, uint32_t y, uint8_t map) {
	uint32_t a = be32(&h->gbTask[8]) + 0x1800 + ((gbLcdc(h) & map) ? 0x400 : 0) + (y >> 3) * 32;
	gbRead(n, row, a, 32);
	if (gbColor(h)) {
		gbRead(n, row + 32, a + 0x2000, 32);
	}
}

static void gbPrecacheTiles(struct N64* n, struct Hle* h, const uint8_t* row, uint32_t x, uint32_t count) {
	for (; count; --count, x = (x + 1) & 31) {
		uint32_t at = (gbLcdc(h) & GB_TILE_DATA) ? 0 : 0x80;
		uint32_t tile = (((row[x] + at) & 0xFF) + at) << 4;
		uint8_t attr = row[32 + x];
		h->gbAttrs[h->gbAttr++ % 24] = attr;
		gbRequestTile(n, h, tile + ((attr & 8) << 10));
	}
}

// Bit x of a tile row's two planes (the first byte's the colour's low bit), flipped or not.
static int gbPixel(const uint8_t* row, int x, bool flip) {
	int b = flip ? x : 7 - x;
	return (row[0] >> b & 1) | (row[1] >> b & 1) << 1;
}

// The cached tiles drawn from pixel x on (the first one shifted left by shift), over the sprites.
static void gbTileLine(struct Hle* h, int x, int count, int y, int shift) {
	count += shift;
	int at = 8 + x - shift;
	uint8_t saved[8];
	memcpy(saved, &h->gbLine[at + count], 8);
	bool spritesFirst = gbColor(h) && !(gbLcdc(h) & GB_BG);
	for (; count > 0; count -= 8, at += 8) {
		uint8_t attr = h->gbAttrs[h->gbAttr++ % 24];
		const uint8_t* row = h->gbTiles[h->gbTile++ & 31] + ((attr & 0x40) ? 14 - 2 * y : 2 * y);
		for (int i = 0; i < 8; ++i) {
			int color = gbPixel(row, i, attr & 0x20);
			uint8_t bg = (uint8_t) (color | (attr & 7) << 2), was = h->gbLine[at + i], obj = was & 0x7F;
			uint8_t top = obj ? obj : bg;
			h->gbLine[at + i] = spritesFirst || !color || !((was & 0x80) | (attr & 0x80)) ? top : bg;
		}
	}
	memcpy(&h->gbLine[at + count], saved, 8);
}

static void gbSprites(struct Hle* h) {
	uint8_t ly = h->gbTask[15];
	for (const uint8_t* s = h->gbSprites; s < h->gbSprites + 160 && s[0]; s += 4) {
		int y = (ly - (s[0] - 16)) & 7;
		y = (s[3] & 0x40) ? 7 - y : y;
		uint8_t add = (uint8_t) ((gbColor(h) ? (s[3] & 7) << 2 : (s[3] & 0x10) >> 2) | (s[3] & 0x80) | 0x20);
		const uint8_t* row = h->gbTiles[h->gbTile++ & 31] + 2 * y;
		uint8_t* to = &h->gbLine[s[1]];
		for (int i = 0; i < 8; ++i) {
			int color = gbPixel(row, i, s[3] & 0x20);
			if (color && !to[i]) {
				to[i] = (uint8_t) (color | add);
			}
		}
	}
}

// Mode 2: the sprites read and the next line's (at most 10) kept, in x order but on the Game Boy Color.
static void gbMode2(struct N64* n, struct Hle* h) {
	gbRead(n, h->gbSprites, be32(&h->gbTask[4]) + 0xD0, 160);
	int height = (gbLcdc(h) & GB_OBJ16) ? 16 : 8, kept = 0;
	uint8_t* s = h->gbSprites;
	for (int i = 0; i < 40 && kept < 10; ++i) {
		int d = (int) h->gbLines - (s[4 * i] - 16);
		if (s[4 * i + 1] >= 168 || d < 0 || d >= height) {
			continue;
		}
		uint8_t sprite[4];
		memcpy(sprite, &s[4 * i], 4);
		int at = kept;
		if (!gbColor(h)) {
			for (at = 0; at < kept && sprite[1] >= s[4 * at + 1]; ++at) {
			}
			memmove(&s[4 * at + 4], &s[4 * at], (size_t) (4 * (kept - at)));
		}
		memcpy(&s[4 * at], sprite, 4);
		++kept;
	}
	memset(&s[4 * kept], 0, 4);
	++h->gbLines;
}

// Mode 3, after the task's data was read at its start: the line drawn and written out; true when
// it was the last.
static bool gbMode3(struct N64* n, struct Hle* h) {
	uint8_t lcdc = gbLcdc(h), ly = h->gbTask[15], scy = h->gbTask[16], scx = h->gbTask[17], wy = h->gbTask[18], wx = h->gbTask[19];
	gbPrecacheLine(n, h, h->gbMap, (uint8_t) (ly + scy), GB_BG_MAP);
	h->gbTile = h->gbAttr = 0;
	if (!(lcdc & GB_OBJ)) {
		memset(h->gbSprites, 0, 4);
	}
	for (const uint8_t* s = h->gbSprites; be32(s); s += 4) {
		uint32_t tile = s[2];
		if (lcdc & GB_OBJ16) {
			tile = (tile & 0xFE) ^ (((ly - (s[0] - 16)) & 8) >> 3) ^ ((s[3] & 0x40) >> 6);
		}
		gbRequestTile(n, h, (tile << 4) + (gbColor(h) && (s[3] & 8) ? 0x2000 : 0));
	}
	int window = 160;
	uint32_t windowY = h->gbWindowY;
	if ((lcdc & GB_WINDOW) && wy <= ly && wx - 7 < 160) {
		window = wx - 7;
		++h->gbWindowY;
		gbPrecacheLine(n, h, h->gbWindow, windowY, GB_WINDOW_MAP);
	}
	if (window > 0) {
		uint32_t count = ((scx + (uint32_t) window - 1) >> 3) - (scx >> 3) + 1;
		if ((lcdc & GB_BG) || gbColor(h)) {
			gbPrecacheTiles(n, h, h->gbMap, scx >> 3, count);
		} else {
			for (; count; --count) {
				int slot = h->gbTile++ & 31;
				memset(h->gbTiles[slot], 0, 16);
				h->gbTileIds[slot] = 0xFFFF;
			}
		}
	}
	if (window < 160) {
		gbPrecacheTiles(n, h, h->gbWindow, 0, ((159 - (uint32_t) window) >> 3) + 1);
	}
	n->sp.status &= ~(uint32_t) (SIG0 | SIG1);
	h->gbTile = h->gbAttr = 0;
	gbSprites(h);
	if (window > 0) {
		gbTileLine(h, 0, window, (ly + scy) & 7, scx & 7);
	}
	if (window < 160) {
		gbTileLine(h, window, 160 - window, windowY & 7, 0);
	}
	uint32_t to = (be32(h->gbTask) + ly * 160u) & 0xFFFFF8;
	n64RdramWrite(n, to, 160);
	for (int i = 0; i < 160; ++i) {
		n->rdram[(to + (uint32_t) i) & (RDRAM_SIZE - 1)] = h->gbLine[8 + i];
	}
	return ly == 143;
}

// The RSP's time for mode 2, and for mode 3 up to its clearing the signals (measured, CPU cycles):
// the CPU's handshake counts on it (its next mode 3 signal often comes while the RSP is busy).
enum { GB_MODE2_TIME = 1400, GB_MODE3_TIME = 1450 };
enum { GB_WAIT_MODE2, GB_MODE2, GB_WAIT_MODE3, GB_MODE3 };

// What the signals ask for, done as the RSP would by now; the task ends at the last line or SIG2
// (its wait counts written to the task's performance words, here each wait counted once).
static void gbRun(struct N64* n, struct Hle* h) {
	while (n->cycles >= h->gbReadyAt) {
		if ((h->gbState == GB_WAIT_MODE2 || h->gbState == GB_WAIT_MODE3) && (n->sp.status & SIG2)) {
			break;
		}
		if (h->gbState == GB_WAIT_MODE2 && (n->sp.status & SIG1)) {
			gbMode2(n, h);
			h->gbState = GB_MODE2, h->gbReadyAt = n->cycles + GB_MODE2_TIME;
		} else if (h->gbState == GB_MODE2) {
			h->gbState = GB_WAIT_MODE3;
		} else if (h->gbState == GB_WAIT_MODE3 && (n->sp.status & SIG0)) {
			gbRead(n, h->gbTask, h->gbData, 24);
			h->gbState = GB_MODE3, h->gbReadyAt = n->cycles + GB_MODE3_TIME;
		} else if (h->gbState == GB_MODE3) {
			if (gbMode3(n, h)) {
				break;
			}
			memset(&h->gbLine[8], 0, 160);
			h->gbState = GB_WAIT_MODE2;
		} else {
			n->sp.hleDoneAt = n->cycles + (1 << 20);
			return;
		}
	}
	if (n->cycles < h->gbReadyAt) {
		n->sp.hleDoneAt = h->gbReadyAt;
		return;
	}
	uint32_t perf = be32(&h->gbTask[20]) & 0xFFFFF8;
	n64RdramWrite(n, perf, 8);
	for (int i = 0; i < 8; ++i) {
		n->rdram[(perf + (uint32_t) i) & (RDRAM_SIZE - 1)] = (uint8_t) (h->gbLines >> (8 * (3 - (i & 3))));
	}
	h->waiting = false;
	n->sp.hleDoneAt = n->cycles + 2048;
}

static void gbStart(struct N64* n, struct Hle* h) {
	h->gbData = be32(&n->sp.mem[0xFF0]) & 0xFFFFFF;
	gbRead(n, h->gbTask, h->gbData, 24);
	memset(h->gbTileIds, 0xFF, sizeof(h->gbTileIds));
	memset(h->gbAttrs, 0, sizeof(h->gbAttrs));
	memset(h->gbMap, 0, sizeof(h->gbMap));
	memset(h->gbWindow, 0, sizeof(h->gbWindow));
	memset(h->gbLine, 0, sizeof(h->gbLine));
	h->gbLines = h->gbWindowY = 0;
	h->gbState = GB_WAIT_MODE2, h->gbReadyAt = 0;
	h->waiting = true;
	gbRun(n, h);
}

static void finishTask(struct N64* n, struct Hle* h) {
	if (!h->dry && h->waiting && h->family == FAMILY_ZSORTB) {
		// Waiting on a signal: the CPU's write of it brings the task back (hleSignalled).
		n->sp.hleDoneAt = n->cycles + (1 << 20);
	} else if (!h->dry && h->waiting) {
		n->sp.hleDoneAt = n->cycles + 2048;
	} else if (!h->dry) {
		uint64_t const span = 4096 + (hleCosted(n, h) ? 1 : 64) * (uint64_t) h->timeCount;
		if (rspThreadOn()) {
			rspThreadHleSpan(n, span);
		} else {
			n->sp.hleDoneAt = n->cycles + span;
		}
	}
	bool const waiting = h->waiting;
	flush(n, h, !h->dry);
	if (!h->dry && !n->skip.hleSkipping && h->taskTriangles) {
		h->sentShare = (float) h->taskSent / (float) h->taskTriangles;
	}
	h->taskTriangles = h->taskSent = 0;
	// A task that waits or stalls keeps its time for when it ends.
	h->timeCount = !hleCosted(n, h) ? h->count : waiting || h->stalled ? h->timeCount : 0;
	if (h->stalled) {
		n->sp.hleDoneAt = n->cycles + 2048;
	} else if (!h->dry && !h->waiting && !rspThreadOn()) {
		n->dp.busyUntil = n->dp.busyUntil > n->sp.hleDoneAt ? n->dp.busyUntil : n->sp.hleDoneAt;
	}
}

// A graphics task drawn here gives way when the scheduler asks it to yield (signal 0), as its
// microcode would at its next command.
static void yieldIfAsked(struct N64* n, struct Hle* h) {
	if (h && (n->sp.status & 0x80) && !h->yielding && !h->waiting && !h->stalled && n->sp.hleDoneAt > n->cycles + 4096 &&
	    be32(&n->sp.mem[0xFC0]) == 1 && be32(&n->sp.mem[0xFF8])) {
		h->yielding = true;
		h->yieldLeft = n->sp.hleDoneAt - n->cycles;
		n->sp.hleDoneAt = n->cycles + 4096;
		n64Event(n, n->sp.hleDoneAt);
	}
}

void hleSignalled(struct N64* n) {
	struct Hle* h = n->hle;
	yieldIfAsked(n, h);
	// The picture processor, when not busy, answers at once.
	if (n->hle && n->hle->family == FAMILY_GBPPU && n->hle->waiting && n->sp.hleDoneAt && n->cycles >= n->hle->gbReadyAt) {
		gbRun(n, n->hle);
		n64Event(n, n->sp.hleDoneAt);
		return;
	}
	if (n->hle && n->hle->family == FAMILY_ZSORTB && n->hle->waiting && n->sp.hleDoneAt > n->cycles) {
		n->sp.hleDoneAt = n->cycles;
		n64Event(n, n->cycles);
	}
}

void hleRspTask(struct N64* n) {
	if (n->hle && be32(&n->sp.mem[0xFC0]) == 1) {
		n->hle->rspList = be32(&n->sp.mem[0xFF0]) & 0xFFFFFF;
	}
}

// The status bits a task run here ends with: yielded (signal 1) or done (signal 2), halted at a break.
uint32_t hleTaskEnd(struct N64* n) {
	if (n->hle && n->hle->yielding) {
		n->hle->yielding = false;
		return 0x103;
	}
	return 0x203;
}

bool hleWaiting(struct N64* n) {
	return n->hle && (n->hle->waiting || n->hle->stalled);
}

// A waiting task looks at the command it waits on again, and goes on when the CPU changed it.
void hleResume(struct N64* n) {
	struct Hle* h = n->hle;
	if (h->stalled) {
		// Asked to yield while it waited on the frozen RDP: it gives way now, as its microcode would
		// at the next command, rather than running on to its end with the request still up (a 1998 3D
		// platformer's scheduler then stalls a third of a second and shows its debug timer).
		finishTask(n, h);
		yieldIfAsked(n, h);
		return;
	}
	if (h->family == FAMILY_GBPPU) {
		gbRun(n, h);
		return;
	}
	if (h->family == FAMILY_ZSORTB) {
		hleZsortResume(n, h);
		finishTask(n, h);
		return;
	}
	if (hleRd32(n, h->waitPc) >> 24 == (h->family == FAMILY_F3DEX2 ? 0xDE : 0x06) && hleAddress(h, hleRd32(n, h->waitPc + 4)) == h->waitPc) {
		n->sp.hleDoneAt = n->cycles + 2048;
		return;
	}
	runList(n, h, h->waitPc);
	finishTask(n, h);
}

// false leaves it to the RSP. Dry, it only counts the RDP commands it would send.
// The hash microcodes are known by: the task's first 1 KB of code.
uint32_t hleUcodeHash(struct N64* n) {
	uint32_t code = be32(&n->sp.mem[0xFD0]) & 0xFFFFFF, ucode = 2166136261u;
	for (uint32_t i = 0; i < 1024; ++i) {
		ucode = (ucode ^ n->rdram[(code + i) & (RDRAM_SIZE - 1)]) * 16777619u;
	}
	return ucode;
}

// MLE: the graphics task the RSP hasn't finished in a second (a list its microcode can't run, made
// for emulators' high-level graphics) runs at high level from its start, and so does its microcode
// from then on.
void hleTakeOver(struct N64* n) {
	n->sp.gfxSince = 0;
	// Not one high level doesn't run, nor one meant to run on (a Game Boy PPU's).
	uint8_t running[64];
	memcpy(running, &n->sp.mem[0xFC0], sizeof(running));
	memcpy(&n->sp.mem[0xFC0], n->sp.gfxTask, sizeof(n->sp.gfxTask));
	if (!hleGraphics(n, true) || n->hle->family == FAMILY_GBPPU) {
		memcpy(&n->sp.mem[0xFC0], running, sizeof(running));
		return;
	}
	if (n->sp.gfxHighCount < 4) {
		n->sp.gfxHigh[n->sp.gfxHighCount++] = hleUcodeHash(n);
	}
	if (hleGraphics(n, false)) {
		n64Event(n, n->sp.hleDoneAt);
	}
}

bool hleGraphics(struct N64* n, bool dry) {
	const uint8_t* task = &n->sp.mem[0xFC0];
	if (be32(task) != 1) {
		return false;
	}
	// A microcode rejected before runs on the RSP, its yielded tasks too.
	uint32_t code = be32(task + 0x10) & 0xFFFFFF, ucode = 2166136261u;
	for (uint32_t i = 0; i < 1024; ++i) {
		ucode = (ucode ^ n->rdram[(code + i) & (RDRAM_SIZE - 1)]) * 16777619u;
	}
	for (int i = 0; n->hle && i < n->hle->rejectedCount; ++i) {
		if (n->hle->rejected[i] == ucode) {
			// Rejected before: the report keeps why.
			n->hle->rejectedNow = true;
			return false;
		}
	}
	// A yielded task started again (its data is the yield buffer, which the microcode restores itself
	// from): one the RSP ran goes back to it; one run here drew all of it at its start, so it is done.
	uint32_t list = be32(task + 0x30) & 0xFFFFFF;
	if (be32(task + 4) & 1) {
		if (n->hle && n->hle->rspList != list && !dry) {
			n->sp.hleDoneAt = n->cycles + (n->hle->yieldLeft ? n->hle->yieldLeft : 4096);
			n->hle->yieldLeft = 0;
			return true;
		}
		return false;
	}
	uint32_t data = be32(task + 0x18) & 0xFFFFFF, dataSize = be32(task + 0x1C);
	const struct UcodeSeen* seen = ucodeSeen(n, code, data, dataSize);
	int f = seen->family;
	// Some Fast3D and F3DEX microcodes have no name either: known by their code (each matches the
	// microcode's pictures as that).
	if (f == FAMILY_NONE && (ucode == 0x6F15E8F7u || ucode == 0x112F868Fu)) {
		f = FAMILY_F3D;
	}
	if (f == FAMILY_NONE && ucode == 0x67E5A46Fu) {
		f = FAMILY_F3DEX;
	}
	// A second microcode one game carries with Fast3D's data isn't Fast3D: its tasks hand it a block
	// of addresses and counts, and it sends nothing to the RDP.
	if (f == FAMILY_F3D && ucode == 0xE429B556u) {
		f = FAMILY_NONE;
	}
	// gb64's Game Boy picture processor, all in its boot code.
	if (f == FAMILY_NONE && !code) {
		uint32_t boot = be32(task + 8) & 0xFFFFFF, bootHash = 2166136261u;
		for (uint32_t i = 0; i < be32(task + 12) && i < 0x1000; ++i) {
			bootHash = (bootHash ^ n->rdram[(boot + i) & (RDRAM_SIZE - 1)]) * 16777619u;
		}
		f = bootHash == 0x8856B8EFu ? FAMILY_GBPPU : f;
	}
	// Then the modules' microcodes known by their code.
	int const named = f;
	f = hleHashedFamily(ucode, f);
	if (f == FAMILY_NONE) {
		return false;
	}
	if (!n->hle) {
		n->hle = calloc(1, sizeof(struct Hle));
		if (!n->hle) {
			return false;
		}
	}
	struct Hle* h = n->hle;
	h->ucode = ucode;
	h->family = f;
	if (f == FAMILY_GBPPU) {
		if (dry) {
			return false;
		}
		gbStart(n, h);
		return true;
	}
	useUcode(h, seen);
	hleTaskStart(n, h, ucode, named);
	h->dry = dry;
	memset(h->segments, 0, sizeof(h->segments));
	memset(h->objStatus, 0, sizeof(h->objStatus));
	h->clipRatios[0] = seen->clip[0], h->clipRatios[1] = seen->clip[1], h->clipRatio = seen->clip[2], h->clipRatios[2] = seen->clip[3];
	const char* widescreen = n->settings ? n->settings("N64_WIDESCREEN") : getenv("N64_WIDESCREEN");
	h->squeeze = !widescreen ? 1 : !strcmp(widescreen, "16:9") ? 0.75f : !strcmp(widescreen, "16:10") ? 1 / 1.2f : 1;
	h->rectHalf = false;
	static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
	h->depth = 0;
	memcpy(h->modelview[0], identity, sizeof(identity));
	memcpy(h->projection, identity, sizeof(identity));
	updateMvp(h);
	h->geometry = 0;
	h->texOn = false;
	h->texScaleS = h->texScaleT = 1;
	h->lights = 1;
	// The lookat directions the microcodes' data starts with (texture generation without a lookat).
	static const float lookat[2][3] = { { 1, 0, 0 }, { 0, 1, 0 } };
	memcpy(h->lookat, lookat, sizeof(lookat));
	if (f == FAMILY_F3D || f == FAMILY_F3DEX) {
		defaultLights(n, h, data, dataSize);
	}
	// So do the other modes (the data's set-other-modes command).
	h->modeH = 0x080CFF, h->modeL = 0;
	h->spriteMode = false;
	h->count = 0;
	uint32_t fifoStart = be32(task + 0x28) & 0xFFFFFF, fifoEnd = be32(task + 0x2C) & 0xFFFFFF;
	bool fifo = fifoStart && !(fifoStart & 7) && fifoEnd > fifoStart && fifoEnd <= RDRAM_SIZE;
	h->fifoStart = fifo ? fifoStart : 0;
	h->fifoEnd = fifo ? fifoEnd & ~7u : 0;
	h->sp = 0;
	h->rejectedNow = false;
	h->oddTriangles = 0;
	h->why[0] = 0;
	h->objBaseX = h->objBaseY = 1024, h->objA = h->objD = 1, h->objB = h->objC = 0, h->objX = h->objY = 0;
	if (f == FAMILY_ZSORT || f == FAMILY_ZSORTB) {
		hleZsortTask(n, h, task, dry);
	} else if (f == FAMILY_TURBO3D || f == FAMILY_T3DUX) {
		hleTurbo3dTask(n, h, task, dry);
	} else if (f == FAMILY_F5A) {
		hleF5aTask(n, h, task, dry);
	} else if (f == FAMILY_F5B) {
		hleF5bTask(n, h, task, dry);
	} else {
		runList(n, h, hleAddress(h, be32(task + 0x30)));
	}
	if (h->rejectedNow) {
		// The RSP runs this task from the start (what the list made so far goes).
		h->count = 0;
		if (n->rdpGl) {
			glrQueueClear(n);
		}
		return false;
	}
	finishTask(n, h);
	if (!dry && h->rspList == list) {
		h->rspList = 0;
	}
	// Through without a FIFO or waits: the next tasks of this microcode may run on the RSP's thread.
	bool const plain = f == FAMILY_F3D || f == FAMILY_F3DEX || f == FAMILY_F3DEX2 || f == FAMILY_F3DIDX || f == FAMILY_S2DEX || f == FAMILY_S2DEX2;
	if (!dry && n->rspThread && !rspThreadOn() && plain && !h->waiting && !h->stalled) {
		rspThreadHleGood(n, ucode);
	}
	return true;
}

size_t hleStateSize(void) {
	return offsetof(struct Hle, squeeze);
}

// A state's copy of the HLE part, as saved: zsMem, a pointer into this process (which each ZSort
// task and ZSortB run sets again before using it: zsort.c), as zeros, so the same machine saves the
// same bytes whichever process or computer runs it.
void hleStateBlank(void* saved) {
	uint8_t* const none = NULL;
	memcpy((uint8_t*) saved + offsetof(struct Hle, zsMem), &none, sizeof(none));
}

// A state's HLE part (hleStateSize bytes, as saved) with its counts and indexes in what they count
// and index, for a task resumed from the state, a stalled one's list sent, and the next microcode
// looked up: the display list's call stack index, the modelview slot, the lights, ZSortB's list, the
// next vertex of the microcodes that load vertices after the last ones, the microcodes rejected,
// and the output list's words.
bool hleStateFits(const void* saved) {
#define SAVED(field, to) memcpy(&(to), (const uint8_t*) saved + offsetof(struct Hle, field), sizeof(((struct Hle*) 0)->field))
	int sp, depth, lights, zsbList, rareVertex, rejectedCount;
	size_t count;
	SAVED(sp, sp), SAVED(depth, depth), SAVED(lights, lights), SAVED(zsbList, zsbList);
	SAVED(rareVertex, rareVertex), SAVED(rejectedCount, rejectedCount), SAVED(count, count);
#undef SAVED
	return sp >= 0 && sp <= DL_DEPTH && depth >= 0 && depth < MATRICES && lights >= 0 && lights <= LIGHTS &&
	       (zsbList == 0 || zsbList == 1) && rareVertex >= 0 && rareVertex <= 1 << 30 && rejectedCount >= 0 &&
	       rejectedCount <= (int) (sizeof(((struct Hle*) 0)->rejected) / sizeof(uint32_t)) && count <= LIST_MAX;
}

size_t hleSize(void) {
	return sizeof(struct Hle);
}

// ---- For the modules (hle/hle.h): the core's own functions, which stay static so the core's calls
// to them compile as they did.

void hleFlush(struct N64* n, struct Hle* h, bool canStall) {
	flush(n, h, canStall);
}

void hleMultiply(float* out, const float* a, const float* b) {
	multiply(out, a, b);
}

void hleReadMatrix(struct N64* n, uint32_t a, float* m) {
	readMatrix(n, a, m);
}

void hleUpdateMvp(struct Hle* h) {
	updateMvp(h);
}

void hleMatrix(struct N64* n, struct Hle* h, uint32_t a, bool projection, bool load, bool push) {
	matrix(n, h, a, projection, load, push);
}

void hlePopMatrix(struct Hle* h, int count) {
	popMatrix(h, count);
}

void hleLoadVertices(struct N64* n, struct Hle* h, uint32_t a, int first, int count) {
	loadVertices(n, h, a, first, count);
}

void hleLightDirs(const struct Hle* h, float dirs[][3]) {
	lightDirs(h, dirs);
}

void hleVertexPosition(struct N64* n, const struct Hle* h, uint32_t a, struct Vertex* v) {
	position(n, mvpOf(h), a, v);
}

void hleVertexColour(struct N64* n, const struct Hle* h, struct Vertex* v, uint32_t ca, float dirs[][3], float* s, float* t) {
	colour(n, h, v, ca, dirs, s, t);
}

void hleVertexFinish(const struct Hle* h, struct Vertex* v, float s, float t) {
	finish(h, v, s, t);
}

void hleInsertMatrix(struct Hle* h, int where, uint32_t value) {
	insertMatrix(h, where, value);
}

void hleModifyVertex(struct Hle* h, int index, int where, uint32_t value) {
	modifyVertex(h, index, where, value);
}

void hleTriangle(struct N64* n, struct Hle* h, const struct ScreenVertex* a, const struct ScreenVertex* b, const struct ScreenVertex* c, const struct ScreenVertex* flat) {
	triangle(n, h, a, b, c, flat);
}

struct ScreenVertex hleProject(struct Hle* h, const struct Vertex* v) {
	return project(h, v);
}

struct Vertex hleLerp(const struct Vertex* a, const struct Vertex* b, float t) {
	return lerp(a, b, t);
}

void hleDrawTriangle(struct N64* n, struct Hle* h, int i0, int i1, int i2) {
	drawTriangle(n, h, i0, i1, i2);
}

void hleSetGeometry(struct Hle* h, uint32_t clear, uint32_t set, bool f3dex2) {
	setGeometry(h, clear, set, f3dex2);
}

void hleReadLight(struct N64* n, struct Hle* h, uint32_t a, int index) {
	readLight(n, h, a, index);
}

void hleReadLookat(struct N64* n, struct Hle* h, uint32_t a, int index) {
	readLookat(n, h, a, index);
}

void hleSetLightColor(struct Hle* h, int index, uint32_t rgb) {
	setLightColor(h, index, rgb);
}

void hleViewport(struct N64* n, struct Hle* h, uint32_t a) {
	viewport(n, h, a);
}

void hleOtherModeMask(struct N64* n, struct Hle* h, bool high, uint32_t mask, uint32_t bits) {
	otherModeMask(n, h, high, mask, bits);
}

void hleOtherMode(struct N64* n, struct Hle* h, bool high, int shift, int len, uint32_t bits) {
	otherMode(n, h, high, shift, len, bits);
}

uint32_t hleRdpCommand(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1) {
	return rdpCommand(n, h, pc, w0, w1);
}

void hleCullOrEnd(struct Hle* h, int first, int last, bool* end) {
	cullOrEnd(h, first, last, end);
}

void hleReject(struct Hle* h) {
	reject(h);
}
