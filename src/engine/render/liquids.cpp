#include "liquids.h"
#include "shadernames.h"

#include <QFile>
#include <rhi/qrhi.h>

#include <cmath>
#include <cstring>

namespace
{
// LiquidBuf (liquid.glsl), std140. Offsets in floats.
constexpr int kViewProj = 0;
constexpr int kView = 16;
constexpr int kInvView = 32;
constexpr int kCameraRight = 48;
constexpr int kCameraUp = 52;
constexpr int kCameraPos = 56;
constexpr int kProjInfo = 60;
constexpr int kProjDepth = 64;
constexpr int kScreen = 68;
constexpr int kLiquid = 72;
constexpr int kFloats = 76;

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("LiquidRenderer: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

void putMat4(float *dst, const QMatrix4x4 &m)
{
    std::memcpy(dst, m.constData(), 16 * sizeof(float)); // column-major, as std140 mat4
}

void putVec4(float *dst, float x, float y, float z, float w)
{
    dst[0] = x;
    dst[1] = y;
    dst[2] = z;
    dst[3] = w;
}
} // namespace

void LiquidRenderer::initialize(QRhi *rhi)
{
    m_rhi = rhi;
    m_pixelSize = QSize(1, 1);
    m_ubuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kFloats * 4));
    m_ubuf->create();
    m_smoothStride = quint32(m_rhi->ubufAligned(16));
    m_smoothUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, m_smoothStride * SmoothPasses));
    m_smoothUbuf->create();
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();
    // Without the scene's distance: one texel, far away (nothing hides the liquid).
    m_distanceStandIn.reset(m_rhi->newTexture(QRhiTexture::R32F, QSize(1, 1)));
    m_distanceStandIn->create();
    m_standInUploaded = false;

    // The maps (screen-sized from resize()): view depths in R32F, the thickness in a format that
    // blends (R16F where it can be rendered to, else RGBA16F).
    const QRhiTexture::Format thicknessFormat = m_rhi->isTextureFormatSupported(QRhiTexture::R16F, QRhiTexture::RenderTarget)
        ? QRhiTexture::R16F
        : QRhiTexture::RGBA16F;
    m_depth.reset(m_rhi->newTexture(QRhiTexture::R32F, m_pixelSize, 1, QRhiTexture::RenderTarget));
    m_depth->setName("Liquid depth");
    m_depth->create();
    // The composite (a mesh.frag variant) reads the thickness and the smoothed depth through
    // materialSampler, which filters between mips: on OpenGL a texture without mips is then
    // incomplete and reads as 0. MipMapped, only level 0 written and read.
    const QRhiTexture::Flags composited = QRhiTexture::RenderTarget | QRhiTexture::MipMapped;
    m_thickness.reset(m_rhi->newTexture(thicknessFormat, m_pixelSize, 1, composited));
    m_thickness->setName("Liquid thickness");
    m_thickness->create();
    for (int i = 0; i < 2; ++i) {
        m_smooth[size_t(i)].reset(m_rhi->newTexture(QRhiTexture::R32F, m_pixelSize, 1, composited));
        m_smooth[size_t(i)]->setName("Liquid depth (smoothed)");
        m_smooth[size_t(i)]->create();
    }
    m_depthBuffer.reset(m_rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, m_pixelSize));
    m_depthBuffer->create();

    {
        QRhiTextureRenderTargetDescription desc({ QRhiColorAttachment(m_depth.get()) });
        desc.setDepthStencilBuffer(m_depthBuffer.get());
        m_depthRt.reset(m_rhi->newTextureRenderTarget(desc));
        m_depthRp.reset(m_depthRt->newCompatibleRenderPassDescriptor());
        m_depthRt->setRenderPassDescriptor(m_depthRp.get());
        m_depthRt->create();
    }
    m_thicknessRt.reset(m_rhi->newTextureRenderTarget({ QRhiColorAttachment(m_thickness.get()) }));
    m_thicknessRp.reset(m_thicknessRt->newCompatibleRenderPassDescriptor());
    m_thicknessRt->setRenderPassDescriptor(m_thicknessRp.get());
    m_thicknessRt->create();
    for (int i = 0; i < 2; ++i) {
        m_smoothRt[size_t(i)].reset(m_rhi->newTextureRenderTarget({ QRhiColorAttachment(m_smooth[size_t(i)].get()) }));
        if (!m_floatRp)
            m_floatRp.reset(m_smoothRt[size_t(i)]->newCompatibleRenderPassDescriptor());
        m_smoothRt[size_t(i)]->setRenderPassDescriptor(m_floatRp.get());
        m_smoothRt[size_t(i)]->create();
    }

    m_sphereSrb.reset(m_rhi->newShaderResourceBindings());
    for (auto &srb : m_smoothSrb)
        srb.reset(m_rhi->newShaderResourceBindings());
    m_bindingsDirty = true;
    rebuildBindings();

    // Passes 1 and 2: the spheres, one instance per particle slot, read straight from the
    // simulation's buffer (as particle.vert).
    const QShader sphereVs = loadShader(QStringLiteral("liquid_sphere.vert"));
    QRhiVertexInputLayout input;
    input.setBindings({ { quint32(ParticleSystem::ParticleSize), QRhiVertexInputBinding::PerInstance } });
    input.setAttributes({ { 0, 0, QRhiVertexInputAttribute::Float4, 0 },
                          { 0, 1, QRhiVertexInputAttribute::Float4, 16 },
                          { 0, 2, QRhiVertexInputAttribute::Float4, 32 },
                          { 0, 3, QRhiVertexInputAttribute::Float4, 48 } });
    m_depthPipe.reset(m_rhi->newGraphicsPipeline());
    m_depthPipe->setShaderStages({ { QRhiShaderStage::Vertex, sphereVs },
                                   { QRhiShaderStage::Fragment, loadShader(QStringLiteral("liquid_depth.frag")) } });
    m_depthPipe->setVertexInputLayout(input);
    m_depthPipe->setShaderResourceBindings(m_sphereSrb.get());
    m_depthPipe->setRenderPassDescriptor(m_depthRp.get());
    m_depthPipe->setCullMode(QRhiGraphicsPipeline::None);
    m_depthPipe->setDepthTest(true);
    m_depthPipe->setDepthWrite(true);
    m_depthPipe->create();

    m_thicknessPipe.reset(m_rhi->newGraphicsPipeline());
    m_thicknessPipe->setShaderStages({ { QRhiShaderStage::Vertex, sphereVs },
                                       { QRhiShaderStage::Fragment, loadShader(QStringLiteral("liquid_thickness.frag")) } });
    m_thicknessPipe->setVertexInputLayout(input);
    m_thicknessPipe->setShaderResourceBindings(m_sphereSrb.get());
    m_thicknessPipe->setRenderPassDescriptor(m_thicknessRp.get());
    m_thicknessPipe->setCullMode(QRhiGraphicsPipeline::None);
    {
        QRhiGraphicsPipeline::TargetBlend add;
        add.enable = true;
        add.srcColor = add.dstColor = add.srcAlpha = add.dstAlpha = QRhiGraphicsPipeline::One;
        m_thicknessPipe->setTargetBlends({ add });
    }
    m_thicknessPipe->create();

    // Pass 3: fullscreen, no vertex input.
    m_smoothPipe.reset(m_rhi->newGraphicsPipeline());
    m_smoothPipe->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("fullscreen.vert")) },
                                    { QRhiShaderStage::Fragment, loadShader(QStringLiteral("liquid_smooth.frag")) } });
    m_smoothPipe->setShaderResourceBindings(m_smoothSrb[0].get());
    m_smoothPipe->setRenderPassDescriptor(m_floatRp.get());
    m_smoothPipe->create();
}

