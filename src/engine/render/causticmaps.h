#pragma once

#include <QList>
#include <QMatrix4x4>
#include <QRectF>
#include <QSize>
#include <QVector3D>
#include <array>
#include <memory>
#include <vector>
#include <rhi/qshader.h>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiComputePipeline;
class QRhiGraphicsPipeline;
class RayScene;
class SpectralTables;
class QRhiRenderBuffer;
class QRhiRenderPassDescriptor;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiShaderResourceBinding;
class QRhiShaderResourceBindings;
class QRhiTexture;
class QRhiTextureRenderTarget;

// Caustic maps: the light that glass (closed blend meshes with transmission) bends onto the
// surfaces behind it, and the shadow it leaves. Per light with caustics (up to MaxViews), a
// view from the light fitted to the glass casters' bounds as the light sees them (perspective
// for point lights, orthographic for directional ones, Margin times wider than those bounds):
//
//   1. receivers  the opaque scene's depth from the light: receiverMap = (world position, axis depth)
//   2. back       the glass's far side, the nearest per texel: glassBack = (normal out, axis depth)
//   3. front      the glass's near side through its material (caustic_material.glsl, MRT):
//                   glassFront0 = (world position, axis depth)     glassFront1 = (normal, ior)
//                   glassFront2 = (attenuationColor, transmission) glassFront3 = (attenuationDistance,
//                                                                    dispersion, roughness, 1)
//   4. trace      one photon per texel of the view (Resolution^2), a compute shader:
//                 caustic_trace.comp follows the light through the glass to the receiver it falls
//                 on (tracePhoton; the glass's maps, or its triangles in the RayScene):
//                   hitMap0 = (where it lands, 1; 0 where it doesn't)  hitMap1 = (its weight)
//   5. beams      each cell of 2 x 2 neighboring photons is a beam of light: caustic_beam.vert
//                 draws the quad their 4 landing points span, with the cell's light spread over
//                 its area (wide where the light spreads, small and bright where it focuses);
//                 a cell smaller than about a texel becomes a Gaussian splat instead (so the
//                 focus isn't lost between pixel centers). Added up in the accumulation map
//   6. resolve    causticMap = (light that came through glass, glass's front axis depth)
//   7. positions  the camera's view of the receivers (screen size): scenePositions = (world
//                 position, distance along the camera's axis)
//   8. shadows    glass_shadow.comp (only with traced shadows, setTraced()): at half the
//                 screen's resolution (ShadowScale), per light with caustics, ShadowSamples rays
//                 from a pixel's surface toward the light's disk against the glass's triangles
//                 (RayScene): glassShadowMap, rgba16f, two half-size views side by side (view k at
//                 x + k * half width): rgb the light the glass lets through along the rays that
//                 cross it (spectral), a the fraction of the rays that cross it. The photons then
//                 leave the absorption to these rays. Then glass_shadow_upsample.comp brings it
//                 back to the screen's size (glassShadowMap: each pixel from the 4 nearest traced
//                 ones, weighted by how close their surfaces are to its own), so mesh.frag reads
//                 one texel per pixel and pays nothing for the reconstruction.
//
// "Axis depth": distance along the view's axis, dot(p, forward) - dot(eye, forward), the same
// measure for both kinds of view. Normalization: without glass, each photon would fall on its
// own texel and each texel would get 1; so causticMap.rgb is the light through glass relative
// to the unblocked light (1 = as if there were no glass, > 1 focused, 0 none).
//
// All views share atlases MaxViews * Resolution wide, Resolution high: view k is the region
// x in [k * Resolution, (k + 1) * Resolution).
//
// mesh.frag reads causticMap (binding MapBinding, through the material textures' sampler)
// and causticBuf (UniformBinding): see the caustics block there.
class CausticMaps
{
public:
    static constexpr int MaxViews = 2;
    static constexpr int Resolution = 1024;
    static constexpr int AccumScale = 2; // the beams' accumulation map: this times the resolution
    static constexpr int MapBinding = 28;     // causticMap in mesh.frag
    static constexpr int UniformBinding = 29; // causticBuf in mesh.frag
    static constexpr int ShadowBinding = 30;  // glassShadowMap in mesh.frag
    static constexpr int ShadowScale = 2;     // the traced shadows: one pixel in ShadowScale x ShadowScale
    static constexpr int ShadowSamples = 8;   // shadow rays per pixel and light (soft glass shadows)
    static constexpr int ViewBinding = 20;    // the view in the geometry passes (as shadow_material.vert's)
    static constexpr int MaxLights = 8;       // Renderer::MaxLights, MAX_LIGHTS in mesh.frag
    // How much wider than the glass's bounds (as the light sees them) a view is: light bent
    // outward still lands inside.
    static constexpr float Margin = 1.3f;

