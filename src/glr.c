/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
#include "rdp.h"
#include "gles.h"

#include "gfx-gl.h"
#include "gfx.h"

#include "blit.frag.h"
#include "blit.vert.h"
#include "depth.frag.h"
#include "depthread.frag.h"
#include "depth_draw.frag.h"
#include "draw.frag.h"
#include "draw.vert.h"
#include "mark_draw.vert.h"
#include "shade_draw.vert.h"
#include "fetch_depth_draw.frag.h"
#include "fetch_draw.frag.h"
#include "fetch_words_draw.frag.h"
#include "fetch_words_shade_draw.frag.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The GPU renderer (N64_RDP_GL, with hle). The GPU draws what the HLE produces and the RDP commands
// around it, through gfx on the device its host provides (Vulkan or GL, see gfx-host.h). Each color image
// gets a texture, and the combiner (src/shaders/draw.frag) is built for each combine mode. rdp.c keeps
// the RDP's state. What the GPU drew goes back to RDRAM when anything reads it (rdpWait), and a color
// image is uploaded from RDRAM again when the GPU next draws into it. This is a speed setting and is not
// exact.

// LEVELS: the tiles a primitive's texels can come from (the level of detail picks up to eight), each
// at its own binding. PROGRAMS: how many combine-mode keys are kept (gfx keeps their pipelines).
enum { LEVELS = 8, TARGETS = GLR_TARGETS, TARGET_ROWS = 480, PROGRAMS = 1024, TEXTURES = 1024, TEXTURE_BUCKETS = 2048, BATCH_VERTICES = 1 << 16, VERTEX_FLOATS = 24, VERTEX_WORDS = 32 };

// Depth is cleared to the float just below 1, which is still farther than anything the RDP draws. Turnip
// only fast-clears its LRZ for 0 and 1, and that fast clear can leave stale blocks that hide geometry.
static const float DEPTH_CLEARED = 0x1.fffffep-1f;

// The combiner's bindings (draw.frag). The tiles' textures are 0 to 7, followed by its uniforms, the
// image it reads with FETCH and the depth words it reads with WORDS.
enum { BIND_UNIFORMS = 8, BIND_TARGET = 10, BIND_WORDS = 11 };

// A color image the GPU draws into. It tracks its texture, whether the texture holds RDRAM's pixels, and
// the rows drawn since they last went back.
struct Target {
	uint32_t addr, width;
	int size;
	GfxTexture* texture;
	// Rows loaded from RDRAM since the GPU last gave its pixels back.
	int loadedRows;
	int dirtyFrom, dirtyTo;
	// A save state gave those rows to RDRAM, and nothing has drawn here since (glrOwn).
	bool given;
	uint64_t used;
	// Rows whose pages are flagged for rdpWait since the last sync.
	int marked;
	// The CPU read back what the GPU drew in its first rows (READ_BACK_ROWS).
	bool cpuReads;
	// The rows its texture has: as many as the color image's primitives have reached (a multiple of
	// 16, TARGET_ROWS at most), as a tiled GPU loads and stores all of them for each pass. Drawing
	// still maps TARGET_ROWS rows, the ones past it clipped.
	int height;
	// Its pixels to an RDP pixel (scaleFor).
	int scale;
	// FLE: the CPU reads what the GPU drew a field late (glrField): read since the last field, and
	// rows packFrom to packTo, read back into pack at the last field and written to RDRAM at the next.
	bool readSince;
	GfxReadback* pack;
	size_t packSize;
	int packFrom, packTo;
};

// A texture run-ahead's quick state keeps as it was, and its size (keepTarget, keepDepth).
struct Kept {
	bool kept;
	GfxTexture* texture;
	int width, height;
};

// What the renderer had at the last quick state, for glrQuickLoaded.
struct Quick {
	struct Target target[TARGETS];
	bool pending, depth, depthClear, zPending, zBack, chained;
	uint32_t zAddr, zWidth, zBytes, zLo, zHi, zUsed[4], zUsedWidth[4];
	uint64_t zUsedField[4], clock;
	int zRows, stencilRef, lastDz;
	uint32_t queueRead, queueWrite;
};

// What the fragment shader is made for.
struct ProgramKey {
	uint64_t combine;
	uint32_t modes;
	// The level of detail: worked out (bit 0), picking the tiles (1), sharpen (2), detail (3), the
	// primitive's levels (4-6) and the least (8-12).
	uint32_t lod;
	// Bits 0-1 hold the alpha dither when the shader blends (other modes bits 36-37, 3 for none). The
	// coverage model's modes (CVG_*) start at bit 4.
	uint32_t flags;
	// The alpha compare against noise (other modes bit 1), not the blend color's alpha.
	bool compareNoise;
};

// A key's program: draw.frag with the key as its specialization constants (specs[0-4]). Its pipelines are
// made in the background (gfxPrepare) and drawn with once gfx has them ready (gfxPrepared). Until then
// the program for any key draws instead.
struct Program {
	struct ProgramKey key;
	uint32_t specs[5];
};

struct Texture {
	uint64_t hash;
	GfxTexture* texture;
	// Its rows repeat every period (TMEM wraps): only those are decoded, 0 when all are. Columns past
	// fold are rows two on (fold texels a line twice), so only fold are decoded, 0 when all are. A
	// negative fold is minus a line's texels: TMEM decoded once for even and once for odd rows, period
	// texels each, 64 a row.
	int width, height, period, fold;
	// The decoded texels' columns and rows.
	int cols, rows;
	uint64_t used;
	// The next texture in its hash bucket (index + 1, 0 for none).
	int next;
};

// Everything a batch of primitives is drawn with; a change draws the batch first.
struct DrawState {
	struct Target* target;
	struct Program* program;
	// The key in the form the program for any key takes it, as push constants. anyKey holds the combine
	// mode's high and low words, the modes and the level of detail. anyFlags holds whether the first
	// cycle reads the last COMBINED, the alpha dither and the alpha compare against noise.
	uint32_t anyKey[4], anyFlags[4];
	struct Texture* texture[LEVELS];
	int tile[LEVELS][12];
	float prim[4], env[4], fog[4], blend[4], primLod, primDepth, k[2], lastCombined[4];
	int scissor[4];
	bool depthTest, depthWrite, decal, depthLess, blendOn, persp;
	// Into the GPU's depth only (depthTriangle).
	bool depthOnly;
	// Coverage kept as it was (other modes' cvg_dst 3, not decals): the pixels are marked 1 in alpha,
	// not as drawn (the mark), and they go back to RDRAM keeping the coverage it has.
	bool coverageSave;
	// The image's pixels read (image read, or memory in the blender).
	bool readsImage;
	int blendB;
	// Memory as P: 1 with a per-pixel A, 2 with a constant one (blendConstant), 3 as M too with B 1 - A,
	// which keeps the image as it is (memory times A plus memory times 1 - A).
	int memoryFirst;
	float blendConstant;
	// The scissor's left and right for the coverage (DrawUniforms.cover).
	int32_t cover[2];
	// Chroma keying (DrawUniforms.key), zero where nothing reads it
	float key[3][4];
};

// draw.frag's uniforms (its Draw block, std140). Each level's tile addressing takes three entries in tile
// (shiftS, shiftT, sl, tl; sh, th, cmS, cmT; maskS, maskT, bilinear, FLE's sampler), and image holds each
// tile's texture size (width, height, fold, period).
struct DrawUniforms {
	float prim[4], env[4], fog[4], blend[4], lastCombined[4];
	float size[2], k[2];
	float primLod, primDepth;
	int32_t persp, scale;
	int32_t tile[3 * LEVELS][4];
	int32_t image[LEVELS][4];
	// The scissor's left and right edges for the coverage (CVG_MASK), in eighths of the RDP's pixels
	// times 4096 times the scale, the same units as draw.frag's samples.
	int32_t cover[4];
	// Chroma keying's center and scale over 255, and its width
	float key[3][4];
};

enum { DEPTH_BACK_OFF, DEPTH_BACK_FAST, DEPTH_BACK_EXACT };

struct Glr {
	// N64_GL_READBACK=0, for tests: the GPU draws the images readBack leaves to the RDP too.
	bool gpuOnly;
	// The device the host gave us, and the host itself.
	GfxDevice* device;
	struct GfxHost host;
	// Each tile's texture as of a TMEM generation.
	struct Texture* tileTexture[8];
	uint32_t tileGen[8], tileTlut[8];
	// Where the search for a texture's slot starts.
	int textureHand;
	struct Target target[TARGETS];
	// The depth (and stencil) the targets share. It is at least as wide and tall as the targets and the
	// depth uploads have needed so far (depthSize).
	GfxTexture* depth;
	uint32_t depthWidth;
	int depthRows;
	// The depth image's words as the RDP keeps them (rdpDepthWord), the same size as the depth. With the
	// coverage model at the native scale the targets' passes draw into them as a second target, and
	// draw.frag tests and writes depth the RDP's way there, not with the GPU's depth (depthWords).
	GfxTexture* words;
	bool depthWords;
	// Whether a draw that only compares depth writes the depth words back (Mali's GL).
	bool wordsBack;
	// The target whose pass is open (being drawn into, with the depth), or NULL.
	struct Target* pass;
	// The target giving rows back for a read while it keeps them (glrTouched): its own write to
	// RDRAM leaves it as it is.
	struct Target* own;
	// The last quick state (glrQuickSaved) and the machine's time then. The targets and the depth drawn
	// into since are kept as they were, and so is a pack on its way back then: later rows are read back
	// into sparePack.
	bool quickSaved;
	uint64_t quickClock;
	struct Quick quick;
	struct Kept keptTarget[TARGETS], keptDepth, keptWords;
	GfxReadback* sparePack[TARGETS];
	size_t spareSize[TARGETS];
	// Drawing a triangle into the depth image (depthTriangle).
	bool depthImage;
	// The depth image at zAddr, as last drawn (zWidth pixels a row, zRows rows; zBytes the most it has
	// covered): what the RDP's rectangles, the CPU or a DMA wrote there since the GPU's depth took it
	// (zLo to zHi, a 1999 survival horror game's backgrounds, which it writes at another width) goes
	// into the GPU's depth before the next draw that reads or writes depth, at that draw's width. Its
	// pages are marked so that writes there are caught (marked again after each picture, zMark).
	// zTexture is the texture the depth is uploaded through.
	bool zPending, zMark;
	uint32_t zAddr, zWidth, zBytes, zLo, zHi;
	// RDRAM's depth image holds the depth words as the GPU last drew them (depthToRdram), until the GPU
	// draws depth again.
	bool zBack;
	// What the RDP's decals into 8-bit images compare with when the GPU holds the depth (N64_GL_DEPTH_BACK):
	// the GPU's depth copied back (DEPTH_BACK_EXACT), no depth (DEPTH_BACK_FAST), or RDRAM's as it is.
	int depthBack;
	// The depth images draws last read or wrote depth in, the width they did at and the field they
	// last did: drawing into another is drawing color.
	uint32_t zUsed[4], zUsedWidth[4];
	uint64_t zUsedField[4];
	int zRows;
	GfxTexture* zTexture;
	// For depthToRdram without the depth words: a copy of the depth that can be sampled, and the RDP's
	// 18 bits read from it at the native scale (depthread.frag), with their sizes.
	GfxTexture *zCopy, *zRead;
	int zCopyWidth, zCopyHeight, zReadWidth, zReadHeight;
	int zTextureWidth, zTextureHeight;
	// A program read COMBINED where it is the previous pixel's: from then on each primitive's last
	// pixel is combined in software for the next (rdpLastCombined).
	bool chained;
	// Targets drawn at scale times the RDP's resolution (N64_GL_SCALE); their pixels go to and from
	// RDRAM through a texture at its resolution.
	int scale;
	// High-resolution images at the full scale too (N64_GL_SCALING=internal).
	bool internal;
	GfxTexture* native;
	// The texture the VI's gamma pass draws a picture into.
	GfxTexture* gammaTexture;
	int gammaWidth, gammaHeight;
	// Seal Edges (N64_GL_SEAL): how far, in the RDP's pixels, opaque triangles extend past their upper
	// and left edges. This covers the cracks between triangles that the RDP's coverage fills
	// (sealOutline).
	float seal;
	// The programs. draw holds the combiner (draw.frag) built plain, with DEPTH, with FETCH, with both, and
	// with FETCH and WORDS. blit does the passes over a target (blit.frag), mark draws the coverage mark
	// (draw.vert with blit.frag's mark), and depthProgram loads the depth from RDRAM (depth.frag).
	GfxProgram* draw[5];
	GfxProgram *blit, *mark, *depthProgram, *depthRead;
	struct Program programs[PROGRAMS];
	int programCount;
	// draw.frag's VARIANT (the filter, Shader Accuracy Fast, FLE), shared by every key.
	uint32_t variant;
	// N64_GL_BACKGROUND=0: each key draws with its own program from its first draw. Its pipeline is made
	// right then and waited for, and the program for any key is never used.
	bool wait;
	// The device is Vulkan's, where a draw can make a program while the background makes another.
	bool vulkan;
	// The game's keys from earlier runs (glesCacheDirectory), whose pipelines are requested again when
	// the renderer starts. pending holds them and pendingDone counts those requested so far, either all
	// at once or a few a frame through glrPrecompile.
	char keysPath[4400];
	bool preloading;
	struct ProgramKey* pending;
	int pendingCount, pendingDone;
	// Framebuffer Effects Fast: texture loads from images the GPU drew don't wait for its pixels.
	bool fastEffects;
	// Shader Accuracy Fast (N64_GL_SHADERS=fast): the combiner and perspective in the GPU's floats, and
	// no dither.
	bool simple;
	// N64_GL_FILTER: textures filtered as the RDP does (0), with four texels (1, smooth) or not at
	// all (2, sharp).
	int filter;
	// FLE: the simple shaders, and tiles the GPU's sampler wraps and filters as the RDP does sampled by it.
	bool fle;
	struct Texture textures[TEXTURES];
	int textureBucket[TEXTURE_BUCKETS];
	uint64_t clock;
	struct DrawState state;
	bool stateSet;
	float* batch;
	int batchCount;
	uint32_t* image;
	// The readback for the GPU's pixels (writePixels, glrRead), and its size.
	GfxReadback* readback;
	size_t readbackSize;
	// The stencil value the last decal batch marked its pixels with.
	int stencilRef;
	// The primitive's number (the RDP's seq), for the noise.
	uint32_t seq;
	// The renderer's work count (batches, uploads, rows and syncs) when gfx's turn last ended. turnDue
	// means the turn should end once the open pass does, and turnWaited counts the fields it has waited
	// for that.
	uint64_t turnWork;
	bool turnDue;
	int turnWaited;
	// A depth clear (the game's fill of its depth image) that hasn't been done yet. It happens when the
	// next pass over all of the depth begins, so a tiler neither loads the depth nor clears it
	// separately, or before anything else uses it.
	bool depthClear;
	// The shader reads the image (framebuffer fetch) and blends as the RDP does.
	bool fetch;
	// The RDP's coverage, used with FETCH at the native scale, or at any scale with N64_GL_COVERAGE=1. It
	// is kept in the image's alpha (COVER_DRAWN), and each triangle's samples are worked out from its
	// edges (draw.frag coverage). Antialiased edges are drawn wherever any sample is in and blended as
	// the RDP does.
	bool cover;
	// The primitive's edges for its vertices (coverEdges; all zero except the shift for rectangles), and
	// the depth slope of the last triangle, which the RDP's rectangles keep.
	int32_t edge[8];
	int lastDz;
	// The primitive's depth for draw.frag's WORDS (rdpTriangleSteps, or a rectangle's), and its slope.
	int32_t depthAt[4];
	int dz;
	// Its shade for SHADE (rdpTriangleSteps), and the floats a vertex takes: VERTEX_WORDS with it.
	uint32_t shadeAt[12], shadeTop;
	// Whether the shade goes to draw.frag that way, with depthWords (N64_GL_SHADE_WORDS).
	bool shadeWords;
	int vertexFloats;
	// The HLE's corners for triangles it has sent and the RDP hasn't reached yet (a ring).
	struct GlrCorners* queue;
	uint32_t queueRead, queueWrite;
	// The state of the last primitive, valid while the RDP's stateGen stays (and no sync).
	bool fastValid;
	uint32_t fastGen;
	int fastKey, fastRows;
};

// Makes the renderer's device current on this thread (its host's GL context) before it draws.
static void use(struct Glr* g) {
	if (g->host.use) {
		g->host.use(g->host.user, g->device);
	}
}

// Ends gfx's turn, so what it keeps for a turn (its streams, command buffers and freed objects) can be
// reused. A host that shows pictures may do this when it shows one (its frame); otherwise gfx is flushed
// here.
static void endTurn(struct Glr* g) {
	g->turnDue = false, g->turnWaited = 0;
	if (g->host.frame) {
		g->host.frame(g->host.user, g->device, g);
	} else {
		gfxFlush(g->device);
	}
}

// Ends the open pass, and gfx's turn with it if one is due.
static void endPass(struct Glr* g) {
	if (g->pass) {
		gfxEndPass(g->device);
		g->pass = NULL;
		if (g->turnDue) {
			endTurn(g);
		}
	}
}

// A texture of the size asked for to keep another in, the last one again where it fits.
static bool keepRoom(struct Glr* g, struct Kept* k, int width, int height, enum GfxFormat format, uint32_t use) {
	if (!k->texture || k->width != width || k->height != height) {
		gfxDestroyTexture(g->device, k->texture);
		k->texture = gfxCreateTexture(g->device, &(struct GfxTextureInfo) { width, height, format, use, 1 });
		k->width = width, k->height = height;
	}
	return k->texture != NULL;
}

static uint32_t targetUse(const struct Glr* g) {
	return GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED | (g->fetch ? GFX_TEXTURE_FETCHED : 0);
}

// Before a target's texture changes: the pixels it had at the last quick state are kept, so a load goes
// back to them (run-ahead's field would otherwise draw what is blended twice).
static void keepTarget(struct Glr* g, struct Target* t) {
	int const i = (int) (t - g->target);
	struct Kept* k = &g->keptTarget[i];
	const struct Target* was = &g->quick.target[i];
	int const rows = was->loadedRows > was->dirtyTo ? was->loadedRows : was->dirtyTo;
	if (!g->quickSaved || k->kept || !t->texture || !was->texture || !rows) {
		return;
	}
	endPass(g);
	int const w = (int) was->width * was->scale, h = was->height * was->scale;
	if (keepRoom(g, k, w, h, GFX_FORMAT_RGBA8, targetUse(g))) {
		gfxCopyTexture(g->device, k->texture, 0, 0, t->texture, 0, 0, w, rows < was->height ? rows * was->scale : h);
		k->kept = true;
	}
}

// A target's texture no longer used: kept as keepTarget would, or gone.
static void dropTexture(struct Glr* g, struct Target* t, GfxTexture* texture) {
	int const i = (int) (t - g->target);
	struct Kept* k = &g->keptTarget[i];
	const struct Target* was = &g->quick.target[i];
	if (g->quickSaved && !k->kept && texture && texture == was->texture) {
		gfxDestroyTexture(g->device, k->texture);
		*k = (struct Kept) { true, texture, (int) was->width * was->scale, was->height * was->scale };
	} else {
		gfxDestroyTexture(g->device, texture);
	}
}

// The same for the depth, before it changes. With clear all of it is about to be cleared, so the texture
// itself is kept and the clear goes into the other one.
static void keepDepth(struct Glr* g, bool clear) {
	if (!g->quickSaved || !g->quick.depth || !g->depth) {
		return;
	}
	int const w = (int) g->depthWidth, h = g->depthRows;
	struct Kept* k = &g->keptDepth;
	if (!k->kept && !g->quick.depthClear) {
		endPass(g);
		if (keepRoom(g, k, w, h, GFX_FORMAT_DEPTH_STENCIL, GFX_TEXTURE_TARGET)) {
			if (clear) {
				GfxTexture* const old = g->depth;
				g->depth = k->texture, k->texture = old;
			} else {
				gfxCopyTexture(g->device, k->texture, 0, 0, g->depth, 0, 0, w, h);
			}
			k->kept = true;
		}
	}
	k = &g->keptWords;
	if (g->words && !k->kept) {
		endPass(g);
		if (keepRoom(g, k, w, h, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_FETCHED)) {
			gfxCopyTexture(g->device, k->texture, 0, 0, g->words, 0, 0, w, h);
			k->kept = true;
		}
	}
}

// Does the depth's pending clear now, for a use other than a pass over all of it (outside a pass).
static void depthCleared(struct Glr* g) {
	if (g->depthClear) {
		keepDepth(g, true);
		g->depthClear = false;
		gfxClearTexture(g->device, g->depth, (const float[4]) { DEPTH_CLEARED, 0, 0, 0 });
	}
}

// Starts drawing into a target. Opens its pass (its color and the depth the targets share) and sets the
// viewport to TARGET_ROWS rows at its scale, which is how the vertices map them.
static void passInto(struct Glr* g, struct Target* t) {
	if (g->pass == t) {
		return;
	}
	endPass(g);
	// The pass does the depth's pending clear as it begins if it covers all of the depth. Its draws read
	// the target when the shader blends.
	bool const clear = g->depthClear && t->width * (uint32_t) t->scale >= g->depthWidth && t->height * t->scale >= g->depthRows;
	if (!clear) {
		depthCleared(g);
	}
	keepTarget(g, t);
	keepDepth(g, clear);
	g->depthClear = false;
	struct GfxPass pass = { .colors = { { t->texture, GFX_LOAD, false, { 0 } } }, .depth = { g->depth, clear ? GFX_CLEAR : GFX_LOAD, false, { DEPTH_CLEARED, 0 } },
		                    .fetch = g->fetch };
	if (g->depthWords) {
		pass.colors[1] = (struct GfxTarget) { g->words, GFX_LOAD, false, { 0 } };
	}
	gfxBeginPass(g->device, &pass);
	gfxViewport(g->device, 0, 0, (float) (t->width * (uint32_t) t->scale), (float) (TARGET_ROWS * t->scale));
	g->pass = t;
}

// Runs a blit.frag pass of the given kind over one of the renderer's own textures (not a target's), with
// source bound and params. It draws rows from to to - 1 at scale and keeps the rest.
static void blitInto(struct Glr* g, GfxTexture* into, int width, int from, int to, int scale, int kind, GfxTexture* source, const int params[4]) {
	endPass(g);
	GfxDevice* d = g->device;
	struct GfxPass const pass = { .colors = { { into, GFX_LOAD, false, { 0 } } } };
	gfxBeginPass(d, &pass);
	struct GfxState s = { 0 };
	s.specs[0] = (uint32_t) kind;
	gfxUse(d, g->blit, &s);
	gfxBindTexture(d, 0, source, (struct GfxSampler) { 0 });
	gfxConstants(d, params, 16);
	gfxScissor(d, 0, from * scale, width * scale, (to - from) * scale);
	gfxDraw(d, 3, 0);
	gfxEndPass(d);
}

// Copies rows from to to - 1 between a target and the texture at the RDP's resolution, scaled with
// nearest filtering.
static void blitRows(struct Glr* g, struct Target* t, int from, int to, bool toTarget) {
	endPass(g);
	int const k = t->scale, w = (int) t->width;
	int const native[4] = { 0, from, w, to - from }, scaled[4] = { 0, from * k, w * k, (to - from) * k };
	if (toTarget) {
		keepTarget(g, t);
		gfxBlitTexture(g->device, t->texture, scaled, g->native, native, GFX_NEAREST);
	} else {
		gfxBlitTexture(g->device, g->native, native, t->texture, scaled, GFX_NEAREST);
	}
}

// Returns a readback of at least size bytes.
static GfxReadback* readbackOf(struct Glr* g, size_t size) {
	if (size > g->readbackSize) {
		gfxDestroyReadback(g->device, g->readback);
		g->readback = gfxCreateReadback(g->device, size);
		g->readbackSize = g->readback ? size : 0;
	}
	return g->readback;
}

// ---- Programs

