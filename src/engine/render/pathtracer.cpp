#include "pathtracer.h"
#include "rayscene.h"
#include "rtpathtracer.h"
#include "shadernames.h"

#include <QFile>
#include <rhi/qrhi.h>

#include <cstring>

namespace
{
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

PathTracer::PathTracer() = default;
PathTracer::~PathTracer() = default;

void PathTracer::initialize(QRhi *rhi, const RayScene *rays)
{
    m_rhi = rhi;
    m_rays = rays;
    m_size = QSize(1, 1);
    m_samples = 0;
    m_active = false;
    m_ubuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 112));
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
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();
    m_traceSrb.reset(m_rhi->newShaderResourceBindings());
    using B = QRhiShaderResourceBinding;
    m_resolveSrb.reset(m_rhi->newShaderResourceBindings());
    m_resolveSrb->setBindings({ B::uniformBuffer(0, B::FragmentStage, m_resolveUbuf.get()),
                                B::sampledTexture(1, B::FragmentStage, m_accumulation.get(), m_nearest.get()) });
    m_resolveSrb->create();
    m_generation = ~quint64(0);
    m_bindingsDirty = true;
    // On a device with ray queries, the RT cores trace (the same shader, built for them).
    m_rt = std::make_unique<RtPathTracer>();
    if (!m_rt->initialize(m_rhi))
        m_rt.reset();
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
    if (inputs == m_inputs)
        return;
    m_inputs = inputs;
    m_bindingsDirty = true;
}

void PathTracer::rebuildBindings()
{
    // The ray scene's buffers are made again when it uploads new trees (generation()).
    const quint64 generation = m_rays->generation();
    if (!m_bindingsDirty && generation == m_generation)
        return;
    const Inputs &in = m_inputs;
    if (!in.lights || !in.environment || !in.environmentMap || !in.cubeSampler || !in.spectralCie || !in.spectralTable
        || !in.spectralSampler)
        return; // not traced until the Renderer gives them
    m_generation = generation;
    m_bindingsDirty = false;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    m_traceSrb->setBindings({ B::uniformBuffer(0, cs, m_ubuf.get()),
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
                              B::texture(25, cs, in.spectralCie),
                              B::texture(26, cs, in.spectralTable),
                              B::sampler(27, cs, in.spectralSampler) });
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
                         quint64 sceneHash, int targetSamples, float clamp, float filterGlossy)
{
    m_active = true;
    m_addThisFrame = false;
    if (!m_rhi || size.isEmpty())
        return;
    if (size != m_size) {
        m_size = size;
        for (QRhiTexture *t : { m_accumulation.get(), m_albedoGuide.get(), m_normalGuide.get() }) {
            t->setPixelSize(size);
            t->create(); // in place: the resolve's binding set follows
        }
        m_bindingsDirty = true;
        m_samples = 0;
    }
    if (viewProj != m_viewProj || sceneHash != m_sceneHash || clamp != m_clamp || filterGlossy != m_filterGlossy) {
        m_viewProj = viewProj;
        m_sceneHash = sceneHash;
        m_clamp = clamp;
        m_filterGlossy = filterGlossy;
        m_samples = 0;
    }
    m_target = qMax(1, targetSamples);
    if (m_samples >= m_target)
        return;
    m_addThisFrame = true;
    float d[28] = {};
    const QMatrix4x4 inv = viewProj.inverted();
    std::memcpy(d, inv.constData(), 16 * sizeof(float));
    d[16] = eye.x();
    d[17] = eye.y();
    d[18] = eye.z();
    const qint32 f[4] = { m_samples, size.width(), size.height(), MaxBounces };
    std::memcpy(d + 20, f, sizeof(f));
    d[24] = qMax(0.0f, clamp);        // options.x
    d[25] = qMax(0.0f, filterGlossy); // options.y
    rub->updateDynamicBuffer(m_ubuf.get(), 0, sizeof(d), d);
    const qint32 r[4] = { m_rhi->isYUpInFramebuffer() ? 1 : 0, 0, 0, 0 };
    rub->updateDynamicBuffer(m_resolveUbuf.get(), 0, sizeof(r), r);
}

void PathTracer::render(QRhiCommandBuffer *cb)
{
    if (!m_rhi || !m_addThisFrame)
        return;
    if (m_rt) {
        const Inputs &in = m_inputs;
        if (!in.lights || !in.environment || !in.environmentMap || !in.spectralCie || !in.spectralTable)
            return; // not traced until the Renderer gives them
        RtPathTracer::Resources r;
        r.rays = m_rays;
        r.trace = m_ubuf.get();
        r.accumulation = m_accumulation.get();
        r.albedoGuide = m_albedoGuide.get();
        r.normalGuide = m_normalGuide.get();
        r.lights = in.lights;
        r.environment = in.environment;
        r.environmentMap = in.environmentMap;
        r.spectralCie = in.spectralCie;
        r.spectralTable = in.spectralTable;
        if (m_rt->render(cb, r, m_size)) {
            ++m_samples;
            return;
        }
        qWarning("PathTracer: the RT cores couldn't trace this frame; using the compute BVH from now on.");
        m_rt.reset();
    }
    rebuildBindings();
    if (!m_tracePipe || m_bindingsDirty)
        return;
    cb->beginComputePass();
    cb->setComputePipeline(m_tracePipe.get());
    cb->setShaderResources(m_traceSrb.get());
    cb->dispatch((m_size.width() + 7) / 8, (m_size.height() + 7) / 8, 1);
    cb->endComputePass();
    ++m_samples;
}

void PathTracer::resolve(QRhiCommandBuffer *cb)
{
    if (!m_resolvePipe)
        return;
    cb->setGraphicsPipeline(m_resolvePipe.get());
    cb->setViewport(QRhiViewport(0, 0, float(m_size.width()), float(m_size.height())));
    cb->setShaderResources(m_resolveSrb.get());
    cb->draw(3);
}
