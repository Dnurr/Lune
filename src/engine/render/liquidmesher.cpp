#include "liquidmesher.h"

#include <QElapsedTimer>
#include <rhi/qrhi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <list>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace
{
// liquid_sphere.vert's drop size over a particle's life: grows from nothing in the first
// GROW_IN of it, shrinks away in the last SHRINK_OUT.
constexpr float GrowIn = 0.1f;
constexpr float ShrinkOut = 0.15f;

float smoothstep(float e0, float e1, float x)
{
    const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Runs body(z) for z in [0, count) on every core.
template <typename F>
void parallelFor(int count, F body)
{
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 32);
    std::atomic<int> next { 0 };
    std::vector<std::thread> pool;
    for (int t = 1; t < threads; ++t)
        pool.emplace_back([&] {
            for (int z; (z = next.fetch_add(1)) < count;)
                body(z);
        });
    for (int z; (z = next.fetch_add(1)) < count;)
        body(z);
    for (std::thread &t : pool)
        t.join();
}

bool sameDrops(const std::vector<LiquidSurface::Drop> &a, const std::vector<LiquidSurface::Drop> &b)
{
    static_assert(sizeof(LiquidSurface::Drop) == 4 * sizeof(float), "Drop compared as bytes");
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(LiquidSurface::Drop)) == 0);
}
} // namespace

struct LiquidMesher::Readback
{
    struct Buffer
    {
        QRhiReadbackResult result;
        ParticleGraph::Liquid liquid;
        int capacity = 0;
    };
    std::vector<std::unique_ptr<Buffer>> buffers; // unique_ptr: the results' addresses stay put
    std::atomic<int> completed { 0 };
    float seconds = 0.0f;
    bool ready = false;
};

namespace
{
// The cache's meshes, most recently used first, and where each is by its drops' hash (a hash
// two sets of drops share: the newer replaces the older).
struct MeshCache
{
    struct Entry
    {
        quint64 key = 0;
        std::vector<LiquidSurface::Drop> drops;
        float smoothing = 0.0f;
        MeshPtr mesh;
        LiquidMesher::Stats stats;
        quint64 bytes = 0;
    };
    std::mutex mutex;
    std::list<Entry> entries;
    std::unordered_map<quint64, std::list<Entry>::iterator> byKey;
    quint64 bytes = 0;
    quint64 budget = LiquidMesher::DefaultCacheBudget;

    void erase(std::list<Entry>::iterator it)
    {
        bytes -= it->bytes;
        byKey.erase(it->key);
        entries.erase(it);
    }
    void trim()
    {
        while (bytes > budget && !entries.empty())
            erase(std::prev(entries.end()));
    }
};

MeshCache &meshCache()
{
    static MeshCache cache;
    return cache;
}

quint64 dropsKey(const std::vector<LiquidSurface::Drop> &drops, float smoothing)
{
    return quint64(qHashBits(drops.data(), drops.size() * sizeof(LiquidSurface::Drop), qHash(smoothing)));
}
} // namespace

void LiquidMesher::setCacheBudget(quint64 bytes)
{
    MeshCache &c = meshCache();
    const std::lock_guard<std::mutex> lock(c.mutex);
    c.budget = bytes;
    c.trim();
}

quint64 LiquidMesher::cacheBytes()
{
    MeshCache &c = meshCache();
    const std::lock_guard<std::mutex> lock(c.mutex);
    return c.bytes;
}

int LiquidMesher::cacheMeshes()
{
    MeshCache &c = meshCache();
    const std::lock_guard<std::mutex> lock(c.mutex);
    return int(c.entries.size());
}

bool LiquidMesher::cached(const std::vector<LiquidSurface::Drop> &drops, float smoothing, Result &out)
{
    MeshCache &c = meshCache();
    const std::lock_guard<std::mutex> lock(c.mutex);
    const auto it = c.byKey.find(dropsKey(drops, smoothing));
    if (it == c.byKey.end() || it->second->smoothing != smoothing || !sameDrops(it->second->drops, drops))
        return false;
    c.entries.splice(c.entries.begin(), c.entries, it->second); // the most recently used now
    out.mesh = it->second->mesh;
    out.stats = it->second->stats;
    out.stats.cached = true;
    return true;
}

