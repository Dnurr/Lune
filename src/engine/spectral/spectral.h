#pragma once

// Spectral data for rendering without a path tracer: what turns colors into spectra and
// spectra back into colors. Plain C++ (no Qt), so the build-time table generator
// (tools/rgb2spec.cpp) can use it too. See docs/rendering.md#spectral-tables.
//
//   - CIE 1931 colour-matching functions (2 degree observer) and the D65 illuminant,
//     360..830 nm in 1 nm steps (ciedata.cpp).
//   - Lune's working space, linear sRGB (Rec.709 primaries, D65 white), to and from XYZ.
//   - RGB to spectrum uplifting after Jakob and Hanika (2019, "A Low-Dimensional Function
//     Space for Efficient Spectral Upsampling"): a color in 0..1 becomes the smooth spectrum
//         s(lambda) = sigmoid(c0 lambda^2 + c1 lambda + c2),  sigmoid(x) = 1/2 + x / (2 sqrt(1 + x^2))
//     with lambda in nm, bounded in 0..1, whose color under D65 is that color. The three
//     coefficients come from a table over the RGB cube, the same kind (and resolution) as
//     Mitsuba's and pbrt's sRGB tables, so the spectra match theirs.

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace Spectral {

constexpr int LambdaMin = 360;                          // nm
constexpr int LambdaMax = 830;                          // nm
constexpr int SampleCount = LambdaMax - LambdaMin + 1; // 1 nm steps

extern const float CieX[SampleCount];
extern const float CieY[SampleCount];
extern const float CieZ[SampleCount];
extern const float D65[SampleCount]; // relative, 100 at 560 nm

// Integral of y bar x D65 over LambdaMin..LambdaMax (nm): divide by it so white under D65
// has Y = 1.
double cieYD65Integral();

// Linear sRGB <-> CIE XYZ (D65 white, Y = 1 for white). Row-major: out[r] = sum m[r][c] in[c].
extern const double SrgbToXyz[3][3];
extern const double XyzToSrgb[3][3];

using Coefficients = std::array<float, 3>; // c0, c1, c2 of the sigmoid polynomial, lambda in nm

double sigmoid(double x);
double evalSpectrum(const Coefficients &c, double lambdaNm);

// The linear sRGB color of a spectrum given as a reflectance (or transmittance) lit by D65,
// integrated over the 1 nm samples: what a spectrum from the table gives back.
std::array<double, 3> spectrumToSrgb(const Coefficients &c);

// The Jakob-Hanika table: res^3 entries for each of the three cases "red / green / blue is
// the largest component". Entry (l, k, j, i), with l the largest component, holds the
// coefficients for the color whose largest component is scale(k) and whose next two
// (cyclically: l+1, l+2) are i/(res-1) and j/(res-1) times it.
struct Rgb2SpecTable
{
    int res = 0;
    std::vector<float> scale; // res values: smoothstep(smoothstep(k / (res - 1)))
    std::vector<float> data;  // [3][res (k)][res (j)][res (i)][3]

    size_t index(int l, int k, int j, int i) const { return ((size_t(l) * res + k) * res + j) * res + i; }

    // Coefficients for a color in 0..1 (clamped), interpolated trilinearly as pbrt does;
    // grays get an exact constant spectrum. The GPU lookup in mesh.frag does the same.
    Coefficients fetch(std::array<float, 3> rgb) const;
};

double smoothstep(double x);

// Optimizes the table (Gauss-Newton in CIELAB, from the middle of each row outward, as
// Jakob and Hanika's rgb2spec_opt). threads <= 0: all cores. res 64 takes seconds.
Rgb2SpecTable buildRgb2SpecTable(int res, int threads = 0);

// Coefficients for one color (Gauss-Newton from a start), lambda in nm. For tests.
Coefficients optimizeCoefficients(std::array<double, 3> rgb, int iterations = 30);

// File format: "LRGB2SPEC", a uint32 version (1), a uint32 res, then data as float32,
// little-endian (scale is recomputed).
std::vector<char> serialize(const Rgb2SpecTable &table);
bool deserialize(const char *bytes, size_t size, Rgb2SpecTable *table, std::string *error = nullptr);

} // namespace Spectral
