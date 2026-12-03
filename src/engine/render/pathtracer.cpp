#include "pathtracer.h"
#include "rayscene.h"
#include "rtpathtracer.h"
#include "shadernames.h"

#include "denoiser.h"

#include <QFile>
#include <rhi/qrhi.h>

#include <chrono>
#include <cstring>
#include <future>
#include <vector>

namespace
{
constexpr quint32 kTraceUbufSize = 112; // path_trace.comp's binding 0: one sample's
// trace_volumes.glsl's TraceVolumesBuf: volumeInfo, then per volume 2 mat4 and 9 vec4.
constexpr quint32 kVolumeRecordSize = 2 * 64 + 9 * 16;
// MaxBuf of trace_volume_columns/max/bricks.comp: ivec4 grid, ivec4 bricks.
constexpr quint32 kMaxUbufSize = 32;

// A volume's majorant grid cells along an axis of `voxels`.
int brickCount(int voxels)
{
    return (voxels + PathTracer::BrickSize - 1) / PathTracer::BrickSize;
}
constexpr quint32 kVolumeUbufSize = 16 + PathTracer::MaxVolumes * kVolumeRecordSize;

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("PathTracer: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}
} // namespace

// One progressive denoise: the readbacks (filled by QRhi a frame or two later), then the
// denoise on a thread of its own. Shared with the readbacks' callbacks.
struct PathTracer::DenoiseJob
{
    quint64 start = 0; // PathTracer::m_startCount when it was made: stale once that changes
    QRhiReadbackResult results[3]; // accumulation, albedo guide, normal guide
    int completed = 0;
    std::future<std::vector<float>> denoised; // averages, alpha 1; empty if it failed
    QString error; // why it failed (written by the denoise's thread, read once `denoised` is ready)
    bool launched = false;
};

PathTracer::PathTracer() = default;
PathTracer::~PathTracer()
{
    m_job.reset(); // waits for a denoise under way
}

void PathTracer::initialize(QRhi *rhi, const RayScene *rays)
{
    m_rhi = rhi;
    m_rays = rays;
    m_size = QSize(1, 1);
    m_samples = 0;
    m_active = false;
    const quint32 align = quint32(qMax(1, m_rhi->ubufAlignment()));
    m_ubufStride = (kTraceUbufSize + align - 1) / align * align;
    m_ubuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, m_ubufStride * MaxSamplesPerFrame));
    m_ubuf->create();
    m_resolveUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 16));
    m_resolveUbuf->create();
    // Written by the compute shader, read by the resolve (texelFetch, no filtering).
    m_accumulation.reset(m_rhi->newTexture(QRhiTexture::RGBA32F, m_size, 1, QRhiTexture::UsedWithLoadStore));
    m_accumulation->setName("Traced render accumulation");
    m_accumulation->create();
    for (auto [texture, name] : { std::pair { &m_albedoGuide, "Traced render albedo guide" },
                                  std::pair { &m_normalGuide, "Traced render normal guide" } }) {
        texture->reset(m_rhi->newTexture(QRhiTexture::RGBA32F, m_size, 1, QRhiTexture::UsedWithLoadStore));
        (*texture)->setName(name);
        (*texture)->create();
    }
    m_denoised.reset(m_rhi->newTexture(QRhiTexture::RGBA32F, m_size));
    m_denoised->setName("Traced render, denoised");
    m_denoised->create();
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();
    m_traceSrb.reset(m_rhi->newShaderResourceBindings());
    using B = QRhiShaderResourceBinding;
    m_resolveSrb.reset(m_rhi->newShaderResourceBindings());
    m_resolveSrb->setBindings({ B::uniformBuffer(0, B::FragmentStage, m_resolveUbuf.get()),
                                B::sampledTexture(1, B::FragmentStage, m_accumulation.get(), m_nearest.get()) });
    m_resolveSrb->create();
    m_denoisedSrb.reset(m_rhi->newShaderResourceBindings());
    m_denoisedSrb->setBindings({ B::uniformBuffer(0, B::FragmentStage, m_resolveUbuf.get()),
                                 B::sampledTexture(1, B::FragmentStage, m_denoised.get(), m_nearest.get()) });
    m_denoisedSrb->create();
    m_job.reset();
    m_showDenoised = false;
    m_denoisedAt = 0;
    m_generation = ~quint64(0);
    m_bindingsDirty = true;
    // On a device with ray queries, the RT cores trace (the same shader, built for them).
    m_rt = std::make_unique<RtPathTracer>();
    if (!m_rt->initialize(m_rhi))
        m_rt.reset();
    m_photonMap.initialize(m_rhi, m_rays);
    m_photonGeneration = ~quint64(0);

    // The Fluid Volumes: none until setVolumes().
    m_volumes.clear();
    m_volumeKey = 0;
    m_maximaDirty = false;
    m_volumeUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kVolumeUbufSize));
    m_volumeUbuf->create();
    m_maxStride = quint32(m_rhi->ubufAligned(kMaxUbufSize));
    m_maxUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, m_maxStride * MaxVolumes));
    m_maxUbuf->create();
    m_volumeStandIn.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, 1, 1, 1, 1, QRhiTexture::ThreeDimensional));
    m_volumeStandIn->setName("Traced render volume stand-in");
    m_volumeStandIn->create();
    m_volumeMaxima.reset(m_rhi->newTexture(QRhiTexture::R32F, QSize(MaxVolumes, 1), 1, QRhiTexture::UsedWithLoadStore));
    m_volumeMaxima->setName("Traced render volume maxima");
    m_volumeMaxima->create();
    m_volumeBricks.reset(m_rhi->newTexture(QRhiTexture::R32F, QSize(MaxBrickAxis * MaxBrickAxis, MaxBrickAxis * MaxVolumes), 1,
                                           QRhiTexture::UsedWithLoadStore));
    m_volumeBricks->setName("Traced render volume majorant grids");
    m_volumeBricks->create();
    m_volumeUploads = false;
    m_linear.reset(m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                     QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_linear->create();
    for (int i = 0; i < MaxVolumes; ++i) {
        m_columns[i].reset();
        m_columnSrbs[i].reset();
        m_maxSrbs[i].reset();
        m_brickSrbs[i].reset();
        m_columnSrbFields[i] = nullptr;
    }
    m_columnPipe.reset();
    m_maxPipe.reset();
    m_brickPipe.reset();
}