// modes: cycle type (bits 0-1), alpha compare (2), textured (3), shaded (4), the RDP's dither in
// the shader (5) with the Bayer matrix (6) or noise (31) into a 16-bit image (7), the blender's first
// cycle and last cycle selections (8-15, 16-23), blending with memory (24), depth from prim (25),
// coverage times alpha with antialiasing (26), alpha as coverage (27), the last cycle's blend formula
// in the shader (28).
enum {
	MODE_CYCLE = 3, MODE_ALPHA_COMPARE = 4, MODE_TEXTURED = 8, MODE_SHADED = 16, MODE_DITHER = 32, MODE_BAYER = 64, MODE_IMAGE16 = 128, MODE_BLEND = 1 << 24, MODE_PRIM_DEPTH = 1 << 25,
	MODE_CVG_ALPHA = 1 << 26, MODE_ALPHA_CVG = 1 << 27, MODE_BLEND_COLOR = 1 << 28, MODE_BLEND_MEMORY_FIRST = 1 << 29, MODE_BLEND_CONSTANT = 1 << 30,
	MODE_NOISE = 1u << 31,
	// In the level of detail's word (draw.frag's LOD)
	LOD_KEY = 1 << 16, LOD_NEXT = 1 << 17, LOD_MID = 1 << 18,
};

// The coverage model's modes, from bit 4 of ProgramKey.flags and of draw.frag's FLAGS. CVG_ON turns it on
// (with FETCH the image's alpha keeps the coverage). CVG_MASK takes a triangle's samples from its edges,
// while a rectangle covers all eight. The rest are antialiasing, cvg_dest (2 bits), color on coverage,
// image read, force blend, coverage times alpha and alpha as coverage. With the depth words come depth
// compare, depth update and the depth mode (2 bits).
enum {
	CVG_ON = 1 << 4, CVG_MASK = 2 << 4, CVG_AA = 4 << 4, CVG_DEST = 8 << 4, CVG_COLOR_ON = 32 << 4, CVG_IMAGE_READ = 64 << 4, CVG_FORCE_BLEND = 128 << 4,
	CVG_TIMES_ALPHA = 256 << 4, CVG_ALPHA = 512 << 4, CVG_Z_COMPARE = 1024 << 4, CVG_Z_UPDATE = 2048 << 4, CVG_Z_MODE = 4096 << 4,
};

// Whether the cycle the RDP runs first (the second-cycle equation in one-cycle mode) reads COMBINED,
// which there is the previous pixel's output.
static bool readsCombined(uint64_t c, int cycleType) {
	if (cycleType >= 2) {
		return false;
	}
	int cycle = cycleType == 1 ? 0 : 1;
	int a = cycle ? (c >> 37) & 15 : (c >> 52) & 15, m = cycle ? (c >> 32) & 31 : (c >> 47) & 31;
	int b = cycle ? (c >> 24) & 15 : (c >> 28) & 15, d = cycle ? (c >> 6) & 7 : (c >> 15) & 7;
	int aa = cycle ? (c >> 21) & 7 : (c >> 44) & 7, ab = cycle ? (c >> 3) & 7 : (c >> 12) & 7, ad = cycle ? c & 7 : (c >> 9) & 7;
	return !a || !b || !m || m == 7 || !d || !aa || !ab || !ad;
}

// The tiles the level of detail picks from: the primitive's and its levels', with detail one more.
static int lodLevels(int maxLevel, bool detail) {
	int const levels = maxLevel + (detail ? 2 : 1);
	return levels < LEVELS ? levels : LEVELS;
}

// Picks draw.frag's build for a key's modes: with DEPTH if it writes the primitive's depth (and for the
// program for any key, which can), and with FETCH if the shader blends.
static GfxProgram* drawProgram(struct Glr* g, uint32_t modes, bool any) {
	if (g->depthWords) {
		return g->draw[4];
	}
	return g->draw[(g->fetch ? 2 : 0) | (any || (modes & MODE_PRIM_DEPTH) ? 1 : 0)];
}

// The vertex layout (vertex()'s floats): the position, depth and 1/w, then the shade, the texture
// coordinates, the primitive's number and depth slope, its edges (coverEdges) and its depth for WORDS.
// With SHADE the shade's place holds the first four of its words and the rest follow at the end.
static void vertexState(const struct Glr* g, struct GfxState* s) {
	s->stride = g->vertexFloats * 4;
	s->attributes[0] = (struct GfxVertexAttribute) { GFX_FLOAT4, 0, 0 };
	s->attributes[1] = (struct GfxVertexAttribute) { GFX_FLOAT4, 1, 16 };
	s->attributes[2] = (struct GfxVertexAttribute) { GFX_FLOAT2, 2, 32 };
	s->attributes[3] = (struct GfxVertexAttribute) { GFX_UINT2, 3, 40 };
	s->attributes[4] = (struct GfxVertexAttribute) { GFX_INT4, 4, 48 };
	s->attributes[5] = (struct GfxVertexAttribute) { GFX_INT4, 5, 64 };
	s->attributes[6] = (struct GfxVertexAttribute) { GFX_INT4, 6, 80 };
	if (g->shadeWords) {
		s->attributes[1] = (struct GfxVertexAttribute) { GFX_INT4, 1, 16 };
		s->attributes[2] = (struct GfxVertexAttribute) { GFX_INT4, 2, 32 };
		s->attributes[3] = (struct GfxVertexAttribute) { GFX_INT4, 3, 96 };
		s->attributes[7] = (struct GfxVertexAttribute) { GFX_INT4, 7, 112 };
	}
}

// Whether a key's blender in the shader (with FETCH) reads the image's pixel, that is, uses memory as P
// or M in a cycle it runs. Most don't, since an opaque surface just passes on what it combined. Their
// pipelines are made without rasterization order, which on a tiler drawing straight to memory makes each
// primitive wait for the ones it overlaps. On Turnip at 2x, a 1998 action adventure ran much slower
// that way than without fetch.
// With the coverage model, image read reads the image's coverage, and memory is read as M where an
// antialiased edge blends or color on coverage writes it. A depth compare reads the depth words.
static bool readsMemory(uint32_t modes, uint32_t flags) {
	int const cycleType = (int) (modes & MODE_CYCLE), first = (int) (modes >> 8) & 0xFF, last = (int) (modes >> 16) & 0xFF;
	bool const blends = (modes & (MODE_BLEND | MODE_BLEND_COLOR | MODE_BLEND_MEMORY_FIRST)) || (flags & (CVG_AA | CVG_COLOR_ON));
	return cycleType < 2 && ((cycleType == 1 && ((first & 3) == 1 || ((first >> 4) & 3) == 1)) || (last & 3) == 1 || (blends && ((last >> 4) & 3) == 1) ||
	                         (flags & (CVG_IMAGE_READ | CVG_Z_COMPARE)));
}

// The layout the targets' passes draw into, for making pipelines ahead of time, and the one with the
// depth words.
static const struct GfxLayout targetLayout = { { GFX_FORMAT_RGBA8 }, GFX_FORMAT_DEPTH_STENCIL, 1 };
static const struct GfxLayout wordsLayout = { { GFX_FORMAT_RGBA8, GFX_FORMAT_R32UI }, GFX_FORMAT_DEPTH_STENCIL, 1 };

static const struct GfxLayout* layoutOf(const struct Glr* g) {
	return g->depthWords ? &wordsLayout : &targetLayout;
}

// What a draw does with the depth: the GPU's depth test, or with the depth words draw.frag's own. A draw
// that doesn't write the words has them masked off, or with wordsBack writes back what it read.
static void depthState(const struct Glr* g, uint32_t flags, struct GfxState* s) {
	if (g->depthWords && (flags & CVG_ON)) {
		s->depthTest = s->depthWrite = false;
	}
	s->noTargets = g->depthWords && !(flags & (CVG_Z_UPDATE | (g->wordsBack ? CVG_Z_COMPARE : 0))) ? 2 : 0;
}

// The state a key is most likely drawn with (blend as its modes say, depth tested and written), used to
// make its pipeline ahead of time.
static void keyState(const struct Glr* g, const struct Program* pr, struct GfxState* s) {
	memset(s, 0, sizeof *s);
	vertexState(g, s);
	s->depthTest = s->depthWrite = true, s->depthCompare = GFX_LESS_EQUAL;
	if ((pr->key.modes & MODE_BLEND) && !g->fetch) {
		int const b = (int) (pr->key.modes >> 22) & 3;
		s->blend = true, s->colorOp = s->alphaOp = GFX_ADD;
		s->colorSrc = s->alphaSrc = s->alphaDst = GFX_ONE;
		s->colorDst = b == 0 ? GFX_ONE_MINUS_SRC_ALPHA : b == 3 ? GFX_ZERO : GFX_ONE;
	}
	depthState(g, pr->key.flags, s);
	memcpy(s->specs, pr->specs, sizeof pr->specs);
	s->specs[5] = g->variant;
	s->noFetch = !readsMemory(pr->key.modes, pr->key.flags);
}

// Returns a key's program, making it the first time. Its pipeline is requested in the background, and the
// key is added to the game's keys file for the next run. Returns NULL when there are PROGRAMS already,
// and the program for any key draws it instead.
static struct Program* program(struct Glr* g, struct ProgramKey key) {
	for (int i = 0; i < g->programCount; ++i) {
		struct Program* pr = &g->programs[i];
		if (pr->key.combine == key.combine && pr->key.modes == key.modes && pr->key.lod == key.lod && pr->key.flags == key.flags &&
		    pr->key.compareNoise == key.compareNoise) {
			return pr;
		}
	}
	if (g->programCount == PROGRAMS) {
		return NULL;
	}
	struct Program* pr = &g->programs[g->programCount++];
	pr->key = key;
	pr->specs[0] = (uint32_t) (key.combine >> 32), pr->specs[1] = (uint32_t) key.combine, pr->specs[2] = key.modes, pr->specs[3] = key.lod;
	pr->specs[4] = (uint32_t) readsCombined(key.combine, (int) (key.modes & MODE_CYCLE)) | (key.flags & 3) << 1 | (key.compareNoise ? 8u : 0u) | (key.flags & ~15u);
	struct GfxState s;
	keyState(g, pr, &s);
	gfxPrepare(g->device, drawProgram(g, key.modes, false), &s, layoutOf(g));
	if (!g->preloading && g->keysPath[0]) {
		FILE* f = fopen(g->keysPath, "a");
		if (f) {
			fprintf(f, "%016llx %08x %08x %08x %d\n", (unsigned long long) key.combine, key.modes, key.lod, key.flags, key.compareNoise);
			fclose(f);
		}
	}
	return pr;
}

// ---- Color images

static void writePixels(struct N64* n, struct Target* t, int from, int to);
static void storePixels(struct N64* n, struct Target* t, int from, int to, const uint32_t* image);
static void flushBatch(struct N64* n, struct Glr* g);
static void markPages(struct N64* n, uint32_t addr, uint32_t len, bool wait);

// The corners the HLE has sent ahead of the RDP, at most.
enum { QUEUE = 1 << 14 };

// A quick state (run-ahead's) leaves the pictures on the GPU: its RDRAM is without them, and what the
// field after it draws into is kept on the GPU as it was (keepTarget, keepDepth) for the load to go back
// to.
// The last quick state isn't gone back to any more.
static void quickDone(struct Glr* g) {
	for (int i = 0; g->quickSaved && i < TARGETS; ++i) {
		const struct Target* was = &g->quick.target[i];
		if (was->packTo > was->packFrom && was->pack != g->target[i].pack) {
			g->sparePack[i] = was->pack, g->spareSize[i] = was->packSize;
		}
	}
	g->quickSaved = false;
}

void glrQuickSaved(struct N64* n) {
	struct Glr* g = n->glr;
	struct Quick* q = &g->quick;
	use(g);
	flushBatch(n, g);
	endPass(g);
	quickDone(g);
	g->quickSaved = true, g->quickClock = n->cycles;
	for (int i = 0; i < TARGETS; ++i) {
		g->keptTarget[i].kept = false;
	}
	g->keptDepth.kept = g->keptWords.kept = false;
	memcpy(q->target, g->target, sizeof(q->target));
	q->pending = n->rdpPending, q->depth = g->depth != NULL, q->depthClear = g->depthClear;
	q->zPending = g->zPending, q->zBack = g->zBack, q->chained = g->chained;
	q->zAddr = g->zAddr, q->zWidth = g->zWidth, q->zBytes = g->zBytes, q->zLo = g->zLo, q->zHi = g->zHi, q->zRows = g->zRows;
	memcpy(q->zUsed, g->zUsed, sizeof(q->zUsed)), memcpy(q->zUsedWidth, g->zUsedWidth, sizeof(q->zUsedWidth));
	memcpy(q->zUsedField, g->zUsedField, sizeof(q->zUsedField));
	q->clock = g->clock, q->stencilRef = g->stencilRef, q->lastDz = g->lastDz;
	q->queueRead = g->queueRead, q->queueWrite = g->queueWrite;
}

// The depth or its words as they were: the texture kept, or its pixels where there's a larger one now.
static void depthBackTo(struct Glr* g, struct Kept* k, GfxTexture** now) {
	if (!k->kept) {
		return;
	}
	if (k->width == (int) g->depthWidth && k->height == g->depthRows) {
		GfxTexture* const old = *now;
		*now = k->texture, k->texture = old;
	} else {
		gfxCopyTexture(g->device, *now, 0, 0, k->texture, 0, 0, k->width, k->height);
	}
	k->kept = false;
}

void glrQuickLoaded(struct N64* n) {
	struct Glr* g = n->glr;
	struct Quick* q = &g->quick;
	if (!g->quickSaved || g->quickClock != n->cycles) {
		return;
	}
	use(g);
	g->batchCount = 0;
	g->stateSet = false;
	endPass(g);
	for (int i = 0; i < TARGETS; ++i) {
		struct Target *t = &g->target[i], now = *t, *was = &q->target[i];
		struct Kept* k = &g->keptTarget[i];
		bool const packed = was->packTo > was->packFrom;
		bool const held = was->texture && (was->loadedRows || was->dirtyTo > was->dirtyFrom);
		if (k->kept || (held && now.texture == was->texture) ||
		    (now.texture && was->texture && !held && now.width == was->width && now.height == was->height && now.scale == was->scale)) {
			*t = *was;
			t->texture = now.texture;
			if (k->kept) {
				t->texture = k->texture;
				*k = (struct Kept) { false, now.texture, (int) now.width * now.scale, now.height * now.scale };
			}
		} else {
			// Nothing in it then, or nothing kept (no memory): it fills from RDRAM.
			t->dirtyFrom = t->dirtyTo = t->loadedRows = t->marked = 0;
			t->packFrom = t->packTo = was->packFrom = was->packTo = 0;
			t->given = t->readSince = false;
		}
		t->pack = now.pack, t->packSize = now.packSize;
		if (!packed) {
			t->packFrom = t->packTo = 0;
		} else if (now.pack != was->pack) {
			g->sparePack[i] = now.pack, g->spareSize[i] = now.packSize;
			t->pack = was->pack, t->packSize = was->packSize;
		}
		// (a second load from the same state finds these)
		was->texture = t->texture;
		if (t->texture && t->marked) {
			markPages(n, t->addr, (uint32_t) t->marked * t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2), true);
		}
	}
	n->rdpPending |= q->pending;
	depthBackTo(g, &g->keptDepth, &g->depth);
	depthBackTo(g, &g->keptWords, &g->words);
	// A depth made since starts again at the far plane.
	g->depthClear = q->depth ? q->depthClear : g->depth != NULL;
	if (!q->depth && g->words) {
		gfxClearTexture(g->device, g->words, (const float[4]) { 0xFFFC, 0, 0, 0 });
	}
	g->zPending = q->zPending, g->zBack = q->zBack, g->chained = q->chained, g->zMark = true;
	g->zAddr = q->zAddr, g->zWidth = q->zWidth, g->zBytes = q->zBytes, g->zLo = q->zLo, g->zHi = q->zHi, g->zRows = q->zRows;
	memcpy(g->zUsed, q->zUsed, sizeof(q->zUsed)), memcpy(g->zUsedWidth, q->zUsedWidth, sizeof(q->zUsedWidth));
	memcpy(g->zUsedField, q->zUsedField, sizeof(q->zUsedField));
	g->clock = q->clock, g->stencilRef = q->stencilRef, g->lastDz = q->lastDz;
	// The corners of the triangles still to come, unless newer ones have taken their places.
	if (g->queueWrite - q->queueRead <= QUEUE) {
		g->queueRead = q->queueRead, g->queueWrite = q->queueWrite;
	}
}

// The image's alpha with the coverage model. The coverage sits in the top 3 bits (where the RDP reads it
// in a 32-bit pixel), and COVER_DRAWN (16) is set where the GPU drew the pixel, so it goes back to RDRAM
// with that coverage. A pixel loaded from RDRAM has 0 there. Without the coverage model, alpha only marks
// the pixels drawn, with 1 for those keeping RDRAM's coverage (markSaved).
enum { COVER_DRAWN = 16 };

// Loads RDRAM's pixels for rows from to to - 1 into the texture, marked as not drawn (alpha 0, or just
// the coverage with the coverage model). Drawing marks a pixel, and only marked pixels go back.
static void loadPixels(struct N64* n, struct Glr* g, struct Target* t, int from, int to) {
	n->stats.glTargetRows += (uint64_t) (to - from);
	uint32_t* out = g->image;
	int const first = from;
	bool const cover = g->cover;
	// 16-bit pixels that don't wrap past RDRAM's end are done in one run. The coverage is the alpha bit
	// above the two hidden bits.
	uint32_t const start = t->addr + (uint32_t) from * t->width * 2, count = (uint32_t) (to - from) * t->width;
	if (t->size == 2 && !(t->addr & 1) && start + count * 2 <= RDRAM_SIZE && start >= t->addr) {
		const uint8_t* src = &n->rdram[start];
		const uint8_t* hidden = &n->hidden[start >> 1];
		for (uint32_t k = 0; k < count; ++k) {
			uint32_t const v = (uint32_t) src[2 * k] << 8 | src[2 * k + 1];
			uint32_t const r = (v >> 11) & 31, gr = (v >> 6) & 31, b = (v >> 1) & 31;
			out[k] = (r << 3 | r >> 2) | (gr << 3 | gr >> 2) << 8 | (b << 3 | b >> 2) << 16 | (cover ? ((v & 1) << 2 | (hidden[k] & 3)) << 29 : 0);
		}
		from = to;
	}
	for (int y = from; y < to; ++y) {
		for (uint32_t x = 0; x < t->width; ++x) {
			uint32_t i = y * t->width + x, c;
			if (t->size == 3) {
				const uint8_t* p = &n->rdram[(t->addr + i * 4) & (RDRAM_SIZE - 4)];
				c = (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (cover ? (uint32_t) (p[3] & 0xE0) << 24 : 0);
			} else if (t->size == 2) {
				uint32_t a = (t->addr + i * 2) & (RDRAM_SIZE - 2);
				uint16_t v = (uint16_t) (n->rdram[a] << 8 | n->rdram[a + 1]);
				int r = (v >> 11) & 31, gr = (v >> 6) & 31, b = (v >> 1) & 31;
				c = (uint32_t) (r << 3 | r >> 2) | (uint32_t) (gr << 3 | gr >> 2) << 8 | (uint32_t) (b << 3 | b >> 2) << 16 |
				    (cover ? (uint32_t) ((v & 1) << 2 | (n->hidden[a >> 1] & 3)) << 29 : 0);
			} else {
				uint8_t v = n->rdram[(t->addr + i) & (RDRAM_SIZE - 1)];
				c = v | (uint32_t) v << 8 | (uint32_t) v << 16 | (cover ? 0xE0000000u : 0);
			}
			out[(y - first) * t->width + x] = c;
		}
	}
	from = first;
	if (t->scale > 1) {
		gfxUploadTexture(g->device, g->native, 0, from, (int) t->width, to - from, out, 0);
		blitRows(g, t, from, to, true);
	} else {
		keepTarget(g, t);
		gfxUploadTexture(g->device, t->texture, 0, from, (int) t->width, to - from, out, 0);
	}
}

// A color image's scale: the Resolution's, or for one wider than 480 pixels (a high-resolution mode)
// half of it rounded up, so the picture comes out about as large either way, unless every image
// takes the full scale.
static int scaleFor(const struct Glr* g, uint32_t width) {
	return width > 480 && !g->internal ? (g->scale + 1) / 2 : g->scale;
}

// The pages of RDRAM [addr, addr + len) wait for the GPU (rdpWaitFor) or no longer do.
static void markPages(struct N64* n, uint32_t addr, uint32_t len, bool wait) {
	uint32_t const first = (addr & (RDRAM_SIZE - 1)) >> 12, last = ((addr + len - 1) & (RDRAM_SIZE - 1)) >> 12;
	for (uint32_t p = first;; p = (p + 1) & ((RDRAM_SIZE >> 12) - 1)) {
		n->pageFlags[p] = wait ? n->pageFlags[p] | PAGE_RDP_WRITES : n->pageFlags[p] & ~PAGE_RDP;
		if (p == last) {
			break;
		}
	}
}

// The rows of a color image the CPU reads back that the RDP draws itself (readBack).
enum { READ_BACK_ROWS = 8 };

// A color image the CPU reads back what the GPU drew in, drawn into no further than its first rows.
static bool readBack(struct Glr* g, const struct RDP* r) {
	if (g->gpuOnly || (r->scissorY1 + 3) >> 2 > READ_BACK_ROWS) {
		return false;
	}
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		if (t->cpuReads && t->addr == r->colorAddr && t->width == r->colorWidth && t->size == r->colorSize) {
			return true;
		}
	}
	return false;
}

// The pages of RDRAM [addr, addr + len): writes there wait for the GPU (rdpWaitFor), reads don't.
static void markWrites(struct N64* n, uint32_t addr, uint32_t len) {
	uint32_t const first = (addr & (RDRAM_SIZE - 1)) >> 12, last = ((addr + len - 1) & (RDRAM_SIZE - 1)) >> 12;
	for (uint32_t p = first;; p = (p + 1) & ((RDRAM_SIZE >> 12) - 1)) {
		n->pageFlags[p] |= PAGE_RDP_READS;
		if (p == last) {
			break;
		}
	}
}

// RDRAM [addr, addr + len) changed under the targets (but keep): their rows there load from it again.
static void forgetRows(struct Glr* g, uint32_t addr, uint32_t len, struct Target* keep) {
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		if (t == keep || !t->texture || !row || addr + len <= t->addr || addr >= t->addr + (uint32_t) t->loadedRows * row) {
			continue;
		}
		int const first = addr > t->addr ? (int) ((addr - t->addr) / row) : 0;
		t->loadedRows = first < t->loadedRows ? first : t->loadedRows;
	}
}

// Makes a target's texture at its width and height, replacing the old one, with undefined contents.
// Returns false if the GPU can't make it.
static bool allocate(struct Glr* g, struct Target* t, uint32_t width) {
	if (g->pass == t) {
		endPass(g);
	}
	dropTexture(g, t, t->texture);
	t->texture = gfxCreateTexture(g->device, &(struct GfxTextureInfo) { (int) width * t->scale, t->height * t->scale, GFX_FORMAT_RGBA8, targetUse(g), 1 });
	return t->texture != NULL;
}

// The depth the targets share made at least width by rows (the GPU's pixels), as a tiled GPU loads and
// stores all of it for each pass. A larger one replaces it and gets what the smaller one held. A new one
// starts at the far plane with its stencil clear.
static void depthSize(struct N64* n, struct Glr* g, uint32_t width, int rows) {
	if (g->depth && width <= g->depthWidth && rows <= g->depthRows) {
		return;
	}
	flushBatch(n, g);
	endPass(g);
	keepDepth(g, false);
	uint32_t const w = width > g->depthWidth ? width : g->depthWidth;
	int const h = rows > g->depthRows ? rows : g->depthRows;
	GfxTexture* fresh = gfxCreateTexture(g->device, &(struct GfxTextureInfo) { (int) w, h, GFX_FORMAT_DEPTH_STENCIL, GFX_TEXTURE_TARGET, 1 });
	GfxTexture* words = g->depthWords ? gfxCreateTexture(g->device, &(struct GfxTextureInfo) { (int) w, h, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_FETCHED, 1 })
	                                  : NULL;
	if (!fresh || (g->depthWords && !words)) {
		fprintf(stderr, "GPU renderer: no depth of %ux%d: %s\n", w, h, gfxError(g->device));
		gfxDestroyTexture(g->device, fresh);
		gfxDestroyTexture(g->device, words);
		return;
	}
	if (words) {
		// New words read as a cleared depth image until RDRAM's come in.
		gfxClearTexture(g->device, words, (const float[4]) { 0xFFFC, 0, 0, 0 });
		if (g->words) {
			gfxCopyTexture(g->device, words, 0, 0, g->words, 0, 0, (int) g->depthWidth, g->depthRows);
		}
		gfxDestroyTexture(g->device, g->words);
		g->words = words;
	}
	if (g->depth) {
		// Skip the copy if a clear is pending, since that clear is for the new one.
		if (!g->depthClear) {
			gfxCopyTexture(g->device, fresh, 0, 0, g->depth, 0, 0, (int) g->depthWidth, g->depthRows);
		}
		gfxDestroyTexture(g->device, g->depth);
	}
	g->depth = fresh, g->depthWidth = w, g->depthRows = h;
}

