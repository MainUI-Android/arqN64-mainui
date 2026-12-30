/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#pragma once

#include <stddef.h>
#include "n64.h"

// The RDP's state (rdp.c), shared with the GL renderer (glr.c).

struct Tile {
	int format, size, line, tmem, palette;
	int cmS, cmT, maskS, maskT, shiftS, shiftT;
	int sl, tl, sh, th;
};

struct Color {
	int r, g, b, a;
};

struct Pixel {
	struct Color shade, tex0, tex1, combined;
	int z;
	int lodFrac;
	// Samples of the pixel's 8 the primitive covers, and whether the first is one of them.
	int cvg;
	bool cvbit;
	// Where it is (the combiner's noise).
	int x, y;
};

// A combiner input for one cycle: three channel values, or with step 0 one value for all three.
struct Input {
	const int* v;
	int step;
};

// One combiner cycle's inputs, (a - b) * m + d for color and alpha, and whether it uses noise.
struct Stage {
	struct Input a, b, m, d;
	const int* alpha[4];
	bool noise;
	// Every input is 0-255 (or 1.0 outside the multiplier), so the 9-bit sign rules change nothing.
	bool raw;
	// An input is the combined value, which in the first cycle is the previous pixel's.
	bool readsCombined;
};

struct RDP {
	uint8_t tmem[0x1000];
	// While set, loads keep each TMEM byte's RDRAM address here (the GPU RDP's loads of what it drew).
	uint32_t* tmemSource;
	struct Tile tile[8];
	uint32_t colorAddr, colorWidth;
	int colorSize, colorFormat;
	uint32_t zAddr;
	uint32_t texAddr, texWidth;
	int texSize, texFormat;
	int scissorX0, scissorY0, scissorX1, scissorY1;
	uint64_t otherModes, combine;
	uint32_t fillColor;
	struct Color fog, blend, prim, env;
	int primLod, primZ, primDz;
	// The last triangle's depth slope (dzpix), and the blender's shifts for memory alpha from the
	// depth test.
	int dzpix, blShiftA, blShiftB;
	int minLevel, maxLevel;
	// The combiner's last output: what "combined" reads in one-cycle mode and in the first cycle.
	struct Color lastCombined;
	int k4, k5;
	// The texture convert unit's YUV factors as it uses them (2K + 1).
	int k0, k1, k2, k3;
	// RDP clocks spent on the commands so far.
	uint64_t clocks;
	// The part of a clock carried to the next command; the depth-tested pixels since the last full
	// sync, and the share of them taken to pass the test.
	double clockPart, zPass;
	uint64_t zPixels;
	// The pixel being drawn, and where the combiner's inputs come from for the current combine mode.
	struct Pixel pix;
	struct Stage stage[2];
	// otherModes taken apart (setupModes): the cycle type, depth and alpha tests, and the blender's
	// P, A, M and B inputs for each cycle.
	int cycleType, zMode, cvgDest;
	bool antialias, imageRead, colorOnCvg, zCompare, zUpdate, zPrim, alphaCompare, cvgAlpha, cvgTimesAlpha, forceBlend, texConvert;
	// The dither modes for colour and alpha (other modes' rgb_dither_sel and alpha_dither_sel).
	int ditherRgb, ditherAlpha;
	uint8_t blendSel[2][4];
	// The rows this renderer draws: y % rowCount == rowIndex (rowCount 0: none).
	int rowIndex, rowCount;
	// Primitives drawn so far, and the primitive, y and x of the pixel that left lastCombined, for
	// finding the latest across renderers.
	uint64_t seq, lastPos;
	// Other threads drawing the commands, or the GPU (the main thread's state only).
	struct Renderers* renderers;
	struct Gpu* gpu;
	// Bumped by texture loads and tile changes (the GL renderer's texture lookups).
	uint32_t tmemGen;
	// Bumped by every command but a primitive (the GL renderer's state is the same while it is).
	uint32_t stateGen;

