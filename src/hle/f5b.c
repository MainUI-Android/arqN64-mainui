/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle.h"

// Factor 5's second graphics microcode (FAMILY_F5B), each task run whole. It keeps a 4 KB image of
// the RSP's DMEM (f5bDmem) and works on it as the microcode does: commands copy data into it, compute
// into it and read their inputs from it. Lists nest by levels (0 to DL_DEPTH), and a sub-list named
// in DMEM runs inside triangles, sprites and terrain cells. Terrain is two rows of vertices generated
// from height and colour data, then a walk over a mask of cells drawing a triangle each.
//
// Its float arithmetic is done at run time, in whatever rounding mode the game's FPU has set (some
// games leave it rounding toward zero): the module never sets or assumes the mode, and never uses a
// value worked out in advance (no tables such as hleUnit255, no reciprocals) in its place.

// A task's run: the current level, each level's program address, and whether the main list ended.
struct F5b {
	struct N64* n;
	struct Hle* h;
	bool dry, halted;
	int level;
	uint32_t pc[DL_DEPTH + 1];
};

static void runCommand(struct F5b* s);
static void runSublist(struct F5b* s);

// ---- DMEM

// f5bDmem keeps each aligned group of four bytes reversed: field byte i holds DMEM byte i ^ 3. A
// swapped read of n bytes at a (the way this microcode reads computed offsets) is then the n field
// bytes from a, little-endian; every offset wraps at 4096.
static inline uint32_t s8(const struct Hle* h, uint32_t a) {
	return h->f5bDmem[a & 0xFFF];
}

static inline uint32_t s16(const struct Hle* h, uint32_t a) {
	return h->f5bDmem[a & 0xFFF] | (uint32_t) h->f5bDmem[(a + 1) & 0xFFF] << 8;
}

static inline uint32_t s32(const struct Hle* h, uint32_t a) {
	const uint8_t* m = h->f5bDmem;
	return m[a & 0xFFF] | (uint32_t) m[(a + 1) & 0xFFF] << 8 | (uint32_t) m[(a + 2) & 0xFFF] << 16 | (uint32_t) m[(a + 3) & 0xFFF] << 24;
}

static inline void ws16(struct Hle* h, uint32_t a, uint32_t v) {
	h->f5bDmem[a & 0xFFF] = (uint8_t) v;
	h->f5bDmem[(a + 1) & 0xFFF] = (uint8_t) (v >> 8);
}

static inline void ws32(struct Hle* h, uint32_t a, uint32_t v) {
	h->f5bDmem[a & 0xFFF] = (uint8_t) v;
	h->f5bDmem[(a + 1) & 0xFFF] = (uint8_t) (v >> 8);
	h->f5bDmem[(a + 2) & 0xFFF] = (uint8_t) (v >> 16);
	h->f5bDmem[(a + 3) & 0xFFF] = (uint8_t) (v >> 24);
}

// DMEM as the RSP sees it: a byte, a big-endian half (a even) and a word (a a multiple of 4).
static inline uint32_t d8(const struct Hle* h, uint32_t a) {
	return h->f5bDmem[(a ^ 3) & 0xFFF];
}

static inline uint32_t d16(const struct Hle* h, uint32_t a) {
	return s16(h, a ^ 2);
}

static inline uint32_t d32(const struct Hle* h, uint32_t a) {
	return s32(h, a);
}

static inline void wd8(struct Hle* h, uint32_t a, uint32_t v) {
	h->f5bDmem[(a ^ 3) & 0xFFF] = (uint8_t) v;
}

static inline void wd16(struct Hle* h, uint32_t a, uint32_t v) {
	ws16(h, a ^ 2, v);
}

static inline void wd32(struct Hle* h, uint32_t a, uint32_t v) {
	ws32(h, a, v);
}

// A DMEM point: x, y and z the signed halves S16(a + 2), S16(a) and S16(a + 6) (for an aligned a,
// the big-endian x, y, z of an 8-byte vertex, its flag half after).
static inline void dmemPoint(const struct Hle* h, uint32_t a, int32_t* p) {
	p[0] = (int16_t) s16(h, a + 2);
	p[1] = (int16_t) s16(h, a);
	p[2] = (int16_t) s16(h, a + 6);
}

// Copies len bytes from RDRAM r into DMEM d, each byte address mirrored on both sides (a plain copy
// when both are aligned). Only the last 4096 bytes of a longer copy stay, so only those are copied.
static void copyIn(struct F5b* s, uint32_t r, uint32_t d, uint32_t len) {
	uint8_t* m = s->h->f5bDmem;
	const uint8_t* rd = s->n->rdram;
	for (uint32_t k = len > 0x1000 ? len - 0x1000 : 0; k < len; ++k) {
		m[(d + k) & 0xFFF] = rd[((r + k) ^ 3) & (RDRAM_SIZE - 1)];
	}
}

// Copies len bytes from DMEM d out to RDRAM r the same way; nothing when dry.
static void copyOut(struct F5b* s, uint32_t d, uint32_t r, uint32_t len) {
	if (s->dry || !len) {
		return;
	}
	n64RdramWrite(s->n, r & ~7u, len + 16);
	for (uint32_t k = 0; k < len; ++k) {
		s->n->rdram[((r + k) ^ 3) & (RDRAM_SIZE - 1)] = s->h->f5bDmem[(d + k) & 0xFFF];
	}
}

// ---- Vertices

// A vertex's position from integer x, y, z through matrix m, y negated after it is computed (unlike
// hleVertexPosition).
static void transform(const float* m, int32_t ix, int32_t iy, int32_t iz, struct Vertex* v) {
	float x = (float) ix, y = (float) iy, z = (float) iz;
	v->x = ((x * m[0] + y * m[4]) + z * m[8]) + m[12];
	v->y = -(((x * m[1] + y * m[5]) + z * m[9]) + m[13]);
	v->z = ((x * m[2] + y * m[6]) + z * m[10]) + m[14];
	v->w = ((x * m[3] + y * m[7]) + z * m[11]) + m[15];
}

static int clipFlags(const struct Vertex* v) {
	return (v->x > v->w) | (v->x < -v->w) << 1 | (v->y > v->w) << 2 | (v->y < -v->w) << 3 | (v->w < 0.01f) << 4;
}

// Three vertices all outside the same side of the view (or one past the buffer).
static bool outside(const struct Hle* h, int a, int b, int c) {
	return a >= VERTICES || b >= VERTICES || c >= VERTICES || (clipFlags(&h->v[a]) & clipFlags(&h->v[b]) & clipFlags(&h->v[c]));
}

// A colour byte over 255: a division at run time, rounded in whatever mode the game's FPU has set
// (never hleUnit255's table, which is rounded to nearest).
static inline float unit255(uint32_t c) {
	return (float) c / 255.0f;
}

// A vertex's colour from a word: red, green, blue and alpha from bytes 3 to 0.
static void setColour(struct Vertex* v, uint32_t c) {
	v->r = unit255(c >> 24);
	v->g = unit255(c >> 16 & 0xFF);
	v->b = unit255(c >> 8 & 0xFF);
	v->a = unit255(c & 0xFF);
}

// The base added to DMEM vertices: D16(0x128), D16(0x12A), D16(0x12C).
static void vertexBase(const struct Hle* h, uint32_t* b) {
	b[0] = d16(h, 0x128);
	b[1] = d16(h, 0x12A);
	b[2] = d16(h, 0x12C);
}

// Move memory's vertices from DMEM: count 8-byte vertices at at, plus the base.
static void dmemVertices(struct Hle* h, uint32_t at, uint32_t w1) {
	uint32_t b[3];
	vertexBase(h, b);
	int count = w1 >> 24 & 0x7F;
	for (int i = 0; i < count && i < VERTICES; ++i) {
		uint32_t a = at + 8 * (uint32_t) i;
		transform(h->mvp, (int16_t) (s16(h, a + 2) + b[0]), (int16_t) (s16(h, a) + b[1]), (int16_t) (s16(h, a + 6) + b[2]), &h->v[i]);
	}
}

// Move memory's vertices by index: the halves at at pick 6-byte vertices from the RDRAM table at
// D32(0x154), plus the base.
static void indexedVertices(struct N64* n, struct Hle* h, uint32_t at, uint32_t w1) {
	uint32_t b[3], table = d32(h, 0x154);
	vertexBase(h, b);
	int count = w1 >> 24 & 0x7F;
	for (int i = 0; i < count && i < VERTICES; ++i) {
		uint32_t idx = s16(h, at + 2 * (uint32_t) (i ^ 1));
		uint32_t a = (idx * 6 + table) & 0xFFFFFE;
		transform(h->mvp, (int16_t) ((uint32_t) hleRd16(n, a) + b[0]), (int16_t) ((uint32_t) hleRd16(n, a + 2) + b[1]),
		          (int16_t) ((uint32_t) hleRd16(n, a + 4) + b[2]), &h->v[i]);
	}
}

// Generated vertices: for each set bit i of the mask, vertex i from the DMEM point at 0x170 + 8i
// through f5bGenMtx.
static void generatedVertices(struct Hle* h, uint32_t w0, uint32_t w1) {
	uint32_t mask = (w0 & 0xFFFF) | (w1 & 0xFFFF0000);
	for (int i = 0; i < 32; ++i) {
		if (mask >> i & 1) {
			int32_t p[3];
			dmemPoint(h, 0x170 + 8 * (uint32_t) i, p);
			transform(h->f5bGenMtx, p[0], p[1], p[2], &h->v[i]);
		}
	}
}

// ---- Lighting

// Lighting's colours: input n at 0x480 + 4n, output n at 0xD40 + 4n, the factor word for n's parity
// at 0x158 (even) or 0x15C (odd). Each is a big-endian word, so in f5bDmem its byte b (0 alpha, 1
// blue, 2 green, 3 red) is at the word's offset + b.
static inline uint8_t* colourIn(struct Hle* h, int n) {
	return h->f5bDmem + 0x480 + 4 * n;
}

