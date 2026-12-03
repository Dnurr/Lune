#include "renderer.h"
#include "shadernames.h"

#include "camera.h"
#include "engine/material/materialcompiler.h"
#include "engine/scene/scene.h"

#include <QColor>
#include <QFile>
#include <rhi/qrhi.h>
#include <rhi/qshaderbaker.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace
{
constexpr int kBlurDownscale = 4; // blur resolution = target / 4
constexpr float kBlurRadius = 2;
constexpr int kGridUbufSize = 64 + 8 * 16;
constexpr int kCompositeUbufSize = 2 * 16 + Renderer::MaxGlassRects * 16;
// See mesh.vert; mesh.frag adds the node material values at the end.
constexpr int kEntityMaterialOffset = 3 * 64 + 4 * 16; // vec4 material
constexpr int kEntityParamsOffset = 3 * 64 + 5 * 16; // materialParams[0]
constexpr int kEntityUbufSize = kEntityParamsOffset + MaterialCompiler::MaxParams * 16;
constexpr int kOverlayVertexSize = int(sizeof(OverlayVertex));
// Lights uniform block (mesh.frag, binding 1): ivec4 header + MaxLights * 3 vec4, then the
// camera for refraction: mat4 sceneViewProj + vec4 sceneInfo.
constexpr int kLightSize = 3 * 16;
constexpr int kLightsSceneOffset = 16 + Renderer::MaxLights * kLightSize;
constexpr int kLightsUbufSize = kLightsSceneOffset + 64 + 16;
// Environment uniform block (mesh.frag binding 2, background.frag binding 1): mat4 + vec4.
constexpr int kEnvUbufSize = 64 + 16;
constexpr int kBackgroundUbufSize = 64 + 2 * 16;

// Editor look of meshes.
const QColor kOutlineColor("#8FB0F2"); // palette primary (navy accent)
constexpr float kOutlineWidth = 2.0f;  // logical pixels
// Shading::Clay: one material for everything.
const QColor kClayColor("#B4B4B8");
constexpr float kClayRoughness = 0.6f;

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("Renderer: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

float *putVec4(float *dst, const QColor &c, float w)
{
    dst[0] = float(c.redF());
    dst[1] = float(c.greenF());
    dst[2] = float(c.blueF());
    dst[3] = w;
    return dst + 4;
}

float sRGBToLinear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// Colors picked in the UI are display (sRGB) values; mesh lighting happens in linear space.
// The liquids' material when their To Liquid node has none: a Material Output with water's
// values (colors as the editor stores them, sRGB).
const NodeGraph &waterGraph()
{
    static const NodeGraph graph = [] {
        NodeGraph g;
        const int out = g.addNode(QString::fromLatin1(NodeLibrary::OutputType), QPointF(0, 0));
        GraphNode *n = g.node(out);
        n->values[QStringLiteral("baseColor")] = QVector3D(1.0f, 1.0f, 1.0f);
        n->values[QStringLiteral("roughness")] = 0.02f;
        n->values[QStringLiteral("transmission")] = 1.0f;
        n->values[QStringLiteral("ior")] = 1.33f;
        n->values[QStringLiteral("attenuationColor")] = QVector3D(0.75f, 0.92f, 0.97f);
        n->values[QStringLiteral("attenuationDistance")] = 1.0f;
        return g;
    }();
    return graph;
}

float *putLinearColor(float *dst, const QColor &c, float a)
{
    dst[0] = sRGBToLinear(c.redF());
    dst[1] = sRGBToLinear(c.greenF());
    dst[2] = sRGBToLinear(c.blueF());
    dst[3] = a;
    return dst + 4;
}

float *putMat4(float *dst, const QMatrix4x4 &m)
{
    std::memcpy(dst, m.constData(), 64); // column-major, as std140 expects
    return dst + 16;
}

QRhiVertexInputLayout meshInputLayout()
{
    QRhiVertexInputLayout layout;
    layout.setBindings({ { quint32(sizeof(MeshVertex)) } });
    layout.setAttributes({ { 0, 0, QRhiVertexInputAttribute::Float3, quint32(offsetof(MeshVertex, position)) },
                           { 0, 1, QRhiVertexInputAttribute::Float3, quint32(offsetof(MeshVertex, normal)) },
                           { 0, 2, QRhiVertexInputAttribute::Float2, quint32(offsetof(MeshVertex, uv)) },
                           { 0, 3, QRhiVertexInputAttribute::Float4, quint32(offsetof(MeshVertex, tangent)) } });
    return layout;
}
} // namespace

// A mesh slot as a ray scene instance: its mesh range, matrix and material: the Material
// Output's unlinked values (a linked input: its typed value), or without a node material
// (`graph` null) the entity's own color, roughness and metallic.
static RayScene::Instance rayInstance(const MeshPtr &mesh, int slot, const QMatrix4x4 &model, const NodeGraph *graph,
                                      const Entity &entity)
{
    RayScene::Instance inst;
    inst.mesh = mesh;
    inst.submesh = slot;
    inst.model = model;
    auto linear = [](const QVector3D &c) { return QVector3D(sRGBToLinear(c.x()), sRGBToLinear(c.y()), sRGBToLinear(c.z())); };
    if (!graph) {
        inst.baseColor = linear(QVector3D(entity.displayColor.redF(), entity.displayColor.greenF(), entity.displayColor.blueF()));
        inst.roughness = entity.roughness;
        inst.metallic = entity.metallic;
        inst.transmission = 0.0f;
        return inst;
    }
    const NodeType *type = NodeLibrary::instance().outputType();
    for (const GraphNode &n : graph->nodes) {
        if (n.type != QLatin1String(NodeLibrary::OutputType) || !type)
            continue;
        auto value = [&](const char *name) {
            const PortDesc *port = type->input(QString::fromLatin1(name));
            return port ? MaterialCompiler::inputValue(n, *port) : QVariant();
        };
        const QVector3D c = value("attenuationColor").value<QVector3D>();
        inst.attenuationColor = QVector3D(sRGBToLinear(c.x()), sRGBToLinear(c.y()), sRGBToLinear(c.z()));
        inst.ior = value("ior").toFloat();
        inst.transmission = value("transmission").toFloat();
        inst.attenuationDistance = value("attenuationDistance").toFloat();
        inst.dispersion = value("dispersion").toFloat();
        inst.roughness = value("roughness").toFloat();
        inst.baseColor = linear(value("baseColor").value<QVector3D>());
        inst.metallic = value("metallic").toFloat();
        inst.emission = linear(value("emission").value<QVector3D>());
        break;
    }
    return inst;
}

Renderer::Renderer() = default;

Renderer::~Renderer() = default;

void Renderer::setGlassRects(const QList<QRectF> &rects, float cornerRadius)
{
    m_glassRects = rects.mid(0, MaxGlassRects);
    m_glassRadius = cornerRadius;
}

const char *Renderer::backendName() const
{
    return m_rhi ? m_rhi->backendName() : "none";
}

void Renderer::setDisplayParams(float exposureEv, int tonemapper)
{
    m_exposure = exposureEv;
    m_tonemapper = tonemapper;
}

bool Renderer::wireframeSupported() const
{
    return m_rhi && m_rhi->isFeatureSupported(QRhi::NonFillPolygonMode);
}

void Renderer::setOverlay(std::vector<OverlayVertex> vertices, float pixelScale)
{
    m_overlay = std::move(vertices);
    m_overlayScale = pixelScale;
}

// ---------------------------------------------------------------------------
// Resources
// ---------------------------------------------------------------------------

void Renderer::initialize(QRhi *rhi, QRhiRenderTarget *target)
{
    if (m_rhi != rhi) {
        release();
        m_rhi = rhi;

        m_sampler.reset(m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None,
                                          QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        m_sampler->create();

        auto ubuf = [this](int size) {
            std::unique_ptr<QRhiBuffer> b(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, size));
            b->create();
            return b;
        };
        m_gridUbuf = ubuf(kGridUbufSize);
        m_downUbuf = ubuf(16);
        for (auto &b : m_blurUbufs)
            b = ubuf(16);
        m_compositeUbuf = ubuf(kCompositeUbufSize);
        m_displayUbuf = ubuf(16);
        m_overlayUbuf = ubuf(16);
        m_layoutUbuf = ubuf(kEntityUbufSize);
        m_lightsUbuf = ubuf(kLightsUbufSize);
        m_envUbuf = ubuf(kEnvUbufSize);
        m_backgroundUbuf = ubuf(kBackgroundUbufSize);
        m_distanceUbuf = ubuf(16);

        m_ibl.initialize(m_rhi);
        m_post.initialize(m_rhi);
        m_particles.initialize(m_rhi);
        m_liquids.initialize(m_rhi);
        m_liquidMesher.initialize(m_rhi);
        m_fluids.initialize(m_rhi);
        m_shadows.initialize(m_rhi);
        m_rays.initialize(m_rhi);
        m_sceneRays.initialize(m_rhi);
        m_pathTracer.initialize(m_rhi, &m_sceneRays);
        m_traceAlbedoFile = TraceAlbedo::requestedFile();
        if (!m_traceAlbedoFile.isEmpty())
            m_traceAlbedo.initialize(m_rhi, &m_sceneRays);
        m_caustics.setRayScene(&m_rays);
        m_caustics.setSpectralTables(&m_spectral);
        m_caustics.initialize(m_rhi);
        m_fluids.setShadowMaps(&m_shadows);
        m_textures.initialize(m_rhi);
        m_spectral.initialize(m_rhi);

        // Screen-sized textures every mesh binding set references: made here (1x1), resized
        // in place by createSizeDependentResources().
        m_hdrFormat = m_rhi->isTextureFormatSupported(QRhiTexture::RGBA16F, QRhiTexture::RenderTarget) ? QRhiTexture::RGBA16F
                                                                                                        : QRhiTexture::RGBA8;
        m_mipSampler.reset(m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::Linear,
                                             QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
        m_mipSampler->create();
        m_sceneColorTex.reset(m_rhi->newTexture(m_hdrFormat, QSize(1, 1), 1,
                                                QRhiTexture::MipMapped | QRhiTexture::UsedWithGenerateMips));
        m_sceneColorTex->create();
        m_backFaceTex.reset(m_rhi->newTexture(m_hdrFormat, QSize(1, 1), 1, QRhiTexture::RenderTarget));
        m_backFaceTex->create();
        // The scene's view depth (one float per pixel; half floats where 32-bit ones can't be
        // rendered to), only where the depth can be sampled.
        if (m_rhi->isTextureFormatSupported(QRhiTexture::D32F)) {
            const QRhiTexture::Format distanceFormat =
                m_rhi->isTextureFormatSupported(QRhiTexture::R32F, QRhiTexture::RenderTarget) ? QRhiTexture::R32F : m_hdrFormat;
            m_distanceTex.reset(m_rhi->newTexture(distanceFormat, QSize(1, 1), 1, QRhiTexture::RenderTarget));
            m_distanceTex->create();
        }

        using B = QRhiShaderResourceBinding;
        const auto stages = B::VertexStage | B::FragmentStage;
        m_meshLayoutSrb.reset(m_rhi->newShaderResourceBindings());
        {
            const auto b = meshBindings(m_layoutUbuf.get(), fallbackTextures());
            m_meshLayoutSrb->setBindings(b.cbegin(), b.cend());
        }
        m_meshLayoutSrb->create();
        m_shadowLayoutSrb.reset(m_rhi->newShaderResourceBindings());
        {
            const auto b = casterBindings(m_layoutUbuf.get(), fallbackTextures());
            m_shadowLayoutSrb->setBindings(b.cbegin(), b.cend());
        }
        m_shadowLayoutSrb->create();
        m_causticLayoutSrb.reset(m_rhi->newShaderResourceBindings());
        {
            const auto b = causticBindings(m_layoutUbuf.get(), fallbackTextures());
            m_causticLayoutSrb->setBindings(b.cbegin(), b.cend());
        }
        m_causticLayoutSrb->create();
        m_outlineLayoutSrb.reset(m_rhi->newShaderResourceBindings());
        m_outlineLayoutSrb->setBindings({ B::uniformBuffer(0, stages, m_layoutUbuf.get()) });
        m_outlineLayoutSrb->create();
        m_backgroundSrb.reset(m_rhi->newShaderResourceBindings());
        m_backgroundSrb->setBindings({ B::uniformBuffer(0, stages, m_backgroundUbuf.get()),
                                       B::uniformBuffer(1, B::FragmentStage, m_envUbuf.get()),
                                       B::sampledTexture(2, B::FragmentStage, m_ibl.environment(), m_ibl.cubeSampler()),
                                       B::sampledTexture(3, B::FragmentStage, m_ibl.prefiltered(), m_ibl.cubeSampler()) });
        m_backgroundSrb->create();
        m_overlaySrb.reset(m_rhi->newShaderResourceBindings());
        m_overlaySrb->setBindings({ B::uniformBuffer(0, B::VertexStage, m_overlayUbuf.get()) });
        m_overlaySrb->create();
    }

    const QSize size = target->pixelSize();
    if (size != m_pixelSize || !m_sceneTex) {
        m_pixelSize = size;
        createSizeDependentResources();
    }

    createPipelines(target);
}

void Renderer::createSizeDependentResources()
{
    const QSize blurSize = (m_pixelSize / kBlurDownscale).expandedTo(QSize(1, 1));

    auto texture = [this](const QSize &s, QRhiTexture::Format format) {
        std::unique_ptr<QRhiTexture> t(m_rhi->newTexture(format, s, 1, QRhiTexture::RenderTarget));
        t->create();
        return t;
    };
    const QRhiTexture::Format hdrFormat = m_hdrFormat;
    m_sceneTex = texture(m_pixelSize, hdrFormat);
    // After the display pass the values are already for the screen (0..1, sRGB): 8 bits are enough.
    // Linear output keeps the radiance as it is: float, like the target it ends in.
    const QRhiTexture::Format ldrFormat = m_linearOutput ? QRhiTexture::RGBA32F : QRhiTexture::RGBA8;
    m_displayTex = texture(m_pixelSize, ldrFormat);
    m_blurA = texture(blurSize, ldrFormat);
    m_blurB = texture(blurSize, ldrFormat);

    // Depth: a texture the post effects can sample where the backend allows it (no stencil
    // is used), a render buffer otherwise.
    QRhiTextureRenderTargetDescription sceneDesc { QRhiColorAttachment(m_sceneTex.get()) };
    m_sceneDepth.reset();
    m_sceneDepthTex.reset();
    if (m_rhi->isTextureFormatSupported(QRhiTexture::D32F)) {
        m_sceneDepthTex.reset(m_rhi->newTexture(QRhiTexture::D32F, m_pixelSize, 1, QRhiTexture::RenderTarget));
        m_sceneDepthTex->create();
        sceneDesc.setDepthTexture(m_sceneDepthTex.get());
    } else {
        m_sceneDepth.reset(m_rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, m_pixelSize));
        m_sceneDepth->create();
        sceneDesc.setDepthStencilBuffer(m_sceneDepth.get());
    }

    // Render pass descriptors are created once and reused after a resize (same formats),
    // so they always match the pipelines built with them.
    m_sceneRt.reset(m_rhi->newTextureRenderTarget(sceneDesc));
    if (!m_sceneRp)
        m_sceneRp.reset(m_sceneRt->newCompatibleRenderPassDescriptor());
    m_sceneRt->setRenderPassDescriptor(m_sceneRp.get());
    m_sceneRt->create();
    m_sceneKeepRt.reset(m_rhi->newTextureRenderTarget(sceneDesc, QRhiTextureRenderTarget::PreserveColorContents
                                                                     | QRhiTextureRenderTarget::PreserveDepthStencilContents));
    if (!m_sceneKeepRp)
        m_sceneKeepRp.reset(m_sceneKeepRt->newCompatibleRenderPassDescriptor());
    m_sceneKeepRt->setRenderPassDescriptor(m_sceneKeepRp.get());
    m_sceneKeepRt->create();

    // The scene's view depth, for soft particles and refraction (made in initialize()).
    m_distanceSrb.reset();
    m_distanceRt.reset();
    if (m_sceneDepthTex && m_distanceTex) {
        m_distanceTex->setPixelSize(m_pixelSize);
        m_distanceTex->create();
        m_distanceRt.reset(m_rhi->newTextureRenderTarget({ QRhiColorAttachment(m_distanceTex.get()) }));
        if (!m_distanceRp)
            m_distanceRp.reset(m_distanceRt->newCompatibleRenderPassDescriptor());
        m_distanceRt->setRenderPassDescriptor(m_distanceRp.get());
        m_distanceRt->create();
        using B = QRhiShaderResourceBinding;
        m_distanceSrb.reset(m_rhi->newShaderResourceBindings());
        m_distanceSrb->setBindings({ B::uniformBuffer(0, B::FragmentStage, m_distanceUbuf.get()),
                                     B::sampledTexture(1, B::FragmentStage, m_sceneDepthTex.get(), m_sampler.get()) });
        m_distanceSrb->create();
    }
    m_particles.setSceneDistance(m_distanceTex.get());
    m_fluids.setSceneDistance(m_distanceTex.get());
    m_liquids.resize(m_pixelSize);

    // Refraction: the opaque scene's color (mips: as many as the size allows) and the far
    // side of closed blend meshes, with a depth buffer of its own.
    m_sceneColorTex->setPixelSize(m_pixelSize);
    m_sceneColorTex->create();
    m_backFaceTex->setPixelSize(m_pixelSize);
    m_backFaceTex->create();
    m_backFaceRt.reset();
    m_backFaceDepth.reset(m_rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, m_pixelSize));
    m_backFaceDepth->create();
    {
        QRhiTextureRenderTargetDescription desc { QRhiColorAttachment(m_backFaceTex.get()) };
        desc.setDepthStencilBuffer(m_backFaceDepth.get());
        m_backFaceRt.reset(m_rhi->newTextureRenderTarget(desc));
        if (!m_backFaceRp)
            m_backFaceRp.reset(m_backFaceRt->newCompatibleRenderPassDescriptor());
        m_backFaceRt->setRenderPassDescriptor(m_backFaceRp.get());
        m_backFaceRt->create();
    }

    // Display and blur targets have the same format: one render pass descriptor for all three.
    auto ldrTarget = [this](QRhiTexture *t) {
        std::unique_ptr<QRhiTextureRenderTarget> rt(m_rhi->newTextureRenderTarget({ QRhiColorAttachment(t) }));
        if (!m_ldrRp)
            m_ldrRp.reset(rt->newCompatibleRenderPassDescriptor());
        rt->setRenderPassDescriptor(m_ldrRp.get());
        rt->create();
        return rt;
    };
    m_displayRt = ldrTarget(m_displayTex.get());
    m_blurARt = ldrTarget(m_blurA.get());
    m_blurBRt = ldrTarget(m_blurB.get());
    m_post.resize(m_pixelSize, hdrFormat, m_sceneDepthTex.get(), m_ldrRp.get(), ldrFormat);
    m_caustics.resize(m_pixelSize); // the traced glass shadows, screen-sized

    using B = QRhiShaderResourceBinding;
    const auto stages = B::VertexStage | B::FragmentStage;
    auto srb = [this](std::initializer_list<QRhiShaderResourceBinding> bindings) {
        std::unique_ptr<QRhiShaderResourceBindings> s(m_rhi->newShaderResourceBindings());
        s->setBindings(bindings);
        s->create();
        return s;
    };

    m_gridSrb = srb({ B::uniformBuffer(0, stages, m_gridUbuf.get()) });
    m_displaySrb = srb({ B::uniformBuffer(0, stages, m_displayUbuf.get()),
                         B::sampledTexture(1, B::FragmentStage, m_sceneTex.get(), m_sampler.get()) });
    for (int i = 0; i < 2; ++i)
        m_displayPostSrbs[size_t(i)] = srb({ B::uniformBuffer(0, stages, m_displayUbuf.get()),
                                             B::sampledTexture(1, B::FragmentStage, m_post.hdrTexture(i), m_sampler.get()) });
    // The blur and the final image read the display image (gizmo included), not the HDR scene.
    m_downSrb = srb({ B::uniformBuffer(0, stages, m_downUbuf.get()),
                      B::sampledTexture(1, B::FragmentStage, m_displayTex.get(), m_sampler.get()) });
    // Ping-pong: H reads A writes B, V reads B writes A (twice).
    for (int i = 0; i < 4; ++i) {
        QRhiTexture *src = (i % 2 == 0) ? m_blurA.get() : m_blurB.get();
        m_blurSrbs[i] = srb({ B::uniformBuffer(0, stages, m_blurUbufs[i].get()),
                              B::sampledTexture(1, B::FragmentStage, src, m_sampler.get()) });
    }
    m_compositeSrb = srb({ B::uniformBuffer(0, stages, m_compositeUbuf.get()),
                           B::sampledTexture(1, B::FragmentStage, m_displayTex.get(), m_sampler.get()),
                           B::sampledTexture(2, B::FragmentStage, m_blurA.get(), m_sampler.get()) });
}

