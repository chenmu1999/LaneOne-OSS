#pragma once

#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <ctime>

namespace laneone {

enum class Level { error, warn, info, debug };

inline Level log_level() noexcept {
    static const Level level = [] {
        const char* value = std::getenv("LANEONE_LOG");
        if (value && std::strcmp(value, "error") == 0) return Level::error;
        if (value && std::strcmp(value, "warn") == 0) return Level::warn;
        if (value && std::strcmp(value, "debug") == 0) return Level::debug;
        return Level::info;
    }();
    return level;
}

template<class... Args>
void log(Level level, const char* format, Args... args) noexcept {
    if (level > log_level()) return;
    constexpr const char* names[]{"error", "warn", "info", "debug"};
    char message[1024];
    if constexpr (sizeof...(args) == 0)
        std::snprintf(message, sizeof(message), "%s", format);
    else
        std::snprintf(message, sizeof(message), format, args...);
    std::fprintf(stderr, "[laneone/%s] %s\n", names[static_cast<int>(level)], message);
}

inline std::uint64_t monotonic_ns() noexcept {
    timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000000000ull + ts.tv_nsec;
}

} // namespace laneone
