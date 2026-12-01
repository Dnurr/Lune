#pragma once

#include <QString>
#include <QtGui/qtguiglobal.h>

// Hardware ray tracing on Vulkan: the device side (docs/rendering.md, "Hardware ray tracing").
//
// QRhi (Qt 6.8) has no ray tracing, and the devices it creates enable extensions but never
// their feature structs (VkPhysicalDeviceAccelerationStructureFeaturesKHR,
// VkPhysicalDeviceRayQueryFeaturesKHR), so acceleration structures can't be used on them. The
// way in: create the VkDevice here, with the extensions and features, and import it into the
// QRhi (QRhi::create with QRhiVulkanNativeHandles).
//
// Image renders of the traced shading use such a device when the GPU has ray queries
// (ImageRenderSession::preferHardwareRayTracing), whatever the viewport's backend: the
// PathTracer then traces on the RT cores (RtPathTracer). The viewport's QRhiWidget can't import
// a device, so it keeps the compute BVH.

#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#define LUNE_VULKAN_RT 1
#include <vulkan/vulkan.h>

class QVulkanInstance;

namespace VkRayTracing
{
// LUNE_SOFTWARE_RAYS=1 (or Lune --render ... --software-rays): never use hardware ray tracing,
// for comparisons with the compute BVH.
bool disabled();

struct Device
{
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    quint32 queueFamily = 0; // graphics + compute, queue 0
};

// Picks a GPU with VK_KHR_acceleration_structure + VK_KHR_ray_query (a discrete one first) and
// creates a device on it with: what QRhi wants on an imported device
// (QRhiVulkanInitParams::preferredExtensionsForImportedDevice()), the ray tracing extensions,
// every supported core 1.0..1.3 feature (as QRhi enables on its own devices, robustness
// excepted: bufferDeviceAddress among them) and the acceleration structure and ray query
// features. `inst`: created with API version 1.2 or newer. False (and `error`) if it can't.
// `log`: what it found, a line per GPU.
bool createDevice(QVulkanInstance *inst, Device *out, QString *error, QString *log = nullptr);

// Destroys a device from createDevice() (after the QRhi that imported it).
void destroyDevice(QVulkanInstance *inst, Device *device);

// Whether ray queries can be used on `dev`: it came from createDevice() (and is still alive), or
// VK_LAYER_LUNE_ray_tracing turned them on when Qt created it (the viewport's).
bool isRayTracingDevice(VkDevice dev);

// Lets the Vulkan devices Qt creates (the viewport's QRhiWidget) have ray queries: enables
// VK_LAYER_LUNE_ray_tracing (src/vklayer, next to the executable) for this process through the
// loader's VK_ADD_LAYER_PATH and VK_INSTANCE_LAYERS. Before any Vulkan instance is created
// (main, after the QApplication). Nothing when disabled() or the layer isn't there.
void enableViewportLayer();
} // namespace VkRayTracing
#endif
