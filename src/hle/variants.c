/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle.h"

// The Fast3D-family variants: microcodes the core runs as Fast3D, F3DEX or F3DEX2 with changes to some of
// their commands. Each is known by its name (the line microcodes, F3DTEX/A, F3DAM, F3DZEX, F3DEXBG,
// F3DFLX) or by a hash of its code (F3DIDX, the early Fast3D, the DMA microcodes). Also here: texture
// generation, G_BRANCH_Z, rotated S2DEX objects, the DMA microcodes' texture shifts and widescreen
// texture rectangles.
//
// Every float operation here runs on the run-time values in the host's current rounding mode, which
// the core keeps as the game's FPU has it: nothing is set, assumed or worked out in advance. A byte /
// 255 is a run-time division, except F3DEXBG's colours, which the microcode takes from hleUnit255.

// The flags a name gives (hleNamedFlags), one for each of struct Hle's flags.
enum { FLAG_LINES = 1, FLAG_TEXA = 2, FLAG_AM = 4, FLAG_BRANCH_W = 8, FLAG_BG = 16, FLAG_FLX = 32 };

static inline uint8_t byteAt(const struct N64* n, uint32_t a) {
	return n->rdram[a & (RDRAM_SIZE - 1)];
}

static inline float dot3(const float* a, const float* b) {
	return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// ---- Recognising microcodes

static bool startsWith(const char* s, const char* prefix) {
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool isDigit(char c) {
	return c >= '0' && c <= '9';
}

// The major digit of the first " D.D" in the name's first 48 characters, 0 for none.
static char versionMajor(const char* name) {
	for (int p = 0; p < 48 && name[p]; ++p) {
		if (name[p] == ' ' && isDigit(name[p + 1]) && name[p + 2] == '.' && isDigit(name[p + 3])) {
			return name[p + 1];
		}
	}
	return 0;
}

int hleNamedFamily(const char* name) {
	if (startsWith(name, "L3DEX") || startsWith(name, "F3DTEX/A")) {
		return versionMajor(name) >= '2' ? FAMILY_F3DEX2 : FAMILY_F3DEX;
	}
	if (startsWith(name, "ZSortp")) {
		return FAMILY_ZSORT;
	}
	if (startsWith(name, "F3DEXBG") || startsWith(name, "F3DAM")) {
		return FAMILY_F3DEX2;
	}
	return FAMILY_NONE;
}

uint32_t hleNamedFlags(const char* name) {
	return (startsWith(name, "L3DEX") ? FLAG_LINES : 0) | (startsWith(name, "F3DTEX/A") ? FLAG_TEXA : 0) |
	       (startsWith(name, "F3DAM") ? FLAG_AM : 0) | (startsWith(name, "F3DZEX") ? FLAG_BRANCH_W : 0) |
	       (startsWith(name, "F3DEXBG") ? FLAG_BG : 0) | (startsWith(name, "F3DFLX") ? FLAG_FLX : 0);
}

void hleUseFlags(struct Hle* h, uint32_t flags) {
	h->lines = flags & FLAG_LINES;
	h->texa = flags & FLAG_TEXA;
	h->am = flags & FLAG_AM;
	h->branchW = flags & FLAG_BRANCH_W;
	h->bg = flags & FLAG_BG;
	h->flx = flags & FLAG_FLX;
}

int hleHashedFamily(uint32_t hash, int family) {
	switch (hash) {
	case 0xB0811E2F:
		return family == FAMILY_NONE ? FAMILY_F3DIDX : family;
	case 0xE272C977:
		return family == FAMILY_NONE ? FAMILY_F3D : family;
	case 0x7754FFF8:
		return family == FAMILY_F3D ? FAMILY_F3DEX : family;
	case 0xA9DAF288:
		return family == FAMILY_NONE ? FAMILY_TURBO3D : family;
	case 0xEE50B3B1:
		return family == FAMILY_NONE ? FAMILY_T3DUX : family;
	case 0x57C8BE85:
		return family == FAMILY_NONE ? FAMILY_ZSORTB : family;
	case 0xDB79F253:
		return family == FAMILY_NONE ? FAMILY_F5A : family;
	case 0x5804274F:
	case 0x3CCF37FF:
		return family == FAMILY_NONE ? FAMILY_F5B : family;
	case 0x5277D6E7:
	case 0x0B004B10:
	case 0x26EDE132:
		// The DMA microcodes run as Fast3D. 0x0B004B10 is 0x5277D6E7's FIFO build: the racing game
		// carries it unused, and a 60 fps patch made from its decompilation runs it.
		return family == FAMILY_NONE ? FAMILY_F3D : family;
	default:
		return family;
	}
}

void hleTaskStart(struct N64* n, struct Hle* h, uint32_t hash, int family) {
	h->early = family == FAMILY_F3D && (hash == 0xAC1B2CFE || hash == 0x106A093E);
	h->bgAdvanced = false;
	h->rare = family == FAMILY_NONE && (hash == 0x5277D6E7 || hash == 0x0B004B10 || hash == 0x26EDE132);
	h->rareMul = hash == 0x26EDE132;
	h->rareBillboard = false;
	h->rareVertex = 0;
	h->rareMtxOffset = 0;
	h->rareVtxOffset = 0;
	h->rareTexTable = 0;
}

bool hleHooksCommands(const struct Hle* h) {
	return h->family == FAMILY_F3D || h->family == FAMILY_F3DIDX || h->lines || h->texa || h->am || h->bg || h->flx;
}

// ---- Lines (the line microcodes draw each as two triangles)

// A line from buffer vertex i to j, wd wide, coloured by vertex f; clipped at the near plane.
static void drawLine(struct N64* n, struct Hle* h, int i, int j, int f, int wd) {
	if (i >= VERTICES || j >= VERTICES || f >= VERTICES) {
		return;
	}
	struct Vertex a = h->v[i], b = h->v[j];
	float da = a.z + a.w, db = b.z + b.w;
	if (da < 0 && db < 0) {
		return;
	}
	if (da < 0) {
		a = hleLerp(&a, &b, da / (da - db));
	} else if (db < 0) {
		b = hleLerp(&b, &a, db / (db - da));
	}
	struct ScreenVertex sa = hleProject(h, &a);
	struct ScreenVertex sb = hleProject(h, &b);
	struct ScreenVertex flat = hleProject(h, &h->v[f]);
	float dx = sb.x - sa.x, dy = sb.y - sa.y;
	float length = sqrtf(dx * dx + dy * dy);
	if (!(length > 0)) {
		return;
	}
	float half = (1.5f + (float) wd * 0.5f) / 2.0f;
	float px = (-dy / length) * half, py = (dx / length) * half;
	struct ScreenVertex q[4] = { sa, sa, sb, sb };
	q[0].x += px;
	q[0].y += py;
	q[1].x -= px;
	q[1].y -= py;
	q[2].x -= px;
	q[2].y -= py;
	q[3].x += px;
	q[3].y += py;
	hleTriangle(n, h, &q[0], &q[1], &q[2], &flat);
	hleTriangle(n, h, &q[0], &q[2], &q[3], &flat);
}

// The edges of triangle i, j, k (each coloured by i), leaving out those whose ends are the same vertex.
static void drawEdges(struct N64* n, struct Hle* h, int i, int j, int k, int wd) {
	if (i != j) {
		drawLine(n, h, i, j, i, wd);
	}
	if (j != k) {
		drawLine(n, h, j, k, i, wd);
	}
	if (k != i) {
		drawLine(n, h, k, i, i, wd);
	}
}

// The triangle whose indices are bits 17-23, 9-15 and 1-7 of w, as edges.
static void drawWordEdges(struct N64* n, struct Hle* h, uint32_t w, int wd) {
	drawEdges(n, h, (w >> 17) & 0x7F, (w >> 9) & 0x7F, (w >> 1) & 0x7F, wd);
}

static bool linesCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1, bool ex2) {
	if (ex2) {
		switch (op) {
		case 0x08:
			drawLine(n, h, (w0 >> 17) & 0x7F, (w0 >> 9) & 0x7F, (w0 >> 17) & 0x7F, (int8_t) w0);
			return true;
		case 0x05:
			drawWordEdges(n, h, w0, (int8_t) (w1 >> 24));
			return true;
		case 0x06:
			drawWordEdges(n, h, w0, (int8_t) (w1 >> 24));
			drawWordEdges(n, h, w1, (int8_t) (w1 >> 24));
			return true;
		default:
			return false;
		}
	}
	switch (op) {
	case 0xB5:
		drawLine(n, h, (w1 >> 17) & 0x7F, (w1 >> 9) & 0x7F, (w1 >> 17) & 0x7F, (int8_t) w1);
		return true;
	case 0xBF:
		drawWordEdges(n, h, w1, 0);
		return true;
	case 0xB1:
		drawWordEdges(n, h, w0, 0);
		drawWordEdges(n, h, w1, 0);
		return true;
	default:
		return false;
	}
}

// ---- Vertex loaders

// The start of every 16-byte (or other stride) loader: charges the count decoded, finds the first
// record (passing over those a negative first leaves out) and takes the lights into model space.
static uint32_t loaderStart(struct N64* n, struct Hle* h, uint32_t address, int* first, int* count, uint32_t stride, float dirs[][3]) {
	hleCharge(n, h, COST_VERTEX, *count);
	uint32_t a = hleAddress(h, address);
	if (*first < 0) {
		a += (uint32_t) -*first * stride;
		*count += *first;
		*first = 0;
	}
	hleLightDirs(h, dirs);
	return a;
}

// F3DIDX: 12-byte vertices whose colour (or normal) is in a table at idxColors, the vertex holding its
// offset in byte 7.
static void idxVertices(struct N64* n, struct Hle* h, uint32_t address, int first, int count) {
	float dirs[LIGHTS + 2][3];
	uint32_t a = loaderStart(n, h, address, &first, &count, 12, dirs);
	for (int i = 0; i < count && first + i < VERTICES; ++i) {
		uint32_t r = a + (uint32_t) i * 12;
		struct Vertex* v = &h->v[first + i];
		hleVertexPosition(n, h, r, v);
		float s = (float) hleRd16(n, r + 8), t = (float) hleRd16(n, r + 10);
		hleVertexColour(n, h, v, h->idxColors + byteAt(n, r + 7), dirs, &s, &t);
		hleVertexFinish(h, v, s, t);
	}
}

// F3DEXBG's lighting: the ambient colour, the last light as a directional one (advanced mode only), and
// the others as point lights at bgLightPos, scaled by the coordinate modifiers.
static void bgLight(const struct Hle* h, struct Vertex* v, const float* e, float dirs[][3]) {
	const float* c = h->bgCoordMod;
	float p0 = (v->x + c[8]) * c[12], p1 = (v->y + c[9]) * c[13], p2 = (v->z + c[10]) * c[14];
	float sum[3] = { h->lightColor[h->lights][0], h->lightColor[h->lights][1], h->lightColor[h->lights][2] };
	int last = h->lights - 1;
	if (h->bgAdvanced && last >= 0) {
		float d = dot3(e, dirs[last]);
		d = d > 1 ? 1 : d;
		if (d > 0) {
			for (int ch = 0; ch < 3; ++ch) {
				sum[ch] += h->lightColor[last][ch] * d;
			}
		}
	}
	bool pointDirs = h->bgAdvanced && (h->geometry & GEOM_POINT_LIGHTING);
	for (int l = last - 1; l >= 0; --l) {
		float dx = p0 - h->bgLightPos[l][0], dy = p1 - h->bgLightPos[l][1], dz = p2 - h->bgLightPos[l][2];
		float q = (2.0f * (dx * dx + dy * dy + dz * dz)) / 65536.0f;
		float k = q > 0 ? h->bgLightFalloff[l] / q : 1.0f;
		k = k > 1 ? 1 : k;
		if (pointDirs) {
			float d = dot3(e, dirs[l]);
			k *= d > 1 ? 1 : d;
		}
		if (k > 0) {
			for (int ch = 0; ch < 3; ++ch) {
				sum[ch] += h->lightColor[l][ch] * k;
			}
		}
	}
	v->r *= sum[0] > 1 ? 1 : sum[0];
	v->g *= sum[1] > 1 ? 1 : sum[1];
	v->b *= sum[2] > 1 ? 1 : sum[2];
}

// F3DEXBG: with lighting or texture generation on, the vertex keeps its colour bytes and takes its
// normal's x and y from the table at bgNormals (two bytes a vertex) and its z from byte 7.
static void bgVertices(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	int count = (w0 >> 12) & 0xFF, first = (int) ((w0 >> 1) & 0x7F) - count;
	float dirs[LIGHTS + 2][3];
	uint32_t a = loaderStart(n, h, w1, &first, &count, 16, dirs);
	for (int i = 0; i < count && first + i < VERTICES; ++i) {
		uint32_t r = a + (uint32_t) i * 16;
		struct Vertex* v = &h->v[first + i];
		hleVertexPosition(n, h, r, v);
		float s = (float) hleRd16(n, r + 8), t = (float) hleRd16(n, r + 10);
		if (!(h->geometry & (GEOM_LIGHTING | GEOM_TEXTURE_GEN))) {
			hleVertexColour(n, h, v, r + 12, dirs, &s, &t);
			hleVertexFinish(h, v, s, t);
			continue;
		}
		// The one place the colours come from the table.
		v->a = hleUnit255[byteAt(n, r + 15)];
		v->r = hleUnit255[byteAt(n, r + 12)];
		v->g = hleUnit255[byteAt(n, r + 13)];
		v->b = hleUnit255[byteAt(n, r + 14)];
		uint32_t normal = h->bgNormals + 2 * (uint32_t) (first + i);
		float e[3] = { (float) hleRd8(n, normal), (float) hleRd8(n, normal + 1), (float) hleRd8(n, r + 7) };
		hleNormalize(e);
		if ((h->geometry & GEOM_LIGHTING) && hleRd16(n, r + 6) >= 0) {
			bgLight(h, v, e, dirs);
		}
		if ((h->geometry & GEOM_TEXTURE_GEN) && (h->geometry & GEOM_LIGHTING)) {
			// Always spherical, G_TEXTURE_GEN_LINEAR or not; only with lighting, as hleVertexFinish takes it.
			float gx = dot3(e, dirs[h->lights]), gy = dot3(e, dirs[h->lights + 1]);
			s = (gx + 1.0f) * 512.0f;
			t = (gy + 1.0f) * 512.0f;
		}
		hleVertexFinish(h, v, s, t);
	}
}

// F3DAM's texture-coordinate matrix (amScale: s and t's factors in fixed point, and their offsets), in
// wrapping 32-bit integer arithmetic.
static void amTexture(const struct Hle* h, float* s, float* t) {
	uint32_t S = (uint32_t) (int32_t) *s, T = (uint32_t) (int32_t) *t;
	uint32_t k0 = h->amScale[0], k1 = h->amScale[1], k2 = h->amScale[2];
	uint32_t ns = (((k0 >> 16) * S * 2 + (k0 & 0xFFFF) * T * 2 + 0x8000) >> 16) + (k1 >> 16);
	uint32_t nt = (((k2 >> 16) * S * 2 + (k2 & 0xFFFF) * T * 2 + 0x8000) >> 16) + k1;
	*s = (float) (int16_t) (ns & 0xFFFF);
	*t = (float) (int16_t) (nt & 0xFFFF);
}

static void amVertices(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	int count = (w0 >> 12) & 0xFF, first = (int) ((w0 >> 1) & 0x7F) - count;
	float dirs[LIGHTS + 2][3];
	uint32_t a = loaderStart(n, h, w1, &first, &count, 16, dirs);
	for (int i = 0; i < count && first + i < VERTICES; ++i) {
		uint32_t r = a + (uint32_t) i * 16;
		struct Vertex* v = &h->v[first + i];
		hleVertexPosition(n, h, r, v);
		float s = (float) hleRd16(n, r + 8), t = (float) hleRd16(n, r + 10);
		hleVertexColour(n, h, v, r + 12, dirs, &s, &t);
		if (!(h->geometry & GEOM_TEXTURE_GEN)) {
			amTexture(h, &s, &t);
		}
		hleVertexFinish(h, v, s, t);
	}
}

// ---- F3DEXBG, F3DAM and F3DFLX (F3DEX2-like)

// F3DEXBG's coordinate modifiers (G_MOVEWORD index 0x10): an offset to the lights' space (elements
// 0-3), a scale (4-7), their sums (12-15) and the vertex's own offset (8-11).
static void bgCoordMods(struct Hle* h, uint32_t w0, uint32_t w1) {
	if (w0 & 8) {
		return;
	}
	int j = (w0 >> 1) & 3;
	float* c = h->bgCoordMod;
	switch ((w0 >> 4) & 3) {
	case 0:
		c[j] = (float) (int16_t) (w1 >> 16);
		c[j + 1] = (float) (int16_t) w1;
		break;
	case 1: {
		c[4 + j] = (float) (w1 >> 16) / 65536.0f;
		c[5 + j] = (float) (w1 & 0xFFFF) / 65536.0f;
		c[12 + j] = c[j] + c[4 + j];
		float sum = c[1 + j] + c[5 + j];
		if (j == 3) {
			// Element 16 lies past bgCoordMod: as in the reference, it lands on light 0's x position.
			h->bgLightPos[0][0] = sum;
		} else {
			c[13 + j] = sum;
		}
		break;
	}
	case 2:
		c[8 + j] = (float) (int16_t) (w1 >> 16);
		c[9 + j] = (float) (int16_t) w1;
		break;
	default:
		break;
	}
}

static bool bgCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1) {
	switch (op) {
	case 0x01:
		bgVertices(n, h, w0, w1);
		return true;
	case 0xDB:
		switch ((w0 >> 16) & 0xFF) {
		case 0x02: {
			uint32_t lights = w1 / 48;
			h->lights = lights > LIGHTS ? LIGHTS : (int) lights;
			return true;
		}
		case 0x0A:
			return true;
		case 0x10:
			bgCoordMods(h, w0, w1);
			return true;
		default:
			return false;
		}
	case 0xDC:
		switch (w0 & 0xFF) {
		case 14:
			h->bgNormals = hleAddress(h, w1);
			return true;
		case 10: {
			int l = (int) ((w0 >> 8) & 0xFF) * 8 / 48;
			uint32_t a = hleAddress(h, w1);
			if (l <= 1) {
				hleReadLookat(n, h, a, l);
			} else if (l - 2 <= LIGHTS) {
				hleReadLight(n, h, a, l - 2);
				for (int k = 0; k < 3; ++k) {
					h->bgLightPos[l - 2][k] = (float) hleRd16(n, a + 32 + 2 * (uint32_t) k);
				}
				// The byte's sixteenths (a float division, not an integer one).
				h->bgLightFalloff[l - 2] = (float) byteAt(n, a + 12) / 16.0f;
			}
			return true;
		}
		default:
			return false;
		}
	case 0xDD:
		// G_LOAD_UCODE only switches to the advanced lighting.
		h->bgAdvanced = true;
		return true;
	default:
		return false;
	}
}

