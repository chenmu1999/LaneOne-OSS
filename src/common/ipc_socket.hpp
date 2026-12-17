#pragma once

#include "protocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <sys/types.h>
#include <unistd.h>

namespace laneone {

class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) noexcept : fd_(fd) {}
    ~Fd() { reset(); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
    Fd& operator=(Fd&& other) noexcept {
        if (&other != this) reset(std::exchange(other.fd_, -1));
        return *this;
    }
    int get() const noexcept { return fd_; }
    explicit operator bool() const noexcept { return fd_ >= 0; }
    void reset(int next = -1) noexcept {
        if (fd_ >= 0) ::close(fd_);
        fd_ = next;
    }
private:
    int fd_ = -1;
};

class Mapping {
public:
    Mapping() = default;
    Mapping(int fd, std::size_t length);
    ~Mapping();
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    Mapping(Mapping&& other) noexcept;
    Mapping& operator=(Mapping&& other) noexcept;
    void* get() const noexcept { return base_; }
private:
    void* base_ = nullptr;
    std::size_t length_ = 0;
};

[[noreturn]] void system_failure(const char* what);
std::string socket_path();
Fd connect_presenter(std::string_view path);
bool disconnected(int socket) noexcept;

class Listener {
public:
    explicit Listener(std::string path = socket_path());
    ~Listener();
    Listener(const Listener&) = delete;
    Listener& operator=(const Listener&) = delete;
    int get() const noexcept { return socket_.get(); }
    Fd accept_client() const;
private:
    std::string path_;
    Fd socket_;
};

struct Setup {
    Config config{};
    Fd memory;
    Fd wake;
};

Setup create_setup(const Config& config);
void send_setup(int socket, const Setup& setup);
Setup receive_setup(int socket);

struct alignas(8) Receipt {
    std::uint32_t generation = 0;
    std::uint32_t padding = 0;
    std::uint64_t sequence = 0; // zero acknowledges the configuration
};
static_assert(sizeof(Receipt) == 16 && offsetof(Receipt, sequence) == 8);

void send_receipt(int socket, std::uint32_t generation, std::uint64_t sequence);
void receive_receipt(int socket, std::uint32_t generation, std::uint64_t sequence);
void notify(int fd);
void drain_notifications(int fd);

} // namespace laneone
