/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle.h"

// ZSort ("ZSortp") and ZSortB, two microcodes whose tasks run whole here. The game sends vertices
// and normals into the microcode's data memory, has them transformed (and, for ZSort, lit) there,
// reads the results back and sorts them itself, then sends objects already on screen, each with up
// to three RDP lists that run only when they change. ZSort works on a copy of the task's data.
// ZSortB works on the SP's own DMEM, which the CPU reads while the task waits for its signals; it
// has two lists, a main and a sub list, and some audio commands besides.

// ---- DMEM (h->zsMem): 4 KB, big-endian, each byte's address taken modulo 0x1000.

static inline uint8_t dmem8(const uint8_t* m, uint32_t a) {
	return m[a & 0xFFF];
}

static inline int16_t dmem16(const uint8_t* m, uint32_t a) {
	return (int16_t) (m[a & 0xFFF] << 8 | m[(a + 1) & 0xFFF]);
}

static inline uint32_t dmem32(const uint8_t* m, uint32_t a) {
	return (uint32_t) m[a & 0xFFF] << 24 | (uint32_t) m[(a + 1) & 0xFFF] << 16 | (uint32_t) m[(a + 2) & 0xFFF] << 8 |
	       m[(a + 3) & 0xFFF];
}

static inline void dmemPut16(uint8_t* m, uint32_t a, uint32_t v) {
	m[a & 0xFFF] = (uint8_t) (v >> 8);
	m[(a + 1) & 0xFFF] = (uint8_t) v;
}

static inline void dmemPut32(uint8_t* m, uint32_t a, uint32_t v) {
	m[a & 0xFFF] = (uint8_t) (v >> 24);
	m[(a + 1) & 0xFFF] = (uint8_t) (v >> 16);
	m[(a + 2) & 0xFFF] = (uint8_t) (v >> 8);
	m[(a + 3) & 0xFFF] = (uint8_t) v;
}

// ---- RDRAM bytes: read unsigned; written modulo 8 MiB, after n64RdramWrite for the whole range.

static inline uint8_t rdram8(struct N64* n, uint32_t a) {
	return (uint8_t) hleRd8(n, a);
}

static inline void rdramPut8(struct N64* n, uint32_t a, uint32_t v) {
	n->rdram[a & (RDRAM_SIZE - 1)] = (uint8_t) v;
}

// ---- Shared pieces

// A float truncated to a signed 32-bit integer, its low 16 bits kept.
static inline uint32_t low16(float f) {
	return (uint16_t) (int32_t) f;
}

// Every float operation here is done at run time, in whatever rounding mode the game's FPU has left
// the host in; nothing is worked out in advance (that would be to nearest).

// c/255 for a byte: a division at run time, not hleUnit255 (whose entries are to nearest).
static inline float unit255(uint32_t c) {
	return (float) c / 255;
}

// An integer to a float at run time, where it may be above 2^24 (so rounds in the current mode): the
// volatile keeps the compiler from converting a constant in advance.
static inline float runtimeFloat(int32_t v) {
	volatile int32_t x = v;
	return (float) x;
}

// A point (x, y, z, 1) through mvp: X, Y, Z and W, each summed left to right.
static void throughMvp(const struct Hle* h, float x, float y, float z, float* o) {
	const float* m = h->mvp;
	for (int c = 0; c < 4; ++c) {
		o[c] = x * m[c] + y * m[4 + c] + z * m[8 + c] + m[12 + c];
	}
}

// The other-modes word (Set Other Modes) from modeH and modeL as they stand.
static void emitOtherModes(struct N64* n, struct Hle* h) {
	hleEmit(n, h, (uint64_t) 0xEF << 56 | (uint64_t) (h->modeH & 0xFFFFFF) << 32 | h->modeL);
}

// The viewport at physical a, as both microcodes move it in: the core's viewport, fog from its
// halfwords at 6 and 14, and the screen scale and offset in quarter pixels (the raw halfwords).
static void viewport(struct N64* n, struct Hle* h, uint32_t a) {
	hleViewport(n, h, a);
	h->fogMul = (float) hleRd16(n, a + 6);
	h->fogOffset = (float) hleRd16(n, a + 14);
	h->zsScale[0] = h->vscale[0] * 4;
	h->zsScale[1] = h->vscale[1] * 4;
	h->zsTrans[0] = h->vtrans[0] * 4;
	h->zsTrans[1] = h->vtrans[1] * 4;
}

// =====================================================================================================
// ZSort ("ZSortp")
// =====================================================================================================

// A 12-bit DMEM field of 0xD1, 0xD2 and 0xD6: biased by 0x400.
static inline uint32_t zsBiased(uint32_t f) {
	return (f - 0x400) & 0xFFF;
}

// The matrix 4, 6 or 8 names (modelview, projection, mvp), or none.
static float* zsMatrix(struct Hle* h, uint32_t name) {
	return name == 4 ? h->modelview[h->depth] : name == 6 ? h->projection : name == 8 ? h->mvp : NULL;
}

// An RDP list at physical a: other modes changed here, everything else passed on; 0xDF ends it.
static void zsRdpList(struct N64* n, struct Hle* h, uint32_t a) {
	for (int i = 0; i < 65536 && a; ++i) {
		uint32_t w0 = hleRd32(n, a), w1 = hleRd32(n, a + 4), op = w0 >> 24;
		if (op == 0xDF) {
			break;
		}
		if (op == 0xE2 || op == 0xE3) {
			hleOtherMode(n, h, op == 0xE3, (w0 >> 8) & 0xFF, w0 & 0xFF, w1);
			a += 8;
		} else {
			a = hleRdpCommand(n, h, a, w0, w1);
		}
	}
}