static inline uint8_t* colourOut(struct Hle* h, int n) {
	return h->f5bDmem + 0xD40 + 4 * n;
}

static inline const uint8_t* factorOf(const struct Hle* h, int n) {
	return h->f5bDmem + (n & 1 ? 0x15C : 0x158);
}

static inline uint8_t min255(uint32_t x) {
	return (uint8_t) (x < 255 ? x : 255);
}

// Byte position b of a word (0 alpha, 1 blue, 2 green, 3 red).
static inline uint32_t byteOf(uint32_t w, int b) {
	return w >> 8 * b & 0xFF;
}

// Light q's record ends at lq + 7, lq = 0xB10 + 24q: D32(lq) its colour (red, green, blue) and type,
// D32(lq + 4) its falloff, positions A and B the points at lq - 16 and lq - 8. From light 24 on the
// record lies in the output colours, so it is read from DMEM each time the microcode reads it: a
// light's own writes can change what it reads for later colours.
static inline uint32_t lightAt(int q) {
	return 0xB10 + 24 * (uint32_t) q;
}

// The type byte. For a light from 53 on it lies past the end of DMEM: read as 0.
static inline uint32_t lightType(const struct Hle* h, uint32_t lq) {
	return lq + 3 <= 0xFFF ? d8(h, lq + 3) : 0;
}

// The colour byte at byte position b of D32(lq) (3 red, 2 green, 1 blue).
static inline uint32_t lightColour(const struct Hle* h, uint32_t lq, int b) {
	return d8(h, lq + 3 - (uint32_t) b);
}

// The intensity of a point light at q on point v, from its falloff word.
static uint32_t distanceIntensity(const int32_t* v, const int32_t* q, uint32_t falloff) {
	int32_t dx = (int16_t) (v[0] - q[0]), dy = (int16_t) (v[1] - q[1]), dz = (int16_t) (v[2] - q[2]);
	uint32_t sq = (uint32_t) (dx * dx) + (uint32_t) (dy * dy) + (uint32_t) (dz * dz);
	uint64_t k = sext32(sq) * (0xFFFF000000000000ull | (uint64_t) falloff << 16);
	return k >> 48 == 0xFFFF ? (uint32_t) (k >> 32 & 0xFFFF) : 0;
}

// The position-select mask: colour n takes position B when n < 64 and bit n is set.
static uint64_t positionMask(const struct Hle* h) {
	return d32(h, 0x5B0) | (uint64_t) d32(h, 0x5B4) << 32;
}

// The ambient light (type 0): per colour, alpha written, then for blue, green and red the light's
// byte read and the output channel added to.
static void ambientLight(struct Hle* h, int colours, uint32_t lq) {
	for (int n = 0; n < colours; ++n) {
		const uint8_t* c = colourIn(h, n);
		const uint8_t* f = factorOf(h, n);
		uint8_t* o = colourOut(h, n);
		o[0] = (uint8_t) (c[0] * f[0] / 256);
		for (int b = 1; b <= 3; ++b) {
			uint32_t l = lightColour(h, lq, b);
			o[b] = min255((uint32_t) c[b] * f[b] * l / 65536 + o[b]);
		}
	}
}

// Lighting pass 1 (bit 22 of the move's first word set).
static void lightPass1(struct Hle* h, int pairs) {
	memset(h->f5bDmem + 0xD40, 0, (size_t) (8 * pairs));
	int lights = (int) d8(h, 0x58B);
	for (int q = 0; q < lights; ++q) {
		uint32_t lq = lightAt(q);
		if (!lightType(h, lq)) {
			ambientLight(h, 2 * pairs, lq);
			continue;
		}
		// The mask and the factor words once per light; the record each colour, before its writes.
		uint64_t ms = positionMask(h);
		uint32_t factors[2] = { d32(h, 0x158), d32(h, 0x15C) };
		for (int n = 0; n < 2 * pairs; ++n) {
			int32_t qp[3], v[3];
			dmemPoint(h, n < 64 && (ms >> n & 1) ? lq - 8 : lq - 16, qp);
			dmemPoint(h, (0x170 + d8(h, 0x380 + (uint32_t) n)) & ~3u, v);
			uint32_t falloff = d32(h, lq + 4), lw = d32(h, lq);
			uint32_t p = distanceIntensity(v, qp, falloff);
			uint32_t d = byteOf(lw, 3) * p / 65536, e = byteOf(lw, 2) * p / 65536, f = byteOf(lw, 1) * p / 65536;
			uint32_t fw = factors[n & 1];
			const uint8_t* c = colourIn(h, n);
			uint8_t* o = colourOut(h, n);
			uint32_t j = byteOf(fw, 0) * c[0] / 256;
			// The type read again, choosing between type 4 and the others.
			if (lightType(h, lq) == 4) {
				o[0] = (uint8_t) j;
				o[1] = min255(o[1] + f);
				o[2] = min255(o[2] + e);
				o[3] = min255(o[3] + d);
			} else {
				d += byteOf(fw, 3) * c[3] / 256;
				e += byteOf(fw, 2) * c[2] / 256;
				f += byteOf(fw, 1) * c[1] / 256;
				o[0] = (uint8_t) j;
				o[1] = min255(f / 2);
				o[2] = min255(e / 2);
				o[3] = min255(d / 2);
			}
		}
	}
	wd32(h, 0x5B0, 0);
	wd32(h, 0x5B4, 0);
	if (lights && d32(h, 0x5A8) != 0xFFFFFFFF) {
		// Every output byte scaled by the byte in the same place of D32(0x5A8).
		for (int i = 0; i < 8 * pairs; ++i) {
			uint8_t* o = h->f5bDmem + 0xD40 + i;
			*o = (uint8_t) (*o * h->f5bDmem[0x5A8 + (i & 3)] / 256);
		}
	}
}

// Lighting pass 2 (bit 22 clear): ambient, directional (type 1) and point lights.
static void lightPass2(struct Hle* h, int pairs) {
	memset(h->f5bDmem + 0xD40, 0, (size_t) (8 * pairs + 8));
	int lights = (int) d8(h, 0x58B);
	for (int q = 0; q < lights; ++q) {
		uint32_t lq = lightAt(q), type = lightType(h, lq);
		if (!type) {
			ambientLight(h, 2 * pairs, lq);
		} else if (type == 1) {
			// Directional. The mask and the factor words once per light; per colour the position, the
			// normal and D32(lq), then the writes.
			uint64_t ms = positionMask(h);
			uint32_t factors[2] = { d32(h, 0x158), d32(h, 0x15C) };
			for (int n = 0; n < 2 * pairs; ++n) {
				int32_t qp[3];
				dmemPoint(h, n < 64 && (ms >> n & 1) ? lq - 8 : lq - 16, qp);
				uint32_t a = 0x380 + 4 * (uint32_t) n;
				int32_t dot = qp[0] * (int8_t) d8(h, a) + qp[1] * (int8_t) d8(h, a + 1) + qp[2] * (int8_t) d8(h, a + 2);
				uint32_t lw = d32(h, lq);
				// The low 16 bits of floor(dot / 256), negative ones taken as 0.
				uint32_t i = (uint32_t) dot >> 8 & 0xFFFF;
				if (i >= 0x8000) {
					i = 0;
				}
				uint32_t d = byteOf(lw, 3) * i / 256, e = byteOf(lw, 2) * i / 256, f = byteOf(lw, 1) * i / 256;
				uint32_t fw = factors[n & 1];
				const uint8_t* c = colourIn(h, n);
				uint8_t* o = colourOut(h, n);
				o[0] = (uint8_t) (byteOf(fw, 0) * c[0] / 256);
				o[1] = min255(o[1] + f * byteOf(fw, 1) * c[1] / (1u << 22));
				o[2] = min255(o[2] + e * byteOf(fw, 2) * c[2] / (1u << 22));
				o[3] = min255(o[3] + d * byteOf(fw, 3) * c[3] / (1u << 22));
			}
		} else {
			// Point: per colour position A, the vertex point and the falloff; alpha written; then for
			// blue, green and red the light's byte read and the output channel added to.
			for (int n = 0; n < 2 * pairs; ++n) {
				int32_t qp[3], v[3];
				dmemPoint(h, lq - 16, qp);
				dmemPoint(h, 0x170 + d8(h, 0x383 + 4 * (uint32_t) n), v);
				uint32_t p = distanceIntensity(v, qp, d32(h, lq + 4));
				const uint8_t* c = colourIn(h, n);
				const uint8_t* fc = factorOf(h, n);
				uint8_t* o = colourOut(h, n);
				o[0] = (uint8_t) ((uint32_t) c[0] * fc[0] / 256);
				for (int b = 1; b <= 3; ++b) {
					uint32_t li = lightColour(h, lq, b) * p / 65536;
					o[b] = min255((li * c[b] * fc[b] + 0x8000) / 65536 + o[b]);
				}
			}
		}
	}
	wd32(h, 0x5B0, 0);
	wd32(h, 0x5B4, 0);
}

// Basic lighting: by blocks of four, each input colour scaled by its factor word replaces the output
// colour (all four channels; the old output is never read). Colours past the last block are kept.
static void basicLighting(struct Hle* h, uint32_t w1) {
	int n = 0;
	for (int c7 = w1 >> 24 & 0x7F; c7 > 0; c7 -= 4) {
		for (int i = 0; i < 4; ++i, ++n) {
			const uint8_t* c = colourIn(h, n);
			const uint8_t* f = factorOf(h, n);
			uint8_t* o = colourOut(h, n);
			for (int b = 0; b < 4; ++b) {
				o[b] = (uint8_t) (c[b] * f[b] / 256);
			}
		}
	}
}