void PathTracer::createPipelines(QRhiRenderPassDescriptor *sceneRp)
{
    m_resolvePipe.reset();
    if (!m_rhi || !sceneRp)
        return;
    m_resolvePipe.reset(m_rhi->newGraphicsPipeline());
    m_resolvePipe->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("fullscreen.vert")) },
                                     { QRhiShaderStage::Fragment, loadShader(QStringLiteral("trace_resolve.frag")) } });
    m_resolvePipe->setShaderResourceBindings(m_resolveSrb.get());
    m_resolvePipe->setRenderPassDescriptor(sceneRp);
    if (!m_resolvePipe->create())
        qWarning("PathTracer: the resolve pipeline (trace_resolve.frag) couldn't be created.");
}

void PathTracer::release()
{
    m_rt.reset(); // waits for the device, before the QRhi resources it used go
    m_photonMap.release();
    m_job.reset();
    m_columnPipe.reset();
    m_maxPipe.reset();
    m_brickPipe.reset();
    for (int i = 0; i < MaxVolumes; ++i) {
        m_columnSrbs[i].reset();
        m_maxSrbs[i].reset();
        m_brickSrbs[i].reset();
        m_columns[i].reset();
        m_columnSrbFields[i] = nullptr;
    }
    m_volumes.clear();
    m_volumeUbuf.reset();
    m_maxUbuf.reset();
    m_volumeStandIn.reset();
    m_volumeMaxima.reset();
    m_volumeBricks.reset();
    m_linear.reset();
    m_denoisedSrb.reset();
    m_denoised.reset();
    m_showDenoised = false;
    m_tracePipe.reset();
    m_resolvePipe.reset();
    m_traceSrb.reset();
    m_resolveSrb.reset();
    m_nearest.reset();
    m_accumulation.reset();
    m_albedoGuide.reset();
    m_normalGuide.reset();
    m_resolveUbuf.reset();
    m_ubuf.reset();
    m_inputs = {};
    m_rays = nullptr;
    m_rhi = nullptr;
}