// Gives a target more rows (a multiple of 16) by replacing its texture with a taller one that keeps what
// the GPU has in the rows it had.
static void grow(struct N64* n, struct Glr* g, struct Target* t, int height) {
	flushBatch(n, g);
	if (g->pass == t) {
		endPass(g);
	}
	GfxTexture* const old = t->texture;
	int const w = (int) t->width * t->scale, h = t->height * t->scale;
	t->texture = NULL;
	t->height = height;
	if (allocate(g, t, t->width)) {
		gfxCopyTexture(g->device, t->texture, 0, 0, old, 0, 0, w, h);
		dropTexture(g, t, old);
	} else {
		t->texture = old, t->height = h / t->scale;
		return;
	}
	depthSize(n, g, t->width * (uint32_t) t->scale, height * t->scale);
}

// A 16-bit color image the GPU drew in (o) used again at another width (t, drawing nothing yet)
// whose rows at either width start and end at the same bytes: what o holds laid out in t on the
// GPU, as giving o back and loading t would, t then drawing what o drew. False where it can't.
static bool relayout(struct N64* n, struct Glr* g, struct Target* o, struct Target* t) {
	uint32_t const bytes = (uint32_t) o->loadedRows * o->width;
	if (o->addr != t->addr || o->size != 2 || t->size != 2 || o->width == t->width || t->dirtyTo > t->dirtyFrom || o->loadedRows < o->dirtyTo ||
	    o->packTo > o->packFrom || o->readSince ||
	    bytes % t->width || ((uint32_t) o->dirtyFrom * o->width) % t->width || ((uint32_t) o->dirtyTo * o->width) % t->width ||
	    bytes / t->width > TARGET_ROWS) {
		return false;
	}
	int const rows = (int) (bytes / t->width);
	if (rows > t->height) {
		grow(n, g, t, (rows + 15) & ~15);
	}
	int const params[4] = { (int) o->width, (int) t->width, o->scale, t->scale };
	keepTarget(g, t);
	blitInto(g, t->texture, (int) t->width, 0, rows, t->scale, 0, o->texture, params);
	t->loadedRows = rows > t->loadedRows ? rows : t->loadedRows;
	t->dirtyFrom = (int) ((uint32_t) o->dirtyFrom * o->width / t->width);
	t->dirtyTo = (int) ((uint32_t) o->dirtyTo * o->width / t->width);
	if (t->marked < t->dirtyTo) {
		markPages(n, t->addr, (uint32_t) t->dirtyTo * t->width * 2, true);
		t->marked = t->dirtyTo;
	}
	t->given = false;
	o->dirtyFrom = o->dirtyTo = 0;
	o->loadedRows = 0;
	o->marked = 0;
	o->packFrom = o->packTo = 0;
	return true;
}

// The target for a color image, its texture loaded from RDRAM (rows) when the GPU last gave its
// pixels back.
static struct Target* target(struct N64* n, struct Glr* g, uint32_t addr, uint32_t width, int size, int rows) {
	struct Target* t = NULL;
	for (int i = 0; i < TARGETS; ++i) {
		if (g->target[i].texture && g->target[i].addr == addr && g->target[i].width == width && g->target[i].size == size) {
			t = &g->target[i];
			break;
		}
	}
	rows = rows < 1 ? 1 : rows > TARGET_ROWS ? TARGET_ROWS : rows;
	int const height = (rows + 15) & ~15;
	if (!t) {
		t = &g->target[0];
		for (int i = 0; i < TARGETS; ++i) {
			if (!g->target[i].texture || g->target[i].used < t->used) {
				t = &g->target[i];
				if (!t->texture) {
					break;
				}
			}
		}
		if (t->texture) {
			flushBatch(n, g);
			if (t->dirtyTo > t->dirtyFrom) {
				writePixels(n, t, t->dirtyFrom, t->dirtyTo);
			}
		}
		t->height = height;
		t->scale = scaleFor(g, width);
		if (!allocate(g, t, width)) {
			fprintf(stderr, "GPU renderer: no color image of %ux%d: %s\n", width * (uint32_t) t->scale, height * t->scale, gfxError(g->device));
			t->dirtyFrom = t->dirtyTo = t->loadedRows = t->marked = 0;
			return NULL;
		}
		depthSize(n, g, width * (uint32_t) t->scale, height * t->scale);
		t->addr = addr, t->width = width, t->size = size;
		t->cpuReads = false;
		t->readSince = false;
		t->packFrom = t->packTo = 0;
		t->loadedRows = 0;
		t->dirtyFrom = t->dirtyTo = 0;
	} else if (height > t->height) {
		grow(n, g, t, height);
	}
	t->used = ++g->clock;
	// Another color image over these rows (the same address at another width, say): what it drew
	// goes back to RDRAM first, and both load again from there.
	uint32_t rowBytes = width * (size == 3 ? 4 : size == 1 ? 1 : 2), from = addr, to = addr + (uint32_t) rows * rowBytes;
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* o = &g->target[i];
		uint32_t oRow = o->width * (o->size == 3 ? 4 : o->size == 1 ? 1 : 2);
		if (o == t || !o->texture || o->dirtyTo <= o->dirtyFrom || o->addr + o->dirtyFrom * oRow >= to || from >= o->addr + o->dirtyTo * oRow) {
			continue;
		}
		flushBatch(n, g);
		if (relayout(n, g, o, t)) {
			continue;
		}
		writePixels(n, o, o->dirtyFrom, o->dirtyTo);
		o->dirtyFrom = o->dirtyTo = 0;
		o->loadedRows = 0;
		if (t->dirtyTo > t->dirtyFrom) {
			writePixels(n, t, t->dirtyFrom, t->dirtyTo);
			t->dirtyFrom = t->dirtyTo = 0;
		}
		t->loadedRows = 0;
	}
	// A CPU write above what the GPU drew forgets the rows from there down (forgetRows), the drawn ones too.
	// Only the GPU has those, so the rows around them load and they stay. All of them now, or the range drawn
	// would grow over rows that are out of date and take them back to RDRAM.
	bool const drawn = t->dirtyTo > t->dirtyFrom && t->dirtyTo > t->loadedRows;
	rows = drawn && rows < t->dirtyTo ? t->dirtyTo : rows;
	if (rows > t->loadedRows) {
		int const above = drawn ? t->dirtyFrom : rows, below = drawn ? t->dirtyTo : rows;
		if (above > t->loadedRows) {
			loadPixels(n, g, t, t->loadedRows, above);
		}
		if (rows > below) {
			loadPixels(n, g, t, below, rows);
		}
		t->loadedRows = rows;
	}
	return t;
}

// The GPU's rows from to to - 1 back to RDRAM, as the RDP would store them (16-bit pixels fully
// covered).
static void writePixels(struct N64* n, struct Target* t, int from, int to) {
	struct Glr* g = n->glr;
	uint32_t bytes = t->size == 3 ? 4 : t->size == 1 ? 1 : 2;
	uint32_t start = t->addr + (uint32_t) from * t->width * bytes;
	// First, as it may give back another target's rows (through g->image).
	n64RdramWrite(n, start & (RDRAM_SIZE - 1), (uint32_t) (to - from) * t->width * bytes);
	forgetRows(g, start, (uint32_t) (to - from) * t->width * bytes, t);
	GfxTexture* source = t->texture;
	if (t->scale > 1) {
		blitRows(g, t, from, to, false);
		source = g->native;
	}
	size_t const bytes4 = (size_t) t->width * (size_t) (to - from) * 4;
	GfxReadback* r = readbackOf(g, bytes4);
	const void* pixels = NULL;
	if (r) {
		gfxReadTexture(g->device, r, source, 0, from, (int) t->width, to - from);
		pixels = gfxReadbackWait(g->device, r);
	}
	n->stats.glRows += (uint64_t) (to - from);
	// Older pixels on their way back would undo these.
	t->packFrom = t->packTo = 0;
	if (pixels) {
		// Copy them out in one pass first, because the mapping may be uncached.
		memcpy(g->image, pixels, bytes4);
		storePixels(n, t, from, to, g->image);
	}
}

// Rows from to to - 1 of what the GPU drew (image, bottom row first) into RDRAM, as the RDP would store
// them: 16-bit pixels fully covered, or with the coverage model, the coverage the GPU kept.
static void storePixels(struct N64* n, struct Target* t, int from, int to, const uint32_t* image) {
	// 16-bit pixels not wrapping past RDRAM's end: in one run.
	uint32_t const start = t->addr + (uint32_t) from * t->width * 2, count = (uint32_t) (to - from) * t->width;
	if (n->glr->cover) {
		// With the coverage model the drawn pixels go back with their coverage: the alpha bit of a 16-bit
		// pixel above its two hidden bits, or the top 3 bits of a 32-bit pixel's alpha.
		for (int y = from; y < to; ++y) {
			for (uint32_t x = 0; x < t->width; ++x) {
				uint32_t const c = image[(y - from) * t->width + x], i = y * t->width + x, cvg = c >> 29;
				if (!(c & (uint32_t) COVER_DRAWN << 24)) {
					continue;
				}
				int const r = c & 255, gr = (c >> 8) & 255, b = (c >> 16) & 255;
				if (t->size == 3) {
					uint8_t* p = &n->rdram[(t->addr + i * 4) & (RDRAM_SIZE - 4)];
					p[0] = (uint8_t) r, p[1] = (uint8_t) gr, p[2] = (uint8_t) b, p[3] = (uint8_t) (cvg << 5);
				} else if (t->size == 2) {
					uint32_t a = (t->addr + i * 2) & (RDRAM_SIZE - 2);
					uint16_t v = (uint16_t) ((r >> 3) << 11 | (gr >> 3) << 6 | (b >> 3) << 1 | cvg >> 2);
					n->rdram[a] = (uint8_t) (v >> 8), n->rdram[a + 1] = (uint8_t) v;
					n->hidden[a >> 1] = (uint8_t) (cvg & 3);
				} else {
					n->rdram[(t->addr + i) & (RDRAM_SIZE - 1)] = (uint8_t) r;
				}
			}
		}
		return;
	}
	if (t->size == 2 && !(t->addr & 1) && start + count * 2 <= RDRAM_SIZE && start >= t->addr) {
		uint8_t* dst = &n->rdram[start];
		uint8_t* hidden = &n->hidden[start >> 1];
		for (uint32_t k = 0; k < count; ++k) {
			uint32_t const c = image[k];
			if (!(c >> 24)) {
				continue;
			}
			bool const kept = (c >> 24) == 1;
			uint32_t const v = (c & 0xF8) << 8 | (c >> 5 & 0x7C0) | (c >> 18 & 0x3E) | (kept ? dst[2 * k + 1] & 1 : 1);
			dst[2 * k] = (uint8_t) (v >> 8), dst[2 * k + 1] = (uint8_t) v;
			hidden[k] = kept ? hidden[k] : 3;
		}
		return;
	}
	for (int y = from; y < to; ++y) {
		for (uint32_t x = 0; x < t->width; ++x) {
			uint32_t c = image[(y - from) * t->width + x], i = y * t->width + x;
			if (!(c >> 24)) {
				continue;
			}
			int r = c & 255, gr = (c >> 8) & 255, b = (c >> 16) & 255;
			// Alpha 1: drawn keeping coverage (markSaved), the coverage RDRAM has stays.
			bool const kept = (c >> 24) == 1;
			if (t->size == 3) {
				uint8_t* p = &n->rdram[(t->addr + i * 4) & (RDRAM_SIZE - 4)];
				p[0] = (uint8_t) r, p[1] = (uint8_t) gr, p[2] = (uint8_t) b, p[3] = kept ? p[3] : 0xE0;
			} else if (t->size == 2) {
				uint32_t a = (t->addr + i * 2) & (RDRAM_SIZE - 2);
				uint16_t v = (uint16_t) ((r >> 3) << 11 | (gr >> 3) << 6 | (b >> 3) << 1 | (kept ? n->rdram[a + 1] & 1 : 1));
				n->rdram[a] = (uint8_t) (v >> 8), n->rdram[a + 1] = (uint8_t) v;
				n->hidden[a >> 1] = kept ? n->hidden[a >> 1] : 3;
			} else {
				n->rdram[(t->addr + i) & (RDRAM_SIZE - 1)] = (uint8_t) r;
			}
		}
	}
}

// ---- Textures

static uint64_t hashBytes(uint64_t h, const uint8_t* p, size_t len) {
	for (size_t i = 0; i < len; ++i) {
		h = (h ^ p[i]) * 0x100000001B3ull;
	}
	return h;
}

static uint64_t mix(uint64_t h, const uint8_t* tmem, uint32_t at) {
	uint64_t v;
	memcpy(&v, &tmem[at & 0xFF8], 8);
	h = (h ^ v) * 0x100000001B3ull;
	return h ^ (h >> 29);
}

// TMEM from byte from, len bytes (wrapping), eight at a time in four lanes.
static uint64_t hashTmem(uint64_t h, const uint8_t* tmem, uint32_t from, uint32_t len) {
	uint64_t a = h, b = h ^ 1, c = h ^ 2, d = h ^ 3;
	uint32_t i = 0;
	for (; i + 32 <= len; i += 32) {
		a = mix(a, tmem, from + i), b = mix(b, tmem, from + i + 8);
		c = mix(c, tmem, from + i + 16), d = mix(d, tmem, from + i + 24);
	}
	for (; i < len; i += 8) {
		a = mix(a, tmem, from + i);
	}
	return ((((a * 0x100000001B3ull) ^ b) * 0x100000001B3ull ^ c) * 0x100000001B3ull ^ d) * 0x100000001B3ull;
}

// The texture for a tile: its texels (as many as its mask or clamp reaches) decoded from TMEM,
// found again by what they were made from.
static struct Texture* texture(struct N64* n, struct Glr* g, struct RDP* r, int index, bool convert, int* width, int* height) {
	const struct Tile* t = &r->tile[index & 7];
	uint32_t tlutMode = (uint32_t) (r->otherModes >> 46) & 3;
	struct Texture* known = g->tileTexture[index & 7];
	if (!convert && known && known->texture && g->tileGen[index & 7] == r->tmemGen && g->tileTlut[index & 7] == tlutMode) {
		*width = known->width, *height = known->height;
		known->used = ++g->clock;
		return known;
	}
	int w = t->maskS ? 1 << t->maskS : ((t->sh - t->sl) >> 2) + 1;
	int h = t->maskT ? 1 << t->maskT : ((t->th - t->tl) >> 2) + 1;
	w = w < 1 ? 1 : w > 1024 ? 1024 : w;
	h = h < 1 ? 1 : h > 1024 ? 1024 : h;
	// What the texels are decoded from (the tile's position, wrapping and clamping are the shader's,
	// so a scrolling tile keeps its texture).
	int decode[5] = { t->format, t->size, t->line, t->tmem, t->palette };
	uint64_t key = hashBytes(0xCBF29CE484222325ull, (const uint8_t*) decode, sizeof(decode));
	key = hashBytes(key, (const uint8_t*) &w, sizeof(w));
	key = hashBytes(key, (const uint8_t*) &h, sizeof(h));
	uint64_t tlut = (r->otherModes >> 46) & 3;
	key = hashBytes(key, (const uint8_t*) &tlut, sizeof(tlut));
	if (convert) {
		int k[4] = { r->k0, r->k1, r->k2, r->k3 };
		key = hashBytes(key, (const uint8_t*) k, sizeof(k));
	}
	// The bytes the tile's texels come from: its lines (both halves for 32-bit and YUV texels) and
	// for color-indexed ones the palette.
	uint32_t from = (uint32_t) t->tmem * 8, len = (uint32_t) (t->line ? t->line : 1) * 8 * (uint32_t) h;
	len = len > 0x1000 ? 0x1000 : len;
	key = hashTmem(key, r->tmem, from, len);
	if (t->size >= 2 && (t->size == 3 || t->format == 1)) {
		key = hashTmem(key, r->tmem, from | 0x800, len);
	}
	if ((r->otherModes >> 47) & 1) {
		key = t->size == 0 ? hashTmem(key, r->tmem, 0x800 + (uint32_t) t->palette * 128, 128) : hashTmem(key, r->tmem, 0x800, 0x800);
	}
	*width = w, *height = h;
	int* bucket = &g->textureBucket[key & (TEXTURE_BUCKETS - 1)];
	for (int i = *bucket; i; i = g->textures[i - 1].next) {
		struct Texture* x = &g->textures[i - 1];
		if (x->hash == key) {
			x->used = ++g->clock;
			g->tileTexture[index & 7] = x, g->tileGen[index & 7] = r->tmemGen, g->tileTlut[index & 7] = tlutMode;
			return x;
		}
	}
	// A new texture: in an unused slot or the one used longest ago of the next 32 on, taken out of
	// its bucket.
	struct Texture* slot = &g->textures[g->textureHand];
	for (int i = 0; i < 32; ++i) {
		struct Texture* x = &g->textures[(g->textureHand + i) & (TEXTURES - 1)];
		if (!x->texture || x->used < slot->used) {
			slot = x;
			if (!x->texture) {
				break;
			}
		}
	}
	g->textureHand = (int) (slot - g->textures + 1) & (TEXTURES - 1);
	if (slot->texture) {
		int self = (int) (slot - g->textures) + 1;
		for (int* link = &g->textureBucket[slot->hash & (TEXTURE_BUCKETS - 1)]; *link; link = &g->textures[*link - 1].next) {
			if (*link == self) {
				*link = slot->next;
				break;
			}
		}
	}
	// The slot may be in the batch waiting to be drawn.
	for (int k = 0; k < LEVELS; ++k) {
		if (g->batchCount && g->state.texture[k] == slot) {
			flushBatch(n, g);
			break;
		}
	}
	// A row's texels depend on it through its TMEM address (line * 8 bytes a row, wrapping at 4 KiB, or
	// 2 KiB for the halves 32-bit and YUV texels use) and whether it is odd: rows repeat after that.
	uint32_t wrap = t->size == 3 || (t->size == 2 && t->format == 1) ? 0x800 : 0x1000, common = wrap;
	for (uint32_t x = (uint32_t) t->line * 8 % wrap, y = wrap; y;) {
		uint32_t z = x % y;
		x = y, y = z;
		common = x;
	}
	int period = (int) (wrap / common);
	period += period & 1;
	// 4-, 8- and 16-bit texels: a column a line's texels twice on is the row two on.
	int fold = wrap == 0x1000 && t->line ? t->line * 16 * 2 >> t->size : 0;
	int cols = fold && fold < w ? fold : w;
	fold = cols < w ? fold : 0;
	int need = fold ? h + 2 * ((w - 1) / fold) : h;
	int rows = period < need ? period : need;
	// Larger than TMEM's texels for even and odd rows: those instead.
	int total = 0x2000 >> t->size, line = t->line * 16 >> t->size;
	if (wrap == 0x1000 && cols * rows > 2 * total) {
		fold = -line, period = total, cols = 64, rows = 2 * total / 64;
	}
	bool same = slot->texture && slot->cols == cols && slot->rows == rows;
	uint32_t* pixels = malloc((size_t) cols * rows * 4);
	if (!pixels) {
		return NULL;
	}
	if (fold < 0) {
		uint32_t* both = malloc((size_t) total * 2 * 4);
		if (!both) {
			free(pixels);
			return NULL;
		}
		rdpTileImage(r, index, total, 2, convert, both);
		for (int i = 0; i < total; ++i) {
			pixels[i] = both[i], pixels[total + i] = both[total + ((i - line) & (total - 1))];
		}
		free(both);
	} else {
		rdpTileImage(r, index, cols, rows, convert, pixels);
	}
	++n->stats.glTextures;
	if (!same) {
		// The old texture is freed once the GPU is done with it.
		gfxDestroyTexture(g->device, slot->texture);
		slot->texture = gfxCreateTexture(g->device, &(struct GfxTextureInfo) { cols, rows, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED, 1 });
	}
	// At the same size the texels are replaced in place, with no new storage.
	if (slot->texture) {
		gfxUploadTexture(g->device, slot->texture, 0, 0, cols, rows, pixels, 0);
	}
	free(pixels);
	if (!slot->texture) {
		return NULL;
	}
	slot->hash = key, slot->width = w, slot->height = h, slot->period = fold < 0 ? period : rows < need ? rows : 0, slot->fold = fold, slot->cols = cols, slot->rows = rows, slot->used = ++g->clock;
	slot->next = *bucket, *bucket = (int) (slot - g->textures) + 1;
	g->tileTexture[index & 7] = slot, g->tileGen[index & 7] = r->tmemGen, g->tileTlut[index & 7] = tlutMode;
	return slot;
}

// ---- Drawing

// FLE: whether the GPU's sampler wraps a tile's texture as the RDP does on both axes: the texture all
// the tile's rows (none repeated by TMEM), and each axis clamped to it (no mask) or wrapping over it
// unclamped, or clamped exactly where it wraps.
static bool gpuSamples(const struct Tile* t, const struct Texture* x) {
	bool const s = !t->maskS || !(t->cmS & 2) || ((t->sh - t->sl) >> 2) + 1 == 1 << t->maskS;
	bool const tt = !t->maskT || !(t->cmT & 2) || ((t->th - t->tl) >> 2) + 1 == 1 << t->maskT;
	return !x->period && !x->fold && s && tt;
}

// How a tile's texture is sampled. Normally the shader does the RDP's addressing (nearest, clamped). For
// FLE's tiles the GPU's sampler wraps (repeat, mirrored or clamped on each axis) and filters instead.
static struct GfxSampler samplerFor(const int* tile) {
	if (!tile[11]) {
		return (struct GfxSampler) { 0 };
	}
	return (struct GfxSampler) { (uint8_t) (tile[10] ? GFX_LINEAR : GFX_NEAREST),
		                         (uint8_t) (!tile[8] || (tile[6] & 2) ? GFX_CLAMP : tile[6] & 1 ? GFX_MIRROR : GFX_REPEAT),
		                         (uint8_t) (!tile[9] || (tile[7] & 2) ? GFX_CLAMP : tile[7] & 1 ? GFX_MIRROR : GFX_REPEAT) };
}

static void colorOf(const struct Color* c, float* out) {
	out[0] = c->r / 255.0f, out[1] = c->g / 255.0f, out[2] = c->b / 255.0f, out[3] = c->a / 255.0f;
}

// Clears all of the depth's stencil (the decals' marks) in two halves, because Mali's driver also clears
// the depth when a stencil clear covers the whole buffer.
static void clearStencil(struct Glr* g) {
	endPass(g);
	keepDepth(g, g->depthClear);
	// The pass covers all of the depth, so it can do the pending depth clear too.
	struct GfxPass const pass = { .depth = { g->depth, g->depthClear ? GFX_CLEAR : GFX_LOAD, false, { DEPTH_CLEARED, 0 } } };
	g->depthClear = false;
	gfxBeginPass(g->device, &pass);
	static const float zero[4] = { 0 };
	int const half = g->depthRows / 2;
	gfxClearRect(g->device, GFX_CLEAR_STENCIL, 0, 0, (int) g->depthWidth, half, zero);
	gfxClearRect(g->device, GFX_CLEAR_STENCIL, 0, half, (int) g->depthWidth, g->depthRows - half, zero);
	gfxEndPass(g->device);
}