// The input colours rebuilt in place from RGB565 halves to RGBA8888 words, all read first.
static void rebuildColours(struct Hle* h, uint32_t w1) {
	uint32_t half[66];
	int count = w1 >> 24 < 66 ? (int) (w1 >> 24) : 66;
	for (int i = 0; i < count; ++i) {
		half[i] = d16(h, 0x480 + 2 * (uint32_t) i);
	}
	for (int i = 0; i < count; ++i) {
		uint32_t c = half[i];
		wd32(h, 0x480 + 4 * (uint32_t) i, (c >> 11 & 0x1F) * 8 << 24 | (c >> 5 & 0x3F) * 4 << 16 | (c & 0x1F) * 8 << 8 | 0xFF);
	}
}

// The texture-coordinate matrix: the s15.16 matrix the move just put at 0xE40, as raw integers.
static void loadStMatrix(struct Hle* h) {
	for (int i = 0; i < 16; ++i) {
		h->f5bStMtx[i] = (int32_t) (d16(h, 0xE40 + 2 * (uint32_t) i) << 16 | d16(h, 0xE60 + 2 * (uint32_t) i));
	}
}

// Texture coordinates generated for a triangle corner from the DMEM point its word names, through
// f5bStMtx, about the reference point at 0xF0 and scaled by 0xEC and 0xEE.
static void genTexCoord(const struct Hle* h, uint32_t wk, uint32_t* st) {
	int32_t p[3];
	dmemPoint(h, 0x170 + (wk & 0xFF), p);
	const int32_t* m = h->f5bStMtx;
	uint32_t x = (uint32_t) p[0], y = (uint32_t) p[1], z = (uint32_t) p[2];
	uint32_t x1 = x * (uint32_t) m[0] + y * (uint32_t) m[4] + z * (uint32_t) m[8] + (uint32_t) m[12];
	uint32_t y1 = x * (uint32_t) m[1] + y * (uint32_t) m[5] + z * (uint32_t) m[9] + (uint32_t) m[13];
	uint32_t z1 = x * (uint32_t) m[2] + y * (uint32_t) m[6] + z * (uint32_t) m[10] + (uint32_t) m[14];
	int64_t sx = (int32_t) (x1 - (d16(h, 0x0F0) << 16));
	int64_t sy = (int32_t) (y1 - (d16(h, 0x0F2) << 16));
	int64_t sz = (int32_t) (z1 - (d16(h, 0x0F4) << 16));
	uint64_t r = ((uint64_t) (sx * sx) >> 16) + ((uint64_t) (sy * sy) >> 16) + ((uint64_t) (sz * sz) >> 16);
	uint64_t r1 = r < 1ull << 32 ? r : 0x7FFF0000 + (r & 0xFFFF);
	uint32_t dq = (uint32_t) sqrt((double) r1);
	uint32_t dd = dq ? 0xFFFFFFFFu / (dq * 768) : 0xFFFFFFFFu;
	uint32_t vs = (uint32_t) ((uint64_t) ((int64_t) dd * sx) >> 16);
	uint32_t vt = (uint32_t) ((uint64_t) ((int64_t) dd * sy) >> 16);
	st[0] = vs * d16(h, 0x0EC) >> 16;
	st[1] = vt * d16(h, 0x0EE) >> 16;
}

// ---- RDP output

// One triangle on buffer vertices: shading smooth with shade on; untextured ones never culled,
// textured ones with both cull bits culled at the back only.
static void drawTriangle(struct F5b* s, int i, int j, int k, bool textured) {
	struct Hle* h = s->h;
	const uint32_t both = GEOM_CULL_FRONT | GEOM_CULL_BACK;
	uint32_t kept = h->geometry;
	if (h->geometry & GEOM_SHADE) {
		h->geometry |= GEOM_SHADING_SMOOTH;
	}
	if (!textured) {
		h->geometry &= ~both;
	} else if ((h->geometry & both) == both) {
		h->geometry &= ~(uint32_t) GEOM_CULL_FRONT;
	}
	hleDrawTriangle(s->n, h, i, j, k);
	h->geometry = kept;
}

// A texture rectangle at quarter pixels, nothing when empty.
static void sendRect(struct F5b* s, float ulx, float uly, float lrx, float lry, uint32_t tile, uint32_t st, uint32_t tt, uint32_t dsdx, uint32_t dtdy,
                     bool flip) {
	int32_t xh = ulx > 0 ? (int32_t) (ulx * 4.0f) : 0, yh = uly > 0 ? (int32_t) (uly * 4.0f) : 0;
	int32_t xl = (int32_t) (lrx * 4.0f), yl = (int32_t) (lry * 4.0f);
	if (xl <= xh || yl <= yh) {
		return;
	}
	hleEmit(s->n, s->h, (uint64_t) (flip ? 0x25 : 0x24) << 56 | (uint64_t) ((uint32_t) xl & 0xFFF) << 44 | (uint64_t) ((uint32_t) yl & 0xFFF) << 32 |
	                    (uint64_t) (tile & 7) << 24 | (uint64_t) ((uint32_t) xh & 0xFFF) << 12 | ((uint32_t) yh & 0xFFF));
	hleEmit(s->n, s->h, (uint64_t) (st & 0xFFFF) << 48 | (uint64_t) (tt & 0xFFFF) << 32 | (dsdx & 0xFFFF) << 16 | (dtdy & 0xFFFF));
}

// Set primitive depth (the vertex's depth on screen, delta 0) and set primitive colour.
static void primDepthColour(struct F5b* s, const struct Vertex* v, uint32_t colour) {
	struct Hle* h = s->h;
	float zs = ((v->z / v->w) * h->vscale[2]) + h->vtrans[2];
	int32_t zi = (int32_t) (zs * 32.0f);
	hleEmit(s->n, h, (uint64_t) 0x2E << 56 | (uint64_t) ((uint32_t) zi & 0xFFFF) << 16);
	hleEmit(s->n, h, (uint64_t) 0x3A << 56 | colour);
}

// ---- Commands

// The other-mode command (0xBA, and 0xB9 when its bit 23 matches D32(0x11C)): c + 1 bits from bit
// 31 - shift down, in the high (a = 0) or low (a = 4) word.
static void otherMode(struct F5b* s, uint32_t w0, uint32_t w1) {
	int a = w0 >> 16 & 7, top = 31 - (int) (w0 >> 8 & 0x1F), low = top - (int) (w0 & 0x1F);
	uint32_t mask = (uint32_t) (((uint64_t) 2 << top) - 1);
	if (low > 0) {
		mask &= ~((1u << low) - 1);
	}
	if (a == 0) {
		hleOtherModeMask(s->n, s->h, true, mask, w1);
	} else if (a == 4) {
		hleOtherModeMask(s->n, s->h, false, mask, w1);
	}
}

// The state commands, from lists and from the command pairs kept in DMEM.
static void stateCommand(struct F5b* s, uint32_t w0, uint32_t w1) {
	struct Hle* h = s->h;
	uint32_t op = w0 >> 24;
	switch (op) {
	case 0xB6:
		hleSetGeometry(h, ~w1, 0, false);
		break;
	case 0xB7:
		hleSetGeometry(h, 0, w1, false);
		break;
	case 0xB9:
		if ((w0 >> 23 & 1) == d32(h, 0x11C)) {
			otherMode(s, w0, w1);
		}
		break;
	case 0xBA:
		otherMode(s, w0, w1);
		break;
	case 0xBB:
		h->texScaleS = (float) (w1 >> 16) / 65536.0f;
		h->texScaleT = (float) (w1 & 0xFFFF) / 65536.0f;
		h->texLevel = (int) (w0 >> 11 & 7);
		h->texTile = (int) (w0 >> 8 & 7);
		h->texOn = (w0 & 0xFF) != 0;
		wd32(h, 0x148, w0);
		break;
	case 0xBC: {
		// A word into DMEM at any offset; the fog words also set the core's fog.
		uint32_t at = w0 & 0xFFF;
		ws32(h, at, w1);
		if (at == 0x160) {
			h->fogMul = (float) (int32_t) w1 / 256.0f;
		} else if (at == 0x164) {
			h->fogOffset = (float) (int32_t) w1 / 256.0f;
		}
		break;
	}
	default:
		if (op >= 0xC0 && op != 0xE4 && op != 0xE5) {
			hleRdpCommand(s->n, h, 0, w0, w1);
		}
		break;
	}
}

// A command pair kept in DMEM at a, run with the other modes put back after.
static void replayPair(struct F5b* s, uint32_t a) {
	struct Hle* h = s->h;
	uint32_t modeH = h->modeH, modeL = h->modeL;
	stateCommand(s, s32(h, a), s32(h, a + 4));
	stateCommand(s, s32(h, a + 8), s32(h, a + 12));
	h->modeH = modeH;
	h->modeL = modeL;
}

// A DMA from the DMA list into DMEM d: blocks of a link word, a second word and 256 bytes of data,
// its state at 0xFD4 (read pointer), 0xFD8 (link) and 0xFDC (bytes left).
static void listDma(struct F5b* s, uint32_t d, uint32_t len) {
	struct Hle* h = s->h;
	if (!len) {
		return;
	}
	uint32_t need = len + 1, r = d32(h, 0xFDC);
	for (int i = 0; i < 4096 && ((r - need) & 0x80000000); ++i) {
		copyIn(s, d32(h, 0xFD4) & 0xFFFFFF, d, r);
		d += r;
		need -= r;
		uint32_t link = d32(h, 0xFD8);
		wd32(h, 0xFD8, hleRd32(s->n, link & 0xFFFFFF));
		wd32(h, 0xFDC, 0x100);
		wd32(h, 0xFD4, link + 8);
		r = 0x100;
	}
	uint32_t p = d32(h, 0xFD4);
	copyIn(s, p & 0xFFFFFF, d, need);
	wd32(h, 0xFDC, r - need);
	wd32(h, 0xFD4, p + need);
}