// An object's triangle or quad: vertex records at a, 8 bytes shaded or 16 textured (x and y in
// quarter pixels, colour bytes; then s, t and an inverse w for textured ones).
static void zsDraw(struct N64* n, struct Hle* h, uint32_t a, bool textured, bool quad) {
	bool persp = (h->modeH & 0x80000) != 0;
	struct ScreenVertex v[4];
	int count = quad ? 4 : 3;
	for (int i = 0; i < count; ++i) {
		uint32_t r = a + (uint32_t) i * (textured ? 16 : 8);
		struct ScreenVertex* s = &v[i];
		s->x = (float) hleRd16(n, r) / 4;
		s->y = (float) hleRd16(n, r + 2) / 4;
		s->z = 0;
		s->r = unit255(rdram8(n, r + 4));
		s->g = unit255(rdram8(n, r + 5));
		s->b = unit255(rdram8(n, r + 6));
		s->a = unit255(rdram8(n, r + 7));
		float w = 1;
		if (textured) {
			float d = persp ? 32.0f : 64.0f;
			s->s = (float) hleRd16(n, r + 8) / d;
			s->t = (float) hleRd16(n, r + 10) / d;
			int32_t q = (int32_t) hleRd32(n, r + 12);
			if (q != 0) {
				w = runtimeFloat(0x7FFFFFFF / q) / 31;
			}
		} else {
			s->s = s->t = 0;
		}
		s->invW = w != 0 ? 1 / w : 1;
	}
	// Never a flat-shading vertex (NULL).
	bool texOn = h->texOn;
	h->texOn = textured;
	hleTriangle(n, h, &v[0], &v[1], &v[2], NULL);
	if (quad) {
		hleTriangle(n, h, &v[2], &v[1], &v[3], NULL);
	}
	h->texOn = texOn;
}

// An object list from physical at: each object's changed RDP lists (one for types 1 and 3, three for
// the rest), then its triangle or quad (types 1 to 4), then the link at its start.
static void zsObjects(struct N64* n, struct Hle* h, uint32_t at) {
	for (int i = 0; i < 65536 && at; ++i) {
		uint32_t a = at & ~7u, type = at & 7;
		int lists = type == 1 || type == 3 ? 1 : 3;
		for (int l = 0; l < lists; ++l) {
			uint32_t w = hleRd32(n, a + 4 + 4 * (uint32_t) l);
			if (w != h->zsRdp[l]) {
				h->zsRdp[l] = w;
				// A word of 0 is resolved too: segment 0's base.
				zsRdpList(n, h, hleAddress(h, w));
			}
		}
		if (type >= 1 && type <= 4) {
			bool textured = type == 2 || type == 4;
			zsDraw(n, h, a + (textured ? 16 : 8), textured, type >= 3);
		}
		uint32_t next = hleRd32(n, a);
		at = next ? hleAddress(h, next) : 0;
	}
}

// 0xD6: count vertices from DMEM through mvp to 16-byte records: screen x and y, an inverse w,
// clip-space x and y, clip flags, fog, w.
static void zsTransform(struct Hle* h, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t count = (w1 >> 24) + 1, s = zsBiased((w1 >> 12) & 0xFFF), d = zsBiased(w1 & 0xFFF);
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t src = s + 6 * i, dst = d + 16 * i;
		float p[4];
		throughMvp(h, dmem16(m, src), dmem16(m, src + 2), dmem16(m, src + 4), p);
		float X = p[0], Y = p[1], Z = p[2], W = p[3];
		uint32_t sx = 0, sy = 0;
		if (W != 0) {
			sx = low16(h->zsTrans[0] + (X / W) * h->zsScale[0]);
			sy = low16(h->zsTrans[1] + (Y / W) * h->zsScale[1]);
		}
		int32_t k = (int32_t) (W * 31);
		uint32_t flags = (X < -W ? 0x10 : 0) + (X > W ? 0x01 : 0) + (Y < -W ? 0x20 : 0) + (Y > W ? 0x02 : 0) + (W < 0.1f ? 0x04 : 0);
		int32_t fog = 0;
		if (W > 0) {
			fog = (int32_t) ((Z / W) * h->fogMul + h->fogOffset);
			fog = fog < 0 ? 0 : fog > 255 ? 255 : fog;
		}
		dmemPut16(m, dst, sx);
		dmemPut16(m, dst + 2, sy);
		dmemPut32(m, dst + 4, (uint32_t) (k != 0 ? 0x7FFFFFFF / k : 0x7FFFFFFF));
		dmemPut16(m, dst + 8, low16(X));
		dmemPut16(m, dst + 10, low16(Y));
		m[(dst + 12) & 0xFFF] = (uint8_t) flags;
		m[(dst + 13) & 0xFFF] = (uint8_t) fog;
		dmemPut16(m, dst + 14, low16(W));
	}
}

