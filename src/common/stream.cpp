#include "stream.hpp"
#include "log.hpp"

#include <cassert>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <poll.h>

namespace laneone {

Producer::Producer(const Config& config, std::string_view path)
    : socket_(connect_presenter(path)) {
    configure(config);
}

void Producer::configure(const Config& config) {
    assert(!writer_ || (setup_.config.window == config.window &&
                        setup_.config.generation < config.generation));
    flush();
    auto next = create_setup(config);
    Mapping mapping(next.memory.get(), mapping_size(config));
    RingView::initialize(mapping.get(), config);
    send_setup(socket_.get(), next);
    mapping_ = std::move(mapping);
    setup_ = std::move(next);
    writer_.emplace(mapping_.get(), config);
    sequence_ = 0;
    latest_id_ = 0;
    wait_for(0, {});
}

bool Producer::wait_for(std::uint64_t sequence, std::stop_token stop) {
    // Only bound the initial GLX setup handshake; FIFO frames rely on disconnect detection.
    const auto deadline = sequence == 0 ? monotonic_ns() + 10000000000ull : 0ull;
    while (!stop.stop_requested()) {
        pollfd p{socket_.get(), POLLIN, 0};
        const int result = ::poll(&p, 1, 25);
        if (result < 0 && errno != EINTR) system_failure("poll presenter");
        if (result > 0) {
            if (!(p.revents & POLLIN))
                throw std::runtime_error("presenter disconnected");
            receive_receipt(socket_.get(), config().generation, sequence);
            return true;
        }
        if (deadline && monotonic_ns() >= deadline)
            throw std::runtime_error("presenter acknowledgement timed out");
    }
    return false;
}

bool Producer::flush(std::stop_token stop) {
    if (outstanding_) {
        if (!wait_for(outstanding_, stop)) return false;
        outstanding_ = 0;
    }
    return true;
}

bool Producer::publish(std::stop_token stop, std::uint64_t id) {
    if (stop.stop_requested() || !flush(stop)) return false;
    if (id) latest_id_ = id;
    if (writer_->publish(++sequence_, monotonic_ns(), latest_id_)) ++dropped_;
    notify(setup_.wake.get());
    if (config().delivery == Delivery::fifo) outstanding_ = sequence_;
    return true;
}

bool Producer::push(std::span<const std::byte> frame, std::stop_token stop, std::uint64_t id) {
    assert(frame.size() == config().bytes);
    std::memcpy(writable().data(), frame.data(), frame.size());
    return publish(stop, id);
}

Consumer::Consumer(int socket)
    : setup_(receive_setup(socket)), mapping_(setup_.memory.get(), mapping_size(config())),
      reader_(mapping_.get(), config()) {}

void Consumer::ready(int socket) const {
    send_receipt(socket, config().generation, 0);
}

std::optional<Frame> Consumer::take() {
    drain_notifications(wake_fd());
    return reader_.take();
}

void Consumer::presented(int socket, const Frame& frame) {
    reader_.acknowledge(frame.present_id);
    if (config().delivery == Delivery::fifo)
        send_receipt(socket, config().generation, frame.sequence);
}

} // namespace laneone
