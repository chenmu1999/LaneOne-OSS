#pragma once

#include "layer.hpp"
#include "image_queue.hpp"
#include "common/stream.hpp"
#include "encoder/encoder.hpp"

#include <condition_variable>
#include <thread>

namespace laneone::layer {

// One completion can cover several swapchains from a single QueuePresent.
// Its fence stays alive until every corresponding readback has finished.
class Completion {
public:
    explicit Completion(DeviceState& d);
    ~Completion();
    Completion(const Completion&) = delete;
    Completion& operator=(const Completion&) = delete;
    VkFence handle() const noexcept { return handle_; }
    VkResult wait() const noexcept;
private:
    DeviceState& device_;
    VkFence handle_ = VK_NULL_HANDLE;
};

class Swapchain {
public:
    struct Prepared {
        VkCommandBuffer command = VK_NULL_HANDLE;
        std::uint32_t slot = 0;
        std::uint32_t image = 0;
        std::uint64_t present_id = 0;
    };
    Swapchain(DeviceState& device, std::shared_ptr<Surface> target,
              const VkSwapchainCreateInfoKHR& info, const Config& cfg);
    ~Swapchain();
    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;

    VkResult status();
    VkResult images(std::uint32_t* count, VkImage* result) const;
    bool owns(VkImage image) const noexcept {
        for (const auto& item : images_)
            if (item->handle() == image) return true;
        return false;
    }
    VkResult acquire(std::uint64_t timeout, VkSemaphore semaphore, VkFence fence, std::uint32_t* out);
    VkResult release(std::uint32_t count, const std::uint32_t* indices);
    VkResult wait_displayed(std::uint64_t id, std::uint64_t timeout);
    void retire();
    // Called under DeviceState::present_mutex. Recording does not change
    // ownership, so a failed batch can be abandoned before QueueSubmit.
    VkResult prepare(std::uint32_t index, std::uint32_t family, std::uint64_t id, Prepared& out);
    void enqueue(const Prepared& prepared, const std::shared_ptr<Completion>& done) noexcept;
private:
    struct Pending {
        Prepared prepared;
        std::shared_ptr<Completion> done;
    };
    void reclaim(std::stop_token stop) noexcept;

    DeviceState& device_;
    std::shared_ptr<Surface> surface_;
    Config config_;
    Producer producer_;
    vk::Encoder encoder_;
    std::vector<std::unique_ptr<vk::Image>> images_;
    ImageQueue images_state_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    VkResult error_ = VK_SUCCESS;
    std::array<Pending, slot_count> jobs_{};
    std::jthread worker_;
};

} // namespace laneone::layer
