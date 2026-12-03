#pragma once

#include <QString>
#include <atomic>
#include <future>
#include <memory>
#include <vector>

#include "engine/material/particlegraph.h"
#include "engine/scene/mesh.h"
#include "liquidsurface.h"
#include "particles.h"

class QRhi;
class QRhiResourceUpdateBatch;

// The liquids as a mesh, for the traced render (docs/rendering.md, "Traced liquids"): the
// particles of the liquid emitters (ParticleSystem::liquids()) read back from the GPU, and a
// closed surface extracted from them on a thread of their own, which the Renderer puts in the
// scene's RayScene as an instance with the liquid's material (so the path tracer refracts,
// absorbs and disperses through it like through glass).
//
//   1. request(), after the particles are simulated: a readback of every liquid emitter's
//      buffer, unless one is under way (QRhi completes it a frame or two later).
//   2. When it completes: the living particles become drops (LiquidSurface::Drop: the
//      position, and the radius the screen-space liquid gives them, grown and shrunk with the
//      particle's life), and if they differ from the last mesh's, a job meshes them:
//      LiquidSurface::field() (the Author's) sampled on a grid whose cells are a fraction of
//      the drop radius (sparse: only the points some drop reaches), then surface nets: a
//      vertex in each cell the field changes sign in, a quad across each grid edge it changes
//      sign along, normals from the field's gradient.
//   3. mesh(): the latest result, kept until a newer one.
//
// Every readback is tagged with the scene time it was asked at, so upToDate(seconds) tells
// whether mesh() is the liquid at that time: until it is, the Renderer holds the path tracer
// (no samples of a stale liquid).
//
// The cache: the meshes made are kept in memory for every LiquidMesher of the process (the
// viewport's and the image renders', a video's included), by their drops and smoothing. Drops
// the same as a kept mesh's (a frame rendered again, a video rendered again after a change to
// the materials, lights or camera, a scrub back to a frame seen) take that mesh instead of
// meshing them again. Past setCacheBudget() bytes the least recently used go first. Being keyed
// by the drops themselves, it can't hand out a stale mesh: an edit that moves the particles
// makes other drops, and a change to LiquidSurface's code needs a new build (a new process).
class LiquidMesher
{
public:
    // The grid's cell: the smallest drop radius times this. Smaller: finer and slower.
    static constexpr float CellPerRadius = 0.5f;
    // At most this many grid points along an axis (the cells grow when the liquid is wider).
    static constexpr int MaxGridPoints = 256;
    // The cache's memory (system memory, every mesher together) unless setCacheBudget() says.
    static constexpr quint64 DefaultCacheBudget = 1024ull * 1024 * 1024;

    // The cache's budget in bytes; 0 turns it off. Less than it holds drops the oldest meshes.
    static void setCacheBudget(quint64 bytes);
    // What the cache holds: bytes and meshes.
    static quint64 cacheBytes();
    static int cacheMeshes();

    LiquidMesher();
    ~LiquidMesher();

    void initialize(QRhi *rhi);
    void release();

    // After ParticleSystem::simulate() (outside any pass): reads back `emitters` (the scene's
    // liquids at scene time `seconds`; `ready`: the particles are at that time, not still
    // catching up; `changes`: ParticleSystem::changeCount()) when the particles or the liquid
    // settings changed since the last readback, unless a readback or a job is under way. Also
    // picks up finished ones.
    void request(QRhiResourceUpdateBatch *rub, const std::vector<ParticleSystem::LiquidEmitter> &emitters,
                 float seconds, bool ready, quint64 changes);

    // The liquid's surface (world space), or null (no liquid, or none meshed yet).
    MeshPtr mesh() const { return m_mesh; }
    // The scene material on it (ParticleGraph::Liquid::material of the first emitter).
    quint64 material() const { return m_material; }
    // Whether mesh() is the liquid at scene time `seconds` (or there's none then).
    bool upToDate(float seconds) const;
    // Some work under way (a readback, a job): frames are wanted.
    bool busy() const;
    // For the stats: the last mesh's drops, grid and triangles, how long the job took, and
    // whether it came from the cache (no job this time).
    struct Stats
    {
        int drops = 0;
        int gridX = 0, gridY = 0, gridZ = 0;
        int triangles = 0;
        double milliseconds = 0.0;
        bool cached = false;
    };
    Stats stats() const { return m_stats; }

private:
    struct Readback;
    struct Result
    {
        MeshPtr mesh;
        Stats stats;
    };
    // `cancel`: set when the mesher is released (closing Lune, a new device): the job stops
    // at the next slice of the grid and gives back no mesh, so release() doesn't wait for a
    // whole surface meshed on every core.
    static Result build(std::vector<LiquidSurface::Drop> drops, float smoothing,
                        std::shared_ptr<const std::atomic<bool>> cancel);
    // The cache (see above): a kept mesh of exactly these drops, or false; keeping a new one.
    static bool cached(const std::vector<LiquidSurface::Drop> &drops, float smoothing, Result &out);
    static void keep(const std::vector<LiquidSurface::Drop> &drops, float smoothing, const Result &result);
    void collect(Readback &r);

    QRhi *m_rhi = nullptr;
    std::shared_ptr<Readback> m_readback;     // under way, or null
    quint64 m_readKey = 0;                    // the particles, time and settings last read back
    bool m_readKeyValid = false;
    std::future<Result> m_job;                // under way when valid()
    std::shared_ptr<std::atomic<bool>> m_jobCancel; // stops m_job (release())
    std::vector<LiquidSurface::Drop> m_jobDrops; // what the job meshes
    float m_jobSeconds = -1.0f;
    quint64 m_jobMaterial = 0;
    float m_jobSmoothing = 0.0f;

    MeshPtr m_mesh;
    std::vector<LiquidSurface::Drop> m_meshDrops; // what m_mesh was made from
    float m_meshSmoothing = 0.0f;
    float m_seconds = -1.0f;   // the scene time m_mesh is known to match (-1: none)
    bool m_empty = true;       // the last readback found no liquid
    quint64 m_material = 0;
    Stats m_stats;
};
