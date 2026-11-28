#pragma once

#include <QVector3D>
#include <memory>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiComputePipeline;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiShaderResourceBindings;
class QRhiTexture;
class RayScene;

// The traced render's caustic photon map (photons.glsl; docs/rendering.md, "Photon caustics"),
// owned by the PathTracer: before each sample, three compute passes make a fresh one
//
//   photon_clear.comp  empties the hash grid and the photon count
//   photon_trace.comp  shoots the photons from the lights toward the glass (the Author's
//                      tracePhoton()) and stores the ones that reach a diffuse surface through it
//   photon_grid.comp   files the stored photons in the hash grid
//
// and path_trace.comp gathers them (bindings 13, 14) within a radius that shrinks from sample to
// sample as progressive photon mapping prescribes (Knaus and Zwicker 2011: r_{i+1}^2 = r_i^2
// (i + alpha) / (i + 1)), so the accumulation's average converges to the caustic.
//
// QRhi compute on every backend, the photons traced with the compute BVH; on a device with RT
// cores RtPathTracer traces them instead (photon_trace.comp built with ray queries, between
// clear() and grid()).
class PhotonMap
{
public:
    static constexpr int CellBits = 20;            // 2^20 hash grid cells
    static constexpr float Alpha = 0.7f;           // how fast the radius shrinks (0..1: smaller is faster)
    static constexpr int MaxPhotons = 1 << 22;     // per sample

    // What a sample's map is made of.
    struct Settings
    {
        int photons = 0;          // shot per sample; 0: off
        float radius = 0.0f;      // the first sample's gather radius (world units); <= 0: from the glass's size
        QVector3D target;         // a sphere around the transmissive instances: what to aim at
        float targetRadius = 0.0f; // 0: no glass (off)
        bool operator==(const Settings &) const = default;
    };

    PhotonMap();
    ~PhotonMap();

    void initialize(QRhi *rhi, const RayScene *rays);
    void release();
    // What photon_trace.comp reads from the Renderer (not owned).
    void setInputs(QRhiBuffer *lights, QRhiTexture *spectralCie, QRhiTexture *spectralTable, QRhiSampler *spectralSampler);

    // The samples one frame can make (PathTracer::MaxSamplesPerFrame): the uniforms hold a block
    // for each, picked with a dynamic offset (blockOffset()), so they don't overwrite each other.
    static constexpr int MaxBlocks = 8;

    // Sample `sampleIndex`'s map (0: the first, with settings.radius): its uniforms, in block
    // `block` (the sample's place in its frame). Whether it's on (photons, glass, lights given);
    // off, path_trace.comp sees photonsOn() false. Called for each sample of a frame, in order.
    bool prepare(QRhiResourceUpdateBatch *rub, const Settings &settings, int sampleIndex, int block = 0);
    // The three passes (outside any render pass) of the sample in `block`, when prepare() said on.
    void build(QRhiCommandBuffer *cb, int block = 0);
    // The same one at a time, for a tracer that traces the photons itself (RtPathTracer: clear(),
    // its own photon_trace dispatch of emitted() invocations, grid()). Nothing when off.
    void clear(QRhiCommandBuffer *cb, int block = 0);
    void trace(QRhiCommandBuffer *cb, int block = 0);
    void grid(QRhiCommandBuffer *cb, int block = 0);
    int emitted() const { return m_on ? m_emitted : 0; }
    // The uniforms' blocks: the size of one (what binding 13 sees) and where block `block` starts.
    static quint32 blockSize();
    quint32 blockOffset(int block) const { return quint32(block) * m_blockStride; }

    bool on() const { return m_on; }
    float radius() const { return m_radius; } // this sample's

    // For path_trace.comp (bindings 13, 14), on or off (valid buffers either way). The data: the
    // header, the grid's cells, the chains and the photons, in one buffer (photons.glsl).
    QRhiBuffer *uniforms() const { return m_ubuf.get(); }
    QRhiBuffer *data() const { return m_data.get(); }
    // Changes when the buffers are made again (binding sets that use them must be too).
    quint64 generation() const { return m_generation; }

private:
    bool rebuildBindings();
    void ensureCapacity(int photons);

    QRhi *m_rhi = nullptr;
    const RayScene *m_rays = nullptr;
    QRhiBuffer *m_lights = nullptr;
    QRhiTexture *m_spectralCie = nullptr, *m_spectralTable = nullptr;
    QRhiSampler *m_spectralSampler = nullptr;
    void pass(QRhiCommandBuffer *cb, QRhiComputePipeline *pipe, QRhiShaderResourceBindings *srb, int groups,
              int block);

    quint32 m_blockStride = 256; // a block's size rounded up to the uniform buffer alignment
    int m_capacity = 0;
    int m_emitted = 0;
    bool m_on = false;
    float m_radius = 0.0f;
    float m_radius2 = 0.0f;  // this sample's radius, squared
    int m_lastSample = -1;   // the sample m_radius2 is for
    float m_firstRadius = 0.0f;
    quint64 m_generation = 0;
    quint64 m_raysGeneration = ~quint64(0);
    bool m_bindingsDirty = true;

    std::unique_ptr<QRhiBuffer> m_ubuf, m_data;
    std::unique_ptr<QRhiShaderResourceBindings> m_clearSrb, m_traceSrb, m_gridSrb;
    std::unique_ptr<QRhiComputePipeline> m_clearPipe, m_tracePipe, m_gridPipe;
};
