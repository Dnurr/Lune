#pragma once

#include <QImage>
#include <QSize>
#include <QString>
#include <QStringList>
#include <memory>
#include <rhi/qrhi.h>
#include <vector>

#include "camera.h"
#include "renderer.h"

class QWindow;
class Scene;

// Offline image rendering (the editor's Render menu): the scene drawn by its own Renderer,
// on a QRhi created for the job and destroyed after it, so the result never depends on the
// viewport's size, overlays or panels, and the viewport's GPU state is left alone.
//
// Each image is a separate offscreen frame (uniform buffers are rewritten per frame, which
// one frame with several passes couldn't do on every backend). Frames are repeated until
// the material textures have loaded, then read back: 8-bit, after exposure and tonemapping,
// like the viewport shows them.

// One of the images an image render can produce: `id` names its file (scene_frame0001_<id>.png).
struct ImagePass
{
    QString id;
    QString title;
    ViewSettings view;
};

// Every pass Render Passes can write, in order. The first is the final image (Render Image).
const std::vector<ImagePass> &imagePasses();
const ImagePass *imagePass(const QString &id);

struct ImageRenderRequest
{
    QSize size;              // pixels
    float exposure = 0.0f;   // EV
    int tonemapper = 0;      // DisplaySettings
    bool skybox = true;      // applied to every view
    bool post = true;        // applied to every view (only Rendered ones have effects)
    bool tracedShadows = true; // ViewSettings::tracedShadows, for every view
    float seconds = 0.0f;    // scene time (Renderer::setTime)
    std::vector<ViewSettings> views; // one image each
};

// Renders `request.views` of `scene` seen by `camera` (its lens shift ignored: the image is
// centered). `backend`: usually the viewport's (QRhi::backend()). `window`: where a Vulkan
// instance can be found (the viewport's window); may be null. Blocks until done. Returns one
// image per view, or none and `error` set.
// `warnings`: ImageRenderSession::warnings(), may be null.
std::vector<QImage> renderImages(QRhi::Implementation backend, QWindow *window, const Scene &scene, OrbitCamera camera,
                                 const ImageRenderRequest &request, QString *error, QStringList *warnings = nullptr);

// The device, target and Renderer of an image render, kept for many images of one size: a
// video renders every frame on the same session, so textures, environment maps and pipelines
// are made once. renderImages() is one session with a few images.
class ImageRenderSession
{
public:
    ImageRenderSession();
    ~ImageRenderSession();

    // Before begin(): the image will be traced (Shading::Traced), so a Vulkan device with ray
    // queries is made if the GPU has them (VkRayTracing), whatever `backend` says, and the
    // PathTracer traces on the RT cores. Without them (or with LUNE_SOFTWARE_RAYS=1), `backend`
    // as usual and the compute BVH.
    void preferHardwareRayTracing(bool on) { m_preferRayTracing = on; }
    // After begin(): whether the device is such a Vulkan ray tracing device.
    bool hardwareRayTracing() const;
    // After begin(): traced images start at sample `offset` (PathTracer::setSampleOffset).
    void setSampleOffset(int offset);

    // Creates the device and an image target of `size`. False (and `error`) if it can't.
    // `linear`: a float target holding the scene's linear radiance (no exposure, tonemapping or
    // sRGB): render() then returns Format_RGBA32FPx4 images.
    bool begin(QRhi::Implementation backend, QWindow *window, const QSize &size, float exposure, int tonemapper,
               QString *error, bool linear = false);
    // One image of `scene` from `camera` (lens shift ignored) at scene time `seconds`; a null
    // image (and `error`) on failure. Waits for textures still loading (up to 30 seconds).
    QImage render(const Scene &scene, OrbitCamera camera, const ViewSettings &view, float seconds, QString *error);
    // What went wrong without stopping the renders so far, each once (a traced image that couldn't
    // be denoised: OIDN missing or failing, the image left noisy), for the user to see.
    QStringList warnings() const;
    // Where the last render()'s time went, in milliseconds (-1: that phase didn't run): until the
    // first traced sample (the particles, the liquid's mesh, the BVHs, the pipelines), the
    // samples, and the denoise (reading the accumulation and guides back, OIDN, the upload).
    struct Timings
    {
        double untilFirstSample = -1.0;
        double sampling = -1.0;
        double samplingGpu = -1.0; // the GPU's own time in those frames, where the backend says
        int samples = 0;
        double denoiseReadback = -1.0;
        double denoiseFilter = -1.0; // OIDN, its device made the first time
        double denoiseUpload = -1.0;
        QString denoiseDevice;
        double total = -1.0;
    };
    Timings timings() const;
    // The average time of `frames` frames of the last render()'s view (CPU and GPU, each frame
    // waited for, nothing read back), in milliseconds; < 0 on failure. `gpuMs`: the GPU's own
    // time per frame (timestamps), < 0 where the backend doesn't report it.
    double frameMilliseconds(const Scene &scene, OrbitCamera camera, int frames, double *gpuMs = nullptr);
    // The simulations as the last render() left them (SimExport): each fluid volume's fields
    // read back from the GPU (velocity empty when the frame came from the fluid cache), and the
    // traced render's liquid mesh (null outside the traced shading, or without liquid).
    struct FluidFields
    {
        EntityId volume = InvalidEntity;
        QMatrix4x4 model; // the unit box [-0.5, 0.5]^3 -> world
        int nx = 0, ny = 0, nz = 0;
        float voxelSize = 0.0f;
        std::vector<float> density;  // nx * ny * nz * 2: smoke, temperature (x fastest, then y, z)
        std::vector<float> velocity; // nx * ny * nz * 3, voxels / s along the box's axes, or empty
    };
    bool readFluidFields(std::vector<FluidFields> &out, QString *error);
    MeshPtr liquidMesh() const;
    // Something is still catching up (particles, fluids, the liquid's mesh, textures).
    bool needsAnotherFrame() const;
    // Releases everything (also done by the destructor).
    void end();

private:
    struct Impl;
    std::unique_ptr<Impl> d;
    bool m_preferRayTracing = false;
};