// 0xD1: the light count, the ambient colour, each light's colour and direction (the first 12), then
// the two lookats, all from DMEM records 24 bytes apart.
static void zsSetLights(struct Hle* h, uint32_t w1) {
	const uint8_t* m = h->zsMem;
	uint32_t count = ((w1 >> 12) & 0xFF) + 1, a = zsBiased(w1 & 0xFFF);
	h->lights = count < LIGHTS ? (int) count : LIGHTS;
	for (int k = 0; k < 3; ++k) {
		h->lightColor[h->lights][k] = unit255(dmem8(m, a + (uint32_t) k));
	}
	for (uint32_t l = 0; l < count && l < LIGHTS; ++l) {
		uint32_t b = a + 8 + 24 * l;
		for (uint32_t k = 0; k < 3; ++k) {
			h->lightColor[l][k] = unit255(dmem8(m, b + k));
			h->lightDir[l][k] = (float) (int8_t) dmem8(m, b + 8 + k);
		}
		hleNormalize(h->lightDir[l]);
	}
	for (uint32_t j = 0; j < 2; ++j) {
		uint32_t c = a + 8 + 24 * count + 24 * j;
		for (uint32_t k = 0; k < 3; ++k) {
			h->lookat[j][k] = (float) (int8_t) dmem8(m, c + 8 + k);
		}
		hleNormalize(h->lookat[j]);
	}
}

// 0xD2: each vertex's normal through the modelview, lit (ambient plus each light facing it), the
// material colour scaled by the light; and texture coordinates from the normal through the
// projection, against the two lookats.
static void zsLight(struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t cs = zsBiased((w0 >> 12) & 0xFFF), ns = zsBiased(w0 & 0xFFF);
	uint32_t cd = zsBiased((w1 >> 12) & 0xFFF), td = zsBiased(w1 & 0xFFF), count = (w1 >> 24) + 1;
	const float* M = h->modelview[h->depth];
	const float* P = h->projection;
	for (uint32_t i = 0; i < count; ++i) {
		float n0 = (float) (int8_t) dmem8(m, ns + 3 * i), n1 = (float) (int8_t) dmem8(m, ns + 3 * i + 1);
		float n2 = (float) (int8_t) dmem8(m, ns + 3 * i + 2);
		float e[3];
		for (int c = 0; c < 3; ++c) {
			e[c] = n0 * M[c] + n1 * M[4 + c] + n2 * M[8 + c];
		}
		hleNormalize(e);
		float sum[3] = { h->lightColor[h->lights][0], h->lightColor[h->lights][1], h->lightColor[h->lights][2] };
		for (int l = 0; l < h->lights; ++l) {
			const float* L = h->lightDir[l];
			float d = e[0] * L[0] + e[1] * L[1] + e[2] * L[2];
			if (d > 0) {
				for (int k = 0; k < 3; ++k) {
					sum[k] = sum[k] + d * h->lightColor[l][k];
				}
			}
		}
		float p[3];
		for (int c = 0; c < 3; ++c) {
			p[c] = e[0] * P[c] + e[1] * P[4 + c] + e[2] * P[8 + c];
		}
		hleNormalize(p);
		const float* La = h->lookat[0];
		const float* Lb = h->lookat[1];
		float x = p[0] * La[0] + p[1] * La[1] + p[2] * La[2];
		float y = p[0] * Lb[0] + p[1] * Lb[1] + p[2] * Lb[2];
		for (uint32_t k = 0; k < 3; ++k) {
			float g = (float) dmem8(m, cs + 4 * i + k);
			float S = sum[k] > 1 ? 1 : sum[k];
			float c = (S * g) / 255;
			m[(cd + 4 * i + k) & 0xFFF] = (uint8_t) (int32_t) (c * 255);
		}
		m[(cd + 4 * i + 3) & 0xFFF] = dmem8(m, cs + 4 * i + 3);
		dmemPut16(m, td + 4 * i, low16(((x + 1) * 512) * 32));
		dmemPut16(m, td + 4 * i + 2, low16(((y + 1) * 512) * 32));
	}
}

// 0xDC: DMEM loaded from or saved to RDRAM, a matrix loaded, or the viewport.
static void zsMoveMemory(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t select = w0 & 0x0E, dmem = ((w0 >> 6) & 0x1FF) * 8, length = ((w0 >> 15) & 0x1FF) * 8 + 1;
	uint32_t a = hleAddress(h, w1);
	switch (select) {
	case 0:
		if (!(w0 & 1)) {
			for (uint32_t i = 0; i < length; ++i) {
				m[(dmem + i) & 0xFFF] = rdram8(n, a + i);
			}
		} else if (!h->dry) {
			n64RdramWrite(n, a, length);
			for (uint32_t i = 0; i < length; ++i) {
				rdramPut8(n, a + i, dmem8(m, dmem + i));
			}
		}
		break;
	case 4:
	case 6:
	case 8:
		// mvp is not recomputed.
		hleReadMatrix(n, a, zsMatrix(h, select));
		break;
	case 12:
		viewport(n, h, a);
		h->texScaleS = h->texScaleT = 1;
		h->texLevel = 0;
		h->texTile = 0;
		h->texOn = true;
		hleSetGeometry(h, 0, GEOM_SHADE | GEOM_SHADING_SMOOTH, true);
		break;
	default:
		break;
	}
}

// 0xDB: a segment's base, or fog.
static void zsMoveWord(struct Hle* h, uint32_t w0, uint32_t w1) {
	uint32_t index = w0 & 0xFF, offset = (w0 >> 8) & 0xFFFF;
	if (index == 6) {
		h->segments[(offset / 4) % 16] = w1 & 0xFFFFFF;
	} else if (index == 8) {
		h->fogMul = (float) (int16_t) (w1 >> 16);
		h->fogOffset = (float) (int16_t) (w1 & 0xFFFF);
	}
}

