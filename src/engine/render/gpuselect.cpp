#include "gpuselect.h"

#include <cstring>

#ifdef LUNE_GPUSELECT_VULKAN
#include <QVulkanFunctions>
#endif

#ifdef Q_OS_WIN
#include <dxgi.h>
#include <wrl/client.h>
#endif

namespace
{
QByteArray g_luid; // choose()'s
} // namespace

namespace GpuSelect
{
#ifdef LUNE_GPUSELECT_VULKAN
// The physical GPUs as Vulkan sees them (discrete and integrated, with a LUID). Preferred to
// DXGI's list, which can show a card twice: a virtual display driver (an IddCx monitor) adds
// the GPU again under a LUID of its own.
std::vector<Gpu> vulkanList()
{
    std::vector<Gpu> gpus;
    static QVulkanInstance inst;
    if (!inst.isValid()) {
        inst.setApiVersion(QVersionNumber(1, 1));
        if (!inst.create())
            return gpus;
    }
    auto getProperties2 = PFN_vkGetPhysicalDeviceProperties2(inst.getInstanceProcAddr("vkGetPhysicalDeviceProperties2"));
    if (!getProperties2)
        return gpus;
    QVulkanFunctions *f = inst.functions();
    uint32_t count = 0;
    f->vkEnumeratePhysicalDevices(inst.vkInstance(), &count, nullptr);
    std::vector<VkPhysicalDevice> pds(count);
    f->vkEnumeratePhysicalDevices(inst.vkInstance(), &count, pds.data());
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceIDProperties id { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &id;
        getProperties2(pd, &p2);
        const VkPhysicalDeviceType type = p2.properties.deviceType;
        if (!id.deviceLUIDValid
            || (type != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU && type != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU))
            continue;
        Gpu gpu;
        gpu.name = QString::fromUtf8(p2.properties.deviceName);
        gpu.luid = QByteArray(reinterpret_cast<const char *>(id.deviceLUID), VK_LUID_SIZE);
        VkPhysicalDeviceMemoryProperties memory;
        f->vkGetPhysicalDeviceMemoryProperties(pd, &memory);
        for (uint32_t h = 0; h < memory.memoryHeapCount; ++h)
            if (memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                gpu.memory = qMax(gpu.memory, quint64(memory.memoryHeaps[h].size));
        bool seen = false; // a driver may list one card under two ICDs
        for (const Gpu &g : gpus)
            seen = seen || g.luid == gpu.luid;
        if (!seen)
            gpus.push_back(gpu);
    }
    return gpus;
}
#endif

std::vector<Gpu> list()
{
#ifdef LUNE_GPUSELECT_VULKAN
    if (std::vector<Gpu> gpus = vulkanList(); !gpus.empty())
        return gpus;
#endif
    std::vector<Gpu> gpus;
#ifdef Q_OS_WIN
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
        return gpus;
    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 desc;
        if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
            continue;
        Gpu gpu;
        gpu.name = QString::fromWCharArray(desc.Description);
        gpu.memory = quint64(desc.DedicatedVideoMemory);
        gpu.luid.resize(8);
        std::memcpy(gpu.luid.data(), &desc.AdapterLuid.LowPart, 4);
        std::memcpy(gpu.luid.data() + 4, &desc.AdapterLuid.HighPart, 4);
        // The same adapter can be listed twice (one per output on some drivers): keep it once.
        bool seen = false;
        for (const Gpu &g : gpus)
            seen = seen || g.luid == gpu.luid;
        if (!seen)
            gpus.push_back(gpu);
    }
#endif
    return gpus;
}

bool choose(int index, QString *error)
{
    const std::vector<Gpu> gpus = list();
    if (index < 0 || index >= int(gpus.size())) {
        if (error)
            *error = gpus.empty() ? QStringLiteral("No GPU to choose from (--gpu works on Windows).")
                                  : QStringLiteral("There's no GPU %1: Lune --list-gpus lists %2.").arg(index).arg(gpus.size());
        return false;
    }
    g_luid = gpus[size_t(index)].luid;
    return true;
}

QByteArray chosenLuid()
{
    return g_luid;
}

quint32 chosenLuidLow()
{
    quint32 low = 0;
    if (g_luid.size() == 8)
        std::memcpy(&low, g_luid.constData(), 4);
    return low;
}

qint32 chosenLuidHigh()
{
    qint32 high = 0;
    if (g_luid.size() == 8)
        std::memcpy(&high, g_luid.constData() + 4, 4);
    return high;
}

#ifdef LUNE_GPUSELECT_VULKAN
VkPhysicalDevice vulkanDevice(QVulkanInstance *inst, const QByteArray &luid)
{
    if (!inst || !inst->isValid() || luid.size() != VK_LUID_SIZE)
        return VK_NULL_HANDLE;
    auto getProperties2 = PFN_vkGetPhysicalDeviceProperties2(inst->getInstanceProcAddr("vkGetPhysicalDeviceProperties2"));
    if (!getProperties2)
        return VK_NULL_HANDLE;
    QVulkanFunctions *f = inst->functions();
    uint32_t count = 0;
    f->vkEnumeratePhysicalDevices(inst->vkInstance(), &count, nullptr);
    std::vector<VkPhysicalDevice> pds(count);
    f->vkEnumeratePhysicalDevices(inst->vkInstance(), &count, pds.data());
    for (VkPhysicalDevice pd : pds) {
        VkPhysicalDeviceIDProperties id { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES };
        VkPhysicalDeviceProperties2 p2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
        p2.pNext = &id;
        getProperties2(pd, &p2);
        if (id.deviceLUIDValid && std::memcmp(id.deviceLUID, luid.constData(), VK_LUID_SIZE) == 0)
            return pd;
    }
    return VK_NULL_HANDLE;
}
#endif
} // namespace GpuSelect
