/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle.h"

// FAMILY_F5A, known by its code's hash alone. Each task runs whole here, from the task's display list
// to its end. Every list (the task's, and each one called or branched to) starts with an 8-byte header
// whose first word holds the level's jump target; its commands follow. Vertices are 8 bytes (x, y and z
// halves); triangles take their colours from a table of words and their texture coordinates from the
// command itself; one command generates terrain patches (heights and colours in RDRAM) or a quad,
// another draws a sprite as a texture rectangle at a vertex.
//
// Every float operation here (the conversions of wide integers and the divisions by 255 included) is
// done as written, at run time, in whatever rounding mode the game left the FPU in: none is set,
// assumed, or replaced by a value worked out in advance.

// The most commands a task runs.
enum { STEPS = 1 << 22 };

// ---- Vertices

// A vertex's position from integer coordinates through mvp (row vectors), each sum left to right; y
// comes out negated.
static void place(const struct Hle* h, struct Vertex* v, int x, int y, int z) {
	const float* m = h->mvp;
	float fx = (float) x, fy = (float) y, fz = (float) z;
	float px = fx * m[0] + fy * m[4] + fz * m[8] + m[12];
	float py = fx * m[1] + fy * m[5] + fz * m[9] + m[13];
	float pz = fx * m[2] + fy * m[6] + fz * m[10] + m[14];
	float pw = fx * m[3] + fy * m[7] + fz * m[11] + m[15];
	v->x = px, v->y = -py, v->z = pz, v->w = pw;
}

// z / w, 0 when w is 0 (of either sign).
static float depthOf(const struct Vertex* v) {
	return v->w != 0 ? v->z / v->w : 0;
}

// A texture coordinate v (a signed half) through the scales a and b (0-65535): v a / 65536 rounded down,
// plus v b, as a signed half.
static int16_t texScaled(int32_t v, uint32_t a, uint32_t b) {
	return (int16_t) (uint16_t) ((uint32_t) ((v * (int32_t) a) >> 16) + (uint32_t) v * b);
}

// A vertex's colour from an RGBA word (red in the top byte), fog's alpha with fog on, and with an S/T
// word (S in the high half, T in the low) its texture coordinates: through the scales of f5TexScale,
// then / 32 with persp, / 16 without. Each byte / 255 is divided here, in the rounding mode the game
// left the FPU in (not hleUnit255's table, worked out to nearest).
static void prepare(const struct Hle* h, struct Vertex* v, uint32_t colour, bool textured, uint32_t st, bool persp) {
	v->r = (float) (colour >> 24) / 255.0f;
	v->g = (float) (colour >> 16 & 0xFF) / 255.0f;
	v->b = (float) (colour >> 8 & 0xFF) / 255.0f;
	v->a = (float) (colour & 0xFF) / 255.0f;
	if (h->geometry & GEOM_FOG) {
		v->a = hleFogAlpha(h, v);
	}
	if (textured) {
		float d = persp ? 32.0f : 16.0f;
		uint32_t a = h->f5TexScale[0], b = h->f5TexScale[1];
		v->s = (float) texScaled((int16_t) (st >> 16), a >> 16, b >> 16) / d;
		v->t = (float) texScaled((int16_t) st, a & 0xFFFF, b & 0xFFFF) / d;
	}
}

// 0x04: count vertices (8 bytes each, the signed halves x, y, z) from the segmented address into the
// buffer from slot 0. Only their positions change.
static void loadVertices(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	int count = w0 >> 10 & 0x3F;
	uint32_t a = hleAddress(h, w1);
	for (int i = 0; i < count; ++i, a += 8) {
		place(h, &h->v[i], hleRd16(n, a), hleRd16(n, a + 2), hleRd16(n, a + 4));
	}
}

// ---- Triangles

// The triangle (a, b, c) drawn from corner k: (a, b, c), (b, c, a) or (c, a, b). Flat shading takes the
// first corner's colour.
static void drawFrom(struct N64* n, struct Hle* h, int a, int b, int c, int k) {
	if (k == 0) {
		hleDrawTriangle(n, h, a, b, c);
	} else if (k == 1) {
		hleDrawTriangle(n, h, b, c, a);
	} else {
		hleDrawTriangle(n, h, c, a, b);
	}
}