static void flushBatch(struct N64* n, struct Glr* g) {
	if (!g->batchCount || !g->stateSet) {
		g->batchCount = 0;
		return;
	}
	GfxDevice* d = g->device;
	struct DrawState* s = &g->state;
	struct Target* t = s->target;
	int const k = t->scale;
	// The decal's marks need a stencil value no earlier batch left.
	if (s->decal && ++g->stencilRef > 255) {
		clearStencil(g);
		g->stencilRef = 1;
	}
	// Stream the vertices and the uniforms for this batch alone.
	size_t const bytes = (size_t) g->batchCount * (size_t) g->vertexFloats * 4;
	GfxRef vertices, uniforms;
	void* to = gfxStream(d, bytes, 16, &vertices);
	struct DrawUniforms* u = to ? gfxStream(d, sizeof *u, 16, &uniforms) : NULL;
	if (!u) {
		g->batchCount = 0;
		return;
	}
	memcpy(to, g->batch, bytes);
	memset(u, 0, sizeof *u);
	memcpy(u->prim, s->prim, sizeof u->prim), memcpy(u->env, s->env, sizeof u->env), memcpy(u->fog, s->fog, sizeof u->fog);
	memcpy(u->blend, s->blend, sizeof u->blend), memcpy(u->lastCombined, s->lastCombined, sizeof u->lastCombined);
	u->size[0] = (float) t->width, u->size[1] = (float) TARGET_ROWS;
	memcpy(u->k, s->k, sizeof u->k);
	u->primLod = s->primLod, u->primDepth = s->primDepth;
	u->persp = s->persp, u->scale = k;
	u->cover[0] = s->cover[0], u->cover[1] = s->cover[1];
	memcpy(u->key, s->key, sizeof u->key);
	for (int l = 0; l < LEVELS; ++l) {
		if (s->texture[l]) {
			memcpy(u->tile[3 * l], s->tile[l], sizeof s->tile[l]);
			int32_t const image[4] = { s->texture[l]->width, s->texture[l]->height, s->texture[l]->fold, s->texture[l]->period };
			memcpy(u->image[l], image, sizeof image);
		}
	}
	passInto(g, t);
	gfxScissor(d, s->scissor[0] * k, s->scissor[1] * k, (s->scissor[2] - s->scissor[0]) * k, (s->scissor[3] - s->scissor[1]) * k);
	// The RDP passes what is in front (for decals, what is no farther, within the depth slope), and
	// anything over a cleared depth.
	struct GfxState st = { 0 };
	vertexState(g, &st);
	int const depth = s->depthLess ? 3 : s->depthTest ? 1 : s->depthWrite ? 2 : 0;
	st.depthTest = depth != 0;
	st.depthCompare = depth == 1 ? GFX_LESS_EQUAL : depth == 3 ? GFX_LESS : GFX_ALWAYS;
	st.depthWrite = depth != 0 && s->depthWrite;
	st.depthBias = s->decal;
	int const blend = s->blendOn ? s->blendB : s->memoryFirst ? 3 + s->memoryFirst : -1;
	if (blend >= 0) {
		st.blend = true, st.colorOp = st.alphaOp = GFX_ADD;
		st.colorSrc = st.alphaSrc = st.alphaDst = GFX_ONE;
		st.colorDst = blend == 4 ? GFX_SRC_ALPHA : blend == 5 ? GFX_CONSTANT_ALPHA : blend == 0 ? GFX_ONE_MINUS_SRC_ALPHA : blend == 3 ? GFX_ZERO : GFX_ONE;
	}
	if (blend == 6) {
		st.colorSrc = st.alphaSrc = GFX_ZERO;
	}
	if (blend == 5) {
		gfxBlendColor(d, (const float[4]) { 0, 0, 0, s->blendConstant });
	}
	st.noWrite = s->depthOnly ? 15 : s->coverageSave ? GFX_NO_ALPHA : 0;
	depthState(g, s->anyFlags[3] << 4, &st);
	// Use the key's own program once gfx has made its pipeline for this state, and ask for the pipeline
	// now if it hasn't been asked for. Until then the program for any key draws.
	GfxProgram* program = NULL;
	struct Program* p = s->program;
	if (p) {
		memcpy(st.specs, p->specs, sizeof p->specs);
		st.specs[5] = g->variant;
		st.noFetch = !readsMemory(p->key.modes, p->key.flags);
		program = drawProgram(g, p->key.modes, false);
		if (!g->wait && !gfxPrepared(d, program, &st, layoutOf(g))) {
			gfxPrepare(d, program, &st, layoutOf(g));
			program = NULL;
		}
	}
	if (!program) {
		struct GfxState all = st;
		memset(all.specs, 0, sizeof all.specs);
		all.specs[5] = g->variant | 1;
		all.noFetch = false;
		program = drawProgram(g, 0, true);
		// The program for any key takes a slow GPU's driver seconds to make, a key's own a fraction of one.
		// Vulkan makes that one here while the other is made in the background.
		if (p && g->vulkan && !gfxPrepared(d, program, &all, layoutOf(g))) {
			gfxPrepare(d, program, &all, layoutOf(g));
			program = drawProgram(g, p->key.modes, false);
		} else {
			st = all;
		}
	}
	uint32_t const key[8] = { s->anyKey[0], s->anyKey[1], s->anyKey[2], s->anyKey[3], s->anyFlags[0], s->anyFlags[1], s->anyFlags[2], s->anyFlags[3] };
	gfxUse(d, program, &st);
	gfxBindBuffer(d, BIND_UNIFORMS, uniforms, sizeof *u);
	for (int l = 0; l < LEVELS; ++l) {
		if (s->texture[l]) {
			gfxBindTexture(d, l, s->texture[l]->texture, samplerFor(s->tile[l]));
		}
	}
	gfxConstants(d, key, sizeof key);
	gfxBindVertices(d, vertices);
	if (s->decal) {
		// The RDP's decal mode passes only what is within the depth slope either way (rdp.c, z mode 3).
		// First the pixels no more than that in front are marked, then those no more than that behind are
		// drawn.
		struct GfxState mark = st;
		mark.noWrite = 15, mark.depthWrite = false, mark.depthCompare = GFX_GREATER_EQUAL;
		mark.stencil = true, mark.stencilCompare = GFX_ALWAYS, mark.stencilPass = GFX_REPLACE, mark.stencilRead = mark.stencilWrite = 0xFF;
		gfxUse(d, program, &mark);
		gfxConstants(d, key, sizeof key);
		gfxStencilReference(d, g->stencilRef);
		gfxDepthBias(d, 1.0f, (float) k);
		gfxDraw(d, g->batchCount, 0);
		struct GfxState draw = st;
		draw.depthCompare = GFX_LESS_EQUAL;
		draw.stencil = true, draw.stencilCompare = GFX_EQUAL, draw.stencilRead = draw.stencilWrite = 0xFF;
		gfxUse(d, program, &draw);
		gfxConstants(d, key, sizeof key);
		gfxStencilReference(d, g->stencilRef);
		gfxDepthBias(d, -1.0f, (float) -k);
		gfxDraw(d, g->batchCount, 0);
	} else {
		gfxDraw(d, g->batchCount, 0);
	}
	if (s->coverageSave) {
		// Draw the batch again, marking its pixels 1 in alpha where nothing drew them yet. They go back
		// to RDRAM keeping the coverage there.
		struct GfxState mark = { 0 };
		vertexState(g, &mark);
		mark.noTargets = g->depthWords ? 2 : 0;
		mark.depthTest = depth != 0, mark.depthCompare = s->depthTest ? GFX_LESS_EQUAL : st.depthCompare;
		mark.blend = true, mark.colorSrc = GFX_ZERO, mark.colorDst = GFX_ONE, mark.colorOp = GFX_ADD;
		mark.alphaSrc = mark.alphaDst = GFX_ONE, mark.alphaOp = GFX_MAX;
		mark.noWrite = GFX_NO_RED | GFX_NO_GREEN | GFX_NO_BLUE;
		mark.specs[0] = 3;
		gfxUse(d, g->mark, &mark);
		gfxDraw(d, g->batchCount, 0);
	}
	++n->stats.glBatches;
	g->batchCount = 0;
}

// The state a primitive draws with, from the RDP's; the batch so far goes first when it differs.
static bool drawRows(struct N64* n, struct Glr* g, struct RDP* r, int rows, int y0, int y1);

// depth: 0 none, 1 the primitive's depth or its corners', 2 the primitive's (rectangles).
// mask: the primitive is a triangle whose edges decide its samples (otherwise all samples are in).
static bool drawState(struct N64* n, struct Glr* g, struct RDP* r, bool textured, bool shaded, int depth, int tile, bool persp, bool mask,
                      int y0, int y1) {
	if (r->colorSize < 1) {
		return false;
	}
	// No command but primitives since the last: the same state.
	int primitive = textured | shaded << 1 | (depth != 0) << 2 | tile << 3 | persp << 6 | r->maxLevel << 7 | (depth == 2) << 10 | mask << 11;
	if (g->fastValid && g->stateSet && g->fastGen == r->stateGen && g->fastKey == primitive &&
	    (y1 < g->fastRows ? y1 : g->fastRows) <= g->state.target->loadedRows && g->state.target->dirtyTo <= g->state.target->loadedRows) {
		return drawRows(n, g, r, g->fastRows, y0, y1);
	}
	struct DrawState s;
	memset(&s, 0, sizeof(s));
	int rows = (r->scissorY1 + 3) >> 2;
	rows = rows < 1 ? 1 : rows > TARGET_ROWS ? TARGET_ROWS : rows;
	// Into the depth image: the GPU's depth, which the color images share, through the last of them.
	if (g->depthImage && !g->stateSet) {
		return false;
	}
	if (!g->depthImage && g->stateSet && g->state.target && (g->state.target->addr != r->colorAddr || g->state.target->width != r->colorWidth)) {
		flushBatch(n, g);
	}
	// The image's rows down to the primitive's (a scissor can reach past the image, into the next).
	s.target = g->depthImage ? g->state.target : target(n, g, r->colorAddr, r->colorWidth, r->colorSize, y1 < rows ? y1 : rows);
	if (!s.target) {
		return false;
	}
	int cycleType = r->cycleType;
	uint32_t modes = (uint32_t) cycleType | (r->alphaCompare ? MODE_ALPHA_COMPARE : 0) | (textured ? MODE_TEXTURED : 0) | (shaded ? MODE_SHADED : 0);
	int lastCycle = cycleType == 1 ? 1 : 0;
	const uint8_t* first = r->blendSel[0], * last = r->blendSel[lastCycle];
	modes |= (uint32_t) (first[0] | first[1] << 2 | first[2] << 4 | first[3] << 6) << 8;
	modes |= (uint32_t) (last[0] | last[1] << 2 | last[2] << 4 | last[3] << 6) << 16;
	bool blendMemory = last[2] == 1 && last[0] != 1, memoryFirst = last[0] == 1 && last[2] != 1;
	s.readsImage = r->imageRead || first[0] == 1 || first[2] == 1 || last[0] == 1 || last[2] == 1;
	s.blendOn = cycleType < 2 && r->forceBlend && blendMemory;
	s.blendB = last[3];
	if (cycleType < 2 && last[0] == 1 && last[2] == 1 && last[3] == 0) {
		// Memory both ways, blending or not: the pixel stays as it was (a 1996 jet-ski racer's menu
		// boxes, which only mark coverage, came out black where the GPU blends).
		s.memoryFirst = 3;
	} else if (cycleType < 2 && r->forceBlend && memoryFirst) {
		s.memoryFirst = last[1] == 1 || last[1] == 3 ? 2 : 1;
		s.blendConstant = last[1] == 1 ? (r->fog.a >> 3) / 32.0f : 0;
		modes |= MODE_BLEND_MEMORY_FIRST | (s.memoryFirst == 2 ? MODE_BLEND_CONSTANT : 0);
	} else if (cycleType < 2 && r->forceBlend && !blendMemory) {
		modes |= MODE_BLEND_COLOR;
	}
	if (s.blendOn) {
		modes |= MODE_BLEND;
	}
	if (g->fetch) {
		// The shader blends.
		s.blendOn = false, s.memoryFirst = 0, s.blendConstant = 0;
	}
	// The dither where the shader makes the image's color, or the GPU blends into a 16-bit image.
	if (cycleType < 2 && r->ditherRgb < 3 && (g->fetch || (!(modes & MODE_BLEND_MEMORY_FIRST) && (!(modes & MODE_BLEND) || r->colorSize == 2)))) {
		modes |= MODE_DITHER | (r->ditherRgb == 1 ? MODE_BAYER : 0) | (r->ditherRgb == 2 ? MODE_NOISE : 0) | (r->colorSize == 2 ? MODE_IMAGE16 : 0);
	}
	if (g->fetch && r->colorSize == 2) {
		modes |= MODE_IMAGE16;
	}
	if (depth && (r->zPrim || depth == 2) && !g->depthImage) {
		modes |= MODE_PRIM_DEPTH;
	}
	// The coverage model. Cycle types 0 and 1 follow the RDP's rules, and copies keep their texels' alpha
	// as coverage.
	uint32_t cover = 0;
	if (g->cover && cycleType < 3) {
		cover = CVG_ON;
		if (cycleType < 2) {
			cover |= (mask ? CVG_MASK : 0) | (r->antialias ? CVG_AA : 0) | (uint32_t) r->cvgDest * CVG_DEST | (r->colorOnCvg ? CVG_COLOR_ON : 0) |
			         (r->imageRead ? CVG_IMAGE_READ : 0) | (r->forceBlend ? CVG_FORCE_BLEND : 0) | (r->cvgTimesAlpha ? CVG_TIMES_ALPHA : 0) |
			         (r->cvgAlpha ? CVG_ALPHA : 0);
			// With the depth words the shader tests and writes depth as the RDP does.
			if (g->depthWords && r->zAddr) {
				cover |= (r->zCompare ? CVG_Z_COMPARE | (uint32_t) r->zMode * CVG_Z_MODE : 0) | (r->zUpdate ? CVG_Z_UPDATE : 0);
			}
		}
	} else {
		// With coverage times alpha and either antialiasing or colour only where the coverage wraps (over
		// a pixel already fully covered), a pixel with no coverage left gets nothing written (a 2001 3D
		// platformer's iris wipe).
		if (r->cvgTimesAlpha && (r->antialias || r->colorOnCvg)) {
			modes |= MODE_CVG_ALPHA;
		}
		// With coverage times alpha as well the alpha stays, because the VI's antialiasing smooths those
		// edges.
		if (r->cvgAlpha && !r->cvgTimesAlpha) {
			modes |= MODE_ALPHA_CVG;
		}
	}
	// The level of detail where the combiner reads its fraction or it picks the tiles.
	uint64_t m = r->otherModes, cmb = r->combine;
	bool lodTiles = textured && cycleType < 2 && ((m >> 48) & 1);
	bool lodRead = ((cmb >> 47) & 31) == 13 || ((cmb >> 41) & 7) == 0 || (cycleType == 1 && (((cmb >> 32) & 31) == 13 || ((cmb >> 18) & 7) == 0));
	uint32_t lod = textured && cycleType < 2 && (lodTiles || lodRead)
	                   ? 1 | (lodTiles ? 2 : 0) | (uint32_t) ((m >> 49) & 1) << 2 | (uint32_t) ((m >> 50) & 1) << 3 | (uint32_t) r->maxLevel << 4 |
	                         (uint32_t) (r->minLevel & 31) << 8
	                   : 0;
	if (cycleType < 2) {
		// Chroma keying, the next pixel's texel and mid-texel sampling, for draws that use them.
		bool const keyed = (m >> 40) & 1;
		lod |= (keyed ? LOD_KEY : 0) | (textured && rdpNextTexelUsed(r) ? LOD_NEXT : 0) | (textured && ((m >> 44) & 3) == 3 ? LOD_MID : 0);
		bool const twice = cycleType == 1;
		if (keyed || ((cmb >> 24) & 15) == 6 || ((cmb >> 32) & 31) == 6 || (twice && (((cmb >> 28) & 15) == 6 || ((cmb >> 47) & 31) == 6))) {
			for (int i = 0; i < 3; ++i) {
				s.key[0][i] = r->keyCenter[i] / 255.0f, s.key[1][i] = r->keyScale[i] / 255.0f, s.key[2][i] = r->keyWidth[i];
			}
		}
	}
	// The alpha dither applies when the shader blends and alpha isn't the coverage, or with the coverage
	// model when a blender cycle takes the shade's alpha, which it dithers too.
	bool const shadeAlpha = last[1] == 2 || (cycleType == 1 && first[1] == 2);
	uint32_t const alphaDither = g->fetch && cycleType < 2 && (!r->cvgAlpha || (cover && shadeAlpha)) ? (uint32_t) r->ditherAlpha : 3;
	struct ProgramKey key = { cycleType < 2 ? r->combine : 0, modes, lod, alphaDither | cover, r->alphaCompare && cycleType < 2 && ((r->otherModes >> 1) & 1) };
	// NULL when the renderer already keeps as many keys as it can. The program for any key draws it then.
	s.program = program(g, key);
	uint32_t const k[4] = { (uint32_t) (key.combine >> 32), (uint32_t) key.combine, key.modes, key.lod };
	uint32_t const f[4] = { readsCombined(key.combine, cycleType), key.flags & 3, key.compareNoise, key.flags >> 4 };
	memcpy(s.anyKey, k, sizeof(k));
	memcpy(s.anyFlags, f, sizeof(f));
	if (textured) {
		int const levels = lodTiles ? lodLevels(r->maxLevel, (m >> 50) & 1) : cycleType == 1 ? 2 : 1;
		for (int k = 0; k < levels; ++k) {
			// Without filtering a cycle converts its texels from YUV.
			int index = (tile + k) & 7, w, h;
			bool filter = k == 0 || cycleType != 1 ? cycleType >= 2 || ((r->otherModes >> 43) & 1) : (r->otherModes >> 42) & 1;
			s.texture[k] = texture(n, g, r, index, !filter, &w, &h);
			const struct Tile* t = &r->tile[index];
			bool bilinear = filter && ((r->otherModes >> 45) & 1) && cycleType < 2;
			int params[12] = { t->shiftS, t->shiftT, t->sl, t->tl, t->sh, t->th, t->cmS, t->cmT, t->maskS > 10 ? 10 : t->maskS, t->maskT > 10 ? 10 : t->maskT, bilinear,
			                   g->fle && s.texture[k] && gpuSamples(t, s.texture[k]) };
			memcpy(s.tile[k], params, sizeof(params));
		}
	}
	colorOf(&r->prim, s.prim), colorOf(&r->env, s.env), colorOf(&r->fog, s.fog), colorOf(&r->blend, s.blend);
	s.primLod = r->primLod / 255.0f;
	if (readsCombined(r->combine, cycleType)) {
		const int c[4] = { r->lastCombined.r, r->lastCombined.g, r->lastCombined.b, r->lastCombined.a };
		for (int i = 0; i < 4; ++i) {
			// rdp.c's clamp9, as the shader keeps a cycle's output.
			int v = c[i] & 0x1FF;
			s.lastCombined[i] = (v >= 0x180 ? 0 : v >= 0x100 ? 255 : v) / 255.0f;
		}
		g->chained = true;
	}
	s.k[0] = r->k4 / 255.0f, s.k[1] = r->k5 / 255.0f;
	s.primDepth = (float) r->primZ / 0x3FFFF;
	s.depthTest = depth && r->zCompare;
	s.depthWrite = depth && r->zUpdate;
	s.decal = s.depthTest && r->zMode == 3;
	// Outside decal mode a covered pixel passes only what is in front of it (no second pass over
	// one's own shadow, a 1998 American football game).
	s.depthLess = s.depthTest && r->zMode != 3;
	if (g->depthWords) {
		s.depthTest = s.depthWrite = s.decal = s.depthLess = false;
	}
	if (g->depthImage) {
		s.depthOnly = s.depthWrite = true;
		s.depthTest = s.decal = s.depthLess = s.blendOn = false;
		s.memoryFirst = 0;
	}
	s.persp = persp;
	s.coverageSave = ((r->otherModes >> 8) & 3) == 3 && !s.depthOnly && !s.decal && !g->cover;
	// The scissor in eighths of a pixel for the samples, at the target's scale and times 4096 like
	// draw.frag's edges.
	if (mask && g->cover) {
		s.cover[0] = (int32_t) (r->scissorX0 << 1) * s.target->scale * 4096, s.cover[1] = (int32_t) (r->scissorX1 << 1) * s.target->scale * 4096;
	}
	s.scissor[0] = r->scissorX0 >> 2, s.scissor[1] = r->scissorY0 >> 2;
	s.scissor[2] = (r->scissorX1 + 3) >> 2, s.scissor[3] = rows;
	if (s.scissor[2] <= s.scissor[0] || s.scissor[3] <= s.scissor[1]) {
		return false;
	}
	if (!g->stateSet || memcmp(&s, &g->state, sizeof(s))) {
		flushBatch(n, g);
		g->state = s;
		g->stateSet = true;
	}
	g->fastValid = true, g->fastGen = r->stateGen, g->fastKey = primitive, g->fastRows = rows;
	return drawRows(n, g, r, rows, y0, y1);
}

// A primitive's rows y0 to y1 - 1 in the state's target: they go back to RDRAM, their pages wait.
static bool drawRows(struct N64* n, struct Glr* g, struct RDP* r, int rows, int y0, int y1) {
	if (g->batchCount + 12 > BATCH_VERTICES) {
		flushBatch(n, g);
	}
	if (g->state.depthOnly) {
		return true;
	}
	struct Target* t = g->state.target;
	t->given = false;
	y0 = y0 < 0 ? 0 : y0;
	y1 = y1 > rows ? rows : y1;
	if (t->dirtyTo <= t->dirtyFrom) {
		t->dirtyFrom = y0, t->dirtyTo = y1;
	} else {
		t->dirtyFrom = y0 < t->dirtyFrom ? y0 : t->dirtyFrom;
		t->dirtyTo = y1 > t->dirtyTo ? y1 : t->dirtyTo;
	}
	// Reads and writes of the pages of the rows drawn wait for the GPU (rdpWaitFor).
	if (t->marked < t->dirtyTo) {
		markPages(n, r->colorAddr, (uint32_t) t->dirtyTo * r->colorWidth * (r->colorSize == 3 ? 4 : r->colorSize == 1 ? 1 : 2), true);
		t->marked = t->dirtyTo;
	}
	n->rdpPending = true;
	return true;
}

static void vertex(struct Glr* g, float x, float y, float z, float invW, const float* rgba, float s, float t) {
	float* v = &g->batch[g->batchCount++ * g->vertexFloats];
	v[0] = x, v[1] = y, v[2] = z, v[3] = invW;
	v[4] = rgba[0], v[5] = rgba[1], v[6] = rgba[2], v[7] = rgba[3];
	v[8] = s, v[9] = t;
	memcpy(&v[10], &g->seq, 4);
	memcpy(&v[11], &g->dz, 4);
	memcpy(&v[12], g->edge, sizeof g->edge);
	memcpy(&v[20], g->depthAt, sizeof g->depthAt);
	if (g->shadeWords) {
		memcpy(&v[4], g->shadeAt, 16);
		memcpy(&v[24], &g->shadeAt[4], 32);
	}
}

static int32_t signedBits(uint32_t v, int bits) {
	return (int32_t) (v << (32 - bits)) >> (32 - bits);
}

// The blender's shift of memory alpha as B (rdp.c shadePixel's blShiftB; A's is 0) for a primitive with
// depth slope dz. With depth compared, the image's slope is taken to be the primitive's own because the
// GPU's depth doesn't keep one, and then neither is shifted.
static int blendShift(const struct RDP* r, int dz) {
	int const enc = rdpDzEncode(r->zPrim ? r->primDz : dz);
	return r->zAddr && r->zCompare ? 0 : enc < 11 ? 4 : 15 - enc;
}

