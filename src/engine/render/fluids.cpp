#include "fluids.h"
#include "engine/io/vdbsequence.h"
#include <algorithm>
#include <iterator>
#include "shadernames.h"

#include <QFile>
#include <QImage>
#include <QRegularExpression>
#include <QtMath>
#include <rhi/qshaderbaker.h>
#include <cmath>
#include <cstring>

#include "engine/material/materialcompiler.h"
#include "engine/scene/animation.h"
#include "engine/scene/scene.h"
#include "particles.h"

#ifdef Q_OS_WIN
#include <QtGui/private/qrhid3d11_p.h>
#endif

namespace
{
// Qt 6.8's Direct3D 11 backend makes the storage (UAV) view of a 3D texture without setting
// its depth range: WSize stays 0, a view of no slices, and every imageStore into it is lost.
// The view is made here instead, over every slice, and put where QRhi looks for it first
// (QD3D11Texture::perLevelViews, which QRhi releases with the texture).
void fixVolumeStorageView(QRhi *rhi, QRhiTexture *texture)
{
#ifdef Q_OS_WIN
    if (rhi->backend() != QRhi::D3D11)
        return;
    auto *t = static_cast<QD3D11Texture *>(texture);
    if (!t->tex3D || t->perLevelViews[0])
        return;
    ID3D11Device *device = nullptr;
    t->tex3D->GetDevice(&device);
    if (!device)
        return;
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc = {};
    desc.Format = t->dxgiFormat;
    desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
    desc.Texture3D.MipSlice = 0;
    desc.Texture3D.FirstWSlice = 0;
    desc.Texture3D.WSize = UINT(-1); // every slice
    ID3D11UnorderedAccessView *view = nullptr;
    if (SUCCEEDED(device->CreateUnorderedAccessView(t->tex3D, &desc, &view)))
        t->perLevelViews[0] = view;
    device->Release();
#else
    Q_UNUSED(rhi);
    Q_UNUSED(texture);
#endif
}

// FluidBuf in fluid_*.comp: uvec4 grid, vec4 step, solver, solver2, up, vec4 sources[MaxSources * 3],
// then vec4 combustion, combustion2 (declared by fluid_combustion.comp only: the others end before).
constexpr int kFluidUbufSize = 5 * 16 + FluidSystem::MaxSources * 3 * 16 + 2 * 16;
// VolumeBuf in fluid_volume.vert/.frag: mat4 viewProj, model, worldToBox, then 12 vec4.
constexpr int kVolumeUbufSize = 3 * 64 + 13 * 16;
// ShadowBuf in fluid_shadow.vert/.frag: mat4 lightViewProj, model, worldToBox, then 6 vec4.
constexpr int kShadowUbufSize = 3 * 64 + 6 * 16;
// SplatBuf in fluid_particle_splat.comp: mat4 toGrid, uvec4 grid, vec4 amounts, vec4 params.
constexpr int kSplatUbufSize = 64 + 3 * 16;
// fluid_particle_accum.glsl: ints per voxel.
constexpr int kAccumStride = 6;

// Detail: A's weight after `steps` steps (B's is 1 minus it). Each field weighs 0 when it's reset
// (A at steps 0, P, 2P..., B half a period later) and 1 half a period after.
float restWeightA(int steps, int period)
{
    const int p = qMax(2, period);
    const float phase = float(((steps - 1) % p + p) % p) / float(p);
    return 1.0f - std::abs(2.0f * phase - 1.0f);
}

// The detail block of VolumeBuf and ShadowBuf: amount, A's weight, rest fields there, 0; noise
// cycles across the box per axis.
void putDetail(float *x, const FluidVolume &f, bool rest, int steps)
{
    x[0] = rest ? f.detail : 0.0f;
    x[1] = restWeightA(steps, f.detailPeriod);
    x[2] = rest ? 1.0f : 0.0f;
    x[3] = 0.0f;
    const QVector3D cycles = f.size / qMax(1e-3f, f.detailScale);
    x[4] = cycles.x();
    x[5] = cycles.y();
    x[6] = cycles.z();
    x[7] = 0.0f;
}

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("FluidSystem: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

// OpenGL without dual-source blending (FluidSystem::createPipelines): fluid_volume.frag with
// its two outputs turned into plain variables and a main() that writes one of them, as the
// only output. `multiply`: vec4(transmittance.rgb, 1 - alpha), for dst * src (color and
// alpha); otherwise fragColor, added on top. Together: dst * T + L and a + dst_a * (1 - a),
// as the dual-source blend does. An invalid shader if the source doesn't declare the outputs
// as documented in it.
QShader volumeVariant(bool multiply, QString *error)
{
    QFile f(QStringLiteral(":/shadersrc/fluid_volume.frag"));
    if (!f.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("missing fluid_volume.frag source");
        return {};
    }
    QString src = MaterialCompiler::expandIncludes(QString::fromUtf8(f.readAll()), [](const QString &name) {
        QFile g(QStringLiteral(":/shadersrc/") + name);
        return g.open(QIODevice::ReadOnly) ? QString::fromUtf8(g.readAll()) : QString();
    });
    const QRegularExpression color(QStringLiteral(R"(layout\s*\(\s*location\s*=\s*0\s*\)\s*out\s+vec4\s+fragColor\s*;)"));
    const QRegularExpression second(
        QStringLiteral(R"(layout\s*\(\s*location\s*=\s*0\s*,\s*index\s*=\s*1\s*\)\s*out\s+vec4\s+transmittance\s*;)"));
    const QRegularExpression entry(QStringLiteral(R"(\bvoid\s+main\s*\(\s*\))"));
    if (!src.contains(color) || !src.contains(second) || !src.contains(entry)) {
        *error = QStringLiteral("fluid_volume.frag outputs not as expected");
        return {};
    }
    src.replace(color, QStringLiteral("vec4 fragColor;\nlayout(location = 0) out vec4 luneOut;"));
    src.replace(second, QStringLiteral("vec4 transmittance;"));
    src.replace(entry, QStringLiteral("void luneVolumeMain()"));
    src += multiply ? QStringLiteral("\nvoid main()\n{\n    luneVolumeMain();\n"
                                     "    luneOut = vec4(transmittance.rgb, 1.0 - fragColor.a);\n}\n")
                    : QStringLiteral("\nvoid main()\n{\n    luneVolumeMain();\n    luneOut = fragColor;\n}\n");

    QShaderBaker baker;
    baker.setGeneratedShaders({ { QShader::GlslShader, QShaderVersion(430) },
                                { QShader::GlslShader, QShaderVersion(310, QShaderVersion::GlslEs) } });
    baker.setGeneratedShaderVariants({ QShader::StandardShader });
    baker.setSourceString(src.toUtf8(), QShader::FragmentStage, "fluid_volume.frag (OpenGL)");
    const QShader shader = baker.bake();
    if (!shader.isValid()) {
        *error = baker.errorMessage().trimmed();
        return shader;
    }
    return withReflectedMemberNames(shader);
}

float linear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

void putColor(float *v, const QColor &c)
{
    v[0] = linear(float(c.redF()));
    v[1] = linear(float(c.greenF()));
    v[2] = linear(float(c.blueF()));
    v[3] = 1.0f;
}

Entity at(const Entity &e, double frame)
{
    Entity copy = e;
    if (!copy.animation.empty())
        Animation::applyTo(copy, frame);
    return copy;
}

// The box's frame: position and rotation of the entity, without its scale.
QMatrix4x4 boxFrame(const Transform &t)
{
    Transform unscaled = t;
    unscaled.scale = QVector3D(1.0f, 1.0f, 1.0f);
    return unscaled.matrix();
}

bool sameEntities(const std::vector<Entity> &a, const std::vector<Entity> &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].fluidSource != b[i].fluidSource || a[i].emitter != b[i].emitter
            || a[i].transform != b[i].transform || a[i].animation != b[i].animation)
            return false;
    }
    return true;
}

int groups(int n)
{
    return (n + FluidSystem::GroupSize - 1) / FluidSystem::GroupSize;
}
} // namespace

