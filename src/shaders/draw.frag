#version 450
// The RDP's combiner and blender for a primitive's pixels (glr.c). It does rdp.c's integer math, the
// texture addressing and filter, the level of detail, the dither and the noise. It is built either for
// one key (the combine mode, the modes, the level of detail and a few flags) or for any key.
//
// The key comes in as specialization constants, so a pipeline made for a key only has that key's paths,
// just as a GLSL program written for it would. The GL backend turns them into #defines. With DYNAMIC the
// key comes from push constants instead. That gives one pipeline for every key, which draws while the
// key's own pipeline is built in the background.
//
// There are five builds. The plain one lets the GPU's blend unit blend with the image, as glr.c's modes
// say. FETCH reads the image's pixel where it draws (framebuffer fetch) and blends the way the RDP does.
// Each of those also comes with DEPTH, which writes the fragment's depth (the primitive's depth,
// MODE_PRIM_DEPTH). Pipelines that don't need it leave DEPTH out so the GPU can test depth early.
//
// With FETCH and the coverage model (glr.c CVG_ON), the image's alpha holds the RDP's coverage in its top
// 3 bits, plus 16 to mark a pixel as drawn (glr.c COVER_DRAWN). Each triangle's samples come from its
// edges, and the shader decides whether to keep the pixel, blends it and writes its coverage the way
// rdp.c shadePixel does. WORDS adds the depth image's words as a second target, so the coverage path can
// test and write depth with the RDP's own rules rather than the GPU's depth test.
// SHADE adds the RDP's own steps for the shade, in place of colours the GPU interpolates.

// The combine mode's high and low words, the modes (glr.c's MODE_*) and the level of detail. In LOD,
// bit 0 means it's worked out, 1 that it picks the tiles, 2 sharpen, 3 detail, bits 4-6 hold the
// primitive's levels and 8-12 the minimum. Bit 16 is chroma keying, 17 that the last cycle reads texel 1
// (the next pixel's texel 0), and 18 mid-texel sampling.
layout(constant_id = 0) const uint KEY_HI = 0u;
layout(constant_id = 1) const uint KEY_LO = 0u;
layout(constant_id = 2) const uint MODES = 0u;
layout(constant_id = 3) const uint LOD = 0u;
// 1: the first cycle reads the last COMBINED. Bits 1-2: the alpha dither (3 for none). 8: the alpha
// compare is against noise. From bit 4 up: the coverage model's modes (coverFlags).
layout(constant_id = 4) const uint FLAGS = 0u;
// 1: DYNAMIC. 2: Shader Accuracy Fast (SIMPLE), which does the combiner and perspective in the GPU's
// floats with no dither. 4: FLE, where the GPU's sampler samples the tiles it can wrap and filter.
// Bits 3-4: the texture filter (0 the RDP's, 1 all four texels, 2 none).
layout(constant_id = 5) const uint VARIANT = 0u;
const bool DYNAMIC = (VARIANT & 1u) != 0u;
const bool SIMPLE = (VARIANT & 2u) != 0u;
const bool FLE = (VARIANT & 4u) != 0u;
const uint TEX_FILTER = (VARIANT >> 3u) & 3u;

// The same block as draw.vert's. It holds the tiles' addressing (uTile, three per tile: shiftS, shiftT,
// sl, tl; sh, th, cmS, cmT; maskS, maskT, bilinear, FLE's sampler) and the images (width, height, fold,
// period).
layout(std140, set = 0, binding = 8) uniform Draw {
	vec4 prim, env, fog, blend, lastCombined;
	vec2 size, k;
	float primLod, primDepth;
	int persp, scale;
	ivec4 tile[24];
	ivec4 image[8];
	// The scissor's left and right edges for the samples, in the form coverage() uses
	ivec4 cover;
	// Chroma keying's center, scale and width per channel (setKey)
	vec4 keyCenter, keyScale, keyWidth;
} u;
// The key for DYNAMIC: the words above, then the flags laid out as in FLAGS (read combined, alpha
// dither, compare noise, the coverage model's modes).
layout(push_constant) uniform Any {
	uvec4 key;
	uvec4 flags;
} any;

layout(set = 0, binding = 0) uniform highp sampler2D uTex0;
layout(set = 0, binding = 1) uniform highp sampler2D uTex1;
layout(set = 0, binding = 2) uniform highp sampler2D uTex2;
layout(set = 0, binding = 3) uniform highp sampler2D uTex3;
layout(set = 0, binding = 4) uniform highp sampler2D uTex4;
layout(set = 0, binding = 5) uniform highp sampler2D uTex5;
layout(set = 0, binding = 6) uniform highp sampler2D uTex6;
layout(set = 0, binding = 7) uniform highp sampler2D uTex7;
#ifdef FETCH
layout(input_attachment_index = 0, set = 0, binding = 10) uniform subpassInput target;
#endif
#ifdef WORDS
// The depth image's words as the RDP keeps them (glr.c depthWords), read and written where the pixel is.
layout(input_attachment_index = 1, set = 0, binding = 11) uniform highp usubpassInput words;
#endif

#ifndef SHADE
layout(location = 0) in vec4 vShade;
#endif
layout(location = 1) in vec3 vTex;
// The primitive's number, then its depth slope (bits 0-15) and whether the RDP draws its rows from right
// to left (bit 16)
layout(location = 2) flat in uvec2 vSeq;
// The primitive's edges (glr.c coverEdges)
layout(location = 3) flat in ivec4 vEdges0;
layout(location = 4) flat in ivec4 vEdges1;
// Its depth (rdpTriangleSteps): the value on the major edge at row 0, then its steps per row, across and
// down
layout(location = 5) flat in ivec4 vDepth;
#ifdef SHADE
// Its shade (rdpTriangleSteps): the value at row 0, its steps down the major edge and across, the correction
// to the edge, and the step down for the samples
layout(location = 6) flat in uvec4 vShadeAt;
layout(location = 7) flat in uvec4 vShadeRow;
layout(location = 8) flat in uvec4 vShadeX;
layout(location = 9) flat in uvec4 vShadeBack;
layout(location = 10) flat in uvec4 vShadeDown;
#endif

layout(location = 0) out vec4 color;
#ifdef WORDS
layout(location = 1) out uvec4 wordOut;
#endif

// The key's words (hi, lo, modes, lod) and flags, read from the constants or, with DYNAMIC, the push
// constants.
uint keyWord(int i) {
	if (DYNAMIC) return any.key[i];
	return i == 0 ? KEY_HI : i == 1 ? KEY_LO : i == 2 ? MODES : LOD;
}
bool readsCombined() { return DYNAMIC ? any.flags.x != 0u : (FLAGS & 1u) != 0u; }
uint alphaDither() { return DYNAMIC ? any.flags.y : (FLAGS >> 1u) & 3u; }
bool compareNoise() { return DYNAMIC ? any.flags.z != 0u : (FLAGS & 8u) != 0u; }
// The coverage model's modes (glr.c CVG_*): 1 on, 2 samples taken from the edges (otherwise all are in),
// 4 antialiasing, bits 3-4 cvg_dest, 32 color on coverage, 64 image read, 128 force blend, 256 coverage
// times alpha, 512 alpha as coverage. With WORDS: 1024 depth compare, 2048 depth update, bits 12-13 the
// depth mode.
uint coverFlags() { return DYNAMIC ? any.flags.w : FLAGS >> 4u; }

int slopeOf() { return int(vSeq.y & 0xFFFFu); }
// The way along a row the RDP goes, which is where the next pixel is.
int rowStep() { return (vSeq.y & 0x10000u) != 0u ? -1 : 1; }

vec3 e8(vec3 v) { return floor(v * 255.0 + 0.5); }
float e8(float v) { return floor(v * 255.0 + 0.5); }
// rdp.c's clamp9. The combiner keeps 9 bits, where 0x100-0x17F saturate and 0x180-0x1FF are negative.
vec4 clamp9(vec4 v) { v = mod(v, 512.0); return mix(mix(v, vec4(255.0), step(256.0, v)), vec4(0.0), step(384.0, v)); }
// The first cycle's 9-bit result as the second cycle reads it: rdp.c ext9 for its A, B and D inputs,
// and sign9 for its multiplier.
vec3 x9(vec3 v) { v = floor(v * 255.0 + 0.5); return v - 512.0 * step(384.0, v); }
float x9(float v) { v = floor(v * 255.0 + 0.5); return v - 512.0 * step(384.0, v); }
vec3 s9(vec3 v) { v = floor(v * 255.0 + 0.5); return v - 512.0 * step(256.0, v); }
float s9(float v) { v = floor(v * 255.0 + 0.5); return v - 512.0 * step(256.0, v); }

