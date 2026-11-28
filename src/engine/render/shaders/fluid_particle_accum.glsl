// What To Smoke particles give a Fluid Volume (FluidSystem in engine/render/fluids.h), summed
// per voxel by fluid_particle_splat.comp: PARTICLE_ACCUM_STRIDE ints per voxel (x fastest, then
// y, then z), fixed point (value * PARTICLE_ACCUM_SCALE, so atomicAdd can sum them):
//
//   0  smoke        what the particles give (per second for a simulation; density in Particles mode)
//   1  heat         the same for the temperature
//   2  weight       how much particle covers the voxel (the splat weights, times the velocity share)
//   3..5 velocity   the particles' velocities times their weights (voxels / s, grid axes):
//                   divided by the weight, the voxel's particle velocity
#define PARTICLE_ACCUM_SCALE 4096.0
#define PARTICLE_ACCUM_STRIDE 6u