void PathTracer::setInputs(const Inputs &inputs)
{
    m_photonMap.setInputs(inputs.lights, inputs.spectralCie, inputs.spectralTable, inputs.spectralSampler);
    if (inputs == m_inputs)
        return;
    m_inputs = inputs;
    m_bindingsDirty = true;
}

void PathTracer::rebuildBindings()
{
    // The ray scene's buffers are made again when it uploads new trees (generation()).
    const quint64 generation = m_rays->generation();
    if (!m_bindingsDirty && generation == m_generation && m_photonMap.generation() == m_photonGeneration)
        return;
    const Inputs &in = m_inputs;
    if (!in.lights || !in.environment || !in.environmentMap || !in.cubeSampler || !in.environmentDistribution
        || !in.spectralCie || !in.spectralTable || !in.spectralSampler)
        return; // not traced until the Renderer gives them
    auto volumeFields = [this](int i) {
        return i < int(m_volumes.size()) && m_volumes[size_t(i)].fields ? m_volumes[size_t(i)].fields : m_volumeStandIn.get();
    };
    auto volumeRest = [this](int i, int k) {
        return i < int(m_volumes.size()) && m_volumes[size_t(i)].rest[k] ? m_volumes[size_t(i)].rest[k] : m_volumeStandIn.get();
    };
    m_generation = generation;
    m_photonGeneration = m_photonMap.generation();
    m_bindingsDirty = false;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    m_traceSrb->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_ubuf.get(), kTraceUbufSize),
                              B::imageLoadStore(1, cs, m_accumulation.get(), 0),
                              B::imageLoadStore(5, cs, m_albedoGuide.get(), 0),
                              B::imageLoadStore(6, cs, m_normalGuide.get(), 0),
                              B::uniformBuffer(2, cs, in.lights),
                              B::uniformBuffer(3, cs, in.environment),
                              B::sampledTexture(4, cs, in.environmentMap, in.cubeSampler),
                              B::bufferLoad(8, cs, m_rays->nodes()),
                              B::bufferLoad(9, cs, m_rays->vertices()),
                              B::bufferLoad(10, cs, m_rays->triangles()),
                              B::bufferLoad(11, cs, m_rays->instances()),
                              B::uniformBufferWithDynamicOffset(13, cs, m_photonMap.uniforms(), PhotonMap::blockSize()),
                              B::bufferLoad(14, cs, m_photonMap.data()),
                              B::uniformBuffer(15, cs, m_volumeUbuf.get()),
                              B::sampledTexture(16, cs, volumeFields(0), m_linear.get()),
                              B::sampledTexture(17, cs, volumeFields(1), m_linear.get()),
                              B::sampledTexture(18, cs, volumeFields(2), m_linear.get()),
                              B::sampledTexture(19, cs, volumeFields(3), m_linear.get()),
                              B::sampledTexture(20, cs, m_volumeMaxima.get(), m_nearest.get()),
                              B::sampledTexture(21, cs, m_volumeBricks.get(), m_nearest.get()),
                              B::texture(22, cs, in.environmentDistribution),
                              B::texture(25, cs, in.spectralCie),
                              B::texture(26, cs, in.spectralTable),
                              B::sampler(27, cs, in.spectralSampler),
                              B::texture(28, cs, volumeRest(0, 0)),
                              B::texture(29, cs, volumeRest(0, 1)),
                              B::texture(30, cs, volumeRest(1, 0)),
                              B::texture(31, cs, volumeRest(1, 1)),
                              B::texture(32, cs, volumeRest(2, 0)),
                              B::texture(33, cs, volumeRest(2, 1)),
                              B::texture(34, cs, volumeRest(3, 0)),
                              B::texture(35, cs, volumeRest(3, 1)),
                              B::sampler(36, cs, m_linear.get()) });
    m_traceSrb->create();
    if (!m_tracePipe) {
        m_tracePipe.reset(m_rhi->newComputePipeline());
        m_tracePipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("path_trace.comp")) });
        m_tracePipe->setShaderResourceBindings(m_traceSrb.get());
        if (!m_tracePipe->create()) {
            qWarning("PathTracer: the trace pipeline (path_trace.comp) couldn't be created.");
            m_tracePipe.reset();
        }
    }
}

