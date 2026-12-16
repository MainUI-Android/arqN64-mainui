/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
// High-level graphics inside: what src/hle.c (the core) and the microcode modules in src/hle/ share.
// The core runs the Fast3D family (Fast3D, F3DEX, F3DEX2), S2DEX, S2DEX2 and gb64's picture
// processor, and owns the task, its output to the RDP, the vertex buffer, matrices, lights, clipping
// and triangles. The modules run the other microcodes, wholly (hleZsortTask...) or as changes to the
// commands of a display list the core runs (hleCommand). docs/notes/hle-microcodes.md describes
// what each module's microcodes do.
#ifndef HLE_HLE_H
#define HLE_HLE_H

#include "../n64.h"
#include "../rdp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Microcode families (struct Hle's family; the numbers are kept in save states). F3DIDX: Fast3D with
// 12-byte vertices whose colours come from a table. ZSORTB: the second ZSort-like microcode (its own
// lists, waits on the CPU's signals). F5A and F5B: Factor 5's first and second microcodes.
enum {
	FAMILY_NONE, FAMILY_F3D, FAMILY_F3DEX, FAMILY_F3DEX2, FAMILY_F3DIDX, FAMILY_S2DEX, FAMILY_S2DEX2, FAMILY_ZSORT,
	FAMILY_TURBO3D, FAMILY_T3DUX, FAMILY_ZSORTB, FAMILY_F5A, FAMILY_F5B, FAMILY_GBPPU
};

// Geometry mode bits, kept in F3DEX2's layout (hleSetGeometry converts Fast3D's and F3DEX's).
enum {
	GEOM_ZBUFFER = 0x1, GEOM_SHADE = 0x4, GEOM_CULL_FRONT = 0x200, GEOM_CULL_BACK = 0x400,
	GEOM_FOG = 0x10000, GEOM_LIGHTING = 0x20000, GEOM_TEXTURE_GEN = 0x40000,
	GEOM_TEXTURE_GEN_LINEAR = 0x80000, GEOM_SHADING_SMOOTH = 0x200000, GEOM_POINT_LIGHTING = 0x400000,
};

// SP_STATUS's signal bits.
enum { SIG0 = 0x80, SIG1 = 0x100, SIG2 = 0x200, SIG3 = 0x400, SIG4 = 0x800 };

// The vertex buffer's size, the modelview stack's depth, the lights (the ambient one is lights' slot,
// after the last), the output list's words, and the display list call stack's depth.
enum { VERTICES = 64, MATRICES = 32, LIGHTS = 12, LIST_MAX = 1 << 16, DL_DEPTH = 18 };

// A vertex in clip space (x, y, z, w after the combined matrix), colour 0-1, texture coordinates in
// texels (after G_TEXTURE's scale).
struct Vertex {
	float x, y, z, w;
	float r, g, b, a;
	float s, t;
};

// A vertex on screen: pixels, depth 0-1, 1/w, colour 0-1 and texels.
struct ScreenVertex {
	float x, y, z, invW;
	float r, g, b, a;
	float s, t;
};

