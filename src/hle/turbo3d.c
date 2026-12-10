/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "hle.h"

// Turbo3D (code hash 0xA9DAF288) and T3DUX (0xEE50B3B1), each task run whole. The task's list is a
// run of fixed entries: an optional global state (other modes, the segments, the viewport, an RDP
// list), an object state (render and texture state, other modes, a matrix, an RDP list), vertices and
// triangles. T3DUX's vertices are 8 bytes with their colours in a table, and its triangles carry
// texture coordinates from the same table and a palette. Neither writes RDRAM, touches the SP or
// waits, and a dry run does everything a real one does (the core counts the output instead).

// The most entries a task list runs, and commands an RDP list runs.
enum { ENTRIES_MAX = 65536, RDP_MAX = 65536 };

static inline uint32_t rdByte(struct N64* n, uint32_t a) {
	return (uint8_t) hleRd8(n, a);
}

// A colour byte c as c / 255: a single-precision division at run time, so it rounds in the mode the
// game left its FPU in. Not hleUnit255, which holds the quotients rounded to nearest.
static inline float unit255(uint32_t c) {
	return (float) (int32_t) c / 255.0f;
}

// The RDP's Set Other Modes with modeH and modeL as they stand.
static void emitOtherModes(struct N64* n, struct Hle* h) {
	hleEmit(n, h, (uint64_t) 0xEF << 56 | (uint64_t) (h->modeH & 0xFFFFFF) << 32 | h->modeL);
}

// An RDP list at a segmented word (0 runs nothing). It ends at a command whose two words are both 0
// (an address of 0 doesn't end it), or after RDP_MAX commands. A texture rectangle goes out as it is
// with the next 8 bytes as its second word, whatever they hold. Every other command, display-list
// opcodes included, goes to the RDP as hleRdpCommand passes it on; a Set Tile is kept in t3duxTile
// first, for T3DUX's palettes (a Turbo3D task's too, so a later T3DUX task sees it).
static void rdpList(struct N64* n, struct Hle* h, uint32_t word) {
	if (!word) {
		return;
	}
	uint32_t a = hleAddress(h, word);
	for (int i = 0; i < RDP_MAX; ++i) {
		uint32_t w0 = hleRd32(n, a), w1 = hleRd32(n, a + 4);
		if (!w0 && !w1) {
			return;
		}
		uint32_t op = w0 >> 24;
		if (op == 0xE4 || op == 0xE5) {
			hleEmit(n, h, (uint64_t) w0 << 32 | w1);
			uint32_t w2 = hleRd32(n, a + 8), w3 = hleRd32(n, a + 12);
			hleEmit(n, h, (uint64_t) w2 << 32 | w3);
			a += 16;
		} else {
			if (op == 0xF5) {
				h->t3duxTile[0] = w0;
				h->t3duxTile[1] = w1;
			}
			a = hleRdpCommand(n, h, a, w0, w1);
		}
	}
}

// A global state: other modes (sent), the 16 segment bases, the viewport, then its RDP list.
static void globalState(struct N64* n, struct Hle* h, uint32_t word) {
	uint32_t g = hleAddress(h, word);
	h->modeH = hleRd32(n, g + 8) & 0xFFFFFF;
	h->modeL = hleRd32(n, g + 12);
	emitOtherModes(n, h);
	for (uint32_t s = 0; s < 16; ++s) {
		h->segments[s] = hleRd32(n, g + 16 + 4 * s) & 0xFFFFFF;
	}
	// The viewport is the raw word plus 80 (wrapping at 32 bits) resolved with the segments just set,
	// so not G + 80 when the word's segment moved.
	hleViewport(n, h, hleAddress(h, word + 80));
	rdpList(n, h, hleRd32(n, g + 96));
}

// What both microcodes' objects begin with once the texture state is set: other modes from the
// object state (sent), its matrix straight into mvp unless kept (modelview and projection are left as
// they are), then the geometry mode: lighting and fog cleared, the render state set (Fast3D's layout)
// with z-buffer, shade, smooth shading and cull back.
static void objectModes(struct N64* n, struct Hle* h, uint32_t s, uint32_t render, bool keepMatrix) {
	h->modeH = hleRd32(n, s + 16) & 0xFFFFFF;
	h->modeL = hleRd32(n, s + 20);
	emitOtherModes(n, h);
	if (!keepMatrix) {
		hleReadMatrix(n, s + 24, h->mvp);
	}
	hleSetGeometry(h, 0x30000, render | 0x2205, false);
}

