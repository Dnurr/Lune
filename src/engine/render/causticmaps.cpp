#include "causticmaps.h"
#include "rayscene.h"
#include "shadernames.h"
#include "spectraltables.h"

#include "engine/scene/mesh.h"

#include <QFile>
#include <QFloat16>
#include <rhi/qrhi.h>

#include <cmath>
#include <cstddef>
#include <cstring>

namespace
{
// One view (binding ViewBinding of the geometry passes, binding 1 of the photon pass), std140.
// The geometry passes see only its start, laid out like shadow_material.vert's block: the
// clip matrix, then (forward, dot(eye, forward)).
constexpr int kViewClip = 0;      // mat4  world -> clip space (corrected)
constexpr int kViewForward = 16;  // vec4  xyz forward (unit), w dot(eye, forward)
constexpr int kViewToUv = 20;     // mat4  world -> atlas uv (divide by w)
constexpr int kViewEye = 36;      // vec4  xyz eye, w 1 point light / 0 directional
constexpr int kViewRegion = 40;   // vec4  region in atlas texels: xy origin, zw size
constexpr int kViewAtlas = 44;    // vec4  xy atlas size in texels, zw 1 / size
constexpr int kViewOptions = 48;  // vec4  x: 1 the photons take the glass's absorption, 0 the traced shadows do
constexpr int kViewFloats = 52;
constexpr quint32 kViewSize = kViewFloats * 4;

// causticBuf of mesh.frag (binding UniformBinding), std140. Offsets in floats.
constexpr int kMeshSlot = 0;                                       // ivec4[2]: lights[i] -> view (-1 none)
constexpr int kMeshToUv = kMeshSlot + 8;                           // mat4[MaxViews]
constexpr int kMeshForward = kMeshToUv + 16 * CausticMaps::MaxViews; // vec4[MaxViews]
constexpr int kMeshRegion = kMeshForward + 4 * CausticMaps::MaxViews; // vec4[MaxViews]: uv rect, xy min zw max
constexpr int kMeshInfo = kMeshRegion + 4 * CausticMaps::MaxViews;  // vec4: x views, yz texel size (uv), w traced
constexpr int kMeshFloats = kMeshInfo + 4;
static_assert(CausticMaps::MaxLights == 8, "causticSlot holds 8 lights in two ivec4");

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("CausticMaps: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

void putMat4(float *dst, const QMatrix4x4 &m)
{
    std::memcpy(dst, m.constData(), 16 * sizeof(float)); // column-major, as std140 mat4
}

QRhiVertexInputLayout meshInput()
{
    // Everything shadow_material.vert reads (like mesh.vert).
    QRhiVertexInputLayout input;
    input.setBindings({ { quint32(sizeof(MeshVertex)) } });
    input.setAttributes({ { 0, 0, QRhiVertexInputAttribute::Float3, quint32(offsetof(MeshVertex, position)) },
                          { 0, 1, QRhiVertexInputAttribute::Float3, quint32(offsetof(MeshVertex, normal)) },
                          { 0, 2, QRhiVertexInputAttribute::Float2, quint32(offsetof(MeshVertex, uv)) },
                          { 0, 3, QRhiVertexInputAttribute::Float4, quint32(offsetof(MeshVertex, tangent)) } });
    return input;
}

// Any unit vector perpendicular to `v`.
QVector3D perpendicular(const QVector3D &v)
{
    const QVector3D axis = std::abs(v.y()) < 0.9f ? QVector3D(0, 1, 0) : QVector3D(1, 0, 0);
    return QVector3D::crossProduct(axis, v).normalized();
}
} // namespace

CausticMaps::CausticMaps() = default;
CausticMaps::~CausticMaps() = default;

void CausticMaps::initialize(QRhi *rhi)
{
    m_rhi = rhi;
    m_viewStride = quint32(m_rhi->ubufAligned(int(kViewSize)));
    // One entry per view, and one for the camera (the positions pass).
    m_viewUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, m_viewStride * (MaxViews + 1)));
    m_viewUbuf->create();
    m_meshUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kMeshFloats * 4));
    m_meshUbuf->create();
    m_layoutUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 1024));
    m_layoutUbuf->create();
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();

    const QSize atlas(MaxViews * Resolution, Resolution);
    const bool float32 = m_rhi->isTextureFormatSupported(QRhiTexture::RGBA32F, QRhiTexture::RenderTarget);
    const QRhiTexture::Format precise = float32 ? QRhiTexture::RGBA32F : QRhiTexture::RGBA16F;
    auto target = [&](QRhiTexture::Format format, const char *name) {
        std::unique_ptr<QRhiTexture> t(m_rhi->newTexture(format, atlas, 1, QRhiTexture::RenderTarget));
        t->setName(name);
        t->create();
        return t;
    };
    m_receiver = target(precise, "Caustics receivers");
    m_back = target(precise, "Caustics glass back");
    m_front0 = target(precise, "Caustics glass front 0");
    m_front1 = target(QRhiTexture::RGBA16F, "Caustics glass front 1");
    m_front2 = target(QRhiTexture::RGBA16F, "Caustics glass front 2");
    m_front3 = target(QRhiTexture::RGBA16F, "Caustics glass front 3");
    // Written by the trace pass, a compute shader (imageStore).
    auto storage = [&](QRhiTexture::Format format, const char *name) {
        std::unique_ptr<QRhiTexture> t(m_rhi->newTexture(format, atlas, 1, QRhiTexture::UsedWithLoadStore));
        t->setName(name);
        t->create();
        return t;
    };
    m_hit0 = storage(QRhiTexture::RGBA32F, "Caustics photon hits");
    m_hit1 = storage(QRhiTexture::RGBA16F, "Caustics photon weights");
    // Twice the resolution: a beam's quad lights the pixels whose centers it covers, which for a
    // quad of a few texels over- or under-counts by a pixel (a fine grid); the resolve averages
    // 2 x 2 of these.
    m_accum.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, atlas * AccumScale, 1, QRhiTexture::RenderTarget));
    m_accum->setName("Caustics accumulation");
    m_accum->create();
    // Filtered by mesh.frag (linear): half floats filter everywhere. MipMapped although only
    // level 0 is ever written or read: mesh.frag reads it through materialSampler, which
    // filters across mips, and on OpenGL a texture without mips read through a mipmapping
    // filter is incomplete: texelFetch then returns (0, 0, 0, 1), glass everywhere with no light.
    m_map.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, atlas, 1, QRhiTexture::RenderTarget | QRhiTexture::MipMapped));
    m_map->setName("Caustic map");
    m_map->create();
    m_depth.reset(m_rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, atlas));
    m_depth->create();

    auto colorTarget = [&](std::initializer_list<QRhiColorAttachment> colors, bool depth,
                           std::unique_ptr<QRhiTextureRenderTarget> &rt, std::unique_ptr<QRhiRenderPassDescriptor> &rp) {
        QRhiTextureRenderTargetDescription desc;
        desc.setColorAttachments(colors);
        if (depth)
            desc.setDepthStencilBuffer(m_depth.get());
        rt.reset(m_rhi->newTextureRenderTarget(desc));
        rp.reset(rt->newCompatibleRenderPassDescriptor());
        rt->setRenderPassDescriptor(rp.get());
        rt->create();
    };
    colorTarget({ QRhiColorAttachment(m_receiver.get()) }, true, m_receiverRt, m_receiverRp);
    colorTarget({ QRhiColorAttachment(m_back.get()) }, true, m_backRt, m_backRp);
    colorTarget({ QRhiColorAttachment(m_front0.get()), QRhiColorAttachment(m_front1.get()),
                  QRhiColorAttachment(m_front2.get()), QRhiColorAttachment(m_front3.get()) },
                true, m_frontRt, m_frontRp);
    colorTarget({ QRhiColorAttachment(m_accum.get()) }, false, m_accumRt, m_accumRp);
    colorTarget({ QRhiColorAttachment(m_map.get()) }, false, m_mapRt, m_mapRp);

    using B = QRhiShaderResourceBinding;
    const auto stages = B::VertexStage | B::FragmentStage;
    m_casterLayout.reset(m_rhi->newShaderResourceBindings());
    m_casterLayout->setBindings({ B::uniformBuffer(0, stages, m_layoutUbuf.get()),
                                  B::uniformBufferWithDynamicOffset(ViewBinding, stages, m_viewUbuf.get(), kViewSize) });
    m_casterLayout->create();

    // The traced glass shadows: screen-sized maps, 1 x 1 until resize().
    m_shadowUbuf.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 80));
    m_shadowUbuf->create();
    m_positions.reset(m_rhi->newTexture(precise, QSize(1, 1), 1, QRhiTexture::RenderTarget));
    m_positions->setName("Caustics scene positions");
    m_positions->create();
    m_positionsDepth.reset(m_rhi->newRenderBuffer(QRhiRenderBuffer::DepthStencil, QSize(1, 1)));
    m_positionsDepth->create();
    // Two views side by side (see resize()); half floats: the transmitted light, filtered by nothing.
    // MipMapped (only level 0 used) for OpenGL, as the caustic map: read through materialSampler.
    m_glassShadow.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(MaxViews, 1), 1,
                                          QRhiTexture::UsedWithLoadStore | QRhiTexture::MipMapped));
    m_glassShadow->setName("Glass shadows");
    m_glassShadow->create();
    m_glassShadowTraced.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, QSize(MaxViews, 1), 1, QRhiTexture::UsedWithLoadStore));
    m_glassShadowTraced->setName("Glass shadows (traced, 1 / ShadowScale)");
    m_glassShadowTraced->create();
    {
        QRhiTextureRenderTargetDescription desc({ QRhiColorAttachment(m_positions.get()) });
        desc.setDepthStencilBuffer(m_positionsDepth.get());
        m_positionsRt.reset(m_rhi->newTextureRenderTarget(desc));
        m_positionsRp.reset(m_positionsRt->newCompatibleRenderPassDescriptor());
        m_positionsRt->setRenderPassDescriptor(m_positionsRp.get());
        m_positionsRt->create();
    }
    m_shadowSrb.reset(m_rhi->newShaderResourceBindings());
    m_upsampleSrb.reset(m_rhi->newShaderResourceBindings());
    m_shadowGeneration = ~quint64(0);
    updateShadowBindings();
    m_traceSrb.reset(m_rhi->newShaderResourceBindings());
    m_traceGeneration = ~quint64(0);
    updateTraceBindings(); // with the ray scene's buffers, when it has some
    m_beamSrb.reset(m_rhi->newShaderResourceBindings());
    m_beamSrb->setBindings({ B::uniformBufferWithDynamicOffset(1, B::VertexStage, m_viewUbuf.get(), kViewSize),
                             B::sampledTexture(2, B::VertexStage, m_hit0.get(), m_nearest.get()),
                             B::sampledTexture(3, B::VertexStage, m_hit1.get(), m_nearest.get()) });
    m_beamSrb->create();
    m_resolveSrb.reset(m_rhi->newShaderResourceBindings());
    m_resolveSrb->setBindings({ B::sampledTexture(0, B::FragmentStage, m_accum.get(), m_nearest.get()),
                                B::sampledTexture(1, B::FragmentStage, m_front0.get(), m_nearest.get()) });
    m_resolveSrb->create();

    m_geometryVs = loadShader(QStringLiteral("shadow_material.vert"));
    createPipelines();
    m_cleared = false;
    m_views.clear();
    m_pixelSize = QSize(); // the screen-sized maps are 1 x 1 again: resize() makes them
}

