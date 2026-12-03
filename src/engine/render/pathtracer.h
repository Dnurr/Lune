#pragma once

#include "photonmap.h"

#include <QMatrix4x4>
#include <QSize>
#include <QVector3D>
#include <QVector4D>
#include <memory>
#include <vector>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiComputePipeline;
class QRhiGraphicsPipeline;
class QRhiRenderPassDescriptor;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiShaderResourceBindings;
class QRhiTexture;
class RayScene;
class RtPathTracer;

// The traced render (the "Traced" shading, ViewSettings::tracedSamples): path_trace.comp traces
// one path per pixel per frame against the whole scene's ray scene and adds it into an
// accumulation image (RGBA32F: the sum and the count); trace_resolve.frag shows the average in
// the scene pass, before exposure and tonemapping. It starts over when the camera, the image's
// size or the scene (the instances, the lights, the environment: a hash the Renderer computes)
// change, and stops adding once it has its target of samples (accumulating() turns false, so
// the viewport stops asking for frames, and an image render can finish).
class PathTracer
{
public:
    PathTracer();
    ~PathTracer();

    static constexpr int MaxBounces = 8; // frame.w in path_trace.comp
    // The most samples one frame adds (setSamplesPerFrame()); each has its uniforms' block.
    static constexpr int MaxSamplesPerFrame = PhotonMap::MaxBlocks;
    // The most Fluid Volumes traced (trace_volumes.glsl's MAX_TRACE_VOLUMES).
    static constexpr int MaxVolumes = 4;
    // The majorant grid's cells: this many voxels per side (trace_volumes.glsl's VOLUME_BRICK).
    // The bricks atlas: a volume's cells x * y along a row, one row per z, MaxBrickAxis rows per
    // volume (a grid has at most 512 voxels a side: FluidVolume::MaxFileAxis; a simulation's 256,
    // FluidVolume::resolution), so 4096 x 256 texels for MaxVolumes.
    static constexpr int BrickSize = 8;
    static constexpr int MaxBrickAxis = 512 / BrickSize;

    // A Fluid Volume as traced (from FluidSystem::tracedVolumes()): its fields and its look.
    struct Volume
    {
        QRhiTexture *fields = nullptr; // x = smoke, y = temperature, z = fuel, w = flame (3D, RGBA16F); not owned
        QMatrix4x4 model;              // box space (the cube -0.5..0.5) -> world
        int nx = 1, ny = 1, nz = 1;
        float voxelSize = 1.0f;
        float density = 1.0f;          // extinction per unit of smoke per world unit
        float emission = 0.0f;         // brightness per unit of temperature
        float anisotropy = 0.0f;       // the phase function's g (Henyey-Greenstein)
        QVector3D color, extinction, emissionColor; // linear
        QVector4D fire;                // fluid_fire.glsl's (FluidSystem::fireUniform())
        quint64 revision = 0;          // changes whenever the fields do (FluidSystem)
        int step = 0;
        // Detail (FluidVolume::detail): rest fields A and B (3D, half resolution; not owned, null
        // without detail), the amount, A's weight, noise cycles across the box per axis.
        QRhiTexture *rest[2] = {};
        float detail = 0.0f;
        float restWeight = 1.0f;
        QVector3D detailFrequency;
    };

    // What path_trace.comp reads from the Renderer (not owned): mesh.frag's lights and
    // environment blocks, the sky's cube and its importance sampling tables, the spectral tables.
    struct Inputs
    {
        QRhiBuffer *lights = nullptr;
        QRhiBuffer *environment = nullptr;
        QRhiTexture *environmentMap = nullptr;
        QRhiSampler *cubeSampler = nullptr;
        QRhiTexture *environmentDistribution = nullptr; // IblMaps::distribution()
        QRhiTexture *spectralCie = nullptr;
        QRhiTexture *spectralTable = nullptr;
        QRhiSampler *spectralSampler = nullptr;

        bool operator==(const Inputs &) const = default;
    };