// Returns a texel and the next one on each axis (the coordinate one whole texel on, as the filter takes
// it) as s0, s1, t0, t1, along with the first texel's fractions. Shifting and clamping match rdp.c
// (texClamp): a shift left keeps 16 bits, below 0 goes to 0, and from the tile's end on it's the last
// texel with no fraction. Both axes are done at once, with c,
// shift, lo, hi, cm and mask holding a value per axis. Whatever depends only on the tile is the same for
// the whole draw, so the compiler works it out once in the shader's preamble. Per pixel there are only
// selects, shifts and masks, never an integer multiply, which takes three instructions on Adreno.
ivec4 wrapCoords(ivec2 c, ivec2 shift, ivec2 lo, ivec2 hi, ivec2 cm, ivec2 mask, out ivec2 frac) {
	bvec2 down = lessThan(shift, ivec2(11));
	c = clamp(c, -0x8000, 0x7FFF);
	c = (c << mix(32 - shift, ivec2(0), down)) >> mix(ivec2(16), shift, down);
	c -= lo << 3;
	ivec4 m = mask.xxyy;
	bvec4 has = notEqual(m, ivec4(0));
	bvec2 clampIt = bvec2(uvec2(notEqual(cm & 2, ivec2(0))) | uvec2(not(has.xz)));
	c = mix(c, mix(max(c, 0), (((hi >> 2) - (lo >> 2)) & 0x3FF) << 5, greaterThanEqual(c, (hi - lo) << 3)), clampIt);
	frac = c & 31;
	ivec4 p = ivec4(c.x, c.x + 32, c.y, c.y + 32);
	ivec4 i = p >> 5;
	// Mirror: a set bit m flips the bits below it. Shifting bit m up to the sign and back gives all ones.
	ivec4 mirror = mix(ivec4(0), ivec4(-1), bvec4(uvec4(notEqual(cm.xxyy & 1, ivec4(0))) & uvec4(has)));
	i ^= ((i << (31 - m)) >> 31) & mirror;
	// Mask: keep the bits below m, or all of them if there's no mask.
	return i & mix(ivec4(-1), (ivec4(1) << m) - 1, has);
}
// Rows past the image's period (TMEM wrapping) repeat the rows one period earlier. The remainder is
// done in floats, which can be off by one, and then corrected.
ivec4 rowWrap(ivec4 j, int period) {
	j -= ivec4(vec4(j) / float(period)) * period;
	return j + ivec4(lessThan(j, ivec4(0))) * period - ivec4(greaterThanEqual(j, ivec4(period))) * period;
}

// The RDP's divide (rdp.c texCoords). It normalizes w's top 15 bits, looks up the reciprocal in a
// table, and saturates products that fall outside 16 bits.
const ivec2 rcpTable[64] = ivec2[64](
	ivec2(0x4000, -1008), ivec2(0x3f04, -976), ivec2(0x3e10, -952), ivec2(0x3d22, -920), ivec2(0x3c3c, -892), ivec2(0x3b5d, -872),
	ivec2(0x3a83, -840), ivec2(0x39b1, -820), ivec2(0x38e4, -800), ivec2(0x381c, -776), ivec2(0x375a, -756), ivec2(0x369d, -736),
	ivec2(0x35e5, -716), ivec2(0x3532, -700), ivec2(0x3483, -680), ivec2(0x33d9, -664), ivec2(0x3333, -648), ivec2(0x3291, -628),
	ivec2(0x31f4, -620), ivec2(0x3159, -600), ivec2(0x30c3, -588), ivec2(0x3030, -572), ivec2(0x2fa1, -560), ivec2(0x2f15, -548),
	ivec2(0x2e8c, -536), ivec2(0x2e06, -524), ivec2(0x2d83, -512), ivec2(0x2d03, -500), ivec2(0x2c86, -492), ivec2(0x2c0b, -480),
	ivec2(0x2b93, -468), ivec2(0x2b1e, -460), ivec2(0x2aab, -452), ivec2(0x2a3a, -440), ivec2(0x29cc, -432), ivec2(0x2960, -424),
	ivec2(0x28f6, -416), ivec2(0x288e, -408), ivec2(0x2828, -400), ivec2(0x27c4, -392), ivec2(0x2762, -384), ivec2(0x2702, -376),
	ivec2(0x26a4, -368), ivec2(0x2648, -364), ivec2(0x25ed, -356), ivec2(0x2594, -348), ivec2(0x253d, -344), ivec2(0x24e7, -340),
	ivec2(0x2492, -332), ivec2(0x243f, -324), ivec2(0x23ee, -320), ivec2(0x239e, -316), ivec2(0x234f, -308), ivec2(0x2302, -304),
	ivec2(0x22b6, -296), ivec2(0x226c, -296), ivec2(0x2222, -288), ivec2(0x21da, -284), ivec2(0x2193, -280), ivec2(0x214d, -276),
	ivec2(0x2108, -268), ivec2(0x20c5, -268), ivec2(0x2082, -260), ivec2(0x2041, -260));
