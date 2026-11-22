// Build-time tool: optimizes the RGB to spectrum table (Jakob-Hanika, linear sRGB under
// D65) and writes it for the renderer, which embeds it as :/spectral/rgb2spec_srgb.bin.
//
//     lune_rgb2spec <res> <output file>
#include "engine/spectral/spectral.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>

int main(int argc, char **argv)
{
    if (argc != 3) {
        std::fprintf(stderr, "usage: lune_rgb2spec <res> <output file>\n");
        return 2;
    }
    const int res = std::atoi(argv[1]);
    if (res < 2 || res > 256) {
        std::fprintf(stderr, "lune_rgb2spec: res must be 2..256\n");
        return 2;
    }
    const auto start = std::chrono::steady_clock::now();
    const Spectral::Rgb2SpecTable table = Spectral::buildRgb2SpecTable(res);
    const std::vector<char> bytes = Spectral::serialize(table);
    std::ofstream out(argv[2], std::ios::binary);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    if (!out) {
        std::fprintf(stderr, "lune_rgb2spec: can't write %s\n", argv[2]);
        return 1;
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("lune_rgb2spec: %d^3 x 3 table in %.1f s -> %s\n", res, seconds, argv[2]);
    return 0;
}