void FluidSystem::initialize(QRhi *rhi)
{
    release();
    m_rhi = rhi;
    m_supported = m_rhi->isFeatureSupported(QRhi::Compute) && m_rhi->isFeatureSupported(QRhi::ThreeDimensionalTextures);
    // Qt 6.8's Direct3D 12 backend loses the device on the first write to a 3D storage image (the
    // views are made inside QRhi, so fixVolumeStorageView's Direct3D 11 workaround can't reach
    // them): no fluids there rather than a lost device.
    if (m_rhi->backend() == QRhi::D3D12)
        m_supported = false;

    m_linear.reset(m_rhi->newSampler(QRhiSampler::Linear, QRhiSampler::Linear, QRhiSampler::None, QRhiSampler::ClampToEdge,
                                     QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_linear->create();
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();
    m_distanceStandIn.reset(m_rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1)));
    m_distanceStandIn->create();
    m_pendingUpload = m_rhi->nextResourceUpdateBatch();
    QImage white(1, 1, QImage::Format_RGBA8888);
    white.fill(Qt::white);
    m_pendingUpload->uploadTexture(m_distanceStandIn.get(), white);
    if (!m_supported)
        return;

    m_layoutVolume.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, 1, 1, 1, 1,
                                           QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore));
    if (m_layoutVolume->create())
        fixVolumeStorageView(m_rhi, m_layoutVolume.get());
    else {
        qWarning("FluidSystem: 3D storage textures can't be made: no fluids");
        m_supported = false;
        return;
    }
    // The brick pass's second page when there's only one (the same texture can't be bound twice
    // for writing: Direct3D 11 then skips the dispatch). Never written: the pass knows it's one.
    m_spareBrickPage.reset(m_rhi->newTexture(QRhiTexture::RGBA8, 1, 1, 1, 1,
                                             QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore));
    if (m_spareBrickPage->create())
        fixVolumeStorageView(m_rhi, m_spareBrickPage.get());
    m_spareRestOut.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, 1, 1, 1, 1,
                                           QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore));
    if (m_spareRestOut->create())
        fixVolumeStorageView(m_rhi, m_spareRestOut.get());
    m_layoutUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kVolumeUbufSize));
    m_layoutUniforms->create();

    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    QRhiTexture *t = m_layoutVolume.get();
    // A storage buffer for the layouts, and for the passes of volumes no particles feed (binding 7).
    m_layoutStorage.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::StorageBuffer, 64));
    m_layoutStorage->create();
    m_passLayout.reset(m_rhi->newShaderResourceBindings());
    m_passLayout->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_layoutUniforms.get(), kFluidUbufSize),
                                B::sampledTexture(1, cs, t, m_linear.get()), B::sampledTexture(2, cs, t, m_linear.get()),
                                B::sampledTexture(3, cs, t, m_linear.get()), B::sampledTexture(4, cs, t, m_linear.get()),
                                B::imageStore(5, cs, t, 0), B::imageStore(6, cs, t, 0),
                                B::bufferLoad(7, cs, m_layoutStorage.get()) });
    m_passLayout->create();
    m_clearLayout.reset(m_rhi->newShaderResourceBindings());
    m_clearLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()), B::imageStore(1, cs, t, 0),
                                 B::imageStore(2, cs, t, 0), B::imageStore(3, cs, t, 0), B::imageStore(4, cs, t, 0) });
    m_clearLayout->create();
    m_copyLayout.reset(m_rhi->newShaderResourceBindings());
    m_copyLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()), B::sampledTexture(1, cs, t, m_linear.get()),
                                B::sampledTexture(2, cs, t, m_linear.get()), B::sampledTexture(3, cs, t, m_linear.get()),
                                B::imageStore(4, cs, t, 0), B::imageStore(5, cs, t, 0), B::imageStore(6, cs, t, 0) });
    m_copyLayout->create();
    m_copyRestLayout.reset(m_rhi->newShaderResourceBindings());
    m_copyRestLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()), B::sampledTexture(1, cs, t, m_linear.get()),
                                    B::sampledTexture(2, cs, t, m_linear.get()), B::imageStore(3, cs, t, 0),
                                    B::imageStore(4, cs, t, 0) });
    m_copyRestLayout->create();
    m_packLayout.reset(m_rhi->newShaderResourceBindings());
    m_packLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()), B::sampledTexture(1, cs, t, m_linear.get()),
                                B::bufferLoadStore(2, cs, m_layoutStorage.get()), B::bufferLoadStore(3, cs, m_layoutStorage.get()),
                                B::imageStore(4, cs, t, 0), B::imageStore(5, cs, t, 0), B::sampledTexture(6, cs, t, m_nearest.get()),
                                B::sampledTexture(7, cs, t, m_nearest.get()) });
    m_packLayout->create();
    m_unpackLayout.reset(m_rhi->newShaderResourceBindings());
    m_unpackLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()), B::sampledTexture(1, cs, t, m_nearest.get()),
                                  B::sampledTexture(2, cs, t, m_nearest.get()), B::bufferLoad(3, cs, m_layoutStorage.get()),
                                  B::imageStore(4, cs, t, 0), B::imageStore(5, cs, t, 0), B::imageStore(6, cs, t, 0) });
    m_unpackLayout->create();
    m_drawLayout.reset(m_rhi->newShaderResourceBindings());
    m_drawLayout->setBindings({ B::uniformBuffer(0, B::VertexStage | B::FragmentStage, m_layoutUniforms.get()),
                                B::sampledTexture(1, B::FragmentStage, t, m_linear.get()),
                                B::sampledTexture(2, B::FragmentStage, m_distanceStandIn.get(), m_nearest.get()),
                                // the shadow block, the directional atlas, the glass map (setShadowMaps())
                                B::uniformBuffer(3, B::FragmentStage, m_layoutUniforms.get()),
                                B::sampledTexture(4, B::FragmentStage, m_distanceStandIn.get(), m_nearest.get()),
                                B::sampledTexture(5, B::FragmentStage, m_distanceStandIn.get(), m_nearest.get()),
                                // the rest fields (detail)
                                B::sampledTexture(6, B::FragmentStage, t, m_linear.get()),
                                B::sampledTexture(7, B::FragmentStage, t, m_linear.get()) });
    m_drawLayout->create();
    m_shadowLayout.reset(m_rhi->newShaderResourceBindings());
    m_shadowLayout->setBindings({ B::uniformBufferWithDynamicOffset(0, B::VertexStage | B::FragmentStage, m_layoutUniforms.get(),
                                                                    kShadowUbufSize),
                                  B::sampledTexture(1, B::FragmentStage, t, m_linear.get()),
                                  B::sampledTexture(2, B::FragmentStage, t, m_linear.get()),
                                  B::sampledTexture(3, B::FragmentStage, t, m_linear.get()) });
    m_shadowLayout->create();
    m_shadowStride = quint32(m_rhi->ubufAligned(kShadowUbufSize));
    // To Smoke particles: the splat (SplatBuf by dynamic offset, an emitter's particles, the sums),
    // the sums' clear, and a Particles-mode volume's density from them.
    m_splatLayout.reset(m_rhi->newShaderResourceBindings());
    m_splatLayout->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, m_layoutUniforms.get(), kSplatUbufSize),
                                 B::bufferLoad(1, cs, m_layoutStorage.get()), B::bufferLoadStore(2, cs, m_layoutStorage.get()) });
    m_splatLayout->create();
    m_accumClearLayout.reset(m_rhi->newShaderResourceBindings());
    m_accumClearLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()),
                                      B::bufferLoadStore(1, cs, m_layoutStorage.get()) });
    m_accumClearLayout->create();
    m_resolveLayout.reset(m_rhi->newShaderResourceBindings());
    m_resolveLayout->setBindings({ B::uniformBuffer(0, cs, m_layoutUniforms.get()),
                                   B::bufferLoadStore(1, cs, m_layoutStorage.get()), B::imageStore(2, cs, t, 0) });
    m_resolveLayout->create();

    auto compute = [&](const char *name, QRhiShaderResourceBindings *layout) {
        std::unique_ptr<QRhiComputePipeline> p(m_rhi->newComputePipeline());
        p->setShaderStage({ QRhiShaderStage::Compute, loadShader(QString::fromLatin1(name)) });
        p->setShaderResourceBindings(layout);
        if (!p->create()) {
            qWarning("FluidSystem: %s can't be created", name);
            m_supported = false;
        }
        return p;
    };
    m_pipes[Source] = compute("fluid_source.comp", m_passLayout.get());
    m_pipes[Advect] = compute("fluid_advect.comp", m_passLayout.get());
    m_pipes[Forces] = compute("fluid_forces.comp", m_passLayout.get());
    m_pipes[Divergence] = compute("fluid_divergence.comp", m_passLayout.get());
    m_pipes[Pressure] = compute("fluid_pressure.comp", m_passLayout.get());
    m_pipes[Project] = compute("fluid_project.comp", m_passLayout.get());
    m_pipes[AdvectPredict] = compute("fluid_advect.comp", m_passLayout.get());
    m_pipes[AdvectCorrect] = compute("fluid_advect_correct.comp", m_passLayout.get());
    m_pipes[Rest] = compute("fluid_rest.comp", m_passLayout.get());
    m_pipes[Combustion] = compute("fluid_combustion.comp", m_passLayout.get());
    m_clearPipe = compute("fluid_clear.comp", m_clearLayout.get());
    m_copyPipe = compute("fluid_copy.comp", m_copyLayout.get());
    m_copyRestPipe = compute("fluid_copy_rest.comp", m_copyRestLayout.get());
    m_packPipe = compute("fluid_brick_pack.comp", m_packLayout.get());
    m_unpackPipe = compute("fluid_brick_unpack.comp", m_unpackLayout.get());
    m_splatPipe = compute("fluid_particle_splat.comp", m_splatLayout.get());
    m_accumClearPipe = compute("fluid_particle_clear.comp", m_accumClearLayout.get());
    m_resolvePipe = compute("fluid_particle_resolve.comp", m_resolveLayout.get());
}

void FluidSystem::createPipelines(QRhiRenderPassDescriptor *sceneRp, int sampleCount)
{
    m_drawPipe.reset();
    m_drawAddPipe.reset();
    if (!m_supported)
        return;
    const QShader vs = loadShader(QStringLiteral("fluid_volume.vert"));
    auto pipeline = [&](const QShader &fs, const QRhiGraphicsPipeline::TargetBlend &b) {
        std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
        p->setShaderStages({ { QRhiShaderStage::Vertex, vs }, { QRhiShaderStage::Fragment, fs } });
        p->setShaderResourceBindings(m_drawLayout.get());
        p->setRenderPassDescriptor(sceneRp);
        p->setSampleCount(sampleCount);
        p->setCullMode(QRhiGraphicsPipeline::Front); // back faces: the box from inside too
        p->setDepthTest(false);                       // the march stops at the scene itself
        p->setDepthWrite(false);
        p->setTargetBlends({ b });
        p->create();
        return p;
    };
    using G = QRhiGraphicsPipeline;
    if (m_rhi->backend() != QRhi::OpenGLES2) {
        // Dual-source: the shader's second output (index 1) is the transmittance per channel,
        // so what's behind is dimmed, and tinted, channel by channel: dst * T + L. Alpha stays
        // premultiplied (a = how much is hidden, on average).
        G::TargetBlend b;
        b.enable = true;
        b.srcColor = G::One;
        b.dstColor = G::Src1Color;
        b.srcAlpha = G::One;
        b.dstAlpha = G::OneMinusSrcAlpha;
        m_drawPipe = pipeline(loadShader(QStringLiteral("fluid_volume.frag")), b);
        return;
    }
    // OpenGL: the same result in two draws (volumeVariant()): dst * (T, 1 - a), then + (L, a).
    QString error;
    const QShader multiplyFs = volumeVariant(true, &error);
    const QShader addFs = multiplyFs.isValid() ? volumeVariant(false, &error) : QShader();
    if (!addFs.isValid()) {
        qWarning("FluidSystem: %s", qPrintable(error));
        return; // no volumes drawn
    }
    G::TargetBlend multiply;
    multiply.enable = true;
    multiply.srcColor = G::Zero;
    multiply.dstColor = G::SrcColor;
    multiply.srcAlpha = G::Zero;
    multiply.dstAlpha = G::SrcAlpha;
    m_drawPipe = pipeline(multiplyFs, multiply);
    G::TargetBlend add;
    add.enable = true;
    add.srcColor = G::One;
    add.dstColor = G::One;
    add.srcAlpha = G::One;
    add.dstAlpha = G::One;
    m_drawAddPipe = pipeline(addFs, add);
}

