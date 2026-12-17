#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>

namespace laneone::vk {

class Error : public std::runtime_error {
public:
    Error(VkResult result, const char* operation)
        : std::runtime_error(std::string(operation) + " failed (" + std::to_string(result) + ")"),
          result(result) {}
    VkResult result;
};

inline void check(VkResult status, const char* operation) {
    if (status != VK_SUCCESS) throw Error(status, operation);
}

// On failure Vulkan need not preserve an output parameter. Keep it local
// until success so partially built owners only destroy initialized handles.
template<class Create, class Info, class Handle>
void create_handle(VkDevice device, Create fn, const Info& info, Handle& out, const char* operation) {
    Handle temporary = VK_NULL_HANDLE;
    check(fn(device, &info, nullptr, &temporary), operation);
    out = temporary;
}

// Loaded from the *next* layer's GDPA in an application, or from the loader
// in the benchmark. No global vk* calls from encoder code, including cleanup.
#define LANEONE_ENCODER_FUNCTIONS(X) \
    X(AllocateCommandBuffers) X(AllocateDescriptorSets) X(AllocateMemory) \
    X(BeginCommandBuffer) X(BindBufferMemory) X(BindImageMemory) \
    X(CmdBindDescriptorSets) X(CmdBindPipeline) X(CmdCopyBuffer) \
    X(CmdCopyBufferToImage) X(CmdDispatch) X(CmdPipelineBarrier) \
    X(CmdPushConstants) X(CmdResetQueryPool) X(CmdWriteTimestamp) \
    X(CreateBuffer) X(CreateCommandPool) X(CreateComputePipelines) \
    X(CreateDescriptorPool) X(CreateDescriptorSetLayout) X(CreateFence) \
    X(CreateImage) X(CreateImageView) X(CreatePipelineLayout) X(CreateQueryPool) \
    X(CreateSampler) X(CreateShaderModule) X(DestroyBuffer) X(DestroyCommandPool) \
    X(DestroyDescriptorPool) X(DestroyDescriptorSetLayout) X(DestroyFence) \
    X(DestroyImage) X(DestroyImageView) X(DestroyPipeline) X(DestroyPipelineLayout) \
    X(DestroyQueryPool) X(DestroySampler) X(DestroyShaderModule) X(EndCommandBuffer) \
    X(FlushMappedMemoryRanges) X(FreeMemory) X(GetBufferMemoryRequirements) \
    X(GetImageMemoryRequirements) X(GetQueryPoolResults) X(InvalidateMappedMemoryRanges) \
    X(MapMemory) X(QueueSubmit) X(ResetCommandPool) X(ResetFences) X(UnmapMemory) \
    X(UpdateDescriptorSets) X(WaitForFences)

struct Functions {
#define LANEONE_DECLARE(name) PFN_vk##name name = nullptr;
    LANEONE_ENCODER_FUNCTIONS(LANEONE_DECLARE)
#undef LANEONE_DECLARE
};

using SetLoaderData = VkResult (VKAPI_PTR *)(VkDevice device, void* object);

struct Device {
    VkDevice handle = VK_NULL_HANDLE;
    Functions fn{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceLimits limits{};
    SetLoaderData set_loader_data = nullptr;

    Device(VkDevice device, PFN_vkGetDeviceProcAddr get, const VkPhysicalDeviceMemoryProperties& mem,
           const VkPhysicalDeviceLimits& limits, SetLoaderData loader = nullptr);
    std::uint32_t memory_type(std::uint32_t mask, VkMemoryPropertyFlags required,
                              VkMemoryPropertyFlags preferred) const;
    VkCommandBuffer allocate_command(VkCommandPool pool) const;
};

class Buffer {
public:
    Buffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage,
           VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred);
    ~Buffer();
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    VkBuffer handle() const noexcept { return buffer_; }
    std::span<std::byte> mapped() const noexcept { return mapped_; }
    void flush() const;
    void invalidate() const;
private:
    void destroy() noexcept;
    const Device& d_;
    VkBuffer buffer_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    std::span<std::byte> mapped_{};
    bool coherent_ = false;
};

class Image {
public:
    Image(const Device& device, const VkImageCreateInfo& create);
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;
    VkImage handle() const noexcept { return image_; }
    VkImageView view() const noexcept { return view_; }
    bool decoded_srgb() const noexcept { return decoded_srgb_; }
private:
    void destroy() noexcept;
    const Device& d_;
    VkImage image_ = VK_NULL_HANDLE;
    VkDeviceMemory memory_ = VK_NULL_HANDLE;
    VkImageView view_ = VK_NULL_HANDLE;
    bool decoded_srgb_ = false;
};

VkImageCreateInfo color_image_info(VkFormat format, VkExtent2D size, VkImageUsageFlags usage);
void transition(const Device& device, VkCommandBuffer cmd, VkImage image,
                VkImageLayout before, VkImageLayout after,
                VkPipelineStageFlags source, VkPipelineStageFlags destination,
                VkAccessFlags src_access, VkAccessFlags dst_access);

} // namespace laneone::vk
