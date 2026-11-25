#pragma once

#include <QList>
#include <QMatrix4x4>
#include <QSize>
#include <QVector3D>
#include <array>
#include <memory>
#include <vector>

#include "particles.h"

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiGraphicsPipeline;
class QRhiRenderBuffer;
class QRhiRenderPassDescriptor;
class QRhiResourceUpdateBatch;
class QRhiSampler;
class QRhiShaderResourceBinding;
class QRhiShaderResourceBindings;
class QRhiTexture;
class QRhiTextureRenderTarget;

// Particles drawn as a liquid (the To Liquid node of a particle graph): screen-space fluid
// rendering. The particles become one smooth surface of drops with a material on it, in five
// steps (passes in render(), the composite in shade()):
//
//   1. depth      every particle a sphere of the drop's radius, drawn as a camera-facing quad
//                 whose fragment shader finds the sphere's surface (an impostor:
//                 liquid_sphere.vert + liquid_depth.frag): liquidDepth = the nearest sphere's
//                 view depth per pixel (0: no liquid), depth tested against the meshes
//                 (sceneDistance) and among the spheres (a depth buffer of its own)
//   2. thickness  the same spheres added up (liquid_thickness.frag): liquidThickness = how much
//                 liquid the view ray crosses per pixel (the sum of the chords), for absorption
//   3. smoothing  liquid_smooth.frag (Author), SmoothPasses fullscreen passes alternating
//                 horizontal and vertical, ping-pong between two maps: the bumpy surface of
//                 spheres melts into one (a bilateral, depth-aware filter)
//   4. (Renderer) the scene so far copied into sceneColor with mips: what the liquid refracts
//   5. shade      fullscreen inside the scene pass: the liquid's material, compiled by the
//                 Renderer as a variant of mesh.frag (mesh.frag's declarations, the material's
//                 code, liquid_material.glsl's main()), with the mesh bindings plus
//                 shadeBindings(): where there is liquid, its color replaces the scene's
//
// All the liquid emitters share one surface, drawn with the first one's settings (material,
// radius, smoothing). The textures have the screen's size (resize()).
class LiquidRenderer
{
public:
    static constexpr int SmoothPasses = 4;   // horizontal, vertical, horizontal, vertical
    // The composite's own bindings, after mesh.frag's (liquid_material.glsl).
    static constexpr int UniformBinding = 31;   // LiquidBuf
    static constexpr int DepthBinding = 32;     // liquidDepth (smoothed)
    static constexpr int ThicknessBinding = 33; // liquidThickness

    struct Camera
    {
        QMatrix4x4 view;       // world -> view (looking down -z)
        QMatrix4x4 projection; // view -> clip, OpenGL convention (OrbitCamera::projection())
        QVector3D eye;
        float nearPlane = 0.1f, farPlane = 100.0f;
    };

    void initialize(QRhi *rhi);
    void release();
    void resize(const QSize &pixelSize);
    // The meshes' view depth per pixel (the Renderer's distance pass); null: a stand-in, the
    // liquid is never hidden.
    void setSceneDistance(QRhiTexture *texture);

    // This frame's liquids (ParticleSystem::liquids()) and camera: uniforms. Nothing to draw
    // without liquids (active() false).
    void prepare(QRhiResourceUpdateBatch *rub, const std::vector<ParticleSystem::LiquidEmitter> &liquids,
                 const Camera &camera);
    bool active() const { return !m_liquids.empty(); }
    // The first liquid's settings (its material: the Renderer's composite).
    const ParticleGraph::Liquid &liquid() const { return m_liquids.front().liquid; }
    // Passes 1..3, outside any render pass (after the Renderer's scene distance pass).
    void render(QRhiCommandBuffer *cb);
    // The composite's bindings besides the mesh ones (UniformBinding, DepthBinding, ThicknessBinding).
    QList<QRhiShaderResourceBinding> shadeBindings() const;
    // Pass 5, inside the scene pass: `pipeline` and `srb` from the Renderer (the material variant).
    void shade(QRhiCommandBuffer *cb, QRhiGraphicsPipeline *pipeline, QRhiShaderResourceBindings *srb);
    int passCount() const { return active() ? 2 + SmoothPasses : 0; }

private:
    void rebuildBindings();

    QRhi *m_rhi = nullptr;
    QSize m_pixelSize;
    std::vector<ParticleSystem::LiquidEmitter> m_liquids;
    QRhiTexture *m_sceneDistance = nullptr; // not owned
    bool m_bindingsDirty = true;

    std::unique_ptr<QRhiBuffer> m_ubuf;       // LiquidBuf, shared by every pass
    std::unique_ptr<QRhiBuffer> m_smoothUbuf; // SmoothBuf, one entry per smoothing pass (dynamic offsets)
    quint32 m_smoothStride = 0;
    std::unique_ptr<QRhiSampler> m_nearest;
    std::unique_ptr<QRhiTexture> m_distanceStandIn;
    bool m_standInUploaded = false;

    std::unique_ptr<QRhiTexture> m_depth, m_thickness;
    std::array<std::unique_ptr<QRhiTexture>, 2> m_smooth;
    std::unique_ptr<QRhiRenderBuffer> m_depthBuffer;
    std::unique_ptr<QRhiTextureRenderTarget> m_depthRt, m_thicknessRt;
    std::array<std::unique_ptr<QRhiTextureRenderTarget>, 2> m_smoothRt;
    std::unique_ptr<QRhiRenderPassDescriptor> m_depthRp, m_floatRp, m_thicknessRp;

    std::unique_ptr<QRhiShaderResourceBindings> m_sphereSrb;
    std::array<std::unique_ptr<QRhiShaderResourceBindings>, 3> m_smoothSrb; // input: depth, smooth 0, smooth 1
    std::unique_ptr<QRhiGraphicsPipeline> m_depthPipe, m_thicknessPipe, m_smoothPipe;
};