// The main list from physical pc, with its own call stack in h->stack (h->sp untouched).
static void zsMainList(struct N64* n, struct Hle* h, uint32_t pc) {
	int depth = 0;
	for (uint32_t i = 0; i < 1u << 20 && pc; ++i) {
		uint32_t w0 = hleRd32(n, pc), w1 = hleRd32(n, pc + 4), next = pc + 8, op = w0 >> 24;
		switch (op) {
		case 0x80:
			zsObjects(n, h, hleAddress(h, w0));
			zsObjects(n, h, hleAddress(h, w1));
			break;
		case 0x81:
			zsRdpList(n, h, hleAddress(h, w1));
			break;
		case 0xD1:
			zsSetLights(h, w1);
			break;
		case 0xD2:
			zsLight(h, w0, w1);
			break;
		case 0xD5: {
			float* s = zsMatrix(h, w0 & 0xF);
			float* t = zsMatrix(h, (w1 >> 16) & 0xF);
			float* d = zsMatrix(h, w1 & 0xF);
			if (s && t && d) {
				hleMultiply(d, s, t);
			}
			break;
		}
		case 0xD6:
			zsTransform(h, w1);
			break;
		case 0xDB:
			zsMoveWord(h, w0, w1);
			break;
		case 0xDC:
			zsMoveMemory(n, h, w0, w1);
			break;
		case 0xDE:
			// A full stack makes a call a branch.
			if (!((w0 >> 16) & 0xFF) && depth < DL_DEPTH) {
				h->stack[depth++] = pc + 8;
			}
			next = hleAddress(h, w1);
			break;
		case 0xDF:
			if (!depth) {
				return;
			}
			next = h->stack[--depth];
			break;
		case 0xBB:
			h->texScaleS = (float) (w1 >> 16) / 65536;
			h->texScaleT = (float) (w1 & 0xFFFF) / 65536;
			h->texLevel = (w0 >> 11) & 7;
			h->texTile = (w0 >> 8) & 7;
			h->texOn = (w0 & 0xFF) != 0;
			break;
		case 0xB6:
			hleSetGeometry(h, w1, 0, false);
			break;
		case 0xB7:
			hleSetGeometry(h, 0, w1, false);
			break;
		case 0xE2:
		case 0xE3:
			hleOtherMode(n, h, op == 0xE3, (w0 >> 8) & 0xFF, w0 & 0xFF, w1);
			break;
		case 0x00:
		case 0xB2:
		case 0xB3:
		case 0xB4:
		case 0xBE:
		case 0xD0:
		case 0xD3:
		case 0xD4:
		case 0xD7:
		case 0xD8:
		case 0xD9:
		case 0xDA:
			break;
		default:
			if (op >= 0xE4) {
				next = hleRdpCommand(n, h, pc, w0, w1);
				break;
			}
			// Anything else: the microcode is left to the RSP, from this task on.
			snprintf(h->why, sizeof(h->why), "ZSort op %02X", (unsigned) op);
			hleReject(h);
			return;
		}
		pc = next;
	}
}

// A ZSort task: the task's data copied as the DMEM image (zeros past its size), the task's own state
// cleared, then the main list.
static void zsTask(struct N64* n, struct Hle* h, const uint8_t* task) {
	uint32_t data = be32(task + 0x18) & 0xFFFFFF, size = be32(task + 0x1C);
	for (uint32_t i = 0; i < 0x1000; ++i) {
		h->zsDmem[i] = i < size ? rdram8(n, data + i) : 0;
	}
	h->zsMem = h->zsDmem;
	h->zsRdp[0] = h->zsRdp[1] = h->zsRdp[2] = 0;
	h->zsScale[0] = h->zsScale[1] = 0;
	h->zsTrans[0] = h->zsTrans[1] = 0;
	zsMainList(n, h, hleAddress(h, be32(task + 0x30)));
}

// =====================================================================================================
// ZSortB
// =====================================================================================================

// The matrix 0x830, 0x870 or 0x8B0 names (modelview, projection, mvp), or none.
static float* zsbMatrix(struct Hle* h, uint32_t name) {
	return name == 0x830 ? h->modelview[h->depth] : name == 0x870 ? h->projection : name == 0x8B0 ? h->mvp : NULL;
}

// The RDP side, for opcodes 0xDD and up in the lists and every command of an RDP list: masks, the
// triangles' texture setup, other modes (plain or through the masks), the rest passed on. Returns the
// next command's address.
static uint32_t zsbRdpSide(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1) {
	uint32_t op = w0 >> 24;
	switch (op) {
	case 0xDD:
		h->zsbMask[0] = w0 | 0xFF000000;
		h->zsbMask[1] = w1;
		return pc + 8;
	case 0xDE:
		h->texScaleS = h->texScaleT = 1;
		h->texLevel = (w1 >> 3) & 7;
		h->texTile = w1 & 7;
		h->texOn = true;
		hleSetGeometry(h, 0, GEOM_SHADE | GEOM_SHADING_SMOOTH, true);
		return pc + 8;
	case 0xDF:
	case 0xE1:
	case 0xF1:
		return pc + 8;
	case 0xE2:
	case 0xE3: {
		// a + 1 one bits whose highest is bit 31 - b.
		uint32_t mask = (uint32_t) (INT32_MIN >> (w0 & 0x1F)) >> ((w0 >> 8) & 0x1F);
		hleOtherModeMask(n, h, op == 0xE3, mask, w1);
		return pc + 8;
	}
	case 0xEF:
		h->modeH = ((w0 & h->zsbMask[0]) | (h->modeH & ~h->zsbMask[0])) & 0xFFFFFF;
		h->modeL = (w1 & h->zsbMask[1]) | (h->modeL & ~h->zsbMask[1]);
		emitOtherModes(n, h);
		return pc + 8;
	default:
		return hleRdpCommand(n, h, pc, w0, w1);
	}
}

