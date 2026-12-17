#pragma once

#include "protocol.hpp"

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>

namespace laneone {

// Single producer, single consumer. Each owns a private slot. The third slot
// and its "unread" flag move together in one acquire/release exchange.
// A producer can replace an unread frame but can never write the front slot.
// The consumer keeps its current frame until its next successful take().
struct alignas(64) RingHeader {
    std::atomic<std::uint32_t> middle{1};
    // Only the 64-bit display process writes this feedback. Use three
    // lock-free 32-bit words so i386 readers need no process-local lock.
    std::atomic<std::uint32_t> feedback_epoch{0};
    std::atomic<std::uint32_t> id_low{0};
    std::atomic<std::uint32_t> id_high{0};
};

struct alignas(64) FrameHeader {
    std::uint64_t sequence = 0;
    std::uint64_t published_ns = 0; // CLOCK_MONOTONIC
    std::uint64_t present_id = 0;
};

static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<std::uint32_t>) == 4);
static_assert(sizeof(RingHeader) == 64 && alignof(RingHeader) == 64);
static_assert(offsetof(RingHeader, id_high) == 12);
static_assert(sizeof(FrameHeader) == 64 && offsetof(FrameHeader, published_ns) == 8);
static_assert(alignof(FrameHeader) == 64 && offsetof(FrameHeader, present_id) == 16);

inline constexpr std::uint32_t unread_bit = 4;
inline constexpr std::size_t stride(std::uint32_t bytes) noexcept {
    return sizeof(FrameHeader) + ((std::size_t{bytes} + 63) & ~std::size_t{63});
}

inline constexpr std::size_t mapping_size(const Config& cfg) noexcept {
    return sizeof(RingHeader) + slot_count * stride(cfg.bytes);
}

struct Frame {
    std::span<const std::byte> data;
    std::uint64_t sequence;
    std::uint64_t published_ns;
    std::uint64_t present_id;
};

class RingView {
public:
    static void initialize(void* base, const Config& cfg) noexcept {
        assert(base && reinterpret_cast<std::uintptr_t>(base) % alignof(RingHeader) == 0);
        std::construct_at(static_cast<RingHeader*>(base));
        for (std::uint32_t i = 0; i != slot_count; ++i)
            std::construct_at(reinterpret_cast<FrameHeader*>(
                static_cast<std::byte*>(base) + sizeof(RingHeader) + i * stride(cfg.bytes)));
    }

    RingView(void* base, const Config& cfg) noexcept
        : header_(static_cast<RingHeader*>(base)), bytes_(cfg.bytes) {
        assert(base && reinterpret_cast<std::uintptr_t>(base) % alignof(RingHeader) == 0);
    }

    RingView(const RingView&) = delete;
    RingView& operator=(const RingView&) = delete;
    RingView(RingView&&) = default;
    RingView& operator=(RingView&&) = default;

    bool pending() const noexcept {
        return (header_->middle.load(std::memory_order_acquire) & unread_bit) != 0;
    }

    // A dead presenter can leave an odd stamp. Return zero and let the caller
    // check for disconnect instead of spinning forever on a stale mapping.
    std::uint64_t displayed_id() const noexcept {
        const auto stamp = header_->feedback_epoch.load();
        if (stamp & 1u) return 0;
        const auto lo = header_->id_low.load();
        const auto hi = header_->id_high.load();
        if (stamp != header_->feedback_epoch.load()) return 0;
        return (std::uint64_t{hi} << 32) | lo;
    }

protected:
    void acknowledge(std::uint64_t id) noexcept {
        if (!id) return;
        header_->feedback_epoch.fetch_add(1);
        header_->id_low.store(static_cast<std::uint32_t>(id));
        header_->id_high.store(static_cast<std::uint32_t>(id >> 32));
        header_->feedback_epoch.fetch_add(1);
    }

    FrameHeader& meta(std::uint32_t index) const noexcept {
        auto* p = reinterpret_cast<std::byte*>(header_) + sizeof(RingHeader);
        return *reinterpret_cast<FrameHeader*>(p + index * stride(bytes_));
    }

    std::span<std::byte> payload(std::uint32_t index) const noexcept {
        return {reinterpret_cast<std::byte*>(&meta(index)) + sizeof(FrameHeader), bytes_};
    }

    std::uint32_t exchange(std::uint32_t next) noexcept {
        const auto old = header_->middle.exchange(next, std::memory_order_acq_rel);
        assert((old & ~unread_bit) < slot_count);
        return old;
    }

private:
    RingHeader* header_;
    std::uint32_t bytes_;
};

class Writer final : public RingView {
public:
    using RingView::RingView;
    std::span<std::byte> writable() const noexcept { return payload(back_); }

    // Returns true if an older, unread frame was superseded.
    bool publish(std::uint64_t sequence, std::uint64_t timestamp, std::uint64_t present_id = 0) {
        auto& m = meta(back_);
        m.sequence = sequence;
        m.published_ns = timestamp;
        m.present_id = present_id;
        const auto old = exchange(back_ | unread_bit);
        back_ = old & ~unread_bit;
        return (old & unread_bit) != 0;
    }

private:
    std::uint32_t back_ = 2;
};

class Reader final : public RingView {
public:
    using RingView::RingView;
    using RingView::acknowledge;

    std::optional<Frame> take() {
        if (!pending())
            return std::nullopt;
        front_ = exchange(front_) & ~unread_bit;
        const auto& m = meta(front_);
        return Frame{payload(front_), m.sequence, m.published_ns, m.present_id};
    }

private:
    std::uint32_t front_ = 0;
};

} // namespace laneone
