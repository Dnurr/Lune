#include "particles.h"
#include "shadernames.h"

#include <QFile>
#include <QImage>
#include <QVector2D>
#include <QtMath>
#include <rhi/qshaderbaker.h>
#include <cmath>
#include <cstring>

#include "engine/material/materialcompiler.h"
#include "engine/render/meshsdf.h"
#include "engine/scene/curve.h"
#include "engine/scene/animation.h"
#include "engine/scene/scene.h"

namespace
{
// Step in particles.comp (std430): mat4 emitter, vec4 time, uvec4 spawn, vec4 shape,
// vec4 velocity, vec4 life, vec4 startColor, vec4 endColor, uvec4 forces, uvec4 objects,
// uvec4 colliders.
constexpr int kStepSize = 64 + 10 * 16;
// Force in particles.comp (std430): mat4 transform, vec4 params0, params1, params2.
constexpr int kForceSize = 64 + 3 * 16;
// Collider in particles.comp (std430): mat4 toLocal, toWorld, toWorldBefore, vec4 grid,
// uvec4 size, vec4 response.
constexpr int kColliderSize = 3 * 64 + 3 * 16;
// SortBuf in particle_sort.comp: uvec4 pass, uvec4 sizes, vec4 eye, vec4 forward.
constexpr int kSortUbufSize = 64;
// SimBuf: uvec4 counts, vec4 params, vec4 graphParams[MAX_GRAPH_PARAMS].
constexpr int kSimUbufSize = 32 + ParticleGraph::MaxParams * 16;
// DrawBuf: mat4 viewProj, vec4 cameraRight, cameraUp, cameraPos, params, soft.
constexpr int kDrawUbufSize = 64 + 5 * 16;
constexpr int kWorkgroupSize = 256; // local_size_x in particles.comp

QShader loadShader(const QString &name)
{
    QFile f(QStringLiteral(":/shaders/") + name + QStringLiteral(".qsb"));
    if (!f.open(QIODevice::ReadOnly)) {
        qWarning("ParticleSystem: missing shader %s", qPrintable(name));
        return {};
    }
    return withReflectedMemberNames(QShader::fromSerialized(f.readAll()));
}

float linear(float c)
{
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}

// Linear RGB times `scale`, and `alpha`.
void putColor(float *v, const QColor &c, float scale, float alpha)
{
    v[0] = linear(float(c.redF())) * scale;
    v[1] = linear(float(c.greenF())) * scale;
    v[2] = linear(float(c.blueF())) * scale;
    v[3] = alpha;
}

// The entity as the simulation sees it at `frame`: its animated values there.
Entity at(const Entity &e, double frame)
{
    Entity copy = e;
    if (!copy.animation.empty())
        Animation::applyTo(copy, frame);
    return copy;
}

// The emitter without its To Liquid nodes' settings: how the particles look, not where they go.
std::optional<ParticleEmitter> simulated(const std::optional<ParticleEmitter> &emitter)
{
    std::optional<ParticleEmitter> e = emitter;
    if (e)
        for (GraphNode &n : e->graph.nodes)
            if (n.type == QLatin1String("to_liquid"))
                n.values.clear();
    return e;
}

bool sameSimulation(const Entity &a, const Entity &b)
{
    return simulated(a.emitter) == simulated(b.emitter) && a.transform == b.transform && a.animation == b.animation;
}

bool sameForces(const std::vector<Entity> &a, const std::vector<Entity> &b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].id != b[i].id || a[i].force != b[i].force || a[i].collider != b[i].collider || a[i].curve != b[i].curve
            || a[i].mesh != b[i].mesh || a[i].transform != b[i].transform || a[i].animation != b[i].animation)
            return false;
    }
    return true;
}

// One Force record (see kForceSize).
void putForce(float *v, const Entity &e)
{
    const ParticleForce &f = *e.force;
    std::memcpy(v, e.transform.matrix().constData(), 64);
    v[16] = float(f.type); // params0: type, strength, radius, falloff
    v[17] = f.strength;
    v[18] = f.radius;
    v[19] = f.falloff;
    v[20] = f.drag;        // params1: drag, frequency, speed, noise
    v[21] = f.frequency;
    v[22] = f.speed;
    v[23] = f.noise;
    v[24] = f.pull;        // params2: pull, lift
    v[25] = f.lift;
}

// One Collider record (see kColliderSize): `now` and `before` are the collider at the step's
// end and start; `sdfOffset`, where its grid starts in the Sdf buffer.
void putCollider(char *base, const Entity &now, const Entity &before, const MeshSdf::Grid &grid, quint32 sdfOffset)
{
    float *v = reinterpret_cast<float *>(base);
    const QMatrix4x4 toWorld = now.transform.matrix();
    bool invertible = false;
    const QMatrix4x4 toLocal = toWorld.inverted(&invertible);
    std::memcpy(v, (invertible ? toLocal : QMatrix4x4()).constData(), 64);
    std::memcpy(v + 16, toWorld.constData(), 64);
    std::memcpy(v + 32, before.transform.matrix().constData(), 64);
    v[48] = grid.origin[0]; // grid: origin, spacing
    v[49] = grid.origin[1];
    v[50] = grid.origin[2];
    v[51] = grid.voxel;
    const quint32 size[4] = { quint32(grid.size[0]), quint32(grid.size[1]), quint32(grid.size[2]), sdfOffset };
    std::memcpy(v + 52, size, sizeof(size));
    const ParticleCollider &c = *now.collider;
    v[56] = c.bounce; // response: bounce, friction, thickness, on hit
    v[57] = c.friction;
    v[58] = c.thickness;
    v[59] = float(c.onHit);
}
} // namespace

