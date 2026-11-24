#version 440

layout(location = 0) in vec3 v_normal;
layout(location = 1) in vec3 v_world;
layout(location = 2) in vec2 v_uv;      // texture coordinates, (0, 0) = top-left of the image
layout(location = 3) in vec4 v_tangent; // world space, along +u; w: bitangent = cross(v_normal, v_tangent.xyz) * v_tangent.w
layout(location = 0) out vec4 fragColor;

#define MAX_MATERIAL_PARAMS 32 // MaterialCompiler::MaxParams
layout(std140, binding = 0) uniform buf {
    mat4 mvp;
    mat4 model;
    mat4 normalMatrix;
    vec4 color;
    vec4 outline;
    vec4 viewport;  // xy: target size in pixels, w: scene time in seconds (Timeline)
    vec4 cameraPos;
    vec4 material;  // x: roughness, y: metallic (0..1), z: alpha cutoff (Clip materials; 0 otherwise),
                    // w: alpha mode of the node material (0 opaque, 1 clip, 2 blend; see Surface.alpha)
    vec4 materialParams[MAX_MATERIAL_PARAMS]; // node material: values typed into its nodes (see materialSurface())
};

// Scene lights, filled by the Renderer once per frame (binding 1, shared by every mesh).
// A scene without enabled lights gets one default sun; lightCount.x is 0 only in the Preview
// shading (the environment alone, see Renderer's Shading).
#define MAX_LIGHTS 8 // Renderer::MaxLights
struct Light
{
    vec4 position;  // xyz: world position (point lights), w: type (0 directional, 1 point)
    vec4 direction; // xyz: normalized direction the light travels (directional lights)
    vec4 color;     // rgb: linear color, w: intensity -> radiance = color.rgb * color.w
};
layout(std140, binding = 1) uniform lightsBuf {
    ivec4 lightCount; // x: number of lights in use
                      // y: debug view (DebugView in renderer.h): what main() should write
                      //    instead of the shaded color (the viewport's Unlit shading and the
                      //    debug passes of Render Passes):
                      //      0 the shaded color          3 depth along the view, 0..1 (z below)
                      //      1 base color, no lighting   4 the scene lights only (no ambient)
                      //      2 normal, 0.5 + 0.5 * N     5 the shadow factors (white = lit)
                      //    1, 2, 3, 5 are data, not images: the Renderer turns exposure and
                      //    tonemapping off for them, and main() writes them so the 8-bit
                      //    display image holds the value itself (see debugValue()).
                      // z: depth view's far distance (float bits: intBitsToFloat): the
                      //    farthest mesh along the camera's view
    Light lights[MAX_LIGHTS];
    mat4 sceneViewProj; // world -> clip space of the camera, for this backend (see sceneUv())
    vec4 sceneInfo;     // x: sign of NDC y in texture v (see sceneUv()), y: 1 when sceneColor and
                        // sceneBackFaces hold this frame (blend materials only), z: 1 when
                        // sceneDistance holds the scene's depth, w: sceneColor's last mip level
};

// Image-based lighting (IblMaps), shared by every mesh. Without an Environment entity
// the maps hold a sky/ground gradient, so they're always valid.
layout(std140, binding = 2) uniform environmentBuf {
    mat4 envRotation; // world direction -> environment direction: mat3(envRotation) * dir
    vec4 envParams;   // x: intensity, y: prefiltered max mip (levels - 1), z: background blur, w: background shown
};
// Diffuse irradiance per normal direction (already divided by PI): kD * albedo * irradiance.
layout(binding = 3) uniform samplerCube irradianceMap;
// Specular reflection, blurred per roughness: mip = roughness * envParams.y (textureLod).
layout(binding = 4) uniform samplerCube prefilteredMap;
// Split-sum BRDF terms: texture(brdfLut, vec2(NdotV, roughness)).rg = (scale, bias) for F0.
layout(binding = 5) uniform sampler2D brdfLut;

// Shadows (ShadowMaps), shared by every mesh. Every light with `shadows` on casts them, up
// to MAX_DIR_SHADOWS directional and MAX_POINT_SHADOWS point lights (in scene order); the
// others light without shadows. Each shadowed light has a slot: a tile in its type's atlas.
//
// Directional light, slot s:  cascaded. Pick the cascade from the distance along the camera's view:
//                               depth = dot(v_world - cameraPos.xyz, cameraForward.xyz)
//                               cascade = how many of cascadeSplits.xyz are < depth (0..3);
//                               past cascadeSplits.w there are no meshes, treat as lit.
//                             t = s * SHADOW_CASCADES + cascade;
//                             p = (dirShadowMatrix[t] * vec4(v_world, 1.0)).xyz  (orthographic: w = 1)
//                             and dirShadowTile[t], dirShadowRange[t] for that cascade.
// Point light, slot s:        face = major axis of (v_world - light position), in the order
//                             +X -X +Y -Y +Z -Z;  c = pointShadowMatrix[s * 6 + face] * vec4(v_world, 1.0),
//                             p = c.xyz / c.w  (perspective: divide by w)
// p.xy is the uv in the atlas, p.z the depth to compare. Each tile's uv rectangle is in
// *ShadowTile (xy min, zw max): keep filter samples inside it (they'd read the neighbor tile),
// and treat points outside a directional tile as lit. Point faces have PointFaceBorder (24)
// extra texels around the 90° view, so samples up to 24 texels away stay valid near a face's
// edge; keep point light search and filter radii within that.
#define MAX_DIR_SHADOWS 4
#define SHADOW_CASCADES 4
#define MAX_POINT_SHADOWS 4
layout(std140, binding = 6) uniform shadowBuf {
    vec4 lightShadow[MAX_LIGHTS];                     // per lights[i]: x slot (-1 = no shadows), y size
                                                      // (point: radius; directional: angular diameter, degrees),
                                                      // z softness (filter radius in texels), w unused
    mat4 dirShadowMatrix[MAX_DIR_SHADOWS * SHADOW_CASCADES]; // world -> (atlas uv, depth), per cascade
    vec4 dirShadowTile[MAX_DIR_SHADOWS * SHADOW_CASCADES];   // uv rectangle of each cascade's tile
    vec4 dirShadowRange[MAX_DIR_SHADOWS * SHADOW_CASCADES];  // x: world distance covered by depth 0..1 (linear),
                                                             // y: world size of one texel (differs per cascade)
    mat4 pointShadowMatrix[MAX_POINT_SHADOWS * 6];    // world -> (atlas uv, depth), per face
    vec4 pointShadowTile[MAX_POINT_SHADOWS * 6];      // uv rectangle of each face's tile
    vec4 pointShadowRange[MAX_POINT_SHADOWS];         // x: near, y: far. Depth is perspective; distance along
                                                      // the face's axis = near * far / (far - depth * (far - near)).
                                                      // z: tan of half the face's field of view (a bit over 1),
                                                      // w: face size in texels. World size of one texel at
                                                      // distance d along the axis = 2 * d * z / w
    vec4 shadowAtlas;                                 // xy: texel size (uv) of the directional atlas, zw: point atlas
    vec4 cascadeSplits;                               // far distance of cascades 0..3 along the camera's view
    vec4 cameraForward;                               // xyz: the camera's view direction (unit)
    vec4 translucencyDir;                             // directional atlas uv -> shadowTranslucency uv: uv * xy + zw
    vec4 translucencyPoint;                           // point atlas uv -> shadowTranslucency uv: uv * xy + zw
    vec4 frontDepthDir;                               // directional atlas uv -> its front depth in shadowTranslucency
    vec4 frontDepthPoint;                             // point atlas uv -> its front depth (both: uv * xy + zw)
};
// Each atlas twice. The comparison sampler gives the filtered shadow test:
//     texture(dirShadowMap, vec3(uv, depth))  ->  1 = lit (depth <= the stored one), 0 = in shadow,
// already blended across the 4 nearest texels. The raw one gives the stored depth itself
// (texture(dirShadowDepth, uv).r), e.g. to search for blockers (PCSS). The shadow passes
// already apply a slope-scaled depth bias.
layout(binding = 7) uniform sampler2DShadow dirShadowMap;
layout(binding = 8) uniform sampler2D dirShadowDepth;
layout(binding = 9) uniform sampler2DShadow pointShadowMap;
layout(binding = 10) uniform sampler2D pointShadowDepth;