void Renderer::createPipelines(QRhiRenderTarget *target)
{
    // Backends where clip-space "up" and texture "up" disagree (D3D, Metal) need the
    // flipped fullscreen triangle so that texture (0,0) is the same corner everywhere.
    const bool flip = m_rhi->isYUpInNDC() != m_rhi->isYUpInFramebuffer();
    const QShader fullscreen = loadShader(flip ? QStringLiteral("fullscreen_flipped.vert") : QStringLiteral("fullscreen.vert"));

    struct Options
    {
        QRhiVertexInputLayout input;
        QRhiGraphicsPipeline::CullMode cull = QRhiGraphicsPipeline::None;
        bool depth = false;
        bool blend = false;
    };
    auto pipeline = [&](const QShader &vert, const QString &frag, QRhiShaderResourceBindings *srb,
                        QRhiRenderPassDescriptor *rp, int sampleCount, const Options &o = {}) {
        std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
        p->setShaderStages({ { QRhiShaderStage::Vertex, vert }, { QRhiShaderStage::Fragment, loadShader(frag) } });
        p->setVertexInputLayout(o.input);
        p->setShaderResourceBindings(srb);
        p->setRenderPassDescriptor(rp);
        p->setSampleCount(sampleCount);
        p->setCullMode(o.cull);
        p->setDepthTest(o.depth);
        p->setDepthWrite(o.depth);
        if (o.blend) {
            QRhiGraphicsPipeline::TargetBlend b;
            b.enable = true;
            b.srcColor = QRhiGraphicsPipeline::One; // premultiplied alpha
            b.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            b.srcAlpha = QRhiGraphicsPipeline::One;
            b.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            p->setTargetBlends({ b });
        }
        p->create();
        return p;
    };

    Options mesh;
    mesh.input = meshInputLayout();
    mesh.depth = true;
    mesh.cull = QRhiGraphicsPipeline::None; // two-sided: imported meshes may have mixed winding
    Options outline = mesh;
    outline.cull = QRhiGraphicsPipeline::Front; // inverted hull: only the back faces
    Options background; // opaque, then the grid blends over it
    Options grid;
    grid.blend = true; // premultiplied: opaque with its own sky, only the lines over an environment
    Options overlay;
    overlay.input.setBindings({ { quint32(kOverlayVertexSize) } });
    overlay.input.setAttributes({ { 0, 0, QRhiVertexInputAttribute::Float2, 0 },
                                  { 0, 1, QRhiVertexInputAttribute::Float4, quint32(2 * sizeof(float)) } });
    overlay.blend = true;

    // Rebuilt on every initialize(): they reference SRBs and the target's render pass,
    // which can be recreated on resize. Cheap enough at this scale.
    m_backgroundPipe = pipeline(loadShader(QStringLiteral("background.vert")), QStringLiteral("background.frag"),
                                m_backgroundSrb.get(), m_sceneRp.get(), 1, background);
    m_gridPipe = pipeline(fullscreen, QStringLiteral("grid.frag"), m_gridSrb.get(), m_sceneRp.get(), 1, grid);
    m_meshPipe = pipeline(loadShader(QStringLiteral("mesh.vert")), QStringLiteral("mesh.frag"), m_meshLayoutSrb.get(),
                          m_sceneRp.get(), 1, mesh);
    for (auto &entry : m_materialShaders) { // recreated on next use, for the new render pass
        entry.second.pipeline.reset();
        for (auto &p : entry.second.blendPipelines)
            p.reset();
        entry.second.liquidPipeline.reset();
    }
    m_outlinePipe = pipeline(loadShader(QStringLiteral("outline.vert")), QStringLiteral("outline.frag"),
                             m_outlineLayoutSrb.get(), m_sceneRp.get(), 1, outline);
    // Edges: the triangles as lines, with the entity uniforms only (like the outline).
    m_wirePipe.reset();
    m_wireOverPipe.reset();
    if (wireframeSupported()) {
        const QShader wireVs = loadShader(QStringLiteral("wireframe.vert"));
        const QShader wireFs = loadShader(QStringLiteral("wireframe.frag"));
        auto wire = [&](bool over) {
            std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
            p->setShaderStages({ { QRhiShaderStage::Vertex, wireVs }, { QRhiShaderStage::Fragment, wireFs } });
            p->setVertexInputLayout(meshInputLayout());
            p->setShaderResourceBindings(m_outlineLayoutSrb.get());
            p->setRenderPassDescriptor(m_sceneRp.get());
            p->setPolygonMode(QRhiGraphicsPipeline::Line);
            QRhiGraphicsPipeline::TargetBlend b;
            b.enable = true;
            b.srcColor = QRhiGraphicsPipeline::One; // premultiplied alpha
            b.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            b.srcAlpha = QRhiGraphicsPipeline::One;
            b.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
            p->setTargetBlends({ b });
            if (over) {
                // Over the surfaces they belong to: depth tested, pulled toward the camera so
                // the lines don't fight with their own triangles. Alone: every edge (see-through).
                p->setDepthTest(true);
                p->setDepthOp(QRhiGraphicsPipeline::LessOrEqual);
                p->setDepthBias(-50);
                p->setSlopeScaledDepthBias(-1.0f);
            }
            p->create();
            return p;
        };
        m_wirePipe = wire(false);
        m_wireOverPipe = wire(true);
    }
    m_displayPipe = pipeline(fullscreen, QStringLiteral("display.frag"), m_displaySrb.get(), m_ldrRp.get(), 1);
    m_post.createPipelines(fullscreen);
    m_particles.createPipelines(m_sceneKeepRp.get(), 1);
    m_pathTracer.createPipelines(m_sceneRp.get());
    m_fluids.createPipelines(m_sceneKeepRp.get(), 1);
    m_fluids.createShadowPipeline(m_shadows.translucencyRenderPass());
    // The far side of closed blend meshes (refraction): mesh.vert with the entity uniforms
    // only, like the outline; back_faces.frag reads no uniforms.
    {
        const QShader vs = loadShader(QStringLiteral("mesh.vert"));
        const QShader fs = loadShader(QStringLiteral("back_faces.frag"));
        for (int i = 0; i < 2; ++i) {
            std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
            p->setShaderStages({ { QRhiShaderStage::Vertex, vs }, { QRhiShaderStage::Fragment, fs } });
            p->setVertexInputLayout(meshInputLayout());
            p->setShaderResourceBindings(m_outlineLayoutSrb.get());
            p->setRenderPassDescriptor(m_backFaceRp.get());
            p->setCullMode(i == 0 ? QRhiGraphicsPipeline::Front : QRhiGraphicsPipeline::Back);
            p->setDepthTest(true);
            p->setDepthWrite(true);
            p->create();
            m_backFacePipes[size_t(i)] = std::move(p);
        }
    }
    m_distancePipe.reset();
    if (m_distanceSrb)
        m_distancePipe = pipeline(fullscreen, QStringLiteral("scene_distance.frag"), m_distanceSrb.get(), m_distanceRp.get(), 1);
    // The overlay is interface, not scene: drawn after the display conversion, in display colors,
    // so exposure/tonemapping never touch it. It's still before the blur, so panels blur it too.
    m_overlayPipe = pipeline(loadShader(QStringLiteral("overlay.vert")), QStringLiteral("overlay.frag"),
                             m_overlaySrb.get(), m_ldrRp.get(), 1, overlay);
    m_downPipe = pipeline(fullscreen, QStringLiteral("downsample.frag"), m_downSrb.get(), m_ldrRp.get(), 1);
    m_blurPipe = pipeline(fullscreen, QStringLiteral("blur.frag"), m_blurSrbs[0].get(), m_ldrRp.get(), 1);
    m_compositePipe = pipeline(fullscreen, QStringLiteral("composite.frag"), m_compositeSrb.get(),
                               target->renderPassDescriptor(), target->sampleCount());
}

