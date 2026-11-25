#version 440
#extension GL_GOOGLE_include_directive : enable

// Liquids, pass 2 (LiquidRenderer): how much liquid the view ray crosses per pixel
// (liquidThickness, R16F, cleared to 0, added up: one / one blending). Each sphere adds its chord
// along the ray, 2 * radius * sqrt(1 - |corner|^2), unless it's behind the meshes.

layout(location = 0) in vec2 v_corner;
layout(location = 1) in vec3 v_centerView;
layout(location = 2) in float v_radius;

layout(location = 0) out vec4 fragColor;

#include "liquid.glsl"

layout(binding = 1) uniform sampler2D sceneDistance;

void main()
{
    float r2 = dot(v_corner, v_corner);
    if (r2 > 1.0)
        discard;
    float h = sqrt(1.0 - r2);
    if (attenuation.a > 0.5 && -(v_centerView.z + h * v_radius) > texelFetch(sceneDistance, ivec2(gl_FragCoord.xy), 0).r)
        discard;
    fragColor = vec4(2.0 * v_radius * h, 0.0, 0.0, 0.0);
}