// Translucent shadows. Blend materials (glass, smoke) don't write the depth atlases: each
// shadowed light's view of them goes into shadowTranslucency instead, at half resolution,
// with the same tiles as the atlases (one region for each atlas: map the atlas uv p.xy
// with translucencyDir / translucencyPoint above). Per texel:
//   rgb  the fraction of the light that gets through them, multiplied over every layer
//        (1 = all of it, i.e. no translucent caster; an alpha 0.5 surface: 0.5)
//   a    linear depth of the nearest translucent caster, 0..1 (1 = none)
//          directional: the same depth as the atlas, compare it with p.z
//          point:       distance along the face's axis / far, i.e. a * far is comparable
//                       with the receiver's distance along the axis (dReceiver)
// Only a receiver farther from the light than that depth is behind them: its light is
// multiplied by rgb (the translucent surface itself, or a vase standing on a glass table,
// must not be). Linear filtering, like the comparison samplers: average a few samples
// for soft edges. Opaque shadows still come from the depth atlases.
//
// Front depth (for thickness, e.g. subsurface scattering): the same map has, at a quarter
// of the atlases' resolution, the depth of the caster surface NEAREST to the light (map p.xy
// with frontDepthDir / frontDepthPoint, read .a; same linear depth as above, 1 = nothing).
// Closed meshes write only their far side into the depth atlases, so for a solid object
// the atlas depth is where the light leaves it and the front depth where it enters:
//   thickness at the receiver ~ dReceiver - frontDepth * scale   (scale: dirShadowRange.x
//   or far), in world units. Only built-in casters (no clip or blend materials).
layout(binding = 19) uniform sampler2D shadowTranslucency;

// Refraction (blend materials: glass, liquids). When a frame has blend surfaces, the
// Renderer draws the opaque scene first, then fills these and draws the blend surfaces
// over it (sceneInfo.y = 1). All three are screen-sized, sampled at sceneUv():
//   sceneColor      the opaque scene (background, grid, opaque meshes) as linear HDR color,
//                   with mips (each half the size, box filtered): textureLod(sceneColor, uv,
//                   lod) blurs what's seen through rough glass. Light that crosses the
//                   surface comes from here; what's off screen, from prefilteredMap.
//   sceneBackFaces  the far side of closed blend meshes, the nearest one per pixel:
//                   xyz = its normal (world space, unit, pointing OUT of the mesh),
//                   w = its view depth (world units along the view, like 1.0 / gl_FragCoord.w);
//                   w = 0 where there's none (open meshes, e.g. a glass pane: treat as thin).
//                   The distance a ray travels inside ~ w - the front's view depth.
//   sceneDistance   the opaque scene's view depth (same measure; r), only when sceneInfo.z = 1:
//                   where a refracted ray meets the scene behind.
// Blend surfaces see only the opaque scene: not each other (a glass behind a glass shows
// the scene, not the first glass), not the particles or the fluid volumes (drawn later).
layout(binding = 21) uniform sampler2D sceneColor;
layout(binding = 22) uniform sampler2D sceneBackFaces;
layout(binding = 23) uniform sampler2D sceneDistance;

// World position -> vec3(uv, view depth): its texture coordinates in the screen-sized maps
// above (0..1 on screen, on any backend) and its view depth (clip w, the same measure as
// sceneBackFaces.w). A point behind the camera has a view depth <= 0: nothing to read there.
vec3 sceneUv(vec3 world)
{
    vec4 clip = sceneViewProj * vec4(world, 1.0);
    vec2 ndc = clip.xy / clip.w;
    return vec3(0.5 + 0.5 * ndc.x, 0.5 + 0.5 * sceneInfo.x * ndc.y, clip.w);
}

// ---------------------------------------------------------------------------
// Spectral tables (Claude: declarations and lookups; SpectralTables, docs/rendering.md).
//
//   spectralCie       471 x 1: texel i = 360 + i nm; rgb = CIE 1931 x bar, y bar, z bar,
//                     a = D65 divided by the integral of y bar x D65 (spectralCieAt())
//   spectralRgbTable  Jakob-Hanika RGB -> spectrum coefficients (spectralCoefficients())
//
// A color c in 0..1 (a reflectance, a transmittance, attenuationColor) becomes the smooth
// spectrum, 0..1 at every wavelength (nm),
//     c(lambda) = spectralEval(spectralCoefficients(c), lambda)
// and a spectrum S(lambda) becomes linear sRGB integrated lit by D65:
//     vec4 k = spectralCieAt(lambda);
//     XYZ += k.xyz * k.w * S(lambda) * dLambda      (N wavelengths over 360..830: dLambda = 470 / N)
//     rgb = XYZ_TO_LINEAR_SRGB * XYZ
// S = 1 gives white, rgb ~ (1, 1, 1); S = c(lambda) gives c back. A color brighter than 1
// (light, the scene behind): uplift c / m with m = 2 * max(c), then scale the spectrum by m
// (pbrt's unbounded spectra).
// ---------------------------------------------------------------------------
layout(binding = 25) uniform texture2D spectralCie;
layout(binding = 26) uniform texture3D spectralRgbTable;
layout(binding = 27) uniform sampler spectralSampler; // nearest: the lookups interpolate themselves