void Renderer::release()
{
    for (auto &p : m_backFacePipes)
        p.reset();
    m_backFaceRt.reset();
    m_backFaceRp.reset();
    m_backFaceDepth.reset();
    m_backFaceTex.reset();
    m_sceneColorTex.reset();
    m_mipSampler.reset();
    m_particles.release();
    m_liquids.release();
    m_liquidMesher.release();
    m_liquidPipe = nullptr;
    m_liquidSrb.reset();
    m_liquidUniforms.reset();
    m_liquidTextures = {};
    m_liquidGraph = {};
    m_liquidCompiled = {};
    m_fluids.release();
    m_distancePipe.reset();
    m_distanceSrb.reset();
    m_distanceRt.reset();
    m_distanceTex.reset();
    m_distanceRp.reset();
    m_spectral.release();
    m_distanceUbuf.reset();
    m_sceneKeepRt.reset();
    m_sceneKeepRp.reset();
    m_materialShaders.clear();
    m_meshes.clear();
    m_entities.clear();
    m_gridPipe.reset();
    m_backgroundPipe.reset();
    m_meshPipe.reset();
    m_outlinePipe.reset();
    m_overlayPipe.reset();
    m_displayPipe.reset();
    m_downPipe.reset();
    m_blurPipe.reset();
    m_compositePipe.reset();
    m_gridSrb.reset();
    m_displaySrb.reset();
    for (auto &s : m_displayPostSrbs)
        s.reset();
    m_downSrb.reset();
    m_compositeSrb.reset();
    m_overlaySrb.reset();
    m_meshLayoutSrb.reset();
    m_shadowLayoutSrb.reset();
    m_causticLayoutSrb.reset();
    m_outlineLayoutSrb.reset();
    m_backgroundSrb.reset();
    for (auto &s : m_blurSrbs)
        s.reset();
    m_sceneRt.reset();
    m_displayRt.reset();
    m_blurARt.reset();
    m_blurBRt.reset();
    m_sceneRp.reset();
    m_ldrRp.reset();
    m_sceneDepth.reset();
    m_sceneDepthTex.reset();
    m_sceneTex.reset();
    m_displayTex.reset();
    m_blurA.reset();
    m_blurB.reset();
    m_gridUbuf.reset();
    m_downUbuf.reset();
    for (auto &b : m_blurUbufs)
        b.reset();
    m_compositeUbuf.reset();
    m_displayUbuf.reset();
    m_overlayUbuf.reset();
    m_overlayVbuf.reset();
    m_layoutUbuf.reset();
    m_lightsUbuf.reset();
    m_envUbuf.reset();
    m_backgroundUbuf.reset();
    m_shadows.release();
    m_caustics.release();
    m_traceAlbedo.release();
    m_pathTracer.release();
    m_sceneRays.release();
    m_rays.release();
    m_ibl.release();
    m_post.release();
    m_textures.release();
    m_sampler.reset();
    m_rhi = nullptr;
    m_pixelSize = {};
}

Renderer::GpuMesh &Renderer::gpuMesh(const MeshPtr &mesh, QRhiResourceUpdateBatch *rub)
{
    auto it = m_meshes.find(mesh.get());
    if (it != m_meshes.end())
        return it->second;

    GpuMesh g;
    g.mesh = mesh;
    g.indexCount = quint32(mesh->indices.size());
    const quint32 vbytes = quint32(mesh->vertices.size() * sizeof(MeshVertex));
    const quint32 ibytes = quint32(mesh->indices.size() * sizeof(quint32));
    g.vertices.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::VertexBuffer, vbytes));
    g.vertices->create();
    g.indices.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::IndexBuffer, ibytes));
    g.indices->create();
    rub->uploadStaticBuffer(g.vertices.get(), mesh->vertices.data());
    rub->uploadStaticBuffer(g.indices.get(), mesh->indices.data());
    return m_meshes.emplace(mesh.get(), std::move(g)).first->second;
}

Renderer::GpuSlot Renderer::newSlot()
{
    GpuSlot s;
    s.uniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kEntityUbufSize));
    s.uniforms->create();
    s.textures = fallbackTextures();
    s.srb.reset(m_rhi->newShaderResourceBindings());
    const auto bindings = meshBindings(s.uniforms.get(), s.textures);
    s.srb->setBindings(bindings.cbegin(), bindings.cend());
    s.srb->create();
    return s;
}

void Renderer::bindTextures(GpuSlot &slot, const TextureSet &textures)
{
    if (slot.textures == textures)
        return;
    slot.textures = textures;
    const auto bindings = meshBindings(slot.uniforms.get(), textures);
    slot.srb->setBindings(bindings.cbegin(), bindings.cend());
    slot.srb->create();
    if (slot.shadowSrb) {
        const auto shadow = casterBindings(slot.uniforms.get(), textures);
        slot.shadowSrb->setBindings(shadow.cbegin(), shadow.cend());
        slot.shadowSrb->create();
    }
    if (slot.causticSrb) {
        const auto caustic = causticBindings(slot.uniforms.get(), textures);
        slot.causticSrb->setBindings(caustic.cbegin(), caustic.cend());
        slot.causticSrb->create();
    }
}

QRhiShaderResourceBindings *Renderer::slotShadowSrb(GpuSlot &slot)
{
    if (!slot.shadowSrb) {
        slot.shadowSrb.reset(m_rhi->newShaderResourceBindings());
        const auto bindings = casterBindings(slot.uniforms.get(), slot.textures);
        slot.shadowSrb->setBindings(bindings.cbegin(), bindings.cend());
        slot.shadowSrb->create();
    }
    return slot.shadowSrb.get();
}

QRhiShaderResourceBindings *Renderer::slotCausticSrb(GpuSlot &slot)
{
    if (!slot.causticSrb) {
        slot.causticSrb.reset(m_rhi->newShaderResourceBindings());
        const auto bindings = causticBindings(slot.uniforms.get(), slot.textures);
        slot.causticSrb->setBindings(bindings.cbegin(), bindings.cend());
        slot.causticSrb->create();
    }
    return slot.causticSrb.get();
}

Renderer::TextureSet Renderer::fallbackTextures() const
{
    TextureSet set;
    set.fill(m_textures.fallback(TextureFallback::White));
    return set;
}

Renderer::GpuEntity &Renderer::gpuEntity(EntityId id, int slotCount)
{
    slotCount = qMax(1, slotCount);
    auto it = m_entities.find(id);
    if (it == m_entities.end()) {
        using B = QRhiShaderResourceBinding;
        GpuEntity g;
        g.materialSlots.push_back(newSlot());
        QRhiBuffer *uniforms = g.materialSlots[0].uniforms.get();
        g.outlineSrb.reset(m_rhi->newShaderResourceBindings());
        g.outlineSrb->setBindings({ B::uniformBuffer(0, B::VertexStage | B::FragmentStage, uniforms) });
        g.outlineSrb->create();
        g.shadowSrb.reset(m_rhi->newShaderResourceBindings());
        const auto shadow = m_shadows.casterBindings(uniforms);
        g.shadowSrb->setBindings(shadow.cbegin(), shadow.cend());
        g.shadowSrb->create();
        g.causticSrb.reset(m_rhi->newShaderResourceBindings());
        const auto caustic = m_caustics.casterBindings(uniforms);
        g.causticSrb->setBindings(caustic.cbegin(), caustic.cend());
        g.causticSrb->create();
        it = m_entities.emplace(id, std::move(g)).first;
    }
    GpuEntity &g = it->second;
    while (int(g.materialSlots.size()) < slotCount)
        g.materialSlots.push_back(newSlot());
    if (int(g.materialSlots.size()) > slotCount)
        g.materialSlots.resize(size_t(slotCount)); // slot 0 (outline, shadows) stays
    return g;
}

std::unique_ptr<QRhiGraphicsPipeline> Renderer::createMeshPipeline(const QShader &fragment, bool blend, MeshCull cull)
{
    std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
    p->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("mesh.vert")) },
                         { QRhiShaderStage::Fragment, fragment } });
    p->setVertexInputLayout(meshInputLayout());
    p->setShaderResourceBindings(m_meshLayoutSrb.get());
    p->setRenderPassDescriptor(m_sceneRp.get());
    p->setCullMode(cull == CullFront  ? QRhiGraphicsPipeline::Front
                   : cull == CullBack ? QRhiGraphicsPipeline::Back
                                      : QRhiGraphicsPipeline::None); // two-sided, like m_meshPipe
    p->setDepthTest(true);
    p->setDepthWrite(!blend); // see-through surfaces don't hide what's drawn after them
    if (blend) {
        QRhiGraphicsPipeline::TargetBlend b;
        b.enable = true;
        b.srcColor = QRhiGraphicsPipeline::One; // premultiplied alpha (see Surface.alpha in mesh.frag)
        b.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        b.srcAlpha = QRhiGraphicsPipeline::One;
        b.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        p->setTargetBlends({ b });
    }
    if (!p->create())
        return nullptr;
    return p;
}

QShader Renderer::compileFragment(const QString &source, const QString &name, QString *error) const
{
    // Compiled for the backend in use only: much faster than every target.
    QShaderBaker baker;
    QList<QShaderBaker::GeneratedShader> targets;
    switch (m_rhi->backend()) {
    case QRhi::Vulkan:
        targets.append({ QShader::SpirvShader, QShaderVersion(100) });
        break;
    case QRhi::D3D11:
    case QRhi::D3D12:
        targets.append({ QShader::HlslShader, QShaderVersion(50) });
        break;
    case QRhi::Metal:
        targets.append({ QShader::MslShader, QShaderVersion(12) });
        break;
    case QRhi::OpenGLES2:
        // The same GLSL versions as the precompiled shaders (CMakeLists.txt).
        targets.append({ QShader::GlslShader, QShaderVersion(430) });
        targets.append({ QShader::GlslShader, QShaderVersion(310, QShaderVersion::GlslEs) });
        break;
    default:
        break;
    }
    baker.setGeneratedShaders(targets);
    baker.setGeneratedShaderVariants({ QShader::StandardShader });
    baker.setSourceString(source.toUtf8(), QShader::FragmentStage, name);
    QShader shader = baker.bake();
    if (!shader.isValid())
        *error = QStringLiteral("Shader error: ") + baker.errorMessage().trimmed();
    return withReflectedMemberNames(shader);
}

// mesh.frag's includes, from the shader sources in the resources (:/shadersrc/).
static QString expandIncludes(const QString &source)
{
    return MaterialCompiler::expandIncludes(source, [](const QString &name) {
        QFile f(QStringLiteral(":/shadersrc/") + name);
        return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
    });
}