static bool amCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1) {
	switch (op) {
	case 0x01:
		amVertices(n, h, w0, w1);
		return true;
	case 0xD7:
		h->amScale[0] = w1;
		h->texScaleS = 1;
		h->texScaleT = 1;
		h->texLevel = (w0 >> 11) & 7;
		h->texTile = (w0 >> 8) & 7;
		h->texOn = (w0 >> 1) & 1;
		return true;
	case 0xDB:
		if (((w0 >> 16) & 0xFF) == 8) {
			if ((w0 & 0xFF) == 0x0C) {
				h->amScale[1] = w1;
				return true;
			}
			if ((w0 & 0xFF) == 0x10) {
				h->amScale[2] = w1;
				return true;
			}
		}
		return false;
	default:
		return false;
	}
}

static bool flxCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1) {
	if (op == 0xDB && ((w0 >> 16) & 0xFF) == 0x0A) {
		return true;
	}
	if (op == 0xDC && (w0 & 0xFF) == 10) {
		int l = (int) ((w0 >> 8) & 0xFF) * 8 / 24;
		uint32_t a = hleAddress(h, w1);
		if (l == 1) {
			// The alpha light's direction.
			for (int k = 0; k < 3; ++k) {
				h->flxDir[k] = (float) hleRd16(n, a + 8 + 2 * (uint32_t) k) / 256.0f;
			}
			hleNormalize(h->flxDir);
		} else if (l >= 2) {
			// Light l - 1, not l - 2 as in the other F3DEX2 microcodes. hleReadLight ignores one past LIGHTS.
			hleReadLight(n, h, a, l - 1);
		}
		return true;
	}
	return false;
}

