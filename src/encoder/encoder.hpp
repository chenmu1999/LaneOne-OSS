#pragma once

#include "device.hpp"
#include "common/protocol.hpp"

#include <array>
#include <memory>
#include <span>

namespace laneone::vk {

struct Timings {
    double encode_ms = 0;
    double readback_ms = 0;
};

// Exactly one recording thread per encoder. A different thread may read back
// a slot after its submission fence fires and before it is recorded again.
class Encoder {
public:
    Encoder(const Device& device, const Config& cfg);
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    VkCommandBuffer record(std::uint32_t slot, const Image& image, std::uint32_t family,
                           VkImageLayout layout, std::uint32_t timestamp_bits = 0);
    std::span<const std::byte> readback(std::uint32_t slot, Timings* timing = nullptr);
private:
    struct Slot;
    void create_pipeline();
    void allocate_slots();
    void destroy() noexcept;
    const Device& d_;
    Config cfg_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    std::array<std::unique_ptr<Slot>, slot_count> slots_;
};

} // namespace laneone::vk
