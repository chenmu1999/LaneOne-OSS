#pragma once

#include "common/protocol.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace laneone::bench {

struct Options {
    std::uint32_t width = 1920, height = 1080;
    std::uint32_t frames = 1200, fps = 0;
    Codec codec = Codec::bc7;
    Transfer transfer = Transfer::unorm;
    Delivery delivery = Delivery::fifo;
    bool headless = false, bgra = false, verify = false, help = false;
    std::string gpu;
};

Options parse(int argc, char** argv, bool encoder);

class TestWindow {
public:
    TestWindow(const Options& options, const char* title);
    ~TestWindow();
    TestWindow(const TestWindow&) = delete;
    TestWindow& operator=(const TestWindow&) = delete;
    bool pump();
    Config config() const;
private:
    struct State;
    std::unique_ptr<State> state_;
};

class Pacer {
public:
    explicit Pacer(std::uint32_t fps);
    void tick();
    double rate() const;
private:
    std::uint64_t start_;
    std::uint64_t count_ = 0;
    std::uint32_t fps_;
};

struct RGB { std::uint8_t r, g, b; };
RGB pattern(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h);

} // namespace laneone::bench
