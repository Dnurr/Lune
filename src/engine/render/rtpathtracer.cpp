#include "rtpathtracer.h"
#include "rayscene.h"
#include "vkraytracing.h"

#include <rhi/qrhi.h>

#ifdef LUNE_VULKAN_RT
#include <QFile>
#include <QVulkanFunctions>
#include <QVulkanInstance>
#include <rhi/qrhi_platform.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

namespace
{
// Native resources are destroyed this many frames after their last use (QRhi has 2 frames in
// flight; one more for safety).
constexpr quint64 kRetireFrames = 3;
constexpr int kSlots = 2; // QRhi's frames in flight (QVK_FRAMES_IN_FLIGHT)

// path_trace.comp's bindings (the ray query build adds the TLAS at 12).
constexpr uint32_t kTraceBuf = 0, kAccumulation = 1, kLights = 2, kEnvironment = 3, kEnvironmentMap = 4,
                   kAlbedoGuide = 5, kNormalGuide = 6, kNodes = 8,
                   kVertices = 9, kTriangles = 10, kInstances = 11, kTlas = 12, kPhotonBuf = 13, kPhotonData = 14,
                   kVolumes = 15, kVolumeFields = 16, kVolumeMax = 20, kVolumeBricks = 21, kEnvDistribution = 22, kSpectralCie = 25, kSpectralTable = 26,
                   kSpectralSampler = 27, kVolumeRest = 28, kVolumeRestSampler = 36;

struct NBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    void *mapped = nullptr;
    VkDeviceSize size = 0;
};

struct Blas
{
    NBuffer vertices, indices, storage;
    VkAccelerationStructureKHR as = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    uint32_t triangles = 0, vertexCount = 0;
    bool built = false;
    const Bvh::Tree *tree = nullptr; // what it was built from: a new tree at the same key (a mesh
                                     // made again at a freed one's address), built again
};

struct Slot
{
    NBuffer instances, tlasStorage, scratch;
    VkAccelerationStructureKHR tlas = VK_NULL_HANDLE;
    uint32_t capacity = 0; // instances the TLAS and its buffers were made for
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::vector<VkImageView> views; // this slot's last frame's; destroyed when it comes round
};

// Something to destroy once the frames that may use it are done.
struct Retired
{
    quint64 frame = 0;
    Blas blas;
};

VkFormat vkFormat(QRhiTexture::Format f)
{
    switch (f) {
    case QRhiTexture::RGBA8:
        return VK_FORMAT_R8G8B8A8_UNORM;
    case QRhiTexture::RGBA16F:
        return VK_FORMAT_R16G16B16A16_SFLOAT;
    case QRhiTexture::RGBA32F:
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    case QRhiTexture::R16F:
        return VK_FORMAT_R16_SFLOAT;
    case QRhiTexture::R32F:
        return VK_FORMAT_R32_SFLOAT;
    default:
        return VK_FORMAT_UNDEFINED;
    }
}
} // namespace

struct RtPathTracer::Impl
{
    QRhi *rhi = nullptr;
    QVulkanInstance *inst = nullptr;
    VkPhysicalDevice physDev = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    QVulkanDeviceFunctions *df = nullptr;
    VkPhysicalDeviceMemoryProperties memProps {};
    VkDeviceSize scratchAlign = 256;

    PFN_vkGetBufferDeviceAddress getBufferDeviceAddress = nullptr;
    PFN_vkCreateAccelerationStructureKHR createAs = nullptr;
    PFN_vkDestroyAccelerationStructureKHR destroyAs = nullptr;
    PFN_vkGetAccelerationStructureBuildSizesKHR buildSizes = nullptr;
    PFN_vkCmdBuildAccelerationStructuresKHR cmdBuildAs = nullptr;
    PFN_vkGetAccelerationStructureDeviceAddressKHR asAddress = nullptr;

    VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipeline photonPipeline = VK_NULL_HANDLE; // null: the photons stay on the compute BVH
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkSampler cubeSampler = VK_NULL_HANDLE, nearestSampler = VK_NULL_HANDLE;