// The state of high-level graphics, from task to task. Everything before squeeze is saved in save
// states byte for byte, so its layout stays as it is (old states load); a pointer saved there means
// nothing after a load. The fields named for a module are its own: its docs say what lasts from task
// to task; what doesn't is scratch it may use as it likes.
struct Hle {
	// Unused, kept for the save states' layout.
	uint32_t doneList;
	// The task's output buffer (FIFO microcodes), when it has one in RDRAM.
	uint32_t fifoStart, fifoEnd;
	int family;
	uint32_t segments[16];
	float modelview[MATRICES][16];
	int depth;
	float projection[16], mvp[16];
	struct Vertex v[VERTICES];
	// The viewport: x and y in pixels, z in the depth's units.
	float vscale[3], vtrans[3];
	// How many lights there are (directional ones; the ambient colour is in slot lights).
	int lights;
	// ZSort's and ZSortB's (zsort.c): a 4 KB DMEM image, the DMEM their commands work on (that image, or
	// for ZSortB not dry the SP's own DMEM), two scales and two offsets, and three words.
	uint8_t zsDmem[0x1000];
	uint8_t* zsMem;
	float zsScale[2], zsTrans[2];
	uint32_t zsRdp[3];
	// The lights' colours (0-1) and directions (normalized, in the lights' own space), and the two
	// lookat directions (normalized).
	float lightColor[LIGHTS + 1][3], lightDir[LIGHTS + 1][3], lookat[2][3];
	uint32_t geometry;
	// F3DIDX's (variants.c): the address of its colour table.
	uint32_t idxColors;
	// From the microcode's name (variants.c): the line microcodes, F3DTEX/A.
	bool lines, texa;
	// F3DAM's (variants.c): a flag and three words.
	bool am;
	uint32_t amScale[3];
	// The NoN microcodes don't clip at the near plane: what lies in front of it is drawn, its depth
	// held at the near end.
	bool noNear;
	// F3DZEX's flag (variants.c, for hleBranchZ).
	bool branchW;
	// S2DEX: the 2D matrix (A to D, the offset in pixels, the base scales).
	float objA, objB, objC, objD, objX, objY, objBaseX, objBaseY;
	// Triangles drawn for an S2DEX object: hleTriangle sends 1/w whole (0x7FFF at the largest), not
	// halved, and the texture coordinates as they are.
	bool objTriangles;
	// T3DUX's (turbo3d.c): 256 vertices, and two words.
	struct Vertex t3duxVertices[256];
	uint32_t t3duxTile[2];
	// ZSortB's (zsort.c).
	uint32_t zsbPc[2];
	int zsbList;
	bool zsbEnded[2], zsbSignal, zsbDone, zsbInit;
	uint32_t zsbMask[2];
	float zsbInvw;
	uint8_t zsbFog[256];
	int16_t zsbTable[8][8];
	// F5A's (f5a.c).
	uint32_t f5Jump[DL_DEPTH + 2], f5Colors, f5TexScale[2], f5Viewport, f5Persp;
	// F5B's (f5b.c), with f5bWalk8 further on.
	uint8_t f5bDmem[0x1000];
	float f5bGenMtx[16];
	int32_t f5bStMtx[16];
	uint16_t f5bWalkA;
	int16_t f5bWalk16[3];
	// gb64's Game Boy picture processor (the core), one line at a time as the CPU signals: its task (the
	// task data's address, and the data), the sprites of the next line, the tile cache and each tile's
	// offset, the attribute cache, the tilemap and window rows, the line (with room either side), the
	// lines begun, the window's line, and where the caches stand.
	uint32_t gbData;
	uint8_t gbTask[24], gbSprites[160], gbTiles[32][16], gbAttrs[24], gbMap[64], gbWindow[64], gbLine[8 + 160 + 16];
	uint16_t gbTileIds[32];
	uint32_t gbLines, gbWindowY;
	int gbTile, gbAttr, gbState;
	uint64_t gbReadyAt;
	uint8_t f5bWalk8[3];
	// S2DEX: the object render mode, the state words texture loads and G_SELECT_DL test, and
	// G_RDPHALF_0's half of a selection.
	uint32_t objMode, objStatus[4], half0w0, half0w1;
	// F3DFLX's flag (variants.c): with texture generation on, hleFlxAlpha gives each vertex's alpha and
	// its texture coordinates stay its own.
	bool flx;
	// The early Fast3D's flag (variants.c).
	bool early;
	// F3DEXBG's (variants.c): flags, an address, sixteen floats, a position and a falloff a light.
	bool bg, bgAdvanced;
	uint32_t bgNormals;
	float bgCoordMod[16], bgLightPos[LIGHTS + 1][3], bgLightFalloff[LIGHTS + 1];
	// The DMA microcodes' (variants.c): flags, a vertex count, and six words.
	bool rare, rareMul, rareBillboard;
	int rareVertex;
	uint32_t rareMtxOffset, rareVtxOffset, rareTexTable, rareTexShift, rareTexCount, rareImage[2];
	// F3DFLX's (variants.c), and the G_DMA_IO address (F3DEX2's 0xD6, its second word segmented).
	float flxDir[3];
	uint32_t dmaIo;
	// G_TEXTURE's scales (texels a unit of the vertices' coordinates), tile, level, and on.
	float texScaleS, texScaleT;
	int texTile, texLevel;
	bool texOn;
	// Fog: alpha = clamp(z/w * fogMul + fogOffset, 0, 255).
	float fogMul, fogOffset;
	// G_MW_CLIP's ratio for +x: x clips at that many times w (the other planes: clipRatios).
	float clipRatio;
	// The RDP's other modes as the list set them (high word without its command byte, and low word).
	uint32_t modeH, modeL;
	// G_RDPHALF_1's word (F3DEX's 0xB4, F3DEX2's 0xE1): branches and G_LOAD_UCODE take it.
	uint32_t half1;
	// Fast3D's Sprite2D: the sprite its base command named; the scale-flip and draw commands that
	// follow it.
	uint32_t sprite;
	bool spriteMode, spriteFlipS, spriteFlipT;
	float spriteScaleX, spriteScaleY;
	// The display list's call stack, and where it branches to itself (a list the CPU is still
	// writing: the task waits there until that command changes).
	uint32_t stack[DL_DEPTH];
	int sp;
	bool waiting;
	uint32_t waitPc;
	// Microcodes (by a hash of their first code) whose lists broke a family's rules: theirs run on
	// the RSP.
	uint32_t ucode, rejected[8];
	int rejectedCount;
	bool rejectedNow;
	// Fast3D triangles this task with vertex numbers that aren't multiples of 10.
	int oddTriangles;
	// Why the list was left to the RSP (for the frontend).
	char why[48];
	// Counting the commands instead of drawing them (N64HLECHECK).
	bool dry;
	// The color image is 8-bit: the GL renderer leaves those triangles to the RDP (no corners).
	bool image8;
	// The output buffer full while the RDP is frozen and hasn't taken the last fill: the microcode
	// waits for it, the rest of the list kept until it has.
	bool stalled;
	uint64_t list[LIST_MAX];
	size_t count;
	// The task's time: the RSP's work in CPU cycles where the microcode's costs are known, otherwise the
	// list's length as the RDP's commands fill it; and the words left of the command the list ends in.
	size_t timeCount, left;
	// Not in save states (hleStateSize), so older ones still load: Widescreen (N64_WIDESCREEN), the
	// picture shown wider than 4:3, so x on screen times squeeze (3/4 for 16:9) about each viewport's
	// middle, and small texture rectangles about the color image's (imageWidth); rectHalf: a squeezed
	// rectangle's second word (its steps) comes next.
	float squeeze;
	// G_MW_CLIP's ratios for -x, -y and +y, each its own plane's. Set again by each task, as clipRatio is,
	// from the microcode's data.
	float clipRatios[3];
	uint32_t imageWidth;
	bool rectHalf, rectFlip;
	// A graphics task drawn here that yielded: its time left, for when the scheduler starts it again.
	bool yielding;
	uint64_t yieldLeft;
	// The display list of the last graphics task the RSP ran: a yielded copy of it goes back to the RSP.
	uint32_t rspList;
	// The share of the last drawn task's triangles sent to the RDP, for the time of a skipped frame's.
	float sentShare;
	int taskTriangles, taskSent;
};

