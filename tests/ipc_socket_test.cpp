#include "common/stream.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace laneone;

namespace {
void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class F>
void reject(F action, const char* message) {
    try { action(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error(message);
}

void readable(int fd) {
    pollfd p{fd, POLLIN, 0};
    int count;
    do { count = ::poll(&p, 1, 5000); } while (count < 0 && errno == EINTR);
    expect(count == 1 && (p.revents & POLLIN), "timed out waiting for IPC peer");
}

struct Directory {
    char path[64] = "/tmp/laneone-test-XXXXXX";
    Directory() { if (!::mkdtemp(path)) system_failure("mkdtemp"); }
    ~Directory() { ::rmdir(path); }
};

Config test_config(unsigned generation) {
    if (generation == 1)
        return make_config(0x101, 1, 13, 9, Codec::bc7, Transfer::srgb, Delivery::fifo);
    if (generation == 2)
        return make_config(0x101, 2, 29, 19, Codec::bc1, Transfer::unorm, Delivery::fifo);
    return make_config(0x101, 3, 51, 21, Codec::bc7, Transfer::unorm, Delivery::mailbox);
}

void packets() {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
        system_failure("socketpair");
    Fd a(pair[0]), b(pair[1]);
    const auto cfg = test_config(1);
    auto setup = create_setup(cfg);
    send_setup(a.get(), setup);
    auto copy = receive_setup(b.get());
    expect((::fcntl(copy.memory.get(), F_GETFD) & FD_CLOEXEC) &&
           (::fcntl(copy.wake.get(), F_GETFD) & FD_CLOEXEC), "leaked exec descriptors");
    expect(copy.config.bytes == cfg.bytes, "truncated config");
    notify(setup.wake.get());
    notify(setup.wake.get());
    readable(copy.wake.get());
    drain_notifications(copy.wake.get());
    pollfd p{copy.wake.get(), POLLIN, 0};
    expect(::poll(&p, 1, 0) == 0, "eventfd was not drained");

    setup.config.revision++;
    send_setup(a.get(), setup);
    reject([&] { receive_setup(b.get()); }, "unknown protocol version accepted");
    b.reset();
    expect(disconnected(a.get()), "socket close not observed");
}

constexpr unsigned frames = 500;
constexpr unsigned burst = 20000;
constexpr std::uint64_t high_id = 0x12abcde000000000ull;

void sender(const std::string& path) {
    Producer stream(test_config(1), path);
    for (unsigned epoch = 1; epoch <= 2; ++epoch) {
        if (epoch > 1) stream.configure(test_config(epoch));
        for (std::uint64_t n = 1; n <= frames; ++n) {
            auto dest = stream.writable();
            std::fill(dest.begin(), dest.end(), std::byte(n % 251));
            expect(stream.publish({}, high_id + n), "unexpected publication cancellation");
        }
        expect(stream.flush(), "FIFO drain failed");
        expect(stream.dropped() == 0, "dropped FIFO frame");
        expect(stream.displayed_id() == high_id + frames, "torn or stale presentation feedback");
    }
    stream.configure(test_config(3));
    auto wait_feedback = [&](std::uint64_t id) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (stream.displayed_id() != id) {
            expect(stream.alive() && std::chrono::steady_clock::now() < deadline,
                   "mailbox feedback missing");
            std::this_thread::yield();
        }
    };
    for (std::uint64_t n = 1; n <= burst; ++n) {
        auto dest = stream.writable();
        std::fill(dest.begin(), dest.end(), std::byte(n % 251));
        stream.publish({}, high_id + n);
        if (n == 1) wait_feedback(high_id + 1);
    }
    wait_feedback(high_id + burst);
    // Simulate an application killed without running any C++ destructors.
    ::_exit(0);
}

void receiver(const Listener& server) {
    readable(server.get());
    auto peer = server.accept_client();
    expect(bool(peer), "accept failed");
    for (unsigned epoch = 1; epoch <= 2; ++epoch) {
        readable(peer.get());
        Consumer stream(peer.get());
        const auto cfg = test_config(epoch);
        expect(stream.config().generation == epoch && stream.config().codec == cfg.codec &&
               stream.config().bytes == cfg.bytes && stream.config().transfer == cfg.transfer,
               "reconfiguration mismatch");
        stream.ready(peer.get());
        for (std::uint64_t n = 1; n <= frames; ++n) {
            readable(stream.wake_fd());
            const auto frame = stream.take();
            expect(frame && frame->sequence == n && frame->present_id == high_id + n,
                   "unexpected sequence number");
            expect(std::all_of(frame->data.begin(), frame->data.end(), [&](std::byte value) {
                return value == std::byte(n % 251);
            }), "partial shared-memory frame");
            stream.presented(peer.get(), *frame);
        }
    }
    readable(peer.get());
    Consumer stream(peer.get());
    expect(stream.config().delivery == Delivery::mailbox, "mailbox mode lost");
    stream.ready(peer.get());
    std::uint64_t previous = 0;
    while (previous < burst) {
        readable(stream.wake_fd());
        auto frame = stream.take();
        if (!frame) continue; // notification raced the previous take
        expect(frame->sequence > previous && frame->sequence <= burst, "mailbox sequence regressed");
        previous = frame->sequence;
        expect(frame->present_id == high_id + previous, "mailbox feedback torn");
        stream.presented(peer.get(), *frame);
        if (previous == 1) std::this_thread::yield();
        expect(std::all_of(frame->data.begin(), frame->data.end(), [&](std::byte v) {
            return v == std::byte(previous % 251);
        }), "producer changed the mailbox front slot");
    }
    pollfd p{peer.get(), POLLRDHUP, 0};
    expect(::poll(&p, 1, 5000) > 0 && disconnected(peer.get()), "abrupt peer exit not detected");
}

void cross_process(const char* peer_binary) {
    Directory dir;
    const auto path = std::string(dir.path) + "/test.sock";
    {
        Listener server(path);
        const auto pid = ::fork();
        if (pid < 0) system_failure("fork");
        if (pid == 0) {
            ::close(server.get());
            try {
                // A 64-bit receiver may exec the i386 build here. The only
                // common state after exec is the socket path, not a C++ object.
                if (peer_binary) {
                    ::execl(peer_binary, peer_binary, "--sender", path.c_str(),
                            static_cast<char*>(nullptr));
                    system_failure("exec IPC test peer");
                }
                sender(path);
                ::_exit(0);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "child: %s\n", e.what());
                ::_exit(1);
            }
        }
        std::exception_ptr failure;
        try { receiver(server); }
        catch (...) { failure = std::current_exception(); }
        int status = 0;
        pid_t waited;
        do { waited = ::waitpid(pid, &status, 0); } while (waited == -1 && errno == EINTR);
        if (failure) std::rethrow_exception(failure);
        expect(waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, "sender failed");
    }
    expect(::access(path.c_str(), F_OK) != 0 && errno == ENOENT, "listener left a socket node");
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--sender") {
            sender(argv[2]);
            return 0;
        }
        if (argc != 1 && (argc != 3 || std::string_view(argv[1]) != "--peer"))
            throw std::invalid_argument("usage: ipc_socket_test [--peer OTHER_ABI_BINARY]");
        packets();
        cross_process(argc == 3 ? argv[2] : nullptr);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