// 0xBF (one triangle) and 0xB4 (two): the vertex numbers (times 5) in the second word, colour table
// offsets in the third, and when textured (bit 1) the S/T words from the fifth on. Returns the
// command's size.
static uint32_t triangles(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1, bool two) {
	static const int shifts[4] = { 16, 8, 0, 24 };
	int vs[4];
	for (int i = 0; i < 4; ++i) {
		vs[i] = (int) (w1 >> shifts[i] & 0xFF) / 5;
	}
	uint32_t offsets = hleRd32(n, pc + 8);
	bool textured = w0 & 2;
	bool persp = h->modeH & 0x80000;
	for (int i = 0; i < (two ? 4 : 3); ++i) {
		uint32_t colour = hleRd32(n, h->f5Colors + (offsets >> shifts[i] & 0xFF));
		uint32_t st = textured ? hleRd32(n, pc + 16 + 4 * (uint32_t) i) : 0;
		prepare(h, &h->v[vs[i]], colour, textured, st, persp);
	}
	// Both cull bits: back faces only, for this command's triangles.
	uint32_t geometry = h->geometry;
	bool both = (geometry & (GEOM_CULL_FRONT | GEOM_CULL_BACK)) == (GEOM_CULL_FRONT | GEOM_CULL_BACK);
	if (both) {
		h->geometry &= ~(uint32_t) GEOM_CULL_FRONT;
	}
	int k = (int) (w1 >> 24 & 3) % 3;
	drawFrom(n, h, vs[0], vs[1], vs[2], k);
	if (two) {
		drawFrom(n, h, vs[0], vs[2], vs[3], k);
	}
	if (both) {
		h->geometry = geometry;
	}
	return textured ? 32 : 16;
}

// ---- Generated patches and quads (0x05)

// A patch's tables. A pair: its two sources, then the height's target and the colour's. Options 1-4
// each average their pairs and add their extra triangles; weights 1-4 weigh the same pairs (but for the
// 3 x 3 patch's weight 2), and weight 5 its own pairs.
struct Patch {
	int size, on, pairs, extras, lastPairs, fixedCount;
	uint8_t option[4][2][4], weight[4][2][4], extra[4][2][3], last[8][4], fixed[32][3];
};

static const struct Patch patch5 = {
	.size = 5, .on = 1, .pairs = 2, .extras = 2, .lastPairs = 8, .fixedCount = 32,
	.option = { { { 0, 2, 1, 1 }, { 2, 4, 3, 3 } }, { { 20, 22, 21, 21 }, { 22, 24, 23, 23 } },
	            { { 0, 10, 5, 5 }, { 10, 20, 15, 15 } }, { { 4, 14, 9, 9 }, { 14, 24, 19, 19 } } },
	.weight = { { { 0, 2, 1, 1 }, { 2, 4, 3, 3 } }, { { 20, 22, 21, 21 }, { 22, 24, 23, 23 } },
	            { { 0, 10, 5, 5 }, { 10, 20, 15, 15 } }, { { 4, 14, 9, 9 }, { 14, 24, 19, 19 } } },
	.extra = { { { 0, 10, 5 }, { 10, 20, 15 } }, { { 4, 9, 14 }, { 14, 19, 24 } }, { { 0, 1, 2 }, { 2, 3, 4 } },
	           { { 22, 24, 23 }, { 20, 22, 21 } } },
	.last = { { 0, 12, 6, 6 }, { 2, 12, 7, 7 }, { 2, 14, 8, 8 }, { 10, 12, 11, 11 }, { 12, 14, 13, 13 },
	          { 10, 22, 16, 16 }, { 12, 22, 17, 17 }, { 12, 24, 18, 18 } },
	.fixed = { { 0, 6, 1 }, { 0, 5, 6 }, { 1, 7, 2 }, { 1, 6, 7 }, { 2, 8, 3 }, { 5, 11, 6 }, { 2, 7, 8 },
	           { 5, 10, 11 }, { 3, 9, 4 }, { 3, 8, 9 }, { 6, 12, 7 }, { 6, 11, 12 }, { 10, 16, 11 }, { 7, 13, 8 },
	           { 10, 15, 16 }, { 7, 12, 13 }, { 8, 14, 9 }, { 11, 17, 12 }, { 8, 13, 14 }, { 11, 16, 17 },
	           { 15, 21, 16 }, { 12, 18, 13 }, { 15, 20, 21 }, { 12, 17, 18 }, { 13, 19, 14 }, { 16, 22, 17 },
	           { 16, 21, 22 }, { 13, 18, 19 }, { 17, 23, 18 }, { 17, 22, 23 }, { 18, 24, 19 }, { 18, 23, 24 } },
};

