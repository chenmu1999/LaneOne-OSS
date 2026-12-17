#include "swapchain.hpp"

#include <algorithm>
#include <cassert>
#include <memory>
#include <vector>

namespace laneone::layer {
namespace {

struct Entry {
    std::shared_ptr<Swapchain> chain;
    Swapchain::Prepared prepared{};
    VkResult result = VK_SUCCESS;
};

VkResult report(const VkPresentInfoKHR& info, VkResult result) {
    if (info.pResults) std::fill_n(info.pResults, info.swapchainCount, result);
    return result;
}

VkResult present(const std::shared_ptr<DeviceState>& d, VkQueue handle, const VkPresentInfoKHR& info) {
    std::vector<Entry> entries(info.swapchainCount);
    std::uint32_t ours = 0;
    for (std::uint32_t i = 0; i < info.swapchainCount; ++i) {
        entries[i].chain = d->chain(info.pSwapchains[i]);
        if (entries[i].chain) ++ours;
    }
    if (!ours) return LO_NEXT(d, QueuePresentKHR)(handle, &info);
    // Never pass one of our tokens to a native ICD, or consume a binary
    // semaphore twice by splitting a mixed native/virtual presentation.
    if (ours != info.swapchainCount) return report(info, VK_ERROR_SURFACE_LOST_KHR);
    auto* queue = d->queue(handle);
    assert(queue && (queue->flags & VK_QUEUE_COMPUTE_BIT));

    const auto* ids = find_node<VkPresentIdKHR>(info.pNext, VK_STRUCTURE_TYPE_PRESENT_ID_KHR);
    const auto* fences = find_node<VkSwapchainPresentFenceInfoEXT>(
        info.pNext, VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT);

    std::vector<VkCommandBuffer> commands;
    commands.reserve(ours);
    std::vector<VkPipelineStageFlags> stages(info.waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    // Do not hold the Vulkan queue mutex while waiting for a free staging
    // slot. A different thread may be submitting the rendering that frees it.
    std::lock_guard batch_lock(d->present_mutex);
    VkResult overall = VK_SUCCESS;
    for (std::uint32_t i = 0; i < ours; ++i) {
        auto& entry = entries[i];
        const auto id = ids && ids->pPresentIds && i < ids->swapchainCount ? ids->pPresentIds[i] : 0;
        entry.result = entry.chain->prepare(info.pImageIndices[i], queue->family, id, entry.prepared);
        if (entry.result == VK_SUCCESS) commands.push_back(entry.prepared.command);
        else if (overall == VK_SUCCESS || entry.result == VK_ERROR_DEVICE_LOST ||
                 (overall == VK_ERROR_OUT_OF_DATE_KHR && entry.result == VK_ERROR_SURFACE_LOST_KHR))
            overall = entry.result;
    }

    // Finish all potentially throwing allocations *before* QueueSubmit. No
    // post-submit allocation may strand an in-flight descriptor or image.
    std::shared_ptr<Completion> done;
    if (!commands.empty()) done = std::make_shared<Completion>(*d);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.waitSemaphoreCount = info.waitSemaphoreCount;
    submit.pWaitSemaphores = info.pWaitSemaphores;
    submit.pWaitDstStageMask = stages.data();
    submit.commandBufferCount = static_cast<std::uint32_t>(commands.size());
    submit.pCommandBuffers = commands.data();

    std::lock_guard queue_lock(queue->mutex);
    const auto submitted = d->api.fn.QueueSubmit(handle, 1, &submit,
                                                 done ? done->handle() : VK_NULL_HANDLE);
    if (submitted != VK_SUCCESS) return report(info, submitted);
    for (std::uint32_t i = 0; i < ours; ++i) {
        auto& entry = entries[i];
        if (entry.result == VK_SUCCESS) {
            entry.chain->enqueue(entry.prepared, done);
            // The GPU has no further use for the application's image or
            // present semaphores after this batch. The CPU copies staging.
            if (fences && fences->pFences && i < fences->swapchainCount && fences->pFences[i]) {
                entry.result = d->api.fn.QueueSubmit(handle, 0, nullptr, fences->pFences[i]);
                if (entry.result != VK_SUCCESS) overall = entry.result;
            }
        } else {
            entry.chain->release(1, info.pImageIndices + i);
        }
        if (info.pResults) info.pResults[i] = entry.result;
    }
    return overall;
}

template<class F>
VkResult synchronized(const std::shared_ptr<DeviceState>& d, VkQueue handle, F&& action) {
    if (auto* queue = d->queue(handle)) {
        std::lock_guard lock(queue->mutex);
        return action();
    }
    // Protected queues cannot be used by the bridge and are never borrowed.
    return action();
}

} // namespace

VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    return guarded([&] { return present(device(queue), queue, *info); });
}

VkResult VKAPI_CALL QueueSubmit(VkQueue queue, std::uint32_t count, const VkSubmitInfo* submits,
                                VkFence fence) {
    auto d = device(queue);
    return synchronized(d, queue, [&] { return d->api.fn.QueueSubmit(queue, count, submits, fence); });
}

VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* submits,
                                 VkFence fence) {
    auto d = device(queue);
    auto next = d->submit2;
    if (!next) return VK_ERROR_EXTENSION_NOT_PRESENT;
    return synchronized(d, queue, [&] { return next(queue, count, submits, fence); });
}

VkResult VKAPI_CALL QueueSubmit2KHR(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* submits,
                                    VkFence fence) {
    return QueueSubmit2(queue, count, submits, fence);
}

VkResult VKAPI_CALL QueueBindSparse(VkQueue queue, std::uint32_t count,
                                    const VkBindSparseInfo* binds, VkFence fence) {
    auto d = device(queue);
    return synchronized(d, queue, [&] { return LO_NEXT(d, QueueBindSparse)(queue, count, binds, fence); });
}

VkResult VKAPI_CALL QueueWaitIdle(VkQueue queue) {
    auto d = device(queue);
    return synchronized(d, queue, [&] { return LO_NEXT(d, QueueWaitIdle)(queue); });
}

VkResult VKAPI_CALL DeviceWaitIdle(VkDevice handle) {
    return guarded([&] {
        auto d = device(handle);
        std::vector<std::unique_lock<std::mutex>> locks;
        locks.reserve(d->queues.size());
        for (auto& queue : d->queues) locks.emplace_back(queue->mutex);
        return LO_NEXT(d, DeviceWaitIdle)(handle);
    });
}

} // namespace laneone::layer
