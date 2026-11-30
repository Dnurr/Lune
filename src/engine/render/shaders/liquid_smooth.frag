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

const int MAX_RADIUS = 24;

// A bilateral Gaussian along smoothDir (the passes alternate horizontal and vertical): the radius
// is `smoothing` drop radii at this depth, in pixels (at most MAX_RADIUS); neighbors more than two
// drop radii nearer are another part of the liquid and skipped, farther ones clamped, so the
// silhouette doesn't grow into the background.
float smoothDepth(ivec2 pixel)
{
    float d0 = texelFetch(depthIn, pixel, 0).r;
    if (d0 <= 0.0 || liquid.y <= 0.0) return d0;

    float dropRadius   = liquid.x > 0.0 ? liquid.x : 0.04;
    float pixelPerUnit = screen.y / (2.0 * d0 * projInfo.y);
    
    float R = clamp(liquid.y * dropRadius * pixelPerUnit, 1.0, float(MAX_RADIUS));

    float sigma  = 0.5 * R;
    
    ivec2 dir  = ivec2(smoothDir.xy);
    ivec2 last = ivec2(screen.xy) - 1;
    
    float sum = 0.0, weights = 0.0;
    float threshold = 2.0 * dropRadius;
    for (int k = -MAX_RADIUS; k <= MAX_RADIUS; ++k)
    {
        if (float(abs(k)) > R) continue;
        float dk = texelFetch(depthIn, clamp(pixel + dir * k, ivec2(0), last), 0).r;
        if (dk <= 0.0) continue;
        if (dk < d0 - threshold) continue;
        dk = min(dk, d0 + threshold);
        float w = exp(-float(k * k) / (2.0 * sigma * sigma));
        sum += w * dk;
        weights += w;
    }

    return weights > 0.0 ? sum / weights : d0;
}

void main()
{
    fragColor = vec4(smoothDepth(ivec2(gl_FragCoord.xy)), 0.0, 0.0, 1.0);
}