// ---- Reading RDRAM: big-endian, the address wrapped to RDRAM and aligned down to the access.

static inline uint32_t hleRd32(struct N64* n, uint32_t a) {
	return be32(&n->rdram[a & (RDRAM_SIZE - 4)]);
}

static inline int16_t hleRd16(struct N64* n, uint32_t a) {
	a &= RDRAM_SIZE - 2;
	return (int16_t) (n->rdram[a] << 8 | n->rdram[a + 1]);
}

static inline int8_t hleRd8(struct N64* n, uint32_t a) {
	return (int8_t) n->rdram[a & (RDRAM_SIZE - 1)];
}

// A segmented address (segment number in bits 24-27, offset in bits 0-23) to a physical one: the
// segment's base plus the offset, 24 bits.
static inline uint32_t hleAddress(struct Hle* h, uint32_t a) {
	return (h->segments[(a >> 24) & 15] + (a & 0xFFFFFF)) & 0xFFFFFF;
}

// ---- The task's output: RDP commands, sent when the list is full and when the task ends.

// The words of the RDP command a list word starts.
static inline size_t hleCommandWords(uint64_t w) {
	int op = (w >> 56) & 0x3F;
	return op >= 0x08 && op <= 0x0F ? 4 + (op & 4 ? 8 : 0) + (op & 2 ? 8 : 0) + (op & 1 ? 2 : 0) :
	       op == 0x24 || op == 0x25 ? 2 : 1;
}