const float SPECTRAL_LAMBDA_MIN = 360.0; // nm
const float SPECTRAL_LAMBDA_MAX = 830.0;
// CIE XYZ -> linear sRGB (D65 white). GLSL matrices are column-major: these are its columns.
const mat3 XYZ_TO_LINEAR_SRGB = mat3( 3.2409699, -0.9692436,  0.0556301,
                                     -1.5373832,  1.8759675, -0.2039770,
                                     -0.4986108,  0.0415551,  1.0569715);

// xyz: the CIE functions, w: D65 (normalized as above) at a wavelength in nm, linear
// between the 1 nm samples; clamped to 360..830.
vec4 spectralCieAt(float lambda)
{
    float x = clamp(lambda - SPECTRAL_LAMBDA_MIN, 0.0, SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN);
    int i = min(int(x), 469);
    vec4 a = texelFetch(sampler2D(spectralCie, spectralSampler), ivec2(i, 0), 0);
    vec4 b = texelFetch(sampler2D(spectralCie, spectralSampler), ivec2(i + 1, 0), 0);
    return mix(a, b, x - float(i));
}

// The table's scale nodes: smoothstep(smoothstep(k / (res - 1))), and its inverse.
float spectralScale(int k, int res)
{
    return smoothstep(0.0, 1.0, smoothstep(0.0, 1.0, float(k) / float(res - 1)));
}
float spectralSmoothstepInverse(float y)
{
    return 0.5 - sin(asin(1.0 - 2.0 * y) / 3.0);
}

// The coefficients (c0, c1, c2) of the spectrum of a color in 0..1 (clamped): the table
// interpolated trilinearly, as Spectral::Rgb2SpecTable::fetch() on the CPU; grays get the
// exact flat spectrum.
vec3 spectralCoefficients(vec3 rgb)
{
    rgb = clamp(rgb, 0.0, 1.0);
    if (rgb.r == rgb.g && rgb.g == rgb.b)
    {
        float g = clamp(rgb.r, 1e-4, 1.0 - 1e-4);
        return vec3(0.0, 0.0, (g - 0.5) / sqrt(g * (1.0 - g)));
    }
    int res = textureSize(sampler3D(spectralRgbTable, spectralSampler), 0).x;
    int l = rgb.r > rgb.g ? (rgb.r > rgb.b ? 0 : 2) : (rgb.g > rgb.b ? 1 : 2);
    float z = rgb[l];
    float x = rgb[(l + 1) % 3] * float(res - 1) / z;
    float y = rgb[(l + 2) % 3] * float(res - 1) / z;
    int xi = min(int(x), res - 2);
    int yi = min(int(y), res - 2);
    int zi = clamp(int(spectralSmoothstepInverse(spectralSmoothstepInverse(z)) * float(res - 1)), 0, res - 2);
    if (zi > 0 && z < spectralScale(zi, res)) zi -= 1;            // float rounding at a node
    if (zi < res - 2 && z >= spectralScale(zi + 1, res)) zi += 1;
    float z0 = spectralScale(zi, res);
    vec3 f = vec3(x - float(xi), y - float(yi), (z - z0) / (spectralScale(zi + 1, res) - z0));
    ivec3 p = ivec3(xi, yi, l * res + zi);
    vec3 c000 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p, 0).xyz;
    vec3 c100 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 0, 0), 0).xyz;
    vec3 c010 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 1, 0), 0).xyz;
    vec3 c110 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 1, 0), 0).xyz;
    vec3 c001 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 0, 1), 0).xyz;
    vec3 c101 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 0, 1), 0).xyz;
    vec3 c011 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(0, 1, 1), 0).xyz;
    vec3 c111 = texelFetch(sampler3D(spectralRgbTable, spectralSampler), p + ivec3(1, 1, 1), 0).xyz;
    return mix(mix(mix(c000, c100, f.x), mix(c010, c110, f.x), f.y),
               mix(mix(c001, c101, f.x), mix(c011, c111, f.x), f.y), f.z);
}

// The spectrum with coefficients c at a wavelength in nm: 0..1.
float spectralEval(vec3 c, float lambda)
{
    float x = (c.x * lambda + c.y) * lambda + c.z;
    return 0.5 + 0.5 * x * inversesqrt(1.0 + x * x);
}

// Direction in the world -> direction to sample the environment maps with.
vec3 toEnvironment(vec3 dir)
{
    return mat3(envRotation) * dir;
}

const float PI = 3.14159265359;

// ---------------------------------------------------------------------------
// Material: the surface at this pixel (Claude: declarations and the default).
//
// Without a node material, materialSurface() returns the entity's own values (below).
// With one, the editor replaces everything between the two marker lines with the node
// functions of material_nodes.glsl and a materialSurface() generated from the material's
// graph, and compiles this shader again at runtime. Values typed into the nodes arrive in
// materialParams[]. Don't remove the markers.
//
// main() takes the surface from here:  Surface surf = materialSurface();
//
// Textures of the material: its image texture inputs, in order (sRGB images are already
// linear when sampled; data images as they are). Unused slots hold a 1x1 texture.
// They're images without a sampler, sharing materialSampler (trilinear, repeat):
//     texture(sampler2D(materialTexture0, materialSampler), uv)
// Direct3D 11 has 16 sampler slots per shader; one sampler for all eight keeps mesh.frag
// within them.
// ---------------------------------------------------------------------------
layout(binding = 11) uniform texture2D materialTexture0; // MaterialCompiler::FirstTextureBinding
layout(binding = 12) uniform texture2D materialTexture1;
layout(binding = 13) uniform texture2D materialTexture2;
layout(binding = 14) uniform texture2D materialTexture3;
layout(binding = 15) uniform texture2D materialTexture4;
layout(binding = 16) uniform texture2D materialTexture5;
layout(binding = 17) uniform texture2D materialTexture6;
layout(binding = 18) uniform texture2D materialTexture7; // MaterialCompiler::MaxTextures = 8
layout(binding = 24) uniform sampler materialSampler;

