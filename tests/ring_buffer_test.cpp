#include "common/ring_buffer.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

using namespace laneone;

namespace {
void check(bool condition, const char* what) {
    if (!condition) throw std::runtime_error(what);
}

constexpr Config cfg{version, 42, 1, 31, 17, Codec::bc7, Transfer::srgb,
                     Delivery::mailbox, frame_size(31, 17, Codec::bc7)};
static_assert(valid(cfg) && cfg.bytes == 640);
static_assert(frame_size(1920, 1080, Codec::bc7) == 2073600);
static_assert(frame_size(1920, 1080, Codec::bc1) == 1036800);

void feedback_interrupted() {
    alignas(64) std::array<std::byte, mapping_size(cfg)> bytes{};
    RingView::initialize(bytes.data(), cfg);
    Reader reader(bytes.data(), cfg);
    auto* header = reinterpret_cast<RingHeader*>(bytes.data());
    header->feedback_epoch.store(1);
    header->id_low.store(17);
    check(reader.displayed_id() == 0, "interrupted presentation feedback was accepted");
}

void put(Writer& w, std::uint64_t sequence) {
    auto bytes = w.writable();
    for (std::size_t i = 0; i < bytes.size(); i += sizeof(sequence)) {
        const auto pattern = (sequence << 16) ^ i;
        std::memcpy(bytes.data() + i, &pattern, sizeof(pattern));
    }
}

void verify(const Frame& frame) {
    check(frame.data.size() == cfg.bytes, "wrong payload size");
    check(frame.published_ns == frame.sequence * 7, "torn metadata");
    for (std::size_t i = 0; i < frame.data.size(); i += 8) {
        std::uint64_t actual;
        std::memcpy(&actual, frame.data.data() + i, sizeof(actual));
        check(actual == ((frame.sequence << 16) ^ i), "reader slot overwritten");
    }
}

void exercise() {
    alignas(64) std::array<std::byte, mapping_size(cfg)> memory{};
    RingView::initialize(memory.data(), cfg);
    Writer w(memory.data(), cfg);
    Reader r(memory.data(), cfg);
    check(!r.take(), "new ring is not empty");
    put(w, 1);
    check(!w.publish(1, 7), "first frame counted as a drop");
    const auto held = r.take();
    check(held && held->sequence == 1, "missing first frame");
    for (unsigned i = 2; i <= 100; ++i) {
        put(w, i);
        check(w.publish(i, i * 7) == (i != 2), "incorrect overwrite indication");
        verify(*held);
    }
    const auto last = r.take();
    check(last && last->sequence == 100 && !r.take(), "latest frame was not selected");
    verify(*last);

    constexpr std::uint64_t end = 1000100;
    std::uint64_t drops = 0;
    std::atomic<bool> done{};
    std::jthread producer([&] {
        for (std::uint64_t n = 101; n <= end; ++n) {
            put(w, n);
            drops += w.publish(n, n * 7);
            if ((n % 997) == 0) std::this_thread::yield();
        }
        done.store(true, std::memory_order_release);
    });
    std::uint64_t received = 0, previous = 100;
    while (!done.load(std::memory_order_acquire) || r.pending()) {
        if (auto frame = r.take()) {
            check(frame->sequence > previous, "duplicate or out-of-order frame");
            previous = frame->sequence;
            verify(*frame);
            if (++received % 19 == 0) {
                std::this_thread::yield();
                verify(*frame);
            }
        } else {
            std::this_thread::yield();
        }
    }
    producer.join();
    check(previous == end && received + drops == end - 100, "frame accounting mismatch");
    std::printf("ring: %llu received, %llu superseded\n",
                static_cast<unsigned long long>(received), static_cast<unsigned long long>(drops));
}
} // namespace

int main() {
    try {
        feedback_interrupted();
        exercise();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