// Works out a triangle's edges for draw.frag's coverage (rdp.c span) from its command's first words, at
// the target's scale k. On sub-line j of a GPU pixel row y (4 y + j, counted at k times the RDP's quarter
// lines), each edge lies at A + (4 y + j) D, in 2^-15 of a GPU pixel, wrapping as the RDP's arithmetic
// does. A and D are in edge 0 and 1 for the major edge, 2 and 3 for the minor edge and 4 and 5 for the
// low edge. Edge 6 holds the first sub-line the triangle and the scissor share, with the one past the
// last from bit 16. Edge 7 holds the low edge's first sub-line, which edge is left (bit 16), the
// blender's shift (from bit 17) and rdpTriangleSteps' top bits (from bit 20).
static void coverEdges(struct Glr* g, const struct RDP* r, const uint64_t* w, int dz, int k) {
	int32_t const yl = signedBits((uint32_t) (w[0] >> 32) & 0x3FFF, 14), ym = signedBits((uint32_t) (w[0] >> 16) & 0x3FFF, 14);
	int32_t const yh = signedBits((uint32_t) w[0] & 0x3FFF, 14);
	uint32_t x0[3], dx[3];
	for (int e = 0; e < 3; ++e) {
		uint64_t const word = w[e == 0 ? 2 : e == 1 ? 3 : 1];
		x0[e] = (uint32_t) (signedBits((uint32_t) (word >> 32), 28) >> 1);
		dx[e] = (uint32_t) (signedBits((uint32_t) word >> 2, 28) >> 1);
	}
	uint32_t const K = (uint32_t) k, top = (uint32_t) (yh & ~3);
	g->edge[0] = (int32_t) (K * x0[0] - K * top * dx[0]), g->edge[1] = (int32_t) dx[0];
	g->edge[2] = (int32_t) (K * x0[1] - K * top * dx[1]), g->edge[3] = (int32_t) dx[1];
	g->edge[4] = (int32_t) (K * x0[2] - K * (uint32_t) ym * dx[2]), g->edge[5] = (int32_t) dx[2];
	int32_t const lo = yh > r->scissorY0 ? yh : r->scissorY0, hi = yl < r->scissorY1 ? yl : r->scissorY1;
	int32_t const first = lo * k, past = hi > lo ? hi * k : first, middle = ym * k < 0 ? 0 : ym * k > 0xFFFF ? 0xFFFF : ym * k;
	g->edge[6] = first | past << 16;
	g->edge[7] = middle | (int32_t) ((w[0] >> 55) & 1) << 16 | blendShift(r, dz) << 17 | (int32_t) (g->shadeTop << 20);
}

// The RDP's outline of a triangle as its sub-lines see it (its edges come from the command's first
// words), grown by how far a GPU pixel's samples reach and by eps in every direction. The samples lie
// right of and below the pixel's top-left corner, up to three quarters of the pixel away (s). Once grown,
// the outline holds the top-left corner of any pixel with a sample inside, and that corner is where
// triangle() has the GPU test the pixel. Returns up to 12 points (each edge moved out, long spikes cut
// off), or 0 for none. Without antialiasing only the corner itself is sampled (s is 0), and eps leaves that to
// draw.frag where the GPU's rasterizer would decide it otherwise. The spikes may reach over past the bounds: cutting
// each corner there makes a triangle three or four, and draw.frag drops the pixels outside anyway.
static int coverOutline(const uint64_t* w, float s, float eps, float over, float out[12][2]) {
	#define FIX(v) ((float) (int32_t) (v) / 65536.0f)
	float const y1 = (float) signedBits((uint32_t) w[0] & 0x3FFF, 14) / 4, y3 = (float) signedBits((uint32_t) (w[0] >> 32) & 0x3FFF, 14) / 4;
	float const ym = (float) signedBits((uint32_t) (w[0] >> 16) & 0x3FFF, 14) / 4, y2 = ym < y1 ? y1 : ym > y3 ? y3 : ym;
	if (!(y3 > y1)) {
		return 0;
	}
	float const xl = FIX(w[1] >> 32), isl = FIX(w[1]), xh = FIX(w[2] >> 32), ish = FIX(w[2]), xm = FIX(w[3] >> 32), ism = FIX(w[3]);
	#undef FIX
	// The major edge from the top row, the minor edge down to the middle, and the low edge from there.
	float const top = floorf(y1);
	float const p[6][2] = { { xh + (y1 - top) * ish, y1 }, { xm + (y1 - top) * ism, y1 }, { xm + (y2 - top) * ism, y2 },
		                    { xl + (y2 - ym) * isl, y2 },  { xl + (y3 - ym) * isl, y3 }, { xh + (y3 - top) * ish, y3 } };
	// Their convex hull, counterclockwise (x right, y up, positive area). A triangle's edges meet in three
	// points, give or take their rounding, which eps covers.
	float hull[12][2];
	int count = 0;
	float const near = eps * 0.125f;
	if (fabsf(p[0][0] - p[1][0]) < near && fabsf(p[2][0] - p[3][0]) < near && fabsf(p[4][0] - p[5][0]) < near) {
		float const area = (p[2][0] - p[0][0]) * (p[4][1] - p[0][1]) - (p[4][0] - p[0][0]) * (p[2][1] - p[0][1]);
		// Not a sliver, whose sharp corners the rounding moves far.
		if (fabsf(area) > y3 - y1 + fabsf(p[4][0] - p[0][0]) + fabsf(p[2][0] - p[0][0])) {
			memcpy(hull[0], p[0], sizeof hull[0]), memcpy(hull[1], p[area > 0 ? 2 : 4], sizeof hull[0]), memcpy(hull[2], p[area > 0 ? 4 : 2], sizeof hull[0]);
			count = 3;
		}
	}
	if (!count) {
		// Andrew's monotone chain.
		int order[6] = { 0, 1, 2, 3, 4, 5 };
		for (int i = 1; i < 6; ++i) {
			for (int j = i; j > 0 && (p[order[j]][0] < p[order[j - 1]][0] || (p[order[j]][0] == p[order[j - 1]][0] && p[order[j]][1] < p[order[j - 1]][1])); --j) {
				int const t = order[j];
				order[j] = order[j - 1], order[j - 1] = t;
			}
		}
		for (int pass = 0; pass < 2; ++pass) {
			int const start = count;
			for (int k = 0; k < 6; ++k) {
				const float* q = p[order[pass ? 5 - k : k]];
				while (count >= start + 2 &&
				       (hull[count - 1][0] - hull[count - 2][0]) * (q[1] - hull[count - 2][1]) - (hull[count - 1][1] - hull[count - 2][1]) * (q[0] - hull[count - 2][0]) <= 0) {
					--count;
				}
				hull[count][0] = q[0], hull[count][1] = q[1];
				++count;
			}
			--count;
		}
	}
	if (count < 3) {
		return 0;
	}
	// Move each edge out along its normal by the samples' reach, then find where the moved edges meet.
	float n[12][2], c[12];
	for (int i = 0; i < count; ++i) {
		const float* a = hull[i], * b = hull[(i + 1) % count];
		float const ex = b[0] - a[0], ey = b[1] - a[1], len = sqrtf(ex * ex + ey * ey);
		n[i][0] = len > 0 ? ey / len : 0, n[i][1] = len > 0 ? -ex / len : 0;
		c[i] = n[i][0] * a[0] + n[i][1] * a[1] + s * ((n[i][0] < 0 ? -n[i][0] : 0) + (n[i][1] < 0 ? -n[i][1] : 0)) + eps;
	}
	float grown[12][2];
	for (int i = 0; i < count; ++i) {
		int const prev = (i + count - 1) % count;
		float const det = n[prev][0] * n[i][1] - n[prev][1] * n[i][0];
		if (fabsf(det) > 1e-4f) {
			grown[i][0] = (c[prev] * n[i][1] - c[i] * n[prev][1]) / det, grown[i][1] = (n[prev][0] * c[i] - n[i][0] * c[prev]) / det;
		} else {
			grown[i][0] = hull[i][0] + n[i][0] * (c[i] - n[i][0] * hull[i][0] - n[i][1] * hull[i][1]);
			grown[i][1] = hull[i][1] + n[i][1] * (c[i] - n[i][0] * hull[i][0] - n[i][1] * hull[i][1]);
		}
	}
	// Cut off spikes past the grown bounds, one side of the box at a time.
	float lo[2] = { 1e9f, 1e9f }, hi[2] = { -1e9f, -1e9f }, from[2] = { 1e9f, 1e9f }, to[2] = { -1e9f, -1e9f };
	for (int i = 0; i < count; ++i) {
		for (int a = 0; a < 2; ++a) {
			lo[a] = hull[i][a] < lo[a] ? hull[i][a] : lo[a], hi[a] = hull[i][a] > hi[a] ? hull[i][a] : hi[a];
			from[a] = grown[i][a] < from[a] ? grown[i][a] : from[a], to[a] = grown[i][a] > to[a] ? grown[i][a] : to[a];
		}
	}
	for (int side = 0; side < 4; ++side) {
		int const a = side & 1;
		float const limit = side < 2 ? lo[a] - s - eps - over : hi[a] + eps + over;
		if (side < 2 ? from[a] >= limit : to[a] <= limit) {
			// Most triangles have none on this side.
			continue;
		}
		float kept[12][2];
		int kc = 0;
		for (int i = 0; i < count && kc < 11; ++i) {
			const float* u = grown[i], * v = grown[(i + 1) % count];
			bool const uIn = side < 2 ? u[a] >= limit : u[a] <= limit, vIn = side < 2 ? v[a] >= limit : v[a] <= limit;
			if (uIn) {
				kept[kc][0] = u[0], kept[kc][1] = u[1], ++kc;
			}
			if (uIn != vIn) {
				float const t = (limit - u[a]) / (v[a] - u[a]);
				kept[kc][0] = u[0] + t * (v[0] - u[0]), kept[kc][1] = u[1] + t * (v[1] - u[1]), ++kc;
			}
		}
		memcpy(grown, kept, sizeof kept);
		count = kc;
	}
	memcpy(out, grown, (size_t) count * sizeof *out);
	return count >= 3 ? count : 0;
}

// A rectangle from (x0, y0) to (x1, y1) in pixels, with texture coordinates at its corners.
static void rectangle(struct Glr* g, float x0, float y0, float x1, float y1, float z, const float* s, const float* t, bool flip) {
	static const float none[4] = { 0, 0, 0, 0 };
	float s00 = s[0], t00 = t[0], s10 = flip ? s[0] : s[1], t10 = flip ? t[1] : t[0];
	float s01 = flip ? s[1] : s[0], t01 = flip ? t[0] : t[1], s11 = s[1], t11 = t[1];
	vertex(g, x0, y0, z, 1, none, s00, t00);
	vertex(g, x1, y0, z, 1, none, s10, t10);
	vertex(g, x1, y1, z, 1, none, s11, t11);
	vertex(g, x0, y0, z, 1, none, s00, t00);
	vertex(g, x1, y1, z, 1, none, s11, t11);
	vertex(g, x0, y1, z, 1, none, s01, t01);
}


// The corners queued for RDP triangle w, the ones before them dropped (triangles that never came);
// NULL for a triangle without (from a microcode run on the RSP).
static const struct GlrCorners* queued(struct Glr* g, const uint64_t* w) {
	for (uint32_t i = g->queueRead; i != g->queueWrite && i - g->queueRead < 8; ++i) {
		const struct GlrCorners* q = &g->queue[i & (QUEUE - 1)];
		if (!memcmp(q->edges, w, sizeof(q->edges))) {
			g->queueRead = i + 1;
			return q;
		}
	}
	return NULL;
}

void glrQueue(struct N64* n, const struct GlrCorners* q) {
	if (!n->glr) {
		n->glr = glrCreate(n);
	}
	struct Glr* g = n->glr;
	if (!g) {
		return;
	}
	if (g->queueWrite - g->queueRead == QUEUE) {
		++g->queueRead;
	}
	g->queue[g->queueWrite++ & (QUEUE - 1)] = *q;
}

void glrSkip(struct N64* n, const uint64_t* w, int op) {
	if (op >= 0x08 && op <= 0x0F) {
		queued(n->glr, w);
	}
}

void glrQueueClear(struct N64* n) {
	if (n->glr) {
		n->glr->queueRead = n->glr->queueWrite;
	}
}

// The triangle grown past its edges the way the RDP's coverage reaches past them. A pixel's samples lie
// right of and below its top-left corner, which is where triangle() has the GPU test, so an edge facing
// up or left moves out by d and one facing down or right stays (the old growth down and right gave those
// pixels from the pixels' middles). Its corners' values are carried
// on (planar), as up to six points around: a corner sharper than 60 degrees cut off, so that every
// edge moves out its whole way (a single point there would move a long edge next to it by much
// less). 0 when it can't.
static int sealOutline(const struct GlrCorners* q, float d, float out[6][10]) {
	const float (*v)[10] = q->v;
	float const area = (v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) - (v[2][0] - v[0][0]) * (v[1][1] - v[0][1]);
	if (fabsf(area) < 1e-3f) {
		return 0;
	}
	// Each edge's outward normal, the edge from corner i to the next.
	float nx[3], ny[3];
	for (int i = 0; i < 3; ++i) {
		float const ex = v[(i + 1) % 3][0] - v[i][0], ey = v[(i + 1) % 3][1] - v[i][1], len = sqrtf(ex * ex + ey * ey);
		if (len < 1e-6f) {
			return 0;
		}
		nx[i] = (area > 0 ? ey : -ey) / len, ny[i] = (area > 0 ? -ex : ex) / len;
	}
	float o[3];
	for (int i = 0; i < 3; ++i) {
		o[i] = d * fminf(fmaxf(0.5f - 0.5f * (nx[i] + ny[i]), 0), 1);
	}
	int count = 0;
	for (int i = 0; i < 3; ++i) {
		int const p = (i + 2) % 3;
		float const dot = nx[p] * nx[i] + ny[p] * ny[i], det = nx[p] * ny[i] - ny[p] * nx[i];
		float at[2][2];
		int points = 1;
		if (dot >= -0.5f && fabsf(det) > 1e-3f) {
			// Where the two moved edges meet.
			at[0][0] = v[i][0] + (o[p] * ny[i] - o[i] * ny[p]) / det, at[0][1] = v[i][1] + (nx[p] * o[i] - nx[i] * o[p]) / det;
		} else if (dot >= -0.5f) {
			at[0][0] = v[i][0] + nx[i] * o[i], at[0][1] = v[i][1] + ny[i] * o[i];
		} else {
			at[0][0] = v[i][0] + nx[p] * o[p], at[0][1] = v[i][1] + ny[p] * o[p];
			at[1][0] = v[i][0] + nx[i] * o[i], at[1][1] = v[i][1] + ny[i] * o[i];
			points = 2;
		}
		for (int j = 0; j < points; ++j, ++count) {
			float const x = at[j][0], y = at[j][1];
			float const b1 = ((x - v[0][0]) * (v[2][1] - v[0][1]) - (v[2][0] - v[0][0]) * (y - v[0][1])) / area;
			float const b2 = ((v[1][0] - v[0][0]) * (y - v[0][1]) - (x - v[0][0]) * (v[1][1] - v[0][1])) / area;
			out[count][0] = x, out[count][1] = y;
			for (int a = 2; a < 10; ++a) {
				out[count][a] = v[0][a] + b1 * (v[1][a] - v[0][a]) + b2 * (v[2][a] - v[0][a]);
			}
			out[count][2] = fminf(fmaxf(out[count][2], 0), 1);
			out[count][3] = fmaxf(out[count][3], 1e-6f);
			for (int a = 4; a < 8; ++a) {
				out[count][a] = fminf(fmaxf(out[count][a], 0), 1);
			}
		}
	}
	return count;
}

// Whether triangle() draws a triangle over its grown outline (coverOutline). Antialiased ones need it for the
// samples. Without antialiasing only triangles that read a shade they don't bring are grown, for the edges the RDP
// gives them: growing them all took up to 6% of a game's speed and changed next to nothing in its pictures.
static bool growsTriangle(const struct Glr* g, const struct RDP* r, bool shaded) {
	return g->cover && r->cycleType < 2 && (r->antialias || (g->shadeWords && !shaded && rdpShadeUsed(r)));
}

// Draws the HLE's triangle from its corners. With the coverage model, an antialiased triangle is drawn
// over its RDP outline grown by a pixel's samples (coverOutline; draw.frag keeps the pixels with a sample
// inside), taking its values from the corners' planes. It returns true in that case, meaning the parts of
// an RDP triangle without the HLE's corners (rawCorners) that come after this one are drawn already.
static bool triangle(struct N64* n, struct Glr* g, struct RDP* r, const struct GlrCorners* q) {
	int const scale = g->depthImage && g->stateSet ? g->state.target->scale : scaleFor(g, r->colorWidth);
	float grown[12][2];
	float const reach = r->antialias ? 0.75f / (float) scale : 0, eps = 1.0f / (16.0f * (float) scale);
	int grownCount = !g->depthImage && growsTriangle(g, r, q->flags & 4) ? coverOutline(q->edges, reach, eps, 1, grown) : 0;
	float const ex1 = q->v[1][0] - q->v[0][0], ey1 = q->v[1][1] - q->v[0][1], ex2 = q->v[2][0] - q->v[0][0], ey2 = q->v[2][1] - q->v[0][1];
	float const area = ex1 * ey2 - ex2 * ey1;
	bool const grow = grownCount && fabsf(area) > 1e-6f;
	// Not over where the depth or 1/w would run out there.
	for (int i = 0; grow && i < grownCount; ++i) {
		float const px = grown[i][0] - q->v[0][0], py = grown[i][1] - q->v[0][1];
		float const b1 = (px * ey2 - ex2 * py) / area, b2 = (ex1 * py - px * ey1) / area;
		float const z = q->v[0][2] + b1 * (q->v[1][2] - q->v[0][2]) + b2 * (q->v[2][2] - q->v[0][2]);
		float const invW = q->v[0][3] + b1 * (q->v[1][3] - q->v[0][3]) + b2 * (q->v[2][3] - q->v[0][3]);
		float const least = fminf(q->v[0][3], fminf(q->v[1][3], q->v[2][3]));
		if (invW < least * 0.5f || (!g->depthWords && (z < 0 || z > 1))) {
			grownCount = coverOutline(q->edges, reach, eps, 0, grown);
			break;
		}
	}
	// Opaque ones sealed: one that blends with the image would show twice where they overlap.
	float outline[6][10];
	const uint8_t* last = r->blendSel[r->cycleType == 1 ? 1 : 0];
	bool const blends = r->cycleType < 2 && r->forceBlend && ((last[2] == 1) != (last[0] == 1));
	int const points = g->seal > 0 && !blends && !grow ? sealOutline(q, g->seal, outline) : 0;
	uint32_t c = q->flags;
	// Depth from the primitive's needs no depth per corner (a 1998 American football game's shadows).
	bool z = (c & 1) || (r->zAddr && r->zPrim), tex = c & 2, shade = (c & 4) || (g->shadeWords && rdpShadeUsed(r)), persp = (c >> 16) & 1;
	// Without texture coefficients the texel is the one at the RDP's S and T for zeros: W of zero
	// saturates the perspective divide.
	bool const fixedTexel = !tex && rdpTexelsUsed(r);
	float const fixedSt = persp ? 0x7FFF / 32.0f : 0;
	if (fixedTexel) {
		tex = true, persp = false;
	}
	const float (*v)[10] = points ? (const float (*)[10]) outline : q->v;
	int const count = points ? points : 3;
	float top = 1e9f, bottom = -1e9f;
	for (int k = 0; k < (grow ? grownCount : count); ++k) {
		float const y = grow ? grown[k][1] : v[k][1];
		top = y < top ? y : top;
		bottom = y > bottom ? y : bottom;
	}
	r->maxLevel = (int) ((c >> 12) & 7);
	if (!drawState(n, g, r, tex, shade, z, (c >> 8) & 7, persp, g->cover, (int) floorf(top), (int) ceilf(bottom) + 1)) {
		return grow;
	}
	if (g->cover) {
		coverEdges(g, r, q->edges, g->lastDz, g->state.target->scale);
	}
	// 1/w scaled as the microcodes send it, the corners' largest a half (hle.c triangle).
	float maxW = fmaxf(q->v[0][3], fmaxf(q->v[1][3], q->v[2][3]));
	float k = maxW > 0 ? 0.5f / maxW : 0.5f;
	// The RDP takes a pixel whose top-left corner is in the triangle, and takes its shade and depth there
	// (rdp.c's sample 0). The GPU samples the middle of each of its pixels. So the corners move half a
	// GPU pixel right and down. A GPU pixel is then in when its own top-left corner is (the RDP's pixels
	// at the native scale), and the shade and depth, carried along, come from that corner. The texture
	// coordinates stay where they were, because draw.frag already takes them half a pixel up and left. So
	// each corner's S, T and 1/w (as draw.vert interpolates them) move back along their plane.
	float const d = 0.5f / (float) g->state.target->scale;
	float stq[3][3], slope[3] = { 0, 0, 0 };
	for (int i = 0; i < 3; ++i) {
		float const w = persp ? q->v[i][3] * k : 1;
		stq[i][0] = (fixedTexel ? fixedSt : q->v[i][8]) * w, stq[i][1] = (fixedTexel ? fixedSt : q->v[i][9]) * w, stq[i][2] = w;
	}
	if (grow) {
		// Each point takes its values from the corners' planes. Depth and shade come from where the point
		// is, and S, T and 1/w (as draw.vert interpolates them) from half a GPU pixel on, as below. Depth
		// is clamped to the GPU's range.
		for (int t = 1; t + 1 < grownCount; ++t) {
			int const corner[3] = { 0, t, t + 1 };
			for (int i = 0; i < 3; ++i) {
				float const x = grown[corner[i]][0], y = grown[corner[i]][1];
				float b[2][2];
				for (int m = 0; m < 2; ++m) {
					float const px = x + (float) m * d - q->v[0][0], py = y + (float) m * d - q->v[0][1];
					b[m][0] = (px * ey2 - ex2 * py) / area, b[m][1] = (ex1 * py - px * ey1) / area;
				}
				float at[8], tq[3];
				for (int a = 2; a < 8; ++a) {
					at[a] = q->v[0][a] + b[0][0] * (q->v[1][a] - q->v[0][a]) + b[0][1] * (q->v[2][a] - q->v[0][a]);
				}
				for (int a = 0; a < 3; ++a) {
					tq[a] = stq[0][a] + b[1][0] * (stq[1][a] - stq[0][a]) + b[1][1] * (stq[2][a] - stq[0][a]);
				}
				float const wq = persp ? fmaxf(tq[2], 1e-6f) : 1;
				vertex(g, x + d, y + d, fminf(fmaxf(at[2], 0), 1), persp ? wq : at[3] * k, &at[4], tq[0] / wq, tq[1] / wq);
			}
		}
		return true;
	}
	if (tex && fabsf(area) > 1e-6f) {
		// d times the sum of the plane's slopes along x and y.
		for (int a = 0; a < 3; ++a) {
			float const a1 = stq[1][a] - stq[0][a], a2 = stq[2][a] - stq[0][a];
			slope[a] = d * ((a1 * ey2 - a2 * ey1) + (a2 * ex1 - a1 * ex2)) / area;
		}
	}
	// A fan over the outline.
	for (int t = 1; t + 1 < count; ++t) {
		int const corner[3] = { 0, t, t + 1 };
		for (int i = 0; i < 3; ++i) {
			const float* c = v[corner[i]];
			float const w = persp ? c[3] * k : 1, wMoved = w + slope[2];
			float const s = (fixedTexel ? fixedSt : c[8]) * w + slope[0], tt = (fixedTexel ? fixedSt : c[9]) * w + slope[1];
			vertex(g, c[0] + d, c[1] + d, c[2], persp ? wMoved : c[3] * k, &c[4], s / wMoved, tt / wMoved);
		}
	}
	return false;
}