// ---------------------------------------------------------------------------
// Caustics (Claude: declarations and lookup; CausticMaps, docs/rendering.md).
//
// Up to 2 lights have caustics: a view from the light fitted to the glass (closed blend meshes
// with transmission), in which photons follow the light through the glass to the surfaces it
// falls on. causticMap holds, per texel of that view (an atlas, one region per view):
//   rgb  the light that came THROUGH glass, relative to the unblocked light: 1 = as much as
//        if there were no glass, > 1 focused (the bright spot), 0 none (the shadow)
//   a    the axis depth of the glass's near side, 0 where there's no glass
// causticLookup(i, p) reads it for lights[i] at a world position. A receiver is behind the
// glass when its axis depth is beyond `glassDepth`: the light there didn't come straight but
// only as `light` (opaque shadows still from the shadow atlases; the glass's translucent
// shadow in shadowTranslucency is the old approximation of the same thing). Linear filtering
// (materialSampler, clamped to the region by the lookup).
// ---------------------------------------------------------------------------
layout(binding = 28) uniform texture2D causticMap;
layout(std140, binding = 29) uniform causticBuf {
    ivec4 causticSlot[2];        // per lights[i]: view causticSlot[i / 4][i % 4], -1 = no caustics
    mat4 causticToUv[2];         // world -> atlas uv of the view (q.xy / q.w)
    vec4 causticForward[2];      // xyz the view's axis, w dot(eye, axis): axis depth = dot(p, xyz) - w
    vec4 causticRegion[2];       // the view's uv rectangle in the atlas (xy min, zw max, half a texel in)
    vec4 causticInfo;            // x: views in use, yz: one texel in uv
};

const float CAUSTIC_BIAS = 0.02; // world units: behind the glass = beyond its axis depth + this

struct CausticSample
{
    vec3 light;       // causticMap.rgb at p: the light through glass (relative, see above)
    float glassDepth; // the glass's near axis depth there, 0 = no glass in the way
    float axisDepth;  // p's own axis depth: behind the glass when axisDepth > glassDepth
    // The same question asked of the 4 nearest texels and blended (bilinear), like a filtered
    // shadow test: how much of p is in each case. clear + behind + front = 1. Smooth where the
    // glass's silhouette crosses the texels, instead of the texels' steps.
    float clear;      // no glass in the way
    float behind;     // behind the glass (beyond glassDepth + CAUSTIC_BIAS)
    float front;      // in front of the glass, or the glass itself
};

// Whether lights[light] has caustics at p (p inside its view); if so, what causticMap says there.
bool causticLookup(int light, vec3 p, out CausticSample s)
{
    s.light = vec3(0.0);
    s.glassDepth = 0.0;
    s.axisDepth = 0.0;
    s.clear = 1.0;
    s.behind = 0.0;
    s.front = 0.0;
    int slot = causticSlot[light / 4][light % 4];
    if (slot < 0)
        return false;
    vec4 q = causticToUv[slot] * vec4(p, 1.0);
    if (q.w <= 0.0)
        return false;
    vec2 uv = q.xy / q.w;
    vec4 r = causticRegion[slot];
    if (any(lessThan(uv, r.xy)) || any(greaterThan(uv, r.zw)))
        return false;
    s.axisDepth = dot(p, causticForward[slot].xyz) - causticForward[slot].w;

    // The 4 texels around uv (kept inside the region) and their bilinear weights.
    vec2 atlas = 1.0 / causticInfo.yz;
    vec2 f = uv * atlas - 0.5;
    vec2 t0 = floor(f);
    vec2 w = f - t0;
    vec2 lo = r.xy * atlas - 0.5, hi = r.zw * atlas - 0.5; // texel indices of the region's edges
    s.clear = 0.0;
    for (int i = 0; i < 4; ++i) {
        vec2 o = vec2(i & 1, i >> 1);
        vec4 c = texelFetch(sampler2D(causticMap, materialSampler), ivec2(clamp(t0 + o, lo, hi)), 0);
        float k = (o.x > 0.5 ? w.x : 1.0 - w.x) * (o.y > 0.5 ? w.y : 1.0 - w.y);
        s.light += c.rgb * k;
        s.glassDepth = max(s.glassDepth, c.a);
        if (c.a <= 0.0)
            s.clear += k;
        else if (s.axisDepth > c.a + CAUSTIC_BIAS)
            s.behind += k;
        else
            s.front += k;
    }
    return true;
}

// Glass shadows, traced (CausticMaps, glass_shadow.comp): for the opaque surface at this pixel,
// whether glass is between it and lights[light], from a ray against the glass's triangles. Exact
// at the screen's resolution: no steps, however low the light (the caustic map's own test,
// cs.behind, has its texels). glassShadowMap is screen-sized: r, g for caustic views 0 and 1.
layout(binding = 30) uniform texture2D glassShadowMap;

// Whether the traced answer exists for lights[light] here (the light has caustics, and this is an
// opaque surface: the rays start from the camera's view of the opaque ones); if so, `blocked` is
// 1 where glass is in the way, 0 where it isn't.
bool glassShadowLookup(int light, out float blocked)
{
    blocked = 0.0;
    int slot = causticSlot[light / 4][light % 4];
    if (slot < 0 || material.w > 1.5)
        return false;
    vec4 g = texelFetch(sampler2D(glassShadowMap, materialSampler), ivec2(gl_FragCoord.xy), 0);
    blocked = slot == 0 ? g.r : g.g;
    return true;
}

