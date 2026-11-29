// The Fluid Volumes' detail noise (Author), one copy for every shader that reads it: the traced
// render (trace_volumes.glsl includes it), fluid_volume.frag and fluid_shadow.frag (the OpenGL
// rebuild of fluid_volume.frag expands the include, FluidSystem's volumeVariant()).
// FBM(p, octaves): fractal value noise, cells of 1 unit, 0..1.

#ifndef FLUID_NOISE_GLSL
#define FLUID_NOISE_GLSL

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

#endif
