#pragma once

#include "common/protocol.hpp"
#include "common/ring_buffer.hpp"

#include <cstdint>
#include <memory>
#include <stop_token>

namespace laneone::presenter {

struct Options {
    bool vsync = true;
    bool bypass = false;
};

struct Sample {
    double wait_ms = 0;
    double copy_ms = 0;
    double swap_ms = 0;
    double gpu_ms = -1;
};

// Owns one X connection and one GLX context, always used by the same thread.
class DisplaySession {
public:
    DisplaySession(const Config& config, Options options);
    ~DisplaySession();
    DisplaySession(const DisplaySession&) = delete;
    DisplaySession& operator=(const DisplaySession&) = delete;

    int connection() const;
    bool events();
    void configure(const Config& config);
    Sample present(const Frame& frame, std::stop_token stop);
private:
    struct State;
    std::unique_ptr<State> state_;
};

void install_x11_handler();

} // namespace laneone::presenter
