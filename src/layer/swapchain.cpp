#include "swapchain.hpp"

#include <chrono>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <string_view>

namespace laneone::layer {
namespace {

using Clock = std::chrono::steady_clock;

Clock::time_point deadline(std::uint64_t ns) {
    const auto now = Clock::now();
    const auto limit = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::time_point::max() - now);
    if (ns >= static_cast<std::uint64_t>(limit.count())) return Clock::time_point::max();
    return now + std::chrono::nanoseconds(ns);
}

Codec selected_codec() {
    if (const auto* codec = std::getenv("LANEONE_CODEC")) {
        if (std::string_view(codec) == "bc1") return Codec::bc1;
        if (std::string_view(codec) != "bc7")
            throw vk::Error(VK_ERROR_INITIALIZATION_FAILED, "LANEONE_CODEC must be bc1 or bc7");
    }
    return Codec::bc7;
}

Config configuration(Surface& surface, const VkSwapchainCreateInfoKHR& info) {
    Delivery delivery;
    switch (info.presentMode) {
    case VK_PRESENT_MODE_FIFO_KHR: delivery = Delivery::fifo; break;
    case VK_PRESENT_MODE_IMMEDIATE_KHR: delivery = Delivery::immediate; break;
    case VK_PRESENT_MODE_MAILBOX_KHR: delivery = Delivery::mailbox; break;
    default: throw vk::Error(VK_ERROR_INITIALIZATION_FAILED, "unsupported presentation mode");
    }
    const auto srgb = info.imageFormat == VK_FORMAT_R8G8B8A8_SRGB ||
                      info.imageFormat == VK_FORMAT_B8G8R8A8_SRGB;
    return make_config(surface.window, ++surface.generation,
                       info.imageExtent.width, info.imageExtent.height,
                       selected_codec(), srgb ? Transfer::srgb : Transfer::unorm, delivery);
}

} // namespace

