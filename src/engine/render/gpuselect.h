#pragma once

#include <QByteArray>
#include <QString>
#include <QtGui/qtguiglobal.h>
#include <vector>

#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#define LUNE_GPUSELECT_VULKAN 1
#include <QVulkanInstance>
#endif

// Which GPU Lune renders on, for a machine with several (a render farm: one Lune per GPU, the
// command line's --gpu N and --list-gpus; tools/render_farm.py). A GPU is named by its LUID,
// the identifier Windows gives each adapter, which DXGI, Vulkan (VkPhysicalDeviceIDProperties)
// and OpenImageDenoise all report: so the same card gets the QRhi device (Direct3D or Vulkan),
// the Vulkan device with ray queries (VkRayTracing) and the denoiser. Without a choice, each
// picks as before (the system's default adapter, the first discrete GPU with ray queries).
namespace GpuSelect
{
struct Gpu
{
    QString name;
    quint64 memory = 0; // dedicated video memory, bytes
    QByteArray luid;    // 8 bytes: LUID's LowPart then HighPart, as Vulkan's deviceLUID
};

// The hardware GPUs, in the order Vulkan lists them (else DXGI's list without its software
// adapters); empty where neither is there.
std::vector<Gpu> list();

// Renders this process's images on GPU `index` of list(). False (and `error`) if there's no such
// GPU. Call it before the first device is made.
bool choose(int index, QString *error);

// The chosen GPU's LUID, or empty: let each device pick as usual.
QByteArray chosenLuid();
// The same split as the Direct3D native handles want it (QRhiD3D11/12NativeHandles).
quint32 chosenLuidLow();
qint32 chosenLuidHigh();

#ifdef LUNE_GPUSELECT_VULKAN
// The physical device of `inst` whose LUID is `luid`, or VK_NULL_HANDLE (none, or the instance
// can't tell: Vulkan older than 1.1).
VkPhysicalDevice vulkanDevice(QVulkanInstance *inst, const QByteArray &luid);
#endif
} // namespace GpuSelect