// The microcodes known by name: the line microcodes, F3DTEX/A, F3DEXBG, F3DAM, F3DFLX.
static bool namedCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1, bool ex2) {
	if (h->lines && linesCommand(n, h, op, w0, w1, ex2)) {
		return true;
	}
	if (h->texa) {
		if (op == 0xB5) {
			// Set texture image (16-bit), set tile 7, load block into tile 7.
			hleEmit(n, h, (uint64_t) 0x3D100000 << 32 | hleAddress(h, w1));
			hleEmit(n, h, (uint64_t) 0x35100000 << 32 | 0x07000000);
			hleEmit(n, h, (uint64_t) 0x33000000 << 32 | (0x27000000 | (w0 & 0xFFFFFF)));
			return true;
		}
		if (op == 0xBE) {
			hleEmit(n, h, (uint64_t) (0x35400000 | ((w1 >> 24) & 0xFF) << 9) << 32 | (w0 & 0xFFFFFF));
			hleEmit(n, h, (uint64_t) 0x32000000 << 32 | (w1 & 0xFFFFFF));
			return true;
		}
	}
	if (h->bg && op >= 0x10 && op <= 0x1F) {
		// Four triangles of 5-bit indices; the first's third index takes two bits from w1.
		hleDrawTriangle(n, h, (w0 >> 23) & 0x1F, (w0 >> 18) & 0x1F, (int) ((w0 >> 15) & 7) * 4 + (int) (w1 >> 30));
		hleDrawTriangle(n, h, (w0 >> 10) & 0x1F, (w0 >> 5) & 0x1F, w0 & 0x1F);
		hleDrawTriangle(n, h, (w1 >> 25) & 0x1F, (w1 >> 20) & 0x1F, (w1 >> 15) & 0x1F);
		hleDrawTriangle(n, h, (w1 >> 10) & 0x1F, (w1 >> 5) & 0x1F, w1 & 0x1F);
		return true;
	}
	if (!ex2) {
		return false;
	}
	return (h->bg && bgCommand(n, h, op, w0, w1)) || (h->am && amCommand(n, h, op, w0, w1)) ||
	       (h->flx && flxCommand(n, h, op, w0, w1));
}

