#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>

namespace laneone {

// Linux, little endian. All offsets and lengths are identical on i386 and amd64.
// Each SOCK_SEQPACKET configuration message carries a memfd and an eventfd,
// in that order. A new generation replaces the entire mapping atomically.
inline constexpr std::uint32_t version = 1;
inline constexpr std::uint32_t slot_count = 3;
inline constexpr std::uint32_t max_dimension = 16384;
inline constexpr std::uint32_t max_frame_bytes = 128u * 1024u * 1024u;

enum class Codec : std::uint32_t { bc7 = 1, bc1 = 2 };
enum class Transfer : std::uint32_t { unorm = 0, srgb = 1 };
enum class Delivery : std::uint32_t { mailbox = 0, fifo = 1, immediate = 2 };

struct alignas(8) Config {
    std::uint32_t revision = version;
    std::uint32_t window = 0;     // XID, including on LP64 Xlib
    std::uint32_t generation = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Codec codec = Codec::bc7;
    Transfer transfer = Transfer::unorm;
    Delivery delivery = Delivery::mailbox;
    std::uint32_t bytes = 0;
    std::uint32_t padding = 0;
};

static_assert(std::endian::native == std::endian::little);
static_assert(std::is_standard_layout_v<Config> && std::is_trivially_copyable_v<Config>);
static_assert(sizeof(Config) == 40 && alignof(Config) == 8);
static_assert(offsetof(Config, codec) == 20 && offsetof(Config, bytes) == 32);

constexpr std::uint32_t blocks(std::uint32_t n) noexcept {
    return n / 4 + (n % 4 != 0);
}

constexpr std::uint32_t frame_size(std::uint32_t w, std::uint32_t h, Codec codec) noexcept {
    if (!w || !h || w > max_dimension || h > max_dimension ||
        (codec != Codec::bc7 && codec != Codec::bc1))
        return 0;
    const auto size = std::uint64_t{blocks(w)} * blocks(h) * (codec == Codec::bc7 ? 16 : 8);
    return size <= max_frame_bytes ? static_cast<std::uint32_t>(size) : 0;
}

constexpr bool valid(const Config& cfg) noexcept {
    return cfg.revision == version && cfg.window && cfg.generation && cfg.bytes &&
           cfg.bytes == frame_size(cfg.width, cfg.height, cfg.codec) &&
           (cfg.transfer == Transfer::unorm || cfg.transfer == Transfer::srgb) &&
           (cfg.delivery == Delivery::mailbox || cfg.delivery == Delivery::fifo ||
            cfg.delivery == Delivery::immediate);
}

inline Config make_config(std::uint32_t window, std::uint32_t generation,
                          std::uint32_t width, std::uint32_t height, Codec codec,
                          Transfer transfer, Delivery delivery = Delivery::mailbox) {
    Config cfg{};
    cfg.window = window;
    cfg.generation = generation;
    cfg.width = width;
    cfg.height = height;
    cfg.codec = codec;
    cfg.transfer = transfer;
    cfg.delivery = delivery;
    cfg.bytes = frame_size(width, height, codec);
    if (!valid(cfg))
        throw std::invalid_argument("invalid window, generation, dimensions or pixel format");
    return cfg;
}

} // namespace laneone
