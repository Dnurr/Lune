#include "engine/spectral/spectral.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <thread>

namespace Spectral {

// From the sRGB primaries and the D65 white point (x 0.3127, y 0.3290), IEC 61966-2-1.
const double SrgbToXyz[3][3] = {
    { 0.4123907992659595, 0.3575843393838780, 0.1804807884018343 },
    { 0.2126390058715104, 0.7151686787677559, 0.0721923153607337 },
    { 0.0193308187155918, 0.1191947797946259, 0.9505321522496608 },
};
const double XyzToSrgb[3][3] = {
    { 3.2409699419045226, -1.5373831775700939, -0.4986107602930034 },
    { -0.9692436362808796, 1.8759675015077202, 0.0415550574071756 },
    { 0.0556300796969936, -0.2039769588889765, 1.0569715142428786 },
};

namespace {

// Trapezoid weights over the 1 nm samples.
double weight(int i)
{
    return (i == 0 || i == SampleCount - 1) ? 0.5 : 1.0;
}

// What the optimizer integrates against, made once.
struct Tables
{
    double rgb[3][SampleCount]; // linear sRGB of each sample under D65, Y(white) = 1, weights folded in
    double lambda01[SampleCount]; // the sample's wavelength mapped to 0..1
    double white[3];             // XYZ of white (the spectrum 1) under D65

    Tables()
    {
        const double norm = cieYD65Integral();
        white[0] = white[1] = white[2] = 0.0;
        for (int i = 0; i < SampleCount; ++i) {
            const double xyz[3] = { CieX[i], CieY[i], CieZ[i] };
            const double w = weight(i) * D65[i] / norm;
            for (int k = 0; k < 3; ++k) {
                rgb[k][i] = w * (XyzToSrgb[k][0] * xyz[0] + XyzToSrgb[k][1] * xyz[1] + XyzToSrgb[k][2] * xyz[2]);
                white[k] += w * xyz[k];
            }
            lambda01[i] = double(i) / (SampleCount - 1);
        }
    }
};

const Tables &tables()
{
    static const Tables t;
    return t;
}

// Linear sRGB -> CIELAB (white: D65 as integrated above).
void srgbToLab(const double rgb[3], double lab[3])
{
    const Tables &t = tables();
    double f[3];
    for (int k = 0; k < 3; ++k) {
        const double v = (SrgbToXyz[k][0] * rgb[0] + SrgbToXyz[k][1] * rgb[1] + SrgbToXyz[k][2] * rgb[2]) / t.white[k];
        constexpr double delta = 6.0 / 29.0;
        f[k] = v > delta * delta * delta ? std::cbrt(v) : v / (3.0 * delta * delta) + 4.0 / 29.0;
    }
    lab[0] = 116.0 * f[1] - 16.0;
    lab[1] = 500.0 * (f[0] - f[1]);
    lab[2] = 200.0 * (f[1] - f[2]);
}

// Lab of the spectrum with coefficients c (in lambda01) minus the target Lab.
void residual(const double c[3], const double targetLab[3], double out[3])
{
    const Tables &t = tables();
    double rgb[3] = { 0.0, 0.0, 0.0 };
    for (int i = 0; i < SampleCount; ++i) {
        const double l = t.lambda01[i];
        const double s = sigmoid((c[0] * l + c[1]) * l + c[2]);
        for (int k = 0; k < 3; ++k)
            rgb[k] += t.rgb[k][i] * s;
    }
    double lab[3];
    srgbToLab(rgb, lab);
    for (int k = 0; k < 3; ++k)
        out[k] = lab[k] - targetLab[k];
}

// Solves m x = b (3x3); false if m is singular.
bool solve3(const double m[3][3], const double b[3], double x[3])
{
    const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                     + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (!(std::abs(det) > 1e-15))
        return false;
    for (int col = 0; col < 3; ++col) {
        double t[3][3];
        std::memcpy(t, m, sizeof(t));
        for (int r = 0; r < 3; ++r)
            t[r][col] = b[r];
        x[col] = (t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0])
                  + t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0]))
               / det;
    }
    return true;
}