void CausticMaps::createPipelines()
{
    for (int mirrored = 0; mirrored < 2; ++mirrored) {
        // Receivers: every opaque surface, two-sided (the nearest per texel).
        std::unique_ptr<QRhiGraphicsPipeline> r(m_rhi->newGraphicsPipeline());
        r->setShaderStages({ { QRhiShaderStage::Vertex, m_geometryVs },
                             { QRhiShaderStage::Fragment, loadShader(QStringLiteral("caustic_receiver.frag")) } });
        r->setVertexInputLayout(meshInput());
        r->setShaderResourceBindings(m_casterLayout.get());
        r->setRenderPassDescriptor(m_receiverRp.get());
        r->setCullMode(QRhiGraphicsPipeline::None);
        r->setDepthTest(true);
        r->setDepthWrite(true);
        r->create();
        m_receiverPipes[size_t(mirrored)] = std::move(r);

        // Glass back faces: front faces culled (a mirrored model matrix flips the winding).
        std::unique_ptr<QRhiGraphicsPipeline> b(m_rhi->newGraphicsPipeline());
        b->setShaderStages({ { QRhiShaderStage::Vertex, m_geometryVs },
                             { QRhiShaderStage::Fragment, loadShader(QStringLiteral("caustic_back.frag")) } });
        b->setVertexInputLayout(meshInput());
        b->setShaderResourceBindings(m_casterLayout.get());
        b->setRenderPassDescriptor(m_backRp.get());
        b->setCullMode(mirrored ? QRhiGraphicsPipeline::Back : QRhiGraphicsPipeline::Front);
        b->setDepthTest(true);
        b->setDepthWrite(true);
        b->create();
        m_backPipes[size_t(mirrored)] = std::move(b);
    }

    // Positions: the receivers from the camera (as the receivers pass, into the screen-sized map).
    m_positionsPipe.reset(m_rhi->newGraphicsPipeline());
    m_positionsPipe->setShaderStages({ { QRhiShaderStage::Vertex, m_geometryVs },
                                       { QRhiShaderStage::Fragment, loadShader(QStringLiteral("caustic_receiver.frag")) } });
    m_positionsPipe->setVertexInputLayout(meshInput());
    m_positionsPipe->setShaderResourceBindings(m_casterLayout.get());
    m_positionsPipe->setRenderPassDescriptor(m_positionsRp.get());
    m_positionsPipe->setCullMode(QRhiGraphicsPipeline::None);
    m_positionsPipe->setDepthTest(true);
    m_positionsPipe->setDepthWrite(true);
    m_positionsPipe->create();

    // Shadows: a compute shader, one invocation per pixel.
    m_shadowPipe.reset(m_rhi->newComputePipeline());
    m_shadowPipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("glass_shadow.comp")) });
    m_shadowPipe->setShaderResourceBindings(m_shadowSrb.get());
    if (!m_shadowPipe->create())
        qWarning("CausticMaps: the glass shadow pipeline (glass_shadow.comp) couldn't be created.");
    m_upsamplePipe.reset(m_rhi->newComputePipeline());
    m_upsamplePipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("glass_shadow_upsample.comp")) });
    m_upsamplePipe->setShaderResourceBindings(m_upsampleSrb.get());
    if (!m_upsamplePipe->create())
        qWarning("CausticMaps: the glass shadow upsampling pipeline (glass_shadow_upsample.comp) couldn't be created.");

    // Trace: a compute shader, one invocation per texel of a view.
    m_tracePipe.reset(m_rhi->newComputePipeline());
    m_tracePipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("caustic_trace.comp")) });
    m_tracePipe->setShaderResourceBindings(m_traceSrb.get());
    if (!m_tracePipe->create())
        qWarning("CausticMaps: the trace pipeline (caustic_trace.comp) couldn't be created.");

    // Beams: 6 vertices (two triangles) per cell of photons, no vertex buffer; added up.
    m_beamPipe.reset(m_rhi->newGraphicsPipeline());
    m_beamPipe->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("caustic_beam.vert")) },
                                  { QRhiShaderStage::Fragment, loadShader(QStringLiteral("caustic_beam.frag")) } });
    m_beamPipe->setShaderResourceBindings(m_beamSrb.get());
    m_beamPipe->setRenderPassDescriptor(m_accumRp.get());
    QRhiGraphicsPipeline::TargetBlend add;
    add.enable = true;
    add.srcColor = QRhiGraphicsPipeline::One;
    add.dstColor = QRhiGraphicsPipeline::One;
    add.srcAlpha = QRhiGraphicsPipeline::One;
    add.dstAlpha = QRhiGraphicsPipeline::One;
    m_beamPipe->setTargetBlends({ add });
    m_beamPipe->create();

    m_resolvePipe.reset(m_rhi->newGraphicsPipeline());
    m_resolvePipe->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("fullscreen.vert")) },
                                     { QRhiShaderStage::Fragment, loadShader(QStringLiteral("caustic_resolve.frag")) } });
    m_resolvePipe->setShaderResourceBindings(m_resolveSrb.get());
    m_resolvePipe->setRenderPassDescriptor(m_mapRp.get());
    m_resolvePipe->create();
}

