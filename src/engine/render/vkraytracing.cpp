#include "vkraytracing.h"
#include "gpuselect.h"

#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <rhi/qrhi.h>
#include <rhi/qrhi_platform.h>

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QLibrary>
#include <QMutex>
#include <QSet>

#include <cstring>
#include <vector>

namespace
{
const char *const kExtensions[] = {
    "VK_KHR_acceleration_structure",
    "VK_KHR_ray_query",
    "VK_KHR_deferred_host_operations",
};

// The devices createDevice() made and destroyDevice() hasn't destroyed yet.
QMutex g_devicesMutex;
QSet<VkDevice> g_devices;

bool hasExtension(QVulkanFunctions *f, VkPhysicalDevice pd, const char *name)
{
    uint32_t n = 0;
    f->vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    f->vkEnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    for (const VkExtensionProperties &e : exts)
        if (!std::strcmp(e.extensionName, name))
            return true;
    return false;
}
} // namespace

namespace VkRayTracing
{
bool disabled()
{
    return qEnvironmentVariableIntValue("LUNE_SOFTWARE_RAYS") == 1;
}

bool isRayTracingDevice(VkDevice dev)
{
    if (!dev)
        return false;
    {
        QMutexLocker lock(&g_devicesMutex);
        if (g_devices.contains(dev))
            return true;
    }
    // A device Qt created, given ray queries by the layer (the loader loaded it from here).
    using IsRayTracingDevice = VkBool32 (*)(VkDevice);
    static const auto layerQuery = reinterpret_cast<IsRayTracingDevice>(
        QLibrary::resolve(QCoreApplication::applicationDirPath() + QStringLiteral("/lune_vk_layer"),
                          "luneLayerIsRayTracingDevice"));
    return layerQuery && layerQuery(dev);
}

void enableViewportLayer()
{
    if (disabled())
        return;
    const QString dir = QCoreApplication::applicationDirPath();
    if (!QFileInfo::exists(dir + QStringLiteral("/VK_LAYER_LUNE_ray_tracing.json")))
        return;
    auto prepend = [](const char *name, const QByteArray &value) {
        const QByteArray current = qgetenv(name);
        qputenv(name, current.isEmpty() ? value : value + ';' + current);
    };
    prepend("VK_ADD_LAYER_PATH", QDir::toNativeSeparators(dir).toLocal8Bit());
    // First: the layer nearest the application, so the layers below it (validation) see the
    // device as it really is created, ray tracing extensions included.
    prepend("VK_INSTANCE_LAYERS", "VK_LAYER_LUNE_ray_tracing");
}

bool createDevice(QVulkanInstance *inst, Device *out, QString *error, QString *log)
{
    auto fail = [&](const QString &message) {
        if (error)
            *error = message;
        return false;
    };
    *out = {};
    if (!inst || !inst->isValid())
        return fail(QStringLiteral("No Vulkan instance."));
    QVulkanFunctions *f = inst->functions();
    auto getFeatures2 = PFN_vkGetPhysicalDeviceFeatures2(inst->getInstanceProcAddr("vkGetPhysicalDeviceFeatures2"));
    if (!getFeatures2)
        return fail(QStringLiteral("The Vulkan instance is older than 1.1."));

    uint32_t count = 0;
    f->vkEnumeratePhysicalDevices(inst->vkInstance(), &count, nullptr);
    std::vector<VkPhysicalDevice> pds(count);
    f->vkEnumeratePhysicalDevices(inst->vkInstance(), &count, pds.data());
    // The GPU chosen with --gpu (GpuSelect), if it has ray queries; else the first discrete one.
    const VkPhysicalDevice chosen = GpuSelect::vulkanDevice(inst, GpuSelect::chosenLuid());
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceProperties p;
        f->vkGetPhysicalDeviceProperties(pd, &p);
        bool rt = p.apiVersion >= VK_API_VERSION_1_2;
        for (const char *e : kExtensions)
            rt = rt && hasExtension(f, pd, e);
        if (log)
            *log += QStringLiteral("GPU: %1 (Vulkan %2.%3), ray queries: %4\n")
                        .arg(QString::fromUtf8(p.deviceName))
                        .arg(VK_API_VERSION_MAJOR(p.apiVersion))
                        .arg(VK_API_VERSION_MINOR(p.apiVersion))
                        .arg(rt ? QStringLiteral("yes") : QStringLiteral("no"));
        if (rt && (chosen ? pd == chosen : (!out->physDev || p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)))
            out->physDev = pd;
    }
    if (!out->physDev)
        return fail(QStringLiteral("No GPU with Vulkan ray queries."));