void PathTracer::prepare(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &viewProj, const QVector3D &eye, const QSize &size,
                         quint64 sceneHash, int targetSamples, float clamp, float filterGlossy,
                         const PhotonMap::Settings &photons)
{
    m_active = true;
    m_samplesThisFrame = 0;
    if (!m_rhi || size.isEmpty())
        return;
    if (size != m_size) {
        m_size = size;
        for (QRhiTexture *t : { m_accumulation.get(), m_albedoGuide.get(), m_normalGuide.get(), m_denoised.get() }) {
            t->setPixelSize(size);
            t->create(); // in place: the resolve's binding sets follow
        }
        m_bindingsDirty = true;
        startOver();
    }
    if (viewProj != m_viewProj || sceneHash != m_sceneHash || clamp != m_clamp || filterGlossy != m_filterGlossy
        || !(photons == m_photonSettings)) {
        m_viewProj = viewProj;
        m_eye = eye;
        m_sceneHash = sceneHash;
        m_clamp = clamp;
        m_filterGlossy = filterGlossy;
        m_photonSettings = photons;
        startOver();
    }
    m_target = qMax(1, targetSamples);
    const qint32 r[4] = { m_rhi->isYUpInFramebuffer() ? 1 : 0, 0, 0, 0 };
    rub->updateDynamicBuffer(m_resolveUbuf.get(), 0, sizeof(r), r);
    writeSampleBlocks(rub);
}

void PathTracer::writeSampleBlocks(QRhiResourceUpdateBatch *rub)
{
    m_samplesThisFrame = 0;
    if (m_samples >= m_target || m_hold)
        return;
    // This frame's samples, each in its block: its index, and its photon map (the uniforms now,
    // the passes in render()).
    m_samplesThisFrame = qMin(m_samplesPerFrame, m_target - m_samples);
    float d[28] = {};
    const QMatrix4x4 inv = m_viewProj.inverted();
    std::memcpy(d, inv.constData(), 16 * sizeof(float));
    d[16] = m_eye.x();
    d[17] = m_eye.y();
    d[18] = m_eye.z();
    d[24] = qMax(0.0f, m_clamp);        // options.x
    d[25] = qMax(0.0f, m_filterGlossy); // options.y
    static_assert(sizeof(d) <= kTraceUbufSize, "path_trace.comp's block");
    for (int i = 0; i < m_samplesThisFrame; ++i) {
        const int index = m_sampleOffset + m_samples + i;
        const qint32 f[4] = { index, m_size.width(), m_size.height(), MaxBounces };
        std::memcpy(d + 20, f, sizeof(f));
        rub->updateDynamicBuffer(m_ubuf.get(), quint32(i) * m_ubufStride, sizeof(d), d);
        m_photonMap.prepare(rub, m_photonSettings, index, i);
    }
    // path_trace.comp starts the sums over at index 0 only: from an offset, they start at zero here.
    if (m_samples == 0 && m_sampleOffset > 0) {
        const QByteArray zeros(qsizetype(m_size.width()) * m_size.height() * 4 * qsizetype(sizeof(float)), char(0));
        for (QRhiTexture *t : { m_accumulation.get(), m_albedoGuide.get(), m_normalGuide.get() })
            rub->uploadTexture(t, QRhiTextureUploadDescription(
                                      QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(zeros))));
    }
}

void PathTracer::setSampleOffset(int offset)
{
    offset = qMax(0, offset);
    if (offset == m_sampleOffset)
        return;
    m_sampleOffset = offset;
    startOver();
}