// An RDP triangle without the HLE's corners (from a microcode run on the RSP): its outline and the
// values at its corners found back from the command, as up to four triangles. The command draws
// between the major edge and the minor one down to the middle, then the low one: a quad when the
// edges start apart (a 1997 American football game's stadium lights and a 1999 cover-based
// shooter's map lines are thin strips). Each attribute is planar from its start on the major edge
// at the top scanline, along that edge by its edge slope and across by its x slope (hle.c
// triangle). Returns how many.
static int rawCorners(const struct RDP* r, const uint64_t* w, int op, struct GlrCorners out[4]) {
	#define FIX(v) ((float) (int32_t) (v) / 65536.0f)
	#define PART(word, k) ((uint32_t) ((word) >> (48 - 16 * (k))) & 0xFFFF)
	#define SPLIT(hi, lo, k) FIX(PART(hi, k) << 16 | PART(lo, k))
	float const y1 = (float) ((int32_t) ((uint32_t) w[0] << 18) >> 18) / 4;
	float const y2 = (float) ((int32_t) ((uint32_t) (w[0] >> 16) << 18) >> 18) / 4;
	float const y3 = (float) ((int32_t) ((uint32_t) (w[0] >> 32) << 18) >> 18) / 4;
	float const xl = FIX(w[1] >> 32), isl = FIX(w[1]), xh = FIX(w[2] >> 32), ish = FIX(w[2]), xm = FIX(w[3] >> 32), ism = FIX(w[3]);
	float const top = floorf(y1);
	// Down the minor and low edges, then up the major one.
	float const x[6] = { xh + (y1 - top) * ish, xm + (y1 - top) * ism, xm + (y2 - top) * ism, xl, xl + (y3 - y2) * isl, xh + (y3 - top) * ish };
	float const y[6] = { y1, y1, y2, y2, y3, y3 };
	uint32_t const flags = (uint32_t) (op & 7) | (uint32_t) ((w[0] >> 48) & 7) << 8 | (uint32_t) ((w[0] >> 51) & 7) << 12 | (uint32_t) ((r->otherModes >> 51) & 1) << 16;
	bool const persp = (flags >> 16) & 1;
	// One attribute at each corner, from its start, x slope and edge slope.
	float v[6][10];
	int const shadeAt = 4, texAt = 4 + (op & 4 ? 8 : 0), zAt = texAt + (op & 2 ? 8 : 0);
	for (int k = 0; k < 6; ++k) {
		float const across = x[k] - (xh + (y[k] - top) * ish), down = y[k] - top;
		float at[8];
		for (int a = 0; a < 4 && (op & 4); ++a) {
			const uint64_t* c = &w[shadeAt];
			at[a] = SPLIT(c[0], c[2], a) + SPLIT(c[4], c[6], a) * down + SPLIT(c[1], c[3], a) * across;
		}
		for (int a = 0; a < 3 && (op & 2); ++a) {
			const uint64_t* c = &w[texAt];
			at[4 + a] = SPLIT(c[0], c[2], a) + SPLIT(c[4], c[6], a) * down + SPLIT(c[1], c[3], a) * across;
		}
		if (op & 1) {
			at[7] = FIX(w[zAt] >> 32) + FIX(w[zAt + 1] >> 32) * down + FIX(w[zAt]) * across;
		}
		v[k][0] = x[k], v[k][1] = y[k];
		v[k][2] = op & 1 ? fminf(fmaxf(at[7] / 0x7FFF, 0), 1) : 0;
		for (int a = 0; a < 4; ++a) {
			v[k][4 + a] = op & 4 ? fminf(fmaxf(at[a] / 255, 0), 1) : 0;
		}
		// S and T come times the corner's 1/w (W, a 0x7FFF fraction) with perspective, as they are
		// without.
		float const invW = op & 2 ? at[6] / 0x7FFF : 1;
		v[k][3] = invW > 1e-6f ? invW : 1e-6f;
		v[k][8] = op & 2 ? at[4] / 32 / (persp ? v[k][3] : 1) : 0;
		v[k][9] = op & 2 ? at[5] / 32 / (persp ? v[k][3] : 1) : 0;
	}
	// The corners of the parts it draws, as a fan from the major edge's top without the triangles
	// that have no area.
	int corner[6], corners = 0, count = 0;
	corner[corners++] = 0;
	if (y2 > y1) {
		corner[corners++] = 1, corner[corners++] = 2;
	}
	if (y3 > y2) {
		corner[corners++] = 3, corner[corners++] = 4;
	}
	corner[corners++] = 5;
	for (int i = 1; i + 1 < corners; ++i) {
		int const b = corner[i], c = corner[i + 1];
		float const area = (x[b] - x[0]) * (y[c] - y[0]) - (x[c] - x[0]) * (y[b] - y[0]);
		if (fabsf(area) < 1e-3f) {
			continue;
		}
		out[count] = (struct GlrCorners) { { w[0], w[1], w[2], w[3] }, flags, { { 0 } } };
		memcpy(out[count].v[0], v[0], sizeof(v[0]));
		memcpy(out[count].v[1], v[b], sizeof(v[0]));
		memcpy(out[count].v[2], v[c], sizeof(v[0]));
		++count;
	}
	return count;
	#undef FIX
	#undef PART
	#undef SPLIT
}

// The same for the depth words, which are at the native scale and so take RDRAM's words as they are.
static void wordsUpload(struct N64* n, struct Glr* g, int x0, int y0, int x1, int y1) {
	flushBatch(n, g);
	depthSize(n, g, (uint32_t) x1, y1);
	x1 = x1 < (int) g->depthWidth ? x1 : (int) g->depthWidth;
	y1 = y1 < g->depthRows ? y1 : g->depthRows;
	int const w = x1 - x0, h = y1 - y0;
	uint32_t* words = g->words && w > 0 && h > 0 ? malloc((size_t) w * (size_t) h * 4) : NULL;
	if (!words) {
		return;
	}
	for (int y = 0; y < h; ++y) {
		for (int x = 0; x < w; ++x) {
			words[y * w + x] = rdpDepthWord(n, g->zAddr, g->zWidth, x0 + x, y0 + y);
		}
	}
	endPass(g);
	keepDepth(g, false);
	gfxUploadTexture(g->device, g->words, x0, y0, w, h, words, 0);
	free(words);
}

// Uploads pixels x0, y0 up to (not including) x1, y1 of the depth image in RDRAM into the GPU's depth.
// depth.frag gives each pixel at scale the value of its depth image pixel.
static void depthUpload(struct N64* n, struct Glr* g, int x0, int y0, int x1, int y1) {
	if (g->depthWords) {
		wordsUpload(n, g, x0, y0, x1, y1);
		return;
	}
	int const w = x1 - x0, h = y1 - y0;
	float* depth = malloc((size_t) w * (size_t) h * sizeof(float));
	if (!depth) {
		return;
	}
	flushBatch(n, g);
	int const k = scaleFor(g, g->zWidth);
	depthSize(n, g, (uint32_t) (x1 * k), y1 * k);
	for (int y = 0; y < h; ++y) {
		for (int x = 0; x < w; ++x) {
			depth[y * w + x] = rdpDepthIn(n, g->zAddr, g->zWidth, x0 + x, y0 + y);
		}
	}
	GfxDevice* d = g->device;
	if (!g->zTexture || w > g->zTextureWidth || h > g->zTextureHeight) {
		gfxDestroyTexture(d, g->zTexture);
		g->zTextureWidth = w > g->zTextureWidth ? w : g->zTextureWidth;
		g->zTextureHeight = h > g->zTextureHeight ? h : g->zTextureHeight;
		g->zTexture = gfxCreateTexture(d, &(struct GfxTextureInfo) { g->zTextureWidth, g->zTextureHeight, GFX_FORMAT_R32F, GFX_TEXTURE_SAMPLED, 1 });
	}
	if (!g->zTexture) {
		g->zTextureWidth = g->zTextureHeight = 0;
		free(depth);
		return;
	}
	gfxUploadTexture(d, g->zTexture, 0, 0, w, h, depth, 0);
	free(depth);
	endPass(g);
	keepDepth(g, g->depthClear);
	struct GfxPass const pass = { .depth = { g->depth, g->depthClear ? GFX_CLEAR : GFX_LOAD, false, { DEPTH_CLEARED, 0 } } };
	g->depthClear = false;
	gfxBeginPass(d, &pass);
	struct GfxState s = { 0 };
	s.depthTest = s.depthWrite = true, s.depthCompare = GFX_ALWAYS;
	gfxUse(d, g->depthProgram, &s);
	gfxBindTexture(d, 0, g->zTexture, (struct GfxSampler) { 0 });
	int const params[4] = { x0, y0, k, 0 };
	gfxConstants(d, params, sizeof params);
	gfxScissor(d, x0 * k, y0 * k, w * k, h * k);
	gfxDraw(d, 3, 0);
	gfxEndPass(d);
}

// Bytes lo to hi of RDRAM, in the depth image, are to go into the GPU's depth.
static void depthWritten(struct Glr* g, uint32_t lo, uint32_t hi) {
	lo = lo > g->zAddr ? lo : g->zAddr, hi = hi < g->zAddr + g->zBytes ? hi : g->zAddr + g->zBytes;
	if (hi <= lo) {
		return;
	}
	g->zLo = g->zPending && g->zLo < lo ? g->zLo : lo;
	g->zHi = g->zPending && g->zHi > hi ? g->zHi : hi;
	g->zPending = true;
}

// Before a draw: a new depth image goes into the GPU's depth whole; its pages are marked for writes;
// with depth read or written, what was written there since goes in, at this draw's width.
static void depthFromRdram(struct N64* n, struct Glr* g, struct RDP* r, bool depth) {
	int const rows = (int) ((r->scissorY1 + 3) >> 2) < TARGET_ROWS ? (int) ((r->scissorY1 + 3) >> 2) : TARGET_ROWS;
	if (!r->zAddr || !r->colorWidth || r->colorWidth > 1024 || rows <= 0) {
		return;
	}
	uint32_t const bytes = r->colorWidth * (uint32_t) rows * 2;
	if (g->zAddr != r->zAddr || !g->zWidth) {
		g->zAddr = r->zAddr, g->zBytes = bytes, g->zMark = true, g->zPending = false, g->zBack = false;
		depthWritten(g, g->zAddr, g->zAddr + bytes);
	} else if (bytes > g->zBytes) {
		g->zBytes = bytes, g->zMark = true;
	}
	g->zWidth = r->colorWidth, g->zRows = rows;
	if (g->zMark) {
		g->zMark = false;
		uint32_t const first = (g->zAddr & (RDRAM_SIZE - 1)) >> 12, last = ((g->zAddr + g->zBytes - 1) & (RDRAM_SIZE - 1)) >> 12;
		for (uint32_t p = first;; p = (p + 1) & ((RDRAM_SIZE >> 12) - 1)) {
			n->pageFlags[p] |= PAGE_RDP_READS;
			if (p == last) {
				break;
			}
		}
	}
	if (!depth || !g->zPending) {
		return;
	}
	g->zPending = false;
	uint32_t const row = g->zWidth * 2, size = row * (uint32_t) g->zRows;
	uint32_t const from = g->zLo - g->zAddr, to = g->zHi - g->zAddr < size ? g->zHi - g->zAddr : size;
	// Rows below this draw's scissor wait for a draw that reaches them: a clear of the whole image
	// followed first by a draw scissored to the top rows (a 1999 platformer's attract demo, under its
	// title) left the rest with the last frame's depth.
	if (g->zHi - g->zAddr > size) {
		g->zLo = from < size ? g->zAddr + size : g->zLo;
		g->zPending = true;
	}
	if (from >= to) {
		return;
	}
	int const y0 = (int) (from / row), y1 = (int) ((to - 1) / row) + 1;
	bool const oneRow = y1 == y0 + 1;
	depthUpload(n, g, oneRow ? (int) (from % row / 2) : 0, y0, oneRow ? (int) ((to - 1) % row / 2) + 1 : (int) g->zWidth, y1);
}

// A rectangle into the depth image (a 1999 survival horror game copies its backgrounds' depth
// there): in RDRAM as the RDP draws it, and into the GPU's depth before the next draw with depth.
static void depthRectangle(struct N64* n, struct Glr* g, struct RDP* r, const uint64_t* w, int op) {
	rdpDrawSoftware(n, r, w, op);
	int x0, y0, x1, y1;
	if (op == 0x36) {
		uint64_t const c = w[0];
		x1 = (int) ((c >> 44) & 0xFFF) >> 2, y1 = (int) ((c >> 32) & 0xFFF) >> 2, x0 = (int) ((c >> 12) & 0xFFF) >> 2, y0 = (int) (c & 0xFFF) >> 2;
	} else {
		int cx0, cy0;
		rdpRectBounds(r, w[0], &cx0, &cy0, &x0, &y0, &x1, &y1);
	}
	if (g->zAddr == r->zAddr && x1 >= x0 && y1 >= y0) {
		uint32_t const row = r->colorWidth * 2;
		uint32_t const lo = r->zAddr + (uint32_t) (y0 > 0 ? y0 : 0) * row + (uint32_t) (x0 > 0 ? x0 : 0) * 2;
		depthWritten(g, lo, r->zAddr + (uint32_t) y1 * row + (uint32_t) (x1 + 1) * 2);
	}
}

// A triangle into the depth image (a 1996 flight game's shadow masks): in RDRAM as the RDP draws it,
// and into the GPU's depth at the depth it left in the middle.
static void depthTriangle(struct N64* n, struct Glr* g, struct RDP* r, const uint64_t* w, int op, const struct GlrCorners* q, int count) {
	rdpDrawSoftware(n, r, w, op);
	if (g->depthWords) {
		// The depth words take its rows from RDRAM.
		int const top = signedBits((uint32_t) w[0] & 0x3FFF, 14) >> 2, bottom = (signedBits((uint32_t) (w[0] >> 32) & 0x3FFF, 14) >> 2) + 1;
		uint32_t const row = r->colorWidth * 2;
		if (bottom > top && bottom > 0) {
			depthWritten(g, r->zAddr + (uint32_t) (top > 0 ? top : 0) * row, r->zAddr + (uint32_t) bottom * row);
		}
		return;
	}
	g->depthImage = true, g->fastValid = false;
	for (int i = 0; i < count; ++i) {
		struct GlrCorners at = q[i];
		int const x = (int) ((at.v[0][0] + at.v[1][0] + at.v[2][0]) / 3), y = (int) ((at.v[0][1] + at.v[1][1] + at.v[2][1]) / 3);
		float const z = rdpDepthAt(n, r, x, y) * 0x3FFFF / 0x3FFF8;
		for (int k = 0; k < 3; ++k) {
			at.v[k][2] = z;
		}
		triangle(n, g, r, &at);
	}
	g->depthImage = false, g->fastValid = false;
}

// A fill the RDP draws in RDRAM over rows of one target only: those rows go back first and load again
// after, the rest staying on the GPU. False when another target holds any of them.
static bool fillRows(struct N64* n, struct Glr* g, struct RDP* r, const uint64_t* w, int op, int from, int to) {
	uint32_t const bytes = r->colorSize == 3 ? 4 : r->colorSize == 1 ? 1 : 2, lo = r->colorAddr + (uint32_t) from * r->colorWidth * bytes,
	               hi = r->colorAddr + (uint32_t) to * r->colorWidth * bytes;
	struct Target* t = NULL;
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* o = &g->target[i];
		uint32_t const oRow = o->width * (o->size == 3 ? 4 : o->size == 1 ? 1 : 2);
		int const rows = o->loadedRows > o->dirtyTo ? o->loadedRows : o->dirtyTo;
		if (!o->texture || !rows) {
			continue;
		}
		if (o->addr == r->colorAddr && o->width == r->colorWidth && o->size == r->colorSize) {
			t = o;
		} else if (o->addr < hi && lo < o->addr + (uint32_t) rows * oRow) {
			return false;
		}
	}
	flushBatch(n, g);
	if (t && t->dirtyTo > from && t->dirtyFrom < to) {
		writePixels(n, t, from > t->dirtyFrom ? from : t->dirtyFrom, to < t->dirtyTo ? to : t->dirtyTo);
	}
	rdpDrawSoftware(n, r, w, op);
	if (t && from < t->loadedRows) {
		loadPixels(n, g, t, from, to < t->loadedRows ? to : t->loadedRows);
	}
	return true;
}

// A depth image read or written for the first time: what was drawn there as color goes back, and
// the GPU's depth takes all of it.
static void depthUsed(struct N64* n, struct Glr* g, struct RDP* r) {
	for (int i = 0; i < 4; ++i) {
		if (g->zUsed[i] == r->zAddr) {
			g->zUsedField[i] = n->fields;
			return;
		}
	}
	memmove(&g->zUsed[1], &g->zUsed[0], 3 * sizeof(g->zUsed[0]));
	memmove(&g->zUsedWidth[1], &g->zUsedWidth[0], 3 * sizeof(g->zUsedWidth[0]));
	memmove(&g->zUsedField[1], &g->zUsedField[0], 3 * sizeof(g->zUsedField[0]));
	g->zUsed[0] = r->zAddr;
	g->zUsedWidth[0] = r->colorWidth;
	g->zUsedField[0] = n->fields;
	int const rows = (int) ((r->scissorY1 + 3) >> 2) < TARGET_ROWS ? (int) ((r->scissorY1 + 3) >> 2) : TARGET_ROWS;
	uint32_t const len = r->colorWidth * (uint32_t) (rows > 0 ? rows : 0) * 2;
	if (n->rdpPending) {
		glrSyncRange(n, r->zAddr, len);
	}
	forgetRows(g, r->zAddr, len, NULL);
	g->zWidth = 0;
}

static bool isDepth(const struct Glr* g, uint32_t addr) {
	return addr && (g->zUsed[0] == addr || g->zUsed[1] == addr || g->zUsed[2] == addr || g->zUsed[3] == addr);
}

// Whether the GPU holds color drawn or loaded at addr.
static bool colorAt(const struct Glr* g, uint32_t addr) {
	for (int i = 0; i < TARGETS; ++i) {
		const struct Target* t = &g->target[i];
		if (t->texture && t->addr == addr && (t->loadedRows || t->dirtyTo > t->dirtyFrom)) {
			return true;
		}
	}
	return false;
}

// The depth words the GPU drew into RDRAM's depth image, rows 0 to rows - 1, for the RDP's own drawing
// to compare with: a decal into an 8-bit image (a 2000 3D platformer draws its hero's shadow so, onto
// the ground's depth) found only the cleared depth there. Once, until the GPU draws depth again.
static void depthToRdram(struct N64* n, struct Glr* g, int rows) {
	if (g->zBack || !g->zWidth || !g->depth) {
		return;
	}
	// The depth words are at the native scale already; the GPU's own depth is read at the middle of each
	// pixel's block.
	int const k = g->depthWords ? 1 : scaleFor(g, g->zWidth), w = (int) g->zWidth;
	rows = rows < g->zRows ? rows : g->zRows;
	rows = rows < g->depthRows / k ? rows : g->depthRows / k;
	if ((uint32_t) (w * k) > g->depthWidth || rows <= 0 || (g->depthWords && !g->words)) {
		return;
	}
	flushBatch(n, g);
	endPass(g);
	GfxDevice* const d = g->device;
	GfxTexture* source = g->words;
	if (!g->depthWords) {
		if (!g->depthRead) {
			return;
		}
		if (!g->zCopy || g->zCopyWidth < (int) g->depthWidth || g->zCopyHeight < g->depthRows) {
			gfxDestroyTexture(d, g->zCopy);
			g->zCopyWidth = (int) g->depthWidth, g->zCopyHeight = g->depthRows;
			g->zCopy = gfxCreateTexture(d, &(struct GfxTextureInfo) { g->zCopyWidth, g->zCopyHeight, GFX_FORMAT_DEPTH_STENCIL,
			                                                          GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED, 1 });
		}
		if (!g->zRead || g->zReadWidth < w || g->zReadHeight < rows) {
			gfxDestroyTexture(d, g->zRead);
			g->zReadWidth = w > g->zReadWidth ? w : g->zReadWidth, g->zReadHeight = rows > g->zReadHeight ? rows : g->zReadHeight;
			g->zRead = gfxCreateTexture(d, &(struct GfxTextureInfo) { g->zReadWidth, g->zReadHeight, GFX_FORMAT_R32UI, GFX_TEXTURE_TARGET, 1 });
		}
		if (!g->zCopy || !g->zRead) {
			return;
		}
		gfxCopyTexture(d, g->zCopy, 0, 0, g->depth, 0, 0, w * k, rows * k);
		struct GfxPass const pass = { .colors = { { g->zRead, GFX_DISCARD, false, { 0 } } } };
		gfxBeginPass(d, &pass);
		struct GfxState s = { 0 };
		gfxUse(d, g->depthRead, &s);
		gfxBindTexture(d, 0, g->zCopy, (struct GfxSampler) { 0 });
		int const params[4] = { 0, 0, k, 0 };
		gfxConstants(d, params, sizeof params);
		gfxScissor(d, 0, 0, w, rows);
		gfxDraw(d, 3, 0);
		gfxEndPass(d);
		source = g->zRead;
	}
	size_t const size = (size_t) w * (size_t) rows * 4;
	GfxReadback* back = readbackOf(g, size);
	if (!back) {
		return;
	}
	gfxReadTexture(d, back, source, 0, 0, w, rows);
	const uint32_t* words = gfxReadbackWait(d, back);
	if (!words) {
		return;
	}
	for (size_t i = 0; i < (size_t) w * (size_t) rows; ++i) {
		uint32_t const a = (g->zAddr + (uint32_t) i * 2) & (RDRAM_SIZE - 2);
		uint32_t const v = g->depthWords ? words[i] : rdpDepthCompress((int) words[i]);
		n->rdram[a] = (uint8_t) (v >> 8), n->rdram[a + 1] = (uint8_t) v;
		n->hidden[a >> 1] = (uint8_t) ((n->hidden[a >> 1] & ~3u) | ((v >> 16) & 3));
	}
	g->zBack = true;
}