// Move memory (0x01): a DMA into DMEM, then what the first word asks of it.
static void moveMemory(struct F5b* s, uint32_t w0, uint32_t w1) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	uint32_t dest = w0 >> 8 & 0xFFF, len = w0 & 0xFF;
	if (w1 & 0xFFFFFF) {
		copyIn(s, w1 & 0xFFFFFF, dest, 4 * ((len + 1) / 4));
	} else {
		listDma(s, dest, len);
	}
	switch (w0 >> 20 & 0xF) {
	case 0:
		// The viewport and matrices are read from RDRAM, even after a DMA from the list.
		if (w0 == 0x0101300F) {
			hleViewport(n, h, hleAddress(h, w1));
		} else if (w0 == 0x0105C03F) {
			hleReadMatrix(n, hleAddress(h, w1), h->mvp);
		} else if (w0 == 0x010E403F) {
			hleReadMatrix(n, w1 & 0xFFFFFF, h->f5bGenMtx);
			loadStMatrix(h);
		}
		break;
	case 1:
		dmemVertices(h, dest, w1);
		break;
	case 3:
		wd8(h, 0x58B, w1 >> 24);
		break;
	case 5:
		indexedVertices(n, h, dest, w1);
		break;
	default:
		if (dest != 0x480) {
			break;
		}
		if (w0 & 1u << 23) {
			rebuildColours(h, w1);
		}
		if ((w1 >> 24 | d8(h, 0x58B)) & 0x80) {
			basicLighting(h, w1);
		} else {
			int pairs = (int) (((w1 >> 24 & 0x7F) + 1) / 2);
			if (w0 & 1u << 22) {
				lightPass1(h, pairs);
			} else {
				lightPass2(h, pairs);
			}
		}
		break;
	}
}

// Triangles: 0xBF one, 0xB4 two (corners 0, 1, 2 and 0, 2, 3). Corners name 40-byte vertex slots
// from DMEM 0x600 and colours at 0xD40; the sub-list runs before drawing when either passes the
// clip test. Returns the command's length.
static uint32_t triangles(struct F5b* s, uint32_t p, uint32_t op) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	uint32_t w[8];
	for (int i = 0; i < 8; ++i) {
		w[i] = hleRd32(n, p + 4 * (uint32_t) i);
	}
	bool textured = w[0] >> 9 & 1, two = op == 0xB4;
	uint32_t len = textured ? 32 : 16;
	int count = two ? 4 : 3;
	uint32_t corner[4] = { w[1] >> 16 & 0xFFF, w[1] & 0xFFF, w[3] >> 16 & 0xFFF, w[3] & 0xFFF };
	uint32_t colour[4] = { w[2] >> 16 & 0xFF, w[2] >> 8 & 0xFF, w[2] & 0xFF, w[2] >> 24 };
	uint32_t st[4][2];
	if (textured) {
		for (int i = 0; i < count; ++i) {
			if (w[0] & 0x800) {
				genTexCoord(h, w[4 + i], st[i]);
			} else {
				st[i][0] = w[4 + i] >> 16;
				st[i][1] = w[4 + i] & 0xFFFF;
			}
		}
	}
	int slot[4];
	for (int i = 0; i < count; ++i) {
		if (corner[i] < 0x600) {
			return len;
		}
		slot[i] = (int) ((corner[i] - 0x600) / 40);
		struct Vertex* v = &h->v[slot[i]];
		setColour(v, s32(h, 0xD40 + colour[i]));
		if (textured) {
			float div = h->modeH & 1u << 19 ? 32.0f : 16.0f;
			v->s = (float) (int16_t) st[i][0] / div;
			v->t = (float) (int16_t) st[i][1] / div;
		}
	}
	bool pass1 = !outside(h, slot[0], slot[1], slot[2]), pass2 = two && !outside(h, slot[0], slot[2], slot[3]);
	if (pass1 || pass2) {
		runSublist(s);
	}
	if (pass1) {
		drawTriangle(s, slot[0], slot[1], slot[2], textured);
	}
	if (pass2) {
		drawTriangle(s, slot[0], slot[2], slot[3], textured);
	}
	return len;
}

// ---- Particles and sprites

// A particle's age from its timer record at rc: D16(rc) advanced by its rate D16(rc + 2) times corr.
static uint32_t particleAge(const struct Hle* h, uint32_t rc, uint32_t corr) {
	return ((d16(h, rc) << 12) + d16(h, rc + 2) * corr) >> 12 & 0xFFFF;
}

// Particles (0x05, kind 0x27): 32 points from RDRAM aged, respawned or retired, and moved, then
// written back with their live mask and timer records. Draws nothing.
static void particles(struct F5b* s, uint32_t p) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	uint32_t w[6];
	for (int i = 0; i < 6; ++i) {
		w[i] = hleRd32(n, p + 4 * (uint32_t) i);
	}
	uint32_t corr = w[0] & 0xFFFF, mode = w[5] & 0xFFFF, la = w[3] & 0xFFFFFF;
	wd32(h, 0xC10, hleRd32(n, la));
	wd32(h, 0xC14, hleRd32(n, la + 4));
	uint32_t live = d32(h, 0xC10);
	if (!live) {
		return;
	}
	copyIn(s, w[2] & 0xFFFFFF, 0x170, 256);
	// Every slot up to the highest live one is visited, live or not.
	int slots = 0;
	for (uint32_t m = live; m; m >>= 1) {
		++slots;
	}
	uint32_t gone = 0;
	uint32_t sx = (uint32_t) (int32_t) (int16_t) (w[4] >> 16), sy = (uint32_t) (int32_t) (int16_t) w[4], sz = (uint32_t) (int32_t) (int16_t) (w[5] >> 16);
	for (int k = 0; k < slots; ++k) {
		uint32_t v = 0x170 + 8 * (uint32_t) k, rc = 0xB00 + 8 * (uint32_t) k;
		uint32_t f = particleAge(h, rc, corr);
		if (!(mode & 0x2000)) {
			bool retired = false;
			// Repeated until the age leaves 0x1000-0x8FFF. After a respawn the age depends only on rate
			// and corr, so this ends on the second pass or never: bounded here.
			for (uint32_t pass = 0; pass < 1u << 24; ++pass) {
				f = particleAge(h, rc, corr);
				if (f < 0x1000 || f >= 0x9000) {
					wd16(h, rc, f);
					uint32_t fl = d16(h, v + 6), c6 = (f >> 4 & 0xFF) & ~3u;
					if (mode & 0x40) {
						fl = (fl & 0x00FF) | c6 << 8;
					}
					if (mode & 0x20) {
						fl = (fl & 0xFF00) | c6;
					}
					wd16(h, v + 6, fl);
					break;
				}
				wd16(h, rc, 0);
				if (!(mode & 0x4000)) {
					gone |= 1u << k;
					retired = true;
					break;
				}
				// Respawn at a position from the RDP's clock, masked and offset.
				uint32_t c = busRead32(n, 0x04100010);
				uint32_t m0 = d32(h, 0xC18), m1 = d32(h, 0xC1C), o0 = d32(h, 0xC20), o1 = d32(h, 0xC24);
				wd16(h, v, (c & m0 >> 16) + (o0 >> 16));
				wd16(h, v + 2, ((c >> 3) & (m0 & 0xFFFF)) + (o0 & 0xFFFF));
				wd16(h, v + 4, ((c >> 6) & m1 >> 16) + (o1 >> 16));
				wd16(h, v + 6, d16(h, v + 6) & m1);
			}
			if (retired) {
				continue;
			}
		}
		uint32_t x = (d16(h, v) << 12) + sx * corr, y = (d16(h, v + 2) << 12) + sy * corr, z = (d16(h, v + 4) << 12) + sz * corr;
		if (mode & 0x380) {
			uint32_t o = 8 * (uint32_t) k;
			if (!(mode & 0x200)) {
				o = mode & 0x80 ? (f >> 4 & 0xFF) & ~7u : d8(h, rc + 4) * 8;
			}
			uint32_t a = d32(h, 0x380 + o), b = d32(h, 0x384 + o);
			x += (uint32_t) (int32_t) (int16_t) (a >> 16) * corr;
			y += (uint32_t) (int32_t) (int16_t) a * corr;
			z += (uint32_t) (int32_t) (int16_t) (b >> 16) * corr;
		}
		if (mode & 0x1C00) {
			uint32_t o = 8 * (uint32_t) k;
			if (!(mode & 0x1000)) {
				o = mode & 0x400 ? (f >> 4 & 0xFF) & ~7u : d8(h, rc + 5) * 8;
			}
			uint32_t a = d32(h, 0x480 + o), b = d32(h, 0x484 + o);
			x += (uint32_t) (int32_t) (int16_t) (a >> 16) * corr;
			y += (uint32_t) (int32_t) (int16_t) a * corr;
			z += (uint32_t) (int32_t) (int16_t) (b >> 16) * corr;
		}
		int32_t pt[3] = { (int16_t) (x >> 12), (int16_t) (y >> 12), (int16_t) (z >> 12) };
		if (mode & 8) {
			// Wrapped into the box at 0xC00 (lower corner) and 0xC08 (span).
			for (int c = 0; c < 3; ++c) {
				int32_t lo = (int16_t) d16(h, 0xC00 + 2 * (uint32_t) c), span = (int16_t) d16(h, 0xC08 + 2 * (uint32_t) c);
				if (pt[c] < lo) {
					pt[c] = (int16_t) (pt[c] + span);
				}
				if (pt[c] > lo + span) {
					pt[c] = (int16_t) (pt[c] - span);
				}
			}
		}
		wd16(h, v, (uint32_t) pt[0]);
		wd16(h, v + 2, (uint32_t) pt[1]);
		wd16(h, v + 4, (uint32_t) pt[2]);
	}
	copyOut(s, 0x170, w[2] & 0xFFFFFF, 256);
	if (!(mode & 4) && !s->dry) {
		uint32_t a = w[3] & 0xFFFFFF, mask = live & ~gone;
		n64RdramWrite(n, a, 4);
		for (uint32_t i = 0; i < 4; ++i) {
			n->rdram[(a + i) & (RDRAM_SIZE - 1)] = (uint8_t) (mask >> (24 - 8 * i));
		}
		copyOut(s, 0xB00, w[1] >> 8, 8 * (uint32_t) slots);
	}
}