// Option 2 averages its height into H9, which no vertex uses; weight 2 weighs H7.
static const struct Patch patch3 = {
	.size = 3, .on = 2, .pairs = 1, .extras = 1, .lastPairs = 1, .fixedCount = 8,
	.option = { { { 0, 2, 1, 1 } }, { { 6, 8, 9, 7 } }, { { 0, 6, 3, 3 } }, { { 2, 8, 5, 5 } } },
	.weight = { { { 0, 2, 1, 1 } }, { { 6, 8, 7, 7 } }, { { 0, 6, 3, 3 } }, { { 2, 8, 5, 5 } } },
	.extra = { { { 0, 6, 3 } }, { { 2, 5, 8 } }, { { 0, 1, 2 } }, { { 6, 8, 7 } } },
	.last = { { 0, 8, 4, 4 } },
	.fixed = { { 0, 3, 4 }, { 0, 4, 1 }, { 1, 4, 5 }, { 1, 5, 2 }, { 3, 6, 7 }, { 3, 7, 4 }, { 4, 7, 8 }, { 4, 8, 5 } },
};

// A pair averaged: the height's sum halved toward zero, each colour byte's sum halved down.
static void average(int16_t* hs, uint32_t* cs, const uint8_t* p) {
	hs[p[2]] = (int16_t) ((hs[p[0]] + hs[p[1]]) / 2);
	uint32_t a = cs[p[0]], b = cs[p[1]], c = 0;
	for (int s = 0; s < 32; s += 8) {
		c |= ((a >> s & 0xFF) + (b >> s & 0xFF)) >> 1 << s;
	}
	cs[p[3]] = c;
}

// A pair weighed by w (1-65535): target (65536 - w) plus the sources' sum times w halved, / 65536 (each
// halving and division rounding down).
static void weigh(int16_t* hs, uint32_t* cs, const uint8_t* p, uint32_t w) {
	int32_t iw = (int32_t) w;
	int32_t v = hs[p[2]] * (65536 - iw) + ((hs[p[0]] + hs[p[1]]) * iw >> 1);
	hs[p[2]] = (int16_t) (v >> 16);
	uint32_t a = cs[p[0]], b = cs[p[1]], t = cs[p[3]], c = 0;
	for (int s = 0; s < 32; s += 8) {
		uint32_t u = (t >> s & 0xFF) * (65536 - w) + (((a >> s & 0xFF) + (b >> s & 0xFF)) * w >> 1);
		c |= u >> 16 << s;
	}
	cs[p[3]] = c;
}

// A triangle of buffer vertices and its depth key.
struct Tri {
	uint8_t v[3];
	int32_t key;
};

