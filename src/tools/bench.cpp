#include "bench.hpp"
#include "common/log.hpp"

#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <ctime>
#include <stdexcept>
#include <string_view>

namespace laneone::bench {
namespace {

std::uint32_t number(std::string_view arg) {
    std::uint32_t result = 0;
    const auto [last, ec] = std::from_chars(arg.data(), arg.data() + arg.size(), result);
    if (ec != std::errc() || last != arg.data() + arg.size())
        throw std::invalid_argument("expected an unsigned integer");
    return result;
}

} // namespace

Options parse(int argc, char** argv, bool encoder) {
    Options opts{};
    for (int i = 1; i < argc; ++i) {
        auto next = [&]() -> std::string_view {
            if (++i == argc) throw std::invalid_argument("missing option argument");
            return argv[i];
        };
        const std::string_view option = argv[i];
        if (option == "--width") opts.width = number(next());
        else if (option == "--height") opts.height = number(next());
        else if (option == "--frames") opts.frames = number(next());
        else if (option == "--fps") opts.fps = number(next());
        else if (option == "--codec") {
            const auto value = next();
            if (value == "bc1") opts.codec = Codec::bc1;
            else if (value == "bc7") opts.codec = Codec::bc7;
            else throw std::invalid_argument("expected bc7 or bc1");
        } else if (option == "--srgb") opts.transfer = Transfer::srgb;
        else if (option == "--fifo") opts.delivery = Delivery::fifo;
        else if (option == "--mailbox") opts.delivery = Delivery::mailbox;
        else if (encoder && option == "--headless") opts.headless = true;
        else if (encoder && option == "--bgra") opts.bgra = true;
        else if (encoder && option == "--verify") opts.verify = true;
        else if (encoder && option == "--gpu") opts.gpu = next();
        else if (option == "--help") {
            std::printf("%s [--width W] [--height H] [--frames N] [--fps N] "
                        "[--codec bc7|bc1] [--srgb] [--fifo|--mailbox]%s\n"
                        "Defaults: 1920x1080, 1200 frames, FIFO, no fps cap, BC7 UNORM.\n"
                        "Use --mailbox to replace unread frames during a producer stress test.\n"
                        "Use --frames 0 for continuous mode, Escape or q to stop.\n",
                        argv[0], encoder ? " [--headless] [--bgra] [--verify] [--gpu substring]" : "");
            opts.help = true;
            return opts;
        } else throw std::invalid_argument("unknown option: " + std::string(option));
    }
    if (!frame_size(opts.width, opts.height, opts.codec) || opts.fps > 10000)
        throw std::invalid_argument("invalid test dimensions or frame rate");
    return opts;
}

struct TestWindow::State {
    Display* dpy = nullptr;
    Window id = 0;
    Atom close = 0;
    Config cfg{};
    ~State() {
        if (dpy) {
            if (id) XDestroyWindow(dpy, id);
            XCloseDisplay(dpy);
        }
    }
};

TestWindow::TestWindow(const Options& options, const char* title)
    : state_(std::make_unique<State>()) {
    auto& s = *state_;
    if (!options.headless) {
        s.dpy = XOpenDisplay(nullptr);
        if (!s.dpy) throw std::runtime_error("cannot open DISPLAY");
        s.id = XCreateSimpleWindow(s.dpy, DefaultRootWindow(s.dpy), 0, 0,
                                   options.width, options.height, 0, 0, 0);
        XStoreName(s.dpy, s.id, title);
        s.close = XInternAtom(s.dpy, "WM_DELETE_WINDOW", False);
        XSetWMProtocols(s.dpy, s.id, &s.close, 1);
        XSelectInput(s.dpy, s.id, StructureNotifyMask | KeyPressMask | ButtonPressMask |
                                   FocusChangeMask);
        XMapWindow(s.dpy, s.id);
        XSync(s.dpy, False);
    }
    s.cfg = make_config(s.id ? static_cast<std::uint32_t>(s.id) : 1u, 1, options.width,
                        options.height, options.codec, options.transfer, options.delivery);
}

TestWindow::~TestWindow() = default;

Config TestWindow::config() const { return state_->cfg; }

bool TestWindow::pump() {
    auto& s = *state_;
    while (s.dpy && XPending(s.dpy)) {
        XEvent event{};
        XNextEvent(s.dpy, &event);
        if (event.type == ClientMessage &&
            static_cast<Atom>(event.xclient.data.l[0]) == s.close) return false;
        if (event.type == DestroyNotify) {
            s.id = 0;
            return false;
        }
        if (event.type == KeyPress) {
            const auto symbol = XLookupKeysym(&event.xkey, 0);
            if (symbol == XK_Escape || symbol == XK_q) return false;
        }
        if (event.type == ButtonPress)
            log(Level::info, "parent received button %u at (%d, %d)", event.xbutton.button,
                event.xbutton.x, event.xbutton.y);
        if (event.type == FocusIn || event.type == FocusOut)
            log(Level::debug, "parent focus %s", event.type == FocusIn ? "in" : "out");
        if (event.type == ConfigureNotify) {
            const auto w = static_cast<std::uint32_t>(event.xconfigure.width);
            const auto h = static_cast<std::uint32_t>(event.xconfigure.height);
            if (s.cfg.width != w || s.cfg.height != h)
                s.cfg = make_config(s.cfg.window, s.cfg.generation + 1, w, h, s.cfg.codec,
                                    s.cfg.transfer, s.cfg.delivery);
        }
    }
    return true;
}

Pacer::Pacer(std::uint32_t fps) : start_(monotonic_ns()), fps_(fps) {}

void Pacer::tick() {
    ++count_;
    if (!fps_) return;
    const std::uint64_t target = start_ + (count_ * 1000000000ull) / fps_;
    const timespec until{static_cast<time_t>(target / 1000000000ull),
                         static_cast<long>(target % 1000000000ull)};
    while (::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr) == EINTR) {}
}

double Pacer::rate() const {
    return count_ * 1e9 / std::max<std::uint64_t>(monotonic_ns() - start_, 1);
}

RGB pattern(std::uint32_t x, std::uint32_t y, std::uint32_t w, std::uint32_t h) {
    // Six color bars at the top, gray ramp, saturated gradients and fine
    // colored text. The asymmetric image exposes channel swaps and inversion.
    constexpr RGB bars[]{{255,0,0}, {0,255,0}, {0,0,255}, {0,255,255}, {255,0,255}, {255,255,0}};
    if (y * 4 < h) return bars[x * 6 / w];
    const auto v = static_cast<std::uint8_t>(255 * x / std::max(w - 1, 1u));
    if (y * 2 < h) return {v, v, v};
    if (y * 4 < h * 3) return {v, static_cast<std::uint8_t>(255 - v),
                                static_cast<std::uint8_t>(255 * y / h)};
    constexpr std::uint8_t glyphs[7][7]{
        {16,16,16,16,16,16,31}, {14,17,17,31,17,17,17}, {17,25,25,21,19,19,17},
        {31,16,16,30,16,16,31}, {14,17,17,17,17,17,14}, {17,25,25,21,19,19,17},
        {31,16,16,30,16,16,31}
    };
    const auto scale = 1 + ((y - h * 3 / 4) / 40) % 4;
    const auto col = (x / scale) % 48, row = (y / scale) % 10;
    if (col < 42 && col % 6 < 5 && row < 7 &&
        (glyphs[col / 6][row] & (16u >> (col % 6))))
        return (x / (48 * scale)) % 2 ? RGB{255, 255, 255} : RGB{255, 150, 40};
    return {16, 24, 36};
}

} // namespace laneone::bench