void ParticleSystem::initialize(QRhi *rhi)
{
    release();
    m_rhi = rhi;
    m_supported = m_rhi->isFeatureSupported(QRhi::Compute) && m_rhi->isFeatureSupported(QRhi::Instancing);
    m_drawUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kDrawUbufSize));
    m_drawUniforms->create();
    m_nearest.reset(m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                                      QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    m_nearest->create();
    // Stand-in for the scene's distance where it doesn't exist: never read (DrawBuf.soft.x = 0).
    m_distanceStandIn.reset(m_rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1)));
    m_distanceStandIn->create();
    m_pendingUpload = m_rhi->nextResourceUpdateBatch();
    QImage white(1, 1, QImage::Format_RGBA8888);
    white.fill(Qt::white);
    m_pendingUpload->uploadTexture(m_distanceStandIn.get(), white);
    using B = QRhiShaderResourceBinding;
    m_drawSrb.reset(m_rhi->newShaderResourceBindings());
    m_drawSrb->setBindings({ B::uniformBuffer(0, B::VertexStage | B::FragmentStage, m_drawUniforms.get()),
                             B::sampledTexture(1, B::FragmentStage, m_distanceStandIn.get(), m_nearest.get()) });
    m_drawSrb->create();
    if (!m_supported)
        return;

    m_layoutUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kSimUbufSize));
    m_layoutUniforms->create();
    m_layoutStorage.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, kStepSize + kColliderSize));
    m_layoutStorage->create();
    // The colliders' distances: a stand-in until there are colliders (never read then).
    m_sdf.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, 16));
    m_sdf->create();
    m_sdfGrids.clear();
    ++m_sdfGeneration;
    m_simLayout.reset(m_rhi->newShaderResourceBindings());
    m_simLayout->setBindings({ B::uniformBufferWithDynamicOffset(0, B::ComputeStage, m_layoutUniforms.get(), kSimUbufSize),
                               B::bufferLoadStore(1, B::ComputeStage, m_layoutStorage.get()),
                               B::bufferLoad(2, B::ComputeStage, m_layoutStorage.get()),
                               B::bufferLoad(3, B::ComputeStage, m_layoutStorage.get()),
                               B::bufferLoad(4, B::ComputeStage, m_layoutStorage.get()),
                               B::bufferLoad(5, B::ComputeStage, m_layoutStorage.get()),
                               B::bufferLoad(6, B::ComputeStage, m_layoutStorage.get()) });
    m_simLayout->create();
    m_simPipe.reset(m_rhi->newComputePipeline());
    m_simPipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("particles.comp")) });
    m_simPipe->setShaderResourceBindings(m_simLayout.get());
    if (!m_simPipe->create()) {
        qWarning("ParticleSystem: the simulation pipeline can't be created");
        m_supported = false;
    }

    // Sorting: SortBuf by dynamic offset, particles (read), keys (read/write), sorted (write).
    m_sortLayoutUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kSortUbufSize));
    m_sortLayoutUniforms->create();
    m_sortLayout.reset(m_rhi->newShaderResourceBindings());
    m_sortLayout->setBindings({ B::uniformBufferWithDynamicOffset(0, B::ComputeStage, m_sortLayoutUniforms.get(), kSortUbufSize),
                                B::bufferLoad(1, B::ComputeStage, m_layoutStorage.get()),
                                B::bufferLoadStore(2, B::ComputeStage, m_layoutStorage.get()),
                                B::bufferStore(3, B::ComputeStage, m_layoutStorage.get()) });
    m_sortLayout->create();
    m_sortPipe.reset(m_rhi->newComputePipeline());
    m_sortPipe->setShaderStage({ QRhiShaderStage::Compute, loadShader(QStringLiteral("particle_sort.comp")) });
    m_sortPipe->setShaderResourceBindings(m_sortLayout.get());
    if (!m_sortPipe->create()) {
        qWarning("ParticleSystem: the sort pipeline can't be created: alpha particles drawn unsorted");
        m_sortPipe.reset();
    }
}

void ParticleSystem::createPipelines(QRhiRenderPassDescriptor *sceneRp, int sampleCount)
{
    m_additivePipe.reset();
    m_alphaPipe.reset();
    if (!m_supported)
        return;
    const QShader vert = loadShader(QStringLiteral("particle.vert"));
    const QShader frag = loadShader(QStringLiteral("particle.frag"));
    QRhiVertexInputLayout input; // one particle per instance, read straight from the simulation's buffer
    input.setBindings({ { quint32(ParticleSize), QRhiVertexInputBinding::PerInstance } });
    input.setAttributes({ { 0, 0, QRhiVertexInputAttribute::Float4, 0 },
                          { 0, 1, QRhiVertexInputAttribute::Float4, 16 },
                          { 0, 2, QRhiVertexInputAttribute::Float4, 32 },
                          { 0, 3, QRhiVertexInputAttribute::Float4, 48 } });
    auto make = [&](bool additive) {
        std::unique_ptr<QRhiGraphicsPipeline> p(m_rhi->newGraphicsPipeline());
        p->setShaderStages({ { QRhiShaderStage::Vertex, vert }, { QRhiShaderStage::Fragment, frag } });
        p->setVertexInputLayout(input);
        p->setShaderResourceBindings(m_drawSrb.get());
        p->setRenderPassDescriptor(sceneRp);
        p->setSampleCount(sampleCount);
        p->setCullMode(QRhiGraphicsPipeline::None);
        p->setDepthTest(true);   // hidden behind meshes
        p->setDepthWrite(false); // but they don't hide each other
        QRhiGraphicsPipeline::TargetBlend b;
        b.enable = true;
        b.srcColor = QRhiGraphicsPipeline::One; // premultiplied color out of particle.frag
        b.dstColor = additive ? QRhiGraphicsPipeline::One : QRhiGraphicsPipeline::OneMinusSrcAlpha;
        b.srcAlpha = QRhiGraphicsPipeline::One;
        b.dstAlpha = additive ? QRhiGraphicsPipeline::One : QRhiGraphicsPipeline::OneMinusSrcAlpha;
        p->setTargetBlends({ b });
        p->create();
        return p;
    };
    m_additivePipe = make(true);
    m_alphaPipe = make(false);
}