struct Surface
{
    vec3 baseColor;  // linear
    float roughness; // 0..1
    float metallic;  // 0..1
    vec3 normal;     // world space, normalized (normal maps bend it); default: normalize(v_normal)
    float occlusion; // ambient occlusion, 0..1 (1 = none): meant for the ambient (environment) light
    vec3 emission;   // linear, added to the outgoing light
    float alpha;     // 0..1, used by the material's alpha mode (material.w):
                     //   opaque (0): ignore it, write alpha 1
                     //   clip (1):   discard the pixel where alpha < material.z, the rest is opaque
                     //   blend (2):  see-through: the pipeline blends PREMULTIPLIED color,
                     //               result = fragColor.rgb + (1 - fragColor.a) * what's behind,
                     //               so write vec4(color * alpha, alpha) (light that a clear
                     //               surface still reflects, e.g. specular, may stay unscaled)
                     // Discarding where alpha < material.z works for every mode (z is 0 unless clip).
    float absorption; // 0..1, blend materials: the share of light a fully opaque (alpha 1) surface
                      // absorbs instead of letting through; used by its translucent shadow
                      // (shadow_material.glsl). Default 0.
    float subsurface;       // 0..1, share of the diffuse light that scatters inside the surface
                            // (skin, wax, leaves, marble); 0 = none (default)
    vec3 subsurfaceColor;   // linear, tint of the scattered light
    float subsurfaceRadius; // world units, how far light travels inside before it's absorbed
                            // (e.g. against the thickness dReceiver - dBlocker in Shadow())
    float ior;                 // index of refraction (1 = air, 1.33 water, 1.5 glass, 2.42 diamond)
    float transmission;        // 0..1, blend materials: share of the light that goes through the
                               // surface (refracted, from sceneColor) instead of being diffused
    vec3 attenuationColor;     // linear: the color white light has after attenuationDistance inside
    float attenuationDistance; // world units (Beer-Lambert: sigma = -log(attenuationColor) / distance)
    float dispersion;          // how much ior changes with the wavelength, as glTF's
                               // KHR_materials_dispersion: 20 / V, V the Abbe number
                               // (n_d - 1) / (n_F - n_C) at 587.6 (d), 486.1 (F), 656.3 (C) nm,
                               // with n_d = ior. 0 = none (default); ~0.33 crown glass (V 60),
                               // ~0.36 diamond (V 55), ~1 dense flint.
};
//@material-begin
Surface materialSurface()
{
    Surface s;
    s.baseColor = color.rgb;
    s.roughness = material.x;
    s.metallic = material.y;
    s.normal = normalize(v_normal);
    s.occlusion = 1.0;
    s.emission = vec3(0.0);
    s.alpha = 1.0;
    s.absorption = 0.0;
    s.subsurface = 0.0;
    s.subsurfaceColor = vec3(1.0, 0.4, 0.25);
    s.subsurfaceRadius = 0.1;
    s.ior = 1.5;
    s.transmission = 0.0;
    s.attenuationColor = vec3(1.0);
    s.attenuationDistance = 1.0;
    s.dispersion = 0.0;
    return s;
}
//@material-end

float DistGGX(vec3 N, vec3 H, float a)
{
    float a2 = a*a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH*NdotH;

    float denom = (NdotH2 * (a2 - 1.0) + 1.0);
    denom = PI * denom * denom;

    return a2 / denom;
}

float GeomShlickGGX(float NdotV, float k)
{
    float denom = NdotV * (1.0 - k) + k;
    
    return NdotV / denom;
}

float GeomSmith(vec3 N, vec3 V, vec3 L, float k)
{
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    float ggx1 = GeomShlickGGX(NdotV, k);
    float ggx2 = GeomShlickGGX(NdotL, k);

    return ggx1 * ggx2;
}

vec3 Fresnel(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(1.0 - cosTheta, 5.0);
}

vec3 FresnelRoughness(float NdotV, vec3 F0, float roughness)
{
    return F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(1.0 - NdotV, 5.0);
}

const vec2 poisson[16] = vec2[](
    vec2(-0.94201624, -0.39906216),
    vec2( 0.94558609, -0.76890725),
    vec2(-0.09418410, -0.92938870),
    vec2( 0.34495938,  0.29387760),
    vec2(-0.91588581,  0.45771432),
    vec2(-0.81544232, -0.87912464),
    vec2(-0.38277543,  0.27676845),
    vec2( 0.97484398,  0.75648379),
    vec2( 0.44323325, -0.97511554),
    vec2( 0.53742981, -0.47373420),
    vec2(-0.26496911, -0.41893023),
    vec2( 0.79197514,  0.19090188),
    vec2(-0.24188840,  0.99706507),
    vec2(-0.81409955,  0.91437590),
    vec2( 0.19984126,  0.78641367),
    vec2( 0.14383161, -0.14100790)
);

vec3 Translucency(int type, vec3 p, vec4 tile, vec2 texel, float radius, mat2 rot, float dReceiver, float depthScale, float bias)
{
    vec4 map = type == 0 ? translucencyDir : translucencyPoint;
    vec3 sum = vec3(0.0);

    for (int k = 0; k < 16; k++)
    {
        vec2 uv = clamp(p.xy + rot * poisson[k] * radius * texel, tile.xy, tile.zw);
        vec4 t = textureLod(shadowTranslucency, uv * map.xy + map.zw, 0.0);

        bool behind = t.a * depthScale < dReceiver - bias;

        sum += behind ? t.rgb : vec3(1.0);
    }

    return sum / 16.0;
}