VkFence DeviceState::borrow_fence() {
    VkFence fence = VK_NULL_HANDLE;
    {
        std::lock_guard lock(fence_mutex);
        if (idle_count) fence = idle_fences[--idle_count];
    }
    if (fence) {
        const auto result = api.fn.ResetFences(api.handle, 1, &fence);
        if (result == VK_SUCCESS) return fence;
        api.fn.DestroyFence(api.handle, fence, nullptr);
        throw vk::Error(result, "reset presentation fence");
    }
    VkFenceCreateInfo create{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vk::check(api.fn.CreateFence(api.handle, &create, nullptr, &fence), "vkCreateFence");
    return fence;
}

void DeviceState::recycle_fence(VkFence fence) noexcept {
    {
        std::lock_guard lock(fence_mutex);
        if (idle_count < idle_fences.size()) {
            idle_fences[idle_count++] = fence;
            return;
        }
    }
    api.fn.DestroyFence(api.handle, fence, nullptr);
}

void DeviceState::destroy_idle_fences() noexcept {
    // All swapchain workers are joined before this point.
    while (idle_count) api.fn.DestroyFence(api.handle, idle_fences[--idle_count], nullptr);
}

Completion::Completion(DeviceState& d) : device_(d), handle_(d.borrow_fence()) {}

Completion::~Completion() {
    // Only the final shared owner reaches here. No other worker can still be
    // inside WaitForFences, even for a multi-window submission.
    device_.recycle_fence(handle_);
}

VkResult Completion::wait() const noexcept {
    return device_.api.fn.WaitForFences(device_.api.handle, 1, &handle_, VK_TRUE, UINT64_MAX);
}

Swapchain::Swapchain(DeviceState& device, std::shared_ptr<Surface> target,
                     const VkSwapchainCreateInfoKHR& info, const Config& cfg)
    : device_(device), surface_(std::move(target)), config_(cfg), producer_(config_),
      encoder_(device.api, config_),
      images_state_(std::clamp(info.minImageCount, min_images, max_images)) {
    const auto image_count = std::clamp(info.minImageCount, min_images, max_images);
    auto create = vk::color_image_info(info.imageFormat, info.imageExtent,
                                       info.imageUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    create.sharingMode = info.imageSharingMode;
    create.queueFamilyIndexCount = info.queueFamilyIndexCount;
    create.pQueueFamilyIndices = info.pQueueFamilyIndices;
    VkImageFormatListCreateInfo formats_list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    if (info.flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
        create.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        if (const auto* list = find_node<VkImageFormatListCreateInfo>(
                info.pNext, VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)) {
            formats_list.viewFormatCount = list->viewFormatCount;
            formats_list.pViewFormats = list->pViewFormats;
            create.pNext = &formats_list;
        }
    }
    images_.reserve(image_count);
    for (std::uint32_t i = 0; i < image_count; ++i)
        images_.emplace_back(std::make_unique<vk::Image>(device.api, create));
    worker_ = std::jthread([this](std::stop_token stop) { reclaim(stop); });
    log(Level::info, "swapchain 0x%x generation %u: %ux%u, %u images, %s, %s", cfg.window,
        cfg.generation, cfg.width, cfg.height, image_count,
        cfg.codec == Codec::bc7 ? "BC7" : "BC1", cfg.transfer == Transfer::srgb ? "sRGB" : "UNORM");
}

Swapchain::~Swapchain() {
    // Wake both idle and FIFO-blocked workers. In-flight Vulkan work is still
    // drained before destroying descriptors, command pools and images.
    {
        std::lock_guard lock(mutex_);
        worker_.request_stop();
    }
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void Swapchain::retire() {
    {
        std::lock_guard lock(mutex_);
        images_state_.retire();
    }
    changed_.notify_all();
}

VkResult Swapchain::status() {
    {
        std::lock_guard lock(mutex_);
        if (error_ != VK_SUCCESS) return error_;
        if (images_state_.retired()) return VK_ERROR_OUT_OF_DATE_KHR;
    }
    if (!producer_.alive()) return VK_ERROR_SURFACE_LOST_KHR;
    auto extent = surface_->extent();
    if (!extent) return VK_ERROR_SURFACE_LOST_KHR;
    if (extent->width != config_.width || extent->height != config_.height) {
        retire();
        return VK_ERROR_OUT_OF_DATE_KHR;
    }
    return VK_SUCCESS;
}

VkResult Swapchain::images(std::uint32_t* count, VkImage* result) const {
    const auto total = static_cast<std::uint32_t>(images_.size());
    if (!result) {
        *count = total;
        return VK_SUCCESS;
    }
    *count = std::min(*count, total);
    for (std::uint32_t i = 0; i < *count; ++i) result[i] = images_[i]->handle();
    return *count < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult Swapchain::acquire(std::uint64_t timeout, VkSemaphore semaphore, VkFence fence,
                            std::uint32_t* out) {
    const auto until = deadline(timeout);
    if (const auto result = status(); result != VK_SUCCESS) return result;
    std::unique_lock lock(mutex_);
    auto available = [&] {
        return images_state_.retired() || error_ != VK_SUCCESS || images_state_.available();
    };
    if (!available() && !timeout) return VK_NOT_READY;
    if (until == Clock::time_point::max()) changed_.wait(lock, available);
    else if (!changed_.wait_until(lock, until, available)) return VK_TIMEOUT;
    if (images_state_.retired()) return VK_ERROR_OUT_OF_DATE_KHR;
    if (error_ != VK_SUCCESS) return error_;
    const auto index = images_state_.acquire();
    lock.unlock();

    // A queue submit is required to signal binary semaphores. An empty
    // command list also satisfies the optional host fence, including when
    // both objects are supplied in a single AcquireNextImage call.
    VkSubmitInfo signal{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    if (semaphore) {
        signal.signalSemaphoreCount = 1;
        signal.pSignalSemaphores = &semaphore;
    }
    auto& queue = *device_.signal_queue;
    VkResult result;
    {
        std::lock_guard queue_lock(queue.mutex);
        result = device_.api.fn.QueueSubmit(queue.handle, 1, &signal, fence);
    }
    if (result != VK_SUCCESS) {
        release(1, &index);
        return result;
    }
    *out = index;
    return VK_SUCCESS;
}

VkResult Swapchain::release(std::uint32_t count, const std::uint32_t* indices) {
    {
        std::lock_guard lock(mutex_);
        images_state_.release({indices, count});
    }
    changed_.notify_all();
    return VK_SUCCESS;
}

VkResult Swapchain::wait_displayed(std::uint64_t id, std::uint64_t timeout) {
    const auto until = deadline(timeout);
    std::unique_lock lock(mutex_);
    for (;;) {
        if (producer_.displayed_id() >= id) return VK_SUCCESS;
        if (error_ != VK_SUCCESS) return error_;
        if (!producer_.alive()) return VK_ERROR_SURFACE_LOST_KHR;
        if (images_state_.retired()) return VK_ERROR_OUT_OF_DATE_KHR;
        const auto now = Clock::now();
        if (now >= until) return VK_TIMEOUT;
        // The display process updates the shared receipt after glXSwapBuffers.
        changed_.wait_until(lock, std::min(until, now + std::chrono::milliseconds(1)));
    }
}

VkResult Swapchain::prepare(std::uint32_t index, std::uint32_t family, std::uint64_t id,
                            Prepared& out) {
    std::unique_lock lock(mutex_);
    if (error_ != VK_SUCCESS) return error_;
    if (!images_state_.acquired(index)) return VK_ERROR_OUT_OF_DATE_KHR;
    changed_.wait(lock, [&] { return !images_state_.full() || error_ != VK_SUCCESS; });
    if (error_ != VK_SUCCESS) return error_;
    const auto slot = images_state_.tail();
    lock.unlock();
    auto cmd = encoder_.record(slot, *images_[index], family, VK_IMAGE_LAYOUT_GENERAL);
    out = {cmd, slot, index, id};
    return VK_SUCCESS;
}

void Swapchain::enqueue(const Prepared& prepared, const std::shared_ptr<Completion>& done) noexcept {
    {
        std::lock_guard lock(mutex_);
        images_state_.submit(prepared.image, prepared.slot);
        jobs_[prepared.slot] = {prepared, done};
    }
    changed_.notify_all();
}

void Swapchain::reclaim(std::stop_token stop) noexcept {
    for (;;) {
        std::unique_lock lock(mutex_);
        changed_.wait(lock, [&] { return !images_state_.empty() || stop.stop_requested(); });
        if (images_state_.empty()) return;
        auto job = std::move(jobs_[images_state_.head()]);
        const bool healthy = error_ == VK_SUCCESS;
        lock.unlock();

        auto result = job.done->wait();
        if (result == VK_SUCCESS && healthy && !stop.stop_requested()) {
            try {
                const auto frame = encoder_.readback(job.prepared.slot);
                producer_.push(frame, stop, job.prepared.present_id);
            } catch (const vk::Error& error) {
                log(Level::error, "readback failed: %s", error.what());
                result = error.result;
            } catch (const std::exception& error) {
                log(Level::warn, "stream lost: %s", error.what());
                result = VK_ERROR_SURFACE_LOST_KHR;
            } catch (...) {
                result = VK_ERROR_UNKNOWN;
            }
        }
        lock.lock();
        if (result != VK_SUCCESS && error_ == VK_SUCCESS) error_ = result;
        images_state_.complete();
        lock.unlock();
        changed_.notify_all();
    }
}

VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice handle, const VkSwapchainCreateInfoKHR* info,
                                        const VkAllocationCallbacks* alloc, VkSwapchainKHR* out) {
    return guarded([&] {
        auto d = device(handle);
        auto target = d->instance->surface(info->surface);
        if (!target) return LO_NEXT(d, CreateSwapchainKHR)(handle, info, alloc, out);
        if (info->oldSwapchain) {
            if (auto old = d->chain(info->oldSwapchain)) old->retire();
        }
        if (!d->signal_queue) return VK_ERROR_INITIALIZATION_FAILED;
        const auto cfg = configuration(*target, *info);
        auto chain = std::make_shared<Swapchain>(*d, std::move(target), *info, cfg);
        auto key = token<VkSwapchainKHR>(chain.get());
        std::unique_lock lock(d->mutex);
        d->chains.emplace(key, std::move(chain));
        *out = key;
        return VK_SUCCESS;
    });
}

void VKAPI_CALL DestroySwapchainKHR(VkDevice handle, VkSwapchainKHR key, const VkAllocationCallbacks* alloc) {
    if (!key) return;
    auto d = device(handle);
    std::shared_ptr<Swapchain> chain;
    {
        std::unique_lock lock(d->mutex);
        auto node = d->chains.extract(key);
        if (node) chain = std::move(node.mapped());
    }
    if (!chain) LO_NEXT(d, DestroySwapchainKHR)(handle, key, alloc);
}

VkResult VKAPI_CALL GetSwapchainImagesKHR(VkDevice handle, VkSwapchainKHR key, std::uint32_t* count,
                                           VkImage* out) {
    auto d = device(handle);
    if (auto chain = d->chain(key)) return chain->images(count, out);
    return LO_NEXT(d, GetSwapchainImagesKHR)(handle, key, count, out);
}

VkResult VKAPI_CALL AcquireNextImageKHR(VkDevice handle, VkSwapchainKHR key, std::uint64_t timeout,
                                        VkSemaphore semaphore, VkFence fence, std::uint32_t* index) {
    auto d = device(handle);
    if (auto chain = d->chain(key)) return chain->acquire(timeout, semaphore, fence, index);
    return LO_NEXT(d, AcquireNextImageKHR)(handle, key, timeout, semaphore, fence, index);
}

VkResult VKAPI_CALL AcquireNextImage2KHR(VkDevice handle, const VkAcquireNextImageInfoKHR* info,
                                         std::uint32_t* index) {
    auto d = device(handle);
    if (auto chain = d->chain(info->swapchain))
        return chain->acquire(info->timeout, info->semaphore, info->fence, index);
    return LO_NEXT(d, AcquireNextImage2KHR)(handle, info, index);
}

VkResult VKAPI_CALL GetSwapchainStatusKHR(VkDevice handle, VkSwapchainKHR key) {
    auto d = device(handle);
    if (auto chain = d->chain(key)) return chain->status();
    auto next = LO_NEXT(d, GetSwapchainStatusKHR);
    return next ? next(handle, key) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL ReleaseSwapchainImagesEXT(VkDevice handle, const VkReleaseSwapchainImagesInfoEXT* info) {
    auto d = device(handle);
    if (auto chain = d->chain(info->swapchain))
        return chain->release(info->imageIndexCount, info->pImageIndices);
    auto next = LO_NEXT(d, ReleaseSwapchainImagesEXT);
    return next ? next(handle, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL WaitForPresentKHR(VkDevice handle, VkSwapchainKHR key, std::uint64_t id,
                                      std::uint64_t timeout) {
    auto d = device(handle);
    if (auto chain = d->chain(key)) return chain->wait_displayed(id, timeout);
    auto next = LO_NEXT(d, WaitForPresentKHR);
    return next ? next(handle, key, id, timeout) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

void VKAPI_CALL SetHdrMetadataEXT(VkDevice dev, std::uint32_t count, const VkSwapchainKHR* keys,
                                  const VkHdrMetadataEXT* metadata) {
    auto d = device(dev);
    auto next = LO_NEXT(d, SetHdrMetadataEXT);
    if (!next) return;
    for (std::uint32_t i = 0; i < count; ++i)
        if (!d->chain(keys[i])) next(dev, 1, keys + i, metadata + i);
}

} // namespace laneone::layer