void LiquidRenderer::release()
{
    m_smoothPipe.reset();
    m_thicknessPipe.reset();
    m_depthPipe.reset();
    for (auto &srb : m_smoothSrb)
        srb.reset();
    m_sphereSrb.reset();
    for (auto &rt : m_smoothRt)
        rt.reset();
    m_thicknessRt.reset();
    m_depthRt.reset();
    m_floatRp.reset();
    m_thicknessRp.reset();
    m_depthRp.reset();
    m_depthBuffer.reset();
    for (auto &t : m_smooth)
        t.reset();
    m_thickness.reset();
    m_depth.reset();
    m_distanceStandIn.reset();
    m_nearest.reset();
    m_smoothUbuf.reset();
    m_ubuf.reset();
    m_liquids.clear();
    m_sceneDistance = nullptr;
    m_rhi = nullptr;
}

void LiquidRenderer::resize(const QSize &pixelSize)
{
    if (!m_rhi || pixelSize.isEmpty() || pixelSize == m_pixelSize)
        return;
    m_pixelSize = pixelSize;
    // In place: the binding sets keep pointing at them.
    for (QRhiTexture *t : { m_depth.get(), m_thickness.get(), m_smooth[0].get(), m_smooth[1].get() }) {
        t->setPixelSize(pixelSize);
        t->create();
    }
    m_depthBuffer->setPixelSize(pixelSize);
    m_depthBuffer->create();
    m_depthRt->create();
    m_thicknessRt->create();
    for (auto &rt : m_smoothRt)
        rt->create();
}