// The patch's steps, grid and triangles, from its heights and colours (data order) and the command's
// words.
static void runPatch(struct N64* n, struct Hle* h, const struct Patch* p, int16_t* hs, uint32_t* cs, const uint32_t* w) {
	const uint32_t options[4] = { w[1] >> 8 & 0xFF, w[1] & 0xFF, w[1] >> 24, w[1] >> 16 & 0xFF };
	const uint32_t weights[5] = { w[6] & 0xFFFF, w[7] >> 16, w[5] & 0xFFFF, w[6] >> 16, w[5] >> 16 };
	struct Tri tris[40];
	int count = 0;
	for (int k = 0; k < 4; ++k) {
		if (options[k] == (uint32_t) p->on) {
			for (int j = 0; j < p->pairs; ++j) {
				average(hs, cs, p->option[k][j]);
			}
			for (int j = 0; j < p->extras; ++j, ++count) {
				memcpy(tris[count].v, p->extra[k][j], 3);
			}
		}
		if (weights[k]) {
			for (int j = 0; j < p->pairs; ++j) {
				weigh(hs, cs, p->weight[k][j], weights[k]);
			}
		}
	}
	if (weights[4]) {
		for (int j = 0; j < p->lastPairs; ++j) {
			weigh(hs, cs, p->last[j], weights[4]);
		}
	}
	for (int j = 0; j < p->fixedCount; ++j, ++count) {
		memcpy(tris[count].v, p->fixed[j], 3);
	}

	// The grid: data index c + size r (rows of the data) to buffer vertex size c + r. Sums of 16-bit
	// values wrap to signed halves.
	int size = p->size;
	uint32_t x0 = w[8] >> 16, y0 = (w[8] & 0xFFFF) << 4, z0 = w[9] >> 16, g = w[9] & 0xFFFF, tex = w[7] & 0xFFFF;
	for (int c = 0; c < size; ++c) {
		for (int r = 0; r < size; ++r) {
			int x = (int16_t) (uint16_t) (x0 + (uint32_t) c * g);
			int y = (int16_t) (uint16_t) ((uint16_t) hs[c + size * r] + y0);
			int z = (int16_t) (uint16_t) (z0 + (uint32_t) r * g);
			place(h, &h->v[size * c + r], x, y, z);
		}
	}
	// Colours and texture coordinates: S tex c, T tex (size - 1) less tex r (borrowing from S below 0).
	for (int c = 0; c < size; ++c) {
		for (int r = 0; r < size; ++r) {
			uint32_t st = ((tex * (uint32_t) c & 0xFFFF) << 16) + (tex * (uint32_t) (size - 1) & 0xFFFF) - (uint32_t) r * tex;
			prepare(h, &h->v[size * c + r], cs[c + size * r], true, st, false);
		}
	}

	// Each triangle's key: its corners' depths on screen (times 32768) added and / 3; drawn largest key
	// first, equal keys in list order.
	int32_t depths[25];
	for (int i = 0; i < size * size; ++i) {
		depths[i] = (int32_t) ((depthOf(&h->v[i]) * h->vscale[2] + h->vtrans[2]) * 32768.0f);
	}
	for (int i = 0; i < count; ++i) {
		const uint8_t* t = tris[i].v;
		tris[i].key = (int32_t) ((uint32_t) depths[t[0]] + (uint32_t) depths[t[1]] + (uint32_t) depths[t[2]]) / 3;
	}
	for (int i = 1; i < count; ++i) {
		struct Tri t = tris[i];
		int j = i;
		for (; j > 0 && tris[j - 1].key < t.key; --j) {
			tris[j] = tris[j - 1];
		}
		tris[j] = t;
	}
	for (int i = 0; i < count; ++i) {
		hleDrawTriangle(n, h, tris[i].v[0], tris[i].v[1], tris[i].v[2]);
	}
}

// The quad: buffer vertices 0-3 at the grid's corners, their heights (as they are) from the second and
// third words, colours from the fourth to seventh; drawn as two triangles, the one at the deeper of
// vertices 1 and 2 first.
static void quad(struct N64* n, struct Hle* h, const uint32_t* w) {
	uint32_t x0 = w[8] >> 16, y0 = (w[8] & 0xFFFF) << 4, z0 = w[9] >> 16, g = w[9] & 0xFFFF, tex = w[7] & 0xFFFF;
	const uint32_t heights[4] = { w[1] >> 16, w[1] & 0xFFFF, w[2] >> 16, w[2] & 0xFFFF };
	for (int i = 0; i < 4; ++i) {
		int x = (int16_t) (uint16_t) (x0 + (i & 1 ? g : 0));
		int y = (int16_t) (uint16_t) (y0 + heights[i]);
		int z = (int16_t) (uint16_t) (z0 + (i & 2 ? g : 0));
		place(h, &h->v[i], x, y, z);
	}
	const uint32_t sts[4] = { tex, tex << 16 | tex, 0, tex << 16 };
	for (int i = 0; i < 4; ++i) {
		prepare(h, &h->v[i], w[3 + i], true, sts[i], false);
	}
	float d1 = depthOf(&h->v[1]), d2 = depthOf(&h->v[2]);
	if (d2 > d1) {
		hleDrawTriangle(n, h, 0, 1, 3);
		hleDrawTriangle(n, h, 0, 3, 2);
	} else {
		hleDrawTriangle(n, h, 0, 3, 2);
		hleDrawTriangle(n, h, 0, 1, 3);
	}
}