// An RDP list at physical a, through the RDP side; 0xDF ends it.
static void zsbRdpList(struct N64* n, struct Hle* h, uint32_t a) {
	for (int i = 0; i < 65536 && a; ++i) {
		uint32_t w0 = hleRd32(n, a), w1 = hleRd32(n, a + 4);
		if ((w0 >> 24) == 0xDF) {
			break;
		}
		a = zsbRdpSide(n, h, a, w0, w1);
	}
}

// An object's textured triangle or quad: 16-byte vertex records at a (x and y in quarter pixels,
// colour bytes, s, t, and an inverse w that, equal to the colour word or negative, means w 1).
static void zsbDraw(struct N64* n, struct Hle* h, uint32_t a, bool quad) {
	bool persp = (h->modeH & 0x80000) != 0;
	float d = persp ? 32.0f : 64.0f;
	struct ScreenVertex v[4];
	int count = quad ? 4 : 3;
	for (int i = 0; i < count; ++i) {
		uint32_t r = a + 16 * (uint32_t) i;
		struct ScreenVertex* s = &v[i];
		s->x = (float) hleRd16(n, r) / 4;
		s->y = (float) hleRd16(n, r + 2) / 4;
		s->z = 0;
		int32_t colour = (int32_t) hleRd32(n, r + 4), q = (int32_t) hleRd32(n, r + 12);
		float w = 1;
		if (q != colour && q >= 0) {
			w = runtimeFloat(q != 0 ? 0x7FFFFFFF / q : 0x7FFFFFFF) / h->zsbInvw;
		}
		s->invW = w != 0 ? 1 / w : 1;
		s->r = unit255(rdram8(n, r + 4));
		s->g = unit255(rdram8(n, r + 5));
		s->b = unit255(rdram8(n, r + 6));
		s->a = unit255(rdram8(n, r + 7));
		s->s = (float) hleRd16(n, r + 8) / d;
		s->t = (float) hleRd16(n, r + 10) / d;
	}
	bool texOn = h->texOn;
	h->texOn = true;
	hleTriangle(n, h, &v[0], &v[1], &v[2], NULL);
	if (quad) {
		hleTriangle(n, h, &v[2], &v[1], &v[3], NULL);
	}
	h->texOn = texOn;
}

// An object list from physical at: kinds 0, 2 and 4 run their changed RDP lists (a word of 0 runs
// none), then kind 2 draws a triangle and kind 4 a quad; the other kinds only link on.
static void zsbObjects(struct N64* n, struct Hle* h, uint32_t at) {
	for (int i = 0; i < 65536 && at; ++i) {
		uint32_t a = at & ~7u, kind = at & 7;
		if (kind == 0 || kind == 2 || kind == 4) {
			for (int l = 0; l < 3; ++l) {
				uint32_t w = hleRd32(n, a + 4 + 4 * (uint32_t) l);
				if (w != h->zsRdp[l]) {
					h->zsRdp[l] = w;
					if (w) {
						zsbRdpList(n, h, hleAddress(h, w));
					}
				}
			}
			if (kind) {
				zsbDraw(n, h, a + 16, kind == 4);
			}
		}
		at = hleAddress(h, hleRd32(n, a));
	}
}

// 0x0C: count vertices from DMEM through mvp to 16-byte records: screen x and y (clamped by the
// inverse-w limit), an inverse w, clip-space x and y, clip flags, fog from the fog table, w.
static void zsbTransform(struct Hle* h, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t count = (w1 >> 24) + 1, s = (w1 >> 12) & 0xFFF, d = w1 & 0xFFF;
	float f = h->zsbInvw;
	for (uint32_t i = 0; i < count; ++i) {
		uint32_t src = s + 6 * i, dst = d + 16 * i;
		float p[4];
		throughMvp(h, dmem16(m, src), dmem16(m, src + 2), dmem16(m, src + 4), p);
		float X = p[0], Y = p[1], Z = p[2], W = p[3];
		float iw = W <= 0 ? f : 1 / W;
		float xw = X * iw, yw = Y * iw;
		xw = xw < -f ? -f : xw > f ? f : xw;
		yw = yw < -f ? -f : yw > f ? f : yw;
		int32_t fog = (int32_t) (W * (h->fogMul / 65536) + h->fogOffset);
		fog = fog < -128 ? -128 : fog > 127 ? 127 : fog;
		int32_t k = (int32_t) (W * f);
		uint32_t flags = (X >= W ? 0x10 : 0) + (Y >= W ? 0x20 : 0) + (Z >= W ? 0x40 : 0) + (X <= -W ? 0x01 : 0) + (Y <= -W ? 0x02 : 0) +
		                 (Z <= -W ? 0x04 : 0);
		dmemPut16(m, dst, low16(h->zsTrans[0] + xw * h->zsScale[0]));
		dmemPut16(m, dst + 2, low16(h->zsTrans[1] + yw * h->zsScale[1]));
		dmemPut32(m, dst + 4, (uint32_t) (k != 0 ? 0x7FFFFFFF / k : 0x7FFFFFFF));
		dmemPut16(m, dst + 8, low16(X));
		dmemPut16(m, dst + 10, low16(Y));
		m[(dst + 12) & 0xFFF] = (uint8_t) flags;
		m[(dst + 13) & 0xFFF] = h->zsbFog[fog + 128];
		dmemPut16(m, dst + 14, low16(W));
	}
}