// Turbo3D's pre-transformed path (flag 2 with vertices and triangles): the object's RDP list, then
// each triangle straight to hleTriangle from 16-byte screen-space records (x, y quarter pixels; z
// s15.16 in the viewport's depth units; s, t s10.5; colour bytes). No clipping or culling; a
// triangle with a corner at or past the vertex count is skipped. The vertex buffer is untouched.
static void turboPreTransformed(struct N64* n, struct Hle* h, uint32_t s, uint32_t verts, uint32_t tris, uint32_t vertexCount,
                                uint32_t count) {
	uint32_t v = hleAddress(h, verts), t = hleAddress(h, tris);
	rdpList(n, h, hleRd32(n, s + 12));
	for (uint32_t i = 0; i < count; ++i, t += 4) {
		uint32_t index[3] = { rdByte(n, t), rdByte(n, t + 1), rdByte(n, t + 2) };
		if (index[0] >= vertexCount || index[1] >= vertexCount || index[2] >= vertexCount) {
			continue;
		}
		struct ScreenVertex c[3];
		for (int j = 0; j < 3; ++j) {
			uint32_t e = v + 16 * index[j];
			float z = (((float) (int32_t) hleRd32(n, e + 4) / 65536.0f) * 32.0f) / 32767.0f;
			c[j].x = (float) hleRd16(n, e) / 4.0f;
			c[j].y = (float) hleRd16(n, e + 2) / 4.0f;
			c[j].z = z < 0 ? 0 : z > 1 ? 1 : z;
			c[j].invW = 1;
			c[j].r = unit255(rdByte(n, e + 12));
			c[j].g = unit255(rdByte(n, e + 13));
			c[j].b = unit255(rdByte(n, e + 14));
			c[j].a = unit255(rdByte(n, e + 15));
			c[j].s = (float) hleRd16(n, e + 8) / 32.0f;
			c[j].t = (float) hleRd16(n, e + 10) / 32.0f;
		}
		// No flat-shading vertex: this microcode never gives one.
		hleTriangle(n, h, &c[0], &c[1], &c[2], NULL);
	}
}

// A Turbo3D object. The object state: render state, texture state, vertex count, first buffer slot,
// triangle count, flag, RDP list, other modes, matrix. Flag 1 keeps the last matrix; flag 2 with
// vertices and triangles takes the pre-transformed path. Otherwise the usual 16-byte vertices load
// into the core's buffer (lit, texture-generated and fogged as the geometry mode says), the RDP list
// runs, and each 4-byte triangle (three buffer slots, a byte unused) is drawn.
static void turboObject(struct N64* n, struct Hle* h, uint32_t state, uint32_t verts, uint32_t tris) {
	uint32_t s = hleAddress(h, state);
	// Unclear in the spec: when the object state's fields are read. They are read once, here; only an
	// output flush that let the RDP overwrite them mid-object could tell the difference.
	uint32_t render = hleRd32(n, s), texture = hleRd32(n, s + 4);
	uint32_t vertexCount = rdByte(n, s + 8), first = rdByte(n, s + 9), count = rdByte(n, s + 10), flag = rdByte(n, s + 11);
	h->texTile = (int) (texture & 7);
	h->texLevel = 0;
	h->texOn = (render & 2) != 0;
	h->texScaleS = h->texScaleT = 1;
	objectModes(n, h, s, render, flag == 1);
	if (flag == 2 && verts && tris) {
		turboPreTransformed(n, h, s, verts, tris, vertexCount, count);
		return;
	}
	if (verts) {
		hleLoadVertices(n, h, verts, (int) first, (int) vertexCount);
	}
	rdpList(n, h, hleRd32(n, s + 12));
	if (tris) {
		// The slots aren't checked here: hleDrawTriangle passes over those past its buffer.
		uint32_t t = hleAddress(h, tris);
		for (uint32_t i = 0; i < count; ++i, t += 4) {
			hleDrawTriangle(n, h, (int) rdByte(n, t), (int) rdByte(n, t + 1), (int) rdByte(n, t + 2));
		}
	}
}