// A vertex on screen (x, y), with no widescreen squeeze.
static void spriteScreen(const struct Hle* h, const struct Vertex* v, float* sx, float* sy) {
	*sx = ((v->x / v->w) * h->vscale[0]) + h->vtrans[0];
	*sy = ((-v->y / v->w) * h->vscale[1]) + h->vtrans[1];
}

// Point sprites (0x05, kind 0x24): blocks of 32 points from RDRAM, each kept one outside the boxes
// and inside the view drawn as a texture rectangle sized by its distance. The sub-list runs first,
// and all ten words (the first two again) are read after it.
static void pointSprites(struct F5b* s, uint32_t p) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	runSublist(s);
	uint32_t w[10];
	for (int i = 0; i < 10; ++i) {
		w[i] = hleRd32(n, p + 4 * (uint32_t) i);
	}
	uint32_t vpx = d16(h, 0x130) / 2, vpy = d16(h, 0x132) / 2;
	uint64_t maxX = (w[0] & 0xFFFF) * vpx >> 16, maxY = (w[1] >> 16) * vpy >> 16;
	uint64_t xs = (uint64_t) ((w[4] & 0xFFFF0000) | w[5] >> 16) * (w[7] >> 16) * vpx;
	uint64_t ys = (uint64_t) ((w[4] & 0xFFFF) << 16 | (w[5] & 0xFFFF)) * (w[7] & 0xFFFF) * vpy;
	uint64_t q = (w[6] & 0xFFFF0000) | d16(h, 0x5C8), r = (w[6] & 0xFFFF) << 16 | d16(h, 0x5CA);
	uint32_t scale = w[3], blocks = w[0] >> 16 & 0xFF, boxes = w[9] & 0xFF;
	for (uint32_t b = 0; b < blocks; ++b) {
		uint32_t base = (w[2] & 0xFFFFFF) + 256 * b;
		int32_t pts[32][3];
		for (int i = 0; i < 32; ++i) {
			uint32_t a = base + 8 * (uint32_t) i;
			pts[i][0] = hleRd16(n, a), pts[i][1] = hleRd16(n, a + 2), pts[i][2] = hleRd16(n, a + 4);
			transform(h->mvp, pts[i][0], pts[i][1], pts[i][2], &h->v[i]);
		}
		uint32_t keep = w[8];
		for (uint32_t j = 0; j < boxes; ++j) {
			uint32_t e = (0xC28 + 16 * j) & 0xFFF;
			int32_t lo[3], hi[3];
			for (int c = 0; c < 3; ++c) {
				lo[c] = (int16_t) d16(h, e + 2 * (uint32_t) c);
				hi[c] = (int16_t) d16(h, e + 8 + 2 * (uint32_t) c);
			}
			for (int i = 0; i < 32; ++i) {
				if (pts[i][0] > lo[0] && pts[i][0] < hi[0] && pts[i][1] > lo[1] && pts[i][1] < hi[1] && pts[i][2] > lo[2] && pts[i][2] < hi[2]) {
					keep &= ~(1u << i);
				}
			}
		}
		for (int i = 0; i < 32; ++i) {
			struct Vertex* v = &h->v[i];
			if (!(keep >> i & 1) || clipFlags(v)) {
				continue;
			}
			float sx, sy;
			spriteScreen(h, v, &sx, &sy);
			uint32_t wi = v->w > 1 ? (uint32_t) v->w : 1;
			if (!wi) {
				// The reference divides by zero here (w of 2^32 or more): nothing is drawn.
				continue;
			}
			uint32_t inv = 0xFFFFFFFFu / wi;
			uint32_t flag = (uint16_t) hleRd16(n, base + 8 * (uint32_t) i + 6);
			uint32_t size = s32(h, 0x480 + (flag >> 8));
			uint64_t ox = (xs * inv) >> 32;
			ox = ox * (size >> 16) >> 32;
			if (ox > maxX) {
				ox = maxX;
			} else if (ox < 4) {
				ox = 4;
			}
			float hx = (float) ox / 4.0f, ulx = sx - hx, rx = sx + hx, lrx = rx > 0 ? rx : 0;
			int32_t gx = ulx > 0 ? 0 : (int32_t) ulx;
			if (lrx - ulx <= 0) {
				continue;
			}
			uint64_t oy = (ys * inv) >> 32;
			oy = oy * (size & 0xFFFF) >> 32;
			if (oy > maxY) {
				oy = maxY;
			} else if (oy < 4) {
				oy = 4;
			}
			float hy = (float) oy / 4.0f, uly = sy - hy, ry = sy + hy, lry = ry > 0 ? ry : 0;
			int32_t gy = uly > 0 ? 0 : (int32_t) uly;
			if (lry - uly <= 0) {
				continue;
			}
			if (!ox || !oy) {
				// The reference divides by zero here (maxX or maxY 0): nothing is drawn.
				continue;
			}
			uint64_t q1 = 64 * q / ox, r1 = 64 * r / oy;
			uint32_t dsdx = (uint32_t) (q1 >> 16 & 0xFFFF), dtdy = (uint32_t) (r1 >> 16 & 0xFFFF);
			uint64_t u = 64 * q1 < 0x7FFFFFFF ? 64 * q1 : 0x7FFFFFFF, uu = 64 * r1 < 0x7FFFFFFF ? 64 * r1 : 0x7FFFFFFF;
			uint32_t st = ((uint32_t) (u * (uint64_t) -(int64_t) gx >> 16 & 0xFFFF) - 2) * 8 & 0xFFFF;
			uint32_t tt = ((uint32_t) (uu * (uint64_t) -(int64_t) gy >> 16 & 0xFFFF) - 2) * 8 & 0xFFFF;
			uint32_t pw = s32(h, 0x380 + (flag & 0xFF)), colour = 0;
			for (int c = 0; c < 32; c += 8) {
				colour |= ((pw >> c & 0xFF) * (scale >> c & 0xFF) / 256) << c;
			}
			primDepthColour(s, v, colour);
			sendRect(s, ulx, uly, lrx, lry, 0, st, tt, dsdx, dtdy, false);
		}
	}
}

// A sprite's texture start: from its step and offset when its edge is off screen to the left or top.
static uint32_t spriteStart(float ul, uint32_t step, uint32_t offset) {
	if (ul > 0) {
		return (offset + 0xFFF0) & 0xFFFF;
	}
	return (512 * step * (0u - (uint32_t) (int32_t) (ul * 4.0f)) + offset + 0xFFF0) & 0xFFFF;
}

// The fractional part of a matrix element, unsigned, in 16 fraction bits.
static uint32_t fraction16(float m) {
	return (uint32_t) (fabsf(m - truncf(m)) * 65536.0f);
}

// A single sprite (0x05, kind 0x15) at a vertex slot, sized by the viewport and its w.
static void singleSprite(struct F5b* s, uint32_t p) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	uint32_t w[8];
	for (int i = 0; i < 8; ++i) {
		w[i] = hleRd32(n, p + 4 * (uint32_t) i);
	}
	struct Vertex* v = &h->v[(w[0] >> 8 & 0xFF) / 5];
	if (clipFlags(v)) {
		return;
	}
	float sx, sy;
	spriteScreen(h, v, &sx, &sy);
	bool flip = w[0] & 1;
	uint64_t wg = v->w > 1 ? (uint64_t) v->w : 1;
	if (!wg) {
		// A w too large for 64 bits: the reference divides by zero. Nothing is drawn.
		return;
	}
	uint64_t vx = d16(h, 0x130) / 2, vy = d16(h, 0x132) / 2;
	uint64_t px = (w[5] & 0xFFFF0000) | w[6] >> 16, py = (w[5] & 0xFFFF) << 16 | (w[6] & 0xFFFF);
	uint64_t ax = w[3] >> 16, ay = w[3] & 0xFFFF;
	if (flip) {
		uint64_t t = ax;
		ax = ay, ay = t;
	}
	uint32_t ox = (uint32_t) (ax * vx * px / wg >> 16), oy = (uint32_t) (ay * vy * py / wg >> 16);
	float hx = (float) ox / 4.0f, hy = (float) oy / 4.0f;
	float ulx = sx - hx, lrx = sx + hx, uly = sy - hy, lry = sy + hy;
	if (lrx - ulx <= 0 || lry - uly <= 0 || !ox || !oy) {
		return;
	}
	uint32_t p4x = (w[4] & 0xFFFF0000) + fraction16(h->mvp[0]), p4y = (w[4] << 16) + fraction16(h->mvp[1]);
	if (flip) {
		uint32_t t = ox;
		ox = oy, oy = t;
	}
	uint32_t dsdx = p4x / ox / 1024 & 0xFFFF, dtdy = p4y / oy / 1024 & 0xFFFF, es = 0, et = 0;
	if (w[0] & 2) {
		dsdx = (65536 - dsdx) & 0xFFFF;
		es = w[4] >> 16;
	}
	if (w[0] & 4) {
		dtdy = (65536 - dtdy) & 0xFFFF;
		et = w[4] & 0xFFFF;
	}
	uint32_t st = spriteStart(ulx, flip ? dtdy : dsdx, es), tt = spriteStart(uly, flip ? dsdx : dtdy, et);
	runSublist(s);
	primDepthColour(s, v, w[7]);
	if (h->geometry & GEOM_FOG) {
		hleEmit(n, h, (uint64_t) 0x38 << 56 | ((w[7] & 0xFFFFFF00) | (uint32_t) (v->a * 255.0f)));
	}
	sendRect(s, ulx, uly, lrx, lry, (uint32_t) h->texTile, st, tt, dsdx, dtdy, flip);
}

