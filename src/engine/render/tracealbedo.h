#pragma once

#include <QMatrix4x4>
#include <QSize>
#include <QString>
#include <QVector3D>
#include <memory>

class QRhi;
class QRhiBuffer;
class QRhiCommandBuffer;
class QRhiComputePipeline;
class QRhiResourceUpdateBatch;
class QRhiShaderResourceBindings;
class QRhiTexture;
class RayScene;

// A check of the whole-scene ray scene (and the frame the traced render starts from):
// trace_albedo.comp shoots one ray per pixel from the camera against every instance and writes
// the nearest hit's base color, lit plainly from the eye. With LUNE_TRACE_ALBEDO=<file> (.png, or
// .pfm for linear values) the Renderer runs it once, on the first frame that has a scene, and the
// image is written there.
class TraceAlbedo
{
public:
    // The file LUNE_TRACE_ALBEDO names (empty: not asked for).
    static QString requestedFile();

    void initialize(QRhi *rhi, const RayScene *rays);
    void release();
    // Uniforms for this frame's camera (`viewProj`: OpenGL convention, no clip correction).
    void prepare(QRhiResourceUpdateBatch *rub, const QMatrix4x4 &viewProj, const QVector3D &eye, const QSize &size);
    // The pass (a compute pass, outside any render pass) and the readback into `file`.
    void render(QRhiCommandBuffer *cb, const QString &file);

private:
    void rebuildBindings();

    QRhi *m_rhi = nullptr;
    const RayScene *m_rays = nullptr;
    QSize m_size;
    quint64 m_generation = ~quint64(0);
    std::unique_ptr<QRhiBuffer> m_ubuf;
    std::unique_ptr<QRhiTexture> m_image;
    std::unique_ptr<QRhiShaderResourceBindings> m_srb;
    std::unique_ptr<QRhiComputePipeline> m_pipe;
};
