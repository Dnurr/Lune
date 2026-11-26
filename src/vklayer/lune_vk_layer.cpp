// VK_LAYER_LUNE_ray_tracing: a Vulkan layer that turns on ray queries in devices Lune doesn't
// create itself, namely the viewport's (docs/rendering.md, "Hardware ray tracing").
//
// QRhiWidget's QRhi creates its VkDevice inside Qt, enabling extensions it is told about but
// never their feature structs, and offers no way to import a device. A layer sits between Qt
// and the driver, so it can do what Qt doesn't, within the Vulkan spec: in vkCreateDevice, when
// the GPU supports them, it adds VK_KHR_acceleration_structure, VK_KHR_ray_query and
// VK_KHR_deferred_host_operations to the extensions and their features
// (accelerationStructure, rayQuery, bufferDeviceAddress) to the pNext chain. Everything else
// passes straight through. Lune enables it for its own process only (VkRayTracing::
// enableViewportLayer: VK_ADD_LAYER_PATH, VK_INSTANCE_LAYERS) and asks it which devices got ray
// queries (luneLayerIsRayTracingDevice).
//
// Only devices of instances with API 1.2 or newer on GPUs with 1.2 or newer are touched (the
// extensions' dependencies are core there).

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#define LUNE_LAYER_EXPORT extern "C" __declspec(dllexport)
#else
#define LUNE_LAYER_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace
{
const char *const kExtensions[] = { "VK_KHR_acceleration_structure", "VK_KHR_ray_query",
                                    "VK_KHR_deferred_host_operations" };

struct InstanceData
{
    VkInstance instance = VK_NULL_HANDLE;
    uint32_t apiVersion = VK_API_VERSION_1_0;
    PFN_vkGetInstanceProcAddr next = nullptr;
    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enumerateExtensions = nullptr;
    PFN_vkGetPhysicalDeviceProperties properties = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 features2 = nullptr;
};

struct DeviceData
{
    PFN_vkGetDeviceProcAddr next = nullptr;
    PFN_vkDestroyDevice destroyDevice = nullptr;
};

std::mutex g_lock;
std::unordered_map<void *, InstanceData> g_instances; // by dispatch key (physical devices share their instance's)
std::unordered_map<void *, DeviceData> g_devices;
std::unordered_set<VkDevice> g_rayTracingDevices;

template<typename T>
void *dispatchKey(T handle)
{
    return *reinterpret_cast<void **>(handle);
}

// ---------------------------------------------------------------------------------------------
// Instance
// ---------------------------------------------------------------------------------------------

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *allocator,
                                              VkInstance *instance)
{
    auto *link = reinterpret_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(info->pNext));
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = reinterpret_cast<VkLayerInstanceCreateInfo *>(const_cast<void *>(link->pNext));
    if (!link)
        return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr next = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext; // the next layer finds its own link
    auto create = reinterpret_cast<PFN_vkCreateInstance>(next(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult result = create(info, allocator, instance);
    if (result != VK_SUCCESS)
        return result;
    InstanceData d;
    d.instance = *instance;
    d.apiVersion = info->pApplicationInfo ? info->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    d.next = next;
    d.destroyInstance = reinterpret_cast<PFN_vkDestroyInstance>(next(*instance, "vkDestroyInstance"));
    d.enumerateExtensions = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
        next(*instance, "vkEnumerateDeviceExtensionProperties"));
    d.properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(next(*instance, "vkGetPhysicalDeviceProperties"));
    d.features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(next(*instance, "vkGetPhysicalDeviceFeatures2"));
    std::lock_guard<std::mutex> lock(g_lock);
    g_instances[dispatchKey(*instance)] = d;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks *allocator)
{
    PFN_vkDestroyInstance destroy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const auto it = g_instances.find(dispatchKey(instance));
        if (it == g_instances.end())
            return;
        destroy = it->second.destroyInstance;
        g_instances.erase(it);
    }
    if (destroy)
        destroy(instance, allocator);
}

// ---------------------------------------------------------------------------------------------
// Device
// ---------------------------------------------------------------------------------------------