Renderer::MaterialShader &Renderer::materialShader(const QString &code)
{
    auto it = m_materialShaders.find(code);
    if (it == m_materialShaders.end()) {
        MaterialShader s;
        if (m_meshFragSource.isEmpty()) {
            QFile f(QStringLiteral(":/shadersrc/mesh.frag"));
            if (f.open(QIODevice::ReadOnly))
                m_meshFragSource = expandIncludes(QString::fromUtf8(f.readAll()));
        }
        const QString source = MaterialCompiler::insertInto(m_meshFragSource, code);
        if (source.isEmpty())
            s.error = QStringLiteral("mesh.frag has no material markers (//@material-begin, //@material-end).");
        else
            s.fragment = AsyncShader(m_rhi, compileFragment(source, QStringLiteral("material"), &s.error));
        it = m_materialShaders.emplace(code, std::move(s)).first;
    }
    return it->second;
}

QRhiGraphicsPipeline *Renderer::scenePipeline(MaterialShader &s, bool blend, QString *error, MeshCull cull)
{
    auto &pipeline = blend ? s.blendPipelines[size_t(cull)] : s.pipeline;
    if (s.error.isEmpty() && !pipeline && !s.fragment.ready()) {
        m_shadersCompiling = true;
        error->clear();
        return nullptr;
    }
    if (s.error.isEmpty() && !pipeline) {
        pipeline = createMeshPipeline(s.fragment.shader(), blend, cull);
        if (!pipeline)
            s.error = QStringLiteral("The material's pipeline couldn't be created.");
    }
    *error = s.error;
    return s.error.isEmpty() ? pipeline.get() : nullptr;
}

QRhiGraphicsPipeline *Renderer::shadowPipeline(MaterialShader &s, const QString &code, bool translucent, QString *error)
{
    if (!s.shadowCompiled) {
        s.shadowCompiled = true;
        if (m_shadowMaterialSource.isEmpty()) {
            QFile f(QStringLiteral(":/shadersrc/shadow_material.glsl"));
            if (f.open(QIODevice::ReadOnly))
                m_shadowMaterialSource = QString::fromUtf8(f.readAll());
        }
        const QString source = MaterialCompiler::shadowSource(m_meshFragSource, code, m_shadowMaterialSource);
        if (source.isEmpty() || m_shadowMaterialSource.isEmpty())
            s.shadowError = QStringLiteral("The material's shadow shader can't be built.");
        else
            s.shadowFragment = AsyncShader(m_rhi, compileFragment(source, QStringLiteral("material shadow"), &s.shadowError));
    }
    auto &pipeline = translucent ? s.translucentShadowPipeline : s.clipShadowPipeline;
    if (s.shadowError.isEmpty() && !pipeline && !s.shadowFragment.ready()) {
        m_shadersCompiling = true;
        error->clear();
        return nullptr;
    }
    if (s.shadowError.isEmpty() && !pipeline) {
        pipeline = m_shadows.createMaterialPipeline(s.shadowFragment.shader(), m_shadowLayoutSrb.get(), translucent);
        if (!pipeline)
            s.shadowError = QStringLiteral("The material's shadow pipeline couldn't be created.");
    }
    *error = s.shadowError;
    return s.shadowError.isEmpty() ? pipeline.get() : nullptr;
}

QRhiGraphicsPipeline *Renderer::causticPipeline(MaterialShader &s, const QString &code, bool mirrored, QString *error)
{
    if (!s.causticCompiled) {
        s.causticCompiled = true;
        if (m_causticMaterialSource.isEmpty()) {
            QFile f(QStringLiteral(":/shadersrc/caustic_material.glsl"));
            if (f.open(QIODevice::ReadOnly))
                m_causticMaterialSource = QString::fromUtf8(f.readAll());
        }
        const QString source = MaterialCompiler::shadowSource(m_meshFragSource, code, m_causticMaterialSource);
        if (source.isEmpty() || m_causticMaterialSource.isEmpty())
            s.causticError = QStringLiteral("The material's caustic shader can't be built.");
        else
            s.causticFragment = AsyncShader(m_rhi, compileFragment(source, QStringLiteral("material caustics"), &s.causticError));
    }
    auto &pipeline = s.causticPipelines[mirrored ? 1 : 0];
    if (s.causticError.isEmpty() && !pipeline && !s.causticFragment.ready()) {
        m_shadersCompiling = true;
        error->clear();
        return nullptr;
    }
    if (s.causticError.isEmpty() && !pipeline) {
        pipeline = m_caustics.createMaterialPipeline(s.causticFragment.shader(), m_causticLayoutSrb.get(), mirrored);
        if (!pipeline)
            s.causticError = QStringLiteral("The material's caustic pipeline couldn't be created.");
    }
    *error = s.causticError;
    return s.causticError.isEmpty() ? pipeline.get() : nullptr;
}

QRhiGraphicsPipeline *Renderer::liquidPipeline(MaterialShader &s, const QString &code, QString *error)
{
    if (!s.liquidCompiled) {
        s.liquidCompiled = true;
        if (m_liquidMaterialSource.isEmpty()) {
            QFile f(QStringLiteral(":/shadersrc/liquid_material.glsl"));
            if (f.open(QIODevice::ReadOnly))
                m_liquidMaterialSource = QString::fromUtf8(f.readAll());
        }
        // liquid_material.glsl includes liquid.glsl: expanded like mesh.frag's.
        const QString source = expandIncludes(MaterialCompiler::liquidSource(m_meshFragSource, code, m_liquidMaterialSource));
        if (source.isEmpty() || m_liquidMaterialSource.isEmpty())
            s.liquidError = QStringLiteral("The material's liquid shader can't be built.");
        else
            s.liquidFragment = AsyncShader(m_rhi, compileFragment(source, QStringLiteral("material liquid"), &s.liquidError));
    }
    if (s.liquidError.isEmpty() && !s.liquidPipeline && m_liquidSrb && !s.liquidFragment.ready()) {
        m_shadersCompiling = true;
        error->clear();
        return nullptr;
    }
    if (s.liquidError.isEmpty() && !s.liquidPipeline && m_liquidSrb) {
        // Fullscreen into the scene (kept); the liquid's pixels replace the scene's.
        s.liquidPipeline.reset(m_rhi->newGraphicsPipeline());
        s.liquidPipeline->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("fullscreen.vert")) },
                                           { QRhiShaderStage::Fragment, s.liquidFragment.shader() } });
        s.liquidPipeline->setShaderResourceBindings(m_liquidSrb.get());
        s.liquidPipeline->setRenderPassDescriptor(m_sceneKeepRp.get());
        if (!s.liquidPipeline->create()) {
            s.liquidPipeline.reset();
            s.liquidError = QStringLiteral("The material's liquid pipeline couldn't be created.");
        }
    }
    *error = s.liquidError;
    return s.liquidError.isEmpty() ? s.liquidPipeline.get() : nullptr;
}

bool Renderer::takeMaterialErrorsChanged()
{
    const bool changed = m_particles.takeErrorsChanged() | m_materialErrorsChanged;
    m_materialErrorsChanged = false;
    return changed;
}

QList<QRhiShaderResourceBinding> Renderer::meshBindings(QRhiBuffer *entityUniforms, const TextureSet &textures,
                                                        bool forCasters) const
{
    using B = QRhiShaderResourceBinding;
    const auto fs = B::FragmentStage;
    QList<QRhiShaderResourceBinding> b = { B::uniformBuffer(0, B::VertexStage | fs, entityUniforms),
                                           B::uniformBuffer(1, fs, m_lightsUbuf.get()),
                                           B::uniformBuffer(2, fs, m_envUbuf.get()),
                                           B::sampledTexture(3, fs, m_ibl.irradiance(), m_ibl.irradianceSampler()),
                                           B::sampledTexture(4, fs, m_ibl.prefiltered(), m_ibl.cubeSampler()),
                                           B::sampledTexture(5, fs, m_ibl.brdfLut(), m_ibl.lutSampler()) };
    b.append(m_shadows.meshBindings(forCasters)); // 6..10, 19
    // 11..18, images sharing one sampler (24): Direct3D 11 has only 16 sampler slots.
    for (int i = 0; i < MaterialCompiler::MaxTextures; ++i)
        b.append(B::texture(MaterialCompiler::FirstTextureBinding + i, fs, textures[size_t(i)]));
    b.append(B::sampler(24, fs, m_textures.sampler()));
    // Refraction (20 is the shadow variant's view, casterBindings()).
    b.append(B::sampledTexture(21, fs, m_sceneColorTex.get(), m_mipSampler.get()));
    b.append(B::sampledTexture(22, fs, m_backFaceTex.get(), m_sampler.get()));
    b.append(B::sampledTexture(23, fs, m_distanceTex ? m_distanceTex.get() : m_textures.fallback(TextureFallback::White),
                               m_sampler.get()));
    // Spectral tables: two images sharing a nearest sampler (read with texelFetch).
    b.append(B::texture(25, fs, m_spectral.cie()));
    b.append(B::texture(26, fs, m_spectral.table()));
    b.append(B::sampler(27, fs, m_spectral.sampler()));
    b.append(m_caustics.meshBindings()); // 28, 29
    return b;
}

QList<QRhiShaderResourceBinding> Renderer::casterBindings(QRhiBuffer *entityUniforms, const TextureSet &textures) const
{
    QList<QRhiShaderResourceBinding> b = meshBindings(entityUniforms, textures, true);
    b.append(m_shadows.materialViewBinding());
    return b;
}