// 0x04: a matrix loaded or saved (s15.16), the viewport, or DMEM loaded from or saved to RDRAM (the
// fog table captured from what moves to 0x730).
static void zsbMoveMemory(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	bool save = (w0 >> 23) & 1;
	uint32_t length = ((w0 >> 12) & 0x7FF) + 1, off = w0 & 0xFFF, a = hleAddress(h, w1);
	float* mtx = zsbMatrix(h, off);
	if (mtx) {
		if (!save) {
			hleReadMatrix(n, a, mtx);
		} else if (!h->dry) {
			n64RdramWrite(n, a, 64);
			for (uint32_t e = 0; e < 16; ++e) {
				// Rounded to a 64-bit integer in the current rounding mode (llrintf), low 32 bits kept.
				uint32_t v = (uint32_t) llrintf(mtx[e] * 65536);
				rdramPut8(n, a + 2 * e, v >> 24);
				rdramPut8(n, a + 2 * e + 1, v >> 16);
				rdramPut8(n, a + 32 + 2 * e, v >> 8);
				rdramPut8(n, a + 32 + 2 * e + 1, v);
			}
		}
		return;
	}
	if (off == 0) {
		// Unlike ZSort's, no texture or geometry change.
		viewport(n, h, a);
		return;
	}
	if (off + length > 0x1000) {
		return;
	}
	if (off == 0x730) {
		for (uint32_t i = 0; i < length && i < 256; ++i) {
			h->zsbFog[i] = rdram8(n, a + i);
		}
	}
	if (!save) {
		for (uint32_t i = 0; i < length; ++i) {
			m[off + i] = rdram8(n, a + i);
		}
	} else if (!h->dry) {
		n64RdramWrite(n, a, length);
		for (uint32_t i = 0; i < length; ++i) {
			rdramPut8(n, a + i, m[off + i]);
		}
	}
}

// 0x18: the two lookats from DMEM records (signed bytes / 256) through the modelview, normalized with
// the scale held to 256 at most.
static void zsbLookats(struct Hle* h, uint32_t w1) {
	const uint8_t* m = h->zsMem;
	const float* M = h->modelview[h->depth];
	uint32_t b = (w1 & 0xFFF) + (w1 >> 12 ? 0 : 24);
	for (uint32_t l = 0; l < 2; ++l) {
		uint32_t r = b + 24 * l;
		float d0 = (float) (int8_t) dmem8(m, r + 16) / 256, d1 = (float) (int8_t) dmem8(m, r + 17) / 256;
		float d2 = (float) (int8_t) dmem8(m, r + 18) / 256;
		float v[3];
		for (int c = 0; c < 3; ++c) {
			v[c] = M[c] * d0 + M[4 + c] * d1 + M[8 + c] * d2;
		}
		float len = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
		// A true square root and division, not a reciprocal square root.
		float k = len != 0 ? 1 / sqrtf(len) : 256;
		if (k > 256) {
			k = 256;
		}
		for (int c = 0; c < 3; ++c) {
			h->lookat[l][c] = v[c] * k;
		}
	}
}

// 0x14: texture coordinates from DMEM normals (signed bytes / 256) against the two lookats.
static void zsbTexCoords(struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t count = (w1 >> 24) + 1, N = w0 & 0xFFF, T = w1 & 0xFFF;
	const float* La = h->lookat[0];
	const float* Lb = h->lookat[1];
	for (uint32_t i = 0; i < count; ++i) {
		float e0 = (float) (int8_t) dmem8(m, N + 3 * i) / 256, e1 = (float) (int8_t) dmem8(m, N + 3 * i + 1) / 256;
		float e2 = (float) (int8_t) dmem8(m, N + 3 * i + 2) / 256;
		float x = e0 * La[0] + e1 * La[1] + e2 * La[2];
		float y = e0 * Lb[0] + e1 * Lb[1] + e2 * Lb[2];
		dmemPut16(m, T + 4 * i, low16((x + 0.5f) * 1024));
		dmemPut16(m, T + 4 * i + 2, low16((y + 0.5f) * 1024));
	}
}

