#version 440
#extension GL_GOOGLE_include_directive : enable

// Liquids, pass 3 (LiquidRenderer): one smoothing pass over the liquid's depth, along
// smoothDir (horizontal or vertical). SmoothPasses of them, alternating, ping-pong: the first
// reads liquidDepth, each next one the previous one's result. Writes the smoothed view depth
// (R32F), 0 where there's no liquid.

layout(location = 0) out vec4 fragColor;

#include "liquid.glsl"

layout(std140, binding = 1) uniform SmoothBuf {
    vec4 smoothDir; // xy: the direction, one pixel (1, 0) or (0, 1); z: this pass (0..), w: passes
};
layout(binding = 2) uniform sampler2D depthIn;     // the depth to smooth (view depth, 0: none)
layout(binding = 3) uniform sampler2D liquidDepth; // pass 1's, unsmoothed

// ---------------------------------------------------------------------------------------------
// Smoothing (Author). See "Liquids (Author)" in docs/materials.md.
// ---------------------------------------------------------------------------------------------

// Stand-in: no smoothing (the spheres stay spheres).
float smoothDepth(ivec2 pixel)
{
    return texelFetch(depthIn, pixel, 0).r;
}

void main()
{
    fragColor = vec4(smoothDepth(ivec2(gl_FragCoord.xy)), 0.0, 0.0, 1.0);
}
