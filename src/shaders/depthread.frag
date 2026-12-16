#version 450
// Reads the GPU's depth back at the RDP's resolution (glr.c's depthToRdram): each pixel takes the depth at
// the middle of the scale-by-scale block it stands for (params.z the scale), as the RDP's 18 bits.
layout(set = 0, binding = 0) uniform highp sampler2D depth;
layout(push_constant) uniform Params {
	ivec4 params;
} p;

layout(location = 0) out uvec4 word;

void main() {
	ivec2 at = ivec2(gl_FragCoord.xy) * p.params.z + p.params.z / 2;
	word = uvec4(uint(clamp(texelFetch(depth, at, 0).r, 0.0, 1.0) * 262143.0 + 0.5), 0u, 0u, 0u);
}