void CausticMaps::release()
{
    m_receiverPipes = {};
    m_backPipes = {};
    m_tracePipe.reset();
    m_shadowPipe.reset();
    m_upsamplePipe.reset();
    m_positionsPipe.reset();
    m_shadowSrb.reset();
    m_upsampleSrb.reset();
    m_glassShadowTraced.reset();
    m_positionsRt.reset();
    m_positionsRp.reset();
    m_positionsDepth.reset();
    m_positions.reset();
    m_glassShadow.reset();
    m_shadowUbuf.reset();
    m_beamPipe.reset();
    m_resolvePipe.reset();
    m_casterLayout.reset();
    m_traceSrb.reset();
    m_beamSrb.reset();
    m_resolveSrb.reset();
    m_receiverRt.reset();
    m_backRt.reset();
    m_frontRt.reset();
    m_accumRt.reset();
    m_mapRt.reset();
    m_receiverRp.reset();
    m_backRp.reset();
    m_frontRp.reset();
    m_accumRp.reset();
    m_mapRp.reset();
    m_depth.reset();
    m_receiver.reset();
    m_back.reset();
    m_front0.reset();
    m_front1.reset();
    m_front2.reset();
    m_front3.reset();
    m_hit0.reset();
    m_hit1.reset();
    m_accum.reset();
    m_map.reset();
    m_nearest.reset();
    m_standIn.reset();
    m_viewUbuf.reset();
    m_meshUbuf.reset();
    m_layoutUbuf.reset();
    m_geometryVs = {};
    m_views.clear();
    m_rhi = nullptr;
}