void PathTracer::setVolumes(QRhiResourceUpdateBatch *rub, const std::vector<Volume> &volumes, bool pending)
{
    if (!m_rhi)
        return;
    if (!m_volumeUploads) {
        rub->uploadTexture(m_volumeStandIn.get(), QRhiTextureUploadDescription(QRhiTextureUploadEntry(
                                                      0, 0, QRhiTextureSubresourceUploadDescription(QByteArray(8, '\0')))));
        rub->uploadTexture(m_volumeMaxima.get(), QRhiTextureUploadDescription(QRhiTextureUploadEntry(
                                                     0, 0, QRhiTextureSubresourceUploadDescription(QByteArray(MaxVolumes * 4, '\0')))));
        m_volumeUploads = true;
    }
    const std::vector<Volume> used(volumes.begin(), volumes.begin() + qMin<qsizetype>(qsizetype(volumes.size()), MaxVolumes));
    // The block: everything the shader reads of them.
    float data[kVolumeUbufSize / 4] = {};
    reinterpret_cast<qint32 *>(data)[0] = qint32(used.size());
    for (size_t i = 0; i < used.size(); ++i) {
        const Volume &v = used[i];
        float *x = data + 4 + i * (kVolumeRecordSize / 4);
        std::memcpy(x, v.model.inverted().constData(), 64);
        std::memcpy(x + 16, v.model.constData(), 64);
        x[32] = float(v.nx); x[33] = float(v.ny); x[34] = float(v.nz); x[35] = v.voxelSize;
        x[36] = v.density; x[37] = v.emission; x[38] = v.anisotropy;
        x[40] = v.color.x(); x[41] = v.color.y(); x[42] = v.color.z();
        x[44] = v.extinction.x(); x[45] = v.extinction.y(); x[46] = v.extinction.z();
        x[48] = v.emissionColor.x(); x[49] = v.emissionColor.y(); x[50] = v.emissionColor.z();
        x[52] = float(brickCount(v.nx)); x[53] = float(brickCount(v.ny)); x[54] = float(brickCount(v.nz));
        x[55] = float(int(i) * MaxBrickAxis); // the volume's first row of the bricks atlas
        const bool detail = v.rest[0] && v.rest[1] && v.detail != 0.0f;
        x[56] = detail ? v.detail : 0.0f;
        x[57] = v.restWeight;
        x[58] = detail ? 1.0f : 0.0f;
        x[59] = 1.0f + (detail ? std::abs(v.detail) : 0.0f); // the most the detail multiplies the smoke by
        x[60] = v.detailFrequency.x(); x[61] = v.detailFrequency.y(); x[62] = v.detailFrequency.z();
        x[64] = v.fire.x(); x[65] = v.fire.y(); x[66] = v.fire.z(); x[67] = v.fire.w();
    }
    rub->updateDynamicBuffer(m_volumeUbuf.get(), 0, kVolumeUbufSize, data);
    // What starts the image over: the block, and each volume's fields.
    quint64 key = qHashBits(data, sizeof(data));
    for (const Volume &v : used)
        key = qHashMulti(key, quintptr(v.fields), quintptr(v.rest[0]), quintptr(v.rest[1]), v.revision, v.step);
    bool texturesChanged = used.size() != m_volumes.size();
    for (size_t i = 0; !texturesChanged && i < used.size(); ++i)
        texturesChanged = used[i].fields != m_volumes[i].fields || used[i].rest[0] != m_volumes[i].rest[0]
            || used[i].rest[1] != m_volumes[i].rest[1];
    m_volumes = used;
    if (texturesChanged)
        m_bindingsDirty = true;
    if (key != m_volumeKey) {
        m_volumeKey = key;
        m_maximaDirty = !m_volumes.empty();
        startOver();
        writeSampleBlocks(rub); // the blocks prepare() wrote counted from the old samples
    }
    if (pending)
        m_samplesThisFrame = 0; // the volumes aren't at this time yet: no samples of them
}

