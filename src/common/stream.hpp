#pragma once

#include "ipc_socket.hpp"
#include "ring_buffer.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <stop_token>
#include <string_view>

namespace laneone {

// One control connection per swapchain. Only the publishing thread accesses
// the writer and receipt state. alive() may be queried from another thread.
class Producer {
public:
    explicit Producer(const Config& config, std::string_view path = socket_path());
    void configure(const Config& config);
    bool alive() const noexcept { return !disconnected(socket_.get()); }
    const Config& config() const noexcept { return setup_.config; }
    std::span<std::byte> writable() const noexcept { return writer_->writable(); }
    bool publish(std::stop_token stop = {}, std::uint64_t id = 0);
    bool push(std::span<const std::byte> frame, std::stop_token stop = {}, std::uint64_t id = 0);
    std::uint64_t displayed_id() const noexcept { return writer_->displayed_id(); }
    bool flush(std::stop_token stop = {});
    std::uint64_t dropped() const noexcept { return dropped_; }
private:
    bool wait_for(std::uint64_t sequence, std::stop_token stop);
    Fd socket_;
    Setup setup_;
    Mapping mapping_;
    std::optional<Writer> writer_;
    std::uint64_t sequence_ = 0;
    std::uint64_t outstanding_ = 0;
    std::uint64_t dropped_ = 0;
    std::uint64_t latest_id_ = 0;
};

class Consumer {
public:
    explicit Consumer(int socket);
    const Config& config() const noexcept { return setup_.config; }
    int wake_fd() const noexcept { return setup_.wake.get(); }
    void ready(int socket) const;
    std::optional<Frame> take();
    void presented(int socket, const Frame& frame);
private:
    Setup setup_;
    Mapping mapping_;
    Reader reader_;
};

} // namespace laneone