int rdpDivide(int st, int w, bool carry, int shift, int rcp) {
	if (carry) return 0x7FFF;
	int prod = int(uint(st) * uint(rcp));
	int mask = ((1 << 30) - 1) & -((1 << 29) >> shift);
	int outside = prod & mask;
	if (outside != mask && outside != 0) {
		int shifted = shift != 14 ? prod >> (13 - shift) : prod;
		return (shifted & (1 << 29)) == 0 ? 0x7FFF : -0x8000;
	}
	return shift != 14 ? prod >> (13 - shift) : int(uint(prod) << 1);
}
// A rectangle's S and T stepped as the RDP does, where glr.c sends them in the edges (edge 6 below zero).
ivec2 rectangleCoord(int ahead) {
	ivec2 p = ivec2(gl_FragCoord.xy) + ivec2(ahead, 0);
	p = (vEdges1.z & 1) != 0 ? p.yx : p;
	return clamp(ivec2(vEdges0.x + p.x * vEdges0.y, vEdges0.z + p.y * vEdges0.w) >> 5, ivec2(-0x10000), ivec2(0xFFFF));
}
// (ahead: so many of the GPU's pixels to the right)
ivec2 texCoord(int ahead) {
	vec3 top = vTex + (float(ahead) - 0.5) * dFdx(vTex) - 0.5 * dFdy(vTex);
	int s, tt;
	if (u.persp != 0) {
		int w = int(floor(top.z * 32767.0));
		bool carry = w <= 0;
		w &= 0x7FFF;
		// Get the top bit from the float's exponent. 0 has no top bit and gets the largest shift.
		// findMSB would do, but GLSL ES 3.00 and GL 3.30, which gfx's GL backend targets, don't have it.
		int shift = min(14 - ((floatBitsToInt(float(w)) >> 23) - 127), 14);
		int norm = (w << shift) & 0x3FFF;
		ivec2 e = rcpTable[norm >> 8];
		int rcp = ((e.y * (norm & 0xFF)) >> 10) + e.x;
		s = rdpDivide(int(floor(top.x * 32.0 + 0.01)), w, carry, shift, rcp);
		tt = rdpDivide(int(floor(top.y * 32.0 + 0.01)), w, carry, shift, rcp);
	} else if (vEdges1.z < 0) {
		return rectangleCoord(ahead);
	} else {
		s = int(floor(top.x * 32.0 + 0.01)), tt = int(floor(top.y * 32.0 + 0.01));
	}
	return ivec2(clamp(s, -0x10000, 0xFFFF), clamp(tt, -0x10000, 0xFFFF));
}
// Shader Accuracy Fast does the divide in floats. The RDP's divide works out to s * 2^15 / w, where w
// is q * 2^15.
vec2 texCoordFloat(int ahead) {
	vec3 top = vTex + (float(ahead) - 0.5) * dFdx(vTex) - 0.5 * dFdy(vTex);
	return top.xy * 32.0 / (u.persp != 0 ? top.z : 1.0);
}
ivec2 texCoordSimple(int ahead) {
	if (vEdges1.z < 0) return rectangleCoord(ahead);
	return ivec2(clamp(floor(texCoordFloat(ahead) + 0.01), -65536.0, 65535.0));
}
// Finds where the image keeps the tile's four filter texels (s0 t0, s1 t0, s0 t1, s1 t1). A column past
// the fold moves two rows down per fold, and then rows wrap.
void tileTexels(ivec4 image, ivec2 s, ivec2 tt, out ivec4 x, out ivec4 y) {
	ivec4 ss = s.xyxy, ts = tt.xxyy;
	if (image.z < 0) {
		ivec4 i = (ts * -image.z + ss) & (image.w - 1);
		x = i & 63, y = (ts & 1) * (image.w >> 6) + (i >> 6);
		return;
	}
	if (image.z != 0) {
		ivec4 q = ivec4(vec4(ss) / float(image.z));
		q += ivec4(greaterThanEqual(ss - q * image.z, ivec4(image.z))) - ivec4(lessThan(ss - q * image.z, ivec4(0)));
		ss -= q * image.z;
		ts += 2 * q;
	}
	if (image.w != 0) ts = rowWrap(ts, image.w);
	x = ss, y = ts;
}
// Finds where a tile's four texels around st are, and the fractions between them.
void tileAddress(ivec4 a, ivec4 b, ivec4 c, ivec4 image, ivec2 st, out ivec4 x4, out ivec4 y4, out ivec2 f) {
	ivec4 w = wrapCoords(st, a.xy, a.zw, b.xy, b.zw, c.xy, f);
	tileTexels(image, clamp(w.xy, 0, image.x - 1), clamp(w.zw, 0, image.y - 1), x4, y4);
}
// The RDP's filter over three of the four texels, weighted by the fractions, matching its integer math
// (rdp.c sampleAs). It works on the texels' 8 bits and rounds a result halfway between two values up, so
// it's the same on every GPU. It runs in floats because every value along the way is a whole number
// under 2^24, which floats hold exactly, and floats cost a GPU far less than integer multiplies. Texture
// Filtering Smooth uses all four texels, the way GPUs filter.
vec4 tileFilter(vec4 c0, vec4 c1, vec4 c2, vec4 c3, ivec2 f) {
	if (TEX_FILTER == 1u) return mix(mix(c0, c1, float(f.x) / 32.0), mix(c2, c3, float(f.x) / 32.0), float(f.y) / 32.0);
	// Mid-texel sampling: exactly between the four, their average.
	if ((keyWord(3) & 0x40000u) != 0u && f == ivec2(16)) return floor((floor((c0 + c1 + c2 + c3) * 255.0 + 0.5) + 2.0) / 4.0) / 255.0;
	bool upper = f.x + f.y >= 32;
	vec4 b = floor((upper ? c3 : c0) * 255.0 + 0.5), t10 = floor(c1 * 255.0 + 0.5), t01 = floor(c2 * 255.0 + 0.5);
	vec2 k = vec2(upper ? 32 - f.yx : f);
	return (floor(((t10 - b) * k.x + (t01 - b) * k.y + 16.0) * (1.0 / 32.0)) + b) / 255.0;
}
vec4 sampleTile(sampler2D t, ivec4 a, ivec4 b, ivec4 c, ivec4 image, ivec2 st) {
	ivec4 x4, y4;
	ivec2 f;
	tileAddress(a, b, c, image, st, x4, y4, f);
	vec4 c0 = texelFetch(t, ivec2(x4.x, y4.x), 0);
	if (c.z == 0 || TEX_FILTER == 2u) return c0;
	return tileFilter(c0, texelFetch(t, ivec2(x4.y, y4.y), 0), texelFetch(t, ivec2(x4.z, y4.z), 0), texelFetch(t, ivec2(x4.w, y4.w), 0), f);
}
// With FLE, a tile the GPU's sampler can wrap and filter (c.w set) is sampled by it at the texel the
// RDP's coordinate falls on, half a texel further on when filtering to match the RDP. Other tiles are
// sampled the RDP's way.
vec4 sampleFast(sampler2D t, ivec4 a, ivec4 b, ivec4 c, ivec4 image, vec2 stf, ivec2 st) {
	if (c.w == 0 || TEX_FILTER == 2u) return sampleTile(t, a, b, c, image, st);
	vec2 scale = vec2(a.x < 11 ? 1.0 / float(1 << a.x) : float(1 << (16 - a.x)), a.y < 11 ? 1.0 / float(1 << a.y) : float(1 << (16 - a.y)));
	vec2 texel = (stf * scale - vec2(a.zw) * 8.0) / 32.0 + (c.z != 0 ? 0.5 : 0.001);
	// (the one level there is, so the GPU has none to work out)
	return textureLod(t, texel / vec2(image.xy), 0.0);
}

// rdp.c's noise is a hash of the pixel (at the RDP's resolution), the primitive's number and what the
// noise is for (the combiner's channels 0-2, the dither 4, the alpha dither 5, the alpha compare 6).
// The pixel at the RDP's resolution is the GPU's pixel divided by the scale, done in floats because
// Adreno has no integer divide. The pixel's center, x + 0.5, is at least half a pixel inside the RDP's
// pixel, which is far more than the float error.
ivec2 rdpPixel() { return ivec2(gl_FragCoord.xy * (1.0 / float(u.scale))); }

uint pixelNoise(uint tag) {
	uvec2 p = uvec2(rdpPixel());
	uint h = p.x * 0x9E3779B1u ^ p.y * 0x85EBCA77u ^ vSeq.x * 0xC2B2AE3Du ^ tag;
	h ^= h >> 15;
	h *= 0x2C1B3C6Du;
	return h ^ (h >> 12);
}
vec3 noise() { return vec3(float((pixelNoise(0u) & 7u) << 6 | 32u) / 255.0); }

vec4 combined, tex0, tex1, shade;
vec3 mem;
float lodFrac;
const int bayer[16] = int[16](0, 4, 1, 5, 4, 0, 5, 1, 3, 7, 2, 6, 7, 3, 6, 2);
const int magic[16] = int[16](0, 6, 1, 7, 4, 2, 5, 3, 3, 5, 2, 4, 7, 1, 6, 0);

// Fetches a level's texel. It branches because the GPU can't pick a sampler by a number worked out per
// pixel.
vec4 levelTexel(int k, ivec2 p) {
	if (k == 0) return texelFetch(uTex0, p, 0);
	if (k == 1) return texelFetch(uTex1, p, 0);
	if (k == 2) return texelFetch(uTex2, p, 0);
	if (k == 3) return texelFetch(uTex3, p, 0);
	if (k == 4) return texelFetch(uTex4, p, 0);
	if (k == 5) return texelFetch(uTex5, p, 0);
	if (k == 6) return texelFetch(uTex6, p, 0);
	return texelFetch(uTex7, p, 0);
}
vec4 sampleLevel(int k, int levels, ivec2 st) {
	// (all eight tiles: the ninth is the first again)
	k = levels == 8 ? k & 7 : clamp(k, 0, levels - 1);
	ivec4 c = u.tile[3 * k + 2], x4, y4;
	ivec2 f;
	tileAddress(u.tile[3 * k], u.tile[3 * k + 1], c, u.image[k], st, x4, y4, f);
	vec4 c0 = levelTexel(k, ivec2(x4.x, y4.x));
	if (c.z == 0 || TEX_FILTER == 2u) return c0;
	return tileFilter(c0, levelTexel(k, ivec2(x4.y, y4.y)), levelTexel(k, ivec2(x4.z, y4.z)), levelTexel(k, ivec2(x4.w, y4.w)), f);
}

