#pragma once

#include <vector>

#include "engine/io/hdrimage.h"

// The environment as a 2D distribution, for importance sampling it in the traced render
// (path_trace.comp, binding 22): the HDR's luminance on a fixed equirectangular grid, as the
// cumulative tables a sample needs to pick a texel with a probability proportional to the light
// it sends. Built on the CPU when the environment changes (IblMaps), uploaded as one R32F texture
// of Width x (Height + 1) texels:
//
//   rows 0 .. Height-1   row y's conditional CDF over its columns: texel (x, y) is
//                        sum(f(0..x, y)) / sum(f(0..Width-1, y)), so column Width-1 is 1
//   row Height           the marginal CDF over the rows, in columns 0 .. Height-1: texel (y, Height)
//                        is sum(rows 0..y) / sum(all rows), so column Height-1 is 1
//
// with f(x, y) = luminance(x, y) * sin(polar angle of row y): the sine is the equirectangular
// texel's solid angle (rows near the poles cover less of the sphere). The CDFs are inclusive (no
// leading 0): texel x's probability within its row is cdf(x) - cdf(x - 1), with cdf(-1) = 0. A row
// (or the whole image) without light gets a uniform CDF, so every texel stays reachable.
//
// The grid follows equirect_to_cube.frag: column x is the longitude around +Y, u = (x + 0.5) / Width,
// longitude = (u - 0.5) * 2 pi, measured with atan(dir.z, dir.x); row y is the polar angle from +Y,
// v = (y + 0.5) / Height, polar angle = v * pi. Directions are in the environment's own space (the
// cube's): world -> environment is mat3(envRotation).
struct EnvironmentDistribution
{
    static constexpr int Width = 2048;
    static constexpr int Height = 1024;

    std::vector<float> texels; // Width * (Height + 1), row-major, row 0 first

    float at(int x, int y) const { return texels[size_t(y) * Width + size_t(x)]; }

    // From an equirectangular image of any size (resampled to the grid: averaged where it's
    // larger, nearest where it's smaller). Radiance is clamped as the cube's half floats clamp it.
    static EnvironmentDistribution build(const HdrImage &image);
};
