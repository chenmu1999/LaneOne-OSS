#include "encoder.hpp"
#include "bc1_spv.hpp"
#include "bc7_mode6_spv.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>

namespace laneone::vk {

struct Encoder::Slot {
    const Device& d;
    Buffer compressed;
    Buffer staging;
    VkDescriptorSet descriptors;
    VkCommandPool commands = VK_NULL_HANDLE;
    std::uint32_t family = VK_QUEUE_FAMILY_IGNORED;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkQueryPool queries = VK_NULL_HANDLE;
    std::uint32_t timestamp_bits = 0;

    Slot(const Device& device, std::uint32_t size, VkDescriptorSet set)
        : d(device),
          compressed(d, size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                     0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
          staging(d, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                  VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
          descriptors(set) {}

    ~Slot() {
        if (commands) d.fn.DestroyCommandPool(d.handle, commands, nullptr);
        if (queries) d.fn.DestroyQueryPool(d.handle, queries, nullptr);
    }

    void prepare(std::uint32_t queue_family, std::uint32_t bits) {
        if (family != queue_family || !cmd) {
            if (commands) d.fn.DestroyCommandPool(d.handle, commands, nullptr);
            commands = VK_NULL_HANDLE;
            cmd = VK_NULL_HANDLE;
            VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            pool.queueFamilyIndex = queue_family;
            pool.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            create_handle(d.handle, d.fn.CreateCommandPool, pool, commands, "vkCreateCommandPool");
            cmd = d.allocate_command(commands);
            family = queue_family;
        } else {
            check(d.fn.ResetCommandPool(d.handle, commands, 0), "vkResetCommandPool");
        }
        timestamp_bits = bits;
        if (bits && !queries) {
            VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            q.queryType = VK_QUERY_TYPE_TIMESTAMP;
            q.queryCount = 3;
            create_handle(d.handle, d.fn.CreateQueryPool, q, queries, "vkCreateQueryPool");
        }
    }
};

Encoder::Encoder(const Device& device, const Config& cfg) : d_(device), cfg_(cfg) {
    if (cfg.bytes > d_.limits.maxStorageBufferRange)
        throw Error(VK_ERROR_FORMAT_NOT_SUPPORTED, "compressed output size");
    try {
        create_pipeline();
        allocate_slots();
    } catch (...) {
        destroy();
        throw;
    }
}

Encoder::~Encoder() { destroy(); }

void Encoder::destroy() noexcept {
    for (auto& slot : slots_) slot.reset();
    if (pool_) d_.fn.DestroyDescriptorPool(d_.handle, pool_, nullptr);
    if (pipeline_) d_.fn.DestroyPipeline(d_.handle, pipeline_, nullptr);
    if (layout_) d_.fn.DestroyPipelineLayout(d_.handle, layout_, nullptr);
    if (set_layout_) d_.fn.DestroyDescriptorSetLayout(d_.handle, set_layout_, nullptr);
    if (sampler_) d_.fn.DestroySampler(d_.handle, sampler_, nullptr);
}

void Encoder::create_pipeline() {
    VkSamplerCreateInfo sampler{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler.magFilter = sampler.minFilter = VK_FILTER_NEAREST;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    create_handle(d_.handle, d_.fn.CreateSampler, sampler, sampler_, "vkCreateSampler");
    const VkDescriptorSetLayoutBinding bindings[]{
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}
    };
    VkDescriptorSetLayoutCreateInfo set{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    set.bindingCount = 2;
    set.pBindings = bindings;
    create_handle(d_.handle, d_.fn.CreateDescriptorSetLayout, set, set_layout_,
                  "vkCreateDescriptorSetLayout");
    VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(std::uint32_t)};
    VkPipelineLayoutCreateInfo layout{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout.setLayoutCount = 1;
    layout.pSetLayouts = &set_layout_;
    layout.pushConstantRangeCount = 1;
    layout.pPushConstantRanges = &push;
    create_handle(d_.handle, d_.fn.CreatePipelineLayout, layout, layout_, "vkCreatePipelineLayout");

    VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    const bool bc7 = cfg_.codec == Codec::bc7;
    module.codeSize = bc7 ? sizeof(shaders::bc7_mode6_spv) : sizeof(shaders::bc1_spv);
    module.pCode = bc7 ? shaders::bc7_mode6_spv : shaders::bc1_spv;
    VkShaderModule shader = VK_NULL_HANDLE;
    create_handle(d_.handle, d_.fn.CreateShaderModule, module, shader, "vkCreateShaderModule");
    VkComputePipelineCreateInfo pipeline{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pipeline.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipeline.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipeline.stage.module = shader;
    pipeline.stage.pName = "main";
    pipeline.layout = layout_;
    const auto result = d_.fn.CreateComputePipelines(d_.handle, VK_NULL_HANDLE, 1, &pipeline,
                                                      nullptr, &pipeline_);
    d_.fn.DestroyShaderModule(d_.handle, shader, nullptr);
    check(result, "vkCreateComputePipelines");
}

void Encoder::allocate_slots() {
    const VkDescriptorPoolSize sizes[]{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, slot_count},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, slot_count}
    };
    VkDescriptorPoolCreateInfo pool{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool.maxSets = slot_count;
    pool.poolSizeCount = 2;
    pool.pPoolSizes = sizes;
    create_handle(d_.handle, d_.fn.CreateDescriptorPool, pool, pool_, "vkCreateDescriptorPool");
    std::array<VkDescriptorSetLayout, slot_count> layouts;
    layouts.fill(set_layout_);
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = pool_;
    alloc.descriptorSetCount = slot_count;
    alloc.pSetLayouts = layouts.data();
    std::array<VkDescriptorSet, slot_count> sets{};
    check(d_.fn.AllocateDescriptorSets(d_.handle, &alloc, sets.data()), "vkAllocateDescriptorSets");
    for (std::uint32_t i = 0; i < slot_count; ++i)
        slots_[i] = std::make_unique<Slot>(d_, cfg_.bytes, sets[i]);
}

VkCommandBuffer Encoder::record(std::uint32_t index, const Image& image, std::uint32_t family,
                                VkImageLayout layout, std::uint32_t timestamp_bits) {
    auto& s = *slots_.at(index);
    s.prepare(family, timestamp_bits);
    const auto& fn = d_.fn;
    const auto cmd = s.cmd;
    const VkDescriptorImageInfo input{sampler_, image.view(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo output{s.compressed.handle(), 0, cfg_.bytes};
    VkWriteDescriptorSet writes[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = s.descriptors;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
    }
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = &input;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writes[1].pBufferInfo = &output;
    fn.UpdateDescriptorSets(d_.handle, 2, writes, 0, nullptr);

    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(fn.BeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
    if (timestamp_bits) {
        fn.CmdResetQueryPool(cmd, s.queries, 0, 3);
        fn.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s.queries, 0);
    }
    transition(d_, cmd, image.handle(), layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    fn.CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    fn.CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1,
                             &s.descriptors, 0, nullptr);
    const std::uint32_t srgb = image.decoded_srgb();
    fn.CmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(srgb), &srgb);
    fn.CmdDispatch(cmd, (blocks(cfg_.width) + 7) / 8, (blocks(cfg_.height) + 7) / 8, 1);
    if (timestamp_bits)
        fn.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, s.queries, 1);

    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.buffer = s.compressed.handle();
    barrier.size = cfg_.bytes;
    fn.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 1, &barrier, 0, nullptr);
    const VkBufferCopy region{0, 0, cfg_.bytes};
    fn.CmdCopyBuffer(cmd, s.compressed.handle(), s.staging.handle(), 1, &region);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    barrier.buffer = s.staging.handle();
    fn.CmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                          0, 0, nullptr, 1, &barrier, 0, nullptr);
    transition(d_, cmd, image.handle(), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, layout,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
               VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    if (timestamp_bits)
        fn.CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s.queries, 2);
    check(fn.EndCommandBuffer(cmd), "vkEndCommandBuffer");
    return cmd;
}

std::span<const std::byte> Encoder::readback(std::uint32_t index, Timings* timing) {
    const auto& s = *slots_.at(index);
    s.staging.invalidate();
    if (timing && s.timestamp_bits) {
        std::uint64_t t[3]{};
        check(d_.fn.GetQueryPoolResults(d_.handle, s.queries, 0, 3, sizeof(t), t, sizeof(t[0]),
                                        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "vkGetQueryPoolResults");
        const auto mask = std::numeric_limits<std::uint64_t>::max() >> (64 - s.timestamp_bits);
        const double ms = d_.limits.timestampPeriod * 1e-6;
        timing->encode_ms = ((t[1] - t[0]) & mask) * ms;
        timing->readback_ms = ((t[2] - t[1]) & mask) * ms;
    }
    return s.staging.mapped();
}

} // namespace laneone::vk
