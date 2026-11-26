#include "denoiser.h"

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
    // The fastest device OIDN finds (a GPU where it has a module for it).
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
    // Device buffers (GPU memory for a GPU device): written, filtered, read back.
    OIDNBuffer colorBuf = a.newBuffer(a.device, bytes);
    OIDNBuffer outBuf = a.newBuffer(a.device, bytes);
    OIDNBuffer albedoBuf = albedo ? a.newBuffer(a.device, bytes) : nullptr;
    OIDNBuffer normalBuf = normal ? a.newBuffer(a.device, bytes) : nullptr;
    OIDNFilter filter = nullptr;
    bool ok = colorBuf && outBuf && (!albedo || albedoBuf) && (!normal || normalBuf);
    if (ok) {
        a.writeBuffer(colorBuf, 0, bytes, color);
        if (albedoBuf)
            a.writeBuffer(albedoBuf, 0, bytes, albedo);
        if (normalBuf)
            a.writeBuffer(normalBuf, 0, bytes, normal);
        filter = a.newFilter(a.device, "RT");
        ok = filter != nullptr;
    }
    if (ok) {
        const size_t row = size_t(width) * pixel;
        // RGB of RGBA pixels: FLOAT3 with a 16-byte stride.
        a.setFilterImage(filter, "color", colorBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
        if (albedoBuf)
            a.setFilterImage(filter, "albedo", albedoBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
        if (normalBuf && albedoBuf) // OIDN takes a normal only with an albedo
            a.setFilterImage(filter, "normal", normalBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
        a.setFilterImage(filter, "output", outBuf, OIDN_FORMAT_FLOAT3, size_t(width), size_t(height), 0, pixel, row);
        a.setFilterBool(filter, "hdr", true);
        a.setFilterInt(filter, "quality", OIDN_QUALITY_HIGH);
        a.commitFilter(filter);
        a.executeFilter(filter);
        // The output's alpha isn't written: keep the input's (the readback overwrites RGB only).
        std::vector<float> out(size_t(width) * size_t(height) * 4);
        a.readBuffer(outBuf, 0, bytes, out.data());
        for (size_t i = 0, n = size_t(width) * size_t(height); i < n; ++i) {
            color[4 * i + 0] = out[4 * i + 0];
            color[4 * i + 1] = out[4 * i + 1];
            color[4 * i + 2] = out[4 * i + 2];
        }
    }
    const char *message = nullptr;
    const bool failed = !ok || a.getDeviceError(a.device, &message) != OIDN_ERROR_NONE;
    if (filter)
        a.releaseFilter(filter);
    for (OIDNBuffer b : { colorBuf, outBuf, albedoBuf, normalBuf })
        if (b)
            a.releaseBuffer(b);
    if (failed)
        return fail(QStringLiteral("Denoising failed: %1").arg(QString::fromUtf8(message ? message : "out of memory?")));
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