void ParticleSystem::release()
{
    m_emitters.clear();
    m_graphShaders.clear();
    m_errors.clear();
    m_retired.clear();
    m_retiredBefore.clear();
    m_additivePipe.reset();
    m_alphaPipe.reset();
    m_simPipe.reset();
    m_simLayout.reset();
    m_sortPipe.reset();
    m_sortLayout.reset();
    m_sortLayoutUniforms.reset();
    m_layoutUniforms.reset();
    m_layoutStorage.reset();
    m_sdf.reset();
    m_sdfGrids.clear();
    m_drawSrb.reset();
    m_drawUniforms.reset();
    if (m_pendingUpload) {
        m_pendingUpload->release();
        m_pendingUpload = nullptr;
    }
    m_distanceStandIn.reset();
    m_nearest.reset();
    m_sceneDistance = nullptr;
    m_rhi = nullptr;
    m_supported = false;
    m_pending = false;
    m_drawn = 0;
    m_alive = 0;
    m_stepsLastFrame = 0;
}

void ParticleSystem::setError(EntityId emitter, const QString &error)
{
    if (m_errors.value(emitter) == error)
        return;
    if (error.isEmpty())
        m_errors.remove(emitter);
    else
        m_errors.insert(emitter, error);
    m_errorsChanged = true;
}

QRhiComputePipeline *ParticleSystem::graphPipeline(const QString &code, QString *error, bool *compiling)
{
    auto it = m_graphShaders.find(code);
    if (it == m_graphShaders.end()) {
        GraphShader g;
        if (m_simSource.isEmpty()) {
            QFile f(QStringLiteral(":/shadersrc/particles.comp"));
            if (f.open(QIODevice::ReadOnly))
                m_simSource = QString::fromUtf8(f.readAll());
        }
        const QString source = ParticleGraph::insertInto(m_simSource, code);
        if (source.isEmpty()) {
            g.error = QStringLiteral("particles.comp has no graph markers.");
        } else {
            // Compiled for the backend in use only: much faster than every target.
            QShaderBaker baker;
            QList<QShaderBaker::GeneratedShader> targets;
            switch (m_rhi->backend()) {
            case QRhi::Vulkan: targets.append({ QShader::SpirvShader, QShaderVersion(100) }); break;
            case QRhi::D3D11:
            case QRhi::D3D12: targets.append({ QShader::HlslShader, QShaderVersion(50) }); break;
            case QRhi::Metal: targets.append({ QShader::MslShader, QShaderVersion(12) }); break;
            case QRhi::OpenGLES2:
                targets.append({ QShader::GlslShader, QShaderVersion(430) });
                targets.append({ QShader::GlslShader, QShaderVersion(310, QShaderVersion::GlslEs) });
                break;
            default: break;
            }
            baker.setGeneratedShaders(targets);
            baker.setGeneratedShaderVariants({ QShader::StandardShader });
            baker.setSourceString(source.toUtf8(), QShader::ComputeStage, "particle graph");
            const QShader shader = withReflectedMemberNames(baker.bake());
            if (!shader.isValid())
                g.error = QStringLiteral("Shader error: ") + baker.errorMessage().trimmed();
            else // Direct3D 11: its bytecode from the disk cache, or compiled on a worker (~10 s)
                g.shader = AsyncShader(m_rhi, shader);
        }
        it = m_graphShaders.emplace(code, std::move(g)).first;
    }
    GraphShader &g = it->second;
    *compiling = false;
    if (g.error.isEmpty() && !g.pipeline) {
        if (!g.shader.ready()) {
            *compiling = true;
            error->clear();
            return nullptr;
        }
        g.pipeline.reset(m_rhi->newComputePipeline());
        g.pipeline->setShaderStage({ QRhiShaderStage::Compute, g.shader.shader() });
        g.pipeline->setShaderResourceBindings(m_simLayout.get());
        if (!g.pipeline->create()) {
            g.pipeline.reset();
            g.error = QStringLiteral("The graph's simulation pipeline can't be created.");
        }
    }
    *error = g.error;
    return g.pipeline.get();
}

void ParticleSystem::retire(std::unique_ptr<QRhiBuffer> &buffer)
{
    if (buffer)
        m_retired.emplace_back(buffer.release());
}

void ParticleSystem::retire(std::unique_ptr<QRhiShaderResourceBindings> &srb)
{
    if (srb)
        m_retired.emplace_back(srb.release());
}

void ParticleSystem::retire(Emitter &e)
{
    retire(e.simSrb);
    retire(e.particles);
    retire(e.steps);
    retire(e.forces);
    retire(e.colliders);
    retire(e.curveSamples);
    retire(e.simUniforms);
    retire(e.drawSrb);
    retire(e.drawUniforms);
    retire(e.sortSrb);
    retire(e.keys);
    retire(e.sorted);
    retire(e.sortUniforms);
}

void ParticleSystem::setSceneDistance(QRhiTexture *texture)
{
    if (texture == m_sceneDistance)
        return;
    m_sceneDistance = texture;
    for (auto &[id, e] : m_emitters)
        retire(e.drawSrb); // made again, with the new texture, when drawn
}

void ParticleSystem::rebuildDrawBindings(Emitter &e)
{
    using B = QRhiShaderResourceBinding;
    retire(e.drawSrb);
    e.drawSrb.reset(m_rhi->newShaderResourceBindings());
    e.drawSrb->setBindings({ B::uniformBuffer(0, B::VertexStage | B::FragmentStage, e.drawUniforms.get()),
                             B::sampledTexture(1, B::FragmentStage,
                                               m_sceneDistance ? m_sceneDistance : m_distanceStandIn.get(), m_nearest.get()) });
    e.drawSrb->create();
}

void ParticleSystem::rebuildBindings(Emitter &e)
{
    retire(e.simSrb);
    e.srbPipeline = e.pipeline ? e.pipeline : m_simPipe.get();
    e.sdfGeneration = m_sdfGeneration;
    using B = QRhiShaderResourceBinding;
    e.simSrb.reset(m_rhi->newShaderResourceBindings());
    e.simSrb->setBindings({ B::uniformBufferWithDynamicOffset(0, B::ComputeStage, e.simUniforms.get(), kSimUbufSize),
                            B::bufferLoadStore(1, B::ComputeStage, e.particles.get()),
                            B::bufferLoad(2, B::ComputeStage, e.steps.get()),
                            B::bufferLoad(3, B::ComputeStage, e.forces.get()),
                            B::bufferLoad(4, B::ComputeStage, e.colliders.get()),
                            B::bufferLoad(5, B::ComputeStage, m_sdf.get()),
                            B::bufferLoad(6, B::ComputeStage, e.curveSamples.get()) });
    e.simSrb->create();
}