// 0x24: ADPCM frames (a header byte, then 8 bytes of 4-bit samples) from RDRAM decoded to DMEM 0x30
// on, through the predictor table, from the two previous samples at DMEM 0 and 2.
static void zsbDecode(struct N64* n, struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t src = hleAddress(h, w1) + ((w0 >> 12) & 0xF), dst = 0x30;
	int32_t remaining = (int32_t) (w0 & 0xFFF);
	int32_t p1 = dmem16(m, 0), p2 = dmem16(m, 2);
	while (remaining > 0) {
		uint32_t head = rdram8(n, src++);
		int row = (int) (head & 0xF) * 2;
		if (row > 6) {
			return;
		}
		int32_t scale = (int16_t) (uint16_t) (1u << (head >> 4));
		for (int half = 0; half < 2; ++half) {
			int32_t q[8];
			for (int b = 0; b < 4; ++b) {
				int32_t v = hleRd8(n, src++);
				q[2 * b] = v >> 4;
				q[2 * b + 1] = (int32_t) ((v & 0xF) ^ 8) - 8;
			}
			int32_t out[8];
			for (int i = 0; i < 8; ++i) {
				uint32_t S = 0;
				for (int j = 0; j < i; ++j) {
					S += (uint32_t) (h->zsbTable[row + 1][i - 1 - j] * q[j]);
				}
				S += (uint32_t) (q[i] * 2048);
				S *= (uint32_t) scale;
				uint32_t P = (uint32_t) (p1 * h->zsbTable[row][i]) + (uint32_t) (p2 * h->zsbTable[row + 1][i]);
				// Taken as a signed 16-bit sample, as p1 and p2 are (spec 4.15 doesn't say).
				out[i] = (int16_t) (uint16_t) ((int32_t) (S * 32 + P * 32) >> 16);
				dmemPut16(m, dst + 2 * (uint32_t) i, (uint32_t) out[i]);
			}
			p1 = out[6];
			p2 = out[7];
			dst += 16;
		}
		remaining -= 9;
	}
}

// 0x1C: samples at DMEM 0x30 on, resampled (step and start in 8.16), mixed into the stereo pairs at
// the destination DMEM 0x10 names, at the two volumes at 0x904 and 0x906.
static void zsbMix(struct Hle* h, uint32_t w0, uint32_t w1) {
	uint8_t* m = h->zsMem;
	uint32_t count = w1 >> 24;
	float step = (float) ((w0 >> 16) & 0xFF) + (float) (w0 & 0xFFFF) / 65536;
	float start = (float) ((w1 >> 16) & 0xFF) + (float) (w1 & 0xFFFF) / 65536;
	uint32_t dst = dmem32(m, 0x10);
	uint32_t vol0 = (uint16_t) dmem16(m, 0x904), vol1 = (uint16_t) dmem16(m, 0x906);
	for (uint32_t i = 0; i < count; i += 4) {
		for (uint32_t j = 0; j < 4; ++j) {
			float pos = (float) i * step + (float) j * step + start;
			int32_t whole = (int32_t) pos;
			float frac = fabsf(pos - (float) whole);
			uint32_t idx = (uint32_t) whole * 2;
			int32_t a = dmem16(m, 0x30 + idx), b = dmem16(m, 0x32 + idx);
			int32_t diff = (int16_t) (uint16_t) (b - a);
			int32_t left = dmem16(m, dst);
			uint32_t f16 = (uint32_t) (int32_t) (frac * 65536);
			int32_t sample = (int16_t) (uint16_t) ((int32_t) ((uint32_t) a * 65536 + (uint32_t) diff * f16) >> 16);
			uint32_t base = (uint32_t) left * 65536;
			dmemPut16(m, dst, (uint32_t) ((int32_t) (base + vol0 * (uint32_t) sample) >> 16));
			dmemPut16(m, dst + 2, (uint32_t) ((int32_t) (base + vol1 * (uint32_t) sample) >> 16));
			dst += 4;
		}
	}
}