// Gauss-Newton on the coefficients (in lambda01) toward a color, from where c is.
void gaussNewton(const double rgb[3], double c[3], int iterations)
{
    double target[3];
    srgbToLab(rgb, target);
    for (int it = 0; it < iterations; ++it) {
        double r[3];
        residual(c, target, r);
        double jac[3][3]; // jac[row][col] = d r[row] / d c[col], central differences
        constexpr double eps = 1e-4;
        for (int col = 0; col < 3; ++col) {
            double cp[3] = { c[0], c[1], c[2] }, cm[3] = { c[0], c[1], c[2] };
            cp[col] += eps;
            cm[col] -= eps;
            double rp[3], rm[3];
            residual(cp, target, rp);
            residual(cm, target, rm);
            for (int row = 0; row < 3; ++row)
                jac[row][col] = (rp[row] - rm[row]) / (2.0 * eps);
        }
        double x[3];
        if (!solve3(jac, r, x))
            break;
        double err = 0.0;
        for (int k = 0; k < 3; ++k) {
            c[k] -= x[k];
            err += r[k] * r[k];
        }
        // Keep the polynomial from running off (as rgb2spec_opt).
        const double largest = std::max({ c[0], c[1], c[2] });
        if (largest > 200.0)
            for (int k = 0; k < 3; ++k)
                c[k] *= 200.0 / largest;
        if (err < 1e-6)
            break;
    }
}

// Coefficients in lambda01 -> in nm.
Coefficients toNm(const double c[3])
{
    constexpr double c0 = LambdaMin, c1 = 1.0 / (LambdaMax - LambdaMin);
    return { float(c[0] * c1 * c1), float(c[1] * c1 - 2.0 * c[0] * c0 * c1 * c1),
             float(c[2] - c[1] * c0 * c1 + c[0] * (c0 * c1) * (c0 * c1)) };
}

constexpr char Magic[9] = { 'L', 'R', 'G', 'B', '2', 'S', 'P', 'E', 'C' };
constexpr uint32_t Version = 1;

} // namespace

double cieYD65Integral()
{
    static const double integral = [] {
        double s = 0.0;
        for (int i = 0; i < SampleCount; ++i)
            s += weight(i) * CieY[i] * D65[i];
        return s;
    }();
    return integral;
}

double sigmoid(double x)
{
    if (std::isinf(x))
        return x > 0.0 ? 1.0 : 0.0;
    return 0.5 + x / (2.0 * std::sqrt(1.0 + x * x));
}

double evalSpectrum(const Coefficients &c, double lambdaNm)
{
    return sigmoid((double(c[0]) * lambdaNm + c[1]) * lambdaNm + c[2]);
}

std::array<double, 3> spectrumToSrgb(const Coefficients &c)
{
    const Tables &t = tables();
    std::array<double, 3> rgb { 0.0, 0.0, 0.0 };
    for (int i = 0; i < SampleCount; ++i) {
        const double s = evalSpectrum(c, LambdaMin + i);
        for (int k = 0; k < 3; ++k)
            rgb[size_t(k)] += t.rgb[k][i] * s;
    }
    return rgb;
}

double smoothstep(double x)
{
    return x * x * (3.0 - 2.0 * x);
}

Coefficients Rgb2SpecTable::fetch(std::array<float, 3> rgb) const
{
    for (float &v : rgb)
        v = std::clamp(v, 0.0f, 1.0f);
    if (rgb[0] == rgb[1] && rgb[1] == rgb[2]) {
        // Gray: the constant spectrum, sigmoid(c2) = gray exactly (kept off 0 and 1, where
        // c2 would be infinite).
        const double g = std::clamp(double(rgb[0]), 1e-4, 1.0 - 1e-4);
        return { 0.0f, 0.0f, float((g - 0.5) / std::sqrt(g * (1.0 - g))) };
    }
    const int l = rgb[0] > rgb[1] ? (rgb[0] > rgb[2] ? 0 : 2) : (rgb[1] > rgb[2] ? 1 : 2);
    const float z = rgb[size_t(l)];
    const float x = rgb[size_t((l + 1) % 3)] * float(res - 1) / z;
    const float y = rgb[size_t((l + 2) % 3)] * float(res - 1) / z;
    const int xi = std::min(int(x), res - 2), yi = std::min(int(y), res - 2);
    int zi = int(std::upper_bound(scale.begin(), scale.end(), z) - scale.begin()) - 1;
    zi = std::clamp(zi, 0, res - 2);
    const float dx = x - float(xi), dy = y - float(yi);
    const float dz = (z - scale[size_t(zi)]) / (scale[size_t(zi + 1)] - scale[size_t(zi)]);
    Coefficients out {};
    for (int c = 0; c < 3; ++c) {
        auto at = [&](int k, int j, int i) { return data[index(l, zi + k, yi + j, xi + i) * 3 + size_t(c)]; };
        auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
        out[size_t(c)] = lerp(lerp(lerp(at(0, 0, 0), at(0, 0, 1), dx), lerp(at(0, 1, 0), at(0, 1, 1), dx), dy),
                              lerp(lerp(at(1, 0, 0), at(1, 0, 1), dx), lerp(at(1, 1, 0), at(1, 1, 1), dx), dy), dz);
    }
    return out;
}