void ParticleSystem::simulate(QRhiCommandBuffer *cb, const Scene *scene, float seconds)
{
    m_pending = false;
    m_stepsLastFrame = 0;
    m_drawn = 0;
    m_alive = 0;
    // What was replaced two frames ago can go now.
    m_retiredBefore = std::move(m_retired);
    m_retired.clear();
    if (!m_supported || !scene) {
        for (auto &[id, e] : m_emitters)
            retire(e);
        m_emitters.clear();
        return;
    }
    const Timeline &timeline = scene->timeline();
    const double fps = qMax(1.0, timeline.fps);
    const float dt = float(1.0 / fps);
    // Steps due: one per frame since the start (frame start + k is reached after k steps).
    const int target = qMax(0, int(std::floor(double(seconds) * fps + 1e-4)));

    for (auto &[id, e] : m_emitters)
        e.seen = false;

    // The scene's forces, and how they are at the first frame (for spotting edits).
    std::vector<const Entity *> forceEntities;
    std::vector<Entity> forceReference;
    // Cost of one particle step: the particle itself, plus each force (noise forces cost more).
    double stepCost = 1.0;
    for (const Entity &entity : scene->entities()) {
        if (entity.force) {
            forceEntities.push_back(&entity);
            forceReference.push_back(at(entity, timeline.start));
            if (entity.force->enabled) {
                const bool noise = entity.force->type == ParticleForce::Turbulence
                    || (entity.force->type == ParticleForce::Vortex && entity.force->noise > 0.0f);
                stepCost += noise ? NoiseForceCost : 1.0;
            }
        }
    }
    // The scene's colliders (meshes with a Collider component), their distance fields (made
    // now the first time: MeshSdf keeps them), and where each field starts in the Sdf buffer.
    struct SceneCollider
    {
        const Entity *entity;
        std::shared_ptr<const MeshSdf::Grid> grid;
        quint32 offset = 0;
    };
    std::vector<SceneCollider> colliders;
    std::vector<std::shared_ptr<const MeshSdf::Grid>> grids; // each once, in Sdf buffer order
    std::vector<quint32> gridOffsets;
    quint32 sdfValues = 0;
    for (const Entity &entity : scene->entities()) {
        if (!entity.collider || !entity.mesh)
            continue;
        const Entity reference = at(entity, timeline.start);
        forceReference.push_back(reference);
        std::shared_ptr<const MeshSdf::Grid> grid = MeshSdf::get(entity.mesh, reference.collider->resolution);
        if (!grid)
            continue; // no triangles
        size_t g = 0;
        while (g < grids.size() && grids[g] != grid)
            ++g;
        if (g == grids.size()) {
            grids.push_back(grid);
            gridOffsets.push_back(sdfValues);
            sdfValues += quint32(grid->distance.size());
        }
        colliders.push_back({ &entity, grid, gridOffsets[g] });
        if (entity.collider->enabled)
            stepCost += ColliderCost;
    }
    double budget = FrameBudget; // shared by the emitters, in weighted particle steps

    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    if (m_pendingUpload) { // the distance stand-in's pixel, from initialize()
        rub->merge(m_pendingUpload);
        m_pendingUpload->release();
        m_pendingUpload = nullptr;
    }
    // The fields in one buffer, uploaded again when the set changes (a new buffer: the emitters'
    // binding sets follow m_sdfGeneration).
    if (grids != m_sdfGrids) {
        m_sdfGrids = grids;
        retire(m_sdf);
        const quint32 bytes = qMax(sdfValues, 4u) * quint32(sizeof(float));
        m_sdf.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, bytes));
        m_sdf->create();
        for (size_t g = 0; g < grids.size(); ++g)
            rub->uploadStaticBuffer(m_sdf.get(), gridOffsets[g] * quint32(sizeof(float)),
                                    quint32(grids[g]->distance.size() * sizeof(float)), grids[g]->distance.data());
        ++m_sdfGeneration;
    }
    struct Dispatch
    {
        Emitter *emitter;
        int groups;
    };
    std::vector<Dispatch> dispatches;

    for (const Entity &entity : scene->entities()) {
        if (!entity.emitter || !entity.emitter->enabled)
            continue;
        Emitter &e = m_emitters[entity.id];
        e.seen = true;
        const Entity reference = at(entity, timeline.start);

        // The graph: compiled again when it changed; its shader from the cache.
        const NodeGraph &graph = entity.emitter->graph;
        if (graph != e.compiledGraph || (e.compiledGraph.nodes.empty() && !graph.nodes.empty())) {
            e.compiledGraph = graph;
            e.graph = graph.nodes.empty() ? ParticleGraph::Compiled {}
                                          : ParticleGraph::compile(graph, NodeLibrary::particleInstance());
        }
        QString graphError = e.graph.error;
        e.pipeline = nullptr;
        bool compiling = false;
        if (!graph.nodes.empty() && e.graph.ok())
            e.pipeline = graphPipeline(e.graph.code, &graphError, &compiling);
        setError(entity.id, graphError);
        if (compiling) {
            // Its shader is compiling on another thread: nothing simulated or drawn until it's
            // ready (another frame is asked for), then the emitter catches up from the start.
            e.driven = false;
            e.buildSteps = {};
            e.stepsDone = -1;
            m_pending = true;
            continue;
        }
        // The graph's objects (and their state at the first frame, for spotting edits).
        std::vector<const Entity *> objects;
        std::vector<Entity> linkedReference = forceReference;
        if (e.pipeline) {
            for (quint64 id : e.graph.objects) {
                const Entity *o = id ? scene->entity(EntityId(id)) : nullptr;
                objects.push_back(o);
                if (o)
                    linkedReference.push_back(at(*o, timeline.start));
            }
        }
        // The graph's curves: their samples (the control points aren't animated: the curve as
        // it is at the first frame), and which part of the samples buffer each has.
        struct CurveSlot
        {
            const Entity *entity = nullptr;
            quint32 first = 0, count = 0;
            float length = 0.0f;
            bool closed = false;
        };
        std::vector<CurveSlot> curveSlots;
        QByteArray curveData;
        if (e.pipeline) {
            for (quint64 id : e.graph.curves) {
                CurveSlot slot;
                const Entity *c = id ? scene->entity(EntityId(id)) : nullptr;
                if (c && c->curve) {
                    const Entity first = at(*c, timeline.start);
                    linkedReference.push_back(first);
                    const std::vector<CurveMath::Sample> samples = CurveMath::sample(*first.curve);
                    slot.entity = c;
                    slot.first = quint32(curveData.size() / 16);
                    slot.count = quint32(samples.size());
                    slot.length = samples.empty() ? 0.0f : samples.back().length;
                    slot.closed = first.curve->closed;
                    for (const CurveMath::Sample &k : samples) {
                        const float v[4] = { k.position.x(), k.position.y(), k.position.z(), k.length };
                        curveData.append(reinterpret_cast<const char *>(v), sizeof(v));
                    }
                }
                curveSlots.push_back(slot);
            }
        }
        const int capacity = qMax(1, entity.emitter->maxParticles);
        if (!e.particles || e.capacity != capacity) {
            e.capacity = capacity;
            retire(e.particles);
            retire(e.simSrb);
            retire(e.sortSrb); // it reads the particles
            e.particles.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::VertexBuffer | QRhiBuffer::StorageBuffer,
                                               quint32(capacity) * ParticleSize));
            e.particles->create();
            e.stepsDone = -1;
        }
        if (!e.simUniforms) {
            e.simBlocks = 1;
            e.simUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kSimUbufSize));
            e.simUniforms->create();
        }
        if (!e.steps) { // the most one frame can run: never resized
            e.steps.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                           quint32(MaxStepsPerFrame) * kStepSize));
            e.steps->create();
        }
        if (!e.forces) {
            e.forceCapacity = 64;
            e.forces.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                            quint32(e.forceCapacity) * kForceSize));
            e.forces->create();
        }
        if (!e.colliders) {
            e.colliderCapacity = 16;
            e.colliders.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                               quint32(e.colliderCapacity) * kColliderSize));
            e.colliders->create();
        }
        bool rebind = false;
        if (!e.curveSamples || quint32(curveData.size()) > e.curveSamples->size()) {
            retire(e.curveSamples);
            e.curveSamples.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                                  qMax(quint32(curveData.size()), 16u)));
            e.curveSamples->create();
            e.curveData.clear();
            rebind = true;
        }
        if (curveData != e.curveData) {
            e.curveData = curveData;
            if (!curveData.isEmpty())
                rub->uploadStaticBuffer(e.curveSamples.get(), 0, quint32(curveData.size()), curveData.constData());
        }
        if (rebind || !e.simSrb || e.srbPipeline != (e.pipeline ? e.pipeline : m_simPipe.get())
            || e.sdfGeneration != m_sdfGeneration)
            rebuildBindings(e);
        // A smoke emitter whose Fluid Volume simulates is stepped by that volume (stepDriven()),
        // in step with it: the volume, not the timeline, says where it is (a volume showing a
        // cached frame leaves it where its simulation is).
        e.driven = false;
        if (e.pipeline && e.graph.smoke.enabled && e.graph.smoke.volume) {
            const Entity *box = scene->entity(EntityId(e.graph.smoke.volume));
            e.driven = box && box->fluid && box->fluid->enabled && box->fluid->mode == FluidVolume::Simulate;
        }
        if (!sameSimulation(reference, e.reference) || !sameForces(linkedReference, e.forceReference)
            || (!e.driven && target < e.stepsDone)) {
            e.reference = reference;
            e.forceReference = linkedReference;
            e.stepsDone = -1;
        }
        e.blend = entity.emitter->blend;
        e.softness = entity.emitter->softness;
        if (!e.drawUniforms) {
            e.drawUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, kDrawUbufSize));
            e.drawUniforms->create();
        }
        if (!e.drawSrb)
            rebuildDrawBindings(e);
        if (e.stepsDone < 0) { // from the start: every particle dead (lifetime 0)
            const QByteArray zeros(qsizetype(capacity) * ParticleSize, '\0');
            rub->uploadStaticBuffer(e.particles.get(), zeros.constData());
            ++m_changes;
            e.stepsDone = 0;
            e.born = 0.0;
        }

        // At least one step, so every emitter keeps moving; at most what the budget left allows.
        // Each Curve node walks its curve's samples for every particle.
        const double emitterCost = stepCost + double(curveData.size() / 16) * CurveSampleCost;
        const int affordable = int(qBound(1.0, budget / (double(capacity) * emitterCost), double(MaxStepsPerFrame)));
        const int count = qMin(target - e.stepsDone, affordable);
        if (!e.driven)
            budget = qMax(0.0, budget - double(qMax(count, 0)) * double(capacity) * emitterCost);
        // The steps' data (the emitter, forces, objects, curves, colliders during each step) and
        // the simulation's uniforms, for `count` steps from e.stepsDone: one dispatch for them all
        // here, or one per step (perStep) for a smoke emitter its Fluid Volume steps
        // (stepDriven(), later this frame: it reads what this frame gathered).
        const Entity *entityPtr = &entity;
        Emitter *emitterPtr = &e;
        e.buildSteps = [=, this](QRhiResourceUpdateBatch *rub, int count, bool perStep) {
            Emitter &e = *emitterPtr;
            const Entity &entity = *entityPtr;
            const NodeGraph &graph = entity.emitter->graph;
            QByteArray steps(qsizetype(count) * kStepSize, '\0');
            QByteArray forces;
            int forceCount = 0; // records in `forces`
            QByteArray colliderRecords;
            int colliderCount = 0; // records in `colliderRecords`
            for (int i = 0; i < count; ++i) {
                const int k = e.stepsDone + i;
                const Entity s = at(entity, timeline.start + k); // the emitter during this step
                const quint32 firstForce = quint32(forceCount);
                for (const Entity *fe : forceEntities) { // the forces during this step
                    const Entity f = at(*fe, timeline.start + k);
                    if (!f.force->enabled)
                        continue;
                    forces.resize(qsizetype(forceCount + 1) * kForceSize, '\0');
                    putForce(reinterpret_cast<float *>(forces.data() + qsizetype(forceCount) * kForceSize), f);
                    ++forceCount;
                }
                const ParticleEmitter &p = *s.emitter;
                const double born0 = e.born;
                e.born += double(p.rate) * dt;

                char *base = steps.data() + qsizetype(i) * kStepSize;
                float *v = reinterpret_cast<float *>(base);
                std::memcpy(v, s.transform.matrix().constData(), 64);
                v[16] = float(k * double(dt));       // time: step start, end (seconds)
                v[17] = float((k + 1) * double(dt));
                const quint32 spawn[4] = { quint32(std::floor(born0)), quint32(std::floor(e.born)), 0, 0 };
                std::memcpy(v + 20, spawn, sizeof(spawn));
                v[24] = float(p.shape);              // shape: type, size
                v[25] = p.shapeSize.x();
                v[26] = p.shapeSize.y();
                v[27] = p.shapeSize.z();
                v[28] = p.speed;                     // velocity: speed, variation, spread (radians)
                v[29] = p.speedVariation;
                v[30] = qDegreesToRadians(p.spread);
                v[32] = p.lifetime;                  // life: lifetime, variation, start size, end size
                v[33] = p.lifetimeVariation;
                v[34] = p.startSize;
                v[35] = p.endSize;
                putColor(v + 36, p.startColor, p.intensity, p.startOpacity);
                putColor(v + 40, p.endColor, p.intensity, p.endOpacity);
                const quint32 forceRange[4] = { firstForce, quint32(forceCount) - firstForce, 0, 0 };
                std::memcpy(v + 44, forceRange, sizeof(forceRange));
                // The graph's objects during this step, after the forces (identity for a missing one).
                const quint32 firstObject = quint32(forceCount);
                for (const Entity *o : objects) {
                    forces.resize(qsizetype(forceCount + 1) * kForceSize, '\0');
                    float *r = reinterpret_cast<float *>(forces.data() + qsizetype(forceCount) * kForceSize);
                    const QMatrix4x4 m = o ? at(*o, timeline.start + k).transform.matrix() : QMatrix4x4();
                    std::memcpy(r, m.constData(), 64);
                    ++forceCount;
                }
                const quint32 objectCount = quint32(forceCount) - firstObject;
                // The graph's curves: where each is during this step, and its samples.
                const quint32 firstCurve = quint32(forceCount);
                for (const CurveSlot &c : curveSlots) {
                    forces.resize(qsizetype(forceCount + 1) * kForceSize, '\0');
                    float *r = reinterpret_cast<float *>(forces.data() + qsizetype(forceCount) * kForceSize);
                    const QMatrix4x4 m = c.entity ? at(*c.entity, timeline.start + k).transform.matrix() : QMatrix4x4();
                    std::memcpy(r, m.constData(), 64);
                    r[16] = float(c.first); // params0: first sample, count, length, closed
                    r[17] = float(c.count);
                    r[18] = c.length;
                    r[19] = c.closed ? 1.0f : 0.0f;
                    ++forceCount;
                }
                const quint32 objectRange[4] = { firstObject, objectCount, firstCurve, 0 };
                std::memcpy(v + 48, objectRange, sizeof(objectRange));
                // The colliders: where they are when the step ends (the frame that shows its
                // result), and where they were when it began.
                const quint32 firstCollider = quint32(colliderCount);
                for (const SceneCollider &c : colliders) {
                    const Entity now = at(*c.entity, timeline.start + k + 1);
                    if (!now.collider->enabled)
                        continue;
                    const Entity before = at(*c.entity, timeline.start + k);
                    colliderRecords.resize(qsizetype(colliderCount + 1) * kColliderSize, '\0');
                    putCollider(colliderRecords.data() + qsizetype(colliderCount) * kColliderSize, now, before, *c.grid, c.offset);
                    ++colliderCount;
                }
                const quint32 colliderRange[4] = { firstCollider, quint32(colliderCount) - firstCollider, 0, 0 };
                std::memcpy(v + 52, colliderRange, sizeof(colliderRange));
            }
            rub->uploadStaticBuffer(e.steps.get(), 0, quint32(steps.size()), steps.constData());
            if (forceCount > e.forceCapacity) {
                retire(e.forces);
                e.forceCapacity = qMax(forceCount, e.forceCapacity * 2);
                e.forces.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                                quint32(e.forceCapacity) * kForceSize));
                e.forces->create();
                rebuildBindings(e);
            }
            if (forceCount > 0)
                rub->uploadStaticBuffer(e.forces.get(), 0, quint32(forces.size()), forces.constData());
            if (colliderCount > e.colliderCapacity) {
                retire(e.colliders);
                e.colliderCapacity = qMax(colliderCount, e.colliderCapacity * 2);
                e.colliders.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                                   quint32(e.colliderCapacity) * kColliderSize));
                e.colliders->create();
                rebuildBindings(e);
            }
            if (colliderCount > 0)
                rub->uploadStaticBuffer(e.colliders.get(), 0, quint32(colliderRecords.size()), colliderRecords.constData());

            // One SimBuf for all the steps, or one per step (counts.w: its step in the steps buffer).
            const int blocks = perStep ? count : 1;
            const quint32 stride = quint32(m_rhi->ubufAligned(kSimUbufSize));
            if (blocks > e.simBlocks) {
                retire(e.simUniforms);
                e.simBlocks = qMax(blocks, e.simBlocks * 2);
                e.simUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, quint32(e.simBlocks) * stride));
                e.simUniforms->create();
                rebuildBindings(e);
            }
            float sim[kSimUbufSize / 4] = {};
            sim[4] = dt;
            if (e.pipeline) { // the graph's values: colors linear, like materials
                const NodeLibrary &library = NodeLibrary::particleInstance();
                for (size_t i = 0; i < e.graph.params.size(); ++i) {
                    const MaterialParam &param = e.graph.params[i];
                    const GraphNode *node = graph.node(param.node);
                    const NodeType *type = node ? library.type(node->type) : nullptr;
                    const PortDesc *port = type ? type->input(param.port) : nullptr;
                    if (!port)
                        continue;
                    const QVariant value = MaterialCompiler::inputValue(*node, *port);
                    float *slot = sim + 8 + i * 4;
                    if (port->type == PortType::Float) {
                        slot[0] = value.toFloat();
                    } else if (port->type == PortType::Vec2) {
                        const QVector2D v2 = value.value<QVector2D>();
                        slot[0] = v2.x();
                        slot[1] = v2.y();
                    } else {
                        const QVector3D v3 = value.value<QVector3D>();
                        slot[0] = port->color ? linear(v3.x()) : v3.x();
                        slot[1] = port->color ? linear(v3.y()) : v3.y();
                        slot[2] = port->color ? linear(v3.z()) : v3.z();
                    }
                }
            }
            for (int b = 0; b < blocks; ++b) {
                const quint32 counts[4] = { quint32(capacity), quint32(perStep ? 1 : count), quint32(entity.emitter->seed),
                                            quint32(perStep ? b : 0) };
                std::memcpy(sim, counts, sizeof(counts));
                rub->updateDynamicBuffer(e.simUniforms.get(), quint32(b) * stride, kSimUbufSize, sim);
            }
        };
        if (!e.driven && count > 0) {
            if (target - e.stepsDone > count)
                m_pending = true;
            e.buildSteps(rub, count, false);
            dispatches.push_back({ &e, (capacity + kWorkgroupSize - 1) / kWorkgroupSize });
            e.stepsDone += count;
            m_stepsLastFrame += count;
            ++m_changes;
        }
        ++m_drawn;
        const double inLifetime = double(entity.emitter->rate) * entity.emitter->lifetime;
        m_alive += quint64(qMin(double(capacity), qMin(std::floor(e.born), std::ceil(inLifetime))));
    }
    for (auto it = m_emitters.begin(); it != m_emitters.end();) {
        if (it->second.seen) {
            ++it;
        } else {
            setError(it->first, QString());
            retire(it->second);
            it = m_emitters.erase(it);
        }
    }

    if (dispatches.empty()) { // nothing to step (paused): just the uploads, if any
        cb->resourceUpdate(rub);
        return;
    }
    cb->beginComputePass(rub);
    for (const Dispatch &d : dispatches) {
        cb->setComputePipeline(d.emitter->pipeline ? d.emitter->pipeline : m_simPipe.get());
        const QRhiCommandBuffer::DynamicOffset first(0, 0);
        cb->setShaderResources(d.emitter->simSrb.get(), 1, &first);
        cb->dispatch(d.groups, 1, 1);
    }
    cb->endComputePass();
}

