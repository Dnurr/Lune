#pragma once

#include <QSize>
#include <memory>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiTexture;
class RayScene;

// path_trace.comp on the RT cores: the same shader built with LUNE_RAY_QUERY (raytrace.glsl's
// traceGlass() becomes a ray query against a TLAS instead of the compute BVH walk), dispatched
// natively next to QRhi on a Vulkan device made by VkRayTracing::createDevice() (the image
// renders of the traced shading; see docs/rendering.md, "Hardware ray tracing").
//
// QRhi can't bind an acceleration structure and qsb can't translate ray query shaders, so this
// is a native Vulkan compute pipeline (SPIR-V from glslangValidator at build time,
// :/shaders/path_trace_rq.spv) whose descriptor sets are made from the QRhi resources' native
// handles, recorded between QRhiCommandBuffer::beginExternal() and endExternal().
//
// Acceleration structures: a BLAS per RayScene tree (mesh range), from the tree's own vertices
// and triangles, so a ray query's primitive index is the tree's triangle index (the shader
// reads the normals from the ray scene's buffers as the compute path does); built once, kept
// while the ray scene places it. A TLAS of RayScene::placed() every frame (instance custom
// index = the ray scene's instance index), one per frame in flight.
//
// The caustic photons too (PhotonMap): photon_trace.comp built the same way
// (:/shaders/photon_trace_rq.spv), its bindings a subset of path_trace.comp's, so it shares the
// pipeline layout and the frame's descriptor set. A sample: PhotonMap::clear(), begin() (the
// acceleration structures, the descriptor set), tracePhotons(), PhotonMap::grid(), trace().
class RtPathTracer
{
public:
    // What path_trace.comp reads (PathTracer's and the Renderer's QRhi resources).
    struct Resources
    {
        const RayScene *rays = nullptr;
        QRhiBuffer *trace = nullptr;        // binding 0 (dynamic uniform, a block per sample)
        quint32 traceBlock = 0;             // one block's size
        QRhiTexture *accumulation = nullptr; // binding 1 (RGBA32F, load/store)
        QRhiTexture *albedoGuide = nullptr;  // binding 5 (RGBA32F, load/store)
        QRhiTexture *normalGuide = nullptr;  // binding 6 (RGBA32F, load/store)
        QRhiBuffer *lights = nullptr;       // binding 2 (dynamic uniform)
        QRhiBuffer *environment = nullptr;  // binding 3 (dynamic uniform)
        QRhiTexture *environmentMap = nullptr; // binding 4 (cube)
        QRhiTexture *environmentDistribution = nullptr; // binding 22 (2D R32F: IblMaps::distribution())
        QRhiTexture *spectralCie = nullptr;    // binding 25 (2D)
        QRhiTexture *spectralTable = nullptr;  // binding 26 (3D)
        QRhiBuffer *photonUniforms = nullptr;  // binding 13 (dynamic uniform, a block per sample)
        quint32 photonBlock = 0;               // one block's size
        QRhiBuffer *photonData = nullptr;      // binding 14 (storage)
        QRhiBuffer *volumeUniforms = nullptr;  // binding 15 (uniform: the Fluid Volumes)
        QRhiTexture *volumeFields[4] = {};     // bindings 16..19 (3D, linear: PathTracer::MaxVolumes)
        QRhiTexture *volumeMaxima = nullptr;   // binding 20 (2D R32F, nearest)
        QRhiTexture *volumeBricks = nullptr;   // binding 21 (2D R32F, nearest: the majorant grids)
        QRhiTexture *volumeRest[8] = {};       // bindings 28..35 (3D: each volume's rest fields A, B), sampler 36 (linear)
    };

    RtPathTracer();
    ~RtPathTracer();

    // Whether `rhi` is a Vulkan device with ray queries (VkRayTracing::isRayTracingDevice) and
    // the ray query shader is there; then creates the pipeline. False: use the compute path.
    bool initialize(QRhi *rhi);
    // Waits for the device and destroys everything native.
    void release();

    // Records, outside any pass: the acceleration structures for the ray scene's instances and
    // this frame's descriptor set. False if it couldn't (a texture format it doesn't know):
    // nothing recorded, and tracePhotons() and trace() do nothing this frame.
    bool begin(QRhiCommandBuffer *cb, const Resources &r);
    // Whether the photons can be traced here (the ray query photon shader is there).
    bool tracesPhotons() const;
    // After begin(), outside any pass: `count` photons (photon_trace.comp, 64 per group), with the
    // uniforms' blocks at these offsets (bindings 0 and 13: the sample's).
    void tracePhotons(QRhiCommandBuffer *cb, int count, quint32 traceOffset, quint32 photonOffset);
    // After begin() (and the photon map's passes), outside any pass: one sample over `size`
    // (8x8 groups), its blocks at these offsets. Called once for each sample of the frame.
    void trace(QRhiCommandBuffer *cb, const QSize &size, quint32 traceOffset, quint32 photonOffset);

private:
    struct Impl;
    std::unique_ptr<Impl> d;
};