void CausticMaps::resize(const QSize &pixelSize)
{
    if (!m_rhi || pixelSize.isEmpty() || pixelSize == m_pixelSize)
        return;
    m_pixelSize = pixelSize;
    m_positions->setPixelSize(pixelSize);
    m_positions->create();
    m_positionsDepth->setPixelSize(pixelSize);
    m_positionsDepth->create();
    m_glassShadow->setPixelSize(QSize(MaxViews * pixelSize.width(), pixelSize.height()));
    m_glassShadow->create();
    m_glassShadowTraced->setPixelSize(QSize(MaxViews * shadowSize().width(), shadowSize().height()));
    m_glassShadowTraced->create();
    m_positionsRt->create();
    m_shadowGeneration = ~quint64(0); // the textures were made again
}

void CausticMaps::updateShadowBindings()
{
    const quint64 generation = m_rays ? m_rays->generation() : 0;
    if (generation == m_shadowGeneration && m_shadowSrb->bindingCount() > 0)
        return;
    m_shadowGeneration = generation;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    if (!m_standIn) {
        m_standIn.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 256));
        m_standIn->create();
    }
    m_shadowSrb->setBindings({ B::uniformBuffer(0, cs, m_shadowUbuf.get()),
                               B::sampledTexture(1, cs, m_positions.get(), m_nearest.get()),
                               B::bufferLoad(8, cs, m_rays ? m_rays->nodes() : m_standIn.get()),
                               B::bufferLoad(9, cs, m_rays ? m_rays->vertices() : m_standIn.get()),
                               B::bufferLoad(10, cs, m_rays ? m_rays->triangles() : m_standIn.get()),
                               B::bufferLoad(11, cs, m_rays ? m_rays->instances() : m_standIn.get()),
                               B::imageStore(2, cs, m_glassShadowTraced.get(), 0),
                               // spectral.glsl's tables
                               B::texture(25, cs, m_spectral->cie()),
                               B::texture(26, cs, m_spectral->table()),
                               B::sampler(27, cs, m_spectral->sampler()) });
    m_shadowSrb->create();
    // images under 8 (OpenGL has 8 units)
    m_upsampleSrb->setBindings({ B::uniformBuffer(0, cs, m_shadowUbuf.get()),
                                 B::sampledTexture(1, cs, m_positions.get(), m_nearest.get()),
                                 B::imageStore(2, cs, m_glassShadow.get(), 0),
                                 B::imageLoad(3, cs, m_glassShadowTraced.get(), 0) });
    m_upsampleSrb->create();
}

void CausticMaps::updateTraceBindings()
{
    // The ray scene's buffers change when it uploads new trees (generation()); a 1-entry
    // stand-in when there's no ray scene yet.
    const quint64 generation = m_rays ? m_rays->generation() : 0;
    if (generation == m_traceGeneration && m_traceSrb->bindingCount() > 0)
        return;
    m_traceGeneration = generation;
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    if (!m_standIn) {
        m_standIn.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 256));
        m_standIn->create();
    }
    QRhiBuffer *nodes = m_rays ? m_rays->nodes() : m_standIn.get();
    QRhiBuffer *vertices = m_rays ? m_rays->vertices() : m_standIn.get();
    QRhiBuffer *triangles = m_rays ? m_rays->triangles() : m_standIn.get();
    QRhiBuffer *instances = m_rays ? m_rays->instances() : m_standIn.get();
    m_traceSrb->setBindings({ B::uniformBufferWithDynamicOffset(15, cs, m_viewUbuf.get(), kViewSize),
                              B::sampledTexture(2, cs, m_front0.get(), m_nearest.get()),
                              B::sampledTexture(3, cs, m_front1.get(), m_nearest.get()),
                              B::sampledTexture(4, cs, m_front2.get(), m_nearest.get()),
                              B::sampledTexture(5, cs, m_front3.get(), m_nearest.get()),
                              B::sampledTexture(6, cs, m_back.get(), m_nearest.get()),
                              B::sampledTexture(7, cs, m_receiver.get(), m_nearest.get()),
                              B::bufferLoad(8, cs, nodes),
                              B::bufferLoad(9, cs, vertices),
                              B::bufferLoad(10, cs, triangles),
                              B::bufferLoad(11, cs, instances),
                              B::imageStore(0, cs, m_hit0.get(), 0),  // images under 8 (OpenGL has 8 units)
                              B::imageStore(1, cs, m_hit1.get(), 0) });
    m_traceSrb->create();
}

QList<QRhiShaderResourceBinding> CausticMaps::meshBindings() const
{
    using B = QRhiShaderResourceBinding;
    return { B::texture(MapBinding, B::FragmentStage, m_map.get()),
             B::uniformBuffer(UniformBinding, B::FragmentStage, m_meshUbuf.get()),
             B::texture(ShadowBinding, B::FragmentStage, m_glassShadow.get()) };
}