bool hasExtension(const InstanceData &d, VkPhysicalDevice pd, const char *name)
{
    uint32_t n = 0;
    d.enumerateExtensions(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    d.enumerateExtensions(pd, nullptr, &n, exts.data());
    for (const VkExtensionProperties &e : exts)
        if (!std::strcmp(e.extensionName, name))
            return true;
    return false;
}

// Whether the GPU can (API 1.2+, the extensions, the features).
bool canTrace(const InstanceData &d, VkPhysicalDevice pd)
{
    if (d.apiVersion < VK_API_VERSION_1_2 || !d.features2 || !d.properties || !d.enumerateExtensions)
        return false;
    VkPhysicalDeviceProperties props;
    d.properties(pd, &props);
    if (props.apiVersion < VK_API_VERSION_1_2)
        return false;
    for (const char *e : kExtensions)
        if (!hasExtension(d, pd, e))
            return false;
    VkPhysicalDeviceRayQueryFeaturesKHR rq { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceVulkan12Features f12 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceFeatures2 f2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    f2.pNext = &f12;
    f12.pNext = &as;
    as.pNext = &rq;
    d.features2(pd, &f2);
    return as.accelerationStructure && rq.rayQuery && f12.bufferDeviceAddress;
}

template<typename T>
T *findInChain(const void *chain, VkStructureType type)
{
    for (auto *s = static_cast<const VkBaseInStructure *>(chain); s; s = s->pNext)
        if (s->sType == type)
            return reinterpret_cast<T *>(const_cast<VkBaseInStructure *>(s));
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *info,
                                            const VkAllocationCallbacks *allocator, VkDevice *device)
{
    auto *link = reinterpret_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(info->pNext));
    while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && link->function == VK_LAYER_LINK_INFO))
        link = reinterpret_cast<VkLayerDeviceCreateInfo *>(const_cast<void *>(link->pNext));
    if (!link)
        return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr nextInstance = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    const PFN_vkGetDeviceProcAddr nextDevice = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;

    InstanceData inst;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const auto it = g_instances.find(dispatchKey(physicalDevice));
        if (it != g_instances.end())
            inst = it->second;
    }
    auto create = reinterpret_cast<PFN_vkCreateDevice>(nextInstance(inst.instance, "vkCreateDevice"));
    if (!create)
        return VK_ERROR_INITIALIZATION_FAILED;

    // Already asked for (Lune's own ray tracing device): nothing to add.
    auto *asWanted = findInChain<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
        info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR);
    const bool alreadyTracing = asWanted && asWanted->accelerationStructure;
    const bool add = !alreadyTracing && inst.instance && canTrace(inst, physicalDevice);

    VkDeviceCreateInfo modified = *info;
    std::vector<const char *> extensions(info->ppEnabledExtensionNames,
                                         info->ppEnabledExtensionNames + info->enabledExtensionCount);
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR };
    VkPhysicalDeviceRayQueryFeaturesKHR rq { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceBufferDeviceAddressFeatures bda { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES };
    // bufferDeviceAddress: in the caller's Vulkan 1.2 (or buffer address) struct if it has one
    // (a second struct for the same feature is invalid), switched on for the call and restored.
    VkBool32 *bdaFlag = nullptr;
    VkBool32 bdaWas = VK_FALSE;
    if (add) {
        for (const char *e : kExtensions) {
            bool present = false;
            for (const char *x : extensions)
                present = present || !std::strcmp(x, e);
            if (!present)
                extensions.push_back(e);
        }
        modified.enabledExtensionCount = uint32_t(extensions.size());
        modified.ppEnabledExtensionNames = extensions.data();
        as.accelerationStructure = VK_TRUE;
        rq.rayQuery = VK_TRUE;
        as.pNext = &rq;
        rq.pNext = const_cast<void *>(info->pNext);
        if (auto *f12 = findInChain<VkPhysicalDeviceVulkan12Features>(info->pNext,
                                                                       VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES))
            bdaFlag = &f12->bufferDeviceAddress;
        else if (auto *b = findInChain<VkPhysicalDeviceBufferDeviceAddressFeatures>(
                     info->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES))
            bdaFlag = &b->bufferDeviceAddress;
        if (bdaFlag) {
            bdaWas = *bdaFlag;
            *bdaFlag = VK_TRUE;
            modified.pNext = &as;
        } else {
            bda.bufferDeviceAddress = VK_TRUE;
            bda.pNext = &as;
            modified.pNext = &bda;
        }
    }
    VkResult result = create(physicalDevice, add ? &modified : info, allocator, device);
    if (bdaFlag)
        *bdaFlag = bdaWas;
    const bool added = add && result == VK_SUCCESS;
    if (result != VK_SUCCESS && add) // the driver refused the additions: the device as asked
        result = create(physicalDevice, info, allocator, device);
    if (result != VK_SUCCESS)
        return result;

    DeviceData d;
    d.next = nextDevice;
    d.destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(nextDevice(*device, "vkDestroyDevice"));
    std::lock_guard<std::mutex> lock(g_lock);
    g_devices[dispatchKey(*device)] = d;
    if (added || alreadyTracing)
        g_rayTracingDevices.insert(*device);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks *allocator)
{
    PFN_vkDestroyDevice destroy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        g_rayTracingDevices.erase(device);
        const auto it = g_devices.find(dispatchKey(device));
        if (it == g_devices.end())
            return;
        destroy = it->second.destroyDevice;
        g_devices.erase(it);
    }
    if (destroy)
        destroy(device, allocator);
}