// The combiner's inputs for A (which is 0), B (1), the multiplier (2) and D (3). The colours are put
// together from their parts, as in rdp.comp: read as .rgb there, some came out as 0 on an Arm driver.
vec3 rgbIn(int which, int sel) {
	if (sel == 0) return vec3(combined.r, combined.g, combined.b);
	if (sel == 1) return vec3(tex0.r, tex0.g, tex0.b);
	if (sel == 2) return vec3(tex1.r, tex1.g, tex1.b);
	if (sel == 3) return vec3(u.prim.r, u.prim.g, u.prim.b);
	if (sel == 4) return vec3(shade.r, shade.g, shade.b);
	if (sel == 5) return vec3(u.env.r, u.env.g, u.env.b);
	if (which == 2) {
		if (sel == 6) return u.keyScale.rgb;
		if (sel == 7) return vec3(combined.a);
		if (sel == 8) return vec3(tex0.a);
		if (sel == 9) return vec3(tex1.a);
		if (sel == 10) return vec3(u.prim.a);
		if (sel == 11) return vec3(shade.a);
		if (sel == 12) return vec3(u.env.a);
		if (sel == 13) return vec3(lodFrac);
		if (sel == 14) return vec3(u.primLod);
		if (sel == 15) return vec3(u.k.y);
		return vec3(0.0);
	}
	if (which == 0 && sel == 7) return noise();
	// K4 from the color conversion (used for the hero's mouth in a 2001 3D platformer)
	if (which == 1 && sel == 7) return vec3(u.k.x);
	if (which == 1 && sel == 6) return u.keyCenter.rgb;
	return (which == 0 || which == 3) && sel == 6 ? vec3(1.0) : vec3(0.0);
}
float alphaIn(int sel, bool multiplier) {
	if (sel == 0) return multiplier ? lodFrac : combined.a;
	if (sel == 1) return tex0.a;
	if (sel == 2) return tex1.a;
	if (sel == 3) return u.prim.a;
	if (sel == 4) return shade.a;
	if (sel == 5) return u.env.a;
	return sel == 6 ? (multiplier ? u.primLod : 1.0) : 0.0;
}
// An input as the combiner's integer: 0-255, with 256 for one. After the first of two cycles, COMBINED
// is read as its 9 bits.
vec3 rgb8(int which, int sel, bool afterFirst) {
	if ((which == 0 || which == 3) && sel == 6) return vec3(256.0);
	vec3 v = rgbIn(which, sel);
	// K4 and K5 are 9 bits, read as the first cycle's result is.
	if (which == 1 && sel == 7) return x9(v);
	if (which == 2 && sel == 15) return s9(v);
	if (afterFirst && (sel == 0 || (which == 2 && sel == 7))) return which == 2 ? s9(v) : x9(v);
	return e8(v);
}
float alpha8(int sel, bool multiplier, bool afterFirst) {
	if (sel == 6 && !multiplier) return 256.0;
	float v = alphaIn(sel, multiplier);
	if (afterFirst && sel == 0 && !multiplier) return x9(v);
	return e8(v);
}
// Runs one combiner cycle in the RDP's integers: ((a - b) * m + d * 256 + 128) / 256 for color and
// alpha, kept in 9 bits and saturated the way the RDP does it. SIMPLE does it in floats clamped to 0-1.
// The first of two cycles leaves its 9 bits as they are, so the second can read them sign-extended.
void cycle(int which, bool first, bool afterFirst) {
	uint hi = keyWord(0), lo = keyWord(1);
	int a = int(which != 0 ? (hi >> 5) & 15u : (hi >> 20) & 15u), m = int(which != 0 ? hi & 31u : (hi >> 15) & 31u);
	int b = int(which != 0 ? (lo >> 24) & 15u : (lo >> 28) & 15u), d = int(which != 0 ? (lo >> 6) & 7u : (lo >> 15) & 7u);
	int aa = int(which != 0 ? (lo >> 21) & 7u : (hi >> 12) & 7u), ab = int(which != 0 ? (lo >> 3) & 7u : (lo >> 12) & 7u);
	int am = int(which != 0 ? (lo >> 18) & 7u : (hi >> 9) & 7u), ad = int(which != 0 ? lo & 7u : (lo >> 9) & 7u);
	if (SIMPLE) {
		combined = clamp(vec4((rgbIn(0, a) - rgbIn(1, b)) * rgbIn(2, m), (alphaIn(aa, false) - alphaIn(ab, false)) * alphaIn(am, true)) +
		                 vec4(rgbIn(3, d), alphaIn(ad, false)), 0.0, 1.0);
		return;
	}
	vec4 t = vec4((rgb8(0, a, afterFirst) - rgb8(1, b, afterFirst)) * rgb8(2, m, afterFirst),
	              (alpha8(aa, false, afterFirst) - alpha8(ab, false, afterFirst)) * alpha8(am, true, afterFirst)) +
	         vec4(rgb8(3, d, afterFirst), alpha8(ad, false, afterFirst)) * 256.0 + 128.0;
	combined = first ? mod(floor(t / 256.0), 512.0) / 255.0 : clamp9(floor(t / 256.0)) / 255.0;
}

// Chroma keying (rdp.c keyPixel): how near the last cycle's result is to the key, which becomes the alpha,
// and its A input, which becomes the color.
float chromaKey(bool afterFirst, out vec3 first) {
	uint hi = keyWord(0), lo = keyWord(1);
	first = rgb8(0, int((hi >> 5) & 15u), afterFirst);
	vec3 b = rgb8(1, int((lo >> 24) & 15u), afterFirst), scale = rgb8(2, int(hi & 31u), afterFirst), d = rgb8(3, int((lo >> 6) & 7u), afterFirst);
	ivec3 distance = (ivec3((first - b) * scale + d * 256.0 + 128.0) << 15) >> 15;
	distance = mix(distance, mix(-distance, 16 - distance, equal(distance & 15, ivec3(8))), greaterThan(distance, ivec3(0))) + (ivec3(u.keyWidth.rgb) << 4);
	first = clamp(first, 0.0, 255.0) / 255.0;
	return float(clamp(min(distance.x, min(distance.y, distance.z)), 0, 255)) / 255.0;
}

// The blender's inputs for a cycle's selections (P | A << 2 | M << 4 | B << 6). P and M pick the pixel,
// memory, the blend color or fog, and without FETCH the pixel stands in for memory. A picks the pixel
// alpha, fog alpha, shade alpha or 0.
vec3 blendColorIn(int sel) { sel &= 3; return sel < 2 ? combined.rgb : sel == 2 ? u.blend.rgb : u.fog.rgb; }
float blendAlphaIn(int sel) { sel &= 3; return sel == 0 ? combined.a : sel == 1 ? u.fog.a : sel == 2 ? shade.a : 0.0; }
vec3 fetchColorIn(int sel) { sel &= 3; return sel == 0 ? combined.rgb : sel == 1 ? mem : sel == 2 ? u.blend.rgb : u.fog.rgb; }
// Works out the blender's factors the way the RDP does, from alpha a scaled by keep. P gets a's top 5
// bits (fa) and M gets B's top 5 bits plus one (fb1), both over 32, with memory alpha taken as 1. If A
// is the pixel's alpha, B is 1 - A and the pixel is opaque, P passes through unchanged (reject).
void blendFactors(int sel, float keep, out float blendA8, out float fa, out float fb1, out float reject, out float blendA, out float blendB) {
	blendA8 = floor(blendAlphaIn(sel >> 2) * keep * 255.0 + 0.5);
	fa = floor(blendA8 / 8.0);
	int b = (sel >> 6) & 3;
	fb1 = b == 0 ? floor((255.0 - blendA8) / 8.0) + 1.0 : b == 3 ? 1.0 : 32.0;
	reject = ((sel >> 2) & 3) == 0 && b == 0 ? (blendA8 >= 255.0 ? 1.0 : 0.0) : 0.0;
	blendA = mix(fa / 32.0, 1.0, reject), blendB = mix(fb1 / 32.0, 0.0, reject);
}
// Writes P * A + M * B into combined.rgb, using the RDP's integers.
void blendFormula(int sel) {
	float blendA8, fa, fb1, reject, blendA, blendB;
	blendFactors(sel, 1.0, blendA8, fa, fb1, reject, blendA, blendB);
	combined.rgb = mix(clamp(floor((e8(blendColorIn(sel)) * fa + e8(blendColorIn(sel >> 4)) * fb1) / 32.0), 0.0, 255.0) / 255.0, blendColorIn(sel), reject);
}
// One cycle of rdp.c blendColor against the image's pixel (mem), in its integers, with 5-bit factors
// and memory alpha taken as full. The last cycle passes P through where the pixel is opaque and the
// factors are the pixel's alpha and 1 - A.
void fetchBlend(int sel, bool last) {
	float a8 = floor(clamp(blendAlphaIn(sel >> 2), 0.0, 1.0) * 255.0 + 0.5), fa = floor(a8 / 8.0);
	int b = (sel >> 6) & 3;
	if (b == 1) fa -= mod(floor(a8 / 8.0), 4.0);
	float fb1 = b == 0 ? floor((255.0 - a8) / 8.0) + 1.0 : b == 3 ? 1.0 : 32.0;
	vec3 o = mod(floor((e8(fetchColorIn(sel)) * fa + e8(fetchColorIn(sel >> 4)) * fb1) / 32.0), 256.0) / 255.0;
	combined.rgb = last && ((sel >> 2) & 3) == 0 && b == 0 && a8 >= 255.0 ? combined.rgb : o;
}
// Returns the dither matrix value for each channel, or three bits of noise for each.
ivec3 ditherMatrix(uint modes) {
	if ((modes & 0x80000000u) != 0u) {
		uint h = pixelNoise(4u);
		return ivec3(uvec3(h, h >> 3, h >> 6) & 7u);
	}
	ivec2 px = rdpPixel();
	int i = (px.y & 3) * 4 + (px.x & 3);
	return ivec3((modes & 64u) != 0u ? bayer[i] : magic[i]);
}
// rdp.c's dither. A channel whose low 3 bits are above the matrix value rounds up. A 16-bit image only
// keeps 5 bits, as the RDP's image would read back.
vec3 dither(vec3 rgb, ivec3 m, bool image16) {
	ivec3 o = ivec3(floor(rgb * 255.0 + 0.5));
	for (int i = 0; i < 3; ++i) if ((o[i] & 7) > m[i]) o[i] = min((o[i] & 0xF8) + 8, 255);
	if (image16) o = (o >> 3) << 3 | o >> 5;
	return vec3(o) / 255.0;
}

