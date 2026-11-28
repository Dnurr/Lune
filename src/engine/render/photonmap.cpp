#include "photonmap.h"
#include "rayscene.h"
#include "shadernames.h"

#include <QFile>
#include <rhi/qrhi.h>

#include <cmath>
#include <cstring>

namespace
{
constexpr quint32 kUbufSize = 3 * 16;
constexpr quint32 kHeaderSize = 16;
constexpr quint32 kPhotonWords = 12; // Photon: position, power, direction

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("PhotonMap: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}
} // namespace

PhotonMap::PhotonMap() = default;
PhotonMap::~PhotonMap() = default;

void PhotonMap::initialize(QRhi *rhi, const RayScene *rays)
{
    m_rhi = rhi;
    m_rays = rays;
    const quint32 align = quint32(qMax(1, m_rhi->ubufAlignment()));
    m_blockStride = (kUbufSize + align - 1) / align * align;
    m_ubuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, m_blockStride * MaxBlocks));
    m_ubuf->create();
    m_capacity = 0;
    ensureCapacity(1024); // valid (small) buffers to bind while off
    m_on = false;
    m_lastSample = -1;
    m_bindingsDirty = true;
}

void PhotonMap::release()
{
    m_clearPipe.reset();
    m_tracePipe.reset();
    m_gridPipe.reset();
    m_clearSrb.reset();
    m_traceSrb.reset();
    m_gridSrb.reset();
    m_ubuf.reset();
    m_data.reset();
    m_lights = nullptr;
    m_spectralCie = m_spectralTable = nullptr;
    m_spectralSampler = nullptr;
    m_rays = nullptr;
    m_rhi = nullptr;
    m_capacity = 0;
    m_on = false;
}

void PhotonMap::setInputs(QRhiBuffer *lights, QRhiTexture *spectralCie, QRhiTexture *spectralTable,
                          QRhiSampler *spectralSampler)
{
    if (lights == m_lights && spectralCie == m_spectralCie && spectralTable == m_spectralTable
        && spectralSampler == m_spectralSampler)
        return;
    m_lights = lights;
    m_spectralCie = spectralCie;
    m_spectralTable = spectralTable;
    m_spectralSampler = spectralSampler;
    m_bindingsDirty = true;
}

void PhotonMap::ensureCapacity(int photons)
{
    if (photons <= m_capacity)
        return;
    m_capacity = photons;
    // The header, then words: a cell each, a chain link per photon, kPhotonWords per photon.
    const quint64 words = (quint64(1) << CellBits) + quint64(m_capacity) * (1 + kPhotonWords);
    m_data.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, quint32(kHeaderSize + 4 * words)));
    m_data->create();
    ++m_generation;
    m_bindingsDirty = true;
}

quint32 PhotonMap::blockSize()
{
    return kUbufSize;
}

bool PhotonMap::prepare(QRhiResourceUpdateBatch *rub, const Settings &s, int sampleIndex, int block)
{
    block = qBound(0, block, MaxBlocks - 1);
    m_on = false;
    if (!m_rhi)
        return false;
    const bool wanted = s.photons > 0 && s.targetRadius > 0.0f && m_lights && m_spectralCie && m_spectralTable
                        && m_spectralSampler && m_rays;
    if (wanted) {
        m_emitted = qMin(s.photons, MaxPhotons);
        ensureCapacity(m_emitted);
        // The radius: the first sample's, then shrinking (progressive photon mapping: sample s's
        // radius squared is sample s-1's times (s + alpha) / (s + 1)). Kept from the previous
        // sample when they follow each other; else worked out again.
        const float first = s.radius > 0.0f ? s.radius : 0.02f * s.targetRadius;
        if (sampleIndex == 0 || first != m_firstRadius || sampleIndex != m_lastSample + 1) {
            m_firstRadius = first;
            m_radius2 = first * first;
            for (int i = 1; i <= sampleIndex; ++i)
                m_radius2 *= (float(i) + Alpha) / (float(i) + 1.0f);
        } else {
            m_radius2 *= (float(sampleIndex) + Alpha) / (float(sampleIndex) + 1.0f);
        }
        m_lastSample = sampleIndex;
        m_radius = std::sqrt(m_radius2);
        m_on = rebuildBindings();
    }
    float d[kUbufSize / 4] = {};
    d[0] = m_radius;                 // photonGrid.x: the cell size
    d[1] = m_radius;                 // .y: the gather radius
    d[2] = float(m_emitted);         // .z
    d[3] = m_on ? 1.0f : 0.0f;       // .w
    const quint32 counts[4] = { quint32(m_capacity), quint32(1) << CellBits, quint32(qMax(0, sampleIndex)),
                                quint32(m_on ? m_emitted : 0) };
    std::memcpy(d + 4, counts, sizeof(counts));
    d[8] = s.target.x();
    d[9] = s.target.y();
    d[10] = s.target.z();
    d[11] = s.targetRadius;
    rub->updateDynamicBuffer(m_ubuf.get(), blockOffset(block), sizeof(d), d);
    return m_on;
}