static void draw(struct N64* n, struct RDP* r, const uint64_t* w, int op) {
	struct Glr* g = n->glr;
	use(g);
	g->seq = r->seq;
	uint64_t c = w[0];
	const struct GlrCorners* q = op >= 0x08 && op <= 0x0F ? queued(g, w) : NULL;
	// The depth slope of a triangle's pixels (the RDP's rectangles keep the last one's), and the coverage
	// model's edges. A rectangle's pixels are all in, so none of its sub-lines' edges are used.
	if (op >= 0x08 && op <= 0x0F) {
		g->lastDz = rdpTriangleDz(w, op);
	}
	memset(g->edge, 0, sizeof g->edge);
	g->edge[7] = blendShift(r, g->lastDz) << 17;
	// The depth draw.frag works out with the depth words: a triangle's own, or the primitive's depth with
	// no steps for rectangles and when the primitive's depth is chosen.
	g->dz = r->zPrim ? r->primDz : g->lastDz;
	bool const isTriangle = op >= 0x08 && op <= 0x0F, shaded = isTriangle && g->shadeWords && ((op & 4) || rdpShadeUsed(r));
	// Rows drawn from right to left (draw.frag's rowStep)
	g->dz |= isTriangle && !((c >> 55) & 1) ? 0x10000 : 0;
	if (isTriangle && (shaded || !r->zPrim)) {
		uint32_t const top = rdpTriangleSteps(w, op, g->depthAt, shaded ? g->shadeAt : NULL);
		g->shadeTop = shaded ? top : g->shadeTop;
	}
	if (r->zPrim || !isTriangle) {
		memset(g->depthAt, 0, sizeof g->depthAt);
		g->depthAt[0] = (int32_t) ((uint32_t) r->primZ << 13);
	}
	// A depth image no draw has used for a few fields drawn at another width (a high-resolution
	// picture where the depth image was): a color image now, until depth is used there again.
	if (r->colorAddr == r->zAddr && r->cycleType != 3) {
		for (int i = 0; i < 4; ++i) {
			if (g->zUsed[i] == r->zAddr && g->zUsedWidth[i] != r->colorWidth && n->fields - g->zUsedField[i] > 2) {
				g->zUsed[i] = 0;
			}
		}
	}
	if ((r->zCompare || r->zUpdate) && r->cycleType != 3 && r->zAddr) {
		depthUsed(n, g, r);
	}
	bool const intoDepth = isDepth(g, r->zAddr) && r->colorAddr == r->zAddr && r->colorSize == 2;
	if (intoDepth && (op == 0x24 || op == 0x25 || (op == 0x36 && r->cycleType != 3))) {
		g->zBack = false;
		depthRectangle(n, g, r, w, op);
		return;
	}
	if (!(intoDepth && op == 0x36)) {
		depthFromRdram(n, g, r, (r->zCompare || r->zUpdate) && r->cycleType != 3);
	}
	// A triangle in fill or copy mode: the RDP's own pixels, in the fill colour or its texels.
	if (op >= 0x08 && op <= 0x0F && r->cycleType >= 2) {
		glrSync(n);
		rdpDrawSoftware(n, r, w, op);
		return;
	}
	if (op >= 0x08 && op <= 0x0F && intoDepth) {
		g->zBack = false;
		struct GlrCorners raw[4];
		depthTriangle(n, g, r, w, op, q ? q : raw, q ? 1 : rawCorners(r, w, op, raw));
		return;
	}
	if (q && r->colorSize != 1) {
		g->zBack = false;
		triangle(n, g, r, q);
		return;
	}
	if (r->colorSize == 1 || readBack(g, r)) {
		// 8-bit images (masks programs read back, a 1997 demolition game's, a 2001 3D platformer's), and
		// the few rows of others the CPU reads back what was drawn in: the RDP's own pixels, after the
		// GPU's rows there go back, and before targets there load them again.
		uint32_t const lo = r->colorAddr, len = r->colorWidth * (uint32_t) ((r->scissorY1 + 3) >> 2);
		if (n->rdpPending) {
			glrSyncRange(n, lo, len);
		}
		bool const decal = r->zCompare && r->cycleType < 2 && r->zAddr == g->zAddr;
		if (decal && g->depthBack == DEPTH_BACK_EXACT) {
			depthToRdram(n, g, (int) ((r->scissorY1 + 3) >> 2));
		}
		bool const untested = decal && g->depthBack == DEPTH_BACK_FAST;
		r->zCompare = r->zCompare && !untested;
		rdpDrawSoftware(n, r, w, op);
		r->zCompare = r->zCompare || untested;
		forgetRows(g, lo, len, NULL);
		return;
	}
	g->zBack = false;
	if (op >= 0x08 && op <= 0x0F) {
		struct GlrCorners raw[4];
		int const count = rawCorners(r, w, op, raw);
		// An outline grown for the coverage takes its values from the largest part's planes, because a
		// sliver's planes would be far off across the rest.
		int largest = 0;
		float most = 0;
		for (int i = 0; i < count; ++i) {
			const float (*v)[10] = raw[i].v;
			float const area = fabsf((v[1][0] - v[0][0]) * (v[2][1] - v[0][1]) - (v[2][0] - v[0][0]) * (v[1][1] - v[0][1]));
			largest = area > most ? i : largest, most = area > most ? area : most;
		}
		// Otherwise the parts are drawn in order, and they overlap where the outline isn't convex. When
		// the largest part's outline couldn't grow, that part is drawn already.
		bool const grows = count && growsTriangle(g, r, op & 4);
		if (!grows || !triangle(n, g, r, &raw[largest])) {
			for (int i = 0; i < count; ++i) {
				if (!grows || i != largest) {
					triangle(n, g, r, &raw[i]);
				}
			}
		}
		return;
	}
	if (op == 0x36) {
		int x1 = (int) ((c >> 44) & 0xFFF), y1 = (int) ((c >> 32) & 0xFFF), x0 = (int) ((c >> 12) & 0xFFF), y0 = (int) (c & 0xFFF);
		if (r->cycleType == 3 && r->colorAddr == r->zAddr && (isDepth(g, r->zAddr) || !colorAt(g, r->zAddr))) {
			// The depth image is cleared. That is the GPU's depth, which the color images share, and the
			// decals' marks go with it.
			flushBatch(n, g);
			endPass(g);
			// With no depth yet there's nothing to clear, since a new one starts at the far plane.
			// Otherwise the clear happens as the next pass over it begins.
			g->depthClear = g->depth != NULL;
			// And in RDRAM, for the triangles the RDP draws. The depth words take the fill from there.
			rdpDrawSoftware(n, r, w, op);
			if (g->depthWords) {
				uint32_t const row = r->colorWidth * 2;
				depthWritten(g, r->zAddr + (uint32_t) (y0 >> 2) * row, r->zAddr + (uint32_t) ((y1 >> 2) + 1) * row);
			}
			return;
		}
		// A fill taller than a target (several images at once), or one whose pixels aren't all the same
		// (an 8-bit image takes the fill's bytes in turn, a 16-bit one its two halves): in RDRAM.
		bool uniform = r->colorSize == 3 || (r->colorSize == 2 && (r->fillColor >> 16) == (r->fillColor & 0xFFFF));
		// The rows it reaches, the scissor's taken off.
		int end = (y1 >> 2) + 1 < (r->scissorY1 + 3) >> 2 ? (y1 >> 2) + 1 : (r->scissorY1 + 3) >> 2;
		if (r->cycleType == 3 && end <= y0 >> 2) {
			// Wholly below the scissor: nothing to draw.
			return;
		}
		if (r->cycleType == 3 && (end > TARGET_ROWS || !uniform)) {
			if (end > TARGET_ROWS || !fillRows(n, g, r, w, op, y0 >> 2, end)) {
				glrSync(n);
				rdpDrawSoftware(n, r, w, op);
			}
			return;
		}
		if (r->cycleType == 3) {
			// Fill: the color image filled.
			int rows = (y1 >> 2) + 1;
			if (!drawState(n, g, r, false, false, false, 0, false, false, y0 >> 2, rows)) {
				return;
			}
			flushBatch(n, g);
			passInto(g, g->state.target);
			int sx0 = x0 >> 2 > g->state.scissor[0] ? x0 >> 2 : g->state.scissor[0];
			// The scissor's right edge is in in fill mode.
			int sx1 = (x1 >> 2) < (int) (r->scissorX1 >> 2) ? (x1 >> 2) + 1 : (int) (r->scissorX1 >> 2) + 1;
			int sy0 = y0 >> 2 > g->state.scissor[1] ? y0 >> 2 : g->state.scissor[1];
			int sy1 = rows < g->state.scissor[3] ? rows : g->state.scissor[3];
			if (sx1 <= sx0 || sy1 <= sy0) {
				return;
			}
			int const k = g->state.target->scale;
			uint32_t f = r->fillColor, v = f >> 16;
			// With the coverage model, alpha holds the fill's coverage: the alpha bit of a 16-bit fill
			// with the hidden bits set the same, or the top alpha bits of a 32-bit one.
			uint32_t const cvg = r->colorSize == 3 ? (f & 0xFF) >> 5 : v & 1 ? 7 : 0;
			float const color[4] = { r->colorSize == 3 ? (f >> 24) / 255.0f : ((v >> 11) & 31) / 31.0f,
				                     r->colorSize == 3 ? ((f >> 16) & 255) / 255.0f : ((v >> 6) & 31) / 31.0f,
				                     r->colorSize == 3 ? ((f >> 8) & 255) / 255.0f : ((v >> 1) & 31) / 31.0f,
				                     g->cover ? (float) (cvg << 5 | COVER_DRAWN) / 255.0f : 1.0f };
			gfxClearRect(g->device, 0, sx0 * k, sy0 * k, (sx1 - sx0) * k, (sy1 - sy0) * k, color);
			return;
		}
		// Rectangles have the primitive's depth whatever the depth source (a Japanese RPG's dimmed scene
		// behind its HUD, a 1996 mahjong game's text kept in front of what is drawn after it). They
		// cover the RDP's pixels, from the first one their corners reach into up to the last one before
		// the right and bottom edges, in whole pixels at any scale.
		int cx0, cy0, px0, py0, px1, py1;
		rdpRectBounds(r, c, &cx0, &cy0, &px0, &py0, &px1, &py1);
		if (px1 < px0 || py1 < py0 || !drawState(n, g, r, false, false, r->zAddr ? 2 : 0, 0, false, false, py0, py1 + 1)) {
			return;
		}
		static const float zero[2] = { 0, 0 };
		rectangle(g, (float) px0, (float) py0, (float) (px1 + 1), (float) (py1 + 1), (float) r->primZ / 0x3FFFF, zero, zero, false);
		return;
	}
	// Texture rectangles: the pixels the RDP covers, and the texels at their corners (the shader
	// samples at the top of a pixel, here half a pixel left); steps a pixel in s5.10, copy mode four.
	int tile = (c >> 24) & 7;
	uint64_t d = w[1];
	float s0 = (int16_t) (d >> 48) / 32.0f, t0 = (int16_t) (d >> 32) / 32.0f;
	float dsdx = (int16_t) (d >> 16) / 1024.0f, dtdy = (int16_t) d / 1024.0f;
	if (r->cycleType == 3) {
		return;
	}
	if (r->cycleType == 2) {
		dsdx /= 4;
	}
	int cx0, cy0, x0, y0, x1, y1;
	rdpRectBounds(r, c, &cx0, &cy0, &x0, &y0, &x1, &y1);
	if (x1 < x0 || y1 < y0) {
		return;
	}
	bool flip = op == 0x25;
	float ax[2] = { (float) (x0 - cx0), (float) (x1 + 1 - cx0) }, ay[2] = { (float) (y0 - cy0), (float) (y1 + 1 - cy0) };
	const float* along = flip ? ay : ax, * across = flip ? ax : ay;
	float ss[2] = { s0 + along[0] * dsdx, s0 + along[1] * dsdx }, ts[2] = { t0 + across[0] * dtdy, t0 + across[1] * dtdy };
	r->maxLevel = 0;
	if (!drawState(n, g, r, true, false, r->zAddr ? 2 : 0, tile, false, false, y0, y1 + 1)) {
		return;
	}
	if (g->state.target->scale == 1) {
		// S and T at the image's corner and their steps, in 1/1024 of a texel, for draw.frag to step as the
		// RDP does: a GPU's interpolation can land just short of a texel (Mali, further right in the image).
		// They go in the edges, which a rectangle doesn't have; edge 6 below zero tells, with flip in bit 0.
		int const ds = (int16_t) (d >> 16) / (r->cycleType == 2 ? 4 : 1), dt = (int16_t) d;
		g->edge[0] = (int16_t) (d >> 48) * 32 - (flip ? cy0 : cx0) * ds, g->edge[1] = ds;
		g->edge[2] = (int16_t) (d >> 32) * 32 - (flip ? cx0 : cy0) * dt, g->edge[3] = dt;
		g->edge[6] = (int32_t) (0x80000000u | flip);
	}
	rectangle(g, (float) x0, (float) y0, (float) (x1 + 1), (float) (y1 + 1), (float) r->primZ / 0x3FFFF, ss, ts, flip);
}

void glrDraw(struct N64* n, struct RDP* r, const uint64_t* w, int op) {
	draw(n, r, w, op);
	// What the GPU drew leaves the next pixel's COMBINED as the RDP would (the RDP's own drawing
	// keeps it already).
	bool triangle = op >= 0x08 && op <= 0x0F;
	if (n->glr->chained && (triangle || op == 0x24 || op == 0x25) && r->cycleType < 2 && r->colorSize != 1 &&
	    !(isDepth(n->glr, r->zAddr) && r->colorAddr == r->zAddr && r->colorSize == 2)) {
		rdpLastCombined(n, r, w, op);
	}
}

// RDRAM [addr, addr + len) about to be read or written by the CPU or a DMA: each target that drew
// there gives its rows back, the others stay on the GPU; for a write, the rows there load again and
// what of the depth image it covers goes into the GPU's depth before the next draw.
// A write the depth image's pending bytes cover already, where no target has rows: nothing to do.
static bool depthOnly(const struct Glr* g, uint32_t addr, uint32_t len) {
	if (!g->zWidth || !g->zPending || addr < g->zLo || addr + len > g->zHi || g->own) {
		return false;
	}
	for (int i = 0; i < TARGETS; ++i) {
		const struct Target* t = &g->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		int rows = t->loadedRows > t->dirtyTo ? t->loadedRows : t->dirtyTo;
		rows = rows > t->packTo ? rows : t->packTo;
		if (t->texture && rows && addr < t->addr + (uint32_t) rows * row && addr + len > t->addr) {
			return false;
		}
	}
	return true;
}

// Whether a target has drawn rows in the page at at.
static bool pageDrawn(const struct Glr* g, uint32_t at) {
	for (int i = 0; i < TARGETS; ++i) {
		const struct Target* t = &g->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		if (t->texture && t->dirtyTo > t->dirtyFrom && at < t->addr + (uint32_t) t->dirtyTo * row && at + 4096 > t->addr + (uint32_t) t->dirtyFrom * row) {
			return true;
		}
	}
	return false;
}

static void touched(struct N64* n, uint32_t addr, uint32_t len, bool write, bool load) {
	struct Glr* g = n->glr;
	if (write && depthOnly(g, addr, len)) {
		return;
	}
	bool gave = false;
	for (int i = 0; n->rdpPending && i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		uint32_t const from = t->addr + (uint32_t) t->dirtyFrom * row, to = t->addr + (uint32_t) t->dirtyTo * row;
		if (t == g->own || !t->texture || t->dirtyTo <= t->dirtyFrom || addr >= to || addr + len <= from) {
			continue;
		}
		t->cpuReads |= !write && !load && t->dirtyTo <= READ_BACK_ROWS;
		// FLE: a read takes what RDRAM has, the GPU's pixels a field late (glrField); the pages wait
		// for writes only until it draws there again.
		if (!write && !load && n->fle) {
			int const rows = t->marked > t->dirtyTo ? t->marked : t->dirtyTo;
			markPages(n, t->addr, (uint32_t) rows * row, false);
			markWrites(n, t->addr, (uint32_t) rows * row);
			t->marked = 0;
			t->readSince = true;
			gave = true;
			continue;
		}
		use(g);
		flushBatch(n, g);
		g->fastValid = false;
		++n->stats.glSyncs;
		// A read: what the GPU drew goes back and the GPU keeps it; the pages wait for writes only,
		// which load their rows again.
		if (!write) {
			int const drawnFrom = t->dirtyFrom, drawnTo = t->dirtyTo, rows = t->marked > t->dirtyTo ? t->marked : t->dirtyTo;
			markPages(n, t->addr, (uint32_t) rows * row, false);
			markWrites(n, t->addr, (uint32_t) rows * row);
			t->dirtyFrom = t->dirtyTo = 0;
			t->marked = 0;
			g->own = t;
			writePixels(n, t, drawnFrom, drawnTo);
			g->own = NULL;
			gave = true;
			continue;
		}
		int const rows = t->marked > t->dirtyTo ? t->marked : t->dirtyTo;
		markPages(n, t->addr, (uint32_t) rows * row, false);
		// FLE: the whole rows a write replaces don't go back first (their hidden bits stay as they
		// were).
		int keepFrom = t->dirtyTo, keepTo = t->dirtyTo;
		if (write && n->fle && addr + len > t->addr) {
			int const first = addr <= t->addr ? 0 : (int) ((addr - t->addr + row - 1) / row), end = (int) ((addr + len - t->addr) / row);
			keepFrom = first > t->dirtyFrom ? first : t->dirtyFrom, keepTo = end < t->dirtyTo ? end : t->dirtyTo;
		}
		if (keepFrom < keepTo) {
			if (t->dirtyFrom < keepFrom) {
				writePixels(n, t, t->dirtyFrom, keepFrom);
			}
			if (keepTo < t->dirtyTo) {
				writePixels(n, t, keepTo, t->dirtyTo);
			}
		} else {
			writePixels(n, t, t->dirtyFrom, t->dirtyTo);
		}
		t->dirtyFrom = t->dirtyTo = 0;
		// Its pages no longer wait, so RDRAM may change unseen before the GPU draws here again.
		t->loadedRows = 0;
		t->marked = 0;
		gave = true;
	}
	// The pages it shared with targets still drawing wait again.
	for (int i = 0; gave && i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		if (t->texture && t->marked) {
			markPages(n, t->addr, (uint32_t) t->marked * t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2), true);
		}
	}
	if (write) {
		forgetRows(g, addr, len, g->own);
		glrWritten(n, addr, len);
		// Older pixels on their way back would undo the write.
		for (int i = 0; i < TARGETS; ++i) {
			struct Target* t = &g->target[i];
			uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
			if (t != g->own && t->packTo > t->packFrom && addr < t->addr + (uint32_t) t->packTo * row && addr + len > t->addr + (uint32_t) t->packFrom * row) {
				t->packFrom = t->packTo = 0;
			}
		}
		// A page written that no target draws to and that holds no depth: the targets load its rows
		// again when they need them, so the writes after this one go straight to RDRAM. Not one with
		// rows a target drew (FLE leaves those waiting for writes only once the CPU reads them): its
		// writes keep coming here, where only the bytes written load again (forgetting the page
		// would load the image's every row again, a field late, at its next draw).
		uint32_t const first = (addr & (RDRAM_SIZE - 1)) >> 12, last = ((addr + len - 1) & (RDRAM_SIZE - 1)) >> 12;
		for (uint32_t p = first; !g->own && p <= last; ++p) {
			uint32_t const at = p << 12;
			if ((n->pageFlags[p] & PAGE_RDP) != PAGE_RDP_READS || (g->zWidth && at < g->zAddr + g->zBytes && at + 4096 > g->zAddr) || pageDrawn(g, at)) {
				continue;
			}
			forgetRows(g, at, 4096, NULL);
			n->pageFlags[p] &= (uint8_t) ~PAGE_RDP_READS;
		}
	}
}

void glrTouched(struct N64* n, uint32_t addr, uint32_t len, bool write) {
	touched(n, addr, len, write, false);
}

// A texture load from RDRAM [addr, addr + len): what the GPU drew there goes back, as for a read.
void glrLoadFrom(struct N64* n, uint32_t addr, uint32_t len) {
	touched(n, addr, len, false, true);
}

// RDRAM [addr, addr + len) about to be written by the CPU or a DMA: what of the depth image it covers
// goes into the GPU's depth before the next draw.
void glrWritten(struct N64* n, uint32_t addr, uint32_t len) {
	struct Glr* g = n->glr;
	if (g->zWidth && addr < g->zAddr + g->zBytes && addr + len > g->zAddr) {
		depthWritten(g, addr, addr + len);
	}
}

bool glrFastEffects(struct N64* n) {
	return n->glr && n->glr->fastEffects;
}

bool glrDrew(struct N64* n, uint32_t addr, uint32_t len) {
	struct Glr* g = n->glr;
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		uint32_t bytes = t->size == 3 ? 4 : t->size == 1 ? 1 : 2;
		uint32_t from = t->addr + (uint32_t) t->dirtyFrom * t->width * bytes, to = t->addr + (uint32_t) t->dirtyTo * t->width * bytes;
		if (t->texture && t->dirtyTo > t->dirtyFrom && addr < to && addr + len > from) {
			return true;
		}
	}
	return false;
}

// The VI's gamma on what a target holds (each channel the square root, as viGamma has it), in a
// texture of the same size (blit.frag's gamma). Returns NULL if that texture can't be made.
static GfxTexture* gammaPicture(struct Glr* g, struct Target* t) {
	int const w = (int) t->width * t->scale, h = t->height * t->scale;
	if (w > g->gammaWidth || h > g->gammaHeight) {
		endPass(g);
		gfxDestroyTexture(g->device, g->gammaTexture);
		g->gammaWidth = w > g->gammaWidth ? w : g->gammaWidth;
		g->gammaHeight = h > g->gammaHeight ? h : g->gammaHeight;
		g->gammaTexture = gfxCreateTexture(g->device, &(struct GfxTextureInfo) { g->gammaWidth, g->gammaHeight, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED, 1 });
		if (!g->gammaTexture) {
			g->gammaWidth = g->gammaHeight = 0;
			return NULL;
		}
	}
	static const int none[4] = { 0 };
	blitInto(g, g->gammaTexture, (int) t->width, 0, t->height, t->scale, 1, t->texture, none);
	return g->gammaTexture;
}

// Where in a target the VI's picture starts, from origin's offset there. A picture that starts near a
// row's end and runs past it starts left of the next row (an origin a few pixels before a row).
static void pictureStart(uint32_t offset, uint32_t stride, uint32_t bytes, int width, int* x, int* y) {
	*x = (int) (offset % (stride * bytes) / bytes);
	*y = (int) (offset / (stride * bytes));
	if (*x > (int) stride / 2 && *x + width > (int) stride) {
		*x -= (int) stride;
		++*y;
	}
}

// Runs once a field. With FLE, it writes into RDRAM the pixels copied back at the last field (the GPU has
// had a field to copy them), and starts copying back, without waiting, what each target drew if the CPU
// has read it since. Then it sends the field's work to the GPU.
void glrField(struct N64* n) {
	struct Glr* g = n->glr;
	use(g);
	for (int i = 0; n->fle && i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		if (!t->texture || !t->pack || t->packTo <= t->packFrom) {
			continue;
		}
		uint32_t const bytes = t->size == 3 ? 4 : t->size == 1 ? 1 : 2, start = t->addr + (uint32_t) t->packFrom * t->width * bytes;
		const uint32_t* image = gfxReadbackWait(g->device, t->pack);
		if (image) {
			g->own = t;
			n64RdramWrite(n, start & (RDRAM_SIZE - 1), (uint32_t) (t->packTo - t->packFrom) * t->width * bytes);
			g->own = NULL;
			forgetRows(g, start, (uint32_t) (t->packTo - t->packFrom) * t->width * bytes, t);
			// Copy them out in one pass first, because the mapping may be uncached.
			memcpy(g->image, image, (size_t) (t->packTo - t->packFrom) * t->width * 4);
			storePixels(n, t, t->packFrom, t->packTo, g->image);
			t->given = false;
		}
		t->packFrom = t->packTo = 0;
	}
	for (int i = 0; n->fle && i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		if (!t->texture || !t->readSince || t->dirtyTo <= t->dirtyFrom) {
			continue;
		}
		t->readSince = false;
		flushBatch(n, g);
		size_t const size = (size_t) t->width * (size_t) (t->dirtyTo - t->dirtyFrom) * 4;
		const struct Target* was = &g->quick.target[i];
		if (g->quickSaved && was->packTo > was->packFrom && t->pack == was->pack) {
			t->pack = g->sparePack[i], t->packSize = g->spareSize[i];
			g->sparePack[i] = NULL, g->spareSize[i] = 0;
		}
		if (size > t->packSize) {
			gfxDestroyReadback(g->device, t->pack);
			t->pack = gfxCreateReadback(g->device, size);
			t->packSize = t->pack ? size : 0;
		}
		if (!t->pack) {
			continue;
		}
		GfxTexture* source = t->texture;
		if (t->scale > 1) {
			blitRows(g, t, t->dirtyFrom, t->dirtyTo, false);
			source = g->native;
		}
		endPass(g);
		gfxReadTexture(g->device, t->pack, source, 0, t->dirtyFrom, (int) t->width, t->dirtyTo - t->dirtyFrom);
		// This is work for the GPU this field, so the turn ends for it below and the copy runs while the
		// next field does.
		n->stats.glRows += (uint64_t) (t->dirtyTo - t->dirtyFrom);
		t->packFrom = t->dirtyFrom, t->packTo = t->dirtyTo;
	}
	// Send the field's work to the GPU by ending gfx's turn (FLE's copies then run while the next field
	// does). Only do it after a field that gave the GPU work. A game that draws a frame every few fields,
	// like a 1998 action adventure, gives the GPU a whole frame's work in one field. A turn for each field
	// would then wait for that frame's end two fields later (gfx keeps three turns), while a turn for each
	// frame waits two frames later. While a target's pass is open (a frame drawn across fields), the turn
	// ends when the pass does. Ending a turn inside a pass ends the pass and begins it again, which costs
	// a tiler a load and a store of the target and costs every GPU a wait. After six fields the turn ends
	// anyway. With FLE it ends at once, because its copies are for the next field.
	uint64_t const work = n->stats.glBatches + n->stats.glTextures + n->stats.glRows + n->stats.glTargetRows + n->stats.glSyncs;
	if (work != g->turnWork) {
		g->turnWork = work;
		g->turnDue = true;
	}
	if (!g->turnDue || (g->pass && !n->fle && ++g->turnWaited < 6)) {
		return;
	}
	endTurn(g);
}