// One command of the list running. False when the run ends (done, or waiting for the CPU).
static bool zsbStep(struct N64* n, struct Hle* h) {
	uint8_t* m = h->zsMem;
	uint32_t pc = h->zsbPc[h->zsbList];
	uint32_t w0 = hleRd32(n, pc), w1 = hleRd32(n, pc + 4), next = pc + 8, op = w0 >> 24;
	switch (op) {
	case 0x02:
		// The main list's end: with the sub list ended, the task's; otherwise it waits for signal 0,
		// then the sub list runs. A run that ends here leaves zsbPc as it is (spec 4.6 says so for the
		// wait and for 0x1A, not for this done case: read the same way).
		if (h->zsbEnded[1]) {
			h->zsbDone = true;
			return false;
		}
		h->zsbEnded[0] = true;
		if (!(n->sp.status & SIG0)) {
			if (!h->dry) {
				h->waiting = true;
			}
			return false;
		}
		if (!h->dry) {
			n->sp.status &= ~(uint32_t) SIG0;
		}
		h->zsbPc[0] = pc + 8;
		h->zsbList = 1;
		return true;
	case 0x1A:
		// The sub list's end: with the main list ended, the task's; otherwise back to the main list.
		if (h->zsbEnded[0]) {
			h->zsbDone = true;
			return false;
		}
		h->zsbEnded[1] = true;
		h->zsbPc[1] = pc + 8;
		h->zsbList = 0;
		return true;
	case 0x12:
		// Wait for the CPU: signal 3 and an SP interrupt (once), then wait while signal 3 stays set.
		if (!h->zsbSignal && !h->dry) {
			n->sp.status = (n->sp.status & ~(uint32_t) (SIG1 | SIG2)) | SIG3;
			n64Interrupt(n, MI_SP, true);
		}
		if (h->dry || (n->sp.status & SIG3)) {
			h->zsbSignal = true;
			if (!h->dry) {
				h->waiting = true;
			}
			return false;
		}
		h->zsbSignal = false;
		break;
	case 0x04:
		zsbMoveMemory(n, h, w0, w1);
		break;
	case 0x06:
		// Move word: a word into DMEM; to 0x010 just before a move memory, also the inverse-w limit.
		if ((w0 & 0xFFF) == 0x010 && (hleRd32(n, pc + 8) >> 24) == 0x04) {
			h->zsbInvw = (float) w1;
		}
		dmemPut32(m, w0 & 0xFFC, w1);
		break;
	case 0x08: {
		float* t = zsbMatrix(h, w1 & 0xFFF);
		if (t) {
			for (int r = 0; r < 3; ++r) {
				for (int c = r + 1; c < 3; ++c) {
					float x = t[4 * r + c];
					t[4 * r + c] = t[4 * c + r];
					t[4 * c + r] = x;
				}
			}
		}
		break;
	}
	case 0x0A: {
		float* a = zsbMatrix(h, w0 & 0xFFF);
		float* b = zsbMatrix(h, (w1 >> 16) & 0xFFF);
		float* d = zsbMatrix(h, w1 & 0xFFF);
		if (a && b && d) {
			hleMultiply(d, a, b);
		}
		break;
	}
	case 0x0C:
		zsbTransform(h, w1);
		break;
	case 0x0E:
		if (w1) {
			zsbRdpList(n, h, hleAddress(h, w1));
		}
		break;
	case 0x10:
		zsbObjects(n, h, hleAddress(h, w0));
		zsbObjects(n, h, hleAddress(h, w1));
		break;
	case 0x14:
		zsbTexCoords(h, w0, w1);
		break;
	case 0x18:
		zsbLookats(h, w1);
		break;
	case 0x1C:
		zsbMix(h, w0, w1);
		break;
	case 0x1E:
		memset(m + 0xC20, 0, 0x200);
		break;
	case 0x22: {
		// Load table: the 8 x 8 predictor table, then 8 bytes into DMEM 0 and their address at 8.
		uint32_t t = hleAddress(h, w0), s = hleAddress(h, w1);
		for (uint32_t r = 0; r < 8; ++r) {
			for (uint32_t c = 0; c < 8; ++c) {
				h->zsbTable[r][c] = hleRd16(n, t + 16 * r + 2 * c);
			}
		}
		for (uint32_t i = 0; i < 8; ++i) {
			m[i] = rdram8(n, s + i);
		}
		dmemPut32(m, 8, s);
		break;
	}
	case 0x24:
		zsbDecode(n, h, w0, w1);
		break;
	case 0x26:
		// Send a word: a DMEM word to DMEM 0, then DMEM 0-7 to RDRAM.
		dmemPut32(m, 0, dmem32(m, w0 & 0xFFC));
		if (!h->dry) {
			uint32_t d = hleAddress(h, w1);
			n64RdramWrite(n, d, 8);
			for (uint32_t i = 0; i < 8; ++i) {
				rdramPut8(n, d + i, m[i]);
			}
		}
		break;
	default:
		if (op >= 0xDD) {
			next = zsbRdpSide(n, h, pc, w0, w1);
		}
		break;
	}
	h->zsbPc[h->zsbList] = next;
	return true;
}

// A run, at the task's start and at each resume: up to 2^22 commands from where the lists stand.
static void zsbRun(struct N64* n, struct Hle* h) {
	h->waiting = false;
	h->zsMem = h->dry ? h->zsDmem : n->sp.mem;
	for (uint32_t i = 0; i < 1u << 22; ++i) {
		if (!zsbStep(n, h)) {
			return;
		}
	}
	h->zsbDone = true;
}

// A ZSortB task: the task's data into DMEM (the SP's up to the task block, or zsDmem dry), the
// state kept from the first task set once, the two lists' starts, signal 4, then a run.
static void zsbTask(struct N64* n, struct Hle* h, const uint8_t* task) {
	uint32_t data = be32(task + 0x18) & 0xFFFFFF, size = be32(task + 0x1C);
	if (!h->dry) {
		for (uint32_t i = 0; i < 0xFC0 && i < size; ++i) {
			n->sp.mem[i] = rdram8(n, data + i);
		}
	} else {
		for (uint32_t i = 0; i < 0x1000; ++i) {
			h->zsDmem[i] = i < size ? rdram8(n, data + i) : 0;
		}
	}
	h->zsRdp[0] = h->zsRdp[1] = h->zsRdp[2] = 0;
	if (!h->zsbInit) {
		h->zsbInit = true;
		h->zsbInvw = 10.0f;
		h->zsbMask[0] = h->zsbMask[1] = 0;
		memset(h->zsbFog, 0, sizeof(h->zsbFog));
		memset(h->zsbTable, 0, sizeof(h->zsbTable));
	}
	h->zsbPc[0] = be32(task + 0x30) & 0xFFFFFF;
	h->zsbPc[1] = be32(task + 0x38) & 0xFFFFFF;
	h->zsbList = 0;
	h->zsbEnded[0] = h->zsbEnded[1] = false;
	h->zsbSignal = false;
	h->zsbDone = false;
	if (!h->dry) {
		n->sp.status = (n->sp.status & ~(uint32_t) (SIG1 | SIG2)) | SIG4;
	}
	zsbRun(n, h);
}

// ---- Entry points

void hleZsortTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry) {
	// The core has set h->dry to dry; dry mode below is that field, as for ZSortB's resumes.
	if (h->family == FAMILY_ZSORT) {
		zsTask(n, h, task);
	} else if (h->family == FAMILY_ZSORTB) {
		zsbTask(n, h, task);
	}
}

void hleZsortResume(struct N64* n, struct Hle* h) {
	zsbRun(n, h);
}
