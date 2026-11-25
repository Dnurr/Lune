// Liquids, pass 5 (LiquidRenderer::shade()): the liquid's material on its surface, fullscreen
// inside the scene pass. The Renderer builds the fragment shader from mesh.frag's declarations
// (above its material begin marker), the material's generated code, then this file
// (MaterialCompiler::liquidSource()); the vertex shader is fullscreen.vert. Everything mesh.frag
// declares there is at hand: the lights, the environment maps, sceneColor (the scene behind,
// with mips), sceneDistance, the spectral tables, the shadow maps.
//
// mesh.frag's inputs (v_normal, v_world, v_uv, v_tangent) are plain variables here: main() fills
// them with the liquid's surface at this pixel before calling materialSurface(), so the material
// sees the liquid as it would see a mesh. Where the smoothed depth is 0 there's no liquid:
// discard, the scene stays. Elsewhere the output replaces the scene's pixel (no blending): it has
// to include what's behind the liquid, refracted and absorbed.

#define LIQUID_BINDING 31 // LiquidRenderer::UniformBinding
#include "liquid.glsl"

// LiquidRenderer::DepthBinding, ThicknessBinding: images read through materialSampler
// (Direct3D 11 has 16 sampler slots; mesh.frag uses most of them).
layout(binding = 32) uniform texture2D liquidDepth;     // smoothed view depth (0: no liquid)
layout(binding = 33) uniform texture2D liquidThickness; // how much liquid the view ray crosses (world units)

// ---------------------------------------------------------------------------------------------
// Lookups (Claude)
// ---------------------------------------------------------------------------------------------

float liquidDepthAt(ivec2 pixel)
{
    return texelFetch(sampler2D(liquidDepth, materialSampler), pixel, 0).r;
}

float liquidThicknessAt(ivec2 pixel)
{
    return texelFetch(sampler2D(liquidThickness, materialSampler), pixel, 0).r;
}

// The liquid surface's normal at `pixel`, in view space (unit, toward the camera), from the
// smoothed depth: on each axis the step to the neighbor whose depth is closer (the other may be
// across the liquid's edge).
vec3 liquidNormal(ivec2 pixel, float depth)
{
    vec3 p = viewPosition(vec2(pixel) + 0.5, depth);
    vec3 dx = vec3(0.0), dy = vec3(0.0);
    float best = 1e30;
    for (int s = -1; s <= 1; s += 2) {
        float d = liquidDepthAt(pixel + ivec2(s, 0));
        if (d > 0.0 && abs(d - depth) < best) {
            best = abs(d - depth);
            dx = (viewPosition(vec2(pixel + ivec2(s, 0)) + 0.5, d) - p) * float(s);
        }
    }
    best = 1e30;
    for (int s = -1; s <= 1; s += 2) {
        float d = liquidDepthAt(pixel + ivec2(0, s));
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

// The liquid's color at `pixel`: surf is its material there, P its world position, N its world
// normal (the material's: surf.normal), V toward the eye, `thickness` the liquid the view ray
// crosses. Stand-in: the scene straight behind (no refraction), absorbed along the thickness in
// RGB with the material's attenuation, and the environment reflected (Schlick, the material's ior
// and roughness).
vec3 shadeLiquid(Surface surf, vec3 P, vec3 N, vec3 V, float thickness, ivec2 pixel)
{
    vec3 sigma = -log(max(surf.attenuationColor, vec3(1e-4))) / max(surf.attenuationDistance, 1e-4);
    vec3 behind = texelFetch(sceneColor, pixel, 0).rgb * exp(-sigma * thickness);

    vec3 R = reflect(-V, N);
    vec3 reflected = textureLod(prefilteredMap, mat3(envRotation) * R, surf.roughness * envParams.y).rgb * envParams.x;
    float f0 = (surf.ior - 1.0) / (surf.ior + 1.0);
    f0 *= f0;
    float F = f0 + (1.0 - f0) * pow(1.0 - max(dot(N, V), 0.0), 5.0);
    return mix(behind, reflected, F) + surf.emission;
}

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = liquidDepthAt(pixel);
    if (depth <= 0.0)
        discard;

    // The surface, as a mesh would give it to the material.
    vec3 nWorld = normalize(mat3(invView) * liquidNormal(pixel, depth));
    v_world = (invView * vec4(viewPosition(vec2(pixel) + 0.5, depth), 1.0)).xyz;
    v_normal = nWorld;
    v_uv = vec2(0.0);
    vec3 tangent = normalize(cross(abs(nWorld.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), nWorld));
    v_tangent = vec4(tangent, 1.0);

    Surface surf = materialSurface();
    vec3 V = normalize(eyePos.xyz - v_world);
    fragColor = vec4(shadeLiquid(surf, v_world, normalize(surf.normal), V, liquidThicknessAt(pixel), pixel), 1.0);
}
