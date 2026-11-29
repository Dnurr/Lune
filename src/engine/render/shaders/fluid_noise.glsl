// The Fluid Volumes' detail noise, one copy for every shader that reads it: the traced render
// (trace_volumes.glsl includes it) and, once moved here, fluid_volume.frag and fluid_shadow.frag
// (#include "fluid_noise.glsl" after #extension GL_GOOGLE_include_directive : require; the
// OpenGL rebuild of fluid_volume.frag expands it, FluidSystem's volumeVariant()).
//
// Author: move the noise here from fluid_volume.frag (PCG3D, Hash31, ValueNoise3D, FBM) and
// drop the copies in fluid_volume.frag and fluid_shadow.frag. Until then FBM() is a constant,
// so the traced smoke shows no detail (a factor of 1).

#ifndef FLUID_NOISE_GLSL
#define FLUID_NOISE_GLSL

// Fractal value noise at `p` (noise cells of 1 unit), `octaves` octaves: 0..1, 0.5 on average.
float FBM(vec3 p, int octaves)
{
    return 0.5; // TODO (Author): fluid_volume.frag's FBM
}

#endif