// ---- Terrain

// The walk's state is kept in the struct (f5bWalkA mask1, f5bWalk16 mask2, desc and hoff, f5bWalk8
// sel, cb and cs) and lasts from task to task.
enum { WALK_CELLS, WALK_NEXT, WALK_A, WALK_B };

// The terrain triangle: unless outside the view, the blend flags at 0x100 shift along, the sub-list
// (when one is named) and a command pair kept in DMEM set the modes, and the triangle is drawn
// textured.
static void terrainTriangle(struct F5b* s, int v0, int v1, int v2) {
	struct Hle* h = s->h;
	if (outside(h, v0, v1, v2)) {
		return;
	}
	uint32_t b = d8(h, 0x103), c = (d8(h, 0x101) << 8 | d8(h, 0x102)) | b;
	wd16(h, 0x100, c);
	if (!(d32(h, 0x58C) & 0xFFFFFF)) {
		if (c) {
			replayPair(s, 0xE50 + b);
		}
		drawTriangle(s, v0, v1, v2, true);
		return;
	}
	runSublist(s);
	uint32_t mh = 0xEF000000 | h->modeH, ec = mh & ~0x300000u;
	wd32(h, 0xE50, mh);
	wd32(h, 0xE54, h->modeL);
	wd32(h, 0xE70, ec);
	wd32(h, 0xE60, ec | 0x100000);
	uint32_t gsel = d8(h, 0x101);
	if (gsel) {
		replayPair(s, 0xE50 + gsel);
	}
	drawTriangle(s, v0, v1, v2, true);
}

// A terrain cell at g: three corners through the corner table at 0xD58, coloured from 0xB78 by the
// colour offset, its blend flag set, then the terrain triangle.
static void terrainCell(struct F5b* s, uint32_t g) {
	struct Hle* h = s->h;
	uint32_t cb = h->f5bWalk8[1];
	uint32_t it[3] = { s16(h, g + 16) + cb, s16(h, g + 22) + cb, s16(h, g + 20) + cb };
	int slot[3];
	uint32_t alphaSum = 0;
	for (int t = 0; t < 3; ++t) {
		uint32_t addr = d16(h, 0xD58 + 2 * (it[t] / 2));
		if (addr < 0x600 || (addr - 0x600) / 40 >= VERTICES) {
			return;
		}
		slot[t] = (int) ((addr - 0x600) / 40);
		uint32_t c = s32(h, 0xB78 + 2 * it[t] + ((uint32_t) h->f5bWalk16[2] & 0xFFF));
		setColour(&h->v[slot[t]], c);
		alphaSum += c & 0xFF;
	}
	int32_t hoff = h->f5bWalk16[2];
	if (!hoff) {
		wd32(h, 0x100, 0);
	} else if (!alphaSum) {
		wd8(h, 0x103, 0);
	} else if (hoff > 0) {
		wd8(h, 0x103, 0x10);
	} else if (alphaSum != 765) {
		wd8(h, 0x103, 0);
	} else {
		// Blended toward a negative offset with all three alphas whole: the alphas from 0xB00.
		uint32_t at[3];
		for (int t = 0; t < 3; ++t) {
			at[t] = s8(h, 0xB00 + 2 * it[t] + ((uint32_t) hoff & 0xFFF));
		}
		if (!at[0] && !at[1] && !at[2]) {
			h->v[slot[0]].a = unit255(at[0]);
			wd8(h, 0x103, 0x20);
		} else {
			wd8(h, 0x103, 0x10);
			for (int t = 0; t < 3; ++t) {
				h->v[slot[t]].a = unit255(at[t]);
			}
		}
	}
	terrainTriangle(s, slot[0], slot[1], slot[2]);
}

// The walk over the cell masks, two cells a step, at most 4096 states.
static void terrainWalk(struct F5b* s, int state) {
	struct Hle* h = s->h;
	for (int step = 0; step < 4096; ++step) {
		switch (state) {
		case WALK_CELLS: {
			uint32_t g = (uint32_t) (h->f5bWalk16[1] - h->f5bWalk8[0]);
			terrainCell(s, g);
			terrainCell(s, g + 8);
			state = WALK_NEXT;
			break;
		}
		case WALK_NEXT:
			if (h->f5bWalk8[0] == 0x10) {
				state = WALK_B;
				break;
			}
			h->f5bWalk8[1] = (uint8_t) (h->f5bWalk8[1] + h->f5bWalk8[2]);
			if (!(h->f5bWalkA & 0xFF) && !(h->f5bWalk16[0] & 0xFF)) {
				return;
			}
			state = WALK_A;
			break;
		case WALK_A: {
			uint32_t m = h->f5bWalkA;
			h->f5bWalk8[0] = 0x10;
			h->f5bWalkA = (uint16_t) (m << 1);
			if (!(m & 0x80)) {
				state = WALK_B;
			} else if (!(m & 0x8000)) {
				state = WALK_CELLS;
			} else {
				return;
			}
			break;
		}
		default: {
			uint32_t m = (uint16_t) h->f5bWalk16[0];
			h->f5bWalk8[0] = 0;
			h->f5bWalk16[0] = (int16_t) (uint16_t) (m << 1);
			if (!(m & 0x80)) {
				state = WALK_NEXT;
			} else if (!(m & 0x8000)) {
				state = WALK_CELLS;
			} else {
				return;
			}
			break;
		}
		}
	}
}

// Terrain set-up (0x05, kind 0x0F before set-up is done): the height table's address, the shifts,
// the parameter block at 0xDD0-0xE4F, the row data at 0xC68 and the corner table at 0xD58.
static void terrainSetup(struct F5b* s, uint32_t p) {
	struct Hle* h = s->h;
	// The parameter block's halves taken from the command's words: offset, word, 1 for its high half.
	static const uint16_t halves[][3] = {
		{ 0xDD0, 2, 1 },  { 0xDD2, 14, 1 }, { 0xDD4, 2, 0 }, { 0xDD8, 2, 1 }, { 0xDDA, 14, 0 }, { 0xDDC, 2, 0 }, { 0xDE0, 4, 1 },
		{ 0xDE4, 6, 1 },  { 0xDE6, 8, 1 },  { 0xDE8, 4, 1 }, { 0xDEC, 6, 1 }, { 0xDEE, 8, 1 },  { 0xDF0, 4, 0 }, { 0xDF4, 6, 0 },
		{ 0xDF6, 8, 0 },  { 0xDF8, 4, 0 },  { 0xDFC, 6, 0 }, { 0xDFE, 8, 0 }, { 0xE00, 5, 1 },  { 0xE04, 7, 1 }, { 0xE06, 9, 1 },
		{ 0xE08, 5, 1 },  { 0xE0C, 7, 1 },  { 0xE0E, 9, 1 }, { 0xE10, 5, 0 }, { 0xE14, 7, 0 },  { 0xE16, 9, 0 }, { 0xE18, 5, 0 },
		{ 0xE1C, 7, 0 },  { 0xE1E, 9, 0 },  { 0xE20, 0, 0 }, { 0xE22, 13, 1 }, { 0xE24, 15, 1 }, { 0xE2C, 15, 0 },
	};
	uint32_t w[16];
	for (int i = 0; i < 16; ++i) {
		w[i] = hleRd32(s->n, p + 4 * (uint32_t) i);
	}
	wd32(h, 0x0F8, w[3]);
	wd8(h, 0x0FC, w[0] >> 16);
	wd8(h, 0x0FD, w[10]);
	wd8(h, 0x0FE, 0);
	wd8(h, 0x0FF, 0);
	for (size_t i = 0; i < sizeof(halves) / sizeof(*halves); ++i) {
		uint32_t word = w[halves[i][1]];
		wd16(h, halves[i][0], halves[i][2] ? word >> 16 : word & 0xFFFF);
	}
	wd16(h, 0xDDE, 0x0100);
	wd16(h, 0xE28, ((w[0] & 0xFFFF) + 255) & 0xFF00);
	wd16(h, 0xE2A, (w[11] & 0xFF) | (w[11] & 0x80 ? 0xFF00 : 0));
	wd32(h, 0xE30, 0x7FFF7FFF);
	wd32(h, 0xE34, w[12]);
	wd32(h, 0xE38, 0x7FFF7FFF);
	wd32(h, 0xE3C, w[12]);
	wd32(h, 0xE40, w[10]);
	wd32(h, 0xE44, w[10]);
	wd32(h, 0xE48, w[11]);
	wd32(h, 0xE4C, w[11]);
	copyIn(s, w[1] >> 8, 0xC68, 240);
	wd8(h, 0x37E, 0xFF);
	for (uint32_t k = 0; k < 28; ++k) {
		wd16(h, 0xD58 + 2 * k, 0x600 + 40 * k);
	}
	wd16(h, 0xD90, 0x0A60);
}