Rgb2SpecTable buildRgb2SpecTable(int res, int threads)
{
    Rgb2SpecTable t;
    t.res = res;
    t.scale.resize(size_t(res));
    for (int k = 0; k < res; ++k)
        t.scale[size_t(k)] = float(smoothstep(smoothstep(double(k) / (res - 1))));
    t.data.assign(size_t(3) * res * res * res * 3, 0.0f);
    tables(); // made before the threads start

    // One job per (l, j) row; each walks k from a fifth of the way up, outward, starting
    // every step from the previous solution (Gauss-Newton needs a close start).
    std::atomic<int> next { 0 };
    auto work = [&] {
        for (int job; (job = next.fetch_add(1)) < 3 * res;) {
            const int l = job / res, j = job % res;
            const double y = double(j) / (res - 1);
            for (int i = 0; i < res; ++i) {
                const double x = double(i) / (res - 1);
                const int start = res / 5;
                auto solve = [&](int k, double c[3]) {
                    const double b = t.scale[size_t(k)];
                    double rgb[3];
                    rgb[l] = b;
                    rgb[(l + 1) % 3] = x * b;
                    rgb[(l + 2) % 3] = y * b;
                    gaussNewton(rgb, c, 15);
                    const Coefficients nm = toNm(c);
                    std::memcpy(&t.data[t.index(l, k, j, i) * 3], nm.data(), sizeof(float) * 3);
                };
                double c[3] = { 0.0, 0.0, 0.0 };
                for (int k = start; k < res; ++k)
                    solve(k, c);
                c[0] = c[1] = c[2] = 0.0;
                for (int k = start; k >= 0; --k)
                    solve(k, c);
            }
        }
    };
    if (threads <= 0)
        threads = int(std::max(1u, std::thread::hardware_concurrency()));
    std::vector<std::thread> pool;
    for (int n = 0; n < threads - 1; ++n)
        pool.emplace_back(work);
    work();
    for (std::thread &th : pool)
        th.join();
    return t;
}

Coefficients optimizeCoefficients(std::array<double, 3> rgb, int iterations)
{
    // Walk up from a darker version of the color, as the table does along its scale.
    double c[3] = { 0.0, 0.0, 0.0 };
    constexpr int steps = 8;
    for (int s = 1; s <= steps; ++s) {
        const double f = double(s) / steps;
        const double target[3] = { rgb[0] * f, rgb[1] * f, rgb[2] * f };
        gaussNewton(target, c, iterations);
    }
    return toNm(c);
}

std::vector<char> serialize(const Rgb2SpecTable &table)
{
    std::vector<char> out(sizeof(Magic) + 8 + table.data.size() * sizeof(float));
    char *p = out.data();
    std::memcpy(p, Magic, sizeof(Magic));
    p += sizeof(Magic);
    const uint32_t header[2] = { Version, uint32_t(table.res) };
    std::memcpy(p, header, 8);
    p += 8;
    std::memcpy(p, table.data.data(), table.data.size() * sizeof(float));
    return out;
}

bool deserialize(const char *bytes, size_t size, Rgb2SpecTable *table, std::string *error)
{
    auto fail = [error](const char *message) {
        if (error)
            *error = message;
        return false;
    };
    if (size < sizeof(Magic) + 8 || std::memcmp(bytes, Magic, sizeof(Magic)) != 0)
        return fail("not an RGB to spectrum table");
    uint32_t header[2];
    std::memcpy(header, bytes + sizeof(Magic), 8);
    if (header[0] != Version)
        return fail("unsupported RGB to spectrum table version");
    const int res = int(header[1]);
    const size_t count = size_t(3) * res * res * res * 3;
    if (res < 2 || res > 256 || size != sizeof(Magic) + 8 + count * sizeof(float))
        return fail("RGB to spectrum table of the wrong size");
    table->res = res;
    table->scale.resize(size_t(res));
    for (int k = 0; k < res; ++k)
        table->scale[size_t(k)] = float(smoothstep(smoothstep(double(k) / (res - 1))));
    table->data.resize(count);
    std::memcpy(table->data.data(), bytes + sizeof(Magic) + 8, count * sizeof(float));
    return true;
}

} // namespace Spectral