// 0x05 (40 bytes): mode 0 a 5 x 5 patch (sub 0) or a 3 x 3 one (sub 1), mode 2 a quad. The data
// addresses are physical.
static void generate(struct N64* n, struct Hle* h, uint32_t pc) {
	uint32_t w[10];
	for (int i = 0; i < 10; ++i) {
		w[i] = hleRd32(n, pc + 4 * (uint32_t) i);
	}
	uint32_t mode = w[0] >> 8 & 0xFF, sub = w[0] & 0xFF;
	if (mode == 2) {
		quad(n, h, w);
		return;
	}
	if (mode != 0 || sub > 1) {
		return;
	}
	int16_t hs[25] = { 0 };
	uint32_t cs[25] = { 0 };
	if (sub == 0) {
		// 25 colour words and 25 signed byte heights (times 16).
		uint32_t ac = w[3] & 0xFFFFFF, ah = w[2] & 0xFFFFFF;
		for (uint32_t i = 0; i < 25; ++i) {
			cs[i] = hleRd32(n, ac + 4 * i);
			hs[i] = (int16_t) (16 * hleRd8(n, ah + i));
		}
		runPatch(n, h, &patch5, hs, cs, w);
		return;
	}
	// The 3 x 3 patch: colours and heights in groups of three, as many groups as the fifth word's sizes
	// say. Only the first three groups reach a vertex, so the others aren't read.
	uint32_t e = ((w[4] & 0xFFFF) + 0x13) & 0xFF0, o = w[3] & 7;
	if (e < o) {
		return;
	}
	uint32_t count = (e - o) / 4;
	uint32_t ac = w[3] & 0xFFFFFF;
	for (uint32_t j = 0; j < 3; ++j) {
		if (j == 0 || count > 10 * j) {
			cs[3 * j] = hleRd32(n, ac + 40 * j);
			cs[3 * j + 1] = hleRd32(n, ac + 40 * j + 8);
			cs[3 * j + 2] = hleRd32(n, ac + 40 * j + 16);
		}
	}
	uint32_t sh = ((w[4] >> 16) + 0x16) & 0xFF0, b = w[2] & 0xFFFFFF, d = w[2] & 7;
	for (uint32_t j = 0; j < 3; ++j) {
		if (j == 0 || sh > d + 10 * j) {
			hs[3 * j] = (int16_t) (16 * hleRd8(n, b + 10 * j));
			hs[3 * j + 1] = (int16_t) (16 * hleRd8(n, b + 10 * j + 2));
			hs[3 * j + 2] = (int16_t) (16 * hleRd8(n, b + 10 * j + 4));
		}
	}
	runPatch(n, h, &patch3, hs, cs, w);
}

// ---- Sprite (0xBD)