    void initialize(QRhi *rhi, const RayScene *rays);
    // The resolve's pipeline, for the scene pass.
    void createPipelines(QRhiRenderPassDescriptor *sceneRp);
    void release();
    void setInputs(const Inputs &inputs);

    // This frame: the camera (`viewProj`: OpenGL convention), the image's size, the scene's
    // hash, the target of samples and the noise options (ViewSettings::tracedClamp,
    // tracedFilterGlossy: path_trace.comp's options.xy). Starts over when any of them (but the
    // target) changed.
    void prepare(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &viewProj, const QVector3D &eye, const QSize &size,
                 quint64 sceneHash, int targetSamples, float clamp, float filterGlossy,
                 const PhotonMap::Settings &photons = {});
    // This frame's Fluid Volumes (at most MaxVolumes), after the fluids simulated and before
    // render(): starts over when they changed. `pending`: the simulation is still catching up,
    // so this frame adds no sample (like setHold()).
    void setVolumes(QRhiResourceUpdateBatch *rub, const std::vector<Volume> &volumes, bool pending);
    // Adds this frame's sample (a compute pass, outside any render pass), unless the target is met;
    // with the progressive denoise, also its step (readbacks, the result's upload).
    void render(QRhiCommandBuffer *cb);
    // Inside the scene pass: the average so far, or its latest denoised version.
    void resolve(QRhiCommandBuffer *cb);

    // The viewport's denoise (Denoiser, OIDN): while it accumulates, at 16, 64, 256, ... samples
    // and once more when it has them all, the accumulation and the guides are read back and
    // denoised on a thread of their own; the resolve shows the latest result until the image
    // starts over. Image renders denoise once, themselves (ImageRenderSession), so it's off there.
    void setProgressiveDenoise(bool on) { m_progressiveDenoise = on; }
    // Whether a denoised image is shown (the stats, tests).
    bool showingDenoised() const { return m_showDenoised; }
    // Why the progressive denoise failed (OIDN missing, or its error), empty while it works: it
    // isn't tried again, and the viewport tells the user (Viewport::warning()).
    QString denoiseError() const { return m_denoiseError; }
    // The caustic photon map made before each sample (photons.glsl).
    const PhotonMap &photonMap() const { return m_photonMap; }

    int samples() const { return m_samples; }
    // The accumulation (rgb: the sum of the samples, a: their count) and the denoiser's guides,
    // summed the same way: the first surface's albedo and normal (RGBA32F, the image's size).
    QRhiTexture *accumulation() const { return m_accumulation.get(); }
    QRhiTexture *albedoGuide() const { return m_albedoGuide.get(); }
    QRhiTexture *normalGuide() const { return m_normalGuide.get(); }
    // Whether the samples are traced on the RT cores (RtPathTracer: a Vulkan device with ray
    // queries, as image renders make) rather than with the compute BVH.
    bool hardware() const { return m_rt != nullptr; }
    bool accumulating() const { return m_active && m_samples < m_target; }
    // More frames are wanted: samples to add, or a denoise to start or to pick up.
    bool busy() const;
    // Off at the start of each frame the Renderer doesn't trace (so needsAnotherFrame() is false).
    void setActive(bool active) { m_active = active; }
    // Before prepare(): add no sample this frame though the target isn't met (the scene isn't
    // ready: the liquid's mesh is being made). Starting over still happens; busy() stays true.
    void setHold(bool hold) { m_hold = hold; }
    // How many samples a frame adds (1..MaxSamplesPerFrame; 1 by default, the viewport's). Image
    // renders add several: each frame's own work (the raster passes, waiting for the GPU) is
    // then shared by them.
    void setSamplesPerFrame(int samples) { m_samplesPerFrame = qBound(1, samples, MaxSamplesPerFrame); }
    // The first sample's index (0: as usual): a render farm splits one image's samples between
    // GPUs, each rendering its range of the same sequence (offset K, then K + 1, ...), and the
    // ranges' averages, weighed by their counts, are the image of all the samples. Starts over.
    void setSampleOffset(int offset);
    int sampleOffset() const { return m_sampleOffset; }

private:
    void rebuildBindings();
    void startOver();
    void writeSampleBlocks(QRhiResourceUpdateBatch *rub);
    void volumeMaxima(QRhiCommandBuffer *cb);
    void traceSamples(QRhiCommandBuffer *cb);
    void denoiseStep(QRhiCommandBuffer *cb);
    int nextDenoiseAt() const;
    struct DenoiseJob;