void FluidSystem::release()
{
    m_volumes.clear();
    m_retired.clear();
    m_retiredBefore.clear();
    m_drawPipe.reset();
    m_drawAddPipe.reset();
    m_shadowPipe.reset();
    m_shadowViewports.clear();
    for (auto &p : m_pipes)
        p.reset();
    m_clearPipe.reset();
    m_copyPipe.reset();
    m_copyRestPipe.reset();
    m_packPipe.reset();
    m_unpackPipe.reset();
    m_splatPipe.reset();
    m_accumClearPipe.reset();
    m_resolvePipe.reset();
    m_readbacks.clear();
    m_passLayout.reset();
    m_clearLayout.reset();
    m_copyLayout.reset();
    m_copyRestLayout.reset();
    m_packLayout.reset();
    m_unpackLayout.reset();
    m_splatLayout.reset();
    m_accumClearLayout.reset();
    m_resolveLayout.reset();
    m_layoutStorage.reset();
    m_drawLayout.reset();
    m_shadowLayout.reset();
    m_layoutUniforms.reset();
    m_layoutVolume.reset();
    m_spareBrickPage.reset();
    m_spareRestOut.reset();
    if (m_pendingUpload) {
        m_pendingUpload->release();
        m_pendingUpload = nullptr;
    }
    m_distanceStandIn.reset();
    m_linear.reset();
    m_nearest.reset();
    m_sceneDistance = nullptr;
    m_rhi = nullptr;
    m_supported = false;
    m_pending = false;
    m_drawn = 0;
    m_voxels = 0;
    m_stepsLastFrame = 0;
}

void FluidSystem::setSceneDistance(QRhiTexture *texture)
{
    if (texture == m_sceneDistance)
        return;
    m_sceneDistance = texture;
    for (auto &[id, v] : m_volumes)
        for (auto &s : v.drawSrbs)
            retire(s);
}

void FluidSystem::setShadowMaps(const ShadowMaps *shadows)
{
    if (shadows == m_shadowMaps)
        return;
    m_shadowMaps = shadows;
    for (auto &[id, v] : m_volumes)
        for (auto &s : v.drawSrbs)
            retire(s);
}

void FluidSystem::retire(Volume &v)
{
    for (auto &[key, s] : v.srbs)
        retire(s);
    v.srbs.clear();
    for (auto &s : v.clearSrbs)
        retire(s);
    for (auto &s : v.drawSrbs)
        retire(s);
    for (auto &s : v.shadowSrbs)
        retire(s);
    retire(v.shadowUniforms);
    for (auto *pair : { &v.velocity, &v.density, &v.pressure })
        for (auto &t : *pair)
            retire(t);
    retire(v.divergence);
    retire(v.predictedVelocity);
    retire(v.predictedDensity);
    for (auto *pair : { &v.restA, &v.restB })
        for (auto &t : *pair)
            retire(t);
    v.r = 0;
    dropSnapshots(v);
    retire(v.stepUniforms);
    retire(v.clearUniforms);
    retire(v.drawUniforms);
    retire(v.accum);
    retire(v.splatUniforms);
    v.splatBlocks = 0;
    retire(v.accumClearSrb);
}

QRhiShaderResourceBindings *FluidSystem::passBindings(Volume &v, Pass pass)
{
    const int key = int(pass) * 16 + v.r * 8 + v.v * 4 + v.d * 2 + v.p;
    auto it = v.srbs.find(key);
    if (it != v.srbs.end())
        return it->second.get();
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    QRhiTexture *none = m_layoutVolume.get();
    QRhiTexture *velIn = v.velocity[size_t(v.v)].get(), *velOut = v.velocity[size_t(1 - v.v)].get();
    QRhiTexture *denIn = v.density[size_t(v.d)].get(), *denOut = v.density[size_t(1 - v.d)].get();
    QRhiTexture *preIn = v.pressure[size_t(v.p)].get(), *preOut = v.pressure[size_t(1 - v.p)].get();
    QRhiTexture *div = v.divergence.get();
    // Inputs 1..4, outputs 5, 6: a texture is never an input and an output of the same pass.
    QRhiTexture *in[4] = { velIn, denIn, preIn, div };
    QRhiTexture *out5 = velOut, *out6 = denOut;
    switch (pass) {
    case Source:
    case Advect:
    case Forces:
    case Project: out5 = velOut; break;
    case Divergence:
        out5 = div;
        in[3] = none;
        break;
    case Pressure: out5 = preOut; break;
    case AdvectPredict: // into the predicted fields, nothing swaps
        out5 = v.predictedVelocity.get();
        out6 = v.predictedDensity.get();
        break;
    case AdvectCorrect: // the fields as they were, and the prediction
        in[2] = v.predictedVelocity.get();
        in[3] = v.predictedDensity.get();
        break;
    case Rest: // the velocity, the rest fields -> the other rest fields
        in[1] = v.restA[size_t(v.r)].get();
        in[2] = v.restB[size_t(v.r)].get();
        in[3] = none;
        out5 = v.restA[size_t(1 - v.r)].get();
        out6 = v.restB[size_t(1 - v.r)].get();
        break;
    default: break;
    }
    std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
    srb->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, v.stepUniforms.get(), kFluidUbufSize),
                       B::sampledTexture(1, cs, in[0], m_linear.get()), B::sampledTexture(2, cs, in[1], m_linear.get()),
                       B::sampledTexture(3, cs, in[2], m_linear.get()), B::sampledTexture(4, cs, in[3], m_linear.get()),
                       B::imageStore(5, cs, out5, 0), B::imageStore(6, cs, out6, 0),
                       B::bufferLoad(7, cs, v.accum ? v.accum.get() : m_layoutStorage.get()) });
    srb->create();
    return v.srbs.emplace(key, std::move(srb)).first->second.get();
}

QRhiShaderResourceBindings *FluidSystem::copyBindings(Volume &v, QRhiTexture *const from[3], QRhiTexture *const to[3])
{
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
    srb->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()), B::sampledTexture(1, cs, from[0], m_linear.get()),
                       B::sampledTexture(2, cs, from[1], m_linear.get()), B::sampledTexture(3, cs, from[2], m_linear.get()),
                       B::imageStore(4, cs, to[0], 0), B::imageStore(5, cs, to[1], 0), B::imageStore(6, cs, to[2], 0) });
    srb->create();
    QRhiShaderResourceBindings *raw = srb.get();
    retire(srb);
    return raw;
}

QRhiShaderResourceBindings *FluidSystem::copyRestBindings(Volume &v, QRhiTexture *const from[2], QRhiTexture *const to[2])
{
    using B = QRhiShaderResourceBinding;
    const auto cs = B::ComputeStage;
    std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
    srb->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()), B::sampledTexture(1, cs, from[0], m_linear.get()),
                       B::sampledTexture(2, cs, from[1], m_linear.get()), B::imageStore(3, cs, to[0], 0),
                       B::imageStore(4, cs, to[1], 0) });
    srb->create();
    QRhiShaderResourceBindings *raw = srb.get();
    retire(srb);
    return raw;
}

bool FluidSystem::makeRest(const Volume &v, std::array<std::unique_ptr<QRhiTexture>, 2> &out)
{
    const auto flags = QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore;
    for (auto &t : out) {
        t.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, (v.nx + 1) / 2, (v.ny + 1) / 2, (v.nz + 1) / 2, 1, flags));
        if (!t->create()) {
            for (auto &u : out)
                retire(u);
            return false;
        }
        fixVolumeStorageView(m_rhi, t.get());
    }
    return true;
}

void FluidSystem::dropSnapshots(Volume &v)
{
    for (auto &[step, snapshot] : v.snapshots) {
        for (auto &t : snapshot.fields)
            retire(t);
        for (auto &t : snapshot.rest)
            retire(t);
    }
    v.snapshots.clear();
    dropFrames(v);
}

void FluidSystem::dropFrames(Volume &v)
{
    for (auto &[step, frame] : v.frames)
        retire(frame.table);
    v.frames.clear();
    for (auto &page : v.pages)
        retire(page);
    v.pages.clear();
    retire(v.unpacked);
    for (auto &t : v.unpackedRest)
        retire(t);
    retire(v.drawSrbs[4]); // they read `unpacked`
    retire(v.shadowSrbs[4]);
    v.unpackedStep = -1;
    retire(v.counter);
    v.knownSlots = 0;
    v.shown = false;
    ++v.generation;
}

void FluidSystem::setCacheBudget(quint64 bytes)
{
    m_cacheBudget = qMax<quint64>(bytes, 64ull * 1024 * 1024);
    for (auto &[id, v] : m_volumes) {
        const quint64 used = v.snapshotBytes * quint64(v.snapshots.size()) + PageBytes * quint64(v.pages.size());
        if (used > m_cacheBudget)
            dropSnapshots(v);
    }
}

quint64 FluidSystem::cacheBytes() const
{
    quint64 bytes = 0;
    for (const auto &[id, v] : m_volumes)
        bytes += v.snapshotBytes * quint64(v.snapshots.size()) + PageBytes * quint64(v.pages.size())
            + (v.unpacked ? quint64(v.nx) * quint64(v.ny) * quint64(v.nz) * 8 : 0);
    return bytes;
}

std::vector<FluidSystem::ShownFields> FluidSystem::shownFields() const
{
    std::vector<ShownFields> out;
    for (const auto &[id, v] : m_volumes) {
        if (!v.seen || !v.divergence)
            continue;
        ShownFields f;
        f.volume = id;
        f.model = v.model;
        f.nx = v.nx;
        f.ny = v.ny;
        f.nz = v.nz;
        f.voxelSize = v.voxelSize;
        f.density = v.shown ? v.unpacked.get() : v.density[size_t(v.d)].get();
        f.velocity = v.shown || v.fileMode ? nullptr : v.velocity[size_t(v.v)].get();
        if (f.density)
            out.push_back(f);
    }
    return out;
}

QList<QPair<int, int>> FluidSystem::cachedFrames() const
{
    // Steps every volume has: step 0 (cleared fields), its simulation's, its cached frames.
    std::vector<int> common;
    bool first = true;
    for (const auto &[id, v] : m_volumes) {
        if (v.fileMode)
            continue; // read from files: any frame, nothing cached
        std::vector<int> steps = { 0 };
        if (v.stepsDone > 0)
            steps.push_back(v.stepsDone);
        for (const auto &[step, frame] : v.frames)
            if (frame.confirmed)
                steps.push_back(step);
        std::sort(steps.begin(), steps.end());
        steps.erase(std::unique(steps.begin(), steps.end()), steps.end());
        if (first) {
            common = std::move(steps);
            first = false;
        } else {
            std::vector<int> both;
            std::set_intersection(common.begin(), common.end(), steps.begin(), steps.end(), std::back_inserter(both));
            common = std::move(both);
        }
    }
    QList<QPair<int, int>> ranges;
    for (int step : common) {
        const int frame = m_timelineStart + step;
        if (!ranges.isEmpty() && ranges.back().second == frame - 1)
            ranges.back().second = frame;
        else
            ranges.append({ frame, frame });
    }
    return ranges;
}