bool PhotonMap::rebuildBindings()
{
    if (!m_bindingsDirty && m_rays->generation() == m_raysGeneration)
        return m_clearPipe && m_tracePipe && m_gridPipe;
    m_raysGeneration = m_rays->generation();
    m_bindingsDirty = false;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    auto make = [&](std::unique_ptr<QRhiShaderResourceBindings> &srb, std::unique_ptr<QRhiComputePipeline> &pipe,
                    const char *shader, std::initializer_list<B> bindings) {
        srb.reset(m_rhi->newShaderResourceBindings());
        srb->setBindings(bindings);
        srb->create();
        pipe.reset(m_rhi->newComputePipeline());
        pipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QString::fromLatin1(shader)) });
        pipe->setShaderResourceBindings(srb.get());
        if (!pipe->create()) {
            qWarning("PhotonMap: the %s pipeline couldn't be created.", shader);
            pipe.reset();
        }
    };
    make(m_clearSrb, m_clearPipe, "photon_clear.comp",
         { B::uniformBufferWithDynamicOffset(13, cs, m_ubuf.get(), kUbufSize), B::bufferLoadStore(14, cs, m_data.get()) });
    make(m_traceSrb, m_tracePipe, "photon_trace.comp",
         { B::uniformBuffer(2, cs, m_lights), B::bufferLoad(8, cs, m_rays->nodes()),
           B::bufferLoad(9, cs, m_rays->vertices()), B::bufferLoad(10, cs, m_rays->triangles()),
           B::bufferLoad(11, cs, m_rays->instances()), B::uniformBufferWithDynamicOffset(13, cs, m_ubuf.get(), kUbufSize),
           B::bufferLoadStore(14, cs, m_data.get()), B::texture(25, cs, m_spectralCie),
           B::texture(26, cs, m_spectralTable), B::sampler(27, cs, m_spectralSampler) });
    make(m_gridSrb, m_gridPipe, "photon_grid.comp",
         { B::uniformBufferWithDynamicOffset(13, cs, m_ubuf.get(), kUbufSize), B::bufferLoadStore(14, cs, m_data.get()) });
    return m_clearPipe && m_tracePipe && m_gridPipe;
}

void PhotonMap::build(QRhiCommandBuffer *cb, int block)
{
    clear(cb, block);
    trace(cb, block);
    grid(cb, block);
}

void PhotonMap::pass(QRhiCommandBuffer *cb, QRhiComputePipeline *pipe, QRhiShaderResourceBindings *srb, int groups,
                     int block)
{
    const QRhiCommandBuffer::DynamicOffset offset { 13, blockOffset(qBound(0, block, MaxBlocks - 1)) };
    cb->beginComputePass();
    cb->setComputePipeline(pipe);
    cb->setShaderResources(srb, 1, &offset);
    cb->dispatch(groups, 1, 1);
    cb->endComputePass();
}

void PhotonMap::clear(QRhiCommandBuffer *cb, int block)
{
    if (m_on)
        pass(cb, m_clearPipe.get(), m_clearSrb.get(), ((1 << CellBits) + 255) / 256, block);
}

void PhotonMap::trace(QRhiCommandBuffer *cb, int block)
{
    if (m_on)
        pass(cb, m_tracePipe.get(), m_traceSrb.get(), (m_emitted + 63) / 64, block);
}

void PhotonMap::grid(QRhiCommandBuffer *cb, int block)
{
    // Every stored photon (at most the capacity; the shader stops at the count).
    if (m_on)
        pass(cb, m_gridPipe.get(), m_gridSrb.get(), (m_capacity + 255) / 256, block);
}
