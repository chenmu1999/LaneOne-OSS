#pragma once

#include "bench.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>

namespace laneone::bench {

inline std::uint16_t pack565(RGB c) {
    return static_cast<std::uint16_t>(((c.r & 248u) << 8) | ((c.g & 252u) << 3) | (c.b >> 3));
}

inline RGB unpack565(std::uint16_t v) {
    const auto r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return {static_cast<std::uint8_t>((r << 3) | (r >> 2)),
            static_cast<std::uint8_t>((g << 2) | (g >> 4)),
            static_cast<std::uint8_t>((b << 3) | (b >> 2))};
}

// Minimal independent CPU source for the display-only benchmark. All indices
// are zero. Both mode 6 p-bits are one to keep the alpha channel opaque.
inline void solid(std::byte* dest, Codec codec, RGB c) {
    if (codec == Codec::bc1) {
        const std::uint32_t v = pack565(c);
        const std::uint32_t words[2]{v | (v << 16), 0};
        std::memcpy(dest, words, sizeof(words));
        return;
    }
    std::uint64_t lo = 0x40u;
    unsigned shift = 7;
    for (const auto channel : {c.r, c.g, c.b, std::uint8_t{255}}) {
        const std::uint64_t value = channel >> 1;
        lo |= (value | (value << 7)) << shift;
        shift += 14;
    }
    const std::uint64_t words[2]{lo | (std::uint64_t{1} << 63), 1};
    std::memcpy(dest, words, sizeof(words));
}

inline RGB decode(const std::byte* src, Codec codec, unsigned pixel) {
    if (pixel >= 16) throw std::invalid_argument("block index must be less than 16");
    if (codec == Codec::bc1) {
        std::uint16_t endpoints[2];
        std::uint32_t indices;
        std::memcpy(endpoints, src, 4);
        std::memcpy(&indices, src + 4, 4);
        const RGB c0 = unpack565(endpoints[0]), c1 = unpack565(endpoints[1]);
        const auto index = (indices >> (2 * pixel)) & 3u;
        const auto interpolate = [&](int a, int b) -> std::uint8_t {
            if (index == 0) return a;
            if (index == 1) return b;
            if (endpoints[0] <= endpoints[1]) return index == 2 ? (a + b) / 2 : 0;
            return index == 2 ? (2 * a + b) / 3 : (a + 2 * b) / 3;
        };
        return {interpolate(c0.r, c1.r), interpolate(c0.g, c1.g), interpolate(c0.b, c1.b)};
    }
    std::uint64_t words[2];
    std::memcpy(words, src, sizeof(words));
    if ((words[0] & 127) != 64) throw std::runtime_error("expected a BC7 mode 6 block");
    constexpr unsigned weights[]{0,4,9,13,17,21,26,30,34,38,43,47,51,55,60,64};
    const unsigned index = pixel ? (words[1] >> (4 * pixel)) & 15u : (words[1] >> 1) & 7u;
    const auto w = weights[index];
    const auto interpolate = [&](unsigned shift) -> std::uint8_t {
        auto a = (((words[0] >> shift) & 127) << 1) | (words[0] >> 63);
        auto b = (((words[0] >> (shift + 7)) & 127) << 1) | (words[1] & 1);
        return ((64 - w) * a + w * b + 32) >> 6;
    };
    return {interpolate(7), interpolate(21), interpolate(35)};
}

} // namespace laneone::bench