QList<QRhiShaderResourceBinding> CausticMaps::casterBindings(QRhiBuffer *entityUniforms) const
{
    using B = QRhiShaderResourceBinding;
    const auto stages = B::VertexStage | B::FragmentStage;
    return { B::uniformBuffer(0, stages, entityUniforms), materialViewBinding() };
}

QRhiShaderResourceBinding CausticMaps::materialViewBinding() const
{
    using B = QRhiShaderResourceBinding;
    return B::uniformBufferWithDynamicOffset(ViewBinding, B::VertexStage | B::FragmentStage, m_viewUbuf.get(), kViewSize);
}

std::unique_ptr<QRhiGraphicsPipeline> CausticMaps::createMaterialPipeline(const QShader &fragment,
                                                                          QRhiShaderResourceBindings *layout,
                                                                          bool mirrored) const
{
    std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
    p->setShaderStages({ { QRhiShaderStage::Vertex, m_geometryVs }, { QRhiShaderStage::Fragment, fragment } });
    p->setVertexInputLayout(meshInput());
    p->setShaderResourceBindings(layout);
    p->setRenderPassDescriptor(m_frontRp.get());
    p->setCullMode(mirrored ? QRhiGraphicsPipeline::Front : QRhiGraphicsPipeline::Back);
    p->setDepthTest(true);
    p->setDepthWrite(true);
    p->setTargetBlends({ {}, {}, {}, {} }); // four targets, no blending
    if (!p->create())
        return nullptr;
    return p;
}

QMatrix4x4 CausticMaps::clipToRegion(const QRectF &viewport) const
{
    // As ShadowMaps::clipToTile: clip space -> texture coordinates of the atlas (v flipped where
    // texture rows and clip-space y disagree), then into the view's region.
    const float vScale = m_rhi->isYUpInFramebuffer() == m_rhi->isYUpInNDC() ? 0.5f : -0.5f;
    QMatrix4x4 toTexture;
    toTexture.translate(0.5f, 0.5f, 0.0f);
    toTexture.scale(0.5f, vScale, 1.0f);
    const float w = float(MaxViews * Resolution), h = float(Resolution);
    const float u0 = float(viewport.x()) / w, u1 = float(viewport.x() + viewport.width()) / w;
    float v0 = float(viewport.y()) / h, v1 = float(viewport.y() + viewport.height()) / h;
    if (!m_rhi->isYUpInFramebuffer()) {
        const float top = 1.0f - v1;
        v1 = 1.0f - v0;
        v0 = top;
    }
    QMatrix4x4 toRegion;
    toRegion.translate(u0, v0, 0.0f);
    toRegion.scale(u1 - u0, v1 - v0, 1.0f);
    return toRegion * toTexture;
}