void LiquidMesher::keep(const std::vector<LiquidSurface::Drop> &drops, float smoothing, const Result &result)
{
    if (!result.mesh)
        return;
    const Mesh &m = *result.mesh;
    const quint64 bytes = quint64(m.vertices.size() * sizeof(MeshVertex) + m.indices.size() * sizeof(quint32)
                                  + m.submeshes.size() * sizeof(Submesh) + drops.size() * sizeof(LiquidSurface::Drop))
                          + sizeof(MeshCache::Entry) + sizeof(Mesh);
    MeshCache &c = meshCache();
    const std::lock_guard<std::mutex> lock(c.mutex);
    if (bytes > c.budget)
        return; // wouldn't fit (or the cache is off)
    const quint64 key = dropsKey(drops, smoothing);
    if (const auto it = c.byKey.find(key); it != c.byKey.end())
        c.erase(it->second);
    c.entries.push_front({ key, drops, smoothing, result.mesh, result.stats, bytes });
    c.byKey.emplace(key, c.entries.begin());
    c.bytes += bytes;
    c.trim();
}

LiquidMesher::LiquidMesher() = default;

LiquidMesher::~LiquidMesher()
{
    release();
}

void LiquidMesher::initialize(QRhi *rhi)
{
    m_rhi = rhi->isFeatureSupported(QRhi::ReadBackNonUniformBuffer) ? rhi : nullptr;
}

void LiquidMesher::release()
{
    if (m_job.valid()) {
        m_jobCancel->store(true);
        m_job.wait();
    }
    m_job = {};
    m_jobCancel.reset();
    m_readback.reset();
    m_mesh.reset();
    m_meshDrops.clear();
    m_seconds = -1.0f;
    m_empty = true;
    m_rhi = nullptr;
}

bool LiquidMesher::upToDate(float seconds) const
{
    return !m_rhi || m_seconds == seconds; // no readbacks: no liquid mesh, nothing to wait for
}

bool LiquidMesher::busy() const
{
    return m_readback || m_job.valid();
}

void LiquidMesher::request(QRhiResourceUpdateBatch *rub, const std::vector<ParticleSystem::LiquidEmitter> &emitters,
                           float seconds, bool ready, quint64 changes)
{
    // A finished job: its mesh is the liquid at the time it was read back.
    if (m_job.valid() && m_job.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        Result r = m_job.get();
        keep(m_jobDrops, m_jobSmoothing, r);
        m_mesh = r.mesh;
        m_stats = r.stats;
        m_meshDrops = std::move(m_jobDrops);
        m_meshSmoothing = m_jobSmoothing;
        m_material = m_jobMaterial;
        m_seconds = m_jobSeconds;
        m_empty = false;
    }
    if (m_readback && m_readback->completed.load() == int(m_readback->buffers.size())) {
        std::shared_ptr<Readback> done = std::move(m_readback);
        collect(*done);
    }
    if (!m_rhi)
        return;
    if (emitters.empty()) { // no liquid: nothing to read back
        m_mesh.reset();
        m_meshDrops.clear();
        m_seconds = seconds;
        m_empty = true;
        return;
    }
    if (m_readback || m_job.valid())
        return;
    // Only when something changed: the particles, the time, the emitters or their settings.
    quint64 key = qHash(changes, qHash(seconds)) ^ qHash(ready);
    for (const ParticleSystem::LiquidEmitter &e : emitters) {
        const float s[] = { e.liquid.radius, e.liquid.smoothing };
        key = qHash(quint64(e.id), key) ^ qHash(e.liquid.material, key) ^ qHashBits(s, sizeof(s), key)
              ^ qHash(quintptr(e.particles), key);
    }
    if (m_readKeyValid && key == m_readKey && m_seconds == seconds)
        return;
    m_readKey = key;
    m_readKeyValid = true;
    auto r = std::make_shared<Readback>();
    r->seconds = seconds;
    r->ready = ready;
    for (const ParticleSystem::LiquidEmitter &e : emitters) {
        auto b = std::make_unique<Readback::Buffer>();
        b->liquid = e.liquid;
        b->capacity = e.capacity;
        Readback *raw = r.get();
        b->result.completed = [raw] { raw->completed.fetch_add(1); };
        rub->readBackBuffer(e.particles, 0, quint32(e.capacity * ParticleSystem::ParticleSize), &b->result);
        r->buffers.push_back(std::move(b));
    }
    m_readback = std::move(r);
}