	// The rectangle still in the pipeline, and the clocks since its last (lateEnv). Last, and not in save
	// states, which keep their size.
	struct {
		uint64_t rect;
		int clock;
		bool on;
	} late;
	// Chroma keying as Set Key GB and Set Key R send it, and taken apart (setKey). A save state keeps the
	// commands in place of the combiner's pointers (rdpKeyPut).
	uint64_t keyGB;
	uint32_t keyR;
	int keyCenter[3], keyScale[3], keyWidth[3];
	// While the primitive's last cycle reads texel 1: the next pixel's texel 0, which is what that is.
	struct Color nextTexel;
	bool nextOn;
};
#define RDP_SAVED offsetof(struct RDP, late)

// The HLE's corners of a triangle for the GL renderer, beside the RDP triangle they stand for
// (found by its edge words): depth, texture and shade (bits 0-2), tile (8-10), level (12-14) and
// perspective (16); per corner x, y, z, 1/w, r, g, b, a, s, t.
struct GlrCorners {
	uint64_t edges[4];
	uint32_t flags;
	float v[3][10];
};

// The GL renderer (glr.c), for HLE: N64_RDP_GL.
struct Glr* glrCreate(struct N64*);
void glrDestroy(struct Glr*);
// Shader Precompile a few programs a frame (N64_GL_PRECOMPILE=2): the renderer made if need be, then
// the programs the game used before for up to ms milliseconds. False when none are left to make;
// else how many of them are made, of total.
bool glrPrecompile(struct N64*, double ms, int* done, int* total);
// A primitive: an RDP one, drawn from the HLE's corners when it queued them.
void glrDraw(struct N64*, struct RDP*, const uint64_t* w, int op);
// The HLE's corners for a triangle it sends next (the GL renderer made if there is none yet), the
// triangle a skipped frame leaves undrawn, and corners for triangles that won't come.
void glrQueue(struct N64*, const struct GlrCorners*);
void glrSkip(struct N64*, const uint64_t* w, int op);
void glrQueueClear(struct N64*);
// Brings what the GPU drew back to RDRAM.
void glrSync(struct N64*);
// Whether its device lost the GPU (no: no renderer).
bool glrLost(const struct Glr*);
// For tests: it does at its nth submit or wait from here on.
void glrLoseAt(struct Glr*, int n);
void glrStateLoaded(struct Glr*);
void glrStateReplaced(struct Glr*);
// The rows only the GPU has, noted before a full save state gives them to RDRAM and handed back to it after.
enum { GLR_TARGETS = 8 };
struct GlrOwned {
	struct { int from, to, loaded, marked, packFrom, packTo; } rows[GLR_TARGETS];
	uint8_t flags[RDRAM_SIZE >> 12];
	bool pending;
};
// A quick state was saved; and one loaded, its RDRAM in place.
void glrQuickSaved(struct N64*);
void glrQuickLoaded(struct N64*);
void glrOwned(struct N64*, struct GlrOwned*);
void glrOwn(struct N64*, const struct GlrOwned*);
// The same over loading one: those whose pixels it holds just as RDRAM does (hidden: its bits packed, 4 to a
// byte, as packed has RDRAM's) stay the GPU's.
void glrOwnedSame(struct N64*, struct GlrOwned*, const uint8_t* ram, const uint8_t* hidden, const uint8_t* packed);
void glrOwnLoaded(struct N64*, const struct GlrOwned*);
// Reads w by h pixels at x, y (in the RDP's resolution) from a picture glrPicture returned, at the scale
// it was drawn at, row 0 first. Used by tests.
bool glrRead(struct N64*, struct GfxTexture* picture, int x, int y, int w, int h, uint32_t* out);
// Whether the VI's framebuffer (origin) is one the GPU draws: then the picture is the GPU's,
// without bringing it back (a frontend shows that texture).
// A texture rectangle's pixels (inclusive, scissored) and the corner its coordinates start at.
void rdpRectBounds(struct RDP*, uint64_t w0, int* cx0, int* cy0, int* x0, int* y0, int* x1, int* y1);
// Whether the GPU has drawn RDRAM [addr, addr + len) and not given it back.
bool glrDrew(struct N64*, uint32_t addr, uint32_t len);
void glrLoadFrom(struct N64*, uint32_t addr, uint32_t len);
// Framebuffer Effects Fast (texture loads don't wait for the GPU's pixels).
bool glrFastEffects(struct N64*);
bool glrShows(struct N64*, uint32_t origin);
void glrSyncRange(struct N64*, uint32_t addr, uint32_t len);
// RDRAM about to be written by the CPU or a DMA: what of the depth image it covers goes into the GPU's
// depth before the next draw.
void glrWritten(struct N64*, uint32_t addr, uint32_t len);
// RDRAM about to be read or written by the CPU or a DMA: the targets that drew there give their rows
// back, alone (and a write's rows load again).
void glrTouched(struct N64*, uint32_t addr, uint32_t len, bool write);
// Called once a field. With FLE, the GPU's pixels that the CPU read are copied back to RDRAM a field
// late, without waiting. Then the field's work goes to the GPU, ending gfx's turn (its host's frame, or a
// flush).
void glrField(struct N64*);
// Returns the texture holding the VI's picture at origin where the GPU drew it (a gfx texture, row 0
// first), and sets where the picture starts in it and how many rows it has. Returns NULL when RDRAM has
// the picture.
struct GfxTexture* glrPicture(struct N64*, uint32_t origin, uint32_t stride, int size, int width, bool gamma, int* rows, int* x, int* y);
// The RDP's own drawing of a primitive, into RDRAM.
void rdpDrawSoftware(struct N64*, struct RDP*, const uint64_t* w, int op);
// Whether the combiner reads a texel in either cycle: a triangle without texture coefficients still
// samples then, at S, T and W of zero.
bool rdpTexelsUsed(const struct RDP*);
bool rdpNextTexelUsed(const struct RDP*);
// What the last pixel a primitive draws leaves for the next one's COMBINED input (lastCombined),
// for a primitive another renderer draws.
void rdpLastCombined(struct N64*, struct RDP*, const uint64_t* w, int op);
// The depth slope (dzpix) a triangle's pixels carry, and a slope's 4-bit encoding. The depth image keeps
// that encoding, and the blender's shifts for memory alpha compare against it.
int rdpTriangleDz(const uint64_t* w, int op);
int rdpDzEncode(int dz);
// Whether the combiner or the blender takes the shade.
bool rdpShadeUsed(const struct RDP* r);
// A triangle's depth and shade for working them out per pixel as the RDP does. depth gets its value on the
// major edge at row 0 (the command's start stepped back there), and its steps per row along that edge, across
// and down, all zero for a triangle without depth. shade (unless NULL) gets the same for draw.frag's
// pixelShade, the bits of them that reach the colour packed into three words a channel (red, green, blue and
// alpha each time). Returns the four shade steps' across top bits, which don't fit.
uint32_t rdpTriangleSteps(const uint64_t* w, int op, int32_t depth[4], uint32_t* shade);
// The depth image's depth at a pixel, 0 to 1.
float rdpDepthAt(struct N64*, struct RDP*, int x, int y);
// The same in the depth image at zAddr, width pixels a row.
float rdpDepthIn(struct N64*, uint32_t zAddr, uint32_t width, int x, int y);
// The word the RDP keeps for that pixel: the halfword in RDRAM, with its two hidden bits from bit 16.
uint32_t rdpDepthWord(struct N64*, uint32_t zAddr, uint32_t width, int x, int y);
// An 18-bit depth as a depth image keeps it (its dz bits 0).
uint16_t rdpDepthCompress(int z);

// The RGBA8 texels (red in the low byte) of a tile's first w x h, as the samplers read TMEM.
void rdpTileImage(struct RDP*, int tile, int w, int h, bool convert, uint32_t* out);