void PathTracer::volumeMaxima(QRhiCommandBuffer *cb)
{
    if (!m_maximaDirty)
        return;
    m_maximaDirty = false;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    auto makePipe = [this](std::unique_ptr<QRhiComputePipeline> &pipe, const char *name,
                           std::initializer_list<QRhiShaderResourceBinding> layoutBindings) {
        if (pipe)
            return;
        std::unique_ptr<QRhiShaderResourceBindings> layout(m_rhi->newShaderResourceBindings());
        layout->setBindings(layoutBindings);
        layout->create();
        pipe.reset(m_rhi->newComputePipeline());
        pipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QLatin1String(name)) });
        pipe->setShaderResourceBindings(layout.get());
        if (!pipe->create()) {
            qWarning("PathTracer: the volume maxima pipeline (%s) couldn't be created.", name);
            pipe.reset();
        }
    };
    // Layouts: any textures of the right kinds.
    makePipe(m_columnPipe, "trace_volume_columns.comp",
             { B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
               B::sampledTexture(1, cs, m_volumeStandIn.get(), m_nearest.get()), B::imageStore(2, cs, m_volumeMaxima.get(), 0) });
    makePipe(m_brickPipe, "trace_volume_bricks.comp",
             { B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
               B::sampledTexture(1, cs, m_volumeStandIn.get(), m_nearest.get()), B::imageStore(2, cs, m_volumeBricks.get(), 0) });
    makePipe(m_maxPipe, "trace_volume_max.comp",
             { B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
               B::sampledTexture(1, cs, m_volumeMaxima.get(), m_nearest.get()), B::imageLoadStore(2, cs, m_volumeMaxima.get(), 0) });
    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    for (size_t i = 0; i < m_volumes.size(); ++i) {
        const Volume &v = m_volumes[i];
        const qint32 grid[8] = { v.nx, v.ny, v.nz, qint32(i),
                                 brickCount(v.nx), brickCount(v.ny), brickCount(v.nz), qint32(i) * MaxBrickAxis };
        rub->updateDynamicBuffer(m_maxUbuf.get(), quint32(i) * m_maxStride, sizeof(grid), grid);
    }
    if (!m_columnPipe || !m_maxPipe || !m_brickPipe) {
        cb->resourceUpdate(rub); // the maxima stay 0: no smoke for delta tracking
        return;
    }
    for (size_t i = 0; i < m_volumes.size(); ++i) {
        const Volume &v = m_volumes[i];
        if (!v.fields)
            continue;
        // The volume's column image (its grid's x by y), and the binding sets that use it.
        std::unique_ptr<QRhiTexture> &columns = m_columns[i];
        if (!columns || columns->pixelSize() != QSize(v.nx, v.ny)) {
            if (!columns) {
                columns.reset(m_rhi->newTexture(QRhiTexture::R32F, QSize(v.nx, v.ny), 1, QRhiTexture::UsedWithLoadStore));
                columns->setName("Traced render volume columns");
            } else {
                columns->setPixelSize(QSize(v.nx, v.ny));
            }
            if (!columns->create()) {
                columns.reset();
                continue;
            }
            m_columnSrbFields[i] = nullptr; // made again below
            m_maxSrbs[i].reset();
        }
        if (!m_columnSrbs[i] || m_columnSrbFields[i] != v.fields) {
            if (!m_columnSrbs[i])
                m_columnSrbs[i].reset(m_rhi->newShaderResourceBindings());
            m_columnSrbs[i]->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
                                           B::sampledTexture(1, cs, v.fields, m_nearest.get()),
                                           B::imageStore(2, cs, columns.get(), 0) });
            m_columnSrbs[i]->create();
            if (!m_brickSrbs[i])
                m_brickSrbs[i].reset(m_rhi->newShaderResourceBindings());
            m_brickSrbs[i]->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
                                          B::sampledTexture(1, cs, v.fields, m_nearest.get()),
                                          B::imageStore(2, cs, m_volumeBricks.get(), 0) });
            m_brickSrbs[i]->create();
            m_columnSrbFields[i] = v.fields;
        }
        if (!m_maxSrbs[i]) {
            m_maxSrbs[i].reset(m_rhi->newShaderResourceBindings());
            m_maxSrbs[i]->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_maxUbuf.get(), kMaxUbufSize),
                                        B::sampledTexture(1, cs, columns.get(), m_nearest.get()),
                                        B::imageLoadStore(2, cs, m_volumeMaxima.get(), 0) });
            m_maxSrbs[i]->create();
        }
        // A pass each: each reads what the one before wrote (Direct3D 11 unbinds only between passes).
        const QRhiCommandBuffer::DynamicOffset offset(0, quint32(i) * m_maxStride);
        cb->beginComputePass(rub);
        rub = nullptr;
        cb->setComputePipeline(m_columnPipe.get());
        cb->setShaderResources(m_columnSrbs[i].get(), 1, &offset);
        cb->dispatch((v.nx + 7) / 8, (v.ny + 7) / 8, 1);
        cb->endComputePass();
        cb->beginComputePass();
        cb->setComputePipeline(m_maxPipe.get());
        cb->setShaderResources(m_maxSrbs[i].get(), 1, &offset);
        cb->dispatch(1, 1, 1);
        cb->endComputePass();
        // The majorant grid.
        cb->beginComputePass();
        cb->setComputePipeline(m_brickPipe.get());
        cb->setShaderResources(m_brickSrbs[i].get(), 1, &offset);
        cb->dispatch((brickCount(v.nx) + 3) / 4, (brickCount(v.ny) + 3) / 4, (brickCount(v.nz) + 3) / 4);
        cb->endComputePass();
    }
    if (rub)
        cb->resourceUpdate(rub);
}