void LiquidMesher::collect(Readback &r)
{
    if (!r.ready || r.buffers.empty())
        return; // the particles were still catching up: read again
    // The living particles as drops (liquid_sphere.vert's radius), with the first emitter's
    // settings for the whole surface, as the screen-space liquid does.
    const ParticleGraph::Liquid &first = r.buffers.front()->liquid;
    std::vector<LiquidSurface::Drop> drops;
    for (const auto &b : r.buffers) {
        const qsizetype count = qMin<qsizetype>(b->capacity, b->result.data.size() / ParticleSystem::ParticleSize);
        const float *p = reinterpret_cast<const float *>(b->result.data.constData());
        for (qsizetype i = 0; i < count; ++i, p += ParticleSystem::ParticleSize / 4) {
            // position (w age), velocity (w lifetime), color, extra (x size)
            const float age = p[3], lifetime = p[7], size = p[12];
            if (!(age >= 0.0f) || !(age < lifetime))
                continue;
            const float life = std::clamp(age / std::max(lifetime, 1e-4f), 0.0f, 1.0f);
            const float grow = smoothstep(0.0f, GrowIn, life) * (1.0f - smoothstep(1.0f - ShrinkOut, 1.0f, life));
            const float radius = (b->liquid.radius > 0.0f ? b->liquid.radius : 0.5f * size) * grow;
            if (radius <= 1e-6f || !std::isfinite(p[0] + p[1] + p[2]))
                continue;
            drops.push_back({ QVector3D(p[0], p[1], p[2]), radius });
        }
    }
    if (drops.empty()) {
        m_mesh.reset();
        m_meshDrops.clear();
        m_seconds = r.seconds;
        m_empty = true;
        return;
    }
    if (!m_empty && first.smoothing == m_meshSmoothing && sameDrops(drops, m_meshDrops)) {
        m_seconds = r.seconds; // the mesh we have is still the liquid
        m_material = first.material;
        return;
    }
    // A surface meshed before (this mesher or another): taken from the cache.
    if (Result hit; cached(drops, first.smoothing, hit)) {
        m_mesh = hit.mesh;
        m_stats = hit.stats;
        m_meshDrops = std::move(drops);
        m_meshSmoothing = first.smoothing;
        m_material = first.material;
        m_seconds = r.seconds;
        m_empty = false;
        return;
    }
    // A new surface: meshed away from the frames.
    m_seconds = -1.0f;
    m_jobDrops = drops;
    m_jobSeconds = r.seconds;
    m_jobMaterial = first.material;
    m_jobSmoothing = first.smoothing;
    m_jobCancel = std::make_shared<std::atomic<bool>>(false);
    m_job = std::async(std::launch::async, &LiquidMesher::build, std::move(drops), first.smoothing, m_jobCancel);
}

