#version 440

// A Fluid Volume seen through one pixel: ray marching from the camera (or where the ray enters
// the box) to where it leaves it, or to the scene's surface if that's nearer. Author: to be
// written.
//
// Drawn over the scene (dual-source blending: rgb = light scattered and emitted toward the
// camera, plus `transmittance` = how much of what's behind gets through, per channel; a = how
// much is hidden, on average), into the HDR target, after the meshes and
// before the particles, without depth testing: the march stops at sceneDistance itself.

layout(location = 0) in vec3 v_world; // where the ray leaves the box (a back face), world space
layout(location = 0) out vec4 fragColor;
// Dual-source blending: the second output multiplies what's behind, channel by channel
// (result = behind * transmittance.rgb + fragColor.rgb). Write T here (vec4(T, 1.0) or
// vec4(vec3(T), 1.0)); fragColor.a is still 1 - T (an average if T is per channel).
layout(location = 0, index = 1) out vec4 transmittance;

// One per Fluid Volume (FluidSystem::prepareDraw()).
layout(std140, binding = 0) uniform VolumeBuf {
    mat4 viewProj;       // world -> clip, for this backend
    mat4 model;          // box space (the cube -0.5..0.5) -> world
    mat4 worldToBox;     // world -> box space; texture coordinates = box position + 0.5
    vec4 eye;            // xyz: the camera, world space
    vec4 lightDir;       // xyz: the direction the main light shines along (world, unit); w = 1 with a light
    vec4 lightColor;     // rgb: its radiance (linear, intensity included)
    vec4 look;           // x = density (extinction per unit of smoke per world unit), y = samples,
                         // z = emission (brightness per unit of temperature),
                         // w = 1 when sceneDistance holds the scene (0: a stand-in)
    vec4 color;          // rgb: scattering color (linear)
    vec4 emissionColor;  // rgb: fire color (linear)
    vec4 grid;           // xyz = voxels, w = voxel size (world units)
    vec4 params;         // xy = viewport size in pixels, z = scene time (seconds), w = anisotropy
                         // (the phase function's g, -0.95..0.95: FluidVolume::anisotropy)
    vec4 extinction;     // rgb: extinction per channel, relative to look.x (linear; white = grey)
    vec4 shadowLight;    // x = the main light's index in shadowBuf.lightShadow (-1: no shadows)
    vec4 detail;         // x = detail amount, y = rest field A's weight (B's: 1 - y), z = 1 when the
                         // rest fields are there (0: no detail)
    vec4 detailFrequency; // xyz: noise cycles across the box per axis (rest coordinates are 0..1)
};
layout(binding = 1) uniform sampler3D density;        // x = smoke, y = temperature; linear, clamped
layout(binding = 2) uniform sampler2D sceneDistance;  // view depth of the scene per pixel, like
                                                      // particle.frag's (texelFetch at gl_FragCoord)
// Detail (FluidVolume::detail, fluid_rest.comp): rest coordinates carried by the fluid, two fields
// at half the grid's resolution, sampled like the density (box position + 0.5). xyz: where the
// content at that point was when the field was last reset, in box coordinates (0..1). A noise read
// at rest * detailFrequency.xyz moves with the smoke; mix the two fields' noises by detail.y.
layout(binding = 6) uniform sampler3D restA;
layout(binding = 7) uniform sampler3D restB;