// ---- The DMA microcodes

// Vertices: 10-byte records (position, then colour bytes), loaded after the last ones (rareVertex), and
// with billboarding moved by vertex 0.
static void rareVertices(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	if (!(w0 & 0x10000)) {
		h->rareVertex = 0;
	} else if (h->rareBillboard) {
		h->rareVertex = 1;
	}
	int count = (int) ((w0 >> 19) & 0x1F) + (h->rareMul ? 0 : 1);
	int first = h->rareVertex + (int) ((w0 >> 9) & 0x1F);
	hleCharge(n, h, COST_VERTEX, count);
	uint32_t a = hleAddress(h, w1) + h->rareVtxOffset;
	for (int i = 0; i < count && first + i < VERTICES; ++i) {
		uint32_t r = a + (uint32_t) i * 10;
		struct Vertex* v = &h->v[first + i];
		hleVertexPosition(n, h, r, v);
		if (h->rareBillboard) {
			// Vertex 0 itself doubles.
			v->x += h->v[0].x;
			v->y += h->v[0].y;
			v->z += h->v[0].z;
			v->w += h->v[0].w;
		}
		// Divided at run time, not from hleUnit255.
		v->r = (float) byteAt(n, r + 6) / 255.0f;
		v->g = (float) byteAt(n, r + 7) / 255.0f;
		v->b = (float) byteAt(n, r + 8) / 255.0f;
		v->a = (float) byteAt(n, r + 9) / 255.0f;
		v->s = 0;
		v->t = 0;
		if (h->geometry & GEOM_FOG) {
			v->a = hleFogAlpha(h, v);
		}
	}
	h->rareVertex += count;
}