void FluidSystem::simulate(QRhiCommandBuffer *cb, const Scene *scene, float seconds, ParticleSystem *particles)
{
    m_pending = false;
    m_stepsLastFrame = 0;
    m_drawn = 0;
    m_voxels = 0;
    m_retiredBefore = std::move(m_retired);
    m_retired.clear();
    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    if (m_pendingUpload) { // the distance stand-in's pixel, from initialize()
        rub->merge(m_pendingUpload);
        m_pendingUpload->release();
        m_pendingUpload = nullptr;
    }
    // Read back since: frame headers (confirm the frame, or drop it if some bricks had no slot)
    // and pool counters (which pages the next frames bind).
    for (auto it = m_readbacks.begin(); it != m_readbacks.end();) {
        if (!it->done) {
            ++it;
            continue;
        }
        auto vol = m_volumes.find(it->volume);
        if (vol != m_volumes.end() && vol->second.generation == it->generation && it->result.data.size() >= 4) {
            Volume &v = vol->second;
            if (it->step < 0) {
                quint32 taken = 0; // ("slots" is a Qt keyword)
                std::memcpy(&taken, it->result.data.constData(), 4);
                v.knownSlots = qMax(v.knownSlots, taken);
            } else if (auto frame = v.frames.find(it->step); frame != v.frames.end() && it->result.data.size() >= 8) {
                quint32 header[2] = {};
                std::memcpy(header, it->result.data.constData(), 8);
                if (header[1] == 0) {
                    frame->second.confirmed = true;
                    frame->second.bricks = int(header[0]);
                } else {
                    retire(frame->second.table);
                    v.frames.erase(frame);
                }
            }
        }
        it = m_readbacks.erase(it);
    }
    QRhiResourceUpdateBatch *readbacks = nullptr; // this frame's, after the compute passes

    if (!m_supported || !scene) {
        for (auto &[id, v] : m_volumes)
            retire(v);
        m_volumes.clear();
        cb->resourceUpdate(rub);
        return;
    }
    const Timeline &timeline = scene->timeline();
    const double fps = qMax(1.0, timeline.fps);
    const float dt = float(1.0 / fps);
    const int target = qMax(0, int(std::floor(double(seconds) * fps + 1e-4)));
    m_timelineStart = timeline.start;
    const quint32 stride = quint32(m_rhi->ubufAligned(kFluidUbufSize));

    std::vector<const Entity *> sources;
    std::vector<Entity> sourceReference;
    for (const Entity &e : scene->entities()) {
        if (e.fluidSource) {
            sources.push_back(&e);
            sourceReference.push_back(at(e, timeline.start));
        }
    }

    struct Dispatch
    {
        QRhiComputePipeline *pipe;
        QRhiShaderResourceBindings *srb;
        quint32 offset; // dynamic offset (pass bindings) or ~0 (clear)
        int gx, gy, gz;
    };
    std::vector<Dispatch> dispatches;
    double budget = FrameBudget;
    for (auto &[id, v] : m_volumes)
        v.seen = false;
    // The To Smoke emitters (their particles as simulated this frame, before this).
    const std::vector<ParticleSystem::SmokeEmitter> smokes = particles ? particles->smokes() : std::vector<ParticleSystem::SmokeEmitter>();
    const quint32 splatStride = quint32(m_rhi->ubufAligned(kSplatUbufSize));

    for (const Entity &entity : scene->entities()) {
        if (!entity.fluid || !entity.fluid->enabled)
            continue;
        Volume &v = m_volumes[entity.id];
        v.seen = true;
        // Any pass recorded for this volume changes its fields (but see Particles mode).
        struct RevisionGuard
        {
            Volume &v;
            const std::vector<Dispatch> &d;
            size_t before;
            bool manual = false;
            ~RevisionGuard()
            {
                if (!manual && d.size() > before)
                    ++v.revision;
            }
        } revisionGuard { v, dispatches, dispatches.size() };
        const FluidVolume &f = *entity.fluid;
        v.settings = f;
        v.model = boxFrame(entity.transform);
        v.model.scale(f.size);

        // File mode: this frame's file of the sequence (VdbCache: read in the background, a few
        // frames ahead). Until it's read the last one stays on screen and the frame isn't done.
        const bool fileMode = f.mode == FluidVolume::File;
        std::shared_ptr<const VdbFrame> file;
        if (fileMode) {
            const int maxVoxels = FluidVolume::MaxFileAxis; // the file's own resolution, up to that
            const int number = timeline.start + target + f.frameOffset;
            if (f.file.isEmpty()) {
                file = std::make_shared<VdbFrame>(); // nothing to read: an empty grid
            } else {
                file = VdbCache::instance().frame(VdbSequence::frameFile(f.file, number), maxVoxels);
                for (int ahead = 1; ahead <= 3; ++ahead)
                    VdbCache::instance().prefetch(VdbSequence::frameFile(f.file, number + ahead), maxVoxels);
            }
            if (!file) {
                m_pending = true;
                if (v.fileMode && v.divergence) {
                    m_voxels += quint64(v.nx) * quint64(v.ny) * quint64(v.nz);
                    ++m_drawn;
                }
                continue;
            }
            if (file->error != v.fileError) {
                v.fileError = file->error;
                if (!file->error.isEmpty())
                    qWarning("Fluid Volume \"%s\": %s", qPrintable(entity.name), qPrintable(file->error));
            }
        }

        // The grid: cubic voxels, `resolution` along the longest side; in File mode the file's,
        // rounded up to multiples of 8 voxels (a simulation's box grows from frame to frame: the
        // textures are made again less often), the box from its first voxel's corner.
        float voxel = 0.0f;
        int nx = 0, ny = 0, nz = 0;
        if (fileMode) {
            auto padded = [](int n) { return qMax(8, (n + 7) / 8 * 8); };
            nx = padded(file->nx);
            ny = padded(file->ny);
            nz = padded(file->nz);
            voxel = file->voxelSize > 0.0f ? file->voxelSize : 1.0f;
            QMatrix4x4 box = file->indexToWorld; // the unit box -> the padded grid, in world space
            box.translate(0.5f * float(nx) - 0.5f, 0.5f * float(ny) - 0.5f, 0.5f * float(nz) - 0.5f);
            box.scale(float(nx), float(ny), float(nz));
            v.model = boxFrame(entity.transform) * box;
        } else {
            const float longest = qMax(f.size.x(), qMax(f.size.y(), f.size.z()));
            voxel = longest / float(qMax(1, f.resolution));
            nx = qMax(1, int(std::lround(f.size.x() / voxel)));
            ny = qMax(1, int(std::lround(f.size.y() / voxel)));
            nz = qMax(1, int(std::lround(f.size.z() / voxel)));
        }
        if (!v.divergence || nx != v.nx || ny != v.ny || nz != v.nz || fileMode != v.fileMode) {
            retire(v);
            v.nx = nx;
            v.ny = ny;
            v.nz = nz;
            v.fileMode = fileMode;
            v.file.reset();
            // File mode draws the density only (the file is uploaded into density[d]): the
            // simulation's other fields, and the other density, as stand-ins.
            const int sx = fileMode ? 1 : nx, sy = fileMode ? 1 : ny, sz = fileMode ? 1 : nz;
            const auto flags = QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore;
            for (int i = 0; i < 2; ++i) {
                const bool standIn = fileMode && i != v.d;
                v.velocity[size_t(i)].reset(m_rhi->newTexture(QRhiTexture::RGBA16F, sx, sy, sz, 1, flags));
                v.density[size_t(i)].reset(m_rhi->newTexture(QRhiTexture::RGBA16F, standIn ? 1 : nx, standIn ? 1 : ny,
                                                             standIn ? 1 : nz, 1, flags));
                v.pressure[size_t(i)].reset(m_rhi->newTexture(QRhiTexture::R32F, sx, sy, sz, 1, flags));
                for (auto *t : { v.velocity[size_t(i)].get(), v.density[size_t(i)].get(), v.pressure[size_t(i)].get() }) {
                    t->create();
                    fixVolumeStorageView(m_rhi, t);
                }
            }
            v.divergence.reset(m_rhi->newTexture(QRhiTexture::R32F, sx, sy, sz, 1, flags));
            v.divergence->create();
            fixVolumeStorageView(m_rhi, v.divergence.get());
            v.stepUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, quint32(MaxStepsPerFrame) * stride));
            v.stepUniforms->create();
            v.clearUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 16));
            v.clearUniforms->create();
            v.drawUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kVolumeUbufSize));
            v.drawUniforms->create();
            using B = QRhiShaderResourceBinding;
            const auto cs = B::ComputeStage;
            for (int i = 0; i < 2; ++i) {
                v.clearSrbs[size_t(i)].reset(m_rhi->newShaderResourceBindings());
                v.clearSrbs[size_t(i)]->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()),
                                                      B::imageStore(1, cs, v.velocity[size_t(i)].get(), 0),
                                                      B::imageStore(2, cs, v.density[size_t(i)].get(), 0),
                                                      B::imageStore(3, cs, v.pressure[size_t(i)].get(), 0),
                                                      B::imageStore(4, cs, v.divergence.get(), 0) });
                v.clearSrbs[size_t(i)]->create();
            }
            v.stepsDone = -1;
            v.particleSeconds = -1.0f; // new textures: Particles mode splats into them as new
            v.snapshotBytes = quint64(nx) * quint64(ny) * quint64(nz) * (8 + 8 + 4 + 2); // + rest fields at 1/8
        }
        v.voxelSize = voxel;
        m_voxels += quint64(nx) * quint64(ny) * quint64(nz);
        ++m_drawn;

        // To Smoke emitters feeding this volume: their sums per voxel (made when first fed; the
        // passes bind it, so their binding sets are made again), cleared by a pass at first.
        std::vector<ParticleSystem::SmokeEmitter> feeding;
        for (const ParticleSystem::SmokeEmitter &s : smokes)
            if (s.smoke.volume == entity.id && int(feeding.size()) < MaxSmokeEmitters)
                feeding.push_back(s);
        if (!feeding.empty() && !v.accum && m_splatPipe && m_accumClearPipe && m_resolvePipe) {
            v.accum.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::StorageBuffer,
                                           quint32(quint64(nx) * quint64(ny) * quint64(nz) * kAccumStride * 4)));
            if (v.accum->create()) {
                for (auto &[key, s] : v.srbs)
                    retire(s);
                v.srbs.clear();
                using B = QRhiShaderResourceBinding;
                v.accumClearSrb.reset(m_rhi->newShaderResourceBindings());
                v.accumClearSrb->setBindings({ B::uniformBuffer(0, B::ComputeStage, v.clearUniforms.get()),
                                               B::bufferLoadStore(1, B::ComputeStage, v.accum.get()) });
                v.accumClearSrb->create();
                dispatches.push_back({ m_accumClearPipe.get(), v.accumClearSrb.get(), ~0u, groups(nx), groups(ny), groups(nz) });
            } else {
                retire(v.accum);
            }
        }
        // The splat passes: SplatBufs (one per emitter and step, written into `splatData`, uploaded
        // after), and a dispatch per emitter over its particles into the sums.
        QByteArray splatData;
        auto splatBlocks = [&](int blocks) {
            if (blocks > v.splatBlocks) {
                retire(v.splatUniforms);
                v.splatBlocks = qMax(blocks, v.splatBlocks * 2);
                v.splatUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer,
                                                       quint32(v.splatBlocks) * splatStride));
                v.splatUniforms->create();
            }
            splatData = QByteArray(qsizetype(blocks) * splatStride, '\0');
        };
        auto splat = [&](int block, const ParticleSystem::SmokeEmitter &s, const Transform &boxTransform, const QVector3D &size) {
            // World -> grid: into the box's frame, then voxels from its corner.
            QMatrix4x4 toGrid;
            toGrid.scale(1.0f / voxel);
            toGrid.translate(size * 0.5f);
            toGrid *= boxFrame(boxTransform).inverted();
            float *u = reinterpret_cast<float *>(splatData.data() + qsizetype(block) * splatStride);
            std::memcpy(u, toGrid.constData(), 64);
            const quint32 grid[4] = { quint32(nx), quint32(ny), quint32(nz), quint32(s.capacity) };
            std::memcpy(u + 16, grid, sizeof(grid));
            u[20] = s.smoke.density; // amounts: smoke, heat, velocity share, radius
            u[21] = s.smoke.temperature;
            u[22] = s.smoke.velocity;
            u[23] = s.smoke.radius;
            u[24] = voxel; // params: voxel size, radius cap (voxels)
            u[25] = SmokeRadiusCap;
            using B = QRhiShaderResourceBinding;
            const auto cs = B::ComputeStage;
            std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
            srb->setBindings({ B::uniformBufferWithDynamicOffset(0, cs, v.splatUniforms.get(), kSplatUbufSize),
                               B::bufferLoad(1, cs, s.particles), B::bufferLoadStore(2, cs, v.accum.get()) });
            srb->create();
            dispatches.push_back({ m_splatPipe.get(), srb.get(), quint32(block) * splatStride, (s.capacity + 255) / 256, 1, 1 });
            retire(srb); // lives until the frames using it are done
        };

        // File mode: no simulation; the file's grid, uploaded when the frame changed.
        if (fileMode) {
            revisionGuard.manual = true;
            v.settings.detail = 0.0f; // no rest coordinates without a simulation
            v.shown = false;
            if (!v.snapshots.empty() || !v.frames.empty())
                dropSnapshots(v);
            v.stepsDone = 0;        // drawn (the fields are this frame's)
            v.reference = Entity(); // back to Simulate: from cleared fields
            if (file != v.file) {
                // A slice per upload entry (a 3D texture's layer is its slice), the padding zero.
                const size_t row = size_t(nx) * 4; // halves
                QList<QRhiTextureUploadEntry> entries;
                entries.reserve(nz);
                for (int z = 0; z < nz; ++z) {
                    QByteArray slice(qsizetype(row * size_t(ny) * 2), '\0');
                    if (z < file->nz && !file->texels.empty()) {
                        auto *out = reinterpret_cast<quint16 *>(slice.data());
                        for (int y = 0; y < file->ny; ++y)
                            std::memcpy(out + size_t(y) * row,
                                        file->texels.data() + (size_t(z) * size_t(file->ny) + size_t(y)) * size_t(file->nx) * 4,
                                        size_t(file->nx) * 4 * 2);
                    }
                    entries.append(QRhiTextureUploadEntry(z, 0, QRhiTextureSubresourceUploadDescription(slice)));
                }
                QRhiTextureUploadDescription upload;
                upload.setEntries(entries.cbegin(), entries.cend());
                rub->uploadTexture(v.density[size_t(v.d)].get(), upload);
                v.file = file;
                ++v.revision;
            }
            continue;
        }

        // Particles mode: no simulation; the particles as they are now are the smoke.
        if (f.mode == FluidVolume::Particles) {
            // The same particles splat into the same fields: a new revision only when they changed.
            {
                revisionGuard.manual = true;
                std::vector<Entity> emitters;
                std::vector<int> steps;
                for (const ParticleSystem::SmokeEmitter &s : feeding) {
                    if (const Entity *e = scene->entity(s.id))
                        emitters.push_back(*e);
                    steps.push_back(s.stepsDone);
                }
                if (seconds != v.particleSeconds || steps != v.particleSteps || !sameEntities(emitters, v.particleEmitters)
                    || v.stepsDone != 0) {
                    v.particleSeconds = seconds;
                    v.particleSteps = std::move(steps);
                    v.particleEmitters = std::move(emitters);
                    ++v.revision;
                }
            }
            v.settings.detail = 0.0f; // no rest coordinates without a simulation
            v.shown = false;
            if (!v.snapshots.empty() || !v.frames.empty())
                dropSnapshots(v);
            v.stepsDone = 0;        // drawn (the fields are this frame's)
            v.reference = Entity(); // back to Simulate: from cleared fields
            const quint32 grid[4] = { quint32(nx), quint32(ny), quint32(nz), 0 };
            rub->updateDynamicBuffer(v.clearUniforms.get(), 0, 16, grid);
            if (feeding.empty() || !v.accum) {
                dispatches.push_back({ m_clearPipe.get(), v.clearSrbs[size_t(v.d)].get(), ~0u, groups(nx), groups(ny), groups(nz) });
                continue;
            }
            splatBlocks(int(feeding.size()));
            for (size_t i = 0; i < feeding.size(); ++i)
                splat(int(i), feeding[i], entity.transform, f.size);
            rub->updateDynamicBuffer(v.splatUniforms.get(), 0, quint32(splatData.size()), splatData.constData());
            using B = QRhiShaderResourceBinding;
            const auto cs = B::ComputeStage;
            std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
            srb->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()), B::bufferLoadStore(1, cs, v.accum.get()),
                               B::imageStore(2, cs, v.density[size_t(v.d)].get(), 0) });
            srb->create();
            dispatches.push_back({ m_resolvePipe.get(), srb.get(), ~0u, groups(nx), groups(ny), groups(nz) });
            retire(srb);
            continue;
        }

        // Simulate: the emitters it steps (ParticleSystem::stepDriven()), in lockstep with it: one
        // that isn't at the volume's step (edited, or the volume went back) starts both over.
        std::vector<ParticleSystem::SmokeEmitter> driven;
        for (const ParticleSystem::SmokeEmitter &s : feeding)
            if (s.driven)
                driven.push_back(s);
        const bool stepsParticles = !driven.empty() && v.accum && particles;
        std::vector<Entity> volumeSources = sourceReference; // the sources, and the emitters it steps
        for (const ParticleSystem::SmokeEmitter &s : driven)
            if (const Entity *e = scene->entity(s.id))
                volumeSources.push_back(at(*e, timeline.start));

        const Entity reference = at(entity, timeline.start);
        if (!v.reference.fluid || !reference.fluid->sameSimulation(*v.reference.fluid) || reference.transform != v.reference.transform
            || reference.animation != v.reference.animation || !sameEntities(volumeSources, v.sourceReference)) {
            v.reference = reference;
            v.sourceReference = volumeSources;
            v.stepsDone = -1;
            dropSnapshots(v);
        }
        const int gx = groups(nx), gy = groups(ny), gz = groups(nz);
        {
            const quint32 grid[4] = { quint32(nx), quint32(ny), quint32(nz), 0 };
            rub->updateDynamicBuffer(v.clearUniforms.get(), 0, 16, grid); // clear and copy passes
        }

        // Without emission the frames keep only the smoke (half the memory), and the flame only
        // when it's drawn; switching drops them.
        const bool smokeOnly = f.emission <= 0.0f;
        const bool keepFlame = f.combustion && f.flame > 0.0f;
        if (smokeOnly != v.smokeOnly || keepFlame != v.keepFlame) {
            dropFrames(v);
            v.smokeOnly = smokeOnly;
            v.keepFlame = keepFlame;
        }

        // A cached frame: drawn as it is (unpacked once), the simulation stays where it was.
        v.shown = false;
        if (target != v.stepsDone && m_unpackPipe) {
            const auto cached = v.frames.find(target);
            if (cached != v.frames.end() && cached->second.confirmed) {
                if (!v.unpacked) {
                    v.unpacked.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, nx, ny, nz, 1,
                                                       QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore));
                    if (v.unpacked->create())
                        fixVolumeStorageView(m_rhi, v.unpacked.get());
                    else
                        retire(v.unpacked);
                }
                if (v.unpacked) {
                    if (v.unpackedStep != target) {
                        using B = QRhiShaderResourceBinding;
                        const auto cs = B::ComputeStage;
                        const CachedFrame &f = cached->second;
                        std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
                        QRhiTexture *pageA = v.pages[size_t(f.page)].get();
                        QRhiTexture *pageB = size_t(f.page + 1) < v.pages.size() ? v.pages[size_t(f.page + 1)].get() : pageA;
                        if (f.rest && !v.unpackedRest[0] && makeRest(v, v.unpackedRest))
                            retire(v.drawSrbs[4]), retire(v.shadowSrbs[4]); // now with the rest fields
                        const bool rest = f.rest && v.unpackedRest[0];
                        // Without rest coordinates the frame writes none: any storage textures do.
                        QRhiTexture *restOutA = rest ? v.unpackedRest[0].get() : m_layoutVolume.get();
                        QRhiTexture *restOutB = rest ? v.unpackedRest[1].get() : m_spareRestOut.get();
                        srb->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()),
                                           B::sampledTexture(1, cs, pageA, m_nearest.get()),
                                           B::sampledTexture(2, cs, pageB, m_nearest.get()), B::bufferLoad(3, cs, f.table.get()),
                                           B::imageStore(4, cs, v.unpacked.get(), 0), B::imageStore(5, cs, restOutA, 0),
                                           B::imageStore(6, cs, restOutB, 0) });
                        srb->create();
                        dispatches.push_back({ m_unpackPipe.get(), srb.get(), ~0u, gx, gy, gz });
                        retire(srb);
                        v.unpackedStep = target;
                        // the draw's binding sets read `unpacked`: the same texture, nothing to remake
                    }
                    v.shown = true;
                    continue;
                }
            }
        }

        // Detail: the rest fields (made when first used; turning it on simulates again).
        const bool detail = f.detail > 0.0f && m_pipes[Rest] && m_copyRestPipe;
        if (detail && !v.restA[0]) {
            if (!makeRest(v, v.restA) || !makeRest(v, v.restB)) {
                for (auto *pair : { &v.restA, &v.restB })
                    for (auto &t : *pair)
                        retire(t);
            }
            v.r = 0;
        }
        const bool rest = detail && v.restA[0];
        const int hgx = groups((nx + 1) / 2), hgy = groups((ny + 1) / 2), hgz = groups((nz + 1) / 2);

        // The cache: back in time (or before any step), or ahead past a snapshot, start from the
        // nearest snapshot at or before the frame; back in time without one, from the start.
        // Stepping particles: no snapshots (they have none), and in lockstep with each emitter.
        if (stepsParticles) {
            for (const ParticleSystem::SmokeEmitter &s : driven)
                if (s.stepsDone != qMax(v.stepsDone, 0))
                    v.stepsDone = -1;
        }
        auto best = v.snapshots.upper_bound(target); // the first after the frame
        const int snapshotStep = best == v.snapshots.begin() || stepsParticles ? -1 : std::prev(best)->first;
        if (target < v.stepsDone && snapshotStep < 0)
            v.stepsDone = -1;
        else if (snapshotStep > 0 && (target < v.stepsDone || snapshotStep > v.stepsDone)) {
            const Snapshot &snapshot = std::prev(best)->second;
            QRhiTexture *const from[3] = { snapshot.fields[0].get(), snapshot.fields[1].get(), snapshot.fields[2].get() };
            QRhiTexture *const to[3] = { v.velocity[0].get(), v.density[0].get(), v.pressure[0].get() };
            dispatches.push_back({ m_copyPipe.get(), copyBindings(v, from, to), ~0u, gx, gy, gz });
            if (snapshot.rest[0] && v.restA[0]) {
                QRhiTexture *const restFrom[2] = { snapshot.rest[0].get(), snapshot.rest[1].get() };
                QRhiTexture *const restTo[2] = { v.restA[0].get(), v.restB[0].get() };
                dispatches.push_back({ m_copyRestPipe.get(), copyRestBindings(v, restFrom, restTo), ~0u, groups((nx + 1) / 2),
                                       groups((ny + 1) / 2), groups((nz + 1) / 2) });
            }
            v.v = v.d = v.p = v.r = 0;
            v.stepsDone = snapshotStep;
        }
        if (v.stepsDone < 0) { // from cleared fields
            for (auto &s : v.clearSrbs)
                dispatches.push_back({ m_clearPipe.get(), s.get(), ~0u, gx, gy, gz });
            v.v = v.d = v.p = v.r = 0;
            v.stepsDone = 0;
        }

        // Steps due this frame, within what's left of the budget (at least one).
        const bool macCormack = f.advection == FluidVolume::MacCormack && m_pipes[AdvectCorrect];
        if (macCormack && !v.predictedVelocity) {
            const auto flags = QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore;
            v.predictedVelocity.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, nx, ny, nz, 1, flags));
            v.predictedDensity.reset(m_rhi->newTexture(QRhiTexture::RGBA16F, nx, ny, nz, 1, flags));
            for (auto *t : { v.predictedVelocity.get(), v.predictedDensity.get() }) {
                t->create();
                fixVolumeStorageView(m_rhi, t);
            }
        }
        const double stepCost = double(nx) * ny * nz * (5 + (macCormack ? 1 : 0) + (rest ? 0.25 : 0.0) + f.pressureIterations);
        const int affordable = int(qBound(1.0, budget / stepCost, double(MaxStepsPerFrame)));
        const int count = qMin(target - v.stepsDone, affordable);
        if (count <= 0)
            continue;
        budget = qMax(0.0, budget - stepCost * count);
        if (target - v.stepsDone > count)
            m_pending = true;

        // Snapshots every `interval` steps: as many as fit their share of the budget over the timeline.
        const int frames = qMax(1, timeline.end - timeline.start + 1);
        const quint64 snapshotBudget = quint64(double(m_cacheBudget) * (1.0 - FrameShare));
        const int fitting = int(qMax<quint64>(1, snapshotBudget / qMax<quint64>(1, v.snapshotBytes)));
        const int interval = qMax(MinSnapshotInterval, (frames + fitting - 1) / fitting);
        for (auto it = v.snapshots.begin(); it != v.snapshots.end();) { // after a longer timeline
            if (it->first % interval != 0) {
                for (auto &t : it->second.fields)
                    retire(t);
                for (auto &t : it->second.rest)
                    retire(t);
                it = v.snapshots.erase(it);
            } else {
                ++it;
            }
        }

        // The emitters' steps, one dispatch each, to put between the volume's.
        std::vector<std::vector<ParticleSystem::StepDispatch>> particleSteps(driven.size());
        if (stepsParticles) {
            for (size_t e = 0; e < driven.size(); ++e)
                if (!particles->stepDriven(rub, driven[e].id, v.stepsDone, count, &particleSteps[e]))
                    particleSteps[e].clear();
            splatBlocks(count * int(driven.size()));
        }

        QByteArray data(qsizetype(count) * stride, '\0');
        bool packed = false; // a frame went to the cache: read the pool counter back after
        for (int i = 0; i < count; ++i) {
            const int k = v.stepsDone + i;
            const Entity box = at(entity, timeline.start + k); // the volume during this step
            const FluidVolume &bf = *box.fluid;
            // World -> grid: into the box's frame, then voxels from its corner.
            const QMatrix4x4 frame = boxFrame(box.transform);
            const QMatrix4x4 toLocal = frame.inverted();
            const QVector3D half = bf.size * 0.5f;
            auto toGrid = [&](const QVector3D &world) { return (toLocal.map(world) + half) / voxel; };
            const QVector3D up = toLocal.mapVector(QVector3D(0.0f, 1.0f, 0.0f)).normalized();

            float *u = reinterpret_cast<float *>(data.data() + qsizetype(i) * stride);
            int sourceCount = 0;
            for (const Entity *se : sources) {
                if (sourceCount == MaxSources)
                    break;
                const Entity s = at(*se, timeline.start + k);
                if (!s.fluidSource->enabled)
                    continue;
                const QVector3D c = toGrid(s.transform.position);
                const QVector3D vel = toLocal.mapVector(s.fluidSource->velocity) / voxel;
                float *src = u + 20 + sourceCount * 12;
                src[0] = c.x(); src[1] = c.y(); src[2] = c.z(); src[3] = s.fluidSource->radius / voxel;
                src[4] = s.fluidSource->density; src[5] = s.fluidSource->temperature; src[6] = s.fluidSource->fuel;
                src[8] = vel.x(); src[9] = vel.y(); src[10] = vel.z();
                ++sourceCount;
            }
            const quint32 grid[4] = { quint32(nx), quint32(ny), quint32(nz), quint32(sourceCount) };
            std::memcpy(u, grid, sizeof(grid));
            u[4] = dt;                              // step: dt, time at its end, voxel size
            u[5] = float((k + 1) * double(dt));
            u[6] = voxel;
            u[8] = bf.dissipation;                  // solver
            u[9] = bf.cooling;
            u[10] = bf.buoyancy;
            u[11] = bf.weight;
            u[12] = bf.vorticity;                   // solver2
            // Stratified air: its temperature at a grid point p is solver2.y * dot(p, up) +
            // solver2.z, 0 at the box's lowest corner, rising by ambientLapse per world unit.
            float lowest = 0.0f;
            for (int c = 0; c < 8; ++c) {
                const QVector3D corner(c & 1 ? float(nx) : 0.0f, c & 2 ? float(ny) : 0.0f, c & 4 ? float(nz) : 0.0f);
                lowest = qMin(lowest, QVector3D::dotProduct(corner, up));
            }
            u[13] = bf.ambientLapse * voxel;        // per voxel of height
            u[14] = -u[13] * lowest;
            u[16] = up.x(); u[17] = up.y(); u[18] = up.z(); // up, in grid axes
            float *burn = u + 20 + MaxSources * 12;  // combustion, combustion2
            burn[0] = bf.ignitionTemperature;
            burn[1] = bf.burnRate;
            burn[2] = bf.fuelInefficiency;
            burn[3] = bf.temperatureOutput;
            burn[4] = bf.gasRelease;
            burn[5] = bf.flameLifespan;
            burn[6] = bf.smokeOutput;
            burn[7] = bf.combustion ? 1.0f : 0.0f;

            // The particles first: each emitter's step, then their sums for the source pass.
            if (stepsParticles) {
                for (size_t e = 0; e < driven.size(); ++e) {
                    if (particleSteps[e].size() != size_t(count))
                        continue;
                    const ParticleSystem::StepDispatch &d = particleSteps[e][size_t(i)];
                    dispatches.push_back({ d.pipeline, d.srb, d.offset, d.groups, 1, 1 });
                }
                dispatches.push_back({ m_accumClearPipe.get(), v.accumClearSrb.get(), ~0u, gx, gy, gz });
                for (size_t e = 0; e < driven.size(); ++e)
                    if (particleSteps[e].size() == size_t(count))
                        splat(i * int(driven.size()) + int(e), driven[e], box.transform, bf.size);
                u[15] = 1.0f; // solver2.w: particleSourceAt() reads the sums
            }

            // The step's passes, swapping each pair after its output is written.
            const quint32 offset = quint32(i) * stride;
            auto pass = [&](Pass p) { dispatches.push_back({ m_pipes[p].get(), passBindings(v, p), offset, gx, gy, gz }); };
            pass(Source);
            v.v ^= 1;
            v.d ^= 1;
            if (macCormack) {
                pass(AdvectPredict);
                pass(AdvectCorrect);
            } else {
                pass(Advect);
            }
            v.v ^= 1;
            v.d ^= 1;
            pass(Forces);
            v.v ^= 1;
            if (bf.combustion) { // fuel into heat, flame, smoke and expansion (velocity.w)
                pass(Combustion);
                v.v ^= 1;
                v.d ^= 1;
            }
            pass(Divergence);
            for (int it = 0; it < bf.pressureIterations; ++it) {
                pass(Pressure);
                v.p ^= 1;
            }
            pass(Project);
            v.v ^= 1;
            if (rest) { // the rest coordinates, carried by the velocity; reset in turn
                const int period = qMax(2, f.detailPeriod);
                const int phase = k % period;
                u[19] = float((k == 0 || phase == 0 ? 1 : 0) | (k == 0 || phase == period / 2 ? 2 : 0));
                dispatches.push_back({ m_pipes[Rest].get(), passBindings(v, Rest), offset, hgx, hgy, hgz });
                v.r ^= 1;
            }

            // This frame (k + 1 steps), sparse, for drawing it again: its bricks take the pool's
            // next slots (the GPU counter). Bound: the page the known count is in and the next, so
            // the frames since the last read-back have a page and more to go into.
            const int done = k + 1;
            const int allBricks = gx * gy * gz;
            const quint64 frameBudget = quint64(double(m_cacheBudget) * FrameShare);
            const int maxPages = int(frameBudget / PageBytes);
            const int page = int(v.knownSlots / quint32(PageSlots));
            if (!v.frames.count(done) && m_packPipe && page < maxPages) {
                for (int p = int(v.pages.size()); p <= qMin(page + 1, maxPages - 1); ++p) {
                    std::unique_ptr<QRhiTexture> pool(m_rhi->newTexture(QRhiTexture::RGBA8, 256, 256, 256, 1,
                                                                        QRhiTexture::ThreeDimensional
                                                                            | QRhiTexture::UsedWithLoadStore));
                    if (!pool->create())
                        break;
                    fixVolumeStorageView(m_rhi, pool.get());
                    v.pages.push_back(std::move(pool));
                }
                if (!v.counter) {
                    v.counter.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::StorageBuffer, 16));
                    if (v.counter->create()) {
                        const quint32 zero[4] = {};
                        rub->uploadStaticBuffer(v.counter.get(), 0, 16, zero);
                    } else {
                        retire(v.counter);
                    }
                }
                CachedFrame frame;
                frame.page = page;
                frame.rest = rest;
                frame.table.reset(m_rhi->newBuffer(QRhiBuffer::Immutable, QRhiBuffer::StorageBuffer,
                                                   quint32(16 + 4 * allBricks)));
                if (page < int(v.pages.size()) && v.counter && frame.table->create()) {
                    const int bound = page + 1 < int(v.pages.size()) ? 2 : 1;
                    const quint32 header[4] = { 0, 0, quint32(page),
                                                quint32((v.smokeOnly ? 1 : 0) | (bound == 2 ? 2 : 0) | (rest ? 4 : 0)
                                                        | (v.keepFlame ? 8 : 0)) };
                    rub->uploadStaticBuffer(frame.table.get(), 0, 16, header);
                    QRhiTexture *pageA = v.pages[size_t(page)].get();
                    QRhiTexture *pageB = bound == 2 ? v.pages[size_t(page + 1)].get() : m_spareBrickPage.get();
                    using B = QRhiShaderResourceBinding;
                    const auto cs = B::ComputeStage;
                    std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
                    srb->setBindings({ B::uniformBuffer(0, cs, v.clearUniforms.get()),
                                       B::sampledTexture(1, cs, v.density[size_t(v.d)].get(), m_nearest.get()),
                                       B::bufferLoadStore(2, cs, v.counter.get()), B::bufferLoadStore(3, cs, frame.table.get()),
                                       B::imageStore(4, cs, pageA, 0), B::imageStore(5, cs, pageB, 0),
                                       B::sampledTexture(6, cs, rest ? v.restA[size_t(v.r)].get() : m_layoutVolume.get(), m_nearest.get()),
                                       B::sampledTexture(7, cs, rest ? v.restB[size_t(v.r)].get() : m_layoutVolume.get(), m_nearest.get()) });
                    srb->create();
                    dispatches.push_back({ m_packPipe.get(), srb.get(), ~0u, gx, gy, gz });
                    retire(srb);
                    // Its header, read back after the passes (a later simulate() checks it).
                    if (!readbacks)
                        readbacks = m_rhi->nextResourceUpdateBatch();
                    Readback &r = m_readbacks.emplace_back();
                    r.volume = entity.id;
                    r.generation = v.generation;
                    r.step = done;
                    r.result.completed = [&r] { r.done = true; };
                    readbacks->readBackBuffer(frame.table.get(), 0, 8, &r.result);
                    v.frames.emplace(done, std::move(frame));
                    packed = true;
                }
            }

            // A snapshot of the fields after this step, if it's one of the cache's.
            if (done % interval == 0 && !v.snapshots.count(done) && m_copyPipe && !stepsParticles) {
                Snapshot snapshot;
                const auto flags = QRhiTexture::ThreeDimensional | QRhiTexture::UsedWithLoadStore;
                const QRhiTexture::Format formats[3] = { QRhiTexture::RGBA16F, QRhiTexture::RGBA16F, QRhiTexture::R32F };
                bool made = true;
                for (int f3 = 0; f3 < 3; ++f3) {
                    snapshot.fields[size_t(f3)].reset(m_rhi->newTexture(formats[f3], nx, ny, nz, 1, flags));
                    made = made && snapshot.fields[size_t(f3)]->create();
                    fixVolumeStorageView(m_rhi, snapshot.fields[size_t(f3)].get());
                }
                if (made && rest)
                    made = makeRest(v, snapshot.rest);
                if (made) {
                    QRhiTexture *const from[3] = { v.velocity[size_t(v.v)].get(), v.density[size_t(v.d)].get(),
                                                   v.pressure[size_t(v.p)].get() };
                    QRhiTexture *const to[3] = { snapshot.fields[0].get(), snapshot.fields[1].get(), snapshot.fields[2].get() };
                    dispatches.push_back({ m_copyPipe.get(), copyBindings(v, from, to), ~0u, gx, gy, gz });
                    if (rest) {
                        QRhiTexture *const restFrom[2] = { v.restA[size_t(v.r)].get(), v.restB[size_t(v.r)].get() };
                        QRhiTexture *const restTo[2] = { snapshot.rest[0].get(), snapshot.rest[1].get() };
                        dispatches.push_back({ m_copyRestPipe.get(), copyRestBindings(v, restFrom, restTo), ~0u, hgx, hgy, hgz });
                    }
                    v.snapshots.emplace(done, std::move(snapshot));
                } else {
                    for (auto &t : snapshot.fields) // out of video memory: no more snapshots
                        retire(t);
                    for (auto &t : snapshot.rest)
                        retire(t);
                }
            }
        }
        rub->updateDynamicBuffer(v.stepUniforms.get(), 0, quint32(data.size()), data.constData());
        if (!splatData.isEmpty())
            rub->updateDynamicBuffer(v.splatUniforms.get(), 0, quint32(splatData.size()), splatData.constData());
        v.stepsDone += count;
        m_stepsLastFrame += count;
        if (packed) {
            if (!readbacks)
                readbacks = m_rhi->nextResourceUpdateBatch();
            Readback &r = m_readbacks.emplace_back();
            r.volume = entity.id;
            r.generation = v.generation;
            r.step = -1;
            r.result.completed = [&r] { r.done = true; };
            readbacks->readBackBuffer(v.counter.get(), 0, 4, &r.result);
        }
    }
    for (auto it = m_volumes.begin(); it != m_volumes.end();) {
        if (it->second.seen) {
            ++it;
        } else {
            retire(it->second);
            it = m_volumes.erase(it);
        }
    }

    if (dispatches.empty()) {
        cb->resourceUpdate(rub);
        if (readbacks)
            cb->resourceUpdate(readbacks);
        return;
    }
    // One compute pass per dispatch: each pass reads what the one before wrote. On Direct3D 11 a
    // texture still bound for writing can't be bound for reading (the runtime unbinds the read,
    // which then gives zeros), and QRhi unbinds everything only when a pass begins.
    for (size_t i = 0; i < dispatches.size(); ++i) {
        const Dispatch &d = dispatches[i];
        cb->beginComputePass(i == 0 ? rub : nullptr);
        cb->setComputePipeline(d.pipe);
        if (d.offset == ~0u) {
            cb->setShaderResources(d.srb);
        } else {
            const QRhiCommandBuffer::DynamicOffset offset(0, d.offset);
            cb->setShaderResources(d.srb, 1, &offset);
        }
        cb->dispatch(d.gx, d.gy, d.gz);
        cb->endComputePass();
    }
    if (readbacks)
        cb->resourceUpdate(readbacks);
}