void ParticleSystem::prepareDraw(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &clipViewProj, const QMatrix4x4 &view,
                                 const QVector3D &eye, const QSize &viewportPixels, float seconds)
{
    if (!m_supported || m_emitters.empty())
        return;
    float data[kDrawUbufSize / 4] = {};
    std::memcpy(data, clipViewProj.constData(), 64);
    // The view's rows are the camera's axes in world space.
    const QVector4D right = view.row(0), up = view.row(1);
    data[16] = right.x(); data[17] = right.y(); data[18] = right.z();
    data[20] = up.x(); data[21] = up.y(); data[22] = up.z();
    data[24] = eye.x(); data[25] = eye.y(); data[26] = eye.z(); data[27] = 1.0f;
    data[28] = float(viewportPixels.width());
    data[29] = float(viewportPixels.height());
    data[30] = seconds;
    data[32] = m_sceneDistance ? 1.0f : 0.0f; // soft: the scene's distance is there, the emitter's softness
    for (auto &[id, e] : m_emitters) {
        if (!e.drawUniforms)
            continue;
        data[33] = e.softness;
        rub->updateDynamicBuffer(e.drawUniforms.get(), 0, kDrawUbufSize, data);
    }
}

void ParticleSystem::sort(QRhiCommandBuffer *cb, const QVector3D &eye, const QVector3D &forward)
{
    for (auto &[id, e] : m_emitters)
        e.sortedValid = false;
    if (!m_supported || !m_sortPipe)
        return;
    struct Pass
    {
        quint32 kind, j, k;
    };
    struct Job
    {
        Emitter *emitter;
        std::vector<Pass> passes;
    };
    std::vector<Job> jobs;
    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    const quint32 stride = quint32(m_rhi->ubufAligned(kSortUbufSize));
    for (auto &[id, e] : m_emitters) {
        if (e.blend != ParticleEmitter::Alpha || !e.particles || e.stepsDone <= 0)
            continue;
        int n = 1;
        while (n < e.capacity)
            n *= 2;
        // The bitonic network: blocks of k = 2, 4 ... n, each merged with steps j = k/2 ... 1.
        Job job { &e, { { 0, 0, 0 } } };
        for (int k = 2; k <= n; k *= 2)
            for (int j = k / 2; j >= 1; j /= 2)
                job.passes.push_back({ 1, quint32(j), quint32(k) });
        job.passes.push_back({ 2, 0, 0 });

        // Buffers for this size (kept while the size stays).
        if (!e.keys || e.sortKeys != n) {
            retire(e.keys);
            retire(e.sortSrb);
            e.keys.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::StorageBuffer, quint32(n) * 8));
            e.keys->create();
            e.sortKeys = n;
        }
        if (!e.sorted || e.sorted->size() != e.particles->size()) {
            retire(e.sorted);
            retire(e.sortSrb);
            e.sorted.reset(m_rhi->newBuffer(QRhiBuffer::Static, QRhiBuffer::VertexBuffer | QRhiBuffer::StorageBuffer,
                                            e.particles->size()));
            e.sorted->create();
        }
        if (!e.sortUniforms || e.sortPasses != int(job.passes.size())) {
            retire(e.sortUniforms);
            retire(e.sortSrb);
            e.sortPasses = int(job.passes.size());
            e.sortUniforms.reset(m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, quint32(e.sortPasses) * stride));
            e.sortUniforms->create();
        }
        if (!e.sortSrb) {
            using B = QRhiShaderResourceBinding;
            e.sortSrb.reset(m_rhi->newShaderResourceBindings());
            e.sortSrb->setBindings({ B::uniformBufferWithDynamicOffset(0, B::ComputeStage, e.sortUniforms.get(), kSortUbufSize),
                                     B::bufferLoad(1, B::ComputeStage, e.particles.get()),
                                     B::bufferLoadStore(2, B::ComputeStage, e.keys.get()),
                                     B::bufferStore(3, B::ComputeStage, e.sorted.get()) });
            e.sortSrb->create();
        }
        // The particle buffer may have been replaced (another size): the set follows it.
        QByteArray data(qsizetype(e.sortPasses) * stride, '\0');
        for (int i = 0; i < e.sortPasses; ++i) {
            const Pass &p = job.passes[size_t(i)];
            char *base = data.data() + qsizetype(i) * stride;
            const quint32 u[8] = { p.kind, p.j, p.k, 0, quint32(e.capacity), quint32(n), 0, 0 };
            std::memcpy(base, u, sizeof(u));
            const float v[8] = { eye.x(), eye.y(), eye.z(), 1.0f, forward.x(), forward.y(), forward.z(), 0.0f };
            std::memcpy(base + 32, v, sizeof(v));
        }
        rub->updateDynamicBuffer(e.sortUniforms.get(), 0, quint32(data.size()), data.constData());
        jobs.push_back(std::move(job));
    }
    if (jobs.empty()) {
        cb->resourceUpdate(rub);
        return;
    }
    cb->beginComputePass(rub);
    cb->setComputePipeline(m_sortPipe.get());
    for (const Job &job : jobs) {
        Emitter &e = *job.emitter;
        for (size_t i = 0; i < job.passes.size(); ++i) {
            const QRhiCommandBuffer::DynamicOffset offset(0, quint32(i) * stride);
            cb->setShaderResources(e.sortSrb.get(), 1, &offset);
            const int threads = job.passes[i].kind == 2 ? e.capacity : e.sortKeys;
            cb->dispatch((threads + kWorkgroupSize - 1) / kWorkgroupSize, 1, 1);
        }
        e.sortedValid = true;
    }
    cb->endComputePass();
}

