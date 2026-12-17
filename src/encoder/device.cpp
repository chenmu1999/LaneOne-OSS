#include "device.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <stdexcept>

namespace laneone::vk {

Device::Device(VkDevice device, PFN_vkGetDeviceProcAddr get,
               const VkPhysicalDeviceMemoryProperties& mem, const VkPhysicalDeviceLimits& caps,
               SetLoaderData loader)
    : handle(device), memory(mem), limits(caps), set_loader_data(loader) {
#define LANEONE_LOAD(name) \
    fn.name = reinterpret_cast<PFN_vk##name>(get(handle, "vk" #name)); \
    if (!fn.name) throw Error(VK_ERROR_INITIALIZATION_FAILED, "resolve vk" #name);
    LANEONE_ENCODER_FUNCTIONS(LANEONE_LOAD)
#undef LANEONE_LOAD
}

std::uint32_t Device::memory_type(std::uint32_t mask, VkMemoryPropertyFlags required,
                                  VkMemoryPropertyFlags preferred) const {
    int best_score = -1;
    std::uint32_t best = 0;
    for (std::uint32_t i = 0; i < memory.memoryTypeCount; ++i) {
        const auto flags = memory.memoryTypes[i].propertyFlags;
        if (!(mask & (1u << i)) || (flags & required) != required) continue;
        int score = std::popcount(flags & preferred);
        // Readback over an uncached mapping is expensive. Prefer invalidation
        // of a cached non-coherent type over a write-combined host aperture.
        if (flags & preferred & VK_MEMORY_PROPERTY_HOST_CACHED_BIT) score += 2;
        if (score > best_score) {
            best = i;
            best_score = score;
        }
    }
    if (best_score < 0) throw Error(VK_ERROR_FEATURE_NOT_PRESENT, "memory type selection");
    return best;
}

VkCommandBuffer Device::allocate_command(VkCommandPool pool) const {
    VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    info.commandPool = pool;
    info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    info.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    check(fn.AllocateCommandBuffers(handle, &info, &cmd), "vkAllocateCommandBuffers");
    if (set_loader_data) check(set_loader_data(handle, cmd), "set command buffer loader data");
    return cmd;
}

Buffer::Buffer(const Device& device, VkDeviceSize size, VkBufferUsageFlags usage,
               VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
    : d_(device) {
    try {
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        ci.size = size;
        ci.usage = usage;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        create_handle(d_.handle, d_.fn.CreateBuffer, ci, buffer_, "vkCreateBuffer");
        VkMemoryRequirements req{};
        d_.fn.GetBufferMemoryRequirements(d_.handle, buffer_, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = d_.memory_type(req.memoryTypeBits, required, preferred);
        create_handle(d_.handle, d_.fn.AllocateMemory, alloc, memory_, "allocate buffer memory");
        check(d_.fn.BindBufferMemory(d_.handle, buffer_, memory_, 0), "vkBindBufferMemory");
        if (required & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
            void* pointer = nullptr;
            check(d_.fn.MapMemory(d_.handle, memory_, 0, VK_WHOLE_SIZE, 0, &pointer), "vkMapMemory");
            mapped_ = {static_cast<std::byte*>(pointer), static_cast<std::size_t>(size)};
            coherent_ = (d_.memory.memoryTypes[alloc.memoryTypeIndex].propertyFlags &
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        }
    } catch (...) {
        destroy();
        throw;
    }
}

Buffer::~Buffer() { destroy(); }

void Buffer::destroy() noexcept {
    if (!mapped_.empty()) d_.fn.UnmapMemory(d_.handle, memory_);
    if (buffer_) d_.fn.DestroyBuffer(d_.handle, buffer_, nullptr);
    if (memory_) d_.fn.FreeMemory(d_.handle, memory_, nullptr);
}

void Buffer::flush() const {
    if (coherent_) return;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = memory_;
    range.size = VK_WHOLE_SIZE;
    check(d_.fn.FlushMappedMemoryRanges(d_.handle, 1, &range), "vkFlushMappedMemoryRanges");
}

void Buffer::invalidate() const {
    if (coherent_) return;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = memory_;
    range.size = VK_WHOLE_SIZE;
    check(d_.fn.InvalidateMappedMemoryRanges(d_.handle, 1, &range), "vkInvalidateMappedMemoryRanges");
}

Image::Image(const Device& device, const VkImageCreateInfo& create) : d_(device) {
    try {
        // Preserve the application's sRGB image format, but read code values
        // through a compatible UNORM sampled view when its format list permits.
        // This avoids a hardware decode and six million pow() calls per 1080p
        // frame. If a supplied view list excludes UNORM, use shader conversion.
        auto info = create;
        auto sampled = create.format;
        if (sampled == VK_FORMAT_B8G8R8A8_SRGB) sampled = VK_FORMAT_B8G8R8A8_UNORM;
        if (sampled == VK_FORMAT_R8G8B8A8_SRGB) sampled = VK_FORMAT_R8G8B8A8_UNORM;
        if (sampled != create.format) {
            for (auto* node = static_cast<const VkBaseInStructure*>(create.pNext); node; node = node->pNext) {
                if (node->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) continue;
                const auto* list = reinterpret_cast<const VkImageFormatListCreateInfo*>(node);
                if (list->viewFormatCount && std::none_of(list->pViewFormats,
                        list->pViewFormats + list->viewFormatCount,
                        [sampled](VkFormat format) { return format == sampled; }))
                    sampled = create.format;
            }
            if (sampled != create.format) info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        }
        VkImage temporary = VK_NULL_HANDLE;
        auto status = d_.fn.CreateImage(d_.handle, &info, nullptr, &temporary);
        if (status == VK_ERROR_FORMAT_NOT_SUPPORTED && create.flags != info.flags) {
            sampled = create.format;
            status = d_.fn.CreateImage(d_.handle, &create, nullptr, &temporary);
        }
        check(status, "vkCreateImage");
        image_ = temporary;
        decoded_srgb_ = sampled == VK_FORMAT_B8G8R8A8_SRGB || sampled == VK_FORMAT_R8G8B8A8_SRGB;
        VkMemoryRequirements req{};
        d_.fn.GetImageMemoryRequirements(d_.handle, image_, &req);
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = d_.memory_type(req.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        create_handle(d_.handle, d_.fn.AllocateMemory, alloc, memory_, "allocate image memory");
        check(d_.fn.BindImageMemory(d_.handle, image_, memory_, 0), "vkBindImageMemory");
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image_;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = sampled;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        create_handle(d_.handle, d_.fn.CreateImageView, view, view_, "vkCreateImageView");
    } catch (...) {
        destroy();
        throw;
    }
}

Image::~Image() { destroy(); }

void Image::destroy() noexcept {
    if (view_) d_.fn.DestroyImageView(d_.handle, view_, nullptr);
    if (image_) d_.fn.DestroyImage(d_.handle, image_, nullptr);
    if (memory_) d_.fn.FreeMemory(d_.handle, memory_, nullptr);
}

VkImageCreateInfo color_image_info(VkFormat format, VkExtent2D size, VkImageUsageFlags usage) {
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {size.width, size.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    return info;
}

void transition(const Device& d, VkCommandBuffer cmd, VkImage image,
                VkImageLayout before, VkImageLayout after,
                VkPipelineStageFlags source, VkPipelineStageFlags destination,
                VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = dst_access;
    barrier.oldLayout = before;
    barrier.newLayout = after;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    d.fn.CmdPipelineBarrier(cmd, source, destination, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

} // namespace laneone::vk