std::vector<FluidSystem::TracedVolume> FluidSystem::tracedVolumes(int limit) const
{
    std::vector<TracedVolume> out;
    if (!m_supported)
        return out;
    for (const auto &[id, v] : m_volumes) {
        if (v.stepsDone < 0 || !v.density[0])
            continue;
        TracedVolume t;
        t.id = id;
        t.density = v.shown ? v.unpacked.get() : v.density[size_t(v.d)].get();
        t.model = v.model;
        t.nx = v.nx;
        t.ny = v.ny;
        t.nz = v.nz;
        t.voxelSize = v.voxelSize;
        t.settings = v.settings;
        float c[4];
        putColor(c, v.settings.color);
        t.color = QVector3D(c[0], c[1], c[2]);
        putColor(c, v.settings.extinction);
        t.extinction = QVector3D(c[0], c[1], c[2]);
        putColor(c, v.settings.emissionColor);
        t.emissionColor = QVector3D(c[0], c[1], c[2]);
        t.revision = v.revision;
        t.step = v.shown ? v.unpackedStep : v.stepsDone;
        QRhiTexture *restA = v.shown ? v.unpackedRest[0].get() : v.restA[size_t(v.r)].get();
        QRhiTexture *restB = v.shown ? v.unpackedRest[1].get() : v.restB[size_t(v.r)].get();
        float detail[8];
        putDetail(detail, v.settings, restA && restB && v.settings.detail > 0.0f, t.step);
        if (detail[2] > 0.5f) {
            t.rest[0] = restA;
            t.rest[1] = restB;
            t.detail = detail[0];
            t.restWeight = detail[1];
            t.detailFrequency = QVector3D(detail[4], detail[5], detail[6]);
        }
        if (t.density)
            out.push_back(t);
    }
    std::sort(out.begin(), out.end(), [](const TracedVolume &a, const TracedVolume &b) { return a.id < b.id; });
    if (int(out.size()) > limit)
        out.resize(size_t(qMax(0, limit)));
    return out;
}

