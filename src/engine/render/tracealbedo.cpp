#include "tracealbedo.h"
#include "rayscene.h"
#include "shadernames.h"

#include <QFile>
#include <QFloat16>
#include <QImage>
#include <rhi/qrhi.h>

#include <cmath>
#include <cstring>

namespace
{
QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("TraceAlbedo: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

int toSrgb8(float c)
{
    c = c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(qMax(c, 0.0f), 1.0f / 2.4f) - 0.055f;
    return qBound(0, int(std::lround(c * 255.0f)), 255);
}
} // namespace

QString TraceAlbedo::requestedFile()
{
    return qEnvironmentVariable("LUNE_TRACE_ALBEDO");
}

void TraceAlbedo::initialize(QRhi *rhi, const RayScene *rays)
{
    m_rhi = rhi;
    m_rays = rays;
    m_size = QSize();
    m_generation = ~quint64(0);
    m_ubuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 96));
    m_ubuf->create();
    m_image.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(1, 1), 1, QRhiTexture::UsedWithLoadStore));
    m_image->create();
    m_srb.reset(m_rhi->newShaderResourceBindings());
    rebuildBindings();
    m_pipe.reset(m_rhi->newComputePipeline());
    m_pipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("trace_albedo.comp")) });
    m_pipe->setShaderResourceBindings(m_srb.get());
    if (!m_pipe->create())
        qWarning("TraceAlbedo: the pipeline (trace_albedo.comp) couldn't be created.");
}

void TraceAlbedo::release()
{
    m_pipe.reset();
    m_srb.reset();
    m_image.reset();
    m_ubuf.reset();
    m_rays = nullptr;
    m_rhi = nullptr;
}

void TraceAlbedo::rebuildBindings()
{
    // The ray scene's buffers are made again when it uploads new trees (generation()).
    const quint64 generation = m_rays->generation();
    if (generation == m_generation && m_srb->bindingCount() > 0)
        return;
    m_generation = generation;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    m_srb->setBindings({ B::uniformBuffer(0, cs, m_ubuf.get()),
                         B::imageStore(1, cs, m_image.get(), 0),
                         B::bufferLoad(8, cs, m_rays->nodes()),
                         B::bufferLoad(9, cs, m_rays->vertices()),
                         B::bufferLoad(10, cs, m_rays->triangles()),
                         B::bufferLoad(11, cs, m_rays->instances()) });
    m_srb->create();
}

void TraceAlbedo::prepare(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &viewProj, const QVector3D &eye, const QSize &size)
{
    if (!m_rhi || size.isEmpty())
        return;
    if (size != m_size) {
        m_size = size;
        m_image->setPixelSize(size);
        m_image->create();
        m_generation = ~quint64(0); // the image was made again
    }
    float d[24] = {};
    const QMatrix4x4 inv = viewProj.inverted();
    std::memcpy(d, inv.constData(), 16 * sizeof(float));
    d[16] = eye.x();
    d[17] = eye.y();
    d[18] = eye.z();
    const qint32 s[4] = { size.width(), size.height(), 0, 0 };
    std::memcpy(d + 20, s, sizeof(s));
    rub->updateDynamicBuffer(m_ubuf.get(), 0, sizeof(d), d);
}

void TraceAlbedo::render(QRhiCommandBuffer *cb, const QString &file)
{
    if (!m_rhi || m_size.isEmpty() || !m_pipe)
        return;
    rebuildBindings();
    cb->beginComputePass();
    cb->setComputePipeline(m_pipe.get());
    cb->setShaderResources(m_srb.get());
    cb->dispatch((m_size.width() + 7) / 8, (m_size.height() + 7) / 8, 1);
    cb->endComputePass();

    // The image as the compute shader wrote it: row 0 is the top, on every backend.
    auto *result = new QRhiReadbackResult;
    result->completed = [result, file] {
        const QSize size = result->pixelSize;
        const qfloat16 *px = reinterpret_cast<const qfloat16 *>(result->data.constData());
        if (file.endsWith(QLatin1String(".pfm"), Qt::CaseInsensitive)) {
            QFile f(file);
            if (f.open(QIODevice::WriteOnly)) {
                f.write(QStringLiteral("PF\n%1 %2\n-1.0\n").arg(size.width()).arg(size.height()).toLatin1());
                for (int row = size.height() - 1; row >= 0; --row) // PFM rows go from the bottom
                    for (int x = 0; x < size.width(); ++x) {
                        const qfloat16 *p = px + (size_t(row) * size.width() + x) * 4;
                        const float rgb[3] = { float(p[0]), float(p[1]), float(p[2]) };
                        f.write(reinterpret_cast<const char *>(rgb), sizeof(rgb));
                    }
            }
        } else {
            QImage image(size, QImage::Format_RGB32);
            for (int y = 0; y < size.height(); ++y)
                for (int x = 0; x < size.width(); ++x) {
                    const qfloat16 *p = px + (size_t(y) * size.width() + x) * 4;
                    image.setPixel(x, y, qRgb(toSrgb8(float(p[0])), toSrgb8(float(p[1])), toSrgb8(float(p[2]))));
                }
            image.save(file);
        }
        delete result;
    };
    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    rub->readBackTexture({ m_image.get() }, result);
    cb->resourceUpdate(rub);
}
