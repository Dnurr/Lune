#version 440

// A Fluid Volume's shadow: the light that gets through the volume, seen from a light, into the
// shadow maps' translucency map (FluidSystem::drawShadows())
//
// One fragment per texel of the tile, where the light enters the box (v_world, on a face
// toward the light). Output:
//   rgb  the fraction of the light that gets through the whole volume along the light's ray,
//        per channel (Beer-Lambert: exp(-extinction x smoke x length), as in the self-shadow
//        march of fluid_volume.frag); multiplied by the blend with what's already there
//   a    the linear depth of v_world (linearDepth() below); the blend keeps the nearest, and
//        mesh.frag only dims receivers farther from the light than it

layout(location = 0) in vec3 v_world; // where the light enters the box, world space

layout(location = 0) out vec4 fragColor;

// One per Fluid Volume and tile (FluidSystem::prepareShadows()).
layout(std140, binding = 0) uniform ShadowBuf {
    mat4 lightViewProj; // world -> the light's clip space (this tile), for this backend
    mat4 model;         // box space (the cube -0.5..0.5) -> world
    mat4 worldToBox;    // world -> box space; texture coordinates = box position + 0.5
    vec4 light;         // directional (w = 0): xyz = where it shines (world, unit);
                        // point (w = 1): xyz = its position (world)
    vec4 view;          // x = 1 for a point light's face, y = its near plane, z = its far plane
    vec4 look;          // x = density (extinction per unit of smoke per world unit), y = samples
    vec4 extinction;    // rgb: extinction per channel, relative to look.x (linear; white = grey)
    vec4 detail;        // as fluid_volume.frag's: x = amount, y = rest field A's weight, z = 1 with rest fields
    vec4 detailFrequency; // xyz: noise cycles across the box per axis
};
layout(binding = 1) uniform sampler3D density; // x = smoke, y = temperature; linear, clamped
layout(binding = 2) uniform sampler3D restA;   // the detail's rest coordinates (see fluid_volume.frag)
layout(binding = 3) uniform sampler3D restB;

// The linear depth (0..1) of this fragment, as the translucency map keeps it (see
// shadow_front.frag): orthographic depth is already linear; a point light's perspective depth
// becomes the distance along the face's axis / far.
float linearDepth()
{
    float depth = gl_FragCoord.z;
    if (view.x > 0.5) {
        float near = view.y, far = view.z;
        depth = near / (far - depth * (far - near));
    }
    return depth;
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

const int LIGHT_STEPS = 6;

void main()
{
    vec3 dirW = light.w > 0.5 ? normalize(v_world - light.xyz) : light.xyz;
    vec3 dir  = mat3(worldToBox) * dirW;
    vec3 p    = (worldToBox * vec4(v_world, 1.0)).xyz;

    vec3 l0     = (vec3(-0.5) - p) / dir;
    vec3 l1     = (vec3( 0.5) - p) / dir;
    vec3 lmax   = max(l0, l1);
    float lExit = min(min(lmax.x, lmax.y), lmax.z);

    int   n     = int(look.y);
    float dl    = lExit / float(n);
    float smoke = 0.0;
    for (int j = 0; j < n; j++)
    {
        vec3 q = p + dir * ((float(j) + 0.5) * dl);
        float d = textureLod(density, q + 0.5, 0.0).x;
        if (d > 1e-4) d *= detailFactor(q + 0.5, 1);
        smoke += d;
    }

    vec3 shadow = exp(-smoke * look.x * extinction.rgb * dl);
    fragColor = vec4(shadow, linearDepth());
}