// Terrain update (0x05, kind 0x0F after set-up): the steps and parts of the parameter block.
static void terrainUpdate(struct F5b* s, uint32_t p) {
	struct Hle* h = s->h;
	uint32_t w[4];
	for (int i = 0; i < 4; ++i) {
		w[i] = hleRd32(s->n, p + 4 * (uint32_t) i);
	}
	uint32_t v = w[0] >> 16 & 0xFF, u = w[1] >> 24;
	wd32(h, 0x100, 0);
	wd16(h, 0xDB8, 0);
	wd16(h, 0xDBC, w[0] & 0xFFFF);
	wd32(h, 0xDC0, v << 24 | 0xFFFF);
	wd32(h, 0xDC4, 2 * v);
	wd32(h, 0xDC8, v << 24);
	wd32(h, 0xDCC, u);
	wd16(h, 0xDD6, 2 * u);
	wd16(h, 0xDE2, w[2] >> 16);
	wd16(h, 0xDEA, w[2] >> 16);
	wd16(h, 0xDF2, w[2] & 0xFFFF);
	wd16(h, 0xDFA, w[2] & 0xFFFF);
	wd16(h, 0xE02, w[3] >> 16);
	wd16(h, 0xE0A, w[3] >> 16);
	wd16(h, 0xE12, w[3] & 0xFFFF);
	wd16(h, 0xE1A, w[3] & 0xFFFF);
	wd16(h, 0xE26, w[1] >> 8 & 0xFFFF);
	wd16(h, 0xE2E, w[1] >> 8 & 0xFFFF);
}

// s times t over 2^32, at most max, or 0 when their signs differ (both taken as signed words).
static uint32_t terrainClamp(uint32_t s, uint32_t t, uint32_t max) {
	if ((s ^ t) & 0x80000000) {
		return 0;
	}
	uint64_t v = (uint64_t) ((int64_t) (int32_t) s * (int32_t) t) >> 32;
	return v < max ? (uint32_t) v : max;
}

// A channel's blend of the row's two colours by k.
static inline uint32_t terrainBlend(uint32_t f3, uint32_t k, uint32_t c2, uint32_t c1) {
	return (((f3 * c2 + k * c1) * 2 >> 16) + 1) & 0xFF;
}

// One terrain row's state as the rows are generated.
struct TerrainRow {
	uint32_t x, z, flag, e, y;
};

// Terrain rows (0x05, kind 0x09 unlit, 0x0C lit): two rows of points and colours generated in DMEM,
// loaded into the vertex buffer, then the walk.
static void terrainRows(struct F5b* s, uint32_t p, bool lit) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	uint32_t w[6];
	for (int i = 0; i < 6; ++i) {
		w[i] = hleRd32(n, p + 4 * (uint32_t) i);
	}
	if (lit) {
		copyIn(s, d32(h, 0x0F8) & 0xFFFFFF, 0x380, 512);
	}
	uint32_t src = w[0] & 0xFFF, dst0 = s32(h, src) >> 16, dst1 = s32(h, src + 8) >> 16, stride = d16(h, 0xDBC);
	uint32_t a4 = w[4] & 0xFFFFFF, a5 = w[5] & 0xFFFFFF;
	copyIn(s, a4, dst0, 40);
	copyIn(s, a4 + stride, dst1, 40);
	if (w[0] & 0x8000) {
		copyIn(s, a5, dst0 + 0x78, 40);
		copyIn(s, a5 + stride, dst1 + 0x78, 40);
	}
	uint32_t cxw = (uint32_t) ((int32_t) (int8_t) (w[1] >> 24) * 65536) - d16(h, 0xDD0);
	int64_t cx = (int32_t) cxw;
	uint32_t c2 = (uint32_t) ((uint64_t) (cx * cx) >> 16);
	uint32_t g = cxw * d16(h, 0xDC6) + (d16(h, 0xDCE) << 16);
	struct TerrainRow row[2];
	uint32_t sr[2] = { w[1] + d16(h, 0xDC0), w[1] };
	for (int r = 0; r < 2; ++r) {
		row[r].x = (sr[r] >> 24) << 8;
		row[r].z = (sr[r] >> 8 & 0xFF) << 8;
		row[r].flag = (sr[r] & 0xFF) << 8;
		int64_t dz = (int32_t) ((uint32_t) ((int32_t) (int8_t) (sr[r] >> 8) * 65536) - d16(h, r ? 0xDDC : 0xDD4));
		row[r].e = c2 + (uint32_t) ((uint64_t) (dz * dz) >> 16);
		row[r].y = 0;
	}
	uint32_t lI = d16(h, 0xE2C) << 16 | d16(h, 0xE24);
	uint32_t kk = d16(h, 0xDF0) << 16 | d16(h, 0xDE0), ll = d16(h, 0xDF2) << 16 | d16(h, 0xDE2);
	uint32_t mm = d16(h, 0xDF4) << 16 | d16(h, 0xDE4), nn = d16(h, 0xDF6) << 16 | d16(h, 0xDE6);
	uint32_t oo = d16(h, 0xE10) << 16 | d16(h, 0xE00), pp = d16(h, 0xE12) << 16 | d16(h, 0xE02);
	uint32_t qq = d16(h, 0xE14) << 16 | d16(h, 0xE04), rr = d16(h, 0xE16) << 16 | d16(h, 0xE06);
	uint32_t mmax = d16(h, 0xE34), nmax = d16(h, 0xE36), e40 = d32(h, 0xE40), e48 = d32(h, 0xE48);
	uint32_t h20 = d16(h, 0xE20), h22 = d16(h, 0xE22), h26 = d16(h, 0xE26), h28 = d16(h, 0xE28), h2A = d16(h, 0xE2A);
	uint32_t hD2 = d16(h, 0xDD2), hDA = d16(h, 0xDDA), gstep = d16(h, 0xDD6) << 16, sh0 = d8(h, 0x0FC), sh1 = d8(h, 0x0FD);
	for (uint32_t at = w[4] >> 24; at <= w[5] >> 24; at += 4) {
		uint32_t j[2], k[2], l[2], m[2], nf[2];
		for (int r = 0; r < 2; ++r) {
			uint32_t e = row[r].e;
			uint64_t jv = (uint64_t) e * lI >> 16;
			jv *= jv;
			j[r] = (uint32_t) (jv >> 47 & 0xFFFF);
			if (j[r] > 0x7FFF) {
				j[r] = 0x7FFF;
			}
			k[r] = terrainClamp(kk - e, oo, 0x7FFF);
			l[r] = terrainClamp(ll - e, pp, 0x7FFF);
			m[r] = terrainClamp(mm - e, qq, mmax);
			nf[r] = terrainClamp(nn - e, rr, nmax);
		}
		for (int r = 0; r < 2; ++r) {
			uint32_t a = (s32(h, src + 8 * (uint32_t) r) >> 16) + at;
			uint32_t fac = 65534 - m[r] - nf[r], f3 = 0x7FFF - k[r], kr = k[r], lr = l[r], jr = j[r];
			// Colours by byte position: 3 red, 2 green, 1 blue, 0 alpha.
			uint32_t c1[4], c2c[4];
			if (lit) {
				uint32_t u1 = s32(h, a), u2 = s32(h, a + 0x78);
				for (int b = 1; b <= 3; ++b) {
					c1[b] = (fac * (u1 >> 8 * b & 0xFF) + m[r] * (e40 >> 8 * b & 0xFF) + nf[r] * (e48 >> 8 * b & 0xFF)) >> 16 & 0xFF;
				}
				int32_t t1 = (int8_t) d8(h, 0x380 + ((u1 + sh0) & 0xFF)), t2 = (int8_t) d8(h, 0x380 + ((u2 + sh1) & 0xFF));
				uint32_t y5 = ((uint32_t) t1 * (h2A << 16 | h22) + (uint32_t) t2 * (hDA << 16 | hD2)) >> 16;
				uint32_t y6 = (y5 + h20) & 0xFFFF;
				uint32_t y7 = ((0x7FFF - kr) * y6 + kr * h28) >> 16;
				row[r].y = ((0x7FFF - jr) * y7 + jr * h26) >> 16;
				uint32_t a1 = d8(h, (uint32_t) (0x4FF + t2));
				for (int b = 1; b <= 3; ++b) {
					uint32_t vc = ((255 - a1) * (u2 >> 8 * b & 0xFF) + 255 * a1) / 256;
					c2c[b] = (fac * vc + m[r] * (e40 >> 8 * b & 0xFF) + nf[r] * (e48 >> 8 * b & 0xFF)) >> 16 & 0xFF;
					c2c[b] = terrainBlend(f3, kr, c2c[b], c1[b]);
				}
				c1[0] = kr * kr >> 22;
				c2c[0] = ((((0x7FFF - lr) * a1 + lr * 255) * 2 >> 16) + 1) & 0xFF;
			} else {
				uint32_t vv = s32(h, src + 0x20 + 4 * (uint32_t) r), dlt = at & 4 ? 4 : 0;
				uint32_t a3 = (vv >> 16) + at + dlt, a4b = (vv & 0xFFFF) + at - dlt, f1 = 0x7FFF - lr, ys[2];
				for (int half = 0; half < 2; ++half) {
					uint32_t off = half ? 0x78 : 0, uw = s32(h, a + off);
					uint32_t* c = half ? c2c : c1;
					for (int b = 1; b <= 3; ++b) {
						uint32_t tb = (s8(h, a3 + off + (uint32_t) b) + s8(h, a4b + off + (uint32_t) b)) / 2;
						uint64_t va = f1 * (uw >> 8 * b & 0xFF) + lr * tb;
						va = va * fac >> 16;
						c[b] = (uint32_t) ((2 * va + (uint64_t) m[r] * (e40 >> 8 * b & 0xFF) + (uint64_t) nf[r] * (e48 >> 8 * b & 0xFF)) >> 16 & 0xFF);
					}
					uint32_t ta = 128 * s8(h, a3 + off) + 128 * s8(h, a4b + off);
					uint32_t vy = f1 * (uw & 0xFF) * 256 / 65536 + lr * ta / 65536;
					ys[half] = (vy * (0x7FFF - jr) + jr * h26) >> 16;
				}
				for (int b = 1; b <= 3; ++b) {
					c2c[b] = terrainBlend(f3, kr, c2c[b], c1[b]);
				}
				row[r].y = (f3 * ys[1] + kr * ys[0]) * 2 >> 16;
				c1[0] = c2c[0] = kr * kr >> 22;
			}
			ws32(h, a + 0xF0, c1[3] << 24 | c1[2] << 16 | c1[1] << 8 | c1[0]);
			ws32(h, a + 0x168, c2c[3] << 24 | c2c[2] << 16 | c2c[1] << 8 | c2c[0]);
		}
		for (int r = 0; r < 2; ++r) {
			uint32_t pv = (r ? 0x1C0 : 0x170) + 2 * at;
			ws16(h, pv, row[r].y);
			ws16(h, pv + 2, row[r].x);
			ws16(h, pv + 4, row[r].flag);
			ws16(h, pv + 6, row[r].z);
		}
		uint32_t dc0 = d16(h, 0xDC0), dc6 = d16(h, 0xDC6), dce = d16(h, 0xDCE);
		row[0].x = (row[0].x + dc0) & 0xFFFF;
		row[1].x = (row[1].x + dc0) & 0xFFFF;
		row[0].flag = (row[0].flag + dc6) & 0xFFFF;
		row[1].flag = (row[1].flag + dce) & 0xFFFF;
		row[0].e += g;
		row[1].e += g;
		g += gstep;
	}
	// The rows into the vertex buffer: x gets the base's z added as well as its x; z gets no base.
	uint32_t b[3];
	vertexBase(h, b);
	for (int r = 0; r < 2; ++r) {
		uint32_t rd = r ? w[2] & 0xFFFF : w[2] >> 16, pbase = r ? 0x1C0 : 0x170;
		uint32_t cnt = rd & 0x1F, off = rd >> 5 & 0x7FF, to = (s32(h, src + (r ? 0x18 : 0x10)) >> 16) + 5 * off;
		if (to < 0x600) {
			continue;
		}
		for (uint32_t i = 0; i < cnt; ++i) {
			uint32_t slot = (to - 0x600) / 40 + i, pa = pbase + off + 8 * i;
			if (slot < VERTICES) {
				transform(h->mvp, (int16_t) (s16(h, pa + 2) + b[0] + b[2]), (int16_t) (s16(h, pa) + b[1]), (int16_t) s16(h, pa + 6), &h->v[slot]);
			}
		}
	}
	// The walk's masks and corner indices from the command, read as the microcode reads them.
	h->f5bWalkA = (uint16_t) hleRd16(n, (p + 14) ^ 2);
	h->f5bWalk16[0] = hleRd16(n, (p + 12) ^ 2);
	h->f5bWalk8[1] = n->rdram[((p + 2) ^ 3) & (RDRAM_SIZE - 1)];
	h->f5bWalk8[2] = n->rdram[((p + 6) ^ 3) & (RDRAM_SIZE - 1)];
	h->f5bWalk16[1] = (int16_t) src;
	h->f5bWalk16[2] = (int16_t) d16(h, 0xDB8);
	h->f5bWalk8[0] = 0;
	terrainWalk(s, WALK_A);
}