    // A light of the frame, at index `lightIndex` in mesh.frag's lights[].
    struct Light
    {
        int lightIndex = 0;
        bool point = false;
        QVector3D position;  // point lights
        QVector3D direction; // directional lights: where the light shines (unit)
        float size = 0.0f;   // Light::size: point = radius (units), directional = angular diameter (degrees)
    };

    // A range of triangles drawn in the geometry passes. `srb`: casterBindings() for the
    // built-in passes (receivers, back faces); for glass fronts, the material's SRB (mesh
    // bindings for casters + materialViewBinding()), with `pipeline` from createMaterialPipeline().
    struct Draw
    {
        QRhiBuffer *vertices = nullptr;
        QRhiBuffer *indices = nullptr;
        quint32 firstIndex = 0;
        quint32 indexCount = 0;
        QRhiShaderResourceBindings *srb = nullptr;
        bool mirrored = false;
        QRhiGraphicsPipeline *pipeline = nullptr; // glass fronts (cull back faces; mirrored: front)
        QRhiGraphicsPipeline *mirroredPipeline = nullptr;
    };

    CausticMaps();
    ~CausticMaps();

    void initialize(QRhi *rhi);
    void release();
    // The glass as triangles, for the trace pass (its BVH buffers; null: stand-ins). Set once.
    void setRayScene(const RayScene *rays) { m_rays = rays; }
    // The spectral tables, for the traced shadows' Beer-Lambert per wavelength. Set once.
    void setSpectralTables(const SpectralTables *tables) { m_spectral = tables; }
    // Traced glass shadows (ViewSettings::tracedShadows), before prepare(): pass 8 runs, the
    // photons skip the glass's absorption (viewOptions.x in caustic_trace.comp) and mesh.frag
    // reads the rays' answer (causticInfo.w). Off: the photons carry it, as before the rays.
    void setTraced(bool traced) { m_traced = traced; }

    // Bindings MapBinding, UniformBinding and ShadowBinding of every mesh SRB.
    QList<QRhiShaderResourceBinding> meshBindings() const;
    // A built-in caster's SRB in the geometry passes: entity uniforms (0) and the view (ViewBinding).
    QList<QRhiShaderResourceBinding> casterBindings(QRhiBuffer *entityUniforms) const;
    // The view, for the SRBs of material glass fronts (ViewBinding, dynamic offset per view).
    QRhiShaderResourceBinding materialViewBinding() const;
    // A pipeline for a material's caustic fragment shader (mesh.frag's declarations + the material
    // + caustic_material.glsl), front faces only (`mirrored`: back faces, for a flipped winding).
    std::unique_ptr<QRhiGraphicsPipeline> createMaterialPipeline(const QShader &fragment, QRhiShaderResourceBindings *layout,
                                                                 bool mirrored) const;

    // Picks the lights with caustics (the first MaxViews of `lights` that see the glass from
    // outside its bounds), fits their views to the glass's bounds (and the scene's, for how
    // far the receivers go) and writes the uniforms. No glass: no views.
    // `cameraClip`, `cameraEye`, `cameraForward`: the camera's (world -> clip, corrected), for
    // the positions pass.
    void prepare(QRhiResourceUpdateBatch *rub, const std::vector<Light> &lights, bool hasGlass, const QVector3D &glassMin,
                 const QVector3D &glassMax, const QVector3D &sceneMin, const QVector3D &sceneMax,
                 const QMatrix4x4 &cameraClip, const QVector3D &cameraEye, const QVector3D &cameraForward);
    // The screen's size (the positions and glass shadow maps; the traced one at 1 / ShadowScale).
    // Resized in place: the mesh binding sets that reference the glass shadow map stay valid.
    void resize(const QSize &pixelSize);
    int viewCount() const { return int(m_views.size()); }
    // Records the passes (nothing without views; the map is then cleared once, so it's valid).
    void render(QRhiCommandBuffer *cb, const std::vector<Draw> &receivers, const std::vector<Draw> &glassBacks,
                const std::vector<Draw> &glassFronts);
    int passCount() const { return m_views.empty() ? 0 : m_traced ? 9 : 7; } // traced: the rays, then upsampling

private:
    struct View
    {
        int lightIndex = 0;
        bool point = false;
        float size = 0.0f; // Light::size
        QVector3D eye, forward;
        QMatrix4x4 clip; // world -> clip space, corrected for the backend
        QMatrix4x4 toUv; // world -> atlas uv (divide by w)
        QRectF viewport; // in the atlases, QRhi convention
    };
    void createPipelines();
    void updateTraceBindings(); // the trace pass's binding set, again when the ray scene's buffers change
    QMatrix4x4 clipToRegion(const QRectF &viewport) const;