// A texture rectangle about a buffer vertex: its size from the command's factors, the viewport's
// scales (the word at f5Viewport) and the projection matrix's (in RDRAM at f5Persp), over the vertex's
// w; its steps from the command's numerators and mvp's fractions. Sent with primitive depth and colour
// (and fog's colour with fog on).
static void sprite(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1) {
	uint32_t w3 = hleRd32(n, pc + 12), w4 = hleRd32(n, pc + 16);
	const struct Vertex* v = &h->v[(w0 >> 8 & 0xFF) / 5];
	bool flip = w0 & 1, negS = w0 & 2, negT = w0 & 4;
	if (v->x > v->w || v->x < -v->w || v->y > v->w || v->y < -v->w || v->w < 0.01f) {
		return;
	}
	float sx = v->x / v->w * h->vscale[0] + h->vtrans[0];
	float sy = -v->y / v->w * h->vscale[1] + h->vtrans[1];
	uint64_t wi = v->w > 1 ? (uint64_t) v->w : 1;
	// w of 2^64 or more makes wi 0; the reference divides by zero there. Nothing is sent instead.
	if (!wi) {
		return;
	}
	uint32_t vw = hleRd32(n, h->f5Viewport);
	uint32_t vx = vw >> 17, vy = vw >> 1 & 0x7FFF;
	uint32_t r = h->f5Persp;
	uint32_t px = (hleRd32(n, r) & 0xFFFF0000) | hleRd32(n, r + 32) >> 16;
	uint32_t py = hleRd32(n, r + 8) << 16 | (hleRd32(n, r + 40) & 0xFFFF);
	uint32_t ax = flip ? w3 & 0xFFFF : w3 >> 16, ay = flip ? w3 >> 16 : w3 & 0xFFFF;
	uint32_t ox = (uint32_t) ((uint64_t) ax * vx * px / wi >> 16);
	uint32_t oy = (uint32_t) ((uint64_t) ay * vy * py / wi >> 16);
	float fx = (float) ox / 4.0f, fy = (float) oy / 4.0f;
	float ulx = sx - fx, lrx = sx + fx, uly = sy - fy, lry = sy + fy;
	if (lrx - ulx <= 0 || lry - uly <= 0 || !ox || !oy) {
		return;
	}
	float whole;
	uint32_t fracX = (uint32_t) (fabsf(modff(h->mvp[0], &whole)) * 65536.0f);
	uint32_t fracY = (uint32_t) (fabsf(modff(h->mvp[1], &whole)) * 65536.0f);
	uint32_t nx = (w4 & 0xFFFF0000) + fracX, ny = (w4 << 16) + fracY;
	uint32_t dx = flip ? oy : ox, dy = flip ? ox : oy;
	uint32_t dsdx = nx / dx >> 10 & 0xFFFF, dtdy = ny / dy >> 10 & 0xFFFF;
	uint32_t e = 0, f = 0;
	if (negS) {
		dsdx = (65536 - dsdx) & 0xFFFF;
		e = w4 >> 16;
	}
	if (negT) {
		dtdy = (65536 - dtdy) & 0xFFFF;
		f = w4 & 0xFFFF;
	}
	uint32_t ds = flip ? dtdy : dsdx, dt = flip ? dsdx : dtdy;
	// Left of or above the screen's edge, the start moves on by the part cut off.
	uint32_t sStart = ulx > 0 ? (e + 0xFFF0) & 0xFFFF : (e + 0xFFF0 - 512 * ds * (uint32_t) (int32_t) (4 * ulx)) & 0xFFFF;
	uint32_t tStart = uly > 0 ? (f + 0xFFF0) & 0xFFFF : (f + 0xFFF0 - 512 * dt * (uint32_t) (int32_t) (4 * uly)) & 0xFFFF;
	float zs = v->z / v->w * h->vscale[2] + h->vtrans[2];

	uint32_t depth = (uint32_t) (int32_t) (zs * 32) & 0xFFFF;
	hleEmit(n, h, (uint64_t) 0x2E << 56 | (uint64_t) depth << 16);
	hleEmit(n, h, (uint64_t) 0x3A << 56 | w1);
	if (h->geometry & GEOM_FOG) {
		hleEmit(n, h, (uint64_t) 0x38 << 56 | ((w1 & 0xFFFFFF00) | (uint32_t) (v->a * 255)));
	}
	uint64_t xl = (uint32_t) (int32_t) (4 * lrx) & 0xFFF, yl = (uint32_t) (int32_t) (4 * lry) & 0xFFF;
	uint64_t xh = ulx > 0 ? (uint32_t) (int32_t) (4 * ulx) & 0xFFF : 0, yh = uly > 0 ? (uint32_t) (int32_t) (4 * uly) & 0xFFF : 0;
	hleEmit(n, h, (uint64_t) (flip ? 0x25 : 0x24) << 56 | xl << 44 | yl << 32 | (uint64_t) (h->texTile & 7) << 24 | xh << 12 | yh);
	hleEmit(n, h, (uint64_t) sStart << 48 | (uint64_t) tStart << 32 | dsdx << 16 | dtdy);
}

// ---- The task