    // One queue with graphics and compute: QRhi uses one queue for both.
    uint32_t qn = 0;
    f->vkGetPhysicalDeviceQueueFamilyProperties(out->physDev, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qprops(qn);
    f->vkGetPhysicalDeviceQueueFamilyProperties(out->physDev, &qn, qprops.data());
    constexpr VkQueueFlags kNeeded = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
    bool found = false;
    for (uint32_t i = 0; i < qn && !found; ++i) {
        if ((qprops[i].queueFlags & kNeeded) == kNeeded) {
            out->queueFamily = i;
            found = true;
        }
    }
    if (!found)
        return fail(QStringLiteral("No queue with graphics and compute."));

    VkPhysicalDeviceRayQueryFeaturesKHR rq { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceVulkan13Features f13 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan11Features f11 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceFeatures2 f2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceProperties props;
    f->vkGetPhysicalDeviceProperties(out->physDev, &props);
    const bool has13 = props.apiVersion >= VK_API_VERSION_1_3;
    f2.pNext = &f11;
    f11.pNext = &f12;
    f12.pNext = has13 ? static_cast<void *>(&f13) : static_cast<void *>(&as);
    f13.pNext = &as;
    as.pNext = &rq;
    getFeatures2(out->physDev, &f2);
    if (!as.accelerationStructure || !rq.rayQuery || !f12.bufferDeviceAddress)
        return fail(QStringLiteral("The GPU lacks the acceleration structure, ray query or buffer address feature."));
    // As QRhi: no robustness (it costs performance). Nor what needs extra care.
    f2.features.robustBufferAccess = VK_FALSE;
    f13.robustImageAccess = VK_FALSE;
    as.accelerationStructureCaptureReplay = VK_FALSE;
    as.accelerationStructureHostCommands = VK_FALSE;
    f12.bufferDeviceAddressCaptureReplay = VK_FALSE;

    QByteArrayList wanted = QRhiVulkanInitParams::preferredExtensionsForImportedDevice();
    for (const char *e : kExtensions)
        wanted.append(QByteArray(e));
    std::vector<const char *> exts;
    for (const QByteArray &e : std::as_const(wanted))
        if (hasExtension(f, out->physDev, e.constData()))
            exts.push_back(e.constData());

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qi { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = out->queueFamily;
    qi.queueCount = 1;
    qi.pQueuePriorities = &priority;
    VkDeviceCreateInfo di { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    di.pNext = &f2;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = uint32_t(exts.size());
    di.ppEnabledExtensionNames = exts.data();
    const VkResult err = f->vkCreateDevice(out->physDev, &di, nullptr, &out->dev);
    if (err != VK_SUCCESS) {
        out->dev = VK_NULL_HANDLE;
        return fail(QStringLiteral("vkCreateDevice failed (%1).").arg(int(err)));
    }
    if (log)
        *log += QStringLiteral("Created a ray tracing device (%1 extensions).\n").arg(exts.size());
    QMutexLocker lock(&g_devicesMutex);
    g_devices.insert(out->dev);
    return true;
}

void destroyDevice(QVulkanInstance *inst, Device *device)
{
    if (!inst || !device || !device->dev)
        return;
    {
        QMutexLocker lock(&g_devicesMutex);
        g_devices.remove(device->dev);
    }
    inst->deviceFunctions(device->dev)->vkDestroyDevice(device->dev, nullptr);
    inst->resetDeviceFunctions(device->dev);
    *device = {};
}
} // namespace VkRayTracing
#endif
