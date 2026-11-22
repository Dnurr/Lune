#include "spectraltables.h"

#include <QFile>
#include <QtDebug>
#include <rhi/qrhi.h>

#include "engine/spectral/spectral.h"

SpectralTables::SpectralTables() = default;
SpectralTables::~SpectralTables() = default;

void SpectralTables::initialize(QRhi *rhi)
{
    // CIE functions and D65, normalized so white integrates to Y = 1.
    const double norm = Spectral::cieYD65Integral();
    m_cieData.resize(size_t(Spectral::SampleCount) * 4);
    for (int i = 0; i < Spectral::SampleCount; ++i) {
        float *t = &m_cieData[size_t(i) * 4];
        t[0] = Spectral::CieX[i];
        t[1] = Spectral::CieY[i];
        t[2] = Spectral::CieZ[i];
        t[3] = float(Spectral::D65[i] / norm);
    }

    Spectral::Rgb2SpecTable table;
    QFile file(QStringLiteral(":/spectral/rgb2spec_srgb.bin"));
    std::string error = "not found";
    bool ok = false;
    if (file.open(QIODevice::ReadOnly)) {
        const QByteArray bytes = file.readAll();
        ok = Spectral::deserialize(bytes.constData(), size_t(bytes.size()), &table, &error);
    }
    if (!ok) {
        qWarning("Spectral: the RGB to spectrum table couldn't be loaded (%s); colors become flat spectra.",
                 error.c_str());
        table.res = 2;
        table.data.assign(size_t(3) * 2 * 2 * 2 * 3, 0.0f);
    }
    m_res = table.res;
    const size_t texels = size_t(3) * m_res * m_res * m_res;
    m_tableData.resize(texels * 4);
    for (size_t i = 0; i < texels; ++i) {
        m_tableData[i * 4 + 0] = table.data[i * 3 + 0];
        m_tableData[i * 4 + 1] = table.data[i * 3 + 1];
        m_tableData[i * 4 + 2] = table.data[i * 3 + 2];
        m_tableData[i * 4 + 3] = 0.0f;
    }

    if (!rhi->isTextureFormatSupported(QRhiTexture::RGBA32F))
        qWarning("Spectral: RGBA32F textures aren't supported here; the spectral tables won't be right.");
    m_cie.reset(rhi->newTexture(QRhiTexture::RGBA32F, QSize(Spectral::SampleCount, 1)));
    m_cie->setName(QByteArrayLiteral("Spectral CIE"));
    m_cie->create();
    m_table.reset(rhi->newTexture(QRhiTexture::RGBA32F, m_res, m_res, 3 * m_res, 1, QRhiTexture::ThreeDimensional));
    m_table->setName(QByteArrayLiteral("Spectral RGB table"));
    m_table->create();
    m_sampler.reset(rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                    QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_sampler->create();
    m_uploaded = false;
}

void SpectralTables::release()
{
    m_cie.reset();
    m_table.reset();
    m_sampler.reset();
}

void SpectralTables::upload(QRhiResourceUpdateBatch *rub)
{
    if (m_uploaded || !m_cie)
        return;
    rub->uploadTexture(m_cie.get(),
                       QRhiTextureUploadDescription({ 0, 0,
                                                      QRhiTextureSubresourceUploadDescription(
                                                          m_cieData.data(), quint32(m_cieData.size() * sizeof(float))) }));
    // One entry per depth slice (for 3D textures the "layer" is the slice).
    const size_t sliceFloats = size_t(m_res) * m_res * 4;
    QList<QRhiTextureUploadEntry> slices;
    for (int z = 0; z < 3 * m_res; ++z)
        slices.append(QRhiTextureUploadEntry(z, 0,
                                             QRhiTextureSubresourceUploadDescription(
                                                 &m_tableData[size_t(z) * sliceFloats], quint32(sliceFloats * sizeof(float)))));
    QRhiTextureUploadDescription desc;
    desc.setEntries(slices.cbegin(), slices.cend());
    rub->uploadTexture(m_table.get(), desc);
    m_uploaded = true;
    // The upload descriptions hold copies.
    m_cieData = {};
    m_tableData = {};
}