// Works out the RDP's samples for this pixel (rdp.c span and coverageMask) from the primitive's edges
// (glr.c coverEdges). There are two on each of the pixel's four sub-lines, at eighths 0 and 4 of the
// pixel on even sub-lines and 2 and 6 on odd ones. A sample is in if it lies at or after the left edge,
// before the right edge, and inside the scissor. The RDP rounds an edge to eighths, up to an odd one,
// which against an even eighth is the same as the edge itself. At a larger scale the GPU's pixels are
// the RDP's as it would draw at that scale. Returns how many samples are in. first says whether the
// first one is, and at gives the first one that is, as rdp.c sampleOffset has it (quarter pixels
// across, sub-lines down).
int coverage(out bool first, out ivec2 at) {
	ivec2 p = ivec2(gl_FragCoord.xy);
	int q = p.y << 2, ym = vEdges1.w & 0xFFFF;
	ivec4 j = ivec4(q) + ivec4(0, 1, 2, 3);
	// Each edge at the row's four sub-lines, with only one integer multiply per edge because each one
	// takes three instructions on Adreno.
	int dh = vEdges0.y, dm = vEdges0.w, dl = vEdges1.y;
	ivec4 h = ivec4(vEdges0.x + q * dh) + ivec4(0, dh, dh << 1, dh + (dh << 1));
	ivec4 m = ivec4(vEdges0.z + q * dm) + ivec4(0, dm, dm << 1, dm + (dm << 1));
	ivec4 l = ivec4(vEdges1.x + q * dl) + ivec4(0, dl, dl << 1, dl + (dl << 1));
	ivec4 minor = mix(l, m, lessThan(j, ivec4(ym)));
	bool flip = (vEdges1.w & 0x10000) != 0;
	ivec4 left = max(flip ? h : minor, ivec4(u.cover.x)), right = min(flip ? minor : h, ivec4(u.cover.y));
	// A sample is in when its unsigned distance from the left edge is less than the sub-line's width.
	// Sub-lines outside the primitive's rows have no width.
	bvec4 rows = bvec4(uvec4(greaterThanEqual(j, ivec4(vEdges1.z & 0xFFFF))) & uvec4(lessThan(j, ivec4((vEdges1.z >> 16) & 0xFFFF))));
	uvec4 width = uvec4(mix(ivec4(0), max(right - left, ivec4(0)), rows));
	ivec4 a = ivec4(p.x << 15) + ivec4(0, 8192, 0, 8192) - left;
	bvec4 inA = lessThan(uvec4(a), width), inB = lessThan(uvec4(a + 16384), width);
	first = inA.x;
	at = ivec2(0);
	for (int k = 3; k >= 0; --k) {
		if (inB[k]) at = ivec2(2 + (k & 1), k);
		if (inA[k]) at = ivec2(k & 1, k);
	}
	return int(dot(vec4(inA), vec4(1.0)) + dot(vec4(inB), vec4(1.0)));
}

#ifdef WORDS
// The depth image's words (rdp.c zCompress and zDecompress): 18 bits of depth kept as a 3-bit exponent and
// an 11-bit mantissa from bit 2. The low 2 bits and the 2 hidden bits (here bits 16-17) hold the depth
// slope's code.
const int zShift[8] = int[8](6, 5, 4, 3, 2, 1, 0, 0);
const int zBase[8] = int[8](0, 0x20000, 0x30000, 0x38000, 0x3C000, 0x3E000, 0x3F000, 0x3F800);
int zDecompress(int v) {
	int e = (v >> 13) & 7;
	return zBase[e] + (((v >> 2) & 0x7FF) << zShift[e]);
}
// The highest set bit of v, from 1 up to 2^24, where a float holds it exactly (GLSL ES 3.00 has no findMSB).
int topBit(int v) { return (floatBitsToInt(float(v)) >> 23) - 127; }
int zCompress(int z) {
	// The exponent counts the depth's top bits that are set, up to 7.
	int clear = (~z >> 11) & 0x7F;
	int e = clear == 0 ? 7 : 6 - topBit(clear);
	return ((e << 11) | (((z - zBase[e]) >> zShift[e]) & 0x7FF)) << 2;
}
int dzEncode(int v) {
	return ((v & 0xFF00) != 0 ? 8 : 0) | ((v & 0xF0F0) != 0 ? 4 : 0) | ((v & 0xCCCC) != 0 ? 2 : 0) | ((v & 0xAAAA) != 0 ? 1 : 0);
}
int highestBit(int v) { return v != 0 ? 1 << topBit(v) : 0; }
// The pixel's depth as rdp.c works it out at its first sample in (at): down the major edge to the row,
// back by the edge's fraction of a pixel, then across. The arithmetic wraps as the RDP's does.
int pixelDepth(ivec2 at) {
	ivec2 p = ivec2(gl_FragCoord.xy);
	int dh = vEdges0.y, dx = vDepth.z, dy = vDepth.w;
	bool offset = ((vEdges1.w & 0x10000) != 0) == (dh < 0);
	int xh = int(uint(vEdges0.x) + uint(p.y << 2) * uint(dh) + (offset ? 3u * uint(dh) : 0u));
	int diff = 0;
	if (offset) {
		int deh = vDepth.y & ~0x1FF, dyh = dy & ~0x1FF;
		diff = deh - (deh >> 2) - dyh + (dyh >> 2);
	}
	uint v = uint(vDepth.x) + uint(p.y) * uint(vDepth.y);
	uint row = ((v & ~0x1FFu) + uint(diff) - uint((xh >> 7) & 0xFF) * uint((dx >> 8) & ~1)) & ~0x3FFu;
	int z = int(row + uint(dx) * uint(p.x - (xh >> 15)));
	z = ((z >> 10) << 2) + at.x * (dx >> 10) + at.y * (dy >> 10);
	// rdp.c clampZ: 19 bits, then clamped to 18.
	z = (((z >> 5) - 0x20000) << 13 >> 13) + 0x20000;
	return clamp(z, 0, 0x3FFFF);
}
#ifdef SHADE
// The pixel's shade the same way (rdp.c rowAttributes and triangleAs): the steps wrap, so a colour that runs
// past its 9 bits comes round again, and of those 256 to 383 show as 255 and the rest above as 0.
vec4 pixelShade(ivec2 at) {
	ivec2 p = ivec2(gl_FragCoord.xy);
	int dh = vEdges0.y;
	bool offset = ((vEdges1.w & 0x10000) != 0) == (dh < 0);
	int xh = int(uint(vEdges0.x) + uint(p.y << 2) * uint(dh) + (offset ? 3u * uint(dh) : 0u));
	uvec4 row = (((vShadeAt + uint(p.y) * vShadeRow) & ~0x1FFu) + vShadeBack - uint((xh >> 7) & 0xFF) * (uvec4(ivec4(vShadeX) >> 8) & ~1u)) & ~0x3FFu;
	uvec4 v = row + vShadeX * uint(p.x - (xh >> 15));
	ivec4 s = ivec4(((((v >> 14) << 2) + uint(at.x) * (vShadeX >> 14) + uint(at.y) * vShadeDown) >> 4) & 0x1FFu);
	return vec4(mix(min(s, ivec4(255)), ivec4(0), greaterThan(s, ivec4(383)))) / 255.0;
}
#endif
#endif