// ---------------------------------------------------------------------------------------------
// Lookups
// ---------------------------------------------------------------------------------------------

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name)
{
    if (!std::strcmp(name, "vkGetInstanceProcAddr"))
        return reinterpret_cast<PFN_vkVoidFunction>(&GetInstanceProcAddr);
    if (!std::strcmp(name, "vkCreateInstance"))
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateInstance);
    if (!std::strcmp(name, "vkDestroyInstance"))
        return reinterpret_cast<PFN_vkVoidFunction>(&DestroyInstance);
    if (!std::strcmp(name, "vkCreateDevice"))
        return reinterpret_cast<PFN_vkVoidFunction>(&CreateDevice);
    if (!std::strcmp(name, "vkGetDeviceProcAddr"))
        return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
    if (!std::strcmp(name, "vkDestroyDevice"))
        return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
    if (!instance)
        return nullptr;
    PFN_vkGetInstanceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const auto it = g_instances.find(dispatchKey(instance));
        if (it != g_instances.end())
            next = it->second.next;
    }
    return next ? next(instance, name) : nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name)
{
    if (!std::strcmp(name, "vkGetDeviceProcAddr"))
        return reinterpret_cast<PFN_vkVoidFunction>(&GetDeviceProcAddr);
    if (!std::strcmp(name, "vkDestroyDevice"))
        return reinterpret_cast<PFN_vkVoidFunction>(&DestroyDevice);
    if (!device)
        return nullptr;
    PFN_vkGetDeviceProcAddr next = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        const auto it = g_devices.find(dispatchKey(device));
        if (it != g_devices.end())
            next = it->second.next;
    }
    return next ? next(device, name) : nullptr;
}
} // namespace

// vk_layer.h declares it (without an export attribute): exported by name instead.
#if defined(_WIN32)
#pragma comment(linker, "/EXPORT:vkNegotiateLoaderLayerInterfaceVersion")
#endif
extern "C" VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *v)
{
    if (!v || v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion >= 2) {
        v->pfnGetInstanceProcAddr = &GetInstanceProcAddr;
        v->pfnGetDeviceProcAddr = &GetDeviceProcAddr;
        v->pfnGetPhysicalDeviceProcAddr = nullptr;
        v->loaderLayerInterfaceVersion = 2;
    }
    return VK_SUCCESS;
}

// For Lune (VkRayTracing::isRayTracingDevice): whether `device` was created with ray queries,
// by this layer or because it asked for them itself.
LUNE_LAYER_EXPORT VkBool32 luneLayerIsRayTracingDevice(VkDevice device)
{
    std::lock_guard<std::mutex> lock(g_lock);
    return g_rayTracingDevices.count(device) ? VK_TRUE : VK_FALSE;
}
