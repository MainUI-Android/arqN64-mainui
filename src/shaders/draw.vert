#version 450
// The primitive's corners as glr.c sends them. aPos holds the position in the target's pixels at the
// RDP's resolution (x, y), the depth (z, the RDP's 18 bits divided by 0x3FFFF, a cleared pixel's value)
// and w. Then come the shade, the texture coordinates, the primitive's number for the noise and its
// depth slope, its edges for the coverage (glr.c coverEdges), and its depth as rdp.c steps it
// (rdpTriangleSteps). With SHADE the shade is the RDP's own numbers (rdpTriangleSteps) instead of colours.
layout(location = 0) in vec4 aPos;
#ifdef SHADE
layout(location = 1) in ivec4 aShade0;
// The texture coordinates (floats) and aSeq in one, for the attributes gfx has.
layout(location = 2) in ivec4 aTexSeq;
layout(location = 3) in ivec4 aShade1;
layout(location = 7) in ivec4 aShade2;
#else
layout(location = 1) in vec4 aShade;
layout(location = 2) in vec2 aTex;
layout(location = 3) in uvec2 aSeq;
#endif
layout(location = 4) in ivec4 aEdges0;
layout(location = 5) in ivec4 aEdges1;
layout(location = 6) in ivec4 aDepth;

// The same block as draw.frag's.
layout(std140, set = 0, binding = 8) uniform Draw {
	vec4 prim, env, fog, blend, lastCombined;
	vec2 size, k;
	float primLod, primDepth;
	int persp, scale;
	ivec4 tile[24];
	ivec4 image[8];
	ivec4 cover;
	vec4 keyCenter, keyScale, keyWidth;
} u;

// MARK builds the mark program, which only needs the position because blit.frag reads none of the rest.
#ifndef MARK
#ifndef SHADE
layout(location = 0) out vec4 vShade;
#endif
layout(location = 1) out vec3 vTex;
layout(location = 2) flat out uvec2 vSeq;
layout(location = 3) flat out ivec4 vEdges0;
layout(location = 4) flat out ivec4 vEdges1;
layout(location = 5) flat out ivec4 vDepth;
#ifdef SHADE
layout(location = 6) flat out uvec4 vShadeAt;
layout(location = 7) flat out uvec4 vShadeRow;
layout(location = 8) flat out uvec4 vShadeX;
layout(location = 9) flat out uvec4 vShadeBack;
layout(location = 10) flat out uvec4 vShadeDown;
#endif
#endif

void main() {
#ifndef MARK
#ifdef SHADE
	vec2 aTex = intBitsToFloat(aTexSeq.xy);
	uvec2 aSeq = uvec2(aTexSeq.zw);
	// rdpTriangleSteps' words taken apart, and rdp.c rowAttributes' correction for where the edge is.
	uvec4 a = uvec4(aShade0), b = uvec4(aShade1), c = uvec4(aShade2);
	vShadeAt = a;
	vShadeRow = b & 0x7FFFFFFu;
	vShadeX = ((a >> 25) << 5) | ((b >> 27) << 12) | ((c >> 18) << 17) | (((uvec4(aEdges1.w) >> uvec4(20, 21, 22, 23)) & 1u) << 31);
	uvec4 dy = (c & 0x3FFFFu) << 9, deh = vShadeRow & ~0x1FFu;
	bool offset = ((aEdges1.w & 0x10000) != 0) == (aEdges0.y < 0);
	vShadeBack = offset ? deh - (deh >> 2) - dy + (dy >> 2) : uvec4(0u);
	vShadeDown = dy >> 14;
#else
	vShade = aShade;
#endif
	vSeq = aSeq;
	vEdges0 = aEdges0;
	vEdges1 = aEdges1;
	vDepth = aDepth;
#endif
	// Depth in Vulkan's 0 to 1 range. gfx converts it to GL's range on GL.
	gl_Position = vec4(aPos.x / u.size.x * 2.0 - 1.0, aPos.y / u.size.y * 2.0 - 1.0, aPos.z * (262136.0 / 262143.0), 1.0);
#ifndef MARK
	float q = u.persp != 0 ? aPos.w : 1.0;
	vTex = vec3(aTex * q, q);
#endif
}