// The meshes' shadows (ShadowMaps): mesh.frag's shadow block, of which sunShadow() below reads
// the directional cascades, the directional atlas through the comparison sampler, and the glass
// map: the translucency map with the meshes' translucent casters only (glass), not the fluid
// volumes (this one's shadow is in the march already).
#define MAX_LIGHTS 8
#define MAX_DIR_SHADOWS 4
#define SHADOW_CASCADES 4
#define MAX_POINT_SHADOWS 4
layout(std140, binding = 3) uniform shadowBuf {
    vec4 lightShadow[MAX_LIGHTS];                            // per light: x slot (-1 = no shadows)
    mat4 dirShadowMatrix[MAX_DIR_SHADOWS * SHADOW_CASCADES]; // world -> (atlas uv, depth), per cascade
    vec4 dirShadowTile[MAX_DIR_SHADOWS * SHADOW_CASCADES];   // uv rectangle of each cascade's tile
    vec4 dirShadowRange[MAX_DIR_SHADOWS * SHADOW_CASCADES];
    mat4 pointShadowMatrix[MAX_POINT_SHADOWS * 6];
    vec4 pointShadowTile[MAX_POINT_SHADOWS * 6];
    vec4 pointShadowRange[MAX_POINT_SHADOWS];
    vec4 shadowAtlas;
    vec4 cascadeSplits;                                      // far distance of cascades 0..3 along the camera's view
    vec4 cameraForward;                                      // xyz: the camera's view direction (unit)
    vec4 translucencyDir;                                    // directional atlas uv -> glass map uv: uv * xy + zw
    vec4 translucencyPoint;
    vec4 frontDepthDir;
    vec4 frontDepthPoint;
};
layout(binding = 4) uniform sampler2DShadow dirShadowMap;
layout(binding = 5) uniform sampler2D shadowGlass; // rgb: light let through, a: nearest linear depth

// How much of the main light reaches a point in the world past the meshes, per channel: 1 = all
// of it, 0 = in an opaque mesh's shadow (filtered over the 4 nearest texels), the color of the
// light through glass in between. The cascade from the distance along the camera's view, as in
// mesh.frag; past the last cascade, or without a shadowed main light: 1.
// textureLod, not texture: fine inside the march (no derivatives needed).
vec3 sunShadow(vec3 world)
{
    int i = int(shadowLight.x);
    if (i < 0)
        return vec3(1.0);
    int slot = int(lightShadow[i].x);
    if (slot < 0)
        return vec3(1.0);
    float camDepth = dot(world - eye.xyz, cameraForward.xyz);
    if (camDepth > cascadeSplits.w)
        return vec3(1.0);
    int cascade = int(camDepth > cascadeSplits.x) + int(camDepth > cascadeSplits.y) + int(camDepth > cascadeSplits.z);
    int t = slot * SHADOW_CASCADES + cascade;
    vec3 p = (dirShadowMatrix[t] * vec4(world, 1.0)).xyz;
    vec4 tile = dirShadowTile[t];
    if (any(lessThan(p.xy, tile.xy)) || any(greaterThan(p.xy, tile.zw)))
        return vec3(1.0);
    vec3 lit = vec3(textureLod(dirShadowMap, p, 0.0));
    // Glass between the point and the light: its depth (linear, like p.z for a directional light)
    // is nearer to the light than the point.
    vec4 glass = textureLod(shadowGlass, p.xy * translucencyDir.xy + translucencyDir.zw, 0.0);
    if (glass.a < p.z - 0.001)
        lit *= glass.rgb;
    return lit;
}

uvec3 PCG3D(uvec3 v)
{
    v = v * 1664525u + 1013904223u;

    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;

    v ^= v >> 16u;

    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;

    return v;
}

float Hash31(vec3 p) {
    uvec3 v = uvec3(ivec3(floor(p)));
    uint h = PCG3D(v).x;
    return float(h) * (1.0 / 4294967295.0);
}

float ValueNoise3D(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);

    vec3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);

    float n000 = Hash31(i + vec3(0.0, 0.0, 0.0));
    float n100 = Hash31(i + vec3(1.0, 0.0, 0.0));
    float n010 = Hash31(i + vec3(0.0, 1.0, 0.0));
    float n110 = Hash31(i + vec3(1.0, 1.0, 0.0));
    float n001 = Hash31(i + vec3(0.0, 0.0, 1.0));
    float n101 = Hash31(i + vec3(1.0, 0.0, 1.0));
    float n011 = Hash31(i + vec3(0.0, 1.0, 1.0));
    float n111 = Hash31(i + vec3(1.0, 1.0, 1.0));

    float nx00 = mix(n000, n100, u.x);
    float nx10 = mix(n010, n110, u.x);
    float nx01 = mix(n001, n101, u.x);
    float nx11 = mix(n011, n111, u.x);

    float nxy0 = mix(nx00, nx10, u.y);
    float nxy1 = mix(nx01, nx11, u.y);

    return mix(nxy0, nxy1, u.z);
}