void FluidSystem::prepareDraw(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &clipViewProj, const QVector3D &eye,
                              const QVector3D &lightDirection, const QVector3D &lightColor, bool hasLight,
                              int shadowLight, const QSize &viewportPixels, float seconds)
{
    if (!m_supported)
        return;
    for (auto &[id, v] : m_volumes) {
        if (!v.drawUniforms)
            continue;
        float data[kVolumeUbufSize / 4] = {};
        std::memcpy(data, clipViewProj.constData(), 64);
        std::memcpy(data + 16, v.model.constData(), 64);
        std::memcpy(data + 32, v.model.inverted().constData(), 64);
        float *x = data + 48;
        x[0] = eye.x(); x[1] = eye.y(); x[2] = eye.z(); x[3] = 1.0f;
        x[4] = lightDirection.x(); x[5] = lightDirection.y(); x[6] = lightDirection.z(); x[7] = hasLight ? 1.0f : 0.0f;
        x[8] = lightColor.x(); x[9] = lightColor.y(); x[10] = lightColor.z();
        x[12] = v.settings.density;                 // look
        x[13] = float(v.settings.samples);
        x[14] = v.settings.emission;
        x[15] = m_sceneDistance ? 1.0f : 0.0f;
        putColor(x + 16, v.settings.color);
        putColor(x + 20, v.settings.emissionColor);
        x[24] = float(v.nx); x[25] = float(v.ny); x[26] = float(v.nz); x[27] = v.voxelSize;
        x[28] = float(viewportPixels.width());
        x[29] = float(viewportPixels.height());
        x[30] = seconds;
        x[31] = v.settings.anisotropy; // params.w
        putColor(x + 32, v.settings.extinction);
        x[36] = m_shadowMaps && hasLight ? float(shadowLight) : -1.0f; // shadow
        const bool rest = v.shown ? bool(v.unpackedRest[0]) : bool(v.restA[0]);
        putDetail(x + 40, v.settings, rest && v.settings.detail > 0.0f, v.shown ? v.unpackedStep : v.stepsDone);
        const QVector4D fire = fireUniform(v.settings);
        x[48] = fire.x(); x[49] = fire.y(); x[50] = fire.z(); x[51] = fire.w();
        rub->updateDynamicBuffer(v.drawUniforms.get(), 0, kVolumeUbufSize, data);
    }
}