// The RDP's bit-serial divider for an antialiased blend (rdp.c blendDivide). d holds the top bits of the
// factors' sum and n those of the blended sum.
vec3 divideBits(int d, ivec3 n) {
	int inv = ~d & 15;
	ivec3 partial = (ivec3(inv + 1) + (n >> 8)) & 7, res = ivec3(0);
	for (int k = 0; k < 8; ++k) {
		ivec3 bit = (n >> (7 - k)) & 1;
		bvec3 carry = notEqual(res & (0x100 >> k), ivec3(0));
		ivec3 t = mix(ivec3(d) + (partial << 1) + bit, ivec3(inv + 1) + (partial << 1) + bit, carry);
		partial = t & 7;
		res |= ((t >> 4) & 1) << (7 - k);
	}
	return vec3(res);
}
// One of the blender's color inputs (0-255): the pixel, memory, the blend color or fog.
vec3 blendPick(int sel, vec3 pixel, vec3 memory) {
	return sel == 0 ? pixel : sel == 1 ? memory : sel == 2 ? e8(u.blend.rgb) : e8(u.fog.rgb);
}
// rdp.c blendColor in its integers (all 0-255 here): P * A + M * (B + 1) over 32, or divided by the
// factors' sum through the divider. Memory alpha as B shifts the factors by the depth slopes'
// difference, which only WORDS knows for A.
vec3 rdpBlend(int sel, vec3 pixel, float pixelA, vec3 memory, float memoryA, float shadeA, bool divide, int shiftA, int shiftB) {
	int sa = (sel >> 2) & 3, sb = (sel >> 6) & 3;
	float a = sa == 0 ? pixelA : sa == 1 ? e8(u.fog.a) : sa == 2 ? shadeA : 0.0;
	float b = sb == 0 ? 255.0 - a : sb == 1 ? memoryA : sb == 2 ? 255.0 : 0.0;
	float fa = floor(a * 0.125), fb = floor(b * 0.125);
	if (sb == 1) {
		fa = floor(fa * exp2(-float(shiftA)));
		fa -= mod(fa, 4.0);
		fb = floor(fb * exp2(-float(shiftB)));
		fb += 3.0 - mod(fb, 4.0);
	}
	vec3 sum = blendPick(sel & 3, pixel, memory) * fa + blendPick((sel >> 4) & 3, pixel, memory) * (fb + 1.0);
	if (!divide) return mod(floor(sum * (1.0 / 32.0)), 256.0);
	float d = fa - mod(fa, 4.0) + fb - mod(fb, 4.0) + 4.0;
	vec3 n = mod(floor(sum * 0.25), 2048.0);
	// With memory alpha as B and a factor sum of at most 8, as on antialiased edges where the coverages
	// add up to less than 8, the divider gives the true quotient. Otherwise use its bit-serial result.
	if (sb == 1 && d <= 32.0) return floor((n + 0.5) / (d * 0.25));
	return divideBits(int(d) >> 2, ivec3(n));
}