void CausticMaps::prepare(QRhiResourceUpdateBatch *rub, const std::vector<Light> &lights, bool hasGlass,
                          const QVector3D &glassMin, const QVector3D &glassMax, const QVector3D &sceneMin,
                          const QVector3D &sceneMax, const QMatrix4x4 &cameraClip, const QVector3D &cameraEye,
                          const QVector3D &cameraForward)
{
    m_views.clear();
    float mesh[kMeshFloats] = {};
    qint32 lightViews[8];
    std::fill(std::begin(lightViews), std::end(lightViews), -1);

    // Debugging: LUNE_NO_CAUSTICS=1 turns them off (to compare, or to time them).
    static const bool disabled = !qEnvironmentVariableIsEmpty("LUNE_NO_CAUSTICS");
    if (hasGlass && !disabled) {
        const QVector3D center = (glassMin + glassMax) * 0.5f;
        const float radius = qMax(1e-3f, (glassMax - glassMin).length() * 0.5f);
        QVector3D glassCorners[8];
        for (int c = 0; c < 8; ++c)
            glassCorners[c] = QVector3D(c & 1 ? glassMax.x() : glassMin.x(), c & 2 ? glassMax.y() : glassMin.y(),
                                        c & 4 ? glassMax.z() : glassMin.z());
        // The view's side and up (as QMatrix4x4::lookAt makes them from `upHint`).
        auto axes = [](const QVector3D &forward, QVector3D *side, QVector3D *up) {
            *side = QVector3D::crossProduct(forward, perpendicular(forward)).normalized();
            *up = QVector3D::crossProduct(*side, forward);
        };
        // A [lo, hi] range widened Margin times around its middle.
        auto widen = [](float &lo, float &hi) {
            const float mid = 0.5f * (lo + hi), half = 0.5f * (hi - lo) * Margin + 1e-4f;
            lo = mid - half;
            hi = mid + half;
        };
        const QMatrix4x4 corr = m_rhi->clipSpaceCorrMatrix();
        for (const Light &l : lights) {
            if (int(m_views.size()) == MaxViews)
                break;
            View v;
            v.lightIndex = l.lightIndex;
            v.point = l.point;
            v.size = l.size;
            QMatrix4x4 projection, view;
            float nearPlane = 0.0f, farPlane = 0.0f;
            if (l.point) {
                const float d = (center - l.position).length();
                if (d < radius * 1.05f)
                    continue; // the light is inside the glass's bounds: no view sees it all
                v.eye = l.position;
                v.forward = (center - l.position) / d;
                // The glass's corners as the light sees them: tangents of their angles off the axis.
                QVector3D side, up;
                axes(v.forward, &side, &up);
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f, zMin = 1e30f;
                for (const QVector3D &c : glassCorners) {
                    const QVector3D rel = c - v.eye;
                    const float z = QVector3D::dotProduct(rel, v.forward);
                    zMin = qMin(zMin, z);
                    if (z <= 1e-3f)
                        continue;
                    x0 = qMin(x0, QVector3D::dotProduct(rel, side) / z);
                    x1 = qMax(x1, QVector3D::dotProduct(rel, side) / z);
                    y0 = qMin(y0, QVector3D::dotProduct(rel, up) / z);
                    y1 = qMax(y1, QVector3D::dotProduct(rel, up) / z);
                }
                if (zMin <= 1e-3f)
                    continue; // part of the bounds is beside or behind the light
                widen(x0, x1);
                widen(y0, y1);
                // Wider than ~150 degrees: too stretched to be useful.
                if (qMax(qMax(std::abs(x0), std::abs(x1)), qMax(std::abs(y0), std::abs(y1))) > 4.0f)
                    continue;
                // Receivers go as far as the scene does.
                for (int c = 0; c < 8; ++c) {
                    const QVector3D corner(c & 1 ? sceneMax.x() : sceneMin.x(), c & 2 ? sceneMax.y() : sceneMin.y(),
                                           c & 4 ? sceneMax.z() : sceneMin.z());
                    farPlane = qMax(farPlane, QVector3D::dotProduct(corner - v.eye, v.forward));
                }
                farPlane = qMax(farPlane, d + radius) * 1.01f;
                nearPlane = qMax(farPlane * 1e-4f, zMin * 0.9f);
                projection.frustum(x0 * nearPlane, x1 * nearPlane, y0 * nearPlane, y1 * nearPlane, nearPlane, farPlane);
            } else {
                v.forward = l.direction.normalized();
                // From behind the scene, along the light: everything between is in the view.
                float lo = 1e30f, hi = -1e30f;
                for (int c = 0; c < 8; ++c) {
                    const QVector3D corner(c & 1 ? sceneMax.x() : sceneMin.x(), c & 2 ? sceneMax.y() : sceneMin.y(),
                                           c & 4 ? sceneMax.z() : sceneMin.z());
                    const float t = QVector3D::dotProduct(corner - center, v.forward);
                    lo = qMin(lo, t);
                    hi = qMax(hi, t);
                }
                lo = qMin(lo, -radius) - 1.0f;
                hi = qMax(hi, radius) + 1.0f;
                v.eye = center + v.forward * lo;
                nearPlane = 0.0f;
                farPlane = hi - lo;
                // The glass's corners across the light's direction.
                QVector3D side, up;
                axes(v.forward, &side, &up);
                float x0 = 1e30f, x1 = -1e30f, y0 = 1e30f, y1 = -1e30f;
                for (const QVector3D &c : glassCorners) {
                    const QVector3D rel = c - v.eye;
                    x0 = qMin(x0, QVector3D::dotProduct(rel, side));
                    x1 = qMax(x1, QVector3D::dotProduct(rel, side));
                    y0 = qMin(y0, QVector3D::dotProduct(rel, up));
                    y1 = qMax(y1, QVector3D::dotProduct(rel, up));
                }
                widen(x0, x1);
                widen(y0, y1);
                projection.ortho(x0, x1, y0, y1, nearPlane, farPlane);
            }
            view.lookAt(v.eye, v.eye + v.forward, perpendicular(v.forward));
            v.clip = corr * projection * view;
            const int k = int(m_views.size());
            v.viewport = QRectF(k * Resolution, 0, Resolution, Resolution);
            v.toUv = clipToRegion(v.viewport) * v.clip;
            m_views.push_back(v);
            if (l.lightIndex >= 0 && l.lightIndex < 8)
                lightViews[l.lightIndex] = k;
        }
    }

    // Per view (geometry and photon passes).
    for (size_t k = 0; k < m_views.size(); ++k) {
        const View &v = m_views[k];
        float data[kViewFloats] = {};
        putMat4(data + kViewClip, v.clip);
        data[kViewForward + 0] = v.forward.x();
        data[kViewForward + 1] = v.forward.y();
        data[kViewForward + 2] = v.forward.z();
        data[kViewForward + 3] = QVector3D::dotProduct(v.eye, v.forward);
        putMat4(data + kViewToUv, v.toUv);
        data[kViewEye + 0] = v.eye.x();
        data[kViewEye + 1] = v.eye.y();
        data[kViewEye + 2] = v.eye.z();
        data[kViewEye + 3] = v.point ? 1.0f : 0.0f;
        data[kViewRegion + 0] = float(k) * Resolution;
        data[kViewRegion + 1] = 0.0f;
        data[kViewRegion + 2] = Resolution;
        data[kViewRegion + 3] = Resolution;
        data[kViewAtlas + 0] = float(MaxViews * Resolution);
        data[kViewAtlas + 1] = float(Resolution);
        data[kViewAtlas + 2] = 1.0f / float(MaxViews * Resolution);
        data[kViewOptions + 0] = m_traced ? 0.0f : 1.0f;
        data[kViewAtlas + 3] = 1.0f / float(Resolution);
        rub->updateDynamicBuffer(m_viewUbuf.get(), quint32(k) * m_viewStride, kViewSize, data);

        putMat4(mesh + kMeshToUv + 16 * int(k), v.toUv);
        float *f = mesh + kMeshForward + 4 * int(k);
        f[0] = v.forward.x();
        f[1] = v.forward.y();
        f[2] = v.forward.z();
        f[3] = QVector3D::dotProduct(v.eye, v.forward);
        // The region's uv rectangle, half a texel in: linear filtering must not read the
        // neighbor region.
        const float w = float(MaxViews * Resolution), h = float(Resolution);
        float *r = mesh + kMeshRegion + 4 * int(k);
        r[0] = (float(k) * Resolution + 0.5f) / w;
        r[1] = 0.5f / h;
        r[2] = (float(k + 1) * Resolution - 0.5f) / w;
        r[3] = (Resolution - 0.5f) / h;
    }
    std::memcpy(mesh + kMeshSlot, lightViews, sizeof(lightViews));
    mesh[kMeshInfo + 0] = float(m_views.size());
    mesh[kMeshInfo + 1] = 1.0f / float(MaxViews * Resolution);
    mesh[kMeshInfo + 2] = 1.0f / float(Resolution);
    mesh[kMeshInfo + 3] = m_traced && !m_pixelSize.isEmpty() ? 1.0f : 0.0f;
    rub->updateDynamicBuffer(m_meshUbuf.get(), 0, kMeshFloats * 4, mesh);

    // The camera, as one more view (the positions pass reads only its clip matrix and axis).
    {
        float data[kViewFloats] = {};
        putMat4(data + kViewClip, cameraClip);
        data[kViewForward + 0] = cameraForward.x();
        data[kViewForward + 1] = cameraForward.y();
        data[kViewForward + 2] = cameraForward.z();
        data[kViewForward + 3] = QVector3D::dotProduct(cameraEye, cameraForward);
        rub->updateDynamicBuffer(m_viewUbuf.get(), quint32(MaxViews) * m_viewStride, kViewSize, data);
    }
    // The lights, for the shadow rays: positions or directions, the counts, then their sizes (at
    // the end, after shadowInfo).
    {
        float data[20] = {};
        for (size_t k = 0; k < m_views.size() && k < 2; ++k) {
            const View &v = m_views[k];
            const QVector3D p = v.point ? v.eye : v.forward;
            data[k * 4 + 0] = p.x();
            data[k * 4 + 1] = p.y();
            data[k * 4 + 2] = p.z();
            data[k * 4 + 3] = v.point ? 1.0f : 0.0f;
        }
        const qint32 info[4] = { qint32(m_views.size()), shadowSize().width(), shadowSize().height(), ShadowScale };
        std::memcpy(data + 8, info, sizeof(info));
        for (size_t k = 0; k < m_views.size() && k < 2; ++k) {
            const View &v = m_views[k];
            // x: point light radius (units), or for a directional light the tangent of half its
            // angular diameter (the spread of its directions); y: shadow rays per pixel
            data[12 + k * 4 + 0] = v.point ? v.size : std::tan(qDegreesToRadians(v.size) * 0.5f);
            data[12 + k * 4 + 1] = float(ShadowSamples);
        }
        rub->updateDynamicBuffer(m_shadowUbuf.get(), 0, sizeof(data), data);
    }
}