void FluidSystem::draw(QRhiCommandBuffer *cb, const QRhiViewport &viewport)
{
    if (!m_supported || !m_drawPipe || !m_shadowMaps)
        return;
    for (auto &[id, v] : m_volumes) {
        if (!v.drawUniforms || v.stepsDone < 0)
            continue;
        const size_t slot = v.shown ? 4 : size_t(v.d * 2 + v.r);
        QRhiTexture *density = v.shown ? v.unpacked.get() : v.density[size_t(v.d)].get();
        QRhiTexture *restA = v.shown ? v.unpackedRest[0].get() : v.restA[size_t(v.r)].get();
        QRhiTexture *restB = v.shown ? v.unpackedRest[1].get() : v.restB[size_t(v.r)].get();
        auto &srb = v.drawSrbs[slot];
        if (!srb) {
            using B = QRhiShaderResourceBinding;
            srb.reset(m_rhi->newShaderResourceBindings());
            QList<QRhiShaderResourceBinding> bindings = {
                B::uniformBuffer(0, B::VertexStage | B::FragmentStage, v.drawUniforms.get()),
                B::sampledTexture(1, B::FragmentStage, density, m_linear.get()),
                B::sampledTexture(2, B::FragmentStage, m_sceneDistance ? m_sceneDistance : m_distanceStandIn.get(), m_nearest.get())
            };
            bindings.append(m_shadowMaps->directionalBindings(3, 4, 5));
            bindings.append(B::sampledTexture(6, B::FragmentStage, restA ? restA : m_layoutVolume.get(), m_linear.get()));
            bindings.append(B::sampledTexture(7, B::FragmentStage, restB ? restB : m_layoutVolume.get(), m_linear.get()));
            srb->setBindings(bindings.cbegin(), bindings.cend());
            srb->create();
        }
        for (QRhiGraphicsPipeline *pipe : { m_drawPipe.get(), m_drawAddPipe.get() }) {
            if (!pipe)
                continue; // one pipeline (dual-source) except on OpenGL
            cb->setGraphicsPipeline(pipe);
            cb->setViewport(viewport);
            cb->setShaderResources(srb.get());
            cb->draw(36);
        }
    }
}