void LiquidRenderer::setSceneDistance(QRhiTexture *texture)
{
    if (texture == m_sceneDistance)
        return;
    m_sceneDistance = texture;
    m_bindingsDirty = true;
}

void LiquidRenderer::rebuildBindings()
{
    if (!m_bindingsDirty || !m_rhi)
        return;
    m_bindingsDirty = false;
    using B = QRhiShaderResourceBinding;
    const auto vs = B::VertexStage, fs = B::FragmentStage;
    QRhiTexture *distance = m_sceneDistance ? m_sceneDistance : m_distanceStandIn.get();

    m_sphereSrb->setBindings({ B::uniformBuffer(0, vs | fs, m_ubuf.get()), B::sampledTexture(1, fs, distance, m_nearest.get()) });
    m_sphereSrb->create();

    QRhiTexture *inputs[3] = { m_depth.get(), m_smooth[0].get(), m_smooth[1].get() };
    for (int i = 0; i < 3; ++i) {
        m_smoothSrb[size_t(i)]->setBindings({ B::uniformBuffer(0, fs, m_ubuf.get()),
                                              B::uniformBufferWithDynamicOffset(1, fs, m_smoothUbuf.get(), 16),
                                              B::sampledTexture(2, fs, inputs[i], m_nearest.get()),
                                              B::sampledTexture(3, fs, m_depth.get(), m_nearest.get()) });
        m_smoothSrb[size_t(i)]->create();
    }

}

QList<QRhiShaderResourceBinding> LiquidRenderer::shadeBindings() const
{
    using B = QRhiShaderResourceBinding;
    const auto fs = B::FragmentStage;
    // After SmoothPasses passes (ping-pong, the first from m_depth into m_smooth[0]) the result
    // is in m_smooth[(SmoothPasses - 1) % 2]. Images without a sampler: liquid_material.glsl
    // reads them through mesh.frag's materialSampler (Direct3D 11 has 16 sampler slots).
    return { B::uniformBuffer(UniformBinding, fs, m_ubuf.get()),
             B::texture(DepthBinding, fs, m_smooth[size_t((SmoothPasses - 1) % 2)].get()),
             B::texture(ThicknessBinding, fs, m_thickness.get()) };
}