void hleF5aTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry) {
	h->f5Colors = 0, h->f5Viewport = 0, h->f5Persp = 0;
	h->f5TexScale[0] = 0, h->f5TexScale[1] = 0;
	// The task's display list: physical, from the task's data pointer.
	uint32_t list = be32(task + 0x30) & 0xFFFFFF;
	uint32_t returns[DL_DEPTH];
	int level = 0;
	h->f5Jump[0] = hleRd32(n, list) & 0xFFFFFF;
	uint32_t pc = list + 8;
	for (uint32_t step = 0; step < STEPS; ++step) {
		uint32_t w0 = hleRd32(n, pc), w1 = hleRd32(n, pc + 4);
		uint32_t op = w0 >> 24;
		switch (op) {
		case 0x01: {
			// Matrix: projection (the address noted, unsegmented, for the sprite), load and push.
			bool projection = w0 >> 16 & 1;
			if (projection) {
				h->f5Persp = w1 & 0xFFFFFF;
			}
			hleMatrix(n, h, w1, projection, w0 >> 17 & 1, w0 >> 18 & 1);
			pc += 8;
			break;
		}
		case 0x02:
			h->f5Colors = hleAddress(h, w1);
			pc += 8;
			break;
		case 0x03: {
			// The viewport (the 16 bytes after the first 8), or the texture-coordinate scales.
			uint32_t k = w0 >> 16 & 0xFF;
			if (k == 0x80) {
				h->f5Viewport = pc + 8;
				hleViewport(n, h, pc + 8);
			} else if (k == 0x82) {
				h->f5TexScale[0] = hleRd32(n, pc + 16);
				h->f5TexScale[1] = hleRd32(n, pc + 12);
			}
			pc += 24;
			break;
		}
		case 0x04:
			loadVertices(n, h, w0, w1);
			pc += 8;
			break;
		case 0x05:
			generate(n, h, pc);
			pc += 40;
			break;
		case 0x06:
			// Call: a level deeper (none past DL_DEPTH), the new list's jump target from its header.
			if (level < DL_DEPTH) {
				returns[level++] = pc + 8;
				uint32_t t = hleAddress(h, w1);
				h->f5Jump[level] = hleRd32(n, t) & 0xFFFFFF;
				pc = t + 8;
			} else {
				pc += 8;
			}
			break;
		case 0x07: {
			// Branch: this level goes on in another list.
			uint32_t t = hleAddress(h, w1);
			h->f5Jump[level] = hleRd32(n, t) & 0xFFFFFF;
			pc = t + 8;
			break;
		}
		case 0xB3:
		case 0xBE:
			hleOtherModeMask(n, h, op == 0xBE, ~hleRd32(n, pc + 8), w1);
			pc += 16;
			break;
		case 0xB4:
		case 0xBF:
			pc += triangles(n, h, pc, w0, w1, op == 0xB4);
			break;
		case 0xB5: {
			// Jump to the level's jump target, whose header gives the next one.
			uint32_t j = h->f5Jump[level];
			h->f5Jump[level] = hleRd32(n, j) & 0xFFFFFF;
			pc = j + 8;
			break;
		}
		case 0xB6:
			hleSetGeometry(h, w1, 0, false);
			pc += 8;
			break;
		case 0xB7:
			hleSetGeometry(h, 0, w1, false);
			pc += 8;
			break;
		case 0xB8:
			// End: the task's end at level 0, otherwise back to the caller.
			if (!level) {
				return;
			}
			pc = returns[--level];
			break;
		case 0xB9:
		case 0xBA:
			hleOtherMode(n, h, op == 0xBA, (int) (w0 >> 8 & 0xFF), (int) (w0 & 0xFF), w1);
			pc += 8;
			break;
		case 0xBB:
			h->texScaleS = (float) (w1 >> 16) / 65536.0f;
			h->texScaleT = (float) (w1 & 0xFFFF) / 65536.0f;
			h->texLevel = (int) (w0 >> 11 & 7);
			h->texTile = (int) (w0 >> 8 & 7);
			h->texOn = (w0 & 0xFF) != 0;
			pc += 8;
			break;
		case 0xBC:
			// Move word: a segment, or fog's multiplier or offset (/ 256).
			switch (w0 & 0xFF) {
			case 0x06:
				h->segments[w0 >> 10 & 0xF] = w1 & 0xFFFFFF;
				break;
			case 0x08:
				h->fogMul = (float) (int32_t) w1 / 256.0f;
				break;
			case 0x0A:
				h->fogOffset = (float) (int32_t) w1 / 256.0f;
				break;
			}
			pc += 8;
			break;
		case 0xBD:
			sprite(n, h, pc, w0, w1);
			pc += 24;
			break;
		case 0xE4:
		case 0xE5: {
			// A texture rectangle: its four words passed on as they are.
			uint32_t w2 = hleRd32(n, pc + 8), w3 = hleRd32(n, pc + 12);
			hleEmit(n, h, (uint64_t) w0 << 32 | w1);
			hleEmit(n, h, (uint64_t) w2 << 32 | w3);
			pc += 16;
			break;
		}
		default:
			// The RDP's commands passed on; anything else below them (0x00 too) does nothing.
			pc = op >= 0xC0 ? hleRdpCommand(n, h, pc, w0, w1) : pc + 8;
			break;
		}
	}
}