    QRhi *m_rhi = nullptr;
    const RayScene *m_rays = nullptr;
    Inputs m_inputs;
    QSize m_size;
    QMatrix4x4 m_viewProj;
    QVector3D m_eye;
    quint64 m_sceneHash = 0;
    float m_clamp = -1.0f, m_filterGlossy = -1.0f;
    PhotonMap::Settings m_photonSettings;
    PhotonMap m_photonMap;
    quint64 m_photonGeneration = ~quint64(0);
    int m_samples = 0;    // added so far
    int m_target = 0;
    bool m_active = false;
    int m_samplesThisFrame = 0; // prepare()'s, added by render()
    int m_samplesPerFrame = 1;
    int m_sampleOffset = 0; // setSampleOffset
    quint32 m_ubufStride = 256; // a sample's block in m_ubuf (its size rounded to the alignment)
    bool m_hold = false;
    quint64 m_generation = ~quint64(0);
    bool m_bindingsDirty = true;

    std::unique_ptr<QRhiBuffer> m_ubuf, m_resolveUbuf;
    std::unique_ptr<QRhiTexture> m_accumulation, m_albedoGuide, m_normalGuide;
    std::unique_ptr<QRhiSampler> m_nearest;
    std::unique_ptr<QRhiShaderResourceBindings> m_traceSrb, m_resolveSrb;
    std::unique_ptr<QRhiComputePipeline> m_tracePipe;
    std::unique_ptr<QRhiGraphicsPipeline> m_resolvePipe;
    std::unique_ptr<RtPathTracer> m_rt; // null: the compute path

    // The Fluid Volumes (trace_volumes.glsl): their block (binding 15), fields (16..19: a 1x1x1
    // stand-in for the unused ones) and largest smoke (20: a texel each, R32F, made when they
    // change by trace_volume_columns.comp into a column image per volume, then
    // trace_volume_max.comp).
    std::vector<Volume> m_volumes;
    quint64 m_volumeKey = 0;
    bool m_maximaDirty = false;
    std::unique_ptr<QRhiBuffer> m_volumeUbuf, m_maxUbuf;
    std::unique_ptr<QRhiTexture> m_volumeStandIn, m_volumeMaxima, m_volumeBricks;
    std::unique_ptr<QRhiTexture> m_columns[MaxVolumes];
    std::unique_ptr<QRhiSampler> m_linear;
    std::unique_ptr<QRhiShaderResourceBindings> m_columnSrbs[MaxVolumes], m_maxSrbs[MaxVolumes], m_brickSrbs[MaxVolumes];
    QRhiTexture *m_columnSrbFields[MaxVolumes] = {}; // the fields each column binding set reads
    std::unique_ptr<QRhiComputePipeline> m_columnPipe, m_maxPipe, m_brickPipe;
    quint32 m_maxStride = 256;
    bool m_volumeUploads = false; // the stand-in's and the maxima's zeros

    // The progressive denoise.
    bool m_progressiveDenoise = false;
    bool m_denoiseFailed = false;  // OIDN missing or failing: not tried again
    QString m_denoiseError;        // why
    bool m_showDenoised = false;
    int m_denoisedAt = 0;          // the samples of the denoise shown or under way (0: none)
    quint64 m_startCount = 0;      // how many times the accumulation started over
    std::shared_ptr<DenoiseJob> m_job;
    std::unique_ptr<QRhiTexture> m_denoised; // averages, alpha 1 (the resolve divides by it)
    std::unique_ptr<QRhiShaderResourceBindings> m_denoisedSrb;
};
