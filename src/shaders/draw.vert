#version 450
// The primitive's corners as glr.c sends them. aPos holds the position in the target's pixels at the
// RDP's resolution (x, y), the depth (z, the RDP's 18 bits divided by 0x3FFFF, a cleared pixel's value)
// and w. Then come the shade, the texture coordinates, the primitive's number for the noise and its
// depth slope, its edges for the coverage (glr.c coverEdges), and its depth as rdp.c steps it
// (rdpTriangleDepth).
layout(location = 0) in vec4 aPos;
layout(location = 1) in vec4 aShade;
layout(location = 2) in vec2 aTex;
layout(location = 3) in uvec2 aSeq;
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
} u;

// MARK builds the mark program, which only needs the position because blit.frag reads none of the rest.
#ifndef MARK
layout(location = 0) out vec4 vShade;
layout(location = 1) out vec3 vTex;
layout(location = 2) flat out uvec2 vSeq;
layout(location = 3) flat out ivec4 vEdges0;
layout(location = 4) flat out ivec4 vEdges1;
layout(location = 5) flat out ivec4 vDepth;
#endif

void main() {
#ifndef MARK
	vSeq = aSeq;
	vEdges0 = aEdges0;
	vEdges1 = aEdges1;
	vDepth = aDepth;
#endif
	// Depth in Vulkan's 0 to 1 range. gfx converts it to GL's range on GL.
	gl_Position = vec4(aPos.x / u.size.x * 2.0 - 1.0, aPos.y / u.size.y * 2.0 - 1.0, aPos.z * (262136.0 / 262143.0), 1.0);
#ifndef MARK
	float q = u.persp != 0 ? aPos.w : 1.0;
	vShade = aShade;
	vTex = vec3(aTex * q, q);
#endif
}