// Returns the texture of the color image the VI shows from origin (width by rows pixels, stride pixels a
// row, size 2 or 3) if the GPU drew some of those rows since its pixels last went back to RDRAM. The
// texture has row 0 first and is at the target's scale; with gamma it is a texture of its own. x and y
// get the picture's first pixel in it, and rows the number of rows (both fields of an interlaced
// picture). Returns NULL otherwise, since RDRAM has the picture.
struct GfxTexture* glrPicture(struct N64* n, uint32_t origin, uint32_t stride, int size, int width, bool gamma, int* rows, int* x, int* y) {
	struct Glr* g = n->glr;
	uint32_t const bytes = size == 3 ? 4 : 2;
	for (int pass = 0; pass < 2; ++pass) {
		for (int i = 0; i < TARGETS; ++i) {
			struct Target* t = &g->target[i];
			// A VI line every other row of the image: an interlaced field, shown with the other.
			bool const laced = stride == t->width * 2;
			if (!t->texture || t->size != size || (t->width != stride && !laced) || t->dirtyTo <= t->dirtyFrom || origin < t->addr) {
				continue;
			}
			int col, row;
			pictureStart(origin - t->addr, t->width, bytes, width, &col, &row);
			int const count = laced ? *rows * 2 : *rows;
			row = laced ? row & ~1 : row;
			if (!pass ? row < t->dirtyFrom || row + count > t->dirtyTo : row + count > TARGET_ROWS || row >= t->dirtyTo || row + count <= t->dirtyFrom) {
				continue;
			}
			use(g);
			flushBatch(n, g);
			// A target the GPU drew part of: the rows it didn't draw come from RDRAM (borders a game
			// clears once, rows given back).
			if (pass) {
				if (row + count > t->height) {
					grow(n, g, t, (row + count + 15) & ~15);
				}
				if (row < t->dirtyFrom) {
					loadPixels(n, g, t, row, t->dirtyFrom);
				}
				if (row + count > t->dirtyTo) {
					loadPixels(n, g, t, t->dirtyTo, row + count);
				}
			}
			*x = col;
			*y = row;
			*rows = count;
			endPass(g);
			n->glrScale = t->scale;
			GfxTexture* const shown = gamma ? gammaPicture(g, t) : NULL;
			return shown ? shown : t->texture;
		}
	}
	return NULL;
}

// Reads back a picture (from glrPicture) as drawn, at scale times its size with row 0 first. For tests.
bool glrRead(struct N64* n, struct GfxTexture* picture, int x, int y, int w, int h, uint32_t* out) {
	struct Glr* g = n->glr;
	if (!g || !picture || x < 0 || y < 0) {
		return false;
	}
	int const k = n->glrScale > 0 ? n->glrScale : g->scale;
	use(g);
	flushBatch(n, g);
	endPass(g);
	size_t const size = (size_t) (w * k) * (size_t) (h * k) * 4;
	GfxReadback* r = readbackOf(g, size);
	if (!r) {
		return false;
	}
	gfxReadTexture(g->device, r, picture, x * k, y * k, w * k, h * k);
	const void* pixels = gfxReadbackWait(g->device, r);
	if (pixels) {
		memcpy(out, pixels, size);
	}
	return pixels != NULL;
}

bool glrShows(struct N64* n, uint32_t origin) {
	struct Glr* g = n->glr;
	g->zMark = true;
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		if (t->texture && origin >= t->addr && origin - t->addr < t->width * 4 * 8) {
			use(g);
			flushBatch(n, g);
			endPass(g);
			gfxFlush(g->device);
			return true;
		}
	}
	return false;
}

// RDRAM [addr, addr + len) about to be read: the GPU's rows there go back. Rows at the end of what a
// color image drew go back alone (the VI's filters read a row of the image before the one shown,
// which the GPU may still be drawing); anything else gives everything back.
void glrSyncRange(struct N64* n, uint32_t addr, uint32_t len) {
	struct Glr* g = n->glr;
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		uint32_t const from = t->addr + (uint32_t) t->dirtyFrom * row, to = t->addr + (uint32_t) t->dirtyTo * row;
		if (!t->texture || t->dirtyTo <= t->dirtyFrom || addr >= to || addr + len <= from) {
			continue;
		}
		int const first = (int) ((addr > from ? addr - t->addr : from - t->addr) / row);
		if (first <= t->dirtyFrom || addr + len < to) {
			glrSync(n);
			return;
		}
		use(g);
		flushBatch(n, g);
		// Given back before they're written, so the write isn't taken for this target's drawing.
		int const last = t->dirtyTo;
		t->dirtyTo = first;
		writePixels(n, t, first, last);
	}
}

bool glrLost(const struct Glr* g) {
	return g && gfxLost(g->device);
}

void glrLoseAt(struct Glr* g, int n) {
	gfxLoseAt(g->device, n);
}

void glrSync(struct N64* n) {
	struct Glr* g = n->glr;
	g->fastValid = false;
	++n->stats.glSyncs;
	use(g);
	flushBatch(n, g);
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &g->target[i];
		int rows = t->marked > t->dirtyTo ? t->marked : t->dirtyTo;
		if (t->texture && rows) {
			markPages(n, t->addr, (uint32_t) rows * t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2), false);
		}
		if (t->texture && t->dirtyTo > t->dirtyFrom) {
			writePixels(n, t, t->dirtyFrom, t->dirtyTo);
			t->dirtyFrom = t->dirtyTo = 0;
		}
		// RDRAM may change before the GPU draws here again.
		t->loadedRows = 0;
		t->marked = 0;
	}
	n->rdpPending = false;
}

// The pending programs made, for up to ms milliseconds (all of them for a negative ms).
static void makePending(struct Glr* g, double ms) {
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	g->preloading = true;
	while (g->pendingDone < g->pendingCount) {
		program(g, g->pending[g->pendingDone++]);
		clock_gettime(CLOCK_MONOTONIC, &t);
		if (ms >= 0 && (double) (t.tv_sec - t0.tv_sec) * 1e3 + (double) (t.tv_nsec - t0.tv_nsec) / 1e6 >= ms) {
			break;
		}
	}
	g->preloading = false;
}

// Reads a setting from the frontend, or from the environment if the frontend has none.
static const char* settingOf(struct N64* n, const char* name) {
	const char* v = n->settings ? n->settings(name) : NULL;
	return v ? v : getenv(name);
}

struct Glr* glrCreate(struct N64* n) {
	char error[256] = "no host gives the GPU renderer a device";
	struct Glr* g = calloc(1, sizeof(*g));
	if (!g) {
		return NULL;
	}
	g->host = n->glrHost;
	g->device = g->host.make ? g->host.make(g->host.user, error, sizeof(error)) : NULL;
	g->batch = malloc((size_t) BATCH_VERTICES * VERTEX_WORDS * 4);
	g->image = malloc(1024 * TARGET_ROWS * 4);
	g->queue = malloc(sizeof(*g->queue) * QUEUE);
	if (!g->device || !g->batch || !g->image || !g->queue) {
		fprintf(stderr, "GPU renderer unavailable (%s), using the RDP\n", g->device ? "out of memory" : error);
		glrDestroy(g);
		n->rdpGl = false;
		return NULL;
	}
	GfxDevice* d = g->device;
	const struct GfxCaps* caps = gfxCaps(d);
	g->vulkan = strstr(caps->renderer, "(Vulkan") != NULL;
	const char* readBackSetting = settingOf(n, "N64_GL_READBACK");
	g->gpuOnly = readBackSetting && strcmp(readBackSetting, "0") == 0;
	const char* scale = settingOf(n, "N64_GL_SCALE");
	g->scale = scale && *scale >= '1' && *scale <= '8' ? *scale - '0' : 1;
	// No larger than the GPU's images can be.
	while (g->scale > 1 && 1024 * g->scale > caps->maxTextureSize) {
		--g->scale;
	}
	n->glrScale = g->scale;
	const char* scaling = settingOf(n, "N64_GL_SCALING");
	g->internal = scaling && !strcmp(scaling, "internal");
	const char* seal = settingOf(n, "N64_GL_SEAL");
	g->seal = seal && *seal == '1' ? 0.5f : 0;
	const char* fetch = settingOf(n, "N64_GL_FETCH");
	g->fetch = caps->framebufferFetch && !(fetch && *fetch == '0');
	// The coverage model is on by default at the native scale, where it matches the RDP exactly. At
	// larger scales it is the RDP's coverage as if it drew at that scale, and Adreno takes much longer
	// for a 1998 action adventure's pictures. Even at native it slows that game down on Adreno, more on
	// GL than on Vulkan. Turbo leaves it off. N64_GL_COVERAGE (the core's Edge Coverage option) set to 1
	// turns it on at any scale, and 0 turns it off.
	const char* coverage = settingOf(n, "N64_GL_COVERAGE");
	g->cover = g->fetch && (coverage && *coverage ? *coverage != '0' : g->scale == 1 && !n->fle);
	// At the native scale the coverage model tests depth the RDP's way, against the depth image's own words
	// (N64_GL_DEPTH_WORDS=0 uses the GPU's depth instead). Turbo's triangles come without the depth and
	// shade it steps (hle.c triangle's lean ones).
	const char* words = settingOf(n, "N64_GL_DEPTH_WORDS");
	g->depthWords = g->cover && g->scale == 1 && !n->fle && !(words && *words == '0');
	// Mali's GL gives the shader wrong words from a target that is masked off, so a draw that only compares
	// depth writes them back there. The Pi's GPU (V3D) draws wrong if it does.
	g->wordsBack = g->depthWords && caps->gl && strstr(caps->renderer, "Mali");
	// The RDP's own shade steps take 16 more varyings than colours do. On the Pi's GPU (V3D) that leaves too few
	// registers for four threads: most of these shaders run with two, and games lost 6 to 8% of their speed.
	const char* shadeWords = settingOf(n, "N64_GL_SHADE_WORDS");
	g->shadeWords = g->depthWords && (shadeWords && *shadeWords ? *shadeWords != '0' : !strstr(gfxCaps(g->device)->renderer, "V3D"));
	g->vertexFloats = g->shadeWords ? VERTEX_WORDS : VERTEX_FLOATS;
	// The RDP's decals into 8-bit images (a 2000 3D platformer's shadows) and the GPU's depth: by default
	// they're drawn without a depth test, which can spill a shadow past an edge. N64_GL_DEPTH_BACK (the
	// core's Decal Depth option) 1 copies the GPU's depth back to RDRAM first (depthToRdram), which is
	// exact but has the CPU wait for the GPU's drawing so far (a fifth of a 2000 3D platformer's speed on
	// an Adreno 740), and 0 leaves RDRAM's depth as it is.
	const char* back = settingOf(n, "N64_GL_DEPTH_BACK");
	g->depthBack = back && *back == '0' ? DEPTH_BACK_OFF : back && *back == '1' ? DEPTH_BACK_EXACT : DEPTH_BACK_FAST;
	const char* msaa = settingOf(n, "N64_GL_MSAA");
	if (msaa && atoi(msaa) > 1) {
		fprintf(stderr, "GPU renderer: no multisampling yet (N64_GL_MSAA)\n");
	}
	const char* effects = settingOf(n, "N64_GL_FB_EFFECTS");
	g->fastEffects = effects && !strcmp(effects, "fast");
	const char* shaders = settingOf(n, "N64_GL_SHADERS");
	g->fle = n->fle;
	g->simple = g->fle || (shaders && !strcmp(shaders, "fast"));
	const char* filter = settingOf(n, "N64_GL_FILTER");
	g->filter = filter && !strcmp(filter, "smooth") ? 1 : filter && !strcmp(filter, "sharp") ? 2 : 0;
	g->variant = (g->simple ? 2u : 0u) | (g->fle ? 4u : 0u) | (uint32_t) g->filter << 3;
	const char* background = settingOf(n, "N64_GL_BACKGROUND");
	g->wait = background && *background == '0';
	if (g->scale > 1) {
		g->native = gfxCreateTexture(d, &(struct GfxTextureInfo) { 1024, TARGET_ROWS, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED, 1 });
	}
	// The combiner built four ways (with and without DEPTH and FETCH), the passes over a target, the
	// coverage mark and the depth upload from RDRAM.
	static const struct GfxCode draws[5] = { GFX_CODE(draw_frag), GFX_CODE(depth_draw_frag), GFX_CODE(fetch_draw_frag), GFX_CODE(fetch_depth_draw_frag),
		                                     GFX_CODE(fetch_words_draw_frag) };
	static const struct GfxCode shadeWordsDraw = GFX_CODE(fetch_words_shade_draw_frag);
	static const char* const names[5] = { "draw", "draw (depth)", "draw (fetch)", "draw (fetch, depth)", "draw (fetch, depth words)" };
	struct GfxProgramInfo info = { .vertex = GFX_CODE(draw_vert), .constantBytes = 32, .specs = 6 };
	for (int l = 0; l < LEVELS; ++l) {
		info.bindings[l] = GFX_BIND_TEXTURE;
	}
	info.bindings[BIND_UNIFORMS] = GFX_BIND_UNIFORM;
	bool made = true;
	for (int i = 0; i < 5; ++i) {
		bool const fetches = (i & 2) || i == 4;
		if ((fetches && !g->fetch) || (i == 4 && !g->depthWords)) {
			continue;
		}
		info.vertex = g->shadeWords && i == 4 ? (struct GfxCode) GFX_CODE(shade_draw_vert) : (struct GfxCode) GFX_CODE(draw_vert);
		info.fragment = g->shadeWords && i == 4 ? shadeWordsDraw : draws[i];
		info.bindings[BIND_TARGET] = fetches ? GFX_BIND_TARGET : GFX_BIND_NONE;
		info.bindings[BIND_WORDS] = i == 4 ? GFX_BIND_TARGET : GFX_BIND_NONE;
		info.name = names[i];
		made = (g->draw[i] = gfxCreateProgram(d, &info)) && made;
	}
	g->blit = gfxCreateProgram(d, &(struct GfxProgramInfo) { .vertex = GFX_CODE(blit_vert), .fragment = GFX_CODE(blit_frag),
	                                                         .bindings = { GFX_BIND_TEXTURE }, .constantBytes = 16, .specs = 1, .name = "blit" });
	g->mark = gfxCreateProgram(d, &(struct GfxProgramInfo) { .vertex = GFX_CODE(mark_draw_vert), .fragment = GFX_CODE(blit_frag),
	                                                         .bindings = { [0] = GFX_BIND_TEXTURE, [BIND_UNIFORMS] = GFX_BIND_UNIFORM },
	                                                         .constantBytes = 16, .specs = 1, .name = "mark" });
	g->depthProgram = gfxCreateProgram(d, &(struct GfxProgramInfo) { .vertex = GFX_CODE(blit_vert), .fragment = GFX_CODE(depth_frag),
	                                                                 .bindings = { GFX_BIND_TEXTURE }, .constantBytes = 16, .name = "depth" });
	// Without it the RDP's decals into 8-bit images go without the GPU's depth.
	g->depthRead = gfxCreateProgram(d, &(struct GfxProgramInfo) { .vertex = GFX_CODE(blit_vert), .fragment = GFX_CODE(depthread_frag),
	                                                              .bindings = { GFX_BIND_TEXTURE }, .constantBytes = 16, .name = "depth read" });
	if (!made || !g->blit || !g->mark || !g->depthProgram || (g->scale > 1 && !g->native)) {
		fprintf(stderr, "GPU renderer unavailable (%s), using the RDP\n", gfxError(d));
		glrDestroy(g);
		n->rdpGl = false;
		return NULL;
	}
	fprintf(stderr, "GPU renderer on %s%s%s%s\n", caps->renderer, g->fetch ? " (blending in the shader)" : "", g->cover ? " (coverage)" : "",
	        g->depthWords ? (g->shadeWords ? " (depth and shade words)" : " (depth words)") : "");
	// Make the pipeline for the program for any key first, in the background.
	struct GfxState any = { 0 };
	vertexState(g, &any);
	any.depthTest = any.depthWrite = !g->depthWords, any.depthCompare = GFX_LESS_EQUAL;
	any.specs[5] = g->variant | 1;
	gfxPrepare(d, drawProgram(g, 0, true), &any, layoutOf(g));
	if (g->depthWords) {
		// Drawing without depth masks the words off, which can take a pipeline of its own.
		any.noTargets = 2;
		gfxPrepare(d, drawProgram(g, 0, true), &any, layoutOf(g));
	}
	// The programs the game used before, made now rather than at the draws that first need them.
	const char* precompile = settingOf(n, "N64_GL_PRECOMPILE");
	bool const preload = !(precompile && *precompile == '0'), stepped = precompile && *precompile == '2';
	if (glesCacheDirectory()[0] && n->rom && n->romSize >= 0x40) {
		snprintf(g->keysPath, sizeof(g->keysPath), "%s/%08x%08x.keys", glesCacheDirectory(), be32(n->rom + 0x10), be32(n->rom + 0x14));
		FILE* f = preload ? fopen(g->keysPath, "r") : NULL;
		unsigned long long combine;
		unsigned modes, lod, flags;
		int compareNoise, room = 0;
		while (f && fscanf(f, "%llx %x %x %x %d", &combine, &modes, &lod, &flags, &compareNoise) == 5) {
			if (g->pendingCount == room) {
				room = room ? 2 * room : 256;
				struct ProgramKey* more = realloc(g->pending, (size_t) room * sizeof(*more));
				if (!more) {
					break;
				}
				g->pending = more;
			}
			// Skip keys from the other coverage setting, since they would never draw.
			if (((flags & CVG_ON) != 0) == g->cover) {
				g->pending[g->pendingCount++] = (struct ProgramKey) { combine, modes, lod, flags, compareNoise != 0 };
			}
		}
		if (f) {
			fclose(f);
		}
		// A frontend showing the progress makes them a few a frame, before the game runs.
		if (g->pending && !stepped) {
			makePending(g, -1);
			free(g->pending);
			g->pending = NULL;
		}
	}
	return g;
}

bool glrPrecompile(struct N64* n, double ms, int* done, int* total) {
	if (n->rdpGl && !n->glr) {
		n->glr = glrCreate(n);
	}
	struct Glr* g = n->glr;
	if (!g || !g->pending) {
		return false;
	}
	makePending(g, ms);
	*done = g->pendingDone;
	*total = g->pendingCount;
	if (g->pendingDone == g->pendingCount) {
		free(g->pending);
		g->pending = NULL;
	}
	return true;
}

// A save state loaded under the renderer: the RDP's generations start over, so nothing cached by
// them holds. The GPU's depth stays, as the pictures do: a picture drawn over several fields goes on with it,
// and RDRAM doesn't have it.
void glrStateLoaded(struct Glr* g) {
	memset(g->tileTexture, 0, sizeof(g->tileTexture));
	for (int i = 0; i < TARGETS; ++i) {
		g->target[i].given = false;
	}
	g->queueRead = g->queueWrite;
	g->fastValid = false;
}

// A full save state loaded: what the renderer drew belongs to the machine before it, so its pictures
// and draws not yet made are dropped (nothing goes back to RDRAM) and the targets fill from the loaded
// RDRAM again. The programs stay, so nothing compiles again.
void glrStateReplaced(struct Glr* g) {
	glrStateLoaded(g);
	quickDone(g);
	g->zWidth = 0, g->zPending = false;
	g->batchCount = 0;
	g->stateSet = false;
	for (int i = 0; i < TARGETS; ++i) {
		g->target[i].dirtyFrom = g->target[i].dirtyTo = 0;
		g->target[i].loadedRows = 0;
		g->target[i].marked = 0;
		g->target[i].packFrom = g->target[i].packTo = 0;
	}
}

// A save state holds what the GPU drew, but the machine that made it goes on as if it hadn't been saved:
// rewind takes one each frame, and pictures given to RDRAM for good would show at its size, not the scale.
// Those RDRAM has from the last one aren't given again.
void glrOwned(struct N64* n, struct GlrOwned* o) {
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &n->glr->target[i];
		o->rows[i].from = t->dirtyFrom, o->rows[i].to = t->dirtyTo, o->rows[i].loaded = t->loadedRows;
		o->rows[i].marked = t->marked, o->rows[i].packFrom = t->packFrom, o->rows[i].packTo = t->packTo;
		if (t->given) {
			t->dirtyFrom = t->dirtyTo = 0;
		}
	}
	memcpy(o->flags, n->pageFlags, sizeof(o->flags));
	o->pending = n->rdpPending;
}

void glrOwn(struct N64* n, const struct GlrOwned* o) {
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &n->glr->target[i];
		t->dirtyFrom = o->rows[i].from, t->dirtyTo = o->rows[i].to, t->loadedRows = o->rows[i].loaded;
		t->marked = o->rows[i].marked, t->packFrom = o->rows[i].packFrom, t->packTo = o->rows[i].packTo;
		t->given = t->dirtyTo > t->dirtyFrom;
	}
	for (size_t p = 0; p < sizeof(o->flags); ++p) {
		n->pageFlags[p] = (uint8_t) ((n->pageFlags[p] & ~PAGE_RDP) | (o->flags[p] & PAGE_RDP));
	}
	n->rdpPending = o->pending;
}

void glrOwnedSame(struct N64* n, struct GlrOwned* o, const uint8_t* ram, const uint8_t* hidden, const uint8_t* packed) {
	for (int i = 0; i < TARGETS; ++i) {
		const struct Target* t = &n->glr->target[i];
		uint32_t const row = t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2);
		uint32_t const from = t->addr + (uint32_t) o->rows[i].from * row, to = t->addr + (uint32_t) o->rows[i].to * row;
		if (!t->texture || to <= from || to > n->ramSize || memcmp(n->rdram + from, ram + from, to - from) ||
		    memcmp(packed + from / 8, hidden + from / 8, (to + 7) / 8 - from / 8)) {
			o->rows[i].from = o->rows[i].to = 0;
		}
	}
}

void glrOwnLoaded(struct N64* n, const struct GlrOwned* o) {
	for (int i = 0; i < TARGETS; ++i) {
		struct Target* t = &n->glr->target[i];
		if (o->rows[i].to > o->rows[i].from) {
			t->dirtyFrom = o->rows[i].from, t->dirtyTo = t->marked = o->rows[i].to;
			markPages(n, t->addr, (uint32_t) t->marked * t->width * (t->size == 3 ? 4 : t->size == 1 ? 1 : 2), true);
			n->rdpPending = true;
		}
	}
}

// Called when the device or its GL context was used outside the renderer since it last drew, such as the
// frontend drawing in the context between frames or the core handing it a picture. The renderer's pass,
// which ended there (gfxVkShow and gfxGlForget end it), begins again at its next draw, and gfx's GL
// backend sets up again what it relies on. A Vulkan device keeps its state in each command buffer.
void glrForget(struct N64* n) {
	struct Glr* g = n->glr;
	if (!g) {
		return;
	}
	use(g);
	endPass(g);
	if (gfxCaps(g->device)->gl) {
		gfxGlForget(g->device);
	}
}

void glrDestroy(struct Glr* g) {
	if (!g) {
		return;
	}
	GfxDevice* d = g->device;
	if (d) {
		use(g);
		endPass(g);
		quickDone(g);
		for (int i = 0; i < TARGETS; ++i) {
			gfxDestroyTexture(d, g->target[i].texture);
			gfxDestroyTexture(d, g->keptTarget[i].texture);
			gfxDestroyReadback(d, g->target[i].pack);
			gfxDestroyReadback(d, g->sparePack[i]);
		}
		for (int i = 0; i < TEXTURES; ++i) {
			gfxDestroyTexture(d, g->textures[i].texture);
		}
		gfxDestroyTexture(d, g->depth);
		gfxDestroyTexture(d, g->words);
		gfxDestroyTexture(d, g->keptDepth.texture);
		gfxDestroyTexture(d, g->keptWords.texture);
		gfxDestroyTexture(d, g->native);
		gfxDestroyTexture(d, g->gammaTexture);
		gfxDestroyTexture(d, g->zTexture);
		gfxDestroyTexture(d, g->zCopy);
		gfxDestroyTexture(d, g->zRead);
		gfxDestroyReadback(d, g->readback);
		for (int i = 0; i < 5; ++i) {
			gfxDestroyProgram(d, g->draw[i]);
		}
		gfxDestroyProgram(d, g->blit);
		gfxDestroyProgram(d, g->mark);
		gfxDestroyProgram(d, g->depthProgram);
		gfxDestroyProgram(d, g->depthRead);
		if (g->host.drop) {
			g->host.drop(g->host.user, d);
		}
	}
	free(g->pending);
	free(g->batch);
	free(g->image);
	free(g->queue);
	free(g);
}