void PathTracer::startOver()
{
    m_samples = 0;
    ++m_startCount; // a denoise under way is now stale
    m_showDenoised = false;
    m_denoisedAt = 0;
}

int PathTracer::nextDenoiseAt() const
{
    // 16, 64, 256, ... and the target itself.
    const int next = m_denoisedAt <= 0 ? 16 : m_denoisedAt * 4;
    return qMin(next, m_target);
}

bool PathTracer::busy() const
{
    if (accumulating())
        return true;
    if (!m_active || !m_progressiveDenoise || m_denoiseFailed)
        return false;
    return m_job || (m_samples > 0 && m_denoisedAt < m_samples);
}

void PathTracer::denoiseStep(QRhiCommandBuffer *cb)
{
    if (m_job) {
        DenoiseJob &job = *m_job;
        if (!job.launched && job.completed == 3) {
            // The sums into averages and the denoise, away from the frames.
            std::shared_ptr<DenoiseJob> keep = m_job;
            job.launched = true;
            job.denoised = std::async(std::launch::async, [keep] {
                const QSize size = keep->results[0].pixelSize;
                const size_t floats = size_t(size.width()) * size_t(size.height()) * 4;
                std::vector<float> image[3];
                for (int i = 0; i < 3; ++i) {
                    const QRhiReadbackResult &r = keep->results[i];
                    if (r.pixelSize != size || size_t(r.data.size()) < floats * sizeof(float))
                        return std::vector<float>();
                    const float *src = reinterpret_cast<const float *>(r.data.constData());
                    image[i].assign(src, src + floats);
                    for (size_t p = 0; p < floats; p += 4) {
                        const float n = image[i][p + 3];
                        const float inv = n > 0.0f ? 1.0f / n : 0.0f;
                        for (int c = 0; c < 3; ++c)
                            image[i][p + c] *= inv;
                        image[i][p + 3] = 1.0f;
                    }
                }
                if (!Denoiser::denoise(image[0].data(), image[1].data(), image[2].data(), size.width(), size.height(),
                                       &keep->error)) {
                    qWarning("Traced viewport: not denoised (%s)", qPrintable(keep->error));
                    if (keep->error.isEmpty())
                        keep->error = QStringLiteral("Open Image Denoise failed.");
                    return std::vector<float>();
                }
                return std::move(image[0]);
            });
        }
        if (job.launched && job.denoised.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const std::vector<float> image = job.denoised.get();
            const bool current = job.start == m_startCount && job.results[0].pixelSize == m_size;
            if (image.empty()) {
                m_denoiseFailed = true;
                m_denoiseError = job.error.isEmpty() ? QStringLiteral("The image couldn't be read back.") : job.error;
            } else if (current) {
                QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
                const QByteArray bytes(reinterpret_cast<const char *>(image.data()), qsizetype(image.size() * sizeof(float)));
                rub->uploadTexture(m_denoised.get(), QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(bytes)));
                cb->resourceUpdate(rub);
                m_showDenoised = true;
            }
            m_job.reset();
        }
        return;
    }
    if (m_denoiseFailed || m_samples <= 0 || m_samples < nextDenoiseAt())
        return;
    // Read back this frame's accumulation and guides (QRhi fills them when the frame is done).
    m_job = std::make_shared<DenoiseJob>();
    m_job->start = m_startCount;
    m_denoisedAt = m_samples;
    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    QRhiTexture *textures[3] = { m_accumulation.get(), m_albedoGuide.get(), m_normalGuide.get() };
    std::weak_ptr<DenoiseJob> weak = m_job;
    for (int i = 0; i < 3; ++i) {
        m_job->results[i].completed = [weak] {
            if (const std::shared_ptr<DenoiseJob> job = weak.lock())
                ++job->completed;
        };
        rub->readBackTexture({ textures[i] }, &m_job->results[i]);
    }
    cb->resourceUpdate(rub);
}