float FBM(vec3 p, int octaves) {
    float value = 0.0;
    float amplitude = 0.5;
    float frequency = 1.0;
    float total = 0.0;

    for (int i = 0; i < octaves; i++) {
        value += amplitude * ValueNoise3D(p * frequency);
        total += amplitude;
        frequency *= 2.02;
        amplitude *= 0.5;
    }

    return value / total;
}

float detailFactor(vec3 uvw, int octaves)
{
    if (detail.z < 0.5) return 1.0;
    vec3 a      = textureLod(restA, uvw, 0.0).xyz * detailFrequency.xyz;
    vec3 b      = textureLod(restB, uvw, 0.0).xyz * detailFrequency.xyz;
    float noise = mix(FBM(b, octaves), FBM(a, octaves), detail.y) * 2.0 - 1.0;
    return max(0.0, 1.0 + detail.x * noise);
}

void main()
{
    vec3 o = (worldToBox * vec4(eye.xyz, 1.0)).xyz;
    vec3 e = (worldToBox * vec4(v_world, 1.0)).xyz;

    vec3 dir = e - o;

    vec3 t0      = (vec3(-0.5) - o) / dir;
    vec3 t1      = (vec3( 0.5) - o) / dir;
    vec3 tmin    = min(t0, t1);
    float tEnter = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
    float tExit  = 1.0;
        
    if (look.w > 0.5)
    {
        float sceneDepth = texelFetch(sceneDistance, ivec2(gl_FragCoord.xy), 0).r;
        float exitDepth  = 1.0 / gl_FragCoord.w;
        tExit            = min(tExit, sceneDepth / exitDepth);
    }
    
    if (tExit <= tEnter) discard;

    int n    = int(look.y);
    float dt = (tExit - tEnter) / float(n);
    float ds = length(v_world - eye.xyz) * dt;
    
    vec3 L              = vec3(0.0);
    vec3 T              = vec3(1.0);
    vec3 scatteredLight = color.rgb * lightColor.rgb * lightDir.w;

    const int LIGHT_STEPS = 6;
    vec3 toLight = mat3(worldToBox) * (-lightDir.xyz);

    for (int i = 0; i < n; i++)
    {
        vec3 p = o + dir * (tEnter + (float(i) + 0.5) * dt);
        
        vec2 s      = textureLod(density, p + 0.5, 0.0).xy;
        
        if (s.x > 1e-4)
        {
            s.x *= detailFactor(p + 0.5, 4);
        }
        
        vec3 sigma = s.x * look.x * extinction.rgb;
        vec3 stepT = exp(-sigma * ds);

        float smoke  = 0.0;
        float dl     = 0.0;

        if (max(sigma.r, max(sigma.g, sigma.b)) > 1e-4)
        {
            vec3 l0     = (vec3(-0.5) - p) / toLight;
            vec3 l1     = (vec3( 0.5) - p) / toLight;
            vec3 lmax   = max(l0, l1);
            float lExit = min(min(lmax.x, lmax.y), lmax.z);
            dl          = lExit / float(LIGHT_STEPS);

            for (int j = 0; j < LIGHT_STEPS; j++)
            {
                vec3 q = p + toLight * ((float(j) + 0.5) * dl);
                float d = textureLod(density, q + 0.5, 0.0).x;
                if (d > 1e-4) d *= detailFactor(q + 0.5, 1);
                smoke += d;
            }
        }

        vec3 shadow = exp(-smoke * look.x * extinction.rgb * dl);

        if (max(T.r, max(T.g, T.b)) < 0.01) break;
        vec3 world = (model * vec4(p, 1.0)).xyz;
        
        float cosT  = dot(normalize(v_world - eye.xyz), -lightDir.xyz);
        float d     = 1.0 + params.w * params.w - 2.0 * params.w * cosT;
        float phase = (1.0 - params.w * params.w) / (d * sqrt(d));

        L += T * (1.0 - stepT) * scatteredLight * shadow * sunShadow(world) * phase;
        L += T * emissionColor.rgb * s.y * look.z * ds;
        T *= stepT;
    }

    transmittance = vec4(T, 1.0);
    fragColor = vec4(L, 1.0 - dot(T, vec3(1.0 / 3.0)));
}
