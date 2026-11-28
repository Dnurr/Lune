// The Fluid Volumes in the traced render (PathTracer::setVolumes(), FluidSystem::tracedVolumes()):
// up to MAX_TRACE_VOLUMES boxes of smoke, each with its density texture and its look, plus the
// largest smoke density of each grid (a majorant for delta tracking). Lookups (Claude); the
// integration is path_trace.comp's (Author).
//
// Bindings 15..20 (path_trace.comp's other bindings are 0..14 and 25..27).

#define MAX_TRACE_VOLUMES 4 // PathTracer::MaxVolumes

struct TraceVolume
{
    mat4 worldToBox;     // world -> box space (the cube -0.5..0.5); texture coordinates = box + 0.5
    mat4 boxToWorld;     // box space -> world
    vec4 grid;           // xyz = voxels, w = voxel size (world units)
    vec4 look;           // x = density (extinction per unit of smoke per world unit, like
                         // fluid_volume.frag's look.x), y = emission (brightness per unit of temperature)
    vec4 color;          // rgb: scattering color (linear): the albedo of a scattering event
    vec4 extinction;     // rgb: extinction per channel, relative to look.x (linear; white = grey)
    vec4 emissionColor;  // rgb: fire color (linear)
};
layout(std140, binding = 15) uniform TraceVolumesBuf {
    ivec4 volumeInfo;    // x = volumes in use (0..MAX_TRACE_VOLUMES)
    TraceVolume volumes[MAX_TRACE_VOLUMES];
};
// Each volume's fields: x = smoke, y = temperature; linear filtering, clamped. Unused ones: a 1x1x1
// texture of zeros. Separate bindings, not an array: a path picks its volume per pixel, and
// indexing an array of samplers with a non-uniform index isn't portable.
layout(binding = 16) uniform sampler3D volumeDensity0;
layout(binding = 17) uniform sampler3D volumeDensity1;
layout(binding = 18) uniform sampler3D volumeDensity2;
layout(binding = 19) uniform sampler3D volumeDensity3;
// The largest smoke density in each volume's grid (trace_volume_columns.comp, trace_volume_max.comp):
// x = the volume's index. A texture, not a buffer: path_trace.comp is at Direct3D 11's limit of
// storage resources (8).
layout(binding = 20) uniform sampler2D volumeMaxima;

int volumeCount()
{
    return volumeInfo.x;
}

// Where `ray` (unit direction) is inside volume `i` between tMin and tMax: [t0, t1]. False when it
// misses the box there.
bool volumeRange(int i, Ray ray, float tMin, float tMax, out float t0, out float t1)
{
    // Box space is an affine map of world space: the same t along the mapped ray.
    vec3 o = (volumes[i].worldToBox * vec4(ray.origin, 1.0)).xyz;
    vec3 d = mat3(volumes[i].worldToBox) * ray.dir;
    vec3 inv = 1.0 / d; // +-inf on an axis the ray runs along: the slab test still works
    vec3 a = (vec3(-0.5) - o) * inv;
    vec3 b = (vec3(0.5) - o) * inv;
    vec3 lo = min(a, b), hi = max(a, b);
    t0 = max(max(lo.x, lo.y), max(lo.z, tMin));
    t1 = min(min(hi.x, hi.y), min(hi.z, tMax));
    return t0 < t1;
}

// Volume `i`'s fields at a world position: x = smoke, y = temperature (0 outside the box).
vec2 volumeFields(int i, vec3 world)
{
    vec3 uvw = (volumes[i].worldToBox * vec4(world, 1.0)).xyz + 0.5;
    if (any(lessThan(uvw, vec3(0.0))) || any(greaterThan(uvw, vec3(1.0))))
        return vec2(0.0);
    vec2 s;
    if (i == 0)
        s = textureLod(volumeDensity0, uvw, 0.0).xy;
    else if (i == 1)
        s = textureLod(volumeDensity1, uvw, 0.0).xy;
    else if (i == 2)
        s = textureLod(volumeDensity2, uvw, 0.0).xy;
    else
        s = textureLod(volumeDensity3, uvw, 0.0).xy;
    return max(s, vec2(0.0));
}

// The largest smoke anywhere in volume `i` (what volumeFields().x never exceeds there).
float volumeMaxSmoke(int i)
{
    return texelFetch(volumeMaxima, ivec2(i, 0), 0).x;
}

// Volume `i`'s extinction coefficient (per world unit, per channel) for `smoke`: as fluid_volume.frag.
vec3 volumeSigmaT(int i, float smoke)
{
    return smoke * volumes[i].look.x * volumes[i].extinction.rgb;
}