vec3 Shadow(int i, int type, vec3 N, out float thickness)
{
    vec3 lit = vec3(0.0);
    thickness = 1e4;

    int slot = int(lightShadow[i].x);
    int t = 0;

    float size = lightShadow[i].y;
    float softness = lightShadow[i].z;

    float dReceiver;
    float texelWorld;
    vec3 pos;
    vec3 p;
    vec4 tile;
    vec2 texel;
    float spread = 2.0 * tan(radians(size) / 2.0);

    float angle = 6.2831853 * fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    mat2 rot = mat2(cos(angle), sin(angle), -sin(angle), cos(angle));

    float near = pointShadowRange[slot].x, far = pointShadowRange[slot].y;
    float bias;
    float dn;
    float biasN;
    float visibility;
    
    if (type == 0)
    {
        float camDepth = dot(v_world - cameraPos.xyz, cameraForward.xyz);
        if (camDepth > cascadeSplits.w) return vec3(1.0); // too far = no shadows

        int cascade = int(camDepth > cascadeSplits.x) + int(camDepth > cascadeSplits.y)
                    + int(camDepth > cascadeSplits.z);

        float start = cascade == 0 ? 0.0 : cascadeSplits[cascade - 1];
        float end = cascadeSplits[cascade];
        float fraction = (camDepth - start) / (end - start);

        float blend = smoothstep(0.85, 1.0, fraction);
        float noise = angle / 6.2831853;
        if (cascade < SHADOW_CASCADES - 1 && blend > noise) cascade++;

        t = slot * SHADOW_CASCADES + cascade;
        texelWorld = dirShadowRange[t].y;
        pos = v_world + N * texelWorld * 2.0; 

        p = (dirShadowMatrix[t] * vec4(pos, 1.0)).xyz;
        tile = dirShadowTile[t];
     
        if (any(lessThan(p.xy, tile.xy)) || any(greaterThan(p.xy, tile.zw))) return vec3(1.0);
     
        texel = shadowAtlas.xy;
        
        dReceiver = p.z * dirShadowRange[t].x;
        bias = 2.0 * 2.0 * texelWorld;
    }
    else
    {
        vec3 d = v_world - lights[i].position.xyz;
        vec3 a = abs(d);
        int face;
        if (a.x >= a.y && a.x >= a.z) face = d.x > 0.0 ? 0 : 1;
        else if (a.y >= a.z)          face = d.y > 0.0 ? 2 : 3;
        else                          face = d.z > 0.0 ? 4 : 5;
        
        t = slot * 6 + face;

        float tanHalf = pointShadowRange[slot].z;
        float axisDist = max(a.x, max(a.y, a.z));
        texelWorld = 2.0 * axisDist * tanHalf / pointShadowRange[slot].w;
        pos = v_world + N * texelWorld * 2.0;

        vec4 c = pointShadowMatrix[t] * vec4(pos, 1.0);
        p = c.xyz / c.w;
        tile = pointShadowTile[t];
        texel = shadowAtlas.zw;
        dReceiver = near * far / (far - p.z * (far - near));

        bias = 2.0 * 2.0 * texelWorld;
        dn = dReceiver / far;
        biasN = bias / far;
    }

    vec3 dx = dFdx(p), dy = dFdy(p);
    float det = dx.x * dy.y - dx.y * dy.x;
    vec2 dzduv = abs(det) > 1e-12 ? vec2(dy.y * dx.z - dx.y * dy.z, dx.x * dy.z - dy.x * dx.z) / det : vec2(0.0);

    float searchTexels = type == 0 ? min(dReceiver * spread / texelWorld, 16.0)
                                   : clamp(size / texelWorld, 1.0, 512.0);
    searchTexels = max(searchTexels, softness);

    float depthScale = type == 0 ? dirShadowRange[t].x : far;
    float radius;

    if (type == 0)
    {
        vec2 searchUV = searchTexels * texel;
        float sum = 0.0;
        int count = 0;

        for (int k = 0; k < 16; k++)
        {
            vec2 uv = clamp(p.xy + rot * poisson[k] * searchUV, tile.xy, tile.zw);
            vec2 o = uv - p.xy;
            float zRef = p.z + dot(dzduv, o);

            float z = textureLod(dirShadowDepth, uv, 0.0).r;
            if (z < zRef - 1e-4) { sum += z * dirShadowRange[t].x; count++; }
        }

        if (count == 0)
        {
            thickness = 0.0;
            return Translucency(type, p, tile, texel, searchTexels, rot, dReceiver, depthScale, bias);
        }

        float dBlocker = sum / float(count);
        float penumbraTexels = (dReceiver - dBlocker) * spread / texelWorld;
        radius = max(min(penumbraTexels, searchTexels), softness);

        for (int k = 0; k < 16; k++)
        {
            vec2 uv = clamp(p.xy + rot * poisson[k] * radius * texel, tile.xy, tile.zw);
            vec2 o = uv - p.xy;
            float zRef = p.z + dot(dzduv, o);
            lit += textureLod(dirShadowMap, vec3(uv, zRef), 0.0);
        }
        visibility = lit.x / 16.0;
    }
    else
    {
        float searchP = min(searchTexels, 16.0);
        vec2 searchUV = searchP * texel;
        float sum = 0.0;
        int count = 0;

        for (int k = 0; k < 16; k++)
        {
            vec2 uv = clamp(p.xy + rot * poisson[k] * searchUV, tile.xy, tile.zw);
            vec2 o = uv - p.xy;
            float zRef = p.z + dot(dzduv, o);

            float z = textureLod(pointShadowDepth, uv, 0.0).r;
            if (z < zRef - 1e-4) { sum += near * far / (far - z * (far - near)); count++; }
        }

        if (count == 0)
        {
            thickness = 0.0;
            return Translucency(type, p, tile, texel, searchP, rot, dReceiver, depthScale, bias);
        }

        float dBlocker = sum / float(count);
        float penumbraTexels = 2.0 * size * (dReceiver - dBlocker) / dBlocker / texelWorld;
        radius = max(min(penumbraTexels, searchP), softness);

        for (int k = 0; k < 16; k++)
        {
            vec2 uv = clamp(p.xy + rot * poisson[k] * radius * texel, tile.xy, tile.zw);
            vec2 o = uv - p.xy;
            float zRef = p.z + dot(dzduv, o);
            lit += textureLod(pointShadowMap, vec3(uv, zRef), 0.0);
        }
        visibility = lit.x / 16.0;
    }
    
    vec4 fm = type == 0 ? frontDepthDir : frontDepthPoint;
    float frontRadius = 8.0;
    float sumT = 0.0;
    int n = 0;

    for (int k = 0; k < 16; k++)
    {
        vec2 uv = clamp(p.xy + rot * poisson[k] * frontRadius * texel, tile.xy, tile.zw);
        float a = textureLod(shadowTranslucency, uv * fm.xy + fm.zw, 0.0).a;

        sumT += a < 0.999 ? max(dReceiver - a * depthScale, 0.0) : 0.0;
        n++;
    }

    thickness = n > 0 ? sumT / float(n) : 0.0;
    return visibility * Translucency(type, p, tile, texel, radius, rot, dReceiver, depthScale, bias);
}

// A debug view's value (0..1) as the linear color whose display encoding (sRGB, no
// exposure or tonemapping: see lightCount.y) is that value again.
vec3 debugValue(vec3 value)
{
    value = clamp(value, 0.0, 1.0);
    return mix(value / 12.92, pow((value + 0.055) / 1.055, vec3(2.4)), step(0.04045, value));
}

float Cauchy(float ior, float dispersion, float lambda)
{
    float lambdaUm = lambda * 1e-3;

    const float invLambda = 1.0 / (0.5876 * 0.5876);
    const float invDiff   = 1.0 / (1.0 / (0.4861 * 0.4861) - 1.0 / (0.6563 * 0.6563));

    float invV = dispersion * 0.05;

    float b = (ior - 1.0) * invV * invDiff;
    float a = ior - b * invLambda;

    return a + b / (lambdaUm * lambdaUm);
}

