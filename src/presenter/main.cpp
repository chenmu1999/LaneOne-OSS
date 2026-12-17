#include "display.hpp"
#include "common/log.hpp"
#include "common/stream.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>
#include <poll.h>
#include <pthread.h>
#include <sys/signalfd.h>

namespace laneone::presenter {
namespace {

struct Stats {
    std::uint32_t window = 0;
    std::uint64_t start = monotonic_ns();
    std::uint64_t previous = 0, gaps = 0, count = 0, queries = 0;
    double wait = 0, copy = 0, swap = 0, age = 0, gpu = 0;

    void report(std::uint64_t now) const {
        if (!count || now <= start) return;
        log(Level::info, "0x%x: %.1f fps (%llu swaps), skipped %llu, GPU upload+draw %.3f ms, "
                         "PBO wait %.3f ms, copy %.3f ms, swap %.3f ms, publish-to-swap %.3f ms",
            window, count * 1e9 / (now - start), static_cast<unsigned long long>(count),
            static_cast<unsigned long long>(gaps), queries ? gpu / queries : 0.,
            wait / count, copy / count, swap / count, age / count);
    }

    ~Stats() { report(monotonic_ns()); }

    void add(const Config& cfg, const Sample& sample, const Frame& frame) {
        const auto now = monotonic_ns();
        window = cfg.window;
        ++count;
        if (frame.sequence > previous) gaps += frame.sequence - previous - 1;
        previous = frame.sequence;
        wait += sample.wait_ms;
        copy += sample.copy_ms;
        swap += sample.swap_ms;
        if (frame.published_ns <= now) age += (now - frame.published_ns) * 1e-6;
        if (sample.gpu_ms >= 0) {
            ++queries;
            gpu += sample.gpu_ms;
        }
        if (now - start < 2000000000ull) return;
        report(now);
        *this = {};
        previous = frame.sequence;
    }
};

bool closed(short events) {
    return events & (POLLERR | POLLHUP | POLLRDHUP | POLLNVAL);
}

void session(int socket, Options options, std::stop_token stop) {
    const auto deadline = monotonic_ns() + 10000000000ull;
    std::unique_ptr<Consumer> consumer;
    std::unique_ptr<DisplaySession> display;
    std::optional<Stats> stats;
    while (!stop.stop_requested()) {
        if (display && !display->events()) return;
        pollfd fds[]{
            {socket, POLLIN | POLLRDHUP, 0},
            {consumer ? consumer->wake_fd() : -1, POLLIN, 0},
            {display ? display->connection() : -1, POLLIN, 0}
        };
        const int result = ::poll(fds, 3, 100);
        if (result < 0) {
            if (errno == EINTR) continue;
            system_failure("poll client");
        }
        if (!consumer && monotonic_ns() > deadline) return;
        if (closed(fds[0].revents) || closed(fds[1].revents) || closed(fds[2].revents)) return;
        if (fds[0].revents & POLLIN) {
            auto next = std::make_unique<Consumer>(socket);
            stats.reset();
            if (display) display->configure(next->config());
            else display = std::make_unique<DisplaySession>(next->config(), options);
            consumer = std::move(next);
            stats.emplace();
            consumer->ready(socket);
            continue; // discard stale fd events from the old epoch
        }
        if (consumer && (fds[1].revents & POLLIN)) {
            if (auto frame = consumer->take()) {
                const auto sample = display->present(*frame, stop);
                consumer->presented(socket, *frame);
                stats->add(consumer->config(), sample, *frame);
            }
        }
    }
}

struct Client {
    std::shared_ptr<std::atomic<bool>> done = std::make_shared<std::atomic<bool>>(false);
    std::jthread thread;
    Client(Fd fd, Options opts)
        : thread([socket = std::move(fd), opts, finished = done](std::stop_token stop) {
            try {
                session(socket.get(), opts, stop);
            } catch (const std::exception& error) {
                if (!stop.stop_requested()) log(Level::warn, "session ended: %s", error.what());
            }
            finished->store(true);
        }) {}
};

bool boolean(std::string_view value) {
    if (value == "1") return true;
    if (value == "0") return false;
    throw std::invalid_argument("expected 0 or 1 for vsync");
}

int run(int argc, char** argv) {
    Options options;
    if (const char* vs = std::getenv("LANEONE_VSYNC")) options.vsync = boolean(vs);
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "--vsync" && i + 1 < argc) options.vsync = boolean(argv[++i]);
        else if (arg.starts_with("--vsync=")) options.vsync = boolean(arg.substr(8));
        else if (arg == "--bypass-compositor") options.bypass = true;
        else if (arg == "--help") {
            std::puts("laneone-presenter [--vsync 0|1] [--bypass-compositor]");
            return 0;
        } else throw std::invalid_argument("invalid option (see --help)");
    }

    sigset_t mask;
    ::sigemptyset(&mask);
    ::sigaddset(&mask, SIGINT);
    ::sigaddset(&mask, SIGTERM);
    if (::pthread_sigmask(SIG_BLOCK, &mask, nullptr) != 0)
        throw std::runtime_error("cannot block termination signals");
    Fd signals(::signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK));
    if (!signals) system_failure("signalfd");
    install_x11_handler();
    Listener listener;
    log(Level::info, "listening at %s", socket_path().c_str());

    std::vector<std::unique_ptr<Client>> clients;
    for (;;) {
        std::erase_if(clients, [](const auto& c) { return c->done->load(); });
        pollfd fds[]{{listener.get(), POLLIN, 0}, {signals.get(), POLLIN, 0}};
        const int result = ::poll(fds, 2, clients.empty() ? -1 : 500);
        if (result < 0) {
            if (errno == EINTR) continue;
            system_failure("poll listener");
        }
        if (fds[1].revents) break;
        if (closed(fds[0].revents)) throw std::runtime_error("listener closed");
        if (fds[0].revents & POLLIN) {
            try {
                auto connection = listener.accept_client();
                if (!connection) continue;
                if (clients.size() >= 64) {
                    log(Level::warn, "session limit reached");
                    continue;
                }
                clients.emplace_back(std::make_unique<Client>(std::move(connection), options));
            } catch (const std::exception& e) {
                log(Level::warn, "new client rejected: %s", e.what());
            }
        }
    }
    for (auto& client : clients) client->thread.request_stop();
    return 0;
}

} // namespace
} // namespace laneone::presenter

int main(int argc, char** argv) {
    try {
        return laneone::presenter::run(argc, argv);
    } catch (const std::exception& e) {
        laneone::log(laneone::Level::error, "%s", e.what());
        return 1;
    }
}