void CausticMaps::render(QRhiCommandBuffer *cb, const std::vector<Draw> &receivers, const std::vector<Draw> &glassBacks,
                         const std::vector<Draw> &glassFronts)
{
    const QColor none = QColor::fromRgbF(0, 0, 0, 0);
    if (m_views.empty()) {
        if (!m_cleared) { // once, so mesh.frag reads zeros (no views: it doesn't use the map)
            cb->beginPass(m_mapRt.get(), none, { 1.0f, 0 });
            cb->endPass();
            m_cleared = true;
        }
        return;
    }
    m_cleared = true;

    auto drawAll = [&](const std::vector<Draw> &draws, auto pipelineFor) {
        for (size_t k = 0; k < m_views.size(); ++k) {
            const QRectF &vp = m_views[k].viewport;
            const QRhiCommandBuffer::DynamicOffset offset(ViewBinding, quint32(k) * m_viewStride);
            for (const Draw &d : draws) {
                QRhiGraphicsPipeline *pipe = pipelineFor(d);
                if (!pipe || d.indexCount == 0)
                    continue;
                cb->setGraphicsPipeline(pipe);
                cb->setViewport({ float(vp.x()), float(vp.y()), float(vp.width()), float(vp.height()) });
                cb->setShaderResources(d.srb, 1, &offset);
                const QRhiCommandBuffer::VertexInput vin(d.vertices, 0);
                cb->setVertexInput(0, 1, &vin, d.indices, 0, QRhiCommandBuffer::IndexUInt32);
                cb->drawIndexed(d.indexCount, 1, d.firstIndex);
            }
        }
    };

    // 1-3. Receivers, glass back faces, glass front faces (cleared to 0: w = 0 where nothing is).
    cb->beginPass(m_receiverRt.get(), none, { 1.0f, 0 });
    drawAll(receivers, [&](const Draw &d) { return m_receiverPipes[d.mirrored ? 1 : 0].get(); });
    cb->endPass();
    cb->beginPass(m_backRt.get(), none, { 1.0f, 0 });
    drawAll(glassBacks, [&](const Draw &d) { return m_backPipes[d.mirrored ? 1 : 0].get(); });
    cb->endPass();
    cb->beginPass(m_frontRt.get(), none, { 1.0f, 0 });
    drawAll(glassFronts, [&](const Draw &d) { return d.mirrored ? d.mirroredPipeline : d.pipeline; });
    cb->endPass();

    // Direct3D 11 doesn't unbind a pass's render targets for a compute pass, and a texture still
    // bound as one reads as zeros there: an empty pass on another target first (the map, which
    // the resolve below writes anyway).
    cb->beginPass(m_mapRt.get(), none, { 1.0f, 0 });
    cb->endPass();

    // 4. Trace: one photon per texel of each view (compute, 8 x 8 per workgroup).
    updateTraceBindings();
    cb->beginComputePass();
    cb->setComputePipeline(m_tracePipe.get());
    for (size_t k = 0; k < m_views.size(); ++k) {
        const QRhiCommandBuffer::DynamicOffset offset(15, quint32(k) * m_viewStride);
        cb->setShaderResources(m_traceSrb.get(), 1, &offset);
        cb->dispatch((Resolution + 7) / 8, (Resolution + 7) / 8, 1);
    }
    cb->endComputePass();

    // 5. Beams: one instance per cell of 2 x 2 photons, drawn into its view's region (of the
    //    accumulation map, AccumScale times larger).
    cb->beginPass(m_accumRt.get(), none, { 1.0f, 0 });
    for (size_t k = 0; k < m_views.size(); ++k) {
        const QRectF vp(m_views[k].viewport.topLeft() * AccumScale, m_views[k].viewport.size() * AccumScale);
        const QRhiCommandBuffer::DynamicOffset offset(1, quint32(k) * m_viewStride);
        cb->setGraphicsPipeline(m_beamPipe.get());
        cb->setViewport({ float(vp.x()), float(vp.y()), float(vp.width()), float(vp.height()) });
        cb->setShaderResources(m_beamSrb.get(), 1, &offset);
        cb->draw(6, quint32(Resolution * Resolution));
    }
    cb->endPass();

    // 7. Positions: the receivers from the camera (before the resolve, whose pass unbinds this
    //    target before the shadow pass reads it: see the Direct3D 11 note above).
    if (!m_pixelSize.isEmpty()) {
        cb->beginPass(m_positionsRt.get(), none, { 1.0f, 0 });
        const QRhiCommandBuffer::DynamicOffset camera(ViewBinding, quint32(MaxViews) * m_viewStride);
        for (const Draw &d : receivers) {
            if (d.indexCount == 0)
                continue;
            cb->setGraphicsPipeline(m_positionsPipe.get());
            cb->setViewport({ 0, 0, float(m_pixelSize.width()), float(m_pixelSize.height()) });
            cb->setShaderResources(d.srb, 1, &camera);
            const QRhiCommandBuffer::VertexInput vin(d.vertices, 0);
            cb->setVertexInput(0, 1, &vin, d.indices, 0, QRhiCommandBuffer::IndexUInt32);
            cb->drawIndexed(d.indexCount, 1, d.firstIndex);
        }
        cb->endPass();
    }

    // 6. Resolve: the light through glass, and the glass's front depth.
    cb->beginPass(m_mapRt.get(), none, { 1.0f, 0 });
    cb->setGraphicsPipeline(m_resolvePipe.get());
    cb->setViewport({ 0, 0, float(MaxViews * Resolution), float(Resolution) });
    cb->setShaderResources(m_resolveSrb.get());
    cb->draw(3);
    cb->endPass();

    // 8. Shadows: rays per pixel and light with caustics toward the light's disk, against the glass.
    if (m_traced && !m_pixelSize.isEmpty()) {
        updateShadowBindings();
        cb->beginComputePass();
        cb->setComputePipeline(m_shadowPipe.get());
        cb->setShaderResources(m_shadowSrb.get());
        cb->dispatch((shadowSize().width() + 7) / 8, (shadowSize().height() + 7) / 8, 1);
        cb->endComputePass();
        // back to the screen's size, for mesh.frag
        cb->beginComputePass();
        cb->setComputePipeline(m_upsamplePipe.get());
        cb->setShaderResources(m_upsampleSrb.get());
        cb->dispatch((m_pixelSize.width() + 7) / 8, (m_pixelSize.height() + 7) / 8, 1);
        cb->endComputePass();
    }

    // Debugging: LUNE_DUMP_CAUSTICS=<folder> writes this frame's maps there, once per run, as
    // .pfm (rgb; alpha in a second file): map (the light through glass, the views side by side),
    // receivers, back, front0, front1, hits and weights (the photons'), positions and glass_shadow
    // (the traced glass shadows, screen-sized).
    static const QString dumpFolder = qEnvironmentVariable("LUNE_DUMP_CAUSTICS");
    static bool dumped = false;
    if (!dumpFolder.isEmpty() && !dumped) {
        dumped = true;
        const bool yUp = m_rhi->isYUpInFramebuffer();
        QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
        const std::pair<QRhiTexture *, const char *> maps[] = { { m_map.get(), "map" }, { m_receiver.get(), "receivers" },
                                                                 { m_back.get(), "back" }, { m_front0.get(), "front0" },
                                                                 { m_front1.get(), "front1" }, { m_hit0.get(), "hits" },
                                                                 { m_hit1.get(), "weights" }, { m_positions.get(), "positions" },
                                                                 { m_glassShadow.get(), "glass_shadow" } };
        for (const auto &[texture, name] : maps) {
            auto *result = new QRhiReadbackResult;
            const bool half = texture->format() == QRhiTexture::RGBA16F;
            const bool bytes = texture->format() == QRhiTexture::RGBA8;
            const QString base = dumpFolder + QLatin1Char('/') + QLatin1String(name);
            result->completed = [result, half, bytes, yUp, base] {
                const QSize size = result->pixelSize;
                for (int pass = 0; pass < 2; ++pass) { // rgb, then alpha
                    QFile f(base + (pass ? QStringLiteral("_alpha.pfm") : QStringLiteral(".pfm")));
                    if (!f.open(QIODevice::WriteOnly))
                        continue;
                    f.write(QStringLiteral("%1\n%2 %3\n-1.0\n").arg(pass ? "Pf" : "PF").arg(size.width()).arg(size.height()).toLatin1());
                    for (int row = 0; row < size.height(); ++row) {
                        // PFM rows go from the bottom; texture rows from the top (bottom where y-up).
                        const int y = yUp ? row : size.height() - 1 - row;
                        for (int x = 0; x < size.width(); ++x) {
                            const size_t i = (size_t(y) * size.width() + x) * 4;
                            float v[4];
                            for (int c = 0; c < 4; ++c)
                                v[c] = bytes ? float(quint8(result->data.constData()[i + c])) / 255.0f
                                       : half ? float(reinterpret_cast<const qfloat16 *>(result->data.constData())[i + c])
                                              : reinterpret_cast<const float *>(result->data.constData())[i + c];
                            if (pass)
                                f.write(reinterpret_cast<const char *>(v + 3), sizeof(float));
                            else
                                f.write(reinterpret_cast<const char *>(v), 3 * sizeof(float));
                        }
                    }
                }
                delete result;
            };
            rub->readBackTexture({ texture }, result);
        }
        cb->resourceUpdate(rub);
    }
}