float ExitDistance(vec3 t1, float thickGuess, out vec3 Nb)
{
    float sFront = 0.0;
    float sBack = -1.0;
    float s = 0.0;
    float stepLen = max(thickGuess, 0.02) / 8.0;
    for (int k = 0; k < 16; k++)
    {
        s += stepLen;
        stepLen *= 1.15;
        vec3 q = sceneUv(v_world + t1 * s);
        if (q.z <= 0.0 || any(lessThan(q.xy, vec2(0.0))) || any(greaterThan(q.xy, vec2(1.0))))
            break;
        float backW = textureLod(sceneBackFaces, q.xy, 0.0).w;
        if (backW <= 0.0 || q.z > backW) { sBack = s; break; }
        sFront = s;
    }
    if (sBack < 0.0)
    {
        Nb = textureLod(sceneBackFaces, sceneUv(v_world + t1 * thickGuess).xy, 0.0).xyz;
        return thickGuess;
    }
    for (int k = 0; k < 5; k++)
    {
        float mid = 0.5 * (sFront + sBack);
        vec3 q = sceneUv(v_world + t1 * mid);
        float backW = textureLod(sceneBackFaces, q.xy, 0.0).w;
        if (backW <= 0.0 || q.z > backW) sBack = mid;
        else sFront = mid;
    }
    Nb = textureLod(sceneBackFaces, sceneUv(v_world + t1 * sFront).xy, 0.0).xyz;
    return sBack;
}

vec3 SceneAlong(vec3 P, vec3 dir, float roughness, float travelled)
{
    float behind = 1.0;
    if (sceneInfo.z > 0.5)
    {
        float sFront = 0.0;
        float sBack = -1.0;
        float s = 0.0;
        float stepLen = 0.05;
        for (int k = 0; k < 24; k++)
        {
            s += stepLen;
            stepLen *= 1.2;
            vec3 q = sceneUv(P + dir * s);
            if (q.z <= 0.0 || any(lessThan(q.xy, vec2(0.0))) || any(greaterThan(q.xy, vec2(1.0))))
                break;
            if (q.z > textureLod(sceneDistance, q.xy, 0.0).r)
            {
                sBack = s;
                break;
            }
            sFront = s;
        }
        if (sBack > 0.0)
        {
            for (int k = 0; k < 5; k++)
            {
                float mid = 0.5 * (sFront + sBack);
                vec3 q = sceneUv(P + dir * mid);
                if (q.z > textureLod(sceneDistance, q.xy, 0.0).r) sBack = mid;
                else sFront = mid;
            }
            behind = sBack;
        }
        else
        {
            behind = max(s, 1.0);
        }
    }
    vec3 P2 = P + dir * behind;
    vec3 proj = sceneUv(P2);

    float spread = roughness * roughness;
    float radius = (travelled + behind) * spread;
    vec3 side = normalize(cross(dir, abs(dir.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0)));
    float pixels = length((sceneUv(P2 + side * radius).xy - proj.xy) * viewport.xy);

    vec2 du = dFdx(proj.xy) * viewport.xy;
    vec2 dv = dFdy(proj.xy) * viewport.xy;
    float footprint = sqrt(max(dot(du, du), dot(dv, dv)));

    float lod = clamp(log2(max(max(pixels, footprint), 1.0)), 0.0, sceneInfo.w);

    bool onScreen = proj.z > 0.0 && all(greaterThan(proj.xy, vec2(0.0))) && all(lessThan(proj.xy, vec2(1.0)));
    return onScreen ? textureLod(sceneColor, proj.xy, lod).rgb
                    : textureLod(prefilteredMap, toEnvironment(dir), roughness * envParams.y).rgb * envParams.x;
}

vec3 RefractedLight(vec3 V, vec3 N, float ior, float roughness, vec4 back, inout float path)
{
    vec3 t1 = refract(-V, N, 1.0 / ior);
    if (back.w <= 0.0)
        return SceneAlong(v_world, -V, roughness, 0.0);

    vec3 Nb;
    path = ExitDistance(t1, path, Nb);
    vec3 P1 = v_world + t1 * path;
    if (dot(Nb, Nb) < 0.5) Nb = -N;
    Nb = normalize(Nb);

    vec3 t2 = refract(t1, -Nb, ior);
    vec3 r = reflect(t1, -Nb);
    bool tir = dot(t2, t2) < 1e-6;
    float F = 1.0;
    if (!tir)
    {
        float f0 = (ior - 1.0) / (ior + 1.0);
        f0 *= f0;
        float c = clamp(dot(t2, Nb), 0.0, 1.0);
        F = f0 + (1.0 - f0) * pow(1.0 - c, 5.0);
    }
    if (tir) t2 = r;

    vec3 refracted = SceneAlong(P1, t2, roughness, path);
    vec3 reflected = SceneAlong(P1, r, roughness, path);
    return (1.0 - F) * refracted + F * reflected;
}