// Triangles from memory: 16-byte records, each its vertices, its culling and its texture coordinates.
static void rareTriangles(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	h->texOn = (w0 & 0xF0000) != 0;
	int count = (int) ((w0 >> 20) & 0xF) + 1;
	uint32_t a = hleAddress(h, w1);
	for (int k = 0; k < count; ++k, a += 16) {
		uint32_t head = hleRd32(n, a);
		int idx[3] = { (head >> 16) & 0xFF, (head >> 8) & 0xFF, head & 0xFF };
		if (idx[0] >= VERTICES || idx[1] >= VERTICES || idx[2] >= VERTICES) {
			continue;
		}
		h->geometry &= ~(uint32_t) (GEOM_CULL_FRONT | GEOM_CULL_BACK);
		if (!(head & 0x40000000)) {
			h->geometry |= h->vscale[0] > 0 ? GEOM_CULL_BACK : GEOM_CULL_FRONT;
		}
		for (int i = 0; i < 3; ++i) {
			h->v[idx[i]].s = (float) hleRd16(n, a + 4 + 4 * (uint32_t) i) / 32.0f;
			h->v[idx[i]].t = (float) hleRd16(n, a + 6 + 4 * (uint32_t) i) / 32.0f;
		}
		hleDrawTriangle(n, h, idx[0], idx[1], idx[2]);
	}
	h->rareVertex = 0;
}

