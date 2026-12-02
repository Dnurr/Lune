#include "envdistribution.h"

#include <algorithm>
#include <cmath>

namespace
{
constexpr double kPi = 3.14159265358979323846;
constexpr float kMaxRadiance = 65000.0f; // IblMaps::setSourceImage(): the half floats' clamp

float luminance(const float *rgb)
{
    return 0.2126f * std::min(rgb[0], kMaxRadiance) + 0.7152f * std::min(rgb[1], kMaxRadiance)
         + 0.0722f * std::min(rgb[2], kMaxRadiance);
}

// Turns `values` (n of them) into its inclusive CDF in place, ending at exactly 1; a uniform one
// when they sum to 0. Returns the sum.
double toCdf(double *values, int n)
{
    double sum = 0.0;
    for (int i = 0; i < n; ++i)
        sum += values[i];
    if (!(sum > 0.0)) {
        for (int i = 0; i < n; ++i)
            values[i] = double(i + 1) / double(n);
        return 0.0;
    }
    double running = 0.0;
    for (int i = 0; i < n; ++i) {
        running += values[i];
        values[i] = running / sum;
    }
    values[n - 1] = 1.0;
    return sum;
}
} // namespace

EnvironmentDistribution EnvironmentDistribution::build(const HdrImage &image)
{
    constexpr int W = Width, H = Height;
    EnvironmentDistribution d;
    d.texels.assign(size_t(W) * size_t(H + 1), 0.0f);

    std::vector<double> row(W), rows(H);
    for (int y = 0; y < H; ++y) {
        const double sinTheta = std::sin((y + 0.5) / H * kPi);
        int y0 = 0, y1 = 0;
        if (!image.isNull()) {
            y0 = int(int64_t(y) * image.height / H);
            y1 = std::max(int(int64_t(y + 1) * image.height / H), y0 + 1);
        }
        for (int x = 0; x < W; ++x) {
            double lum = 0.0;
            if (!image.isNull()) {
                const int x0 = int(int64_t(x) * image.width / W);
                const int x1 = std::max(int(int64_t(x + 1) * image.width / W), x0 + 1);
                for (int sy = y0; sy < y1; ++sy)
                    for (int sx = x0; sx < x1; ++sx)
                        lum += luminance(image.pixel(sx, sy));
                lum /= double((x1 - x0) * (y1 - y0));
            }
            row[size_t(x)] = std::max(lum, 0.0) * sinTheta;
        }
        rows[size_t(y)] = toCdf(row.data(), W);
        for (int x = 0; x < W; ++x)
            d.texels[size_t(y) * W + size_t(x)] = float(row[size_t(x)]);
    }
    toCdf(rows.data(), H);
    for (int y = 0; y < H; ++y)
        d.texels[size_t(H) * W + size_t(y)] = float(rows[size_t(y)]);
    return d;
}
