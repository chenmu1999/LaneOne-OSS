#pragma once

#include "common/protocol.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace laneone::layer {

// Protected by the swapchain mutex, with a single serialized submission path.
// Image ownership is independent of the staging queue. In particular, a game
// may request four or more images while only three encodes can be in flight.
class ImageQueue {
public:
    explicit ImageQueue(std::uint32_t image_count)
        : images_(image_count, State::available) {
        assert(image_count > 0);
    }

    void retire() noexcept { retired_ = true; }
    bool retired() const noexcept { return retired_; }
    bool available() const noexcept {
        return !retired_ && std::find(images_.begin(), images_.end(), State::available) != images_.end();
    }
    bool acquired(std::uint32_t index) const noexcept {
        return index < images_.size() && images_[index] == State::acquired;
    }

    std::uint32_t acquire() noexcept {
        assert(!retired_);
        for (std::size_t n = 0; n < images_.size(); ++n) {
            const auto index = cursor_;
            cursor_ = cursor_ + 1 == images_.size() ? 0 : cursor_ + 1;
            if (images_[index] == State::available) {
                images_[index] = State::acquired;
                return index;
            }
        }
        assert(false && "acquire called with no available image");
        return 0;
    }

    // Failed semaphore submissions and ReleaseSwapchainImagesEXT both return
    // acquired images without submitting work. Never free a GPU-owned image.
    void release(std::span<const std::uint32_t> indices) noexcept {
        for (auto index : indices)
            if (acquired(index)) images_[index] = State::available;
    }

    bool empty() const noexcept { return !count_; }
    bool full() const noexcept { return count_ == slot_count; }
    std::uint32_t head() const noexcept { return head_; }

    // Completion increments head and decrements count together. This value
    // cannot change while the submitter records commands outside the lock.
    std::uint32_t tail() const noexcept { return (head_ + count_) % slot_count; }

    void submit(std::uint32_t index, std::uint32_t slot) noexcept {
        assert(acquired(index) && !full() && slot == tail());
        images_[index] = State::pending;
        slots_[slot] = index;
        ++count_;
    }

    void complete() noexcept {
        assert(!empty() && images_[slots_[head_]] == State::pending);
        images_[slots_[head_]] = State::available;
        head_ = (head_ + 1) % slot_count;
        --count_;
    }

private:
    enum class State : std::uint8_t { available, acquired, pending };
    std::vector<State> images_;
    std::uint32_t slots_[slot_count]{};
    std::uint32_t cursor_ = 0, head_ = 0, count_ = 0;
    bool retired_ = false;
};

} // namespace laneone::layer