// Cook-Torrance PBR Model
void main()
{
    CausticSample cs;
    Surface surf = materialSurface();
    if (surf.alpha < material.z) discard;
    
    vec3 Ng = normalize(v_normal);
    vec3 N = surf.normal;

    vec3 V = normalize(cameraPos.xyz - v_world);
    
    if (dot(Ng, V) < 0.0) { Ng = -Ng; N = -N; }

    // Debug views without lighting (lightCount.y): written and done.
    int debugView = lightCount.y;
    if (debugView >= 1 && debugView <= 3)
    {
        float viewAlpha = material.w > 1.5 ? surf.alpha : 1.0;
        vec3 value;
        if (debugView == 1)
            value = surf.baseColor; // linear: the display's sRGB encoding gives the color back
        else if (debugView == 2)
            value = debugValue(0.5 + 0.5 * N);
        else
            value = debugValue(vec3(dot(v_world - cameraPos.xyz, cameraForward.xyz) / intBitsToFloat(lightCount.z)));
        fragColor = vec4(value * viewAlpha, viewAlpha);
        return;
    }

    vec3 albedo = surf.baseColor;
    float roughness = max(surf.roughness, 0.045);
    vec3 dndx = dFdx(N);
    vec3 dndy = dFdy(N);
    float var = 0.25 * (dot(dndx, dndx) + dot(dndy, dndy));
    float ker = min(2.0 * var, 0.18);
    float a = roughness * roughness;
    roughness = sqrt(sqrt(clamp(a * a + ker, 0.0, 1.0)));
    
    float metallic = surf.metallic;
    float alpha = material.w > 1.5 ? surf.alpha : 1.0;

    vec3 F0 = vec3(0.04);
    F0 = mix(F0, albedo, metallic);

    float NdotV = max(dot(N, V), 0.0);
    
    vec3 kS = FresnelRoughness(NdotV, F0, roughness);

    vec3 R = reflect(-V, N);
    vec3 prefiltered = textureLod(prefilteredMap, toEnvironment(R), roughness * envParams.y).rgb;
    vec3 lut = texture(brdfLut, vec2(NdotV, roughness)).rgb;
    vec3 ambientSpec = prefiltered * (kS * lut.r + lut.g) * envParams.x * surf.occlusion;

    vec3 final = vec3(0.0);
    vec3 shadowSum = vec3(0.0); // debug view 5: the lights' shadow factors, averaged

    vec3 diffuse = vec3(0.0);
    vec3 specular = vec3(0.0);

    vec3 F = vec3(0.0);

    for (int i = 0; i < lightCount.x; i++)
    {
        vec3 radiance = lights[i].color.rgb * lights[i].color.w;
        vec3 L;
        vec3 Ls;
        float sFactor = 1.0;
        if (lights[i].position.w > 0.5) // point
        {
            vec3 toLight = lights[i].position.xyz - v_world;
            float dist2 = max(dot(toLight, toLight), 1e-4);
            float r = lights[i].direction.w;
            L = toLight * inversesqrt(dist2);

            vec3 R = reflect(-V, N);
            vec3 centerToRay = dot(toLight, R) * R - toLight;
            vec3 closest = toLight + centerToRay * clamp(r / max(length(centerToRay), 1e-6), 0.0, 1.0);
            Ls = normalize(closest);

            float a  = roughness * roughness;
            float a1 = clamp(a + r / (2.0 * sqrt(dist2)), 0.0, 1.0);
            sFactor = (a / a1) * (a / a1);

            radiance /= max(dist2, r * r);
        }
        else
        {
            L = -lights[i].direction.xyz;
            Ls = L;
        }

        vec3 H = normalize(V + Ls);
        float D = DistGGX(N, H, roughness * roughness);
        float G = GeomSmith(N, V, Ls, (roughness + 1.0) * (roughness + 1.0) / 8.0);
        F = Fresnel(max(dot(H, V), 0.0), F0);

        float NdotL  = max(dot(N, L), 0.0);
        float NdotLs = max(dot(N, Ls), 0.0);
        vec3 spec = (D * G * F) / ((4.0 * NdotV * NdotLs) + 0.001);
        
        vec3 kD = (1.0 - F) * (1.0 - metallic);

        float thickness = 0.0;
        vec3 shadow = vec3(1.0);
        int slot = int(lightShadow[i].x);
        if (slot >= 0)
            shadow = Shadow(i, int(lights[i].position.w), Ng, thickness);
        else thickness = surf.subsurfaceRadius;
        if (causticLookup(i, v_world, cs))
        {
            float blocked;
            vec3 causticFactor = vec3(0.0);
            if (glassShadowLookup(i, blocked)) {
                causticFactor = blocked * cs.light + (1.0 - blocked) * (vec3(1.0) + cs.clear * cs.light);
            } else {
                causticFactor = cs.clear * (vec3(1.0) + cs.light)
                                          + cs.behind * cs.light
                                          + cs.front * vec3(1.0);
            }
            shadow *= causticFactor;
        }
        shadowSum += shadow;

        vec3 Lt = L + N * 0.2;
        float back = pow(max(dot(V, -Lt), 0.0), 4.0);
        float atten = exp(-thickness / max(surf.subsurfaceRadius, 1e-4));

        vec3 wc = surf.subsurface * surf.subsurfaceColor;          // quanto gira ogni canale
        vec3 wrapC = clamp((dot(N, L) + wc) / (1.0 + wc), 0.0, 1.0);
        vec3 diffuseShape = mix(vec3(NdotL), wrapC, surf.subsurface);
        vec3 sssShadow = mix(shadow, max(shadow, vec3(atten)), surf.subsurface);
        diffuse += kD * albedo / PI * diffuseShape * radiance * sssShadow;
        specular += spec * sFactor * NdotLs * radiance * shadow;
        final += albedo * surf.subsurfaceColor * radiance * back * atten * surf.subsurface * kD;
    }

    vec3 kD = (1.0 - kS) * (1.0 - metallic);
    vec3 irradiance = texture(irradianceMap, toEnvironment(N)).rgb;
    vec3 ambient = kD * albedo * irradiance * envParams.x * surf.occlusion;

    if (debugView == 5)
    {
        vec3 value = debugValue(lightCount.x > 0 ? shadowSum / float(lightCount.x) : vec3(1.0));
        fragColor = vec4(value * alpha, alpha);
        return;
    }

    if (debugView != 4)
    {
        diffuse  += ambient * alpha;
        specular += ambientSpec * alpha;
    }

    float outAlpha = surf.alpha;
    if (material.w > 1.5 && sceneInfo.y > 0.5 && surf.transmission > 0.0)
    {
        vec3 front = sceneUv(v_world);
        vec4 back = textureLod(sceneBackFaces, front.xy, 0.0);
        float thick = back.w > 0.0 ? max(back.w - front.z, 0.0) : 0.0;
        float path = thick;

        vec3 transmitted;
        if (surf.dispersion <= 0.0)
        {
            vec3 sc = RefractedLight(V, N, surf.ior, surf.roughness, back, path);
            vec3 sigma = -log(max(surf.attenuationColor, vec3(1e-4))) / surf.attenuationDistance;
            transmitted = sc * exp(-sigma * path);
        }
        else
        {
            const int SAMPLES = 16;
            float size = (SPECTRAL_LAMBDA_MAX - SPECTRAL_LAMBDA_MIN) / float(SAMPLES);
            vec3 cAtt = spectralCoefficients(clamp(surf.attenuationColor, 0.0, 1.0));
            vec3 xyz = vec3(0.0);
            vec3 white = vec3(0.0);

            for (int i = 0; i < SAMPLES; i++)
            {
                float path = thick;
                float lambda = SPECTRAL_LAMBDA_MIN + (float(i) + 0.5) * size;
                vec3 sc = RefractedLight(V, N, Cauchy(surf.ior, surf.dispersion, lambda), surf.roughness, back, path);

                float m = 2.0 * max(max(max(sc.r, sc.g), sc.b), 1e-6);
                float S = spectralEval(spectralCoefficients(sc / m), lambda) * m;

                float sigma = -log(max(spectralEval(cAtt, lambda), 1e-4)) / surf.attenuationDistance;
                S *= exp(-sigma * path);

                vec4 cie = spectralCieAt(lambda);
                xyz += cie.xyz * cie.w * S;
                white += cie.xyz * cie.w;
            }
            transmitted = (XYZ_TO_LINEAR_SRGB * xyz) / (XYZ_TO_LINEAR_SRGB * white);
        }

        diffuse = mix(diffuse, transmitted * (1.0 - kS), surf.transmission);
    }
    
    final += diffuse + specular;
    if (debugView != 4) final += surf.emission;

    fragColor = vec4(final, outAlpha);
}