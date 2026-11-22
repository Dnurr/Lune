#pragma once

#include <memory>
#include <vector>

class QRhi;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiTexture;

// The spectral tables on the GPU, bindings 25..27 of every mesh SRB (see mesh.frag and
// docs/rendering.md#spectral-tables):
//
//   cie    2D, 471 x 1, RGBA32F: texel i = 360 + i nm; rgb = CIE 1931 x bar, y bar, z bar,
//          a = D65 divided by the integral of y bar x D65 (so white integrates to Y = 1).
//   table  3D, res x res x 3 res, RGBA32F: the Jakob-Hanika RGB to spectrum coefficients
//          (c0, c1, c2 for lambda in nm, a unused); slice l * res + k holds the case
//          "component l is the largest" at scale index k, x = i, y = j as in
//          Spectral::Rgb2SpecTable. Read with texelFetch (the lookup interpolates itself).
//   sampler nearest, clamped, for both.
//
// The table is made at build time (tools/rgb2spec.cpp) and embedded at
// :/spectral/rgb2spec_srgb.bin; without it (a program built without the resource) it's a
// 2^3 table of zeros: every color becomes the flat spectrum 0.5, with a warning.
class SpectralTables
{
public:
    SpectralTables();
    ~SpectralTables();

    void initialize(QRhi *rhi);
    void release();

    // Uploads the tables the first time it's called after initialize().
    void upload(QRhiResourceUpdateBatch *rub);

    QRhiTexture *cie() const { return m_cie.get(); }
    QRhiTexture *table() const { return m_table.get(); }
    QRhiSampler *sampler() const { return m_sampler.get(); }
    int tableResolution() const { return m_res; }

private:
    std::unique_ptr<QRhiTexture> m_cie;
    std::unique_ptr<QRhiTexture> m_table;
    std::unique_ptr<QRhiSampler> m_sampler;
    std::vector<float> m_cieData;   // RGBA, made in initialize(), dropped once uploaded
    std::vector<float> m_tableData; // RGBA
    int m_res = 0;
    bool m_uploaded = false;
};