    QRhi *m_rhi = nullptr;
    bool m_cleared = false; // the map was cleared once (frames without views read it)
    std::vector<View> m_views;
    quint32 m_viewStride = 0;

    std::unique_ptr<QRhiBuffer> m_viewUbuf;   // per view, aligned (dynamic offsets)
    std::unique_ptr<QRhiBuffer> m_meshUbuf;   // causticBuf of mesh.frag
    std::unique_ptr<QRhiBuffer> m_layoutUbuf; // layout SRBs only
    std::unique_ptr<QRhiSampler> m_nearest;

    // Targets (all atlas-sized; one depth buffer for the geometry passes).
    std::unique_ptr<QRhiTexture> m_receiver, m_back, m_front0, m_front1, m_front2, m_front3, m_hit0, m_hit1, m_accum, m_map;
    std::unique_ptr<QRhiRenderBuffer> m_depth;
    std::unique_ptr<QRhiTextureRenderTarget> m_receiverRt, m_backRt, m_frontRt, m_accumRt, m_mapRt;
    std::unique_ptr<QRhiRenderPassDescriptor> m_receiverRp, m_backRp, m_frontRp, m_accumRp, m_mapRp;

    std::unique_ptr<QRhiShaderResourceBindings> m_casterLayout, m_traceSrb, m_beamSrb, m_resolveSrb;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 2> m_receiverPipes, m_backPipes; // [mirrored]
    std::unique_ptr<QRhiComputePipeline> m_tracePipe;
    std::unique_ptr<QRhiGraphicsPipeline> m_beamPipe, m_resolvePipe;
    const RayScene *m_rays = nullptr;
    const SpectralTables *m_spectral = nullptr;
    bool m_traced = true;
    // The traced glass shadows (screen size).
    QSize m_pixelSize;
    std::unique_ptr<QRhiTexture> m_positions, m_glassShadow;
    std::unique_ptr<QRhiRenderBuffer> m_positionsDepth;
    std::unique_ptr<QRhiTextureRenderTarget> m_positionsRt;
    std::unique_ptr<QRhiRenderPassDescriptor> m_positionsRp;
    std::unique_ptr<QRhiGraphicsPipeline> m_positionsPipe;
    std::unique_ptr<QRhiBuffer> m_shadowUbuf;
    std::unique_ptr<QRhiShaderResourceBindings> m_shadowSrb;
    std::unique_ptr<QRhiComputePipeline> m_shadowPipe;
    // The traced shadows at 1 / ShadowScale, and the pass that brings them to the screen's size.
    std::unique_ptr<QRhiTexture> m_glassShadowTraced;
    std::unique_ptr<QRhiShaderResourceBindings> m_upsampleSrb;
    std::unique_ptr<QRhiComputePipeline> m_upsamplePipe;
    quint64 m_shadowGeneration = ~quint64(0);
    void updateShadowBindings();
    // The traced shadows' size: the screen's over ShadowScale, rounded up.
    QSize shadowSize() const
    {
        return QSize((m_pixelSize.width() + ShadowScale - 1) / ShadowScale, (m_pixelSize.height() + ShadowScale - 1) / ShadowScale);
    }
    quint64 m_traceGeneration = 0;
    std::unique_ptr<QRhiBuffer> m_standIn; // a storage buffer for the trace pass without a ray scene
    QShader m_geometryVs;
};