void PathTracer::render(QRhiCommandBuffer *cb)
{
    if (!m_rhi)
        return;
    if (m_samplesThisFrame > 0) {
        volumeMaxima(cb); // when the volumes changed: their largest smoke, before the paths read it
        traceSamples(cb);
    }
    if (m_progressiveDenoise)
        denoiseStep(cb);
}

void PathTracer::traceSamples(QRhiCommandBuffer *cb)
{
    if (m_rt) {
        const Inputs &in = m_inputs;
        if (!in.lights || !in.environment || !in.environmentMap || !in.environmentDistribution || !in.spectralCie
            || !in.spectralTable)
            return; // not traced until the Renderer gives them
        RtPathTracer::Resources r;
        r.rays = m_rays;
        r.trace = m_ubuf.get();
        r.traceBlock = kTraceUbufSize;
        r.accumulation = m_accumulation.get();
        r.albedoGuide = m_albedoGuide.get();
        r.normalGuide = m_normalGuide.get();
        r.lights = in.lights;
        r.environment = in.environment;
        r.environmentMap = in.environmentMap;
        r.environmentDistribution = in.environmentDistribution;
        r.spectralCie = in.spectralCie;
        r.spectralTable = in.spectralTable;
        r.photonUniforms = m_photonMap.uniforms();
        r.photonBlock = PhotonMap::blockSize();
        r.photonData = m_photonMap.data();
        r.volumeUniforms = m_volumeUbuf.get();
        for (int i = 0; i < MaxVolumes; ++i)
            r.volumeFields[i] = i < int(m_volumes.size()) && m_volumes[size_t(i)].fields ? m_volumes[size_t(i)].fields
                                                                                         : m_volumeStandIn.get();
        for (int i = 0; i < 2 * MaxVolumes; ++i) {
            const size_t v = size_t(i / 2);
            r.volumeRest[i] = v < m_volumes.size() && m_volumes[v].rest[i % 2] ? m_volumes[v].rest[i % 2] : m_volumeStandIn.get();
        }
        r.volumeMaxima = m_volumeMaxima.get();
        r.volumeBricks = m_volumeBricks.get();
        if (m_rt->begin(cb, r)) {
            // Each sample's photons before its paths gather them: on the RT cores too where the
            // ray query photon shader is there (between the map's clear and grid passes).
            const bool rtPhotons = m_rt->tracesPhotons();
            for (int i = 0; i < m_samplesThisFrame; ++i) {
                if (rtPhotons) {
                    m_photonMap.clear(cb, i);
                    m_rt->tracePhotons(cb, m_photonMap.emitted(), quint32(i) * m_ubufStride, m_photonMap.blockOffset(i));
                    m_photonMap.grid(cb, i);
                } else {
                    m_photonMap.build(cb, i);
                }
                m_rt->trace(cb, m_size, quint32(i) * m_ubufStride, m_photonMap.blockOffset(i));
                ++m_samples;
            }
            return;
        }
        qWarning("PathTracer: the RT cores couldn't trace this frame; using the compute BVH from now on.");
        m_rt.reset();
    }
    rebuildBindings();
    if (!m_tracePipe || m_bindingsDirty)
        return;
    for (int i = 0; i < m_samplesThisFrame; ++i) {
        m_photonMap.build(cb, i); // when on: this sample's photons, before the paths gather them
        const QRhiCommandBuffer::DynamicOffset offsets[2] = { { 0, quint32(i) * m_ubufStride },
                                                              { 13, m_photonMap.blockOffset(i) } };
        cb->beginComputePass();
        cb->setComputePipeline(m_tracePipe.get());
        cb->setShaderResources(m_traceSrb.get(), 2, offsets);
        cb->dispatch((m_size.width() + 7) / 8, (m_size.height() + 7) / 8, 1);
        cb->endComputePass();
        ++m_samples;
    }
}

void PathTracer::resolve(QRhiCommandBuffer *cb)
{
    if (!m_resolvePipe)
        return;
    cb->setGraphicsPipeline(m_resolvePipe.get());
    cb->setViewport(QRhiViewport(0, 0, float(m_size.width()), float(m_size.height())));
    cb->setShaderResources(m_showDenoised ? m_denoisedSrb.get() : m_resolveSrb.get());
    cb->draw(3);
}