std::vector<ParticleSystem::SmokeEmitter> ParticleSystem::smokes() const
{
    std::vector<SmokeEmitter> out;
    if (!m_supported)
        return out;
    for (const auto &[id, e] : m_emitters)
        if (e.particles && e.seen && e.pipeline && e.graph.smoke.enabled)
            out.push_back({ id, e.particles.get(), e.capacity, e.graph.smoke, e.driven, e.stepsDone });
    return out;
}

bool ParticleSystem::stepDriven(QRhiResourceUpdateBatch *rub, EntityId emitter, int from, int count,
                                std::vector<StepDispatch> *out)
{
    auto it = m_emitters.find(emitter);
    if (it == m_emitters.end() || count <= 0)
        return false;
    Emitter &e = it->second;
    if (!e.driven || !e.seen || !e.buildSteps || !e.particles)
        return false;
    if (from == 0) { // from the start, with the volume
        const QByteArray zeros(qsizetype(e.capacity) * ParticleSize, '\0');
        rub->uploadStaticBuffer(e.particles.get(), zeros.constData());
        e.stepsDone = 0;
        e.born = 0.0;
    } else if (from != e.stepsDone) {
        return false;
    }
    e.buildSteps(rub, count, true);
    const quint32 stride = quint32(m_rhi->ubufAligned(kSimUbufSize));
    QRhiComputePipeline *pipeline = e.pipeline ? e.pipeline : m_simPipe.get();
    const int groups = (e.capacity + kWorkgroupSize - 1) / kWorkgroupSize;
    for (int i = 0; i < count; ++i)
        out->push_back({ pipeline, e.simSrb.get(), quint32(i) * stride, groups });
    e.stepsDone += count;
    m_stepsLastFrame += count;
    ++m_changes;
    return true;
}

