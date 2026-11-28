#pragma once

#include <QString>

// The traced render's denoiser: Intel Open Image Denoise ("RT" filter, HDR, guided by the first
// surface's albedo and normal), on the GPU where OIDN has a device for it (CUDA, HIP, SYCL),
// else on the CPU.
//
// OIDN is loaded at run time (OpenImageDenoise.dll next to the executable, copied there by the
// build from third_party/oidn-<version>), so Lune builds and runs without it: available() is
// then false and image renders skip the step. Its device is made once per process (starting
// CUDA takes a moment) and kept; so are the last denoise's filter and device buffers, for the
// next image of the same size and guides (a video's frames: the filter's commit, its weights
// and kernels, costs more than filtering a 1080p image).
namespace Denoiser
{
// Whether OIDN could be loaded (and a device made: the first call does it).
bool available();

// Denoises `color` in place: width x height pixels of 4 floats (RGB linear radiance, A
// ignored), guided by `albedo` and `normal` in the same layout (either may be null). False (and
// `error`) if it couldn't. `device`: which OIDN device ran it ("CUDA", "CPU", ...).
bool denoise(float *color, const float *albedo, const float *normal, int width, int height, QString *error,
             QString *device = nullptr);
} // namespace Denoiser
