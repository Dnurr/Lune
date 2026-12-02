#include "denoiser.h"
#include "gpuselect.h"

#include <QCoreApplication>
#include <QLibrary>
#include <QMutex>

#include <type_traits>
#include <vector>

#if __has_include(<OpenImageDenoise/oidn.h>)
#define LUNE_HAS_OIDN 1
#include <OpenImageDenoise/oidn.h>
#endif

#ifdef LUNE_HAS_OIDN
namespace
{
// The C API, resolved from OpenImageDenoise.dll (nothing links against it).
struct Api
{
    decltype(&oidnNewDevice) newDevice = nullptr;
    decltype(&oidnCommitDevice) commitDevice = nullptr;
    decltype(&oidnGetDeviceError) getDeviceError = nullptr;
    decltype(&oidnGetDeviceInt) getDeviceInt = nullptr;
    decltype(&oidnNewBuffer) newBuffer = nullptr;
    decltype(&oidnWriteBuffer) writeBuffer = nullptr;
    decltype(&oidnReadBuffer) readBuffer = nullptr;
    decltype(&oidnReleaseBuffer) releaseBuffer = nullptr;
    decltype(&oidnNewFilter) newFilter = nullptr;
    decltype(&oidnSetFilterImage) setFilterImage = nullptr;
    decltype(&oidnSetFilterBool) setFilterBool = nullptr;
    decltype(&oidnSetFilterInt) setFilterInt = nullptr;
    decltype(&oidnCommitFilter) commitFilter = nullptr;
    decltype(&oidnExecuteFilter) executeFilter = nullptr;
    decltype(&oidnReleaseFilter) releaseFilter = nullptr;

    QLibrary library;
    OIDNDevice device = nullptr;
    QString deviceName;
    QString error; // why it isn't available
    bool tried = false;

    // The last denoise's filter and device buffers, kept for the next one of the same size and
    // guides (a video's frames, the viewport's progressive steps): committing the filter (its
    // weights, its kernels) and allocating the buffers cost more than filtering a 1080p image.
    struct Kept
    {
        int width = 0, height = 0;
        bool albedo = false, normal = false;
        OIDNBuffer color = nullptr, output = nullptr, albedoBuf = nullptr, normalBuf = nullptr;
        OIDNFilter filter = nullptr;
    } kept;

    void releaseKept()
    {
        if (kept.filter)
            releaseFilter(kept.filter);
        for (OIDNBuffer b : { kept.color, kept.output, kept.albedoBuf, kept.normalBuf })
            if (b)
                releaseBuffer(b);
        kept = {};
    }
};

QMutex g_mutex;

Api &api()
{
    static Api a;
    return a;
}

// Loads the library and makes the device, once.
bool load(Api &a)
{
    if (a.tried)
        return a.device != nullptr;
    a.tried = true;
    a.library.setFileName(QCoreApplication::applicationDirPath() + QStringLiteral("/OpenImageDenoise"));
    if (!a.library.load()) {
        a.error = QStringLiteral("Open Image Denoise isn't installed next to Lune (%1).").arg(a.library.errorString());
        return false;
    }
    bool ok = true;
    auto get = [&](auto &fn, const char *name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(a.library.resolve(name));
        ok = ok && fn;
    };
    get(a.newDevice, "oidnNewDevice");
    get(a.commitDevice, "oidnCommitDevice");
    get(a.getDeviceError, "oidnGetDeviceError");
    get(a.getDeviceInt, "oidnGetDeviceInt");
    get(a.newBuffer, "oidnNewBuffer");
    get(a.writeBuffer, "oidnWriteBuffer");
    get(a.readBuffer, "oidnReadBuffer");
    get(a.releaseBuffer, "oidnReleaseBuffer");
    get(a.newFilter, "oidnNewFilter");
    get(a.setFilterImage, "oidnSetFilterImage");
    get(a.setFilterBool, "oidnSetFilterBool");
    get(a.setFilterInt, "oidnSetFilterInt");
    get(a.commitFilter, "oidnCommitFilter");
    get(a.executeFilter, "oidnExecuteFilter");
    get(a.releaseFilter, "oidnReleaseFilter");
    if (!ok) {
        a.error = QStringLiteral("OpenImageDenoise.dll lacks functions Lune needs (an older version?).");
        return false;
    }
    // On the GPU chosen with --gpu (GpuSelect) where OIDN can run there; else the fastest device
    // OIDN finds (a GPU where it has a module for it).
    const QByteArray luid = GpuSelect::chosenLuid();
    if (!luid.isEmpty()) {
        if (auto byLuid = reinterpret_cast<decltype(&oidnNewDeviceByLUID)>(a.library.resolve("oidnNewDeviceByLUID")))
            a.device = byLuid(luid.constData());
    }
    if (!a.device)
        a.device = a.newDevice(OIDN_DEVICE_TYPE_DEFAULT);
    const char *message = nullptr;
    if (a.device)
        a.commitDevice(a.device);
    if (!a.device || a.getDeviceError(a.device, &message) != OIDN_ERROR_NONE) {
        a.error = QStringLiteral("Open Image Denoise has no device: %1").arg(QString::fromUtf8(message ? message : "?"));
        a.device = nullptr;
        return false;
    }
    switch (a.getDeviceInt(a.device, "type")) {
    case OIDN_DEVICE_TYPE_CPU:
        a.deviceName = QStringLiteral("CPU");
        break;
    case OIDN_DEVICE_TYPE_CUDA:
        a.deviceName = QStringLiteral("CUDA");
        break;
    case OIDN_DEVICE_TYPE_HIP:
        a.deviceName = QStringLiteral("HIP");
        break;
    case OIDN_DEVICE_TYPE_SYCL:
        a.deviceName = QStringLiteral("SYCL");
        break;
    default:
        a.deviceName = QStringLiteral("GPU");
        break;
    }
    return true;
}
} // namespace
#endif