std::vector<ParticleSystem::LiquidEmitter> ParticleSystem::liquids() const
{
    std::vector<LiquidEmitter> out;
    if (!m_supported)
        return out;
    for (const auto &[id, e] : m_emitters) {
        // a graph that doesn't compile runs on the default shader, and draws as sprites
        if (e.particles && e.stepsDone > 0 && e.seen && e.pipeline && e.graph.liquid.enabled)
            out.push_back({ id, e.particles.get(), e.capacity, e.graph.liquid });
    }
    return out;
}

void ParticleSystem::draw(QRhiCommandBuffer *cb, const QRhiViewport &viewport)
{
    if (!m_supported || !m_additivePipe)
        return;
    for (auto &[id, e] : m_emitters) {
        if (!e.particles || e.stepsDone <= 0 || !e.drawSrb || (e.pipeline && (e.graph.liquid.enabled || e.graph.smoke.enabled)))
            continue; // liquids: LiquidRenderer draws them; smoke: FluidSystem
        cb->setGraphicsPipeline(e.blend == ParticleEmitter::Additive ? m_additivePipe.get() : m_alphaPipe.get());
        cb->setViewport(viewport);
        cb->setShaderResources(e.drawSrb.get());
        // Alpha blend: far to near, from the sorted copy (when sorting ran this frame).
        QRhiBuffer *instances = e.blend == ParticleEmitter::Alpha && e.sortedValid ? e.sorted.get() : e.particles.get();
        const QRhiCommandBuffer::VertexInput vin(instances, 0);
        cb->setVertexInput(0, 1, &vin);
        cb->draw(6, quint32(e.capacity)); // two triangles per particle; dead ones collapse
    }
}