    std::map<std::pair<const Mesh *, int>, Blas> blases;
    std::vector<Retired> retired;
    Slot frameSlots[kSlots];
    quint64 frame = 0;
    Slot *current = nullptr; // this frame's, after a begin() that succeeded

    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags flags) const
    {
        for (uint32_t i = 0; i < memProps.memoryTypeCount; ++i)
            if ((bits & (1u << i)) && (memProps.memoryTypes[i].propertyFlags & flags) == flags)
                return i;
        return UINT32_MAX;
    }

    // A buffer with a device address (QRhi's buffers have none), host-visible (mapped) or not.
    NBuffer buffer(VkDeviceSize size, VkBufferUsageFlags usage, bool hostVisible)
    {
        NBuffer b;
        b.size = qMax<VkDeviceSize>(size, 16);
        VkBufferCreateInfo bi { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bi.size = b.size;
        bi.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (df->vkCreateBuffer(dev, &bi, nullptr, &b.buffer) != VK_SUCCESS)
            return {};
        VkMemoryRequirements req;
        df->vkGetBufferMemoryRequirements(dev, b.buffer, &req);
        VkMemoryAllocateFlagsInfo flags { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ai { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        ai.pNext = &flags;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = memoryType(req.memoryTypeBits, hostVisible
                                            ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                            : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX || df->vkAllocateMemory(dev, &ai, nullptr, &b.memory) != VK_SUCCESS) {
            df->vkDestroyBuffer(dev, b.buffer, nullptr);
            return {};
        }
        df->vkBindBufferMemory(dev, b.buffer, b.memory, 0);
        if (hostVisible)
            df->vkMapMemory(dev, b.memory, 0, VK_WHOLE_SIZE, 0, &b.mapped);
        VkBufferDeviceAddressInfo addr { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        addr.buffer = b.buffer;
        b.address = getBufferDeviceAddress(dev, &addr);
        return b;
    }

    void destroy(NBuffer &b)
    {
        if (b.buffer)
            df->vkDestroyBuffer(dev, b.buffer, nullptr);
        if (b.memory)
            df->vkFreeMemory(dev, b.memory, nullptr);
        b = {};
    }

    void destroy(Blas &b)
    {
        if (b.as)
            destroyAs(dev, b.as, nullptr);
        destroy(b.vertices);
        destroy(b.indices);
        destroy(b.storage);
        b = {};
    }

    void destroyTlas(Slot &s)
    {
        if (s.tlas)
            destroyAs(dev, s.tlas, nullptr);
        s.tlas = VK_NULL_HANDLE;
        destroy(s.instances);
        destroy(s.tlasStorage);
        destroy(s.scratch);
        s.capacity = 0;
    }

    void barrier(VkCommandBuffer cb, VkPipelineStageFlags srcStage, VkAccessFlags src, VkPipelineStageFlags dstStage,
                 VkAccessFlags dst)
    {
        VkMemoryBarrier b { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        df->vkCmdPipelineBarrier(cb, srcStage, dstStage, 0, 1, &b, 0, nullptr, 0, nullptr);
    }

    bool createPipeline();
    VkPipeline createComputePipeline(const QString &spv);
    void dispatch(QRhiCommandBuffer *cb, VkPipeline p, uint32_t x, uint32_t y, quint32 traceOffset, quint32 photonOffset);
    bool buildBlases(VkCommandBuffer cb, const RayScene &rays);
    bool buildTlas(VkCommandBuffer cb, Slot &slot, const RayScene &rays);
    VkImageView view(Slot &slot, QRhiTexture *t, VkImageViewType type);
    void toLayout(VkCommandBuffer cb, QRhiTexture *t, VkImageLayout layout, VkAccessFlags dstAccess);
};

// A compute pipeline of the ray query SPIR-V at `spv` with the shared layout; null if it can't.
VkPipeline RtPathTracer::Impl::createComputePipeline(const QString &spv)
{
    QFile file(spv);
    if (!file.open(QIODevice::ReadOnly))
        return VK_NULL_HANDLE;
    const QByteArray code = file.readAll();
    VkShaderModuleCreateInfo smi { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = size_t(code.size());
    smi.pCode = reinterpret_cast<const uint32_t *>(code.constData());
    VkShaderModule module = VK_NULL_HANDLE;
    if (df->vkCreateShaderModule(dev, &smi, nullptr, &module) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo cpi { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpi.stage = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    cpi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpi.stage.module = module;
    cpi.stage.pName = "main";
    cpi.layout = pipeLayout;
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult err = df->vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpi, nullptr, &p);
    df->vkDestroyShaderModule(dev, module, nullptr);
    return err == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

// One dispatch of `p` with this frame's set, after what QRhi wrote since (the photon map's clear
// or grid pass), its writes then visible to whatever comes next (QRhi's passes, the resolve).
void RtPathTracer::Impl::dispatch(QRhiCommandBuffer *cb, VkPipeline p, uint32_t x, uint32_t y, quint32 traceOffset,
                                  quint32 photonOffset)
{
    cb->beginExternal();
    const VkCommandBuffer vcb = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(cb->nativeHandles())->commandBuffer;
    barrier(vcb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT);
    df->vkCmdBindPipeline(vcb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    const uint32_t offsets[2] = { traceOffset, photonOffset }; // the dynamic bindings, in order: 0, 13
    df->vkCmdBindDescriptorSets(vcb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLayout, 0, 1, &current->set, 2, offsets);
    df->vkCmdDispatch(vcb, x, y, 1);
    barrier(vcb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    cb->endExternal();
}

bool RtPathTracer::Impl::createPipeline()
{
    const VkShaderStageFlags cs = VK_SHADER_STAGE_COMPUTE_BIT;
    const VkDescriptorSetLayoutBinding bindings[] = {
        { kTraceBuf, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, cs, nullptr }, // a block per sample
        { kAccumulation, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, cs, nullptr },
        { kAlbedoGuide, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, cs, nullptr },
        { kNormalGuide, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, cs, nullptr },
        { kLights, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, cs, nullptr },
        { kEnvironment, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, cs, nullptr },
        { kEnvironmentMap, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kNodes, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, nullptr },
        { kVertices, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, nullptr },
        { kTriangles, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, nullptr },
        { kInstances, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, nullptr },
        { kTlas, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, cs, nullptr },
        { kPhotonBuf, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, cs, nullptr }, // a block per sample
        { kPhotonData, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, cs, nullptr },
        { kVolumes, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, cs, nullptr },
        { kVolumeFields + 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kVolumeFields + 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kVolumeFields + 2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kVolumeFields + 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kVolumeMax, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kVolumeBricks, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, cs, nullptr },
        { kEnvDistribution, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kSpectralCie, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kSpectralTable, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kSpectralSampler, VK_DESCRIPTOR_TYPE_SAMPLER, 1, cs, nullptr },
        { kVolumeRest + 0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 5, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 6, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRest + 7, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, cs, nullptr },
        { kVolumeRestSampler, VK_DESCRIPTOR_TYPE_SAMPLER, 1, cs, nullptr },
    };
    VkDescriptorSetLayoutCreateInfo sli { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    sli.bindingCount = uint32_t(std::size(bindings));
    sli.pBindings = bindings;
    df->vkCreateDescriptorSetLayout(dev, &sli, nullptr, &setLayout);
    VkPipelineLayoutCreateInfo pli { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &setLayout;
    df->vkCreatePipelineLayout(dev, &pli, nullptr, &pipeLayout);
    pipeline = createComputePipeline(QStringLiteral(":/shaders/path_trace_rq.spv"));
    if (!pipeline)
        return false;
    // The photons: a subset of path_trace.comp's bindings, so the same layout and set.
    photonPipeline = createComputePipeline(QStringLiteral(":/shaders/photon_trace_rq.spv"));
    if (!photonPipeline)
        qWarning("RtPathTracer: no ray query photon pipeline (photon_trace_rq.spv); photons on the compute BVH.");

    const VkDescriptorPoolSize sizes[] = {
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 3 * kSlots },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * kSlots },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 * kSlots },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 7 * kSlots },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5 * kSlots },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1 * kSlots },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 11 * kSlots },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 2 * kSlots },
    };
    VkDescriptorPoolCreateInfo dpi { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = kSlots;
    dpi.poolSizeCount = uint32_t(std::size(sizes));
    dpi.pPoolSizes = sizes;
    df->vkCreateDescriptorPool(dev, &dpi, nullptr, &pool);
    for (Slot &s : frameSlots) {
        VkDescriptorSetAllocateInfo dai { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dai.descriptorPool = pool;
        dai.descriptorSetCount = 1;
        dai.pSetLayouts = &setLayout;
        if (df->vkAllocateDescriptorSets(dev, &dai, &s.set) != VK_SUCCESS)
            return false;
    }

    // The samplers path_trace.comp's QRhi version gets: the sky's (linear, mipmapped) and the
    // spectral tables' (nearest).
    VkSamplerCreateInfo si { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    df->vkCreateSampler(dev, &si, nullptr, &cubeSampler);
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.maxLod = 0.25f;
    df->vkCreateSampler(dev, &si, nullptr, &nearestSampler);
    return true;
}

bool RtPathTracer::Impl::buildBlases(VkCommandBuffer cb, const RayScene &rays)
{
    // The ray scene's trees not built yet (and the ones it no longer places retire).
    std::vector<Blas *> todo;
    for (auto it = blases.begin(); it != blases.end();) {
        const auto placed = std::find_if(rays.placed().begin(), rays.placed().end(),
                                         [&](const RayScene::Placed &p) { return p.key == it->first; });
        if (placed == rays.placed().end() || (it->second.built && placed->bvh != it->second.tree)) {
            retired.push_back({ frame, it->second });
            it = blases.erase(it);
        } else {
            ++it;
        }
    }
    for (const RayScene::Placed &p : rays.placed()) {
        Blas &b = blases[p.key];
        if (b.built || !p.bvh || p.bvh->triangles.empty())
            continue;
        if (std::find(todo.begin(), todo.end(), &b) != todo.end())
            continue;
        // The tree's own vertices (positions at offset 0 of each 32-byte Bvh::Vertex) and its
        // triangles in its order, as three tight indices each.
        const Bvh::Tree &t = *p.bvh;
        b.tree = p.bvh;
        b.vertexCount = uint32_t(t.vertices.size());
        b.triangles = uint32_t(t.triangles.size());
        const VkBufferUsageFlags input = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
        b.vertices = buffer(t.vertices.size() * sizeof(Bvh::Vertex), input, true);
        b.indices = buffer(t.triangles.size() * 3 * sizeof(uint32_t), input, true);
        if (!b.vertices.mapped || !b.indices.mapped)
            return false;
        std::memcpy(b.vertices.mapped, t.vertices.data(), t.vertices.size() * sizeof(Bvh::Vertex));
        auto *idx = static_cast<uint32_t *>(b.indices.mapped);
        for (const Bvh::Triangle &tri : t.triangles) {
            *idx++ = tri.v[0];
            *idx++ = tri.v[1];
            *idx++ = tri.v[2];
        }
        todo.push_back(&b);
    }
    if (todo.empty())
        return true;

    auto alignUp = [](VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) / a * a; };
    std::vector<VkAccelerationStructureGeometryKHR> geoms(todo.size());
    std::vector<VkAccelerationStructureBuildGeometryInfoKHR> infos(todo.size());
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges(todo.size());
    std::vector<VkDeviceSize> scratchSizes(todo.size());
    VkDeviceSize scratchTotal = 0;
    for (size_t i = 0; i < todo.size(); ++i) {
        Blas &b = *todo[i];
        VkAccelerationStructureGeometryKHR &g = geoms[i];
        g = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
        g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        g.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        auto &tri = g.geometry.triangles;
        tri = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR };
        tri.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
        tri.vertexData.deviceAddress = b.vertices.address;
        tri.vertexStride = sizeof(Bvh::Vertex);
        tri.maxVertex = b.vertexCount - 1;
        tri.indexType = VK_INDEX_TYPE_UINT32;
        tri.indexData.deviceAddress = b.indices.address;
        VkAccelerationStructureBuildGeometryInfoKHR &info = infos[i];
        info = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 1;
        info.pGeometries = &g;
        VkAccelerationStructureBuildSizesInfoKHR sizes { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
        buildSizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &b.triangles, &sizes);
        b.storage = buffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
        if (!b.storage.buffer)
            return false;
        VkAccelerationStructureCreateInfoKHR ci { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        ci.buffer = b.storage.buffer;
        ci.size = sizes.accelerationStructureSize;
        ci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (createAs(dev, &ci, nullptr, &b.as) != VK_SUCCESS)
            return false;
        VkAccelerationStructureDeviceAddressInfoKHR ai { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR };
        ai.accelerationStructure = b.as;
        b.address = asAddress(dev, &ai);
        info.dstAccelerationStructure = b.as;
        scratchSizes[i] = alignUp(sizes.buildScratchSize, scratchAlign);
        scratchTotal += scratchSizes[i];
        ranges[i] = { b.triangles, 0, 0, 0 };
    }
    // One scratch buffer for all of them, retired with this frame (nothing else uses it).
    Retired scratchHolder;
    scratchHolder.frame = frame;
    scratchHolder.blas.storage = buffer(scratchTotal + scratchAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
    if (!scratchHolder.blas.storage.buffer)
        return false;
    VkDeviceAddress offset = alignUp(scratchHolder.blas.storage.address, scratchAlign);
    std::vector<const VkAccelerationStructureBuildRangeInfoKHR *> rangePtrs(todo.size());
    for (size_t i = 0; i < todo.size(); ++i) {
        infos[i].scratchData.deviceAddress = offset;
        offset += scratchSizes[i];
        rangePtrs[i] = &ranges[i];
    }
    cmdBuildAs(cb, uint32_t(infos.size()), infos.data(), rangePtrs.data());
    retired.push_back(scratchHolder);
    for (Blas *b : todo)
        b->built = true;
    // The TLAS build reads the BLASes.
    barrier(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    return true;
}

bool RtPathTracer::Impl::buildTlas(VkCommandBuffer cb, Slot &slot, const RayScene &rays)
{
    const std::vector<RayScene::Placed> &placed = rays.placed();
    const uint32_t count = uint32_t(placed.size());
    if (count > slot.capacity || !slot.tlas) {
        // Made again for more instances (this slot's previous frame is done: QRhi waited for it).
        destroyTlas(slot);
        const uint32_t capacity = qMax<uint32_t>(16, count + count / 2);
        slot.instances = buffer(sizeof(VkAccelerationStructureInstanceKHR) * capacity,
                                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true);
        VkAccelerationStructureGeometryKHR g { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
        g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        g.geometry.instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR };
        g.geometry.instances.data.deviceAddress = slot.instances.address;
        VkAccelerationStructureBuildGeometryInfoKHR info { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
        info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
        info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
        info.geometryCount = 1;
        info.pGeometries = &g;
        VkAccelerationStructureBuildSizesInfoKHR sizes { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
        buildSizes(dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &info, &capacity, &sizes);
        slot.tlasStorage = buffer(sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false);
        slot.scratch = buffer(sizes.buildScratchSize + scratchAlign, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false);
        if (!slot.instances.mapped || !slot.tlasStorage.buffer || !slot.scratch.buffer)
            return false;
        VkAccelerationStructureCreateInfoKHR ci { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR };
        ci.buffer = slot.tlasStorage.buffer;
        ci.size = sizes.accelerationStructureSize;
        ci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (createAs(dev, &ci, nullptr, &slot.tlas) != VK_SUCCESS)
            return false;
        slot.capacity = capacity;
    }

    auto *instances = static_cast<VkAccelerationStructureInstanceKHR *>(slot.instances.mapped);
    uint32_t written = 0;
    for (uint32_t k = 0; k < count; ++k) {
        const auto it = blases.find(placed[k].key);
        if (it == blases.end() || !it->second.built)
            continue; // an empty tree: nothing to hit
        VkAccelerationStructureInstanceKHR &vi = instances[written++];
        vi = {};
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 4; ++c)
                vi.transform.matrix[r][c] = placed[k].model(r, c); // row-major 3x4
        vi.instanceCustomIndex = k; // = the ray scene's instance index (rayInstances[k])
        vi.mask = 0xFF;
        vi.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR; // both faces, as traceGlass
        vi.accelerationStructureReference = it->second.address;
    }

    VkAccelerationStructureGeometryKHR g { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    g.geometry.instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR };
    g.geometry.instances.data.deviceAddress = slot.instances.address;
    VkAccelerationStructureBuildGeometryInfoKHR info { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    info.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    info.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    info.geometryCount = 1;
    info.pGeometries = &g;
    info.dstAccelerationStructure = slot.tlas;
    info.scratchData.deviceAddress = (slot.scratch.address + scratchAlign - 1) / scratchAlign * scratchAlign;
    const VkAccelerationStructureBuildRangeInfoKHR range { written, 0, 0, 0 };
    const VkAccelerationStructureBuildRangeInfoKHR *rangePtr = &range;
    cmdBuildAs(cb, 1, &info, &rangePtr);
    // The ray queries read it.
    barrier(cb, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR);
    return true;
}

VkImageView RtPathTracer::Impl::view(Slot &slot, QRhiTexture *t, VkImageViewType type)
{
    const VkFormat format = vkFormat(t->format());
    if (format == VK_FORMAT_UNDEFINED)
        return VK_NULL_HANDLE;
    VkImageViewCreateInfo vi { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = VkImage(t->nativeTexture().object);
    vi.viewType = type;
    vi.format = format;
    const uint32_t levels = t->flags().testFlag(QRhiTexture::MipMapped) ? uint32_t(rhi->mipLevelsForSize(t->pixelSize())) : 1;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, type == VK_IMAGE_VIEW_TYPE_CUBE ? 6u : 1u };
    VkImageView v = VK_NULL_HANDLE;
    if (df->vkCreateImageView(dev, &vi, nullptr, &v) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    slot.views.push_back(v);
    return v;
}

// A QRhi texture into `layout` for the dispatch; QRhi is told afterwards (setNativeLayout), so
// its own next use transitions from there.
void RtPathTracer::Impl::toLayout(VkCommandBuffer cb, QRhiTexture *t, VkImageLayout layout, VkAccessFlags dstAccess)
{
    const QRhiTexture::NativeTexture nt = t->nativeTexture();
    if (VkImageLayout(nt.layout) == layout && layout != VK_IMAGE_LAYOUT_GENERAL)
        return;
    VkImageMemoryBarrier ib { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = dstAccess;
    ib.oldLayout = VkImageLayout(nt.layout);
    ib.newLayout = layout;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = VkImage(nt.object);
    ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS };
    df->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &ib);
    t->setNativeLayout(int(layout));
}
#else
// Without the Vulkan SDK there's nothing to hold, but the unique_ptr's deleter (in the
// destructor below) still needs a complete type.
struct RtPathTracer::Impl
{
};
#endif // LUNE_VULKAN_RT

RtPathTracer::RtPathTracer() = default;
RtPathTracer::~RtPathTracer()
{
    release();
}

bool RtPathTracer::initialize(QRhi *rhi)
{
    release();
#ifdef LUNE_VULKAN_RT
    if (!rhi || rhi->backend() != QRhi::Vulkan || VkRayTracing::disabled())
        return false;
    const auto *h = static_cast<const QRhiVulkanNativeHandles *>(rhi->nativeHandles());
    if (!h || !h->inst || !VkRayTracing::isRayTracingDevice(h->dev))
        return false;
    d = std::make_unique<Impl>();
    d->rhi = rhi;
    d->inst = h->inst;
    d->physDev = h->physDev;
    d->dev = h->dev;
    d->df = d->inst->deviceFunctions(d->dev);
    d->inst->functions()->vkGetPhysicalDeviceMemoryProperties(d->physDev, &d->memProps);
    auto getDeviceProcAddr = PFN_vkGetDeviceProcAddr(d->inst->getInstanceProcAddr("vkGetDeviceProcAddr"));
    auto getProps2 = PFN_vkGetPhysicalDeviceProperties2(d->inst->getInstanceProcAddr("vkGetPhysicalDeviceProperties2"));
    if (!getDeviceProcAddr || !getProps2) {
        d.reset();
        return false;
    }
    auto fn = [&](const char *name) { return getDeviceProcAddr(d->dev, name); };
    d->getBufferDeviceAddress = PFN_vkGetBufferDeviceAddress(fn("vkGetBufferDeviceAddress"));
    d->createAs = PFN_vkCreateAccelerationStructureKHR(fn("vkCreateAccelerationStructureKHR"));
    d->destroyAs = PFN_vkDestroyAccelerationStructureKHR(fn("vkDestroyAccelerationStructureKHR"));
    d->buildSizes = PFN_vkGetAccelerationStructureBuildSizesKHR(fn("vkGetAccelerationStructureBuildSizesKHR"));
    d->cmdBuildAs = PFN_vkCmdBuildAccelerationStructuresKHR(fn("vkCmdBuildAccelerationStructuresKHR"));
    d->asAddress = PFN_vkGetAccelerationStructureDeviceAddressKHR(fn("vkGetAccelerationStructureDeviceAddressKHR"));
    if (!d->getBufferDeviceAddress || !d->createAs || !d->destroyAs || !d->buildSizes || !d->cmdBuildAs || !d->asAddress) {
        d.reset();
        return false;
    }
    VkPhysicalDeviceAccelerationStructurePropertiesKHR asProps {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR
    };
    VkPhysicalDeviceProperties2 props2 { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    props2.pNext = &asProps;
    getProps2(d->physDev, &props2);
    d->scratchAlign = qMax<VkDeviceSize>(asProps.minAccelerationStructureScratchOffsetAlignment, 256);
    if (!d->createPipeline()) {
        qWarning("RtPathTracer: no ray query pipeline (path_trace_rq.spv); tracing with the compute BVH.");
        release();
        return false;
    }
    qInfo("Traced render on the RT cores (Vulkan ray queries).");
    return true;
#else
    Q_UNUSED(rhi);
    return false;
#endif
}

void RtPathTracer::release()
{
#ifdef LUNE_VULKAN_RT
    if (!d)
        return;
    if (d->dev)
        d->df->vkDeviceWaitIdle(d->dev);
    for (auto &[key, b] : d->blases)
        d->destroy(b);
    for (Retired &r : d->retired)
        d->destroy(r.blas);
    for (Slot &s : d->frameSlots) {
        d->destroyTlas(s);
        for (VkImageView v : s.views)
            d->df->vkDestroyImageView(d->dev, v, nullptr);
    }
    if (d->cubeSampler)
        d->df->vkDestroySampler(d->dev, d->cubeSampler, nullptr);
    if (d->nearestSampler)
        d->df->vkDestroySampler(d->dev, d->nearestSampler, nullptr);
    if (d->pool)
        d->df->vkDestroyDescriptorPool(d->dev, d->pool, nullptr);
    if (d->pipeline)
        d->df->vkDestroyPipeline(d->dev, d->pipeline, nullptr);
    if (d->photonPipeline)
        d->df->vkDestroyPipeline(d->dev, d->photonPipeline, nullptr);
    if (d->pipeLayout)
        d->df->vkDestroyPipelineLayout(d->dev, d->pipeLayout, nullptr);
    if (d->setLayout)
        d->df->vkDestroyDescriptorSetLayout(d->dev, d->setLayout, nullptr);
#endif
    d.reset();
}

bool RtPathTracer::begin(QRhiCommandBuffer *cb, const Resources &r)
{
#ifdef LUNE_VULKAN_RT
    if (d)
        d->current = nullptr;
    if (!d ||!r.rays || !r.trace || !r.accumulation || !r.albedoGuide || !r.normalGuide || !r.lights || !r.environment || !r.environmentMap || !r.environmentDistribution || !r.spectralCie
        || !r.spectralTable || !r.rays->nodes() || !r.photonUniforms || !r.photonData || !r.volumeUniforms || !r.volumeMaxima || !r.volumeBricks)
        return false;
    for (QRhiTexture *t : r.volumeFields)
        if (!t)
            return false;
    for (QRhiTexture *t : r.volumeRest)
        if (!t)
            return false;
    Impl &D = *d;
    const int slotIndex = D.rhi->currentFrameSlot() % kSlots;
    Slot &slot = D.frameSlots[slotIndex];
    ++D.frame;
    // This slot's previous frame is finished (QRhi waited for it): its views can go, and so can
    // what retired long enough ago.
    for (VkImageView v : slot.views)
        D.df->vkDestroyImageView(D.dev, v, nullptr);
    slot.views.clear();
    std::erase_if(D.retired, [&](Retired &rt) {
        if (rt.frame + kRetireFrames > D.frame)
            return false;
        D.destroy(rt.blas);
        return true;
    });

    // The views first: nothing is recorded if one can't be made.
    const VkImageView accumulationView = D.view(slot, r.accumulation, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView albedoView = D.view(slot, r.albedoGuide, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView normalView = D.view(slot, r.normalGuide, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView environmentView = D.view(slot, r.environmentMap, VK_IMAGE_VIEW_TYPE_CUBE);
    const VkImageView distributionView = D.view(slot, r.environmentDistribution, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView cieView = D.view(slot, r.spectralCie, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView tableView = D.view(slot, r.spectralTable, VK_IMAGE_VIEW_TYPE_3D);
    if (!accumulationView || !albedoView || !normalView || !environmentView || !distributionView || !cieView || !tableView)
        return false;
    VkImageView volumeViews[4] = {};
    for (int i = 0; i < 4; ++i)
        if (!(volumeViews[i] = D.view(slot, r.volumeFields[i], VK_IMAGE_VIEW_TYPE_3D)))
            return false;
    VkImageView restViews[8] = {};
    for (int i = 0; i < 8; ++i)
        if (!(restViews[i] = D.view(slot, r.volumeRest[i], VK_IMAGE_VIEW_TYPE_3D)))
            return false;
    const VkImageView maximaView = D.view(slot, r.volumeMaxima, VK_IMAGE_VIEW_TYPE_2D);
    const VkImageView bricksView = D.view(slot, r.volumeBricks, VK_IMAGE_VIEW_TYPE_2D);
    if (!maximaView || !bricksView)
        return false;

    cb->beginExternal();
    const VkCommandBuffer vcb = static_cast<const QRhiVulkanCommandBufferNativeHandles *>(cb->nativeHandles())->commandBuffer;
    // QRhi's uploads (the ray scene's buffers, the textures) finish before anything reads them.
    D.barrier(vcb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT,
              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
              VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT);
    bool ok = D.buildBlases(vcb, *r.rays) && D.buildTlas(vcb, slot, *r.rays);
    if (ok) {
        for (QRhiTexture *t : { r.accumulation, r.albedoGuide, r.normalGuide })
            D.toLayout(vcb, t, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
        D.toLayout(vcb, r.environmentMap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        D.toLayout(vcb, r.environmentDistribution, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        D.toLayout(vcb, r.spectralCie, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        D.toLayout(vcb, r.spectralTable, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        for (int i = 0; i < 4; ++i) // a texture may be bound twice (the stand-in): once is enough
            if (std::find(r.volumeFields, r.volumeFields + i, r.volumeFields[i]) == r.volumeFields + i)
                D.toLayout(vcb, r.volumeFields[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        for (int i = 0; i < 8; ++i) // the stand-in may be bound several times, also as a field
            if (std::find(r.volumeRest, r.volumeRest + i, r.volumeRest[i]) == r.volumeRest + i
                && std::find(r.volumeFields, r.volumeFields + 4, r.volumeRest[i]) == r.volumeFields + 4)
                D.toLayout(vcb, r.volumeRest[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        D.toLayout(vcb, r.volumeMaxima, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);
        D.toLayout(vcb, r.volumeBricks, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT);

        // The descriptor set of this slot. nativeBuffer() also applies a dynamic buffer's
        // pending writes (QRhi defers them until a buffer is used).
        auto vkBuffer = [&](QRhiBuffer *b) {
            const QRhiBuffer::NativeBuffer nb = b->nativeBuffer();
            const int i = nb.slotCount > 1 ? slotIndex : 0;
            return *static_cast<const VkBuffer *>(nb.objects[i]);
        };
        const VkDescriptorBufferInfo traceInfo { vkBuffer(r.trace), 0, r.traceBlock }; // dynamic: one block
        const VkDescriptorBufferInfo lightsInfo { vkBuffer(r.lights), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo envInfo { vkBuffer(r.environment), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo nodesInfo { vkBuffer(r.rays->nodes()), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo verticesInfo { vkBuffer(r.rays->vertices()), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo trianglesInfo { vkBuffer(r.rays->triangles()), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo instancesInfo { vkBuffer(r.rays->instances()), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo photonBufInfo { vkBuffer(r.photonUniforms), 0, r.photonBlock };
        const VkDescriptorBufferInfo photonDataInfo { vkBuffer(r.photonData), 0, VK_WHOLE_SIZE };
        const VkDescriptorBufferInfo volumesInfo { vkBuffer(r.volumeUniforms), 0, VK_WHOLE_SIZE };
        const VkDescriptorImageInfo volumeMaxInfo { D.nearestSampler, maximaView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo volumeBricksInfo { D.nearestSampler, bricksView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkDescriptorImageInfo volumeFieldInfo[4];
        for (int i = 0; i < 4; ++i)
            volumeFieldInfo[i] = { D.cubeSampler, volumeViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo accumulationInfo { VK_NULL_HANDLE, accumulationView, VK_IMAGE_LAYOUT_GENERAL };
        const VkDescriptorImageInfo albedoInfo { VK_NULL_HANDLE, albedoView, VK_IMAGE_LAYOUT_GENERAL };
        const VkDescriptorImageInfo normalInfo { VK_NULL_HANDLE, normalView, VK_IMAGE_LAYOUT_GENERAL };
        const VkDescriptorImageInfo environmentInfo { D.cubeSampler, environmentView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo distributionInfo { VK_NULL_HANDLE, distributionView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo cieInfo { VK_NULL_HANDLE, cieView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo tableInfo { VK_NULL_HANDLE, tableView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        const VkDescriptorImageInfo samplerInfo { D.nearestSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        const VkDescriptorImageInfo restSamplerInfo { D.cubeSampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        VkDescriptorImageInfo restInfo[8];
        for (int i = 0; i < 8; ++i)
            restInfo[i] = { VK_NULL_HANDLE, restViews[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        VkWriteDescriptorSetAccelerationStructureKHR tlasInfo { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR };
        tlasInfo.accelerationStructureCount = 1;
        tlasInfo.pAccelerationStructures = &slot.tlas;

        std::vector<VkWriteDescriptorSet> writes;
        auto write = [&](uint32_t binding, VkDescriptorType type) -> VkWriteDescriptorSet & {
            VkWriteDescriptorSet w { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
            w.dstSet = slot.set;
            w.dstBinding = binding;
            w.descriptorCount = 1;
            w.descriptorType = type;
            writes.push_back(w);
            return writes.back();
        };
        writes.reserve(37);
        write(kTraceBuf, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC).pBufferInfo = &traceInfo;
        write(kAccumulation, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE).pImageInfo = &accumulationInfo;
        write(kAlbedoGuide, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE).pImageInfo = &albedoInfo;
        write(kNormalGuide, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE).pImageInfo = &normalInfo;
        write(kLights, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).pBufferInfo = &lightsInfo;
        write(kEnvironment, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).pBufferInfo = &envInfo;
        write(kEnvironmentMap, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &environmentInfo;
        write(kNodes, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &nodesInfo;
        write(kVertices, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &verticesInfo;
        write(kTriangles, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &trianglesInfo;
        write(kInstances, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &instancesInfo;
        write(kTlas, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR).pNext = &tlasInfo;
        write(kPhotonBuf, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC).pBufferInfo = &photonBufInfo;
        write(kPhotonData, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER).pBufferInfo = &photonDataInfo;
        write(kVolumes, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER).pBufferInfo = &volumesInfo;
        for (uint32_t i = 0; i < 4; ++i)
            write(kVolumeFields + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &volumeFieldInfo[i];
        write(kVolumeMax, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &volumeMaxInfo;
        write(kVolumeBricks, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER).pImageInfo = &volumeBricksInfo;
        write(kEnvDistribution, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &distributionInfo;
        write(kSpectralCie, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &cieInfo;
        write(kSpectralTable, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &tableInfo;
        write(kSpectralSampler, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = &samplerInfo;
        for (uint32_t i = 0; i < 8; ++i)
            write(kVolumeRest + i, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &restInfo[i];
        write(kVolumeRestSampler, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = &restSamplerInfo;
        D.df->vkUpdateDescriptorSets(D.dev, uint32_t(writes.size()), writes.data(), 0, nullptr);
        D.current = &slot;
    }
    cb->endExternal();
    return ok;
#else
    Q_UNUSED(cb);
    Q_UNUSED(r);
    return false;
#endif
}

bool RtPathTracer::tracesPhotons() const
{
#ifdef LUNE_VULKAN_RT
    return d && d->photonPipeline;
#else
    return false;
#endif
}

void RtPathTracer::tracePhotons(QRhiCommandBuffer *cb, int count, quint32 traceOffset, quint32 photonOffset)
{
#ifdef LUNE_VULKAN_RT
    if (!d || !d->current || !d->photonPipeline || count <= 0)
        return;
    d->dispatch(cb, d->photonPipeline, uint32_t((count + 63) / 64), 1, traceOffset, photonOffset);
#else
    Q_UNUSED(cb);
    Q_UNUSED(count);
    Q_UNUSED(traceOffset);
    Q_UNUSED(photonOffset);
#endif
}

void RtPathTracer::trace(QRhiCommandBuffer *cb, const QSize &size, quint32 traceOffset, quint32 photonOffset)
{
#ifdef LUNE_VULKAN_RT
    if (!d || !d->current)
        return;
    d->dispatch(cb, d->pipeline, uint32_t((size.width() + 7) / 8), uint32_t((size.height() + 7) / 8), traceOffset,
                photonOffset);
#else
    Q_UNUSED(cb);
    Q_UNUSED(size);
    Q_UNUSED(traceOffset);
    Q_UNUSED(photonOffset);
#endif
}