// The task's time: the RSP's cycles for each vertex, triangle, triangle sent on to the RDP (on top of
// the triangle's) and display list command (the RDP's commands passed on, matrices, other commands).
// Only the Fast3D family and F3DIDX have costs; for the others hleCharge does nothing and the task's
// time comes from its output's length.
enum { COST_VERTEX, COST_TRIANGLE, COST_SENT, COST_RDP, COST_MATRIX, COST_COMMAND };

static inline bool hleCosted(struct N64* n, struct Hle* h) {
	return !n->hleShortTasks && (h->family == FAMILY_F3D || h->family == FAMILY_F3DEX || h->family == FAMILY_F3DEX2 || h->family == FAMILY_F3DIDX);
}

static inline int hleCostOf(const struct Hle* h, int kind) {
	static const int costs[][6] = {
		[FAMILY_F3D] = { 89, 240, 686, 110, 205, 197 }, [FAMILY_F3DEX] = { 63, 197, 621, 181, 394, 189 },
		[FAMILY_F3DEX2] = { 118, 155, 159, 58, 528, 77 }, [FAMILY_F3DIDX] = { 196, 0, 1220, 207, 0, 0 },
	};
	return costs[h->family][kind];
}

static inline void hleCharge(struct N64* n, struct Hle* h, int kind, int count) {
	if (hleCosted(n, h)) {
		h->timeCount += (size_t) (count * hleCostOf(h, kind));
	}
}

// Sends the output list now (whole commands; one the list ends inside waits for the next flush). With a
// FIFO microcode's buffer and canStall, a frozen RDP makes the task wait (h->stalled). Dry, it only
// counts the commands. hleEmit flushes a full list itself, and the core flushes at the task's end.
void hleFlush(struct N64* n, struct Hle* h, bool canStall);

// Widescreen (squeeze below 1): an output word as hleEmit adds it (h->left: the words of its command
// still to come, 0 when the word starts one), changed or not. The color image's width is in imageWidth.
uint64_t hleWidenRect(struct Hle* h, uint64_t w);

