#version 440
#extension GL_GOOGLE_include_directive : enable

// Liquids, pass 1 (LiquidRenderer): the nearest sphere's view depth per pixel (liquidDepth, R32F,
// cleared to 0: no liquid). Each fragment is the point of its sphere seen through this pixel
// (the quad is camera-facing, so the point is the center plus the radius along
// (corner, sqrt(1 - |corner|^2)) in view space); the depth buffer keeps the nearest sphere, and
// spheres behind the meshes (sceneDistance) are dropped.

layout(location = 0) in vec2 v_corner;
layout(location = 1) in vec3 v_centerView;
layout(location = 2) in float v_radius;

layout(location = 0) out vec4 fragColor;

#include "liquid.glsl"

layout(binding = 1) uniform sampler2D sceneDistance; // the meshes' view depth per pixel

void main()
{
    float r2 = dot(v_corner, v_corner);
    if (r2 > 1.0)
        discard;
    vec3 n = vec3(v_corner, sqrt(1.0 - r2)); // view space: +z toward the camera
    vec3 p = v_centerView + n * v_radius;
    float depth = -p.z;
    if (attenuation.a > 0.5 && depth > texelFetch(sceneDistance, ivec2(gl_FragCoord.xy), 0).r)
        discard;
    gl_FragDepth = windowDepth(p);
    fragColor = vec4(depth, 0.0, 0.0, 1.0);
}