// A T3DUX object. The object state: render state, geometry byte, texture mode byte, vertex count,
// triangle count, matrix flag, RDP list, other modes, matrix. Vertices are 8 bytes (x, y, z
// halfwords) taken through mvp into t3duxVertices, vertex i coloured by colour-table entry i; never
// lit or fogged, whatever the render state says. Triangles are 8 bytes: three vertex numbers, a
// flat colour's table entry, three texture-coordinate table entries and a palette. Texturing is a
// texture mode other than 1; flat shading is a geometry byte with its low nibble clear.
static void t3duxObject(struct N64* n, struct Hle* h, uint32_t state, uint32_t verts, uint32_t tris, uint32_t colors) {
	// The colour table's word is resolved even when it is 0 (segment 0's base).
	uint32_t s = hleAddress(h, state), c = hleAddress(h, colors);
	// Unclear in the spec: when the object state's fields are read. They are read once, here; only an
	// output flush that let the RDP overwrite them mid-object could tell the difference.
	uint32_t render = hleRd32(n, s), geometry = rdByte(n, s + 4), mode = rdByte(n, s + 5);
	uint32_t vertexCount = rdByte(n, s + 6), count = rdByte(n, s + 8), matrixFlag = rdByte(n, s + 9);
	bool texturing = mode != 1, flat = !(geometry & 0xF);
	h->texTile = 0;
	h->texLevel = 0;
	h->texOn = texturing;
	h->texScaleS = h->texScaleT = 1;
	objectModes(n, h, s, render, matrixFlag & 1);
	if (verts) {
		// Without vertices, t3duxVertices keeps what an earlier object or task left there.
		uint32_t v = hleAddress(h, verts);
		const float* m = h->mvp;
		for (uint32_t i = 0; i < vertexCount; ++i) {
			uint32_t a = v + 8 * i, ca = c + 4 * i;
			float x = hleRd16(n, a), y = hleRd16(n, a + 2), z = hleRd16(n, a + 4);
			struct Vertex* out = &h->t3duxVertices[i];
			out->x = x * m[0] + y * m[4] + z * m[8] + m[12];
			out->y = x * m[1] + y * m[5] + z * m[9] + m[13];
			out->z = x * m[2] + y * m[6] + z * m[10] + m[14];
			out->w = x * m[3] + y * m[7] + z * m[11] + m[15];
			out->r = unit255(rdByte(n, ca));
			out->g = unit255(rdByte(n, ca + 1));
			out->b = unit255(rdByte(n, ca + 2));
			out->a = unit255(rdByte(n, ca + 3));
			out->s = out->t = 0;
		}
	}
	rdpList(n, h, hleRd32(n, s + 12));
	if (!tris) {
		return;
	}
	// The stored Set Tile loses its palette for good; keep is the second word last sent, so a
	// triangle's palette re-sends the Set Tile only when the whole word changes.
	uint32_t keep = h->t3duxTile[1];
	h->t3duxTile[1] &= ~(uint32_t) 0xF00000;
	uint32_t t = hleAddress(h, tris);
	for (uint32_t i = 0; i < count; ++i, t += 8) {
		uint32_t index[3] = { rdByte(n, t), rdByte(n, t + 1), rdByte(n, t + 2) };
		uint32_t flatEntry = rdByte(n, t + 3), palette = rdByte(n, t + 7);
		if (texturing && palette) {
			// A palette above 15 sets bits 24-27 too.
			uint32_t candidate = h->t3duxTile[1] | palette << 20;
			if (candidate != keep) {
				keep = candidate;
				hleEmit(n, h, (uint64_t) h->t3duxTile[0] << 32 | candidate);
			}
		}
		if (index[0] >= vertexCount || index[1] >= vertexCount || index[2] >= vertexCount) {
			continue;
		}
		for (uint32_t j = 0; j < 3; ++j) {
			struct Vertex* out = &h->v[j];
			*out = h->t3duxVertices[index[j]];
			if (texturing) {
				uint32_t w = hleRd32(n, c + 4 * rdByte(n, t + 4 + j));
				out->s = (float) (int16_t) (w >> 16) / 32.0f;
				out->t = (float) (int16_t) (w & 0xFFFF) / 32.0f;
			}
			if (flat) {
				uint32_t fa = c + 4 * flatEntry;
				out->r = unit255(rdByte(n, fa));
				out->g = unit255(rdByte(n, fa + 1));
				out->b = unit255(rdByte(n, fa + 2));
				out->a = unit255(rdByte(n, fa + 3));
			}
		}
		hleDrawTriangle(n, h, 0, 1, 2);
	}
}

// A Turbo3D or T3DUX task. Nothing to set up beyond the core's reset. The list is the physical
// address in the task's word at 0x30 (never resolved), its entries 16 bytes (Turbo3D: global state,
// object state, vertices, triangles) or 24 (T3DUX: those, the colour table and an unused store
// address). An entry with no object state ends the task. dry: nothing differs (h->dry is the core's).
void hleTurbo3dTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry) {
	bool ux = h->family == FAMILY_T3DUX;
	uint32_t entry = be32(task + 0x30) & 0xFFFFFF, size = ux ? 24 : 16;
	for (int i = 0; i < ENTRIES_MAX; ++i, entry += size) {
		uint32_t global = hleRd32(n, entry), state = hleRd32(n, entry + 4);
		uint32_t verts = hleRd32(n, entry + 8), tris = hleRd32(n, entry + 12);
		if (!state) {
			return;
		}
		if (global) {
			globalState(n, h, global);
		}
		if (ux) {
			t3duxObject(n, h, state, verts, tris, hleRd32(n, entry + 16));
		} else {
			turboObject(n, h, state, verts, tris);
		}
	}
}