// One 64-bit word of RDP commands onto the task's output (a command's words in order: its first word
// starts it, hleCommandWords says how many follow). A skipped frame's rectangles and triangles are
// left out whole; the color image's width is noted; widescreen goes through hleWidenRect.
static inline void hleEmit(struct N64* n, struct Hle* h, uint64_t w) {
	if (!h->left) {
		int op = (w >> 56) & 0x3F;
		n->skip.dropping = n->skip.hleSkipping && ((op >= 0x08 && op <= 0x0F) || op == 0x24 || op == 0x25 || op == 0x36);
	}
	if (n->skip.dropping) {
		if (!h->left) {
			h->left = hleCommandWords(w);
		}
		--h->left;
		return;
	}
	if (h->count == LIST_MAX) {
		hleFlush(n, h, false);
	}
	if (!h->left && ((w >> 56) & 0x3F) == 0x3F) {
		h->imageWidth = (uint32_t) ((w >> 32) & 0x3FF) + 1;
	}
	if (h->squeeze < 1) {
		w = hleWidenRect(h, w);
	}
	h->list[h->count++] = w;
	if (!h->left) {
		// A full list keeps the words of the command it ends in.
		h->left = hleCommandWords(w);
		if (!hleCosted(n, h)) {
			h->timeCount = h->timeCount + h->left > LIST_MAX ? h->left : h->timeCount + h->left;
		}
	}
	--h->left;
}

// ---- Matrices: 4x4, row-major, row vectors (v' = v M), single precision.

// out = a b: element (i, j) is a(i,0) b(0,j) + a(i,1) b(1,j) + a(i,2) b(2,j) + a(i,3) b(3,j), added
// left to right. out may be a or b.
void hleMultiply(float* out, const float* a, const float* b);
// An s15.16 matrix at physical address a: sixteen signed integer halfwords, then sixteen unsigned
// fraction halfwords, element i being (integer i << 16 | fraction i) as a signed 32-bit number / 65536.
void hleReadMatrix(struct N64* n, uint32_t a, float* m);
// mvp = modelview[depth] projection.
void hleUpdateMvp(struct Hle* h);
// The matrix at segmented address a: the projection (loaded, or multiplied on the left: m projection),
// or the modelview (pushed first when push and depth < MATRICES - 1; loaded, or m modelview); then mvp.
void hleMatrix(struct N64* n, struct Hle* h, uint32_t a, bool projection, bool load, bool push);
// Pops count modelview matrices (to depth 0 at the most), then mvp.
void hlePopMatrix(struct Hle* h, int count);

// A 3-vector divided by its length (sqrtf of x x + y y + z z, added left to right) when that is above 0.
static inline void hleNormalize(float* v) {
	float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (l > 0) {
		v[0] /= l, v[1] /= l, v[2] /= l;
	}
}

// A vertex's fog alpha: (z / w, or 0 when w is 0) fogMul + fogOffset, clamped to 0-255, / 255.
static inline float hleFogAlpha(const struct Hle* h, const struct Vertex* v) {
	float f = (v->w != 0 ? v->z / v->w : 0) * h->fogMul + h->fogOffset;
	return (f < 0 ? 0 : f > 255 ? 255 : f) / 255.0f;
}

// ---- Vertices

// count 16-byte vertices (x, y, z, flag halfwords; s, t s10.5; colour or normal and alpha) from
// segmented address a into the buffer from slot first: charged, transformed, lit or coloured, texture
// coordinates generated or scaled, fogged. A negative first skips that many; slots past the buffer's end
// are dropped.
void hleLoadVertices(struct N64* n, struct Hle* h, uint32_t a, int first, int count);