QList<QRhiShaderResourceBinding> Renderer::causticBindings(QRhiBuffer *entityUniforms, const TextureSet &textures) const
{
    QList<QRhiShaderResourceBinding> b = meshBindings(entityUniforms, textures, true);
    b.append(m_caustics.materialViewBinding());
    return b;
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

void Renderer::render(QRhiCommandBuffer *cb, QRhiRenderTarget *target, const OrbitCamera &camera, const Scene *scene,
                      EntityId selected)
{
    m_shadersCompiling = false; // set again by the material pipelines still waiting for theirs
    // --- Environment: the first enabled one, or the default gradient ---
    Environment environment;
    QMatrix4x4 envRotation; // world direction -> environment direction
    bool hasEnvironment = false;
    if (scene) {
        for (const Entity &e : scene->entities()) {
            if (e.environment && e.environment->enabled) {
                environment = *e.environment;
                Transform rotationOnly;
                rotationOnly.rotation = e.transform.rotation;
                envRotation = rotationOnly.matrix().transposed(); // inverse of a rotation
                hasEnvironment = true;
                break;
            }
        }
    }
    const DebugView view = m_view.shading == Shading::Unlit ? DebugView::Unlit : m_view.debug;
    // Data views (base color, normals, depth, shadows): shown without exposure or tonemapping,
    // and on black: no environment, no sky.
    const bool dataView = view != DebugView::None && view != DebugView::DirectOnly;
    const bool showBackground = hasEnvironment && environment.background && m_view.skybox && !dataView;
    // Wireframe without line drawing (OpenGL ES): like Clay.
    const bool wireOnly = m_view.shading == Shading::Wireframe && m_wirePipe;
    const bool clay = m_view.shading == Shading::Clay || (m_view.shading == Shading::Wireframe && !m_wirePipe);
    const bool sceneLights = m_view.shading != Shading::Preview; // Preview: the environment only
    // The traced render (PathTracer) instead of the rasterized scene; what it starts over on (the
    // lights, the environment, the instances) hashed as the frame is prepared.
    const bool traced = m_view.shading == Shading::Traced && view == DebugView::None;
    m_pathTracer.setActive(false); // prepare() turns it on when this frame traces
    quint64 tracedHash = 0;
    const DebugView debugView = view;
    // Recomputes the maps (before anything samples them) only when the source changed.
    const int iblPasses = m_ibl.update(cb, { environment.image, environment.skyColor, environment.groundColor });
    if (iblPasses > 0)
        ++m_iblGeneration;

    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    m_textures.beginFrame(rub); // images decoded since the last frame
    m_spectral.upload(rub);     // once
    if (m_textures.takeErrorsChanged())
        m_materialErrorsChanged = true; // the UI shows image errors with the material's
    const QSize blurSize = m_blurA->pixelSize();
    const QVector3D eye = camera.eye();
    const float aspect = float(m_pixelSize.width()) / qMax(1, m_pixelSize.height());
    const QMatrix4x4 viewProj = camera.projection(aspect) * camera.view();

    // --- Grid uniforms ---
    {
        float data[kGridUbufSize / 4] = {};
        float *v = putMat4(data, viewProj.inverted());
        v[0] = eye.x(); v[1] = eye.y(); v[2] = eye.z(); v[3] = 1.0f;
        v += 4;
        // NDC y sign (Vulkan has y down in clip space), fade distance, minor/major cell size
        v[0] = m_rhi->isYUpInNDC() ? 1.0f : -1.0f;
        v[1] = qMax(60.0f, camera.distance * 8.0f);
        v[2] = 1.0f;
        v[3] = 10.0f;
        v += 4;
        // Sky top alpha = sky opacity: 0 over an environment background, so only the lines are drawn
        v = putLinearColor(v, QColor("#1C1C20"), showBackground || dataView ? 0.0f : 1.0f); // sky top
        v = putLinearColor(v, QColor("#121214"), 1.0f); // sky bottom / horizon
        // Line strengths: 0 hides them (setGridLinesVisible).
        const float lines = m_gridLines ? 1.0f : 0.0f;
        v = putLinearColor(v, QColor("#2E2E34"), lines);         // minor lines
        v = putLinearColor(v, QColor("#46464E"), lines);         // major lines
        v = putLinearColor(v, QColor("#C8434F"), 0.9f * lines);  // X axis
        putLinearColor(v, QColor("#3F6FD8"), 0.9f * lines);      // Z axis (navy-blue accent)
        rub->updateDynamicBuffer(m_gridUbuf.get(), 0, kGridUbufSize, data);
    }

    // --- Depth view (DebugView::Depth): 0 at the camera, 1 at the farthest mesh along the view ---
    float depthFar = 1.0f;
    if (debugView == DebugView::Depth && scene) {
        const QVector3D forward = (camera.target - eye).normalized();
        for (const Entity &e : scene->entities()) {
            if (!e.mesh || e.mesh->indices.empty() || !e.visible)
                continue;
            const QMatrix4x4 model = e.transform.matrix();
            const QVector3D &lo = e.mesh->boundsMin, &hi = e.mesh->boundsMax;
            for (int c = 0; c < 8; ++c) {
                const QVector3D corner = model.map(QVector3D(c & 1 ? hi.x() : lo.x(), c & 2 ? hi.y() : lo.y(),
                                                             c & 4 ? hi.z() : lo.z()));
                depthFar = qMax(depthFar, QVector3D::dotProduct(corner - eye, forward));
            }
        }
    }

    // --- Lights: one buffer for the frame, shared by every mesh ---
    std::vector<ShadowMaps::Light> shadowLights; // every light of the buffer, in order
    {
        float data[kLightsUbufSize / 4] = {};
        int count = 0;
        // direction.w: Light::size (point: the sphere's radius; directional: angular diameter, degrees).
        auto put = [&](int type, const QVector3D &position, const QVector3D &direction, const QColor &color,
                       float intensity, float size) {
            float *v = data + 4 + count * (kLightSize / 4);
            v[0] = position.x(); v[1] = position.y(); v[2] = position.z(); v[3] = float(type);
            v[4] = direction.x(); v[5] = direction.y(); v[6] = direction.z(); v[7] = size;
            putLinearColor(v + 8, color, intensity);
            ++count;
        };
        if (scene && sceneLights) {
            for (const Entity &e : scene->entities()) {
                if (!e.light || !e.light->enabled || count == MaxLights)
                    continue;
                shadowLights.push_back({ count, e.light->type == Light::Point, e.transform.position,
                                         Light::direction(e.transform), e.light->shadows, e.light->size,
                                         e.light->softness });
                put(e.light->type, e.transform.position, Light::direction(e.transform), e.light->color,
                    e.light->intensity, e.light->size);
            }
        }
        // A scene without lights (older files, or all disabled) would be black:
        // light it with a default sun so it can still be edited.
        if (count == 0 && sceneLights) {
            const Light sun;
            const QVector3D direction = QVector3D(-0.45f, -0.8f, -0.35f).normalized();
            shadowLights.push_back({ 0, false, QVector3D(), direction, true, sun.size, sun.softness });
            put(Light::Directional, QVector3D(), direction, Qt::white, 3.0f, sun.size);
        }
        // y: what mesh.frag writes (DebugView), 0 = the shaded color; z: the depth view's
        // far distance (float bits).
        qint32 farBits = 0;
        std::memcpy(&farBits, &depthFar, sizeof(farBits));
        const qint32 header[4] = { count, qint32(debugView), farBits, 0 };
        std::memcpy(data, header, sizeof(header));
        rub->updateDynamicBuffer(m_lightsUbuf.get(), 0, kLightsUbufSize, data);
        tracedHash ^= qHashBits(data, sizeof(data), 0x9e3779b9u);
    }

    // --- Environment uniforms (meshes and background) ---
    {
        float data[kEnvUbufSize / 4] = {};
        float *v = putMat4(data, envRotation);
        v[0] = environment.intensity;
        v[1] = float(IblMaps::PrefilterLevels - 1);
        v[2] = environment.blur;
        // The environment seen directly: hidden (0) only where there's one and its background is
        // off (the traced render shows black there; Rendered, the editor's sky).
        v[3] = hasEnvironment && !showBackground ? 0.0f : 1.0f;
        rub->updateDynamicBuffer(m_envUbuf.get(), 0, kEnvUbufSize, data);
        // The sky's cube too: made again when the image or the gradient's colors change.
        tracedHash ^= qHashBits(data, sizeof(data), 0x85ebca6bu) ^ qHash(m_iblGeneration, 0x27d4eb2du);

        float bg[kBackgroundUbufSize / 4] = {};
        v = putMat4(bg, viewProj.inverted());
        v[0] = eye.x(); v[1] = eye.y(); v[2] = eye.z(); v[3] = 1.0f;
        v[4] = m_rhi->isYUpInNDC() ? 1.0f : -1.0f;
        rub->updateDynamicBuffer(m_backgroundUbuf.get(), 0, kBackgroundUbufSize, bg);
    }

    // --- Meshes: upload new ones, per-entity uniforms ---
    // Whole meshes (shadow maps, outline), and their submeshes (scene pass, one material each).
    struct Draw
    {
        GpuMesh *mesh;
        QRhiShaderResourceBindings *outlineSrb;
        bool selected;
    };
    struct SurfaceDraw
    {
        GpuMesh *mesh;
        quint32 firstIndex, indexCount;
        QRhiShaderResourceBindings *srb;
        QRhiGraphicsPipeline *pipe; // m_meshPipe, or a node material's
        bool blend;                 // see-through: drawn after the others, far to near
        float distance2;            // squared distance from the camera to the entity's center
    };
    // Closed blend submeshes, for the back face pass (refraction).
    struct BackFaceDraw
    {
        GpuMesh *mesh;
        quint32 firstIndex, indexCount;
        QRhiShaderResourceBindings *srb; // the entity's outline set: its uniforms only
        bool mirrored;
    };
    std::vector<Draw> draws;
    std::vector<SurfaceDraw> surfaces;
    std::vector<BackFaceDraw> backFaces;
    std::vector<ShadowMaps::Caster> casters;
    // Caustic maps: opaque receivers, and the glass (closed blend meshes with transmission).
    std::vector<CausticMaps::Draw> causticReceivers, glassBacks, glassFronts;
    std::vector<RayScene::Instance> glassInstances; // the same glass, as triangles
    // The whole scene as triangles, while something traces it (TraceAlbedo, once).
    const bool sceneRaysWanted = (traced || (!m_traceAlbedoFile.isEmpty() && !m_traceAlbedoDone)) && scene && !dataView;
    std::vector<RayScene::Instance> sceneInstances;
    QVector3D glassMin(1e30f, 1e30f, 1e30f), glassMax(-1e30f, -1e30f, -1e30f);
    int boundTextures = 0;
    QVector3D boundsMin(1e30f, 1e30f, 1e30f), boundsMax(-1e30f, -1e30f, -1e30f); // of every drawn mesh, world space

    // Node materials used this frame: generated code, pipeline and parameter layout.
    struct FrameMaterial
    {
        CompiledMaterial compiled;
        QRhiGraphicsPipeline *pipe = nullptr;       // scene pass
        // Blend, closed meshes: front faces culled (back faces drawn), back faces culled.
        QRhiGraphicsPipeline *cullFrontPipe = nullptr, *cullBackPipe = nullptr;
        QRhiGraphicsPipeline *shadowPipe = nullptr; // clip / blend; nullptr: drawn like an opaque one
        const NodeGraph *graph = nullptr;
        AlphaMode alphaMode = AlphaMode::Opaque;
        float alphaCutoff = 0.5f;
        // Glass for the caustic maps: blend, with transmission (> 0 or linked), and its front
        // pass's pipelines ([mirrored]; null if they don't compile: no caustics from it).
        bool glass = false;
        std::array<QRhiGraphicsPipeline *, 2> causticPipes {};
    };
    QHash<MaterialId, FrameMaterial> frameMaterials;
    QHash<MaterialId, QString> errors;
    auto frameMaterial = [&](MaterialId id) -> const FrameMaterial * {
        const Material *m = scene ? scene->material(id) : nullptr;
        if (!m)
            return nullptr;
        auto it = frameMaterials.find(id);
        if (it == frameMaterials.end()) {
            FrameMaterial fm;
            fm.graph = &m->graph;
            fm.alphaMode = m->alphaMode;
            fm.alphaCutoff = m->alphaCutoff;
            fm.compiled = MaterialCompiler::compile(m->graph, NodeLibrary::instance());
            QString error = fm.compiled.error;
            if (fm.compiled.ok()) {
                MaterialShader &shader = materialShader(fm.compiled.code);
                fm.pipe = scenePipeline(shader, fm.alphaMode == AlphaMode::Blend, &error);
                if (fm.pipe && fm.alphaMode == AlphaMode::Blend) {
                    QString cullError;
                    fm.cullFrontPipe = scenePipeline(shader, true, &cullError, CullFront);
                    fm.cullBackPipe = scenePipeline(shader, true, &cullError, CullBack);
                }
                if (fm.pipe && fm.alphaMode == AlphaMode::Blend) {
                    // Transmission: linked (unknown here: count it), or its value.
                    for (const GraphNode &n : m->graph.nodes) {
                        if (n.type != QLatin1String(NodeLibrary::OutputType))
                            continue;
                        const NodeType *type = NodeLibrary::instance().outputType();
                        const PortDesc *port = type ? type->input(QStringLiteral("transmission")) : nullptr;
                        fm.glass = m->graph.linkTo(n.id, QStringLiteral("transmission"))
                            || (port && MaterialCompiler::inputValue(n, *port).toFloat() > 0.0f);
                        break;
                    }
                    if (fm.glass) {
                        QString causticError;
                        fm.causticPipes[0] = causticPipeline(shader, fm.compiled.code, false, &causticError);
                        fm.causticPipes[1] = causticPipeline(shader, fm.compiled.code, true, &causticError);
                        if (!causticError.isEmpty() && error.isEmpty())
                            error = QStringLiteral("Caustics: ") + causticError; // still drawn, no caustics
                    }
                }
                if (fm.pipe && fm.alphaMode != AlphaMode::Opaque) {
                    QString shadowError;
                    fm.shadowPipe = shadowPipeline(shader, fm.compiled.code, fm.alphaMode == AlphaMode::Blend, &shadowError);
                    if (!shadowError.isEmpty())
                        error = QStringLiteral("Shadows: ") + shadowError; // still drawn, with opaque shadows
                }
            }
            errors.insert(id, error);
            it = frameMaterials.insert(id, std::move(fm));
        }
        return it->pipe ? &it.value() : nullptr;
    };
    // A node material's unlinked values (one vec4 each, colors linear) into the entity block
    // `data`, and its textures into `textures`.
    auto putMaterialValues = [&](float *data, const CompiledMaterial &compiled, const NodeGraph &graph, TextureSet &textures) {
        const NodeLibrary &library = NodeLibrary::instance();
        float *v = data + kEntityParamsOffset / 4;
        for (const MaterialParam &p : compiled.params) {
            const GraphNode *node = graph.node(p.node);
            const NodeType *type = node ? library.type(node->type) : nullptr;
            const PortDesc *port = type ? type->input(p.port) : nullptr;
            if (port) {
                const QVariant value = MaterialCompiler::inputValue(*node, *port);
                if (p.type == PortType::Vec3) {
                    const QVector3D c = value.value<QVector3D>();
                    v[0] = p.color ? sRGBToLinear(c.x()) : c.x();
                    v[1] = p.color ? sRGBToLinear(c.y()) : c.y();
                    v[2] = p.color ? sRGBToLinear(c.z()) : c.z();
                } else if (p.type == PortType::Vec2) {
                    const QVector2D c = value.value<QVector2D>();
                    v[0] = c.x();
                    v[1] = c.y();
                } else {
                    v[0] = value.toFloat();
                }
            }
            v += 4;
        }
        for (size_t i = 0; i < compiled.textures.size(); ++i) {
            const MaterialTexture &t = compiled.textures[i];
            const GraphNode *node = graph.node(t.node);
            const NodeType *type = node ? library.type(node->type) : nullptr;
            const PortDesc *port = type ? type->input(t.port) : nullptr;
            if (!port)
                continue;
            const TextureValue value = TextureValue::fromVariant(node->values.value(port->name), port->linear);
            textures[i] = m_textures.texture(value, port->fallback);
            if (!value.image.isEmpty())
                ++boundTextures;
        }
    };

    {
        const QMatrix4x4 clipViewProj = m_rhi->clipSpaceCorrMatrix() * viewProj;
        std::unordered_map<EntityId, bool> seen;
        if (scene) {
            for (const Entity &e : scene->entities()) {
                if (!e.mesh || e.mesh->indices.empty() || !e.visible)
                    continue;
                GpuMesh &gm = gpuMesh(e.mesh, rub);
                const int slotCount = int(e.mesh->submeshes.size());
                GpuEntity &ge = gpuEntity(e.id, slotCount);
                seen[e.id] = true;

                // The uniforms every slot shares; each adds its material's values.
                const QMatrix4x4 model = e.transform.matrix();
                float common[kEntityUbufSize / 4] = {};
                float *v = putMat4(common, clipViewProj * model);
                v = putMat4(v, model);
                v = putMat4(v, QMatrix4x4(model.normalMatrix()));
                v = putLinearColor(v, clay ? kClayColor : e.displayColor, 1.0f);
                v = putLinearColor(v, kOutlineColor, kOutlineWidth * m_overlayScale);
                v[0] = float(m_pixelSize.width());
                v[1] = float(m_pixelSize.height());
                v[2] = wireOnly ? 1.0f : 0.0f; // wireframe.frag: light lines alone, dark ones over surfaces
                v[3] = m_seconds;              // scene time
                v += 4;
                v[0] = eye.x(); v[1] = eye.y(); v[2] = eye.z();
                v += 4;
                v[0] = clay ? kClayRoughness : e.roughness;
                v[1] = clay ? 0.0f : e.metallic;

                const QVector3D center = model.map((e.mesh->boundsMin + e.mesh->boundsMax) * 0.5f);
                const float distance2 = (center - eye).lengthSquared();
                const bool mirrored = model.determinant() < 0.0;
                // Shadows: the whole mesh in one draw, unless some slot has a clip or blend
                // material; then each slot on its own.
                struct SlotShadow
                {
                    quint32 firstIndex, indexCount;
                    QRhiGraphicsPipeline *pipe; // nullptr: depth only
                    QRhiShaderResourceBindings *srb;
                    bool translucent;
                };
                std::vector<SlotShadow> slotShadows;
                bool slotShadowsNeeded = false;

                for (int slot = 0; slot < slotCount; ++slot) {
                    GpuSlot &gs = ge.materialSlots[size_t(slot)];
                    float data[kEntityUbufSize / 4];
                    std::memcpy(data, common, sizeof(data));
                    TextureSet textures = fallbackTextures();
                    // Node material: the values of its unlinked inputs (one vec4 each), its textures.
                    const MaterialId materialId = e.material(slot);
                    const FrameMaterial *fm = materialId != NoMaterial ? frameMaterial(materialId) : nullptr;
                    if (clay)
                        fm = nullptr; // compiled anyway, so its errors still show
                    if (fm) {
                        putMaterialValues(data, fm->compiled, *fm->graph, textures);
                        // material.zw: alpha cutoff (clip only), alpha mode
                        v = data + kEntityMaterialOffset / 4;
                        v[2] = fm->alphaMode == AlphaMode::Clip ? fm->alphaCutoff : 0.0f;
                        v[3] = float(int(fm->alphaMode));
                    }
                    rub->updateDynamicBuffer(gs.uniforms.get(), 0, kEntityUbufSize, data);
                    bindTextures(gs, textures);

                    const Submesh &sm = e.mesh->submeshes[size_t(slot)];
                    if (sceneRaysWanted && sm.indexCount > 0)
                        sceneInstances.push_back(rayInstance(e.mesh, slot, model, fm ? fm->graph : nullptr, e));
                    const bool blend = fm && fm->alphaMode == AlphaMode::Blend;
                    if (sm.indexCount > 0) {
                        if (blend && e.mesh->closed && fm->cullFrontPipe && fm->cullBackPipe) {
                            // A closed see-through mesh (a glass cube): its far side first, then
                            // its near side over it. Two-sided in one draw, the faces would blend
                            // in index order, the far ones sometimes over the near ones.
                            // (A mirrored model matrix flips which faces are the back ones.)
                            surfaces.push_back({ &gm, sm.firstIndex, sm.indexCount, gs.srb.get(),
                                                 mirrored ? fm->cullBackPipe : fm->cullFrontPipe, blend, distance2 });
                            surfaces.push_back({ &gm, sm.firstIndex, sm.indexCount, gs.srb.get(),
                                                 mirrored ? fm->cullFrontPipe : fm->cullBackPipe, blend, distance2 });
                            backFaces.push_back({ &gm, sm.firstIndex, sm.indexCount, ge.outlineSrb.get(), mirrored });
                            if (fm->glass && fm->causticPipes[0] && fm->causticPipes[1] && !wireOnly) {
                                glassBacks.push_back({ gm.vertices.get(), gm.indices.get(), sm.firstIndex, sm.indexCount,
                                                       ge.causticSrb.get(), mirrored });
                                glassFronts.push_back({ gm.vertices.get(), gm.indices.get(), sm.firstIndex, sm.indexCount,
                                                        slotCausticSrb(gs), mirrored, fm->causticPipes[0], fm->causticPipes[1] });
                                glassInstances.push_back(rayInstance(e.mesh, slot, model, fm->graph, e));
                                const QVector3D &lo = e.mesh->boundsMin, &hi = e.mesh->boundsMax;
                                for (int c = 0; c < 8; ++c) {
                                    const QVector3D p = model.map(QVector3D(c & 1 ? hi.x() : lo.x(), c & 2 ? hi.y() : lo.y(),
                                                                            c & 4 ? hi.z() : lo.z()));
                                    glassMin = QVector3D(qMin(glassMin.x(), p.x()), qMin(glassMin.y(), p.y()), qMin(glassMin.z(), p.z()));
                                    glassMax = QVector3D(qMax(glassMax.x(), p.x()), qMax(glassMax.y(), p.y()), qMax(glassMax.z(), p.z()));
                                }
                            }
                        } else {
                            surfaces.push_back({ &gm, sm.firstIndex, sm.indexCount, gs.srb.get(),
                                                 fm ? fm->pipe : m_meshPipe.get(), blend, distance2 });
                        }
                        if (!blend) // what the light through glass can fall on
                            causticReceivers.push_back({ gm.vertices.get(), gm.indices.get(), sm.firstIndex, sm.indexCount,
                                                         ge.causticSrb.get(), mirrored });
                        QRhiGraphicsPipeline *shadowPipe = fm ? fm->shadowPipe : nullptr;
                        slotShadows.push_back({ sm.firstIndex, sm.indexCount, shadowPipe,
                                                shadowPipe ? slotShadowSrb(gs) : nullptr, shadowPipe && blend });
                        slotShadowsNeeded |= shadowPipe != nullptr;
                    }
                }

                if (!slotShadowsNeeded) {
                    casters.push_back({ gm.vertices.get(), gm.indices.get(), 0, gm.indexCount, ge.shadowSrb.get(),
                                        e.mesh->closed, mirrored });
                } else {
                    for (const SlotShadow &s : slotShadows) {
                        if (s.pipe)
                            casters.push_back({ gm.vertices.get(), gm.indices.get(), s.firstIndex, s.indexCount, s.srb,
                                                false, mirrored, s.pipe, s.translucent });
                        else
                            casters.push_back({ gm.vertices.get(), gm.indices.get(), s.firstIndex, s.indexCount,
                                                ge.shadowSrb.get(), e.mesh->closed, mirrored });
                    }
                }
                draws.push_back({ &gm, ge.outlineSrb.get(), e.id == selected });

                const QVector3D &lo = e.mesh->boundsMin, &hi = e.mesh->boundsMax;
                for (int c = 0; c < 8; ++c) {
                    const QVector3D corner = model.map(QVector3D(c & 1 ? hi.x() : lo.x(), c & 2 ? hi.y() : lo.y(),
                                                                 c & 4 ? hi.z() : lo.z()));
                    boundsMin = QVector3D(qMin(boundsMin.x(), corner.x()), qMin(boundsMin.y(), corner.y()),
                                          qMin(boundsMin.z(), corner.z()));
                    boundsMax = QVector3D(qMax(boundsMax.x(), corner.x()), qMax(boundsMax.y(), corner.y()),
                                          qMax(boundsMax.z(), corner.z()));
                }
            }
        }
        // Forget entities that are gone, and meshes no entity uses any more
        // (an undo-able deleted entity still holds its MeshPtr, so its mesh stays).
        std::erase_if(m_entities, [&](const auto &kv) { return !seen.count(kv.first); });
        std::erase_if(m_meshes, [](const auto &kv) { return kv.second.mesh.use_count() == 1; });
    }



    // --- Shadow maps: views fitted to the meshes (and the fluid volumes, which cast shadows
    //     too), uniforms ---
    if (scene && m_fluids.supported() && !wireOnly && !dataView) {
        for (const Entity &e : scene->entities()) {
            if (!e.fluid || !e.fluid->enabled)
                continue;
            Transform frame = e.transform; // the box turns with the entity, its scale is ignored
            frame.scale = QVector3D(1.0f, 1.0f, 1.0f);
            const QMatrix4x4 m = frame.matrix();
            const QVector3D h = e.fluid->size * 0.5f;
            for (int c = 0; c < 8; ++c) {
                const QVector3D corner = m.map(QVector3D(c & 1 ? h.x() : -h.x(), c & 2 ? h.y() : -h.y(), c & 4 ? h.z() : -h.z()));
                boundsMin = QVector3D(qMin(boundsMin.x(), corner.x()), qMin(boundsMin.y(), corner.y()),
                                      qMin(boundsMin.z(), corner.z()));
                boundsMax = QVector3D(qMax(boundsMax.x(), corner.x()), qMax(boundsMax.y(), corner.y()),
                                      qMax(boundsMax.z(), corner.z()));
            }
        }
    }
    {
        const QMatrix4x4 toWorld = camera.view().inverted();
        ShadowMaps::Camera shadowCamera;
        shadowCamera.eye = eye;
        shadowCamera.forward = (camera.target - eye).normalized();
        shadowCamera.right = toWorld.mapVector(QVector3D(1, 0, 0)).normalized();
        shadowCamera.up = toWorld.mapVector(QVector3D(0, 1, 0)).normalized();
        shadowCamera.fovY = camera.fieldOfView;
        shadowCamera.aspect = aspect;
        shadowCamera.nearPlane = camera.nearPlane;
        shadowCamera.farPlane = camera.farPlane;
        shadowCamera.shiftX = camera.shiftX;
        m_shadows.prepare(rub, shadowLights, shadowCamera, boundsMin, boundsMax, !draws.empty());
    }
    // --- Caustic maps: views from the lights (with shadows on) fitted to the glass ---
    {
        std::vector<CausticMaps::Light> causticLights;
        for (const ShadowMaps::Light &l : shadowLights)
            if (l.shadows)
                causticLights.push_back({ l.lightIndex, l.point, l.position, l.direction, l.size });
        const bool hasGlass = !glassFronts.empty() && !dataView && sceneLights;
        m_caustics.setTraced(m_view.tracedShadows);
        m_caustics.prepare(rub, causticLights, hasGlass, glassMin, glassMax, boundsMin, boundsMax,
                           m_rhi->clipSpaceCorrMatrix() * viewProj, eye, (camera.target - eye).normalized());
        m_rays.update(rub, hasGlass ? glassInstances : std::vector<RayScene::Instance>());
        // The liquids as a mesh (LiquidMesher, from a readback of an earlier frame), with their
        // material: refracting, absorbing and dispersing like glass. Until the mesh is the
        // liquid at this time, the path tracer holds (no samples of a stale surface).
        m_liquidHold = false;
        if (traced && scene) {
            if (const MeshPtr liquid = m_liquidMesher.mesh()) {
                const Material *mat = scene->material(MaterialId(m_liquidMesher.material()));
                sceneInstances.push_back(rayInstance(liquid, 0, QMatrix4x4(), mat ? &mat->graph : &waterGraph(), Entity()));
            }
            m_liquidHold = !m_liquidMesher.upToDate(m_seconds);
        }
        if (sceneRaysWanted) {
            m_sceneRays.update(rub, sceneInstances);
            if (!m_traceAlbedoFile.isEmpty() && !m_traceAlbedoDone)
                m_traceAlbedo.prepare(rub, viewProj, eye, m_pixelSize);
        }
        if (traced) {
            // Starts over when the instances (meshes, matrices, materials), the lights or the
            // environment change.
            for (const RayScene::Instance &inst : sceneInstances) {
                tracedHash = qHash(quintptr(inst.mesh.get()), tracedHash) ^ qHash(inst.submesh);
                tracedHash ^= qHashBits(inst.model.constData(), 16 * sizeof(float), tracedHash);
                const float m[] = { inst.attenuationColor.x(), inst.attenuationColor.y(), inst.attenuationColor.z(), inst.ior,
                                    inst.transmission, inst.attenuationDistance, inst.dispersion, inst.roughness,
                                    inst.baseColor.x(), inst.baseColor.y(), inst.baseColor.z(), inst.metallic,
                                    inst.emission.x(), inst.emission.y(), inst.emission.z() };
                tracedHash ^= qHashBits(m, sizeof(m), tracedHash);
            }
            PathTracer::Inputs in;
            in.lights = m_lightsUbuf.get();
            in.environment = m_envUbuf.get();
            in.environmentMap = m_ibl.environment();
            in.cubeSampler = m_ibl.cubeSampler();
            in.environmentDistribution = m_ibl.distribution();
            in.spectralCie = m_spectral.cie();
            in.spectralTable = m_spectral.table();
            in.spectralSampler = m_spectral.sampler();
            m_pathTracer.setInputs(in);
            m_pathTracer.setProgressiveDenoise(m_interactive && m_view.tracedDenoise);
            // Image renders: several samples a frame (the frame's own work shared by them); the
            // viewport one, so it stays responsive.
            m_pathTracer.setSamplesPerFrame(m_interactive ? 1 : PathTracer::MaxSamplesPerFrame);
            // The photons aim at a sphere around every transmissive instance (their world bounds).
            PhotonMap::Settings photons;
            photons.photons = m_view.tracedPhotons;
            photons.radius = m_view.tracedPhotonRadius;
            QVector3D lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
            for (const RayScene::Instance &inst : sceneInstances) {
                if (inst.transmission <= 0.0f || !inst.mesh)
                    continue;
                const QVector3D &a = inst.mesh->boundsMin, &b = inst.mesh->boundsMax;
                for (int c = 0; c < 8; ++c) {
                    const QVector3D p = inst.model.map(QVector3D(c & 1 ? b.x() : a.x(), c & 2 ? b.y() : a.y(),
                                                                 c & 4 ? b.z() : a.z()));
                    lo = QVector3D(qMin(lo.x(), p.x()), qMin(lo.y(), p.y()), qMin(lo.z(), p.z()));
                    hi = QVector3D(qMax(hi.x(), p.x()), qMax(hi.y(), p.y()), qMax(hi.z(), p.z()));
                }
            }
            if (lo.x() <= hi.x()) {
                photons.target = 0.5f * (lo + hi);
                photons.targetRadius = 0.5f * (hi - lo).length();
            }
            m_pathTracer.setHold(m_liquidHold);
            m_pathTracer.prepare(rub, viewProj, eye, m_pixelSize, tracedHash, m_view.tracedSamples, m_view.tracedClamp,
                                 m_view.tracedFilterGlossy, photons);
        }
    }

    // --- Overlay ---
    const quint32 overlayCount = quint32(m_overlay.size());
    if (overlayCount > 0) {
        const quint32 bytes = overlayCount * kOverlayVertexSize;
        if (!m_overlayVbuf || m_overlayVbuf->size() < bytes) {
            m_overlayVbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer, qMax(bytes * 2, 4096u)));
            m_overlayVbuf->create();
        }
        rub->updateDynamicBuffer(m_overlayVbuf.get(), 0, bytes, m_overlay.data());
        const float p[4] = { m_pixelSize.width() / m_overlayScale, m_pixelSize.height() / m_overlayScale,
                             m_rhi->isYUpInNDC() ? 1.0f : 0.0f, 0.0f };
        rub->updateDynamicBuffer(m_overlayUbuf.get(), 0, 16, p);
    }

    // --- Post-processing: the scene camera's effects, in Rendered shading ---
    bool post = false;
    if (scene && m_view.post && (m_view.shading == Shading::Rendered || traced) && m_view.debug == DebugView::None) {
        const Entity *cam = scene->sceneCamera();
        if (cam && cam->postProcess && cam->postProcess->enabled) {
            PostProcessor::Frame frame;
            frame.settings = *cam->postProcess;
            frame.nearPlane = camera.nearPlane;
            frame.farPlane = camera.farPlane;
            frame.fieldOfView = camera.fieldOfView;
            frame.seconds = m_seconds;
            m_post.prepare(rub, frame);
            post = m_post.passCount() > 0;
        }
    }
    const int ldrPasses = post ? m_post.ldrPassCount() : 0;

    // --- Display uniforms: x = exposure (EV), y = tonemapper index, z = linear output, w free ---
    {
        const float p[4] = { dataView ? 0.0f : m_exposure, dataView ? 0.0f : float(m_tonemapper),
                             m_linearOutput ? 1.0f : 0.0f, 0.0f };
        rub->updateDynamicBuffer(m_displayUbuf.get(), 0, 16, p);
    }

    // --- Blur uniforms ---
    {
        const float down[4] = { 1.0f / m_pixelSize.width(), 1.0f / m_pixelSize.height(), 0, 0 };
        rub->updateDynamicBuffer(m_downUbuf.get(), 0, 16, down);
        const float tx = 1.0f / blurSize.width();
        const float ty = 1.0f / blurSize.height();
        for (int i = 0; i < 4; ++i) {
            const float p[4] = { (i % 2 == 0) ? tx : 0.0f, (i % 2 == 0) ? 0.0f : ty, kBlurRadius, 0 };
            rub->updateDynamicBuffer(m_blurUbufs[i].get(), 0, 16, p);
        }
    }

    // --- Composite uniforms: glass rectangles ---
    {
        float data[kCompositeUbufSize / 4] = {};
        for (int i = 0; i < m_glassRects.size(); ++i) {
            const QRectF &r = m_glassRects[i];
            float *rect = data + 8 + i * 4;
            rect[0] = float(r.x());
            rect[1] = float(r.y());
            rect[2] = float(r.width());
            rect[3] = float(r.height());
        }
        data[0] = float(m_glassRects.size());
        data[1] = m_glassRadius;
        data[2] = m_rhi->isYUpInFramebuffer() ? 1.0f : 0.0f;
        data[4] = float(m_pixelSize.width());
        data[5] = float(m_pixelSize.height());
        rub->updateDynamicBuffer(m_compositeUbuf.get(), 0, kCompositeUbufSize, data);
    }

    const QRhiViewport fullViewport(0, 0, float(m_pixelSize.width()), float(m_pixelSize.height()));
    auto fullscreen = [cb](QRhiGraphicsPipeline *pipe, QRhiShaderResourceBindings *srb, const QSize &s) {
        cb->setGraphicsPipeline(pipe);
        cb->setViewport({ 0, 0, float(s.width()), float(s.height()) });
        cb->setShaderResources(srb);
        cb->draw(3);
    };
    auto drawMesh = [&](QRhiGraphicsPipeline *pipe, QRhiShaderResourceBindings *srb, GpuMesh *mesh,
                        quint32 firstIndex, quint32 indexCount) {
        cb->setGraphicsPipeline(pipe);
        cb->setViewport(fullViewport);
        cb->setShaderResources(srb);
        const QRhiCommandBuffer::VertexInput vin(mesh->vertices.get(), 0);
        cb->setVertexInput(0, 1, &vin, mesh->indices.get(), 0, QRhiCommandBuffer::IndexUInt32);
        cb->drawIndexed(indexCount, 1, firstIndex);
    };
    const QColor black(Qt::black);

    // Stats: grid + display + downsample + 4 blur + composite = 8 fullscreen draws in 8 passes,
    // plus the shadow atlases.
    m_stats = {};
    m_stats.meshes = int(draws.size());
    m_stats.textures = boundTextures;
    m_stats.renderPasses = 8 + m_shadows.passCount() + m_caustics.passCount() + iblPasses + (post ? m_post.passCount() : 0);
    m_stats.drawCalls = 8 + iblPasses + (overlayCount > 0 ? 1 : 0) + (showBackground ? 1 : 0) + (post ? m_post.passCount() : 0);
    for (const SurfaceDraw &s : surfaces) {
        m_stats.drawCalls += 1;
        m_stats.triangles += s.indexCount / 3;
    }
    for (const Draw &d : draws) {
        if (d.selected) { // the outline draws the mesh again
            m_stats.drawCalls += 1;
            m_stats.triangles += d.mesh->indexCount / 3;
        }
    }
    for (const ShadowMaps::Caster &c : casters) { // once per shadow map tile
        m_stats.drawCalls += m_shadows.viewCount();
        m_stats.triangles += quint64(c.indexCount / 3) * quint64(m_shadows.viewCount());
    }

    // 0. Particles up to the scene time (compute; drawn in the scene pass), then the shadow
    //    atlases (every mesh's depth from each shadowed light), translucency map
    const bool particles = !wireOnly && !dataView;
    m_particles.simulate(cb, particles ? scene : nullptr, m_seconds);
    if (traced) {
        // The liquid particles read back for the traced render's liquid mesh (after the step
        // that made them).
        QRhiResourceUpdateBatch *readback = m_rhi->nextResourceUpdateBatch();
        m_liquidMesher.request(readback, particles ? m_particles.liquids() : std::vector<ParticleSystem::LiquidEmitter>(),
                               m_seconds, !m_particles.pending(), m_particles.changeCount());
        cb->resourceUpdate(readback);
    }
    {
        const QVector4D back = camera.view().row(2); // the view's +Z: from the scene toward the eye
        m_particles.sort(cb, eye, -back.toVector3D().normalized());
    }
    m_particles.prepareDraw(rub, m_rhi->clipSpaceCorrMatrix() * viewProj, camera.view(), eye, m_pixelSize, m_seconds);
    {
        // The liquids: their surface's passes (LiquidRenderer), then their material.
        m_liquids.setSceneDistance(m_distanceTex.get());
        LiquidRenderer::Camera c;
        c.view = camera.view();
        c.projection = camera.projection(aspect);
        c.eye = eye;
        c.nearPlane = camera.nearPlane;
        c.farPlane = camera.farPlane;
        m_liquids.prepare(rub, particles ? m_particles.liquids() : std::vector<ParticleSystem::LiquidEmitter>(), c);
        m_liquidPipe = nullptr;
        if (m_liquids.active()) {
            // The scene material on the surface, or plain water: compiled when its graph
            // changes, its values and textures as a mesh slot's (an identity model).
            const MaterialId id = MaterialId(m_liquids.liquid().material);
            const Material *mat = scene ? scene->material(id) : nullptr;
            const NodeGraph &graph = mat ? mat->graph : waterGraph();
            if (graph != m_liquidGraph || m_liquidCompiled.code.isEmpty()) {
                m_liquidGraph = graph;
                m_liquidCompiled = MaterialCompiler::compile(graph, NodeLibrary::instance());
            }
            QString error = m_liquidCompiled.error;
            if (m_liquidCompiled.ok()) {
                float data[kEntityUbufSize / 4] = {};
                float *v = putMat4(data, m_rhi->clipSpaceCorrMatrix() * viewProj);
                v = putMat4(v, QMatrix4x4());
                v = putMat4(v, QMatrix4x4());
                v = putLinearColor(v, QColor(Qt::white), 1.0f);
                v = putLinearColor(v, kOutlineColor, 0.0f);
                v[0] = float(m_pixelSize.width());
                v[1] = float(m_pixelSize.height());
                v[3] = m_seconds;
                v += 4;
                v[0] = eye.x(); v[1] = eye.y(); v[2] = eye.z();
                TextureSet textures = fallbackTextures();
                putMaterialValues(data, m_liquidCompiled, m_liquidGraph, textures);
                v = data + kEntityMaterialOffset / 4;
                v[0] = 0.5f; // the entity's roughness and metallic (unused with a node material)
                v[1] = 0.0f;
                v[3] = float(int(mat ? mat->alphaMode : AlphaMode::Blend));
                if (!m_liquidUniforms) {
                    m_liquidUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kEntityUbufSize));
                    m_liquidUniforms->create();
                }
                rub->updateDynamicBuffer(m_liquidUniforms.get(), 0, kEntityUbufSize, data);
                if (!m_liquidSrb || textures != m_liquidTextures) {
                    if (!m_liquidSrb)
                        m_liquidSrb.reset(m_rhi->newShaderResourceBindings());
                    QList<QRhiShaderResourceBinding> b = meshBindings(m_liquidUniforms.get(), textures);
                    b.append(m_liquids.shadeBindings());
                    m_liquidSrb->setBindings(b.cbegin(), b.cend());
                    m_liquidSrb->create();
                    m_liquidTextures = textures;
                }
                m_liquidPipe = liquidPipeline(materialShader(m_liquidCompiled.code), m_liquidCompiled.code, &error);
            }
            if (!error.isEmpty() && mat) {
                QString &e = errors[id];
                if (!e.contains(QStringLiteral("Liquid: ")))
                    e += (e.isEmpty() ? QString() : QStringLiteral("\n")) + QStringLiteral("Liquid: ") + error;
            }
        }
    }
    if (errors != m_materialErrors) {
        m_materialErrors = errors;
        m_materialErrorsChanged = true;
    }
    m_stats.emitters = m_particles.emitterCount();
    m_stats.particles = m_particles.particleCount();
    m_stats.particleSteps = m_particles.stepsLastFrame();
    m_stats.drawCalls += m_stats.emitters;

    // Fluids up to the scene time (compute), lit by the main light: the first directional one.
    m_fluids.simulate(cb, particles ? scene : nullptr, m_seconds, &m_particles); // after the particles: To Smoke
    {
        // The scene's first directional light; with no lights at all, the default sun (as for
        // the meshes); point lights only: no main light.
        QVector3D lightDir = QVector3D(-0.45f, -0.8f, -0.35f).normalized(), lightColor(3.0f, 3.0f, 3.0f);
        bool hasLight = sceneLights;
        bool anyLight = false;
        bool sun = false;
        for (const Entity &e : scene ? scene->entities() : std::vector<Entity>()) {
            if (!e.light || !e.light->enabled)
                continue;
            anyLight = true;
            if (!sun && e.light->type == Light::Directional) {
                lightDir = Light::direction(e.transform);
                float c[4];
                putLinearColor(c, e.light->color, 1.0f);
                lightColor = QVector3D(c[0], c[1], c[2]) * e.light->intensity;
                sun = true;
            }
        }
        if (anyLight && !sun)
            hasLight = false;
        // Its index in the lights buffer, for its shadows: the first directional one there too.
        int shadowLight = -1;
        for (const ShadowMaps::Light &l : shadowLights) {
            if (!l.point) {
                shadowLight = l.lightIndex;
                break;
            }
        }
        m_fluids.prepareDraw(rub, m_rhi->clipSpaceCorrMatrix() * viewProj, eye, lightDir.normalized(), lightColor, hasLight,
                             shadowLight, m_pixelSize, m_seconds);
    }
    // The traced render reads them too (trace_volumes.glsl): the fields simulated just now.
    if (traced) {
        std::vector<PathTracer::Volume> volumes;
        for (const FluidSystem::TracedVolume &t : m_fluids.tracedVolumes(PathTracer::MaxVolumes)) {
            PathTracer::Volume v;
            v.fields = t.density;
            v.model = t.model;
            v.nx = t.nx;
            v.ny = t.ny;
            v.nz = t.nz;
            v.voxelSize = t.voxelSize;
            v.density = t.settings.density;
            v.emission = t.settings.emission;
            v.anisotropy = t.settings.anisotropy;
            v.color = t.color;
            v.extinction = t.extinction;
            v.emissionColor = t.emissionColor;
            v.fire = FluidSystem::fireUniform(t.settings);
            v.revision = t.revision;
            v.step = t.step;
            v.rest[0] = t.rest[0];
            v.rest[1] = t.rest[1];
            v.detail = t.detail;
            v.restWeight = t.restWeight;
            v.detailFrequency = t.detailFrequency;
            volumes.push_back(v);
        }
        m_pathTracer.setVolumes(rub, volumes, m_fluids.pending());
    }
    // Their shadows, in every tile of the translucency map (drawn by m_shadows.render() below).
    m_fluids.prepareShadows(rub, m_shadows.translucentViews());
    m_stats.drawCalls += m_fluids.shadowDrawCount();
    m_stats.fluids = m_fluids.volumeCount();
    m_stats.voxels = m_fluids.voxelCount();
    m_stats.fluidSteps = m_fluids.stepsLastFrame();
    m_stats.fluidCache = m_fluids.cacheBytes();
    if (traced && m_liquidMesher.mesh()) {
        const LiquidMesher::Stats ls = m_liquidMesher.stats();
        m_stats.liquidDrops = ls.drops;
        m_stats.liquidGrid[0] = ls.gridX;
        m_stats.liquidGrid[1] = ls.gridY;
        m_stats.liquidGrid[2] = ls.gridZ;
        m_stats.liquidTriangles = ls.triangles;
        m_stats.liquidMs = ls.milliseconds;
        m_stats.liquidCached = ls.cached;
        m_stats.liquidCache = LiquidMesher::cacheBytes();
        m_stats.liquidCacheMeshes = LiquidMesher::cacheMeshes();
    }
    m_stats.drawCalls += m_stats.fluids;
    const bool particlePass = !traced && (m_stats.emitters > 0 || m_stats.fluids > 0 || m_liquids.active());
    // Blend surfaces refract the opaque scene: it's copied (and its depth turned into view
    // depth) before they're drawn.
    const bool refraction = !traced && !wireOnly && std::any_of(surfaces.begin(), surfaces.end(),
                                                     [](const SurfaceDraw &s) { return s.blend; });
    const bool distancePass = (particlePass || refraction) && m_distancePipe;
    if (distancePass) {
        const float planes[4] = { camera.nearPlane, camera.farPlane, 0.0f, 0.0f };
        rub->updateDynamicBuffer(m_distanceUbuf.get(), 0, 16, planes);
        m_stats.drawCalls += 1;
    }
    m_stats.renderPasses += (particlePass ? 1 : 0) + (distancePass ? 1 : 0) + (refraction ? 2 : 0) + m_liquids.passCount();
    if (refraction)
        m_stats.drawCalls += int(backFaces.size());
    {
        // mesh.frag's sceneViewProj and sceneInfo (lights block).
        float data[20];
        float *v = putMat4(data, m_rhi->clipSpaceCorrMatrix() * viewProj);
        v[0] = m_rhi->isYUpInNDC() == m_rhi->isYUpInFramebuffer() ? 1.0f : -1.0f;
        // sceneColor and sceneDistance hold this frame for the blend meshes (refraction) and for
        // the liquids (copied before their composite; the distance pass runs for them too).
        const bool sceneCopied = refraction || m_liquids.active();
        v[1] = sceneCopied ? 1.0f : 0.0f;
        v[2] = sceneCopied && distancePass ? 1.0f : 0.0f;
        v[3] = float(m_rhi->mipLevelsForSize(m_pixelSize) - 1);
        rub->updateDynamicBuffer(m_lightsUbuf.get(), kLightsSceneOffset, sizeof(data), data);
    }
    // The fluid volumes' shadows in a pass of their own, only when there are some (it costs a
    // copy of the translucency map: the glass map the volumes read).
    std::function<void(QRhiCommandBuffer *)> fluidShadows;
    if (m_fluids.shadowDrawCount() > 0)
        fluidShadows = [this](QRhiCommandBuffer *c) { m_fluids.drawShadows(c); };
    m_shadows.render(cb, rub, casters, fluidShadows);
    // The light through glass, from the lights with caustics (after the shadows: nothing reads
    // the maps in between).
    m_caustics.render(cb, causticReceivers, glassBacks, glassFronts);
    if (sceneRaysWanted && !m_traceAlbedoFile.isEmpty() && !m_traceAlbedoDone) {
        m_traceAlbedo.render(cb, m_traceAlbedoFile);
        m_traceAlbedoDone = true;
    }
    if (traced)
        m_pathTracer.render(cb); // this frame's sample
    m_stats.drawCalls += m_caustics.viewCount() * int(causticReceivers.size() + glassBacks.size() + glassFronts.size() + 2);

    // 1. Scene (HDR, linear): environment and grid as background (no depth), opaque meshes,
    //    see-through ones far to near, selection outline
    std::stable_sort(surfaces.begin(), surfaces.end(), [](const SurfaceDraw &a, const SurfaceDraw &b) {
        if (a.blend != b.blend)
            return !a.blend;
        return a.blend && a.distance2 > b.distance2;
    });
    cb->beginPass(m_sceneRt.get(), black, { 1.0f, 0 });
    if (traced)
        m_pathTracer.resolve(cb); // the traced image instead of the rasterized scene
    if (showBackground && !traced)
        fullscreen(m_backgroundPipe.get(), m_backgroundSrb.get(), m_pixelSize);
    if (!traced)
        fullscreen(m_gridPipe.get(), m_gridSrb.get(), m_pixelSize);
    if (!wireOnly && !traced) {
        for (const SurfaceDraw &s : surfaces) {
            if (refraction && s.blend)
                break; // sorted: the blend ones are last
            drawMesh(s.pipe, s.srb, s.mesh, s.firstIndex, s.indexCount);
        }
    }
    if (refraction) {
        // What the blend surfaces refract: the opaque scene's view depth, its color with mips,
        // and the far side of the closed blend meshes. Then the scene again, kept.
        cb->endPass();
        if (distancePass) {
            cb->beginPass(m_distanceRt.get(), black, { 1.0f, 0 });
            fullscreen(m_distancePipe.get(), m_distanceSrb.get(), m_pixelSize);
            cb->endPass();
        }
        QRhiResourceUpdateBatch *copy = m_rhi->nextResourceUpdateBatch();
        copy->copyTexture(m_sceneColorTex.get(), m_sceneTex.get());
        copy->generateMips(m_sceneColorTex.get());
        cb->resourceUpdate(copy);
        cb->beginPass(m_backFaceRt.get(), QColor::fromRgbF(0, 0, 0, 0), { 1.0f, 0 });
        for (const BackFaceDraw &b : backFaces)
            drawMesh(m_backFacePipes[b.mirrored ? 1 : 0].get(), b.srb, b.mesh, b.firstIndex, b.indexCount);
        cb->endPass();
        cb->beginPass(m_sceneKeepRt.get(), black, { 1.0f, 0 });
        for (const SurfaceDraw &s : surfaces) {
            if (s.blend)
                drawMesh(s.pipe, s.srb, s.mesh, s.firstIndex, s.indexCount);
        }
    }
    QRhiGraphicsPipeline *wirePipe = wireOnly ? m_wirePipe.get() : m_view.wireOverlay ? m_wireOverPipe.get() : nullptr;
    if (wirePipe) {
        for (const Draw &d : draws)
            drawMesh(wirePipe, d.outlineSrb, d.mesh, 0, d.mesh->indexCount);
    }
    for (const Draw &d : draws) {
        if (d.selected)
            drawMesh(m_outlinePipe.get(), d.outlineSrb, d.mesh, 0, d.mesh->indexCount);
    }
    cb->endPass();

    //    Particles: the scene's view depth first (soft particles read it), then the scene
    //    again without clearing it, the particles depth tested against the meshes.
    if (particlePass) {
        if (distancePass && !refraction) { // with refraction it's done already (blend surfaces write no depth)
            cb->beginPass(m_distanceRt.get(), black, { 1.0f, 0 });
            fullscreen(m_distancePipe.get(), m_distanceSrb.get(), m_pixelSize);
            cb->endPass();
        }
        if (m_liquids.active()) {
            // Liquids: their surface (depth, thickness, smoothing), then what they refract (the
            // scene so far, see-through meshes included, with mips), composited first in the pass.
            m_liquids.render(cb);
            QRhiResourceUpdateBatch *copy = m_rhi->nextResourceUpdateBatch();
            copy->copyTexture(m_sceneColorTex.get(), m_sceneTex.get());
            copy->generateMips(m_sceneColorTex.get());
            cb->resourceUpdate(copy);
        }
        cb->beginPass(m_sceneKeepRt.get(), black, { 1.0f, 0 });
        m_liquids.shade(cb, m_liquidPipe, m_liquidSrb.get());
        m_fluids.draw(cb, fullViewport);
        m_particles.draw(cb, fullViewport);
        cb->endPass();
    }

    //    Post: HDR effects (depth of field, bloom) on the scene
    QRhiTexture *hdr = post ? m_post.renderHdr(cb, m_sceneTex.get()) : m_sceneTex.get();
    QRhiShaderResourceBindings *displaySrb = hdr == m_sceneTex.get() ? m_displaySrb.get()
        : hdr == m_post.hdrTexture(0)                                 ? m_displayPostSrbs[0].get()
                                                                      : m_displayPostSrbs[1].get();

    // 2. Display (8 bit, sRGB): scene converted for the screen, the display effects, then the
    //    overlay (gizmo) on top. The display effects ping-pong with the post target so that
    //    the last one (or the display pass itself) writes the display image.
    auto drawOverlay = [&] {
        if (overlayCount == 0)
            return;
        cb->setGraphicsPipeline(m_overlayPipe.get());
        cb->setViewport(fullViewport);
        cb->setShaderResources(m_overlaySrb.get());
        const QRhiCommandBuffer::VertexInput vin(m_overlayVbuf.get(), 0);
        cb->setVertexInput(0, 1, &vin);
        cb->draw(overlayCount);
    };
    // Target of the step that has `remaining` display effects after it.
    auto ldrStep = [&](int remaining) -> std::pair<QRhiTextureRenderTarget *, QRhiTexture *> {
        if (remaining % 2 == 0)
            return { m_displayRt.get(), m_displayTex.get() };
        return { m_post.ldrTarget(), m_post.ldrTexture() };
    };
    auto [displayTarget, displayed] = ldrStep(ldrPasses);
    cb->beginPass(displayTarget, black, { 1.0f, 0 });
    fullscreen(m_displayPipe.get(), displaySrb, m_pixelSize);
    if (ldrPasses == 0)
        drawOverlay();
    cb->endPass();
    for (int i = 0; i < ldrPasses; ++i) {
        const auto [target, texture] = ldrStep(ldrPasses - 1 - i);
        cb->beginPass(target, black, { 1.0f, 0 });
        m_post.drawLdr(cb, i, displayed, m_pixelSize);
        if (i == ldrPasses - 1)
            drawOverlay();
        cb->endPass();
        displayed = texture;
    }

    // 3. Blur of the display image: downsample into A, then H (A->B), V (B->A), twice
    cb->beginPass(m_blurARt.get(), black, { 1.0f, 0 });
    fullscreen(m_downPipe.get(), m_downSrb.get(), blurSize);
    cb->endPass();
    for (int i = 0; i < 4; ++i) {
        cb->beginPass((i % 2 == 0) ? m_blurBRt.get() : m_blurARt.get(), black, { 1.0f, 0 });
        fullscreen(m_blurPipe.get(), m_blurSrbs[i].get(), blurSize);
        cb->endPass();
    }

    // 4. Final image: display image + blurred copy inside the glass rectangles
    cb->beginPass(target, black, { 1.0f, 0 });
    fullscreen(m_compositePipe.get(), m_compositeSrb.get(), m_pixelSize);
    cb->endPass();
}