// 0xBE: the colour offset, texture coordinates for the four corners of the current cell pair, then
// the walk.
static void terrainCorners(struct F5b* s, uint32_t w0, uint32_t w1) {
	struct Hle* h = s->h;
	static const uint32_t offsets[4] = { 16, 22, 20, 30 };
	h->f5bWalk16[2] = (int16_t) w0;
	uint32_t g = (uint32_t) (h->f5bWalk16[1] - h->f5bWalk8[0]);
	int slot[4];
	for (int i = 0; i < 4; ++i) {
		uint32_t ic = (s16(h, g + offsets[i]) + h->f5bWalk8[1]) / 2;
		// A signed slot, truncated toward zero: addresses just below 0x600 give slot 0.
		slot[i] = ((int32_t) d16(h, 0xD58 + 2 * ic) - 0x600) / 40;
		if (slot[i] < 0 || slot[i] >= VERTICES) {
			return;
		}
	}
	float t1 = (float) (int16_t) w1 / 32.0f, s2 = (float) (int16_t) (w1 >> 16) / 32.0f;
	h->v[slot[0]].s = 0, h->v[slot[0]].t = t1;
	h->v[slot[1]].s = s2, h->v[slot[1]].t = 0;
	h->v[slot[2]].s = 0, h->v[slot[2]].t = 0;
	h->v[slot[3]].s = s2, h->v[slot[3]].t = t1;
	terrainWalk(s, WALK_CELLS);
}

// Geometry generation (0x05), by the kind in the second word's low byte. Returns the length.
static uint32_t generate(struct F5b* s, uint32_t p, uint32_t w0, uint32_t w1) {
	struct Hle* h = s->h;
	switch (w1 & 0xFF) {
	case 0x09:
		terrainRows(s, p, false);
		return 24;
	case 0x0C:
		terrainRows(s, p, true);
		return 24;
	case 0x0F:
		if (!d8(h, 0x37E)) {
			terrainSetup(s, p);
			return 64;
		}
		terrainUpdate(s, p);
		return 16;
	case 0x15:
		singleSprite(s, p);
		return 32;
	case 0x18:
		generatedVertices(h, w0, w1);
		return 8;
	case 0x24:
		pointSprites(s, p);
		return 40;
	case 0x27:
		particles(s, p);
		return 24;
	case 0x4F:
		wd8(h, 0x37E, 0);
		return 8;
	default:
		return 8;
	}
}

// ---- Lists

// A list entered at x on a level: its header's first word is the level's continuation, its commands
// start at x + 8.
static void enterList(struct F5b* s, uint32_t x, int level) {
	s->h->f5Jump[level] = hleRd32(s->n, x) & 0xFFFFFF;
	s->pc[level] = x + 8;
}

// The sub-list named by D32(0x58C), run one level deeper until it ends, hits an end-of-list pair or
// runs a command followed by 0xBD (whose words it keeps at 0xE58). Then 0x58C is cleared.
static void runSublist(struct F5b* s) {
	struct Hle* h = s->h;
	uint32_t list = d32(h, 0x58C) & 0xFFFFFF;
	if (!list || s->level + 1 > DL_DEPTH) {
		return;
	}
	int l0 = s->level + 1;
	s->level = l0;
	enterList(s, list, l0);
	for (uint32_t i = 0; i < 1u << 20 && !s->halted && s->level >= l0; ++i) {
		uint32_t x = s->pc[s->level], w0 = hleRd32(s->n, x), w1 = hleRd32(s->n, x + 4);
		if (w0 == 0xB8000000 && w1 == 0xFFFFFFFF) {
			break;
		}
		uint32_t next = hleRd32(s->n, x + 8) >> 24;
		runCommand(s);
		if (next == 0xBD) {
			wd32(h, 0xE58, w0);
			wd32(h, 0xE5C, w1);
			break;
		}
	}
	s->level = l0 - 1;
	wd32(h, 0x58C, 0);
}

// One command at the current level.
static void runCommand(struct F5b* s) {
	struct N64* n = s->n;
	struct Hle* h = s->h;
	int l = s->level;
	uint32_t p = s->pc[l], w0 = hleRd32(n, p), w1 = hleRd32(n, p + 4), op = w0 >> 24, len = 8;
	switch (op) {
	case 0x01:
		moveMemory(s, w0, w1);
		break;
	case 0x02:
		// The DMA list.
		wd32(h, 0xFD4, w1 + 8);
		wd32(h, 0xFD8, hleRd32(n, w1 & 0xFFFFFF));
		wd32(h, 0xFDC, w0 & 0x1FF);
		break;
	case 0x05:
		len = generate(s, p, w0, w1);
		break;
	case 0x06:
		// Call: skipped past the deepest level.
		if (l + 1 > DL_DEPTH) {
			break;
		}
		s->pc[l] = p + 8;
		s->level = l + 1;
		enterList(s, hleAddress(h, w1), l + 1);
		return;
	case 0x07:
		enterList(s, hleAddress(h, w1), l);
		return;
	case 0xB4:
	case 0xBF:
		len = triangles(s, p, op);
		break;
	case 0xB5:
		// Continue at the level's continuation address.
		enterList(s, h->f5Jump[l], l);
		return;
	case 0xB8:
		if (l == 0) {
			s->halted = true;
		} else {
			s->level = l - 1;
		}
		return;
	case 0xBE:
		terrainCorners(s, w0, w1);
		break;
	case 0xE4:
	case 0xE5:
		// Two words sent as they are (0xE4 after the sub-list), the second pair read last.
		if (op == 0xE4) {
			runSublist(s);
		}
		hleEmit(n, h, (uint64_t) w0 << 32 | w1);
		hleEmit(n, h, (uint64_t) hleRd32(n, p + 8) << 32 | hleRd32(n, p + 12));
		len = 16;
		break;
	default:
		stateCommand(s, w0, w1);
		break;
	}
	if (s->level == l) {
		s->pc[l] = p + len;
	}
}

void hleF5bTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry) {
	struct F5b s = { .n = n, .h = h, .dry = dry };
	uint32_t data = be32(task + 0x18) & 0xFFFFFF, size = be32(task + 0x1C), list = be32(task + 0x30) & 0xFFFFFF;
	// The task's data loaded into DMEM up to its size (at most 0xFC0); the rest carries over.
	uint32_t load = size < 0xFC0 ? size : 0xFC0;
	for (uint32_t i = 0; i < load; ++i) {
		h->f5bDmem[i] = n->rdram[(data + (i ^ 3)) & (RDRAM_SIZE - 1)];
	}
	static const uint16_t cleared[] = { 0x11C, 0x120, 0x124, 0x37C, 0x58C, 0x5B0, 0x5B4 };
	for (size_t i = 0; i < sizeof(cleared) / sizeof(*cleared); ++i) {
		wd32(h, cleared[i], 0);
	}
	enterList(&s, list, 0);
	for (uint32_t i = 0; i < 1u << 22 && !s.halted; ++i) {
		runCommand(&s);
	}
}