// The pieces of hleLoadVertices, for loaders of other vertex layouts. Each vertex: hleVertexPosition,
// then s and t from its own fields (as floats), then hleVertexColour, then hleVertexFinish.
//
// hleLightDirs: with lighting or texture generation on, each light's direction (0 to lights - 1) and
// the two lookats' (lights, lights + 1) taken into model space: d'(k) = m(k,0) d(0) + m(k,1) d(1) +
// m(k,2) d(2) for k = 0-2, m the current modelview, added left to right, then hleNormalize. dirs needs
// LIGHTS + 2 rows.
void hleLightDirs(const struct Hle* h, float dirs[][3]);
// The position: x, y and z, the signed halfwords at physical a, a + 2 and a + 4, through mvp: x' =
// ((x mvp(0,0) + y mvp(1,0)) + z mvp(2,0)) + mvp(3,0), and the same for y, z and w with columns 1-3.
void hleVertexPosition(struct N64* n, const struct Hle* h, uint32_t a, struct Vertex* v);
// The colour from the four bytes at physical ca (red, green, blue, alpha; or with lighting or texture
// generation a normal's three signed bytes, normalized, and alpha): alpha is byte 3 / 255 always.
// Lighting: the ambient colour plus each light's colour times the normal's dot product with its
// direction (from dirs) where that is above 0, each channel clamped to 1. Without lighting the bytes
// / 255. Texture generation, with lighting on too, replaces *s and *t with hleTexGen's, from the normal's
// dot products with the two lookats (dirs' rows lights and lights + 1); F3DFLX's sets alpha with
// hleFlxAlpha instead, lighting or not.
void hleVertexColour(struct N64* n, const struct Hle* h, struct Vertex* v, uint32_t ca, float dirs[][3], float* s, float* t);
// The texture coordinates: s and t (s10.5 from the vertex, or texels when generated: texture generation
// and lighting both on, not F3DFLX) times G_TEXTURE's scales (and 1/32 unless generated); then fog's
// alpha with fog on.
void hleVertexFinish(const struct Hle* h, struct Vertex* v, float s, float t);
// c / 255.0f, correctly rounded, for each byte c.
extern const float hleUnit255[256];

// G_MW_MATRIX: a word into the combined matrix as the microcode keeps it (16 s15.16 elements, their
// integer halves then their fractions): two elements' integer or fraction halves.
void hleInsertMatrix(struct Hle* h, int where, uint32_t value);
// G_MODIFYVTX: a loaded vertex's colour (where 0x10), texture coordinates (0x14, s10.5, already
// scaled), x and y on screen (0x18, s13.2) or depth (0x1C, 16.16 in the viewport's range), the last two
// kept by moving the vertex in clip space at its own w.
void hleModifyVertex(struct Hle* h, int index, int where, uint32_t value);

// ---- Triangles

// One RDP triangle from three screen vertices: its kind from the geometry mode (shade, depth) and
// texOn (texture, with texTile and texLevel); edges, then the shade, texture and depth coefficients.
// flat (NULL for none): the shade's colour from it (its alpha too, unless fog is on). 1/w is scaled
// so the largest corner's is a half (objTriangles: whole), S and T sent times it. Charges one
// COST_SENT. Beside it the GL renderer gets the corners.
void hleTriangle(struct N64* n, struct Hle* h, const struct ScreenVertex* a, const struct ScreenVertex* b, const struct ScreenVertex* c, const struct ScreenVertex* flat);
// A vertex in clip space on screen: x and y in pixels, floored to quarter pixels (x squeezed for
// widescreen), depth 0-1, 1/w, colour and texels as they are.
struct ScreenVertex hleProject(struct Hle* h, const struct Vertex* v);
// Each of the ten values a + (b - a) t.
struct Vertex hleLerp(const struct Vertex* a, const struct Vertex* b, float t);
// The triangle of buffer vertices i0, i1, i2: charged; left out on a skipped frame or for a vertex
// past the buffer; rejected when all three are outside the same side of the view; clipped against the
// near plane (not for NoN) and the clip ratio's guard band; projected; culled by its facing on screen
// (Fast3D and F3DEX cull nothing with both bits set) or a zero area; sent as a fan of hleTriangle, flat
// shading taking i0's colour.
void hleDrawTriangle(struct N64* n, struct Hle* h, int i0, int i1, int i2);

// ---- State and RDP commands

