#include "swapchain.hpp"

#include <algorithm>
#include <vector>

namespace laneone::layer {
namespace {

// Ordinary device-local images are not WSI images. Keep PRESENT_SRC_KHR at
// the application boundary and use GENERAL on both sides of our compute pass.
// Only copy a barrier array when it contains an actual virtual image transition.
VkImageLayout translate(VkImageLayout layout) noexcept {
    return layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ? VK_IMAGE_LAYOUT_GENERAL : layout;
}

bool virtual_image(DeviceState& d, VkImage image) {
    std::shared_lock lock(d.mutex);
    for (const auto& entry : d.chains)
        if (entry.second->owns(image)) return true;
    return false;
}

template<class Barrier>
const Barrier* rewrite(DeviceState& d, std::uint32_t count, const Barrier* src,
                       std::vector<Barrier>& storage) {
    for (std::uint32_t i = 0; i < count; ++i) {
        if (src[i].oldLayout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
            src[i].newLayout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) continue;
        if (!virtual_image(d, src[i].image)) continue;
        if (storage.empty()) storage.assign(src, src + count);
        storage[i].oldLayout = translate(src[i].oldLayout);
        storage[i].newLayout = translate(src[i].newLayout);
    }
    return storage.empty() ? src : storage.data();
}

template<class F>
void barrier2(VkCommandBuffer cmd, const VkDependencyInfo* info, DeviceState& d, F next) {
    auto copy = *info;
    std::vector<VkImageMemoryBarrier2> images;
    copy.pImageMemoryBarriers = rewrite(d, info->imageMemoryBarrierCount,
                                        info->pImageMemoryBarriers, images);
    next(cmd, &copy);
}

template<class F>
void wait_events2(VkCommandBuffer cmd, std::uint32_t count, const VkEvent* events,
                  const VkDependencyInfo* infos, DeviceState& d, F next) {
    std::vector<VkDependencyInfo> copies;
    std::vector<std::vector<VkImageMemoryBarrier2>> images;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (!infos[i].imageMemoryBarrierCount) continue;
        if (copies.empty()) {
            copies.assign(infos, infos + count);
            images.resize(count);
        }
        copies[i].pImageMemoryBarriers = rewrite(d, infos[i].imageMemoryBarrierCount,
                                                 infos[i].pImageMemoryBarriers, images[i]);
    }
    next(cmd, count, events, copies.empty() ? infos : copies.data());
}

template<class Info, class F>
VkResult render_pass(DeviceState& d, const Info* info, const VkAllocationCallbacks* alloc,
                     VkRenderPass* out, F next) {
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return guarded([&] {
        // A render pass is created before framebuffer images are known.
        // In an X11 session, all PRESENT attachments refer to virtual WSI.
        using Attachment = std::remove_cvref_t<decltype(*info->pAttachments)>;
        Info copy = *info;
        std::vector<Attachment> attachments;
        for (std::uint32_t i = 0; i < info->attachmentCount; ++i) {
            const auto& a = info->pAttachments[i];
            if (a.initialLayout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR &&
                a.finalLayout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) continue;
            if (attachments.empty()) {
                std::shared_lock lock(d.instance->mutex);
                if (d.instance->surfaces.empty()) break;
                attachments.assign(info->pAttachments, info->pAttachments + info->attachmentCount);
                copy.pAttachments = attachments.data();
            }
            attachments[i].initialLayout = translate(a.initialLayout);
            attachments[i].finalLayout = translate(a.finalLayout);
        }
        return next(d.api.handle, &copy, alloc, out);
    });
}

} // namespace

void VKAPI_CALL CmdPipelineBarrier(VkCommandBuffer cmd, VkPipelineStageFlags src,
                                    VkPipelineStageFlags dst, VkDependencyFlags flags,
                                    std::uint32_t memory_count, const VkMemoryBarrier* memory,
                                    std::uint32_t buffer_count, const VkBufferMemoryBarrier* buffers,
                                    std::uint32_t image_count, const VkImageMemoryBarrier* images) {
    auto d = device(cmd);
    std::vector<VkImageMemoryBarrier> storage;
    images = rewrite(*d, image_count, images, storage);
    d->api.fn.CmdPipelineBarrier(cmd, src, dst, flags, memory_count, memory,
                                 buffer_count, buffers, image_count, images);
}

void VKAPI_CALL CmdPipelineBarrier2(VkCommandBuffer cmd, const VkDependencyInfo* info) {
    auto d = device(cmd);
    barrier2(cmd, info, *d, d->barrier2);
}

void VKAPI_CALL CmdPipelineBarrier2KHR(VkCommandBuffer cmd, const VkDependencyInfo* info) {
    CmdPipelineBarrier2(cmd, info);
}

void VKAPI_CALL CmdWaitEvents(VkCommandBuffer cmd, std::uint32_t count, const VkEvent* events,
                               VkPipelineStageFlags src, VkPipelineStageFlags dst,
                               std::uint32_t memory_count, const VkMemoryBarrier* memory,
                               std::uint32_t buffer_count, const VkBufferMemoryBarrier* buffers,
                               std::uint32_t image_count, const VkImageMemoryBarrier* images) {
    auto d = device(cmd);
    std::vector<VkImageMemoryBarrier> storage;
    images = rewrite(*d, image_count, images, storage);
    d->wait_events(cmd, count, events, src, dst, memory_count, memory,
                   buffer_count, buffers, image_count, images);
}

void VKAPI_CALL CmdWaitEvents2(VkCommandBuffer cmd, std::uint32_t count, const VkEvent* events,
                                const VkDependencyInfo* infos) {
    auto d = device(cmd);
    wait_events2(cmd, count, events, infos, *d, d->wait_events2);
}

void VKAPI_CALL CmdWaitEvents2KHR(VkCommandBuffer cmd, std::uint32_t count, const VkEvent* events,
                                   const VkDependencyInfo* infos) {
    CmdWaitEvents2(cmd, count, events, infos);
}

VkResult VKAPI_CALL CreateRenderPass(VkDevice dev, const VkRenderPassCreateInfo* info,
                                      const VkAllocationCallbacks* alloc, VkRenderPass* out) {
    auto d = device(dev);
    return render_pass(*d, info, alloc, out, LO_NEXT(d, CreateRenderPass));
}

VkResult VKAPI_CALL CreateRenderPass2(VkDevice dev, const VkRenderPassCreateInfo2* info,
                                       const VkAllocationCallbacks* alloc, VkRenderPass* out) {
    auto d = device(dev);
    return render_pass(*d, info, alloc, out, LO_NEXT(d, CreateRenderPass2));
}

VkResult VKAPI_CALL CreateRenderPass2KHR(VkDevice dev, const VkRenderPassCreateInfo2* info,
                                          const VkAllocationCallbacks* alloc, VkRenderPass* out) {
    auto d = device(dev);
    return render_pass(*d, info, alloc, out, LO_NEXT(d, CreateRenderPass2KHR));
}

} // namespace laneone::layer
