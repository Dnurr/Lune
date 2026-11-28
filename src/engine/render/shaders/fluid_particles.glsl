// To Smoke particles as a source of a Fluid Volume's simulation (FluidSystem in
// engine/render/fluids.h), for fluid_source.comp: include it after the FluidBuf block (it reads
// grid and solver2). Binding 7 holds what the particles gave this step (fluid_particle_splat.comp,
// see fluid_particle_accum.glsl).

#include "fluid_particle_accum.glsl"

layout(std430, binding = 7) readonly buffer ParticleSources { int particleSources[]; };

// What the particles give voxel `cell` this step: smoke and heat per second (like a Fluid
// Source's), the particles' velocity there (voxels / s, grid axes) and how much particle covers
// the voxel (`weight`, the splat weights times the velocity share: how strongly the velocity
// should take over). False, and zeros, without To Smoke particles feeding this volume
// (FluidBuf.solver2.w = 0).
bool particleSourceAt(ivec3 cell, out float smoke, out float heat, out vec3 velocity, out float weight)
{
    smoke = 0.0;
    heat = 0.0;
    velocity = vec3(0.0);
    weight = 0.0;
    if (solver2.w < 0.5)
        return false;
    uint base = ((uint(cell.z) * grid.y + uint(cell.y)) * grid.x + uint(cell.x)) * PARTICLE_ACCUM_STRIDE;
    smoke = float(particleSources[base]) / PARTICLE_ACCUM_SCALE;
    heat = float(particleSources[base + 1u]) / PARTICLE_ACCUM_SCALE;
    weight = float(particleSources[base + 2u]) / PARTICLE_ACCUM_SCALE;
    if (weight > 0.0)
        velocity = vec3(particleSources[base + 3u], particleSources[base + 4u], particleSources[base + 5u])
                   / (PARTICLE_ACCUM_SCALE * weight);
    return true;
}