void FluidSystem::createShadowPipeline(QRhiRenderPassDescriptor *translucencyRp)
{
    m_shadowPipe.reset();
    if (!m_supported || !translucencyRp)
        return;
    using G = QRhiGraphicsPipeline;
    m_shadowPipe.reset(m_rhi->newGraphicsPipeline());
    m_shadowPipe->setShaderStages({ { QRhiShaderStage::Vertex, loadShader(QStringLiteral("fluid_shadow.vert")) },
                                    { QRhiShaderStage::Fragment, loadShader(QStringLiteral("fluid_shadow.frag")) } });
    m_shadowPipe->setShaderResourceBindings(m_shadowLayout.get());
    m_shadowPipe->setRenderPassDescriptor(translucencyRp);
    // The faces toward the light: one fragment per texel, where the light enters the box (a
    // point light inside the box casts no volume shadow).
    m_shadowPipe->setCullMode(G::Back);
    // Like a blend material's shadow (ShadowMaps::createMaterialPipeline): rgb multiplied by
    // what gets through, a = the nearest linear depth.
    G::TargetBlend b;
    b.enable = true;
    b.srcColor = G::DstColor;
    b.dstColor = G::Zero;
    b.srcAlpha = G::One;
    b.dstAlpha = G::One;
    b.opAlpha = G::Min;
    m_shadowPipe->setTargetBlends({ b });
    if (!m_shadowPipe->create()) {
        qWarning("FluidSystem: the shadow pipeline can't be created");
        m_shadowPipe.reset();
    }
}

void FluidSystem::prepareShadows(QRhiResourceUpdateBatch *rub, const std::vector<ShadowMaps::TranslucentView> &views)
{
    m_shadowViewports.clear();
    if (!m_supported || !m_shadowPipe)
        return;
    const int count = qMin(int(views.size()), ShadowMaps::ViewCount);
    for (int i = 0; i < count; ++i)
        m_shadowViewports.push_back(views[size_t(i)].viewport);
    if (count == 0)
        return;
    for (auto &[id, v] : m_volumes) {
        if (!v.drawUniforms)
            continue;
        if (!v.shadowUniforms) {
            v.shadowUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer,
                                                    quint32(ShadowMaps::ViewCount) * m_shadowStride));
            v.shadowUniforms->create();
        }
        QByteArray data(qsizetype(count) * m_shadowStride, char(0));
        const QMatrix4x4 worldToBox = v.model.inverted();
        for (int i = 0; i < count; ++i) {
            const ShadowMaps::TranslucentView &view = views[size_t(i)];
            float *x = reinterpret_cast<float *>(data.data() + qsizetype(i) * m_shadowStride);
            std::memcpy(x, view.clip.constData(), 64);
            std::memcpy(x + 16, v.model.constData(), 64);
            std::memcpy(x + 32, worldToBox.constData(), 64);
            x[48] = view.light.x(); // light
            x[49] = view.light.y();
            x[50] = view.light.z();
            x[51] = view.point ? 1.0f : 0.0f;
            x[52] = view.point ? 1.0f : 0.0f; // view
            x[53] = view.nearPlane;
            x[54] = view.farPlane;
            x[56] = v.settings.density; // look
            x[57] = float(v.settings.samples);
            putColor(x + 60, v.settings.extinction);
            const bool rest = v.shown ? bool(v.unpackedRest[0]) : bool(v.restA[0]);
            putDetail(x + 64, v.settings, rest && v.settings.detail > 0.0f, v.shown ? v.unpackedStep : v.stepsDone);
        }
        rub->updateDynamicBuffer(v.shadowUniforms.get(), 0, quint32(data.size()), data.constData());
    }
}

void FluidSystem::drawShadows(QRhiCommandBuffer *cb)
{
    if (!m_supported || !m_shadowPipe || m_shadowViewports.empty())
        return;
    bool bound = false;
    for (auto &[id, v] : m_volumes) {
        if (!v.shadowUniforms || v.stepsDone < 0)
            continue;
        const size_t slot = v.shown ? 4 : size_t(v.d * 2 + v.r);
        QRhiTexture *density = v.shown ? v.unpacked.get() : v.density[size_t(v.d)].get();
        QRhiTexture *restA = v.shown ? v.unpackedRest[0].get() : v.restA[size_t(v.r)].get();
        QRhiTexture *restB = v.shown ? v.unpackedRest[1].get() : v.restB[size_t(v.r)].get();
        auto &srb = v.shadowSrbs[slot];
        if (!srb) {
            using B = QRhiShaderResourceBinding;
            srb.reset(m_rhi->newShaderResourceBindings());
            srb->setBindings({ B::uniformBufferWithDynamicOffset(0, B::VertexStage | B::FragmentStage, v.shadowUniforms.get(),
                                                                 kShadowUbufSize),
                               B::sampledTexture(1, B::FragmentStage, density, m_linear.get()),
                               B::sampledTexture(2, B::FragmentStage, restA ? restA : m_layoutVolume.get(), m_linear.get()),
                               B::sampledTexture(3, B::FragmentStage, restB ? restB : m_layoutVolume.get(), m_linear.get()) });
            srb->create();
        }
        if (!bound) {
            cb->setGraphicsPipeline(m_shadowPipe.get());
            bound = true;
        }
        for (size_t i = 0; i < m_shadowViewports.size(); ++i) {
            const QRectF &r = m_shadowViewports[i];
            cb->setViewport({ float(r.x()), float(r.y()), float(r.width()), float(r.height()) });
            const QRhiCommandBuffer::DynamicOffset offset(0, quint32(i) * m_shadowStride);
            cb->setShaderResources(srb.get(), 1, &offset);
            cb->draw(36);
        }
    }
}

int FluidSystem::shadowDrawCount() const
{
    if (!m_supported || !m_shadowPipe)
        return 0;
    int volumes = 0;
    for (const auto &[id, v] : m_volumes)
        volumes += v.shadowUniforms && v.stepsDone >= 0 ? 1 : 0;
    return volumes * int(m_shadowViewports.size());
}
