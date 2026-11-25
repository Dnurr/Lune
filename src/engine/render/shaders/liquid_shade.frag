#version 440
#extension GL_GOOGLE_include_directive : enable

// Liquids, pass 5 (LiquidRenderer::shade()): the liquid's color, fullscreen inside the scene pass.
// Where the smoothed depth is 0 there's no liquid: discard, the scene stays. Elsewhere the output
// replaces the scene's pixel (no blending): it has to include what's behind the liquid, refracted
// and absorbed (sceneColor holds the scene so far, opaque and see-through meshes, with mips).

layout(location = 0) out vec4 fragColor;

#include "liquid.glsl"
#include "spectral.glsl" // spectralCoefficients(), spectralEval(), spectralCieAt() (bindings 25..27)

// mesh.frag's lights and environment (the same blocks and maps, from the Renderer).
#define MAX_LIGHTS 8 // Renderer::MaxLights
struct Light
{
    vec4 position;  // xyz: world position (point lights), w: type (0 directional, 1 point)
    vec4 direction; // xyz: the direction a directional light travels, w: size (point: radius)
    vec4 color;     // rgb: linear color, w: intensity -> radiance = color.rgb * color.w
};
layout(std140, binding = 1) uniform lightsBuf {
    ivec4 lightCount; // x: number of lights in use (the rest: see mesh.frag)
    Light lights[MAX_LIGHTS];
    mat4 sceneViewProj;
    vec4 sceneInfo;
};
layout(std140, binding = 2) uniform environmentBuf {
    mat4 envRotation; // world direction -> environment direction: mat3(envRotation) * dir
    vec4 envParams;   // x: intensity, y: prefiltered max mip (levels - 1)
};
layout(binding = 3) uniform samplerCube irradianceMap; // diffuse, already divided by PI
layout(binding = 4) uniform samplerCube prefilteredMap; // specular: mip = roughness * envParams.y

layout(binding = 5) uniform sampler2D liquidDepth;     // smoothed view depth (0: no liquid)
layout(binding = 6) uniform sampler2D liquidThickness; // how much liquid the view ray crosses (world units)
layout(binding = 7) uniform sampler2D sceneColor;      // the scene behind, linear HDR, with mips (linear filtering)
layout(binding = 8) uniform sampler2D sceneDistance;   // the meshes' view depth (attenuation.a: valid)

// ---------------------------------------------------------------------------------------------
// Lookups (Claude)
// ---------------------------------------------------------------------------------------------

// The liquid surface's normal at `pixel`, in view space (unit, toward the camera), from the
// smoothed depth: on each axis the step to the neighbor whose depth is closer (the other may be
// across the liquid's edge).
vec3 liquidNormal(ivec2 pixel, float depth)
{
    vec3 p = viewPosition(vec2(pixel) + 0.5, depth);
    vec3 dx = vec3(0.0), dy = vec3(0.0);
    float best = 1e30;
    for (int s = -1; s <= 1; s += 2) {
        float d = texelFetch(liquidDepth, pixel + ivec2(s, 0), 0).r;
        if (d > 0.0 && abs(d - depth) < best) {
            best = abs(d - depth);
            dx = (viewPosition(vec2(pixel + ivec2(s, 0)) + 0.5, d) - p) * float(s);
        }
    }
    best = 1e30;
    for (int s = -1; s <= 1; s += 2) {
        float d = texelFetch(liquidDepth, pixel + ivec2(0, s), 0).r;
        if (d > 0.0 && abs(d - depth) < best) {
            best = abs(d - depth);
            dy = (viewPosition(vec2(pixel + ivec2(0, s)) + 0.5, d) - p) * float(s);
        }
    }
    vec3 n = cross(dx, dy);
    if (dot(n, n) < 1e-20)
        return vec3(0.0, 0.0, 1.0);
    n = normalize(n);
    return n.z < 0.0 ? -n : n; // toward the camera, whatever the pixels' orientation
}

// ---------------------------------------------------------------------------------------------
// Shading (Author). See "Liquids (Author)" in docs/materials.md.
// ---------------------------------------------------------------------------------------------

// Stand-in: the scene straight behind (no refraction), absorbed along the thickness in RGB, and
// the environment reflected (Schlick).
vec3 shadeLiquid(ivec2 pixel, float depth)
{
    vec3 nView = liquidNormal(pixel, depth);
    vec3 N = normalize(mat3(invView) * nView);
    vec3 P = (invView * vec4(viewPosition(vec2(pixel) + 0.5, depth), 1.0)).xyz;
    vec3 V = normalize(cameraPos.xyz - P);

    float thickness = texelFetch(liquidThickness, pixel, 0).r;
    vec3 sigma = -log(max(attenuation.rgb, vec3(1e-4))) / liquid.z;
    vec3 behind = texelFetch(sceneColor, pixel, 0).rgb * exp(-sigma * thickness);

    vec3 R = reflect(-V, N);
    vec3 reflected = textureLod(prefilteredMap, mat3(envRotation) * R, 0.0).rgb * envParams.x;
    float f0 = (liquid.y - 1.0) / (liquid.y + 1.0);
    f0 *= f0;
    float F = f0 + (1.0 - f0) * pow(1.0 - max(dot(N, V), 0.0), 5.0);
    return mix(behind, reflected, F);
}

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(liquidDepth, pixel, 0).r;
    if (depth <= 0.0)
        discard;
    fragColor = vec4(shadeLiquid(pixel, depth), 1.0);
}