// The geometry mode: clear's bits cleared, then set's set. f3dex2 false: both in Fast3D's and F3DEX's
// layout (z-buffer 0x1, shade 0x4, cull front 0x1000, cull back 0x2000, fog to texture generation
// linear 0x10000-0x80000, smooth shading 0x200), converted.
void hleSetGeometry(struct Hle* h, uint32_t clear, uint32_t set, bool f3dex2);
// A light at physical a into slot index (up to LIGHTS; a higher index does nothing): colour bytes
// 0-2 / 255, direction the signed bytes 8-10, normalized.
void hleReadLight(struct N64* n, struct Hle* h, uint32_t a, int index);
// A lookat at physical a (its direction, the signed bytes 8-10, normalized) into slot index (0 or 1).
void hleReadLookat(struct N64* n, struct Hle* h, uint32_t a, int index);
// G_MW_LIGHTCOL: light index's colour (rgb's top three bytes / 255).
void hleSetLightColor(struct Hle* h, int index, uint32_t rgb);
// The viewport at physical a: scale halfwords at 0, 2, 4, translation at 8, 10, 12 (x and y / 4).
void hleViewport(struct N64* n, struct Hle* h, uint32_t a);
// The RDP's other modes: modeH (high) or modeL has mask's bits cleared and bits put in as they are,
// then a set-other-modes command (0xEF) with both is sent.
void hleOtherModeMask(struct N64* n, struct Hle* h, bool high, uint32_t mask, uint32_t bits);
// The same with the mask len bits at shift.
void hleOtherMode(struct N64* n, struct Hle* h, bool high, int shift, int len, uint32_t bits);
// An RDP command at list address pc (words w0, w1) passed on; returns the next command's address. A
// texture rectangle (0xE4, 0xE5) takes its second word from the next two commands when they are RDP
// halves (0xB2, 0xB3, 0xB4, 0xE1, 0xF1), or the next command's words as they are. Image commands
// (0xFD-0xFF) have their segmented address resolved; with h->rare set hleRdpHook sees each command
// then. Set-other-modes is noted in modeH and modeL.
uint32_t hleRdpCommand(struct N64* n, struct Hle* h, uint32_t pc, uint32_t w0, uint32_t w1);
// G_CULLDL: *end set when every buffer vertex from first to last is outside the same side of the view.
void hleCullOrEnd(struct Hle* h, int first, int last, bool* end);
// The task's microcode left to the RSP, this task (from the start) and later ones. Set h->why first.
void hleReject(struct Hle* h);

// ---- What the core asks of the modules

// A microcode's family from the name in its ID string ("RSP Gfx ucode NAME ...": name points at NAME,
// the rest of the text following), FAMILY_NONE when the modules don't know the name; the core's own
// names come after. hleNamedFlags: the modules' own flag bits for a name, kept with the microcode and
// given to hleUseFlags for each of its tasks and at each G_LOAD_UCODE that loads it.
int hleNamedFamily(const char* name);
uint32_t hleNamedFlags(const char* name);
void hleUseFlags(struct Hle* h, uint32_t flags);
// The family the modules give a microcode by hash (FNV-1a, 32 bits, over the first 1 KB of its code),
// given the family its name and the core's own hash rules gave (family, FAMILY_NONE for none).
int hleHashedFamily(uint32_t hash, int family);
// A graphics task of any family but gb64's starts (dry ones too): called after h->ucode and h->family are set and
// hleUseFlags has run, before the core's reset below. hash: as above; family: what the name and the
// core's own hash rules gave, before hleHashedFamily.
void hleTaskStart(struct N64* n, struct Hle* h, uint32_t hash, int family);
// The families the modules run wholly, each task from its task block (OSTask, 64 bytes, big-endian,
// from DMEM 0xFC0): zsort.c FAMILY_ZSORT's and FAMILY_ZSORTB's, turbo3d.c FAMILY_TURBO3D's and
// FAMILY_T3DUX's, f5a.c FAMILY_F5A's, f5b.c FAMILY_F5B's. Before one the core has reset: segments 0;
// the S2DEX state words 0; clipRatio and clipRatios as the microcode's data has them (2 for most); the
// modelview depth 0, modelview and projection identity, mvp; geometry 0; texOn false, texScaleS and
// texScaleT 1; lights 1; the lookats (1, 0, 0) and (0, 1, 0); modeH 0x080CFF and modeL 0; spriteMode
// false; the output empty; fifoStart and fifoEnd from the task's output buffer (0 when it has none);
// sp 0; rejectedNow false; oddTriangles 0; why empty; the S2DEX 2D matrix identity; dry. After it:
// with rejectedNow set the task goes to the RSP (its output dropped); otherwise the output is sent and
// the task ends, or waits while h->waiting is set. A waiting FAMILY_ZSORTB task waits for the CPU's
// signal: the core continues it (hleZsortResume) at the CPU's next write of SP_STATUS's signals, or
// after 2^20 cycles.
void hleZsortTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry);
void hleZsortResume(struct N64* n, struct Hle* h);
void hleTurbo3dTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry);
void hleF5aTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry);
void hleF5bTask(struct N64* n, struct Hle* h, const uint8_t* task, bool dry);