LiquidMesher::Result LiquidMesher::build(std::vector<LiquidSurface::Drop> drops, float smoothing,
                                        std::shared_ptr<const std::atomic<bool>> cancel)
{
    auto cancelled = [&] { return cancel && cancel->load(std::memory_order_relaxed); };
    QElapsedTimer timer;
    timer.start();
    Result out;
    out.stats.drops = int(drops.size());

    // The grid: a cell a fraction of the largest drop, over the drops' reach and two cells more
    // (the border points are outside, so the surface closes inside the grid).
    float maxRadius = 0.0f, maxReach = 0.0f;
    QVector3D lo(1e30f, 1e30f, 1e30f), hi(-1e30f, -1e30f, -1e30f);
    std::vector<float> reaches(drops.size());
    for (size_t i = 0; i < drops.size(); ++i) {
        const LiquidSurface::Drop &d = drops[i];
        reaches[i] = LiquidSurface::reach(d.radius, smoothing);
        maxRadius = std::max(maxRadius, d.radius);
        maxReach = std::max(maxReach, reaches[i]);
        const QVector3D r(reaches[i], reaches[i], reaches[i]);
        const QVector3D a = d.position - r, b = d.position + r;
        lo = QVector3D(std::min(lo.x(), a.x()), std::min(lo.y(), a.y()), std::min(lo.z(), a.z()));
        hi = QVector3D(std::max(hi.x(), b.x()), std::max(hi.y(), b.y()), std::max(hi.z(), b.z()));
    }
    if (maxRadius <= 0.0f || maxReach <= 0.0f)
        return out;
    float h = CellPerRadius * maxRadius;
    const QVector3D extent = hi - lo;
    const float longest = std::max({ extent.x(), extent.y(), extent.z() });
    h = std::max(h, longest / float(MaxGridPoints - 5));
    lo -= QVector3D(2.0f * h, 2.0f * h, 2.0f * h);
    const int nx = int(std::ceil(extent.x() / h)) + 5, ny = int(std::ceil(extent.y() / h)) + 5,
              nz = int(std::ceil(extent.z() / h)) + 5;
    out.stats.gridX = nx;
    out.stats.gridY = ny;
    out.stats.gridZ = nz;
    auto index = [&](int x, int y, int z) { return (size_t(z) * size_t(ny) + size_t(y)) * size_t(nx) + size_t(x); };
    auto point = [&](int x, int y, int z) { return lo + QVector3D(float(x), float(y), float(z)) * h; };

    // The drops in buckets as wide as the largest reach, to find the ones near a point.
    const float bucket = maxReach;
    const int bx = int(std::ceil((extent.x() + 4.0f * h) / bucket)) + 1, by = int(std::ceil((extent.y() + 4.0f * h) / bucket)) + 1,
              bz = int(std::ceil((extent.z() + 4.0f * h) / bucket)) + 1;
    std::vector<std::vector<int>> buckets(size_t(bx) * size_t(by) * size_t(bz));
    auto bucketOf = [&](const QVector3D &p, int &x, int &y, int &z) {
        const QVector3D q = (p - lo) / bucket;
        x = std::clamp(int(q.x()), 0, bx - 1);
        y = std::clamp(int(q.y()), 0, by - 1);
        z = std::clamp(int(q.z()), 0, bz - 1);
    };
    for (size_t i = 0; i < drops.size(); ++i) {
        int x, y, z;
        bucketOf(drops[i].position, x, y, z);
        buckets[(size_t(z) * size_t(by) + size_t(y)) * size_t(bx) + size_t(x)].push_back(int(i));
    }

    // Which points some drop reaches (the rest is outside, without asking the field).
    std::vector<unsigned char> reached(size_t(nx) * size_t(ny) * size_t(nz), 0);
    for (size_t i = 0; i < drops.size(); ++i) {
        const QVector3D a = (drops[i].position - lo) / h;
        const float r = reaches[i] / h;
        const int x0 = std::max(0, int(std::ceil(a.x() - r))), x1 = std::min(nx - 1, int(std::floor(a.x() + r)));
        const int y0 = std::max(0, int(std::ceil(a.y() - r))), y1 = std::min(ny - 1, int(std::floor(a.y() + r)));
        const int z0 = std::max(0, int(std::ceil(a.z() - r))), z1 = std::min(nz - 1, int(std::floor(a.z() + r)));
        for (int z = z0; z <= z1; ++z)
            for (int y = y0; y <= y1; ++y)
                for (int x = x0; x <= x1; ++x)
                    reached[index(x, y, z)] = 1;
    }

    // The field at every reached point.
    const float outside = LiquidSurface::field(QVector3D(), nullptr, 0, smoothing);
    std::vector<float> field(reached.size(), outside);
    parallelFor(nz, [&](int z) {
        if (cancelled())
            return;
        std::vector<LiquidSurface::Drop> near;
        for (int y = 0; y < ny; ++y)
            for (int x = 0; x < nx; ++x) {
                if (!reached[index(x, y, z)])
                    continue;
                const QVector3D p = point(x, y, z);
                int cx, cy, cz;
                bucketOf(p, cx, cy, cz);
                near.clear();
                for (int k = std::max(0, cz - 1); k <= std::min(bz - 1, cz + 1); ++k)
                    for (int j = std::max(0, cy - 1); j <= std::min(by - 1, cy + 1); ++j)
                        for (int i = std::max(0, cx - 1); i <= std::min(bx - 1, cx + 1); ++i)
                            for (int d : buckets[(size_t(k) * size_t(by) + size_t(j)) * size_t(bx) + size_t(i)])
                                if ((drops[size_t(d)].position - p).lengthSquared() <= reaches[size_t(d)] * reaches[size_t(d)])
                                    near.push_back(drops[size_t(d)]);
                field[index(x, y, z)] = near.empty() ? outside : LiquidSurface::field(p, near.data(), int(near.size()), smoothing);
            }
    });

    if (cancelled())
        return {};

    // Surface nets: a vertex in each cell the field changes sign in, at the average of where it
    // crosses 0 along the cell's edges; its normal from the gradient of the field interpolated
    // in the cell (pointing to lower values: out of the liquid).
    static const int corner[8][3] = { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 }, { 1, 1, 0 },
                                      { 0, 0, 1 }, { 1, 0, 1 }, { 0, 1, 1 }, { 1, 1, 1 } };
    static const int edge[12][2] = { { 0, 1 }, { 2, 3 }, { 4, 5 }, { 6, 7 }, { 0, 2 }, { 1, 3 },
                                     { 4, 6 }, { 5, 7 }, { 0, 4 }, { 1, 5 }, { 2, 6 }, { 3, 7 } };
    auto mesh = std::make_shared<Mesh>();
    mesh->name = QStringLiteral("Liquid");
    mesh->source = QStringLiteral("liquid:");
    std::unordered_map<size_t, quint32> cellVertex; // cell (by its lowest point's index) -> vertex
    for (int z = 0; z + 1 < nz; ++z) {
        if (cancelled())
            return {};
        for (int y = 0; y + 1 < ny; ++y)
            for (int x = 0; x + 1 < nx; ++x) {
                float v[8];
                int inside = 0;
                bool any = false;
                for (int c = 0; c < 8; ++c) {
                    const size_t at = index(x + corner[c][0], y + corner[c][1], z + corner[c][2]);
                    any = any || reached[at];
                    v[c] = field[at];
                    inside += v[c] > 0.0f ? 1 : 0;
                }
                if (!any || inside == 0 || inside == 8)
                    continue;
                QVector3D sum;
                int crossings = 0;
                for (const auto &e : edge) {
                    const float a = v[e[0]], b = v[e[1]];
                    if ((a > 0.0f) == (b > 0.0f))
                        continue;
                    const float t = a / (a - b);
                    const QVector3D pa { float(corner[e[0]][0]), float(corner[e[0]][1]), float(corner[e[0]][2]) };
                    const QVector3D pb { float(corner[e[1]][0]), float(corner[e[1]][1]), float(corner[e[1]][2]) };
                    sum += pa + (pb - pa) * t;
                    ++crossings;
                }
                const QVector3D f = sum / float(crossings); // in the cell, 0..1
                // The trilinear field's gradient at f.
                const float fx = f.x(), fy = f.y(), fz = f.z();
                auto lerp = [](float a, float b, float t) { return a + (b - a) * t; };
                const float gx = lerp(lerp(v[1] - v[0], v[3] - v[2], fy), lerp(v[5] - v[4], v[7] - v[6], fy), fz);
                const float gy = lerp(lerp(v[2] - v[0], v[3] - v[1], fx), lerp(v[6] - v[4], v[7] - v[5], fx), fz);
                const float gz = lerp(lerp(v[4] - v[0], v[5] - v[1], fx), lerp(v[6] - v[2], v[7] - v[3], fx), fy);
                QVector3D n = -QVector3D(gx, gy, gz);
                n = n.lengthSquared() > 0.0f ? n.normalized() : QVector3D(0.0f, 1.0f, 0.0f);
                MeshVertex mv {};
                mv.position = point(x, y, z) + f * h;
                mv.normal = n;
                cellVertex.emplace(index(x, y, z), quint32(mesh->vertices.size()));
                mesh->vertices.push_back(mv);
            }
    }

    // A quad across each grid edge the field changes sign along, joining the vertices of the
    // four cells around it; wound so its front faces out of the liquid.
    auto vertexOf = [&](int x, int y, int z) {
        const auto it = cellVertex.find(index(x, y, z));
        return it == cellVertex.end() ? -1 : int(it->second);
    };
    auto quad = [&](int a, int b, int c, int d, bool flip) {
        if (a < 0 || b < 0 || c < 0 || d < 0)
            return;
        if (flip)
            std::swap(b, d);
        // Split along the shorter diagonal.
        const auto &V = mesh->vertices;
        const float ac = (V[size_t(a)].position - V[size_t(c)].position).lengthSquared();
        const float bd = (V[size_t(b)].position - V[size_t(d)].position).lengthSquared();
        const quint32 q[4] = { quint32(a), quint32(b), quint32(c), quint32(d) };
        const int s = ac <= bd ? 0 : 1;
        mesh->indices.insert(mesh->indices.end(), { q[s], q[s + 1], q[(s + 2) % 4], q[s], q[(s + 2) % 4], q[(s + 3) % 4] });
    };
    for (int z = 1; z + 1 < nz; ++z) {
        if (cancelled())
            return {};
        for (int y = 1; y + 1 < ny; ++y)
            for (int x = 1; x + 1 < nx; ++x) {
                const float v0 = field[index(x, y, z)];
                const bool in0 = v0 > 0.0f;
                // along x: the cells around the edge (x, y, z) - (x + 1, y, z)
                if (in0 != (field[index(x + 1, y, z)] > 0.0f))
                    quad(vertexOf(x, y - 1, z - 1), vertexOf(x, y, z - 1), vertexOf(x, y, z), vertexOf(x, y - 1, z), !in0);
                if (in0 != (field[index(x, y + 1, z)] > 0.0f))
                    quad(vertexOf(x - 1, y, z - 1), vertexOf(x - 1, y, z), vertexOf(x, y, z), vertexOf(x, y, z - 1), !in0);
                if (in0 != (field[index(x, y, z + 1)] > 0.0f))
                    quad(vertexOf(x - 1, y - 1, z), vertexOf(x, y - 1, z), vertexOf(x, y, z), vertexOf(x - 1, y, z), !in0);
            }
    }

    // The winding above is meant to face out; if the enclosed volume comes out negative, every
    // triangle is turned (the normals, from the field, are right either way).
    double volume = 0.0;
    for (size_t i = 0; i + 2 < mesh->indices.size(); i += 3) {
        const QVector3D &a = mesh->vertices[mesh->indices[i]].position, &b = mesh->vertices[mesh->indices[i + 1]].position,
                        &c = mesh->vertices[mesh->indices[i + 2]].position;
        volume += double(QVector3D::dotProduct(a, QVector3D::crossProduct(b, c)));
    }
    if (volume < 0.0)
        for (size_t i = 0; i + 2 < mesh->indices.size(); i += 3)
            std::swap(mesh->indices[i + 1], mesh->indices[i + 2]);

    if (mesh->indices.empty())
        return out;
    mesh->finish();
    out.mesh = mesh;
    out.stats.triangles = int(mesh->indices.size() / 3);
    out.stats.milliseconds = double(timer.nsecsElapsed()) / 1e6;
    return out;
}