void main() {
	uint modes = keyWord(2), lod = keyWord(3), cf = coverFlags();
	int cycleType = int(modes & 3u), first = int((modes >> 8) & 255u), last = int((modes >> 16) & 255u);
	bool ditherOn = (modes & 32u) != 0u && !SIMPLE, image16 = (modes & 128u) != 0u;
	// The coverage model (FETCH only): how many samples are in (all of them for a rectangle) and whether
	// the first one is. With antialiasing, a pixel with no samples in is dropped, and without it one whose
	// first sample is out, since the GPU draws a triangle grown past the samples (glr.c coverOutline).
	bool coverOn = false;
#ifdef FETCH
	coverOn = (cf & 1u) != 0u;
#endif
	bool masked = coverOn && (cf & 2u) != 0u && cycleType < 2, aa = (cf & 4u) != 0u;
	int samples = 8;
	bool firstIn = true;
	ivec2 sampleAt = ivec2(0);
	if (masked) samples = coverage(firstIn, sampleAt);
	bool none = masked && (aa ? samples == 0 : !firstIn);
	combined = readsCombined() ? u.lastCombined : vec4(0.0);
#ifdef SHADE
	shade = masked && (modes & 16u) != 0u ? pixelShade(sampleAt) : vec4(0.0);
#else
	shade = (modes & 16u) != 0u ? vShade : vec4(0.0);
	if (masked && (modes & 16u) != 0u) {
		// Take the shade at the first sample that is in (rdp.c sampleOffset), offset from the GPU pixel's
		// corner.
		vec4 across = dFdx(vShade), down = dFdy(vShade);
		shade = clamp(vShade + across * (float(sampleAt.x) * 0.25) + down * (float(sampleAt.y) * 0.25), 0.0, 1.0);
	}
#endif
	lodFrac = 0.0;
	tex0 = vec4(0.0), tex1 = vec4(0.0);
	// The next pixel's texel 0, which the last cycle reads as texel 1.
	bool next = (lod & 0x20000u) != 0u;
	vec4 nextTex = vec4(0.0);
	if ((modes & 8u) != 0u) {
		vec2 stf = vec2(0.0), nextStf = vec2(0.0);
		ivec2 st, nextSt = ivec2(0);
		if (FLE) {
			stf = texCoordFloat(0);
			st = ivec2(clamp(floor(stf + 0.01), -65536.0, 65535.0));
		} else if (SIMPLE) {
			st = texCoordSimple(0);
		} else {
			st = texCoord(0);
		}
		if (next) {
			// (one of the RDP's pixels, at any resolution)
			int ahead = u.scale * rowStep();
			if (FLE) {
				nextStf = texCoordFloat(ahead);
				nextSt = ivec2(clamp(floor(nextStf + 0.01), -65536.0, 65535.0));
			} else if (SIMPLE) {
				nextSt = texCoordSimple(ahead);
			} else {
				nextSt = texCoord(ahead);
			}
		}
		// rdp.c levelOfDetail's texel step to the next pixel and line. This comes before a pixel without
		// samples is discarded, because its neighbours take their steps from it too.
		int l = 0;
		if ((lod & 1u) != 0u) {
			vec2 fst = vec2(st);
			// (a step backwards counts as its complement)
			vec4 d = vec4(dFdx(fst) * float(rowStep()), dFdy(fst));
			d = max(d, -1.0 - d);
			l = int(max(max(d.x, d.y), max(d.z, d.w)));
		}
		if (none) discard;
		int maxLevel = int(lod >> 4) & 7, minLevel = int(lod >> 8) & 31;
		bool sharpen = (lod & 4u) != 0u, detail = (lod & 8u) != 0u;
		int levels = (lod & 2u) != 0u ? min(maxLevel + (detail ? 2 : 1), 8) : 0;
		if (levels == 0) {
			if (FLE) {
				tex0 = sampleFast(uTex0, u.tile[0], u.tile[1], u.tile[2], u.image[0], stf, st);
				tex1 = cycleType == 1 ? sampleFast(uTex1, u.tile[3], u.tile[4], u.tile[5], u.image[1], stf, st) : tex0;
				if (next) nextTex = sampleFast(uTex0, u.tile[0], u.tile[1], u.tile[2], u.image[0], nextStf, nextSt);
			} else {
				tex0 = sampleTile(uTex0, u.tile[0], u.tile[1], u.tile[2], u.image[0], st);
				tex1 = cycleType == 1 ? sampleTile(uTex1, u.tile[3], u.tile[4], u.tile[5], u.image[1], st) : tex0;
				if (next) nextTex = sampleTile(uTex0, u.tile[0], u.tile[1], u.tile[2], u.image[0], nextSt);
			}
		}
		if ((lod & 1u) != 0u) {
			// rdp.c levelOfDetail: the level, the fraction between levels and the tiles to sample.
			l = l >= 0x4000 ? (l & 0x3FFF) | 0x4000 : l;
			bool magnify = l < 32;
			int level = 0;
			for (int v = (l >> 5) & 0xFF; !magnify && v > 1; v >>= 1) ++level;
			bool distant = (l & 0x4000) != 0 || maxLevel == 0 || (!magnify && ((l & 0x6000) != 0 || level >= maxLevel));
			int near = !sharpen && !detail ? (distant ? 0xFF : 0) : sharpen ? (max(l, minLevel) << 3) | 0x100 : max(l, minLevel) << 3;
			int far = !sharpen && !detail ? (distant ? 0xFF : ((l << 3) >> level) & 0xFF) : ((l << 3) >> level) & 0xFF;
			int frac = (l & 0x4000) != 0 ? 0xFF : magnify ? near : far;
			lodFrac = float((frac & 0x100) != 0 ? (frac & 0x1FF) - 0x200 : frac) / 255.0;
			if (levels != 0) {
				int t1, t2;
				if (detail) {
					int at = distant ? maxLevel : level;
					t1 = at + (magnify ? 0 : 1), t2 = at + (!distant && !magnify ? 2 : 1);
				} else {
					t1 = distant ? maxLevel : level, t2 = distant || (!sharpen && magnify) ? t1 : t1 + 1;
				}
				tex0 = sampleLevel(t1, levels, st);
				tex1 = sampleLevel(t2, levels, st);
				if (next) nextTex = sampleLevel(t1, levels, nextSt);
			}
		}
	}
	if (none) discard;
	// The first cycle's alpha, for two-cycle mode's alpha compare.
	float firstAlpha = 0.0, keyAlpha = 0.0;
	bool keyed = (lod & 0x10000u) != 0u;
	if (cycleType == 2) {
		// Copy mode takes the texel as it is.
		combined = tex0;
	} else {
		if (cycleType == 1) {
			cycle(0, true, false);
			firstAlpha = combined.a;
			// The second cycle sees the pipelined texels, with texel 1 as texel 0 and the next pixel's texel
			// 0 as texel 1 (rdp.c's combinePixel).
			vec4 swapped = tex0;
			tex0 = tex1;
			tex1 = swapped;
		}
		if (next) tex1 = nextTex;
		vec3 keyColor = vec3(0.0);
		if (keyed) keyAlpha = chromaKey(cycleType == 1, keyColor);
		cycle(1, false, cycleType == 1);
		if (keyed) combined.rgb = keyColor;
	}
	if (!coverOn) {
		// With coverage times alpha, a pixel with no coverage left is dropped. With alpha as coverage,
		// alpha is full inside the primitive.
		if ((modes & 0x4000000u) != 0u && combined.a < 0.125) discard;
		if (keyed) combined.a = keyAlpha;
		if ((modes & 0x8000000u) != 0u) combined.a = 1.0;
	}
	// The alpha compare. Copy mode drops texels with no alpha, and the other modes drop pixels below the
	// blend alpha or noise (a 1998 spy action game's static). The coverage model does it further down.
	if ((modes & 4u) != 0u && (!coverOn || cycleType == 2)) {
		if (cycleType == 2 ? combined.a == 0.0 : compareNoise() ? combined.a * 255.0 < float(pixelNoise(6u) & 255u) : combined.a < u.blend.a) discard;
	}
#ifdef DEPTH
	gl_FragDepth = (modes & 0x2000000u) != 0u ? u.primDepth : gl_FragCoord.z;
#endif
#ifdef FETCH
	if (coverOn && cycleType < 2) {
		// rdp.c shadePixel from the combiner on, in its integers. The alpha dither is noise or the color's
		// matrix value, inverted in mode 1.
		int ad = 0;
		if (alphaDither() != 3u && !SIMPLE) {
			ivec2 ap = rdpPixel();
			int rgbMode = (modes & 0x80000000u) != 0u ? 2 : (modes & 32u) != 0u ? ((modes & 64u) != 0u ? 1 : 0) : 3;
			int i = (ap.y & 3) * 4 + (ap.x & 3), mv = rgbMode == 1 || rgbMode == 3 ? bayer[i] : magic[i];
			ad = alphaDither() == 2u ? int(pixelNoise(5u) & 7u) : alphaDither() == 1u ? ~mv & 7 : mv;
		}
		// Alpha with 255 counted as 256. Coverage times alpha scales the coverage, and alpha as coverage
		// replaces alpha with it. Otherwise alpha is dithered.
		bool timesAlpha = (cf & 256u) != 0u, alphaCvg = (cf & 512u) != 0u;
		float ca = e8(combined.a);
		float alpha = ca + floor((ca + 1.0) / 256.0);
		int cvg = samples;
		float scaled = float(cvg * 32);
		if (timesAlpha) {
			scaled = floor((alpha * float(cvg) + 4.0) * 0.125);
			cvg = int(scaled) >> 5;
		}
		alpha = clamp(alphaCvg ? scaled : keyed ? e8(keyAlpha) : alpha + float(ad), 0.0, 255.0);
		float shadeA = min(e8(shade.a) + float(ad), 255.0);
		if ((modes & 4u) != 0u) {
			// Two-cycle mode compares the first cycle's alpha, the same way.
			float reference = alpha;
			if (cycleType == 1) {
				float a0 = clamp9(vec4(floor(firstAlpha * 255.0 + 0.5))).x;
				a0 += floor((a0 + 1.0) / 256.0);
				a0 = alphaCvg ? (timesAlpha ? floor((a0 * float(samples) + 4.0) * 0.125) : float(samples * 32)) : a0 + float(ad);
				reference = clamp(a0, 0.0, 255.0);
			}
			if (reference < (compareNoise() ? float(pixelNoise(6u) & 255u) : e8(u.blend.a))) discard;
		}
		// The image's pixel. Its coverage comes from the image with image read and is full otherwise, and a
		// 16-bit image keeps 5 bits.
		vec4 image = subpassLoad(target);
		int memCvg = (cf & 64u) != 0u ? int(floor(image.a * 255.0 + 0.5)) >> 5 : 7;
		float memA = float(memCvg * 32);
		vec3 memory = floor(image.rgb * 255.0 + 0.5);
		if (image16) memory = vec3((ivec3(memory) >> 3) << 3);
		// Antialiasing doesn't blend over a pixel where the coverage would wrap past full. Without WORDS
		// the depth's "farther" is taken as true, since the GPU's depth test has passed.
		bool overflow = cvg + memCvg >= 8, forceBlend = (cf & 128u) != 0u;
		bool blend = forceBlend || (!overflow && aa);
		int shiftA = 0, shiftB = (vEdges1.w >> 17) & 7;
#ifdef WORDS
		// rdp.c's depth test against the word the image keeps. Its slope widens the test, and the slopes'
		// difference shifts the blender's factors.
		uint zFlags = (cf >> 10u) & 15u;
		int z = 0, dzEnc = 0;
		if ((zFlags & 3u) != 0u) {
			z = pixelDepth(sampleAt);
			dzEnc = dzEncode(slopeOf());
		}
		if ((zFlags & 1u) != 0u) {
			int stored = int(subpassLoad(words).x), word = stored & 0xFFFF;
			int oz = zDecompress(word), rawDzMem = (word & 3) << 2 | ((stored >> 16) & 3), dzMem = 1 << rawDzMem;
			shiftA = clamp(dzEnc - rawDzMem, 0, 4);
			shiftB = clamp(rawDzMem - dzEnc, 0, 4);
			bool coplanar = false;
			int exponent = (word >> 13) & 7;
			if (exponent < 3) {
				if (dzMem != 0x8000) {
					dzMem = max(dzMem << 1, 16 >> exponent);
				} else {
					coplanar = true;
					dzMem = 0xFFFF;
				}
			}
			int dzNew = highestBit((slopeOf() | dzMem) & 0xFFFF), dzShifted = dzNew << 3;
			bool farther = coplanar || z + dzShifted >= oz, infront = z < oz, nearer = coplanar || z - dzShifted <= oz, isMax = oz == 0x3FFFF;
			blend = forceBlend || (!overflow && aa && farther);
			int zMode = int(zFlags >> 2u);
			bool pass = isMax || (overflow ? infront : nearer);
			if (zMode == 1 && infront && farther && overflow) {
				// Interpenetration scales the coverage by how far in front it is.
				int e = dzEncode(dzNew & 0xFFFF);
				cvg = ((((oz >> e) - (z >> e)) & 15) * cvg >> 3) & 15;
				pass = true;
			} else if (zMode == 2) {
				pass = infront || isMax;
			} else if (zMode == 3) {
				pass = farther && nearer && !isMax;
			}
			if (!pass) discard;
		}
#endif
		// Antialiasing keeps a pixel with any coverage left. Without it the first sample decided
		// (none).
		if (aa && cvg == 0) discard;
		vec3 pixel = floor(combined.rgb * 255.0 + 0.5);
		// The first of two cycles always blends, without the divide, and its result becomes the last
		// cycle's pixel.
		if (cycleType == 1) pixel = rdpBlend(first, pixel, alpha, memory, memA, shadeA, false, shiftA, shiftB);
		vec3 o;
		if ((cf & 32u) != 0u && !overflow) {
			// Color on coverage: until the coverage wraps, the result is M (usually memory).
			o = blendPick((last >> 4) & 3, pixel, memory);
		} else if (!blend || (((last >> 2) & 3) == 0 && ((last >> 6) & 3) == 0 && alpha >= 255.0)) {
			// No blend, or an opaque pixel blended with A and 1 - A: the result is P.
			o = blendPick(last & 3, pixel, memory);
		} else {
			o = rdpBlend(last, pixel, alpha, memory, memA, shadeA, !forceBlend, shiftA, shiftB);
		}
		color.rgb = o / 255.0;
		if (ditherOn) color.rgb = dither(color.rgb, ditherMatrix(modes), image16);
		else if (image16) { ivec3 c5 = ivec3(o); c5 = (c5 >> 3) << 3 | c5 >> 5; color.rgb = vec3(c5) / 255.0; }
		// The coverage to store, as cvg_dest says: clamp (the sum when blending, else one less), wrap, zap
		// (full) or save.
		int dest = int(cf >> 3u) & 3;
		int kept = dest == 0 ? (blend ? cvg + memCvg : cvg - 1) : dest == 1 ? (cvg + memCvg) & 7 : dest == 2 ? 7 : memCvg;
		kept = (kept & 8) != 0 ? 7 : kept & 7;
		color.a = float(kept * 32 + 16) / 255.0;
#ifdef WORDS
		if ((zFlags & 2u) != 0u) wordOut = uvec4(uint(zCompress(z) | dzEnc >> 2) | uint(dzEnc & 3) << 16u);
		// Kept by a draw that only compares, where glr.c's wordsBack leaves the target on.
		else if ((zFlags & 1u) != 0u) wordOut = subpassLoad(words);
#endif
		return;
	}
	if (!coverOn && cycleType < 2) {
		// rdp.c shadePixel with the image's pixel. The first of two cycles blends, and the last one blends
		// with force blend (except at full alpha with the pixel's alpha and 1 - A). Then come the dither
		// and the cut to 5 bits.
		vec4 image = subpassLoad(target);
		if (alphaDither() != 3u && !SIMPLE) {
			// rdp.c ditherAt's alpha: noise or the color's matrix value (inverted in mode 1), added to the
			// pixel's alpha and the shade's alpha.
			ivec2 ap = rdpPixel();
			int rgbMode = (modes & 0x80000000u) != 0u ? 2 : (modes & 32u) != 0u ? ((modes & 64u) != 0u ? 1 : 0) : 3;
			int i = (ap.y & 3) * 4 + (ap.x & 3), mv = rgbMode == 1 || rgbMode == 3 ? bayer[i] : magic[i];
			int ad = alphaDither() == 2u ? int(pixelNoise(5u) & 7u) : alphaDither() == 1u ? ~mv & 7 : mv;
			combined.a = min(floor(combined.a * 255.0 + 0.5) + float(ad), 255.0) / 255.0;
			shade.a = min(floor(shade.a * 255.0 + 0.5) + float(ad), 255.0) / 255.0;
		}
		// The blender reads a 16-bit image's pixel as 5 bits per channel, with the low 3 bits clear.
		mem = image16 ? vec3((ivec3(floor(image.rgb * 255.0 + 0.5)) >> 3) << 3) / 255.0 : image.rgb;
		if (cycleType == 1) fetchBlend(first, false);
		if ((modes & (0x1000000u | 0x10000000u | 0x20000000u)) != 0u) fetchBlend(last, true);
		else combined.rgb = fetchColorIn(last);
		color = vec4(combined.rgb, 1.0);
		if (ditherOn) color.rgb = dither(color.rgb, ditherMatrix(modes), image16);
		else if (image16) { ivec3 o = ivec3(floor(color.rgb * 255.0 + 0.5)); o = (o >> 3) << 3 | o >> 5; color.rgb = vec3(o) / 255.0; }
		return;
	}
#endif
	// The first of two cycles always blends, mostly for fog. With memory as its M and 1 - A as B, the
	// image's share carries into the last cycle's blend with it: P * a1 * a2 + memory * (1 - a1 * a2).
	float memoryKeep = 1.0;
	if (cycleType == 1 && ((first >> 4) & 3) == 1 && ((first >> 6) & 3) == 0) {
		memoryKeep = blendAlphaIn(first >> 2);
		combined.rgb = blendColorIn(first);
	} else if (cycleType == 1) {
		blendFormula(first);
	}
	bool dithered = (modes & 0x1000000u) == 0u;
	if (cycleType < 2) {
		// The last cycle. With force blend and memory as M, the GPU blends P with the image, and other
		// inputs are blended here. Without force blend, P passes through.
		float blendA8, fa, fb1, reject, blendA, blendB;
		if ((modes & 0x10000000u) != 0u) {
			blendFormula(last);
			color = vec4(combined.rgb, blendAlphaIn(last >> 2));
		} else if ((modes & 0x20000000u) != 0u) {
			// Memory as P: M * B is done here and the GPU adds the image times A (through the blend
			// constant when A is constant).
			blendFactors(last, 1.0, blendA8, fa, fb1, reject, blendA, blendB);
			color = vec4(blendColorIn(last >> 4) * blendB, (modes & 0x40000000u) != 0u ? 1.0 : blendA);
		} else if ((modes & 0x1000000u) != 0u) {
			// The GPU blends P with the image. P * A is done here, slightly low so rounding goes down as the
			// RDP's does, and the GPU derives B, the destination's factor, from A itself.
			blendFactors(last, memoryKeep, blendA8, fa, fb1, reject, blendA, blendB);
			color = vec4(blendColorIn(last) * blendA - (1.0 - reject) * 0.49 / 255.0, mix(blendA8 / 255.0, 1.0, reject));
			// Where the GPU's blend keeps none of the image (B is zero, or B is 1 - A with A full, so no
			// blend), the shader dithers the color itself.
			int keep = (last >> 6) & 3;
			if (keep == 3) dithered = true;
			if (keep == 0) dithered = reject == 1.0;
		} else {
			color = vec4(blendColorIn(last), blendAlphaIn(last >> 2) * memoryKeep);
		}
	} else {
		color = combined;
	}
	if (ditherOn && dithered) color.rgb = dither(color.rgb, ditherMatrix(modes), image16);
	// Alpha in the image marks the pixels drawn, and blending adds the pixel's. With the coverage model a
	// copy keeps its texel's alpha as coverage, as the RDP writes it.
	if ((modes & 0x1000000u) == 0u && (modes & (0x20000000u | 0x40000000u)) != 0x20000000u) color.a = 1.0;
	if (coverOn) color.a = float((int(e8(combined.a)) >> 5) * 32 + 16) / 255.0;
}