// Texture generation (G_TEXTURE_GEN; G_TEXTURE_GEN_LINEAR in h->geometry): a vertex's s and t in texels
// from its normal's dot products with the first lookat (gx) and the second (gy). The core then scales
// them by G_TEXTURE's scales.
void hleTexGen(const struct Hle* h, float gx, float gy, float* s, float* t);
// F3DFLX (h->flx) with texture generation on: a vertex's alpha (0-1) from its normal e (in model space,
// normalized).
float hleFlxAlpha(struct N64* n, const struct Hle* h, const float* e);
// F3DEX2's G_BRANCH_Z (0x04): whether the list branches (to G_RDPHALF_1's address), for buffer vertex
// index (bits 1-11 of the first word modulo VERTICES) and the second word.
bool hleBranchZ(const struct Hle* h, int index, uint32_t limit);

// One display list command, for hleCommand: its address and words; where the list goes next (pc + 8
// unless changed); end: return from this list (to the command after the call, or the task's end at the
// top); stop: the task stops now (after hleReject); counted, countedReturn: so many commands from
// another address, then back to countedReturn (counted < 0: none running; set counted, countedReturn and
// next together, and only when none is running).
struct HleCommand {
	uint32_t pc, w0, w1, next, countedReturn;
	int counted;
	bool end, stop;
};
// Whether the microcode's display list commands go to hleCommand (asked at the task's start and after
// each G_LOAD_UCODE).
bool hleHooksCommands(const struct Hle* h);
// A command of a display list the core runs (Fast3D, F3DEX, F3DEX2 and F3DIDX families), before the
// core's own handling: true when handled. The core charges each command first (COST_RDP for opcodes
// 0xE4 and up, COST_MATRIX for the matrix command, COST_COMMAND otherwise; F3DEX2's 0x05-0x07, F3DEX's
// 0xB1 and 0xB5 and the others' 0xBF nothing) and passes RDP commands on itself (opcode 0xE4 and up,
// but F3DEX2's 0xF1): those never reach the hook.
bool hleCommand(struct N64* n, struct Hle* h, struct HleCommand* c);
// An RDP command a list passes on (hleRdpCommand), with h->rare set: may change its words, or send
// commands before it.
void hleRdpHook(struct N64* n, struct Hle* h, uint32_t* w0, uint32_t* w1);
// An S2DEX object drawn through the full 2D matrix where that rotates or mirrors (objB or objC not 0,
// or objA or objD not above 0): at (objX, objY) pixels before the matrix, width x height texels, dsdx and
// dtdy texels a pixel; its tile's stride, TMEM address, format, size and palette, and its flags (0x01:
// mirrored in S, 0x10: in T). False when it can't be drawn (the task then goes to the RSP).
bool hleObjRotated(struct N64* n, struct Hle* h, float objX, float objY, int width, int height, float dsdx, float dtdy, int stride, int tmem,
                   int format, int size, int pal, int flags);

#endif