namespace Denoiser
{
bool available()
{
#ifdef LUNE_HAS_OIDN
    QMutexLocker lock(&g_mutex);
    return load(api());
#else
    return false;
#endif
}

bool denoise(float *color, const float *albedo, const float *normal, int width, int height, QString *error,
             QString *device)
{
    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        return false;
    };
#ifdef LUNE_HAS_OIDN
    QMutexLocker lock(&g_mutex);
    Api &a = api();
    if (!load(a))
        return fail(a.error);
    if (!color || width <= 0 || height <= 0)
        return fail(QStringLiteral("Nothing to denoise."));
    const size_t pixel = 4 * sizeof(float);
    const size_t bytes = size_t(width) * size_t(height) * pixel;
    // The filter and its device buffers (GPU memory for a GPU device): the last denoise's when
    // the size and the guides are the same, else made (and committed) again.
    Api::Kept &k = a.kept;
    const bool useAlbedo = albedo != nullptr, useNormal = normal != nullptr && albedo != nullptr; // OIDN takes a normal only with an albedo
    bool ok = true;
    if (!k.filter || k.width != width || k.height != height || k.albedo != useAlbedo || k.normal != useNormal) {
        a.releaseKept();
        k.width = width;
        k.height = height;
        k.albedo = useAlbedo;
        k.normal = useNormal;
        k.color = a.newBuffer(a.device, bytes);
        k.output = a.newBuffer(a.device, bytes);
        k.albedoBuf = useAlbedo ? a.newBuffer(a.device, bytes) : nullptr;
        k.normalBuf = useNormal ? a.newBuffer(a.device, bytes) : nullptr;
        ok = k.color && k.output && (!useAlbedo || k.albedoBuf) && (!useNormal || k.normalBuf);
        if (ok) {
            k.filter = a.newFilter(a.device, "RT");
            ok = k.filter != nullptr;
        }
        if (ok) {
            const size_t row = size_t(width) * pixel;
            // RGB of RGBA pixels: FLOAT3 with a 16-byte stride.
            a.setFilterImage(k.filter, "color", k.color, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
            if (useAlbedo)
                a.setFilterImage(k.filter, "albedo", k.albedoBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
            if (useNormal)
                a.setFilterImage(k.filter, "normal", k.normalBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
            a.setFilterImage(k.filter, "output", k.output, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
            a.setFilterBool(k.filter, "hdr", true);
            a.setFilterInt(k.filter, "quality", OIDN_QUALITY_HIGH);
            a.commitFilter(k.filter);
        }
    }
    if (ok) {
        a.writeBuffer(k.color, 0, bytes, color);
        if (useAlbedo)
            a.writeBuffer(k.albedoBuf, 0, bytes, albedo);
        if (useNormal)
            a.writeBuffer(k.normalBuf, 0, bytes, normal);
        a.executeFilter(k.filter);
        // The output's alpha isn't written: keep the input's (the readback overwrites RGB only).
        std::vector<float> out(size_t(width) * size_t(height) * 4);
        a.readBuffer(k.output, 0, bytes, out.data());
        for (size_t i = 0, n = size_t(width) * size_t(height); i < n; ++i) {
            color[4 * i + 0] = out[4 * i + 0];
            color[4 * i + 1] = out[4 * i + 1];
            color[4 * i + 2] = out[4 * i + 2];
        }
    }
    const char *message = nullptr;
    const bool failed = !ok || a.getDeviceError(a.device, &message) != OIDN_ERROR_NONE;
    if (failed) {
        a.releaseKept(); // made again next time
        return fail(QStringLiteral("Denoising failed: %1").arg(QString::fromUtf8(message ? message : "out of memory?")));
    }
    if (device)
        *device = a.deviceName;
    return true;
#else
    Q_UNUSED(color);
    Q_UNUSED(albedo);
    Q_UNUSED(normal);
    Q_UNUSED(width);
    Q_UNUSED(height);
    Q_UNUSED(device);
    return fail(QStringLiteral("Lune was built without Open Image Denoise."));
#endif
}
} // namespace Denoiser
