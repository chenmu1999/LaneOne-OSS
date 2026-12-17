#include "ipc_socket.hpp"
#include "ring_buffer.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

namespace laneone {
namespace {

Fd checked(int fd, const char* what) {
    if (fd < 0) system_failure(what);
    return Fd(fd);
}

sockaddr_un address(std::string_view path) {
    sockaddr_un addr{};
    if (path.empty() || path.size() >= sizeof(addr.sun_path))
        throw std::invalid_argument("LaneOne socket path must fit in sun_path");
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.data(), path.size());
    return addr;
}

Fd new_socket() {
    return checked(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0),
                   "socket(AF_UNIX)");
}

void remove_stale(const std::string& path, const sockaddr_un& addr) {
    const Fd probe = new_socket();
    if (::connect(probe.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0 ||
        errno != ECONNREFUSED)
        throw std::runtime_error("presenter socket is busy");
    if (::unlink(path.c_str()) != 0)
        system_failure("unlink stale presenter socket");
}

template<class Function>
ssize_t retry(Function action) {
    ssize_t result;
    do { result = action(); } while (result < 0 && errno == EINTR);
    return result;
}

void check_packet(ssize_t count, std::size_t expected, const char* name) {
    if (count < 0) system_failure(name);
    if (!count) throw std::runtime_error("peer disconnected");
    if (static_cast<std::size_t>(count) != expected)
        throw std::runtime_error("invalid LaneOne packet length");
}

} // namespace

[[noreturn]] void system_failure(const char* what) {
    throw std::system_error(errno, std::generic_category(), what);
}

Mapping::Mapping(int fd, std::size_t length) : length_(length) {
    base_ = ::mmap(nullptr, length_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base_ == MAP_FAILED) system_failure("mmap");
}

Mapping::~Mapping() {
    if (base_) ::munmap(base_, length_);
}

Mapping::Mapping(Mapping&& other) noexcept
    : base_(std::exchange(other.base_, nullptr)), length_(other.length_) {}

Mapping& Mapping::operator=(Mapping&& other) noexcept {
    if (&other != this) {
        if (base_) ::munmap(base_, length_);
        base_ = std::exchange(other.base_, nullptr);
        length_ = other.length_;
    }
    return *this;
}

std::string socket_path() {
    if (const auto* path = std::getenv("LANEONE_SOCKET"); path && *path) return path;
    return "/tmp/laneone-" + std::to_string(::geteuid()) + ".sock";
}

Fd connect_presenter(std::string_view path) {
    const auto addr = address(path);
    auto fd = new_socket();
    if (::connect(fd.get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) < 0)
        system_failure("connect to laneone-presenter");
    return fd;
}

bool disconnected(int socket) noexcept {
    pollfd p{socket, POLLRDHUP, 0};
    return ::poll(&p, 1, 0) > 0 &&
           (p.revents & (POLLHUP | POLLRDHUP | POLLERR | POLLNVAL));
}

Listener::Listener(std::string path) : path_(std::move(path)), socket_(new_socket()) {
    const auto addr = address(path_);
    auto bind_socket = [&] {
        return ::bind(get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    };
    if (bind_socket() < 0) {
        if (errno != EADDRINUSE) system_failure("bind");
        remove_stale(path_, addr);
        if (bind_socket() < 0) system_failure("bind");
    }
    if (::chmod(path_.c_str(), 0600) < 0 || ::listen(get(), 32) < 0) {
        const int e = errno;
        ::unlink(path_.c_str());
        errno = e;
        system_failure("prepare presenter socket");
    }
}

Listener::~Listener() {
    ::unlink(path_.c_str());
}

Fd Listener::accept_client() const {
    Fd client(::accept4(get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (!client) {
        if (errno == EAGAIN || errno == EINTR) return {};
        system_failure("accept4");
    }
    return client;
}

Setup create_setup(const Config& config) {
    auto mem = checked(::memfd_create("laneone-ring", MFD_CLOEXEC), "memfd_create");
    const auto length = static_cast<off_t>(mapping_size(config));
    if (::ftruncate(mem.get(), length) < 0)
        system_failure("ftruncate");
    // Reserve all three slots before publishing the fd. Discover tmpfs
    // exhaustion during setup instead of taking SIGBUS in the frame copy.
    int allocation;
    do { allocation = ::posix_fallocate(mem.get(), 0, length); } while (allocation == EINTR);
    if (allocation)
        throw std::system_error(allocation, std::generic_category(), "reserve ring pages");
    auto wake = checked(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), "eventfd");
    return {config, std::move(mem), std::move(wake)};
}

void send_setup(int socket, const Setup& setup) {
    const int fds[]{setup.memory.get(), setup.wake.get()};
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(sizeof(fds))]{};
    iovec io{const_cast<Config*>(&setup.config), sizeof(Config)};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    auto* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(fds));
    std::memcpy(CMSG_DATA(c), fds, sizeof(fds));
    const auto n = retry([&] { return ::sendmsg(socket, &msg, MSG_NOSIGNAL); });
    check_packet(n, sizeof(Config), "sendmsg(SCM_RIGHTS)");
}

Setup receive_setup(int socket) {
    Setup setup;
    iovec io{&setup.config, sizeof(Config)};
    alignas(cmsghdr) unsigned char control[CMSG_SPACE(2 * sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &io;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    const auto n = retry([&] { return ::recvmsg(socket, &msg, MSG_CMSG_CLOEXEC); });
    if (n < 0) system_failure("recvmsg(SCM_RIGHTS)");

    // Take ownership before checking the payload, including truncated packets.
    unsigned received = 0;
    for (auto* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        const auto count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            int fd;
            std::memcpy(&fd, CMSG_DATA(c) + i * sizeof(fd), sizeof(fd));
            Fd owned(fd);
            if (received == 0) setup.memory = std::move(owned);
            if (received == 1) setup.wake = std::move(owned);
            ++received;
        }
    }
    check_packet(n, sizeof(Config), "recvmsg");
    if (received != 2 || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) || !valid(setup.config))
        throw std::runtime_error("malformed stream setup");
    return setup;
}

void send_receipt(int socket, std::uint32_t generation, std::uint64_t sequence) {
    const Receipt packet{generation, 0, sequence};
    check_packet(retry([&] { return ::send(socket, &packet, sizeof(packet), MSG_NOSIGNAL); }),
                 sizeof(packet), "send receipt");
}

void receive_receipt(int socket, std::uint32_t generation, std::uint64_t sequence) {
    Receipt packet{};
    check_packet(retry([&] { return ::recv(socket, &packet, sizeof(packet), 0); }),
                 sizeof(packet), "receive receipt");
    if (packet.generation != generation || packet.sequence != sequence)
        throw std::runtime_error("unexpected presenter receipt");
}

void notify(int fd) {
    const std::uint64_t one = 1;
    auto n = retry([&] { return ::write(fd, &one, sizeof(one)); });
    if (n < 0 && errno == EAGAIN) return; // already readable
    check_packet(n, sizeof(one), "eventfd write");
}

void drain_notifications(int fd) {
    std::uint64_t count;
    // One read atomically clears the eventfd counter. A drain loop can starve
    // the renderer under a producer running without a frame rate limit.
    auto n = retry([&] { return ::read(fd, &count, sizeof(count)); });
    if (n < 0 && errno == EAGAIN) return;
    check_packet(n, sizeof(count), "eventfd read");
}

} // namespace laneone