void LiquidRenderer::prepare(QRhiResourceUpdateBatch *rub, const std::vector<ParticleSystem::LiquidEmitter> &liquids,
                             const Camera &camera)
{
    m_liquids = liquids;
    if (!m_rhi || m_liquids.empty())
        return;
    if (!m_standInUploaded) {
        const float far = 1e30f;
        rub->uploadTexture(m_distanceStandIn.get(), QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(&far, sizeof(far))));
        m_standInUploaded = true;
    }
    rebuildBindings();

    const ParticleGraph::Liquid &l = m_liquids.front().liquid;
    const QMatrix4x4 corr = m_rhi->clipSpaceCorrMatrix();
    const QMatrix4x4 clipProj = corr * camera.projection;
    const QMatrix4x4 invView = camera.view.inverted();
    float d[kFloats] = {};
    putMat4(d + kViewProj, clipProj * camera.view);
    putMat4(d + kView, camera.view);
    putMat4(d + kInvView, invView);
    const QVector3D right = invView.column(0).toVector3D().normalized();
    const QVector3D up = invView.column(1).toVector3D().normalized();
    putVec4(d + kCameraRight, right.x(), right.y(), right.z(), 0.0f);
    putVec4(d + kCameraUp, up.x(), up.y(), up.z(), 0.0f);
    putVec4(d + kCameraPos, camera.eye.x(), camera.eye.y(), camera.eye.z(), 1.0f);
    // Pixel y against view y: the sign of NDC y in the pixels (as mesh.frag's sceneInfo.x), times
    // the correction's own flip of y (Vulkan).
    const float ndcToPixels = m_rhi->isYUpInNDC() == m_rhi->isYUpInFramebuffer() ? 1.0f : -1.0f;
    const float corrY = corr(1, 1) < 0.0f ? -1.0f : 1.0f;
    putVec4(d + kProjInfo, 1.0f / camera.projection(0, 0), 1.0f / camera.projection(1, 1), ndcToPixels * corrY, 0.0f);
    putVec4(d + kProjDepth, clipProj(2, 2), clipProj(2, 3), m_rhi->isClipDepthZeroToOne() ? 1.0f : 0.0f, 0.0f);
    putVec4(d + kScreen, float(m_pixelSize.width()), float(m_pixelSize.height()), 1.0f / float(m_pixelSize.width()),
            1.0f / float(m_pixelSize.height()));
    putVec4(d + kLiquid, l.radius, l.smoothing, m_sceneDistance ? 1.0f : 0.0f, 0.0f);
    rub->updateDynamicBuffer(m_ubuf.get(), 0, sizeof(d), d);

    for (int i = 0; i < SmoothPasses; ++i) {
        const bool horizontal = i % 2 == 0;
        const float s[4] = { horizontal ? 1.0f : 0.0f, horizontal ? 0.0f : 1.0f, float(i), float(SmoothPasses) };
        rub->updateDynamicBuffer(m_smoothUbuf.get(), quint32(i) * m_smoothStride, 16, s);
    }
}

void LiquidRenderer::render(QRhiCommandBuffer *cb)
{
    if (!active() || !m_depthPipe)
        return;
    const QRhiViewport viewport(0, 0, float(m_pixelSize.width()), float(m_pixelSize.height()));
    auto drawSpheres = [&](QRhiGraphicsPipeline *pipe) {
        cb->setGraphicsPipeline(pipe);
        cb->setViewport(viewport);
        cb->setShaderResources(m_sphereSrb.get());
        for (const ParticleSystem::LiquidEmitter &l : m_liquids) {
            const QRhiCommandBuffer::VertexInput vin(l.particles, 0);
            cb->setVertexInput(0, 1, &vin);
            cb->draw(6, quint32(l.capacity)); // two triangles per particle; dead ones collapse
        }
    };
    // 1. Depth: the nearest sphere (0 where there's none).
    cb->beginPass(m_depthRt.get(), QColor::fromRgbF(0, 0, 0, 0), { 1.0f, 0 });
    drawSpheres(m_depthPipe.get());
    cb->endPass();
    // 2. Thickness: every sphere's chord, added up.
    cb->beginPass(m_thicknessRt.get(), QColor::fromRgbF(0, 0, 0, 0), { 1.0f, 0 });
    drawSpheres(m_thicknessPipe.get());
    cb->endPass();
    // 3. Smoothing: ping-pong, from the depth into m_smooth[0], then back and forth.
    for (int i = 0; i < SmoothPasses; ++i) {
        const int input = i == 0 ? 0 : 1 + (i - 1) % 2; // m_depth, then the previous pass's
        cb->beginPass(m_smoothRt[size_t(i % 2)].get(), QColor::fromRgbF(0, 0, 0, 0), { 1.0f, 0 });
        cb->setGraphicsPipeline(m_smoothPipe.get());
        cb->setViewport(viewport);
        const QRhiCommandBuffer::DynamicOffset offset(1, quint32(i) * m_smoothStride);
        cb->setShaderResources(m_smoothSrb[size_t(input)].get(), 1, &offset);
        cb->draw(3);
        cb->endPass();
    }
}

void LiquidRenderer::shade(QRhiCommandBuffer *cb, QRhiGraphicsPipeline *pipeline, QRhiShaderResourceBindings *srb)
{
    if (!active() || !pipeline || !srb)
        return;
    cb->setGraphicsPipeline(pipeline);
    cb->setViewport(QRhiViewport(0, 0, float(m_pixelSize.width()), float(m_pixelSize.height())));
    cb->setShaderResources(srb);
    cb->draw(3);
}