static bool rareCommand(struct N64* n, struct Hle* h, struct HleCommand* c, int op) {
	uint32_t w0 = c->w0, w1 = c->w1;
	switch (op) {
	case 0x01: {
		// A matrix into a modelview slot; the matrices carry the projection.
		if ((w0 & 0xFFFF) != 64) {
			return true;
		}
		int slot = (w0 >> 16) & 0xF;
		bool multiply = false;
		if (!slot) {
			slot = (w0 >> 22) & 3;
		} else {
			multiply = (w0 >> 23) & 1;
		}
		float m[16];
		hleReadMatrix(n, (hleAddress(h, w1) + h->rareMtxOffset) & (RDRAM_SIZE - 1), m);
		if (multiply) {
			hleMultiply(h->modelview[slot], m, h->modelview[0]);
		} else {
			memcpy(h->modelview[slot], m, sizeof(m));
		}
		static const float identity[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
		memcpy(h->projection, identity, sizeof(identity));
		h->depth = slot;
		hleUpdateMvp(h);
		return true;
	}
	case 0x02:
		h->rareTexTable = hleAddress(h, w1);
		h->rareTexShift = 0;
		h->rareTexCount = 0;
		return true;
	case 0x04:
		rareVertices(n, h, w0, w1);
		return true;
	case 0x05:
		rareTriangles(n, h, w0, w1);
		return true;
	case 0x07:
		// A counted run of commands from another address.
		if (c->counted < 0) {
			c->counted = (w0 >> 16) & 0xFF;
			c->countedReturn = c->next;
			c->next = hleAddress(h, w1);
		}
		return true;
	case 0xBF:
		h->rareMtxOffset = w0 & 0xFFFFFF;
		h->rareVtxOffset = w1 & 0xFFFFFF;
		return true;
	case 0xBC:
		if ((w0 & 0xFF) == 2) {
			h->rareBillboard = w1 & 1;
			return true;
		}
		if ((w0 & 0xFF) == 0x0A) {
			h->depth = (w1 >> 6) & 3;
			hleUpdateMvp(h);
			return true;
		}
		return false;
	default:
		return false;
	}
}

// ---- Fast3D's own variants

// The early Fast3D: vertex indices in fives, G_RDPHALF_2 for G_RDPHALF_1's word.
static bool earlyCommand(struct N64* n, struct Hle* h, struct HleCommand* c, int op) {
	uint32_t w0 = c->w0, w1 = c->w1;
	switch (op) {
	case 0x04:
		hleLoadVertices(n, h, w1, (int) ((w0 >> 16) & 0xFF) / 5, (int) ((w0 & 0xFFFF) + 1) / 0x210);
		return true;
	case 0xB1:
		hleDrawTriangle(n, h, ((w0 >> 16) & 0xFF) / 5, ((w0 >> 8) & 0xFF) / 5, (w0 & 0xFF) / 5);
		hleDrawTriangle(n, h, ((w1 >> 16) & 0xFF) / 5, ((w1 >> 8) & 0xFF) / 5, (w1 & 0xFF) / 5);
		return true;
	case 0xB5: {
		int v0 = (w1 >> 24) / 5, v1 = ((w1 >> 16) & 0xFF) / 5, v2 = ((w1 >> 8) & 0xFF) / 5, v3 = (w1 & 0xFF) / 5;
		hleDrawTriangle(n, h, v0, v1, v2);
		hleDrawTriangle(n, h, v0, v2, v3);
		return true;
	}
	case 0xB2:
	case 0xB4:
		return true;
	case 0xB3:
		h->half1 = w1;
		return true;
	case 0xBE: {
		if (h->spriteMode) {
			return false;
		}
		int first = (int) (w0 & 0xFFFF) / 20, last = (int) (w1 & 0xFFFF) / 20 - 1;
		hleCullOrEnd(h, first, last, &c->end);
		return true;
	}
	case 0xBF: {
		uint32_t i = (w1 >> 16) & 0xFF, j = (w1 >> 8) & 0xFF, k = w1 & 0xFF;
		if (i % 5 || j % 5 || k % 5) {
			// Not the early Fast3D after all: a few such triangles are let pass, then the list goes to
			// the RSP.
			if (++h->oddTriangles > 4) {
				snprintf(h->why, sizeof(h->why), "Fast3D-like %08x", (unsigned) h->ucode);
				hleReject(h);
				c->stop = true;
			}
		} else {
			hleDrawTriangle(n, h, i / 5, j / 5, k / 5);
		}
		return true;
	}
	default:
		return false;
	}
}

// F3DIDX: 12-byte vertices, colours from a table, up to four triangles of 4-bit indices.
static bool idxCommand(struct N64* n, struct Hle* h, int op, uint32_t w0, uint32_t w1) {
	switch (op) {
	case 0x04:
		idxVertices(n, h, w1, (w0 >> 16) & 0xF, (int) ((w0 >> 20) & 0xF) + 1);
		return true;
	case 0x07:
		h->idxColors = hleAddress(h, w1);
		return true;
	case 0xB1:
		for (uint32_t x = w1, y = w0; x; x >>= 8, y >>= 4) {
			hleDrawTriangle(n, h, x & 0xF, (x >> 4) & 0xF, y & 0xF);
		}
		return true;
	default:
		return false;
	}
}

bool hleCommand(struct N64* n, struct Hle* h, struct HleCommand* c) {
	int op = c->w0 >> 24;
	uint32_t w0 = c->w0, w1 = c->w1;
	bool ex2 = h->family == FAMILY_F3DEX2 || h->family == FAMILY_S2DEX2;
	if ((h->lines || h->texa || h->bg || h->am || h->flx) && namedCommand(n, h, op, w0, w1, ex2)) {
		return true;
	}
	// The F3DEX2-like families have nothing more here: the DMA microcodes' commands and the rest are
	// only for the others.
	if (ex2) {
		return false;
	}
	if (h->rare && rareCommand(n, h, c, op)) {
		return true;
	}
	if (h->early && earlyCommand(n, h, c, op)) {
		return true;
	}
	if (h->family == FAMILY_F3DIDX) {
		return idxCommand(n, h, op, w0, w1);
	}
	if (op == 0xB1 && h->family == FAMILY_F3D && !h->early) {
		// Plain Fast3D's four triangles: one index from each nibble of w0, two from each byte of w1.
		for (int k = 0; k < 4; ++k) {
			hleDrawTriangle(n, h, (w0 >> 4 * k) & 0xF, (w1 >> 8 * k) & 0xF, (w1 >> (8 * k + 4)) & 0xF);
		}
		return true;
	}
	return false;
}

// ---- The DMA microcodes' texture shifts

// Each RGBA texture image moves by the next halfword of the table at rareTexTable; a load whose line
// the shift doesn't keep to (the tile's line in 64-bit words) gets the unshifted image back first and
// ends the table.
void hleRdpHook(struct N64* n, struct Hle* h, uint32_t* w0, uint32_t* w1) {
	if (!h->rareTexTable) {
		return;
	}
	int op = *w0 >> 24;
	if (op == 0xFD) {
		if (!((*w0 >> 21) & 7)) {
			// The table's next halfword, unsigned.
			h->rareTexShift = (uint16_t) hleRd16(n, h->rareTexTable + 2 * h->rareTexCount);
			h->rareImage[0] = *w0;
			h->rareImage[1] = *w1;
			*w1 += h->rareTexShift;
		} else {
			h->rareTexTable = 0;
		}
	} else if (op == 0xF3) {
		uint32_t t = (*w1 >> 12) & 0xFFF;
		if (h->rareTexShift % ((t / 4 + 1) * 8)) {
			hleEmit(n, h, (uint64_t) h->rareImage[0] << 32 | h->rareImage[1]);
			h->rareTexTable = 0;
		} else {
			++h->rareTexCount;
		}
	}
}

// ---- S2DEX objects the 2D matrix rotates or mirrors, as two triangles

bool hleObjRotated(struct N64* n, struct Hle* h, float objX, float objY, int width, int height, float dsdx, float dtdy, int stride, int tmem,
                   int format, int size, int pal, int flags) {
	if (((h->modeH >> 20) & 3) == 2) {
		return false;
	}
	bool clamp = !(h->objMode & 1), flipS = flags & 1, flipT = flags & 0x10;
	// Fields unmasked and widened as signed, as in the reference.
	hleEmit(n, h, (uint64_t) 0x35 << 56 | (uint64_t) format << 53 | (uint64_t) size << 51 | (uint64_t) stride << 41 | (uint64_t) tmem << 32 |
	              (uint64_t) pal << 20 | (uint64_t) clamp << 19 | (uint64_t) clamp << 9);
	hleEmit(n, h, (uint64_t) 0x32 << 56 | (uint64_t) ((width - 1) * 4) << 12 | (uint64_t) ((height - 1) * 4));
	float x[2] = { objX, (objX + (float) width / dsdx) - 1 };
	float y[2] = { objY, (objY + (float) height / dtdy) - 1 };
	float s[2] = { 0, (float) width - dsdx };
	float t[2] = { 0, (float) height - dtdy };
	struct ScreenVertex q[4];
	for (int i = 0; i < 4; ++i) {
		float px = x[i % 2], py = y[i / 2];
		// The corner through the 2D matrix: its A-D, then the matrix's own offset (the fields, not the
		// parameters, which are the object's place before the matrix).
		q[i].x = (h->objA * px + h->objB * py) + h->objX;
		q[i].y = (h->objC * px + h->objD * py) + h->objY;
		q[i].z = 0;
		q[i].invW = 1;
		q[i].r = q[i].g = q[i].b = q[i].a = 1;
		q[i].s = flipS ? s[1 - i % 2] : s[i % 2];
		q[i].t = flipT ? t[1 - i / 2] : t[i / 2];
	}
	uint32_t geometry = h->geometry;
	bool texOn = h->texOn;
	int texTile = h->texTile, texLevel = h->texLevel;
	h->geometry &= ~(uint32_t) (GEOM_SHADE | GEOM_ZBUFFER);
	h->texOn = true;
	h->texTile = 0;
	h->texLevel = 0;
	h->objTriangles = true;
	hleTriangle(n, h, &q[0], &q[1], &q[2], NULL);
	hleTriangle(n, h, &q[1], &q[3], &q[2], NULL);
	h->geometry = geometry;
	h->texOn = texOn;
	h->texTile = texTile;
	h->texLevel = texLevel;
	h->objTriangles = false;
	return true;
}

// ---- Texture generation, F3DFLX's alpha, G_BRANCH_Z

// Linear texture generation's coordinate: the arc cosine (in double) times 1024/pi, 0 to 1024 texels.
static float linearTexel(float g) {
	g = g < -1.0f ? -1.0f : g > 1.0f ? 1.0f : g;
	return (float) acos((double) g) * 0x1.45F306p+8f;
}

void hleTexGen(const struct Hle* h, float gx, float gy, float* s, float* t) {
	if (h->geometry & GEOM_TEXTURE_GEN_LINEAR) {
		*s = linearTexel(gx);
		*t = linearTexel(gy);
	} else {
		*s = (gx + 1.0f) * 512.0f;
		*t = (gy + 1.0f) * 512.0f;
	}
}

// The alpha light's direction in model space against the normal picks a byte of the table 128 bytes
// into the G_DMA_IO address.
float hleFlxAlpha(struct N64* n, const struct Hle* h, const float* e) {
	const float* m = h->modelview[h->depth];
	float d[3];
	for (int k = 0; k < 3; ++k) {
		d[k] = m[k * 4] * h->flxDir[0] + m[k * 4 + 1] * h->flxDir[1] + m[k * 4 + 2] * h->flxDir[2];
	}
	hleNormalize(d);
	float x = dot3(e, d) * 128.0f;
	int16_t index = (int16_t) (int) x;
	return (float) byteAt(n, h->dmaIo + 128 + (uint32_t) (int32_t) index) / 255.0f;
}

bool hleBranchZ(const struct Hle* h, int index, uint32_t limit) {
	const struct Vertex* v = &h->v[index];
	float l = (float) (int32_t) limit;
	if (h->branchW) {
		// F3DZEX compares w.
		return v->w <= l;
	}
	float z = (v->w != 0 ? v->z / v->w : 0) * h->vscale[2] + h->vtrans[2];
	return z > 1023 || z <= l;
}

// ---- Widescreen texture rectangles

// A small texture rectangle (narrower than 90% of the color image) squeezed about the image's middle
// like the rest of the picture, its S (or, flipped, T) step widened to match.
uint64_t hleWidenRect(struct Hle* h, uint64_t w) {
	if (h->rectHalf && h->left == 1) {
		h->rectHalf = false;
		int shift = h->rectFlip ? 0 : 16;
		long step = lroundf((float) (int16_t) (w >> shift) / h->squeeze);
		step = step < -32768 ? -32768 : step > 32767 ? 32767 : step;
		return (w & ~((uint64_t) 0xFFFF << shift)) | (uint64_t) (step & 0xFFFF) << shift;
	}
	if (h->left) {
		return w;
	}
	int op = (w >> 56) & 0x3F;
	if ((op != 0x24 && op != 0x25) || !h->imageWidth || ((h->modeH >> 20) & 3) >= 2) {
		return w;
	}
	float xl = (float) ((w >> 44) & 0xFFF), xh = (float) ((w >> 12) & 0xFFF), middle = (float) (h->imageWidth * 2);
	if (xl - xh >= ((float) h->imageWidth * 4.0f) * 0.9f) {
		return w;
	}
	uint64_t nxl = (uint64_t) (lroundf(middle + (xl - middle) * h->squeeze) & 0xFFF);
	uint64_t nxh = (uint64_t) (lroundf(middle + (xh - middle) * h->squeeze) & 0xFFF);
	h->rectHalf = true;
	h->rectFlip = op == 0x25;
	return (w & ~((uint64_t) 0xFFF << 44 | (uint64_t) 0xFFF << 12)) | nxl << 44 | nxh << 12;
}
