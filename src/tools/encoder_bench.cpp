#include "bench.hpp"
#include "blocks.hpp"
#include "common/log.hpp"
#include "common/stream.hpp"
#include "encoder/encoder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace laneone::bench {
namespace {

using vk::check;

class Context {
public:
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkDevice handle = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t family = 0, timestamp_bits = 0;
    std::unique_ptr<vk::Device> api;

    Context() = default;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context() {
        if (handle) {
            vkDeviceWaitIdle(handle);
            api.reset();
            vkDestroyDevice(handle, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
    }

    void open(const Options& options) {
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "laneone-bench";
        app.apiVersion = VK_API_VERSION_1_1;
        VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        create.pApplicationInfo = &app;
        check(vkCreateInstance(&create, nullptr, &instance), "vkCreateInstance");

        std::uint32_t count = 0;
        check(vkEnumeratePhysicalDevices(instance, &count, nullptr), "enumerate GPUs");
        std::vector<VkPhysicalDevice> devices(count);
        check(vkEnumeratePhysicalDevices(instance, &count, devices.data()), "enumerate GPUs");
        int best = -1;
        for (auto physical : devices) {
            VkPhysicalDeviceProperties props{};
            vkGetPhysicalDeviceProperties(physical, &props);
            if (std::string_view(props.deviceName).find(options.gpu) == std::string_view::npos) continue;
            std::uint32_t n = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, nullptr);
            std::vector<VkQueueFamilyProperties> families(n);
            vkGetPhysicalDeviceQueueFamilyProperties(physical, &n, families.data());
            for (std::uint32_t i = 0; i < n; ++i) {
                auto& q = families[i];
                if (!q.queueCount || !(q.queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
                const int score = 8 * int(props.vendorID == 0x10de) +
                                  4 * int(props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) +
                                  2 * int(q.timestampValidBits != 0) +
                                  int((q.queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0);
                if (score <= best) continue;
                best = score;
                gpu = physical;
                family = i;
                timestamp_bits = q.timestampValidBits;
            }
        }
        if (!gpu) throw std::runtime_error("no matching Vulkan compute device");
        VkPhysicalDeviceProperties props{};
        VkPhysicalDeviceMemoryProperties memory{};
        vkGetPhysicalDeviceProperties(gpu, &props);
        vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
        log(Level::info, "encoder GPU: %s, family %u, timestamp bits %u",
            props.deviceName, family, timestamp_bits);
        const float priority = 1.0f;
        VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        VkDeviceCreateInfo device{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        device.queueCreateInfoCount = 1;
        device.pQueueCreateInfos = &queue_info;
        check(vkCreateDevice(gpu, &device, nullptr, &handle), "vkCreateDevice");
        vkGetDeviceQueue(handle, family, 0, &queue);
        api = std::make_unique<vk::Device>(handle, vkGetDeviceProcAddr, memory, props.limits);
    }
};

VkFormat format(const Config& cfg, bool bgra) {
    const bool srgb = cfg.transfer == Transfer::srgb;
    if (bgra) return srgb ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM;
    return srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
}

struct TemporaryPool {
    VkDevice device;
    VkCommandPool pool = VK_NULL_HANDLE;
    ~TemporaryPool() { if (pool) vkDestroyCommandPool(device, pool, nullptr); }
};

void upload(Context& ctx, const Config& cfg, const vk::Image& image, bool bgra) {
    const auto& api = *ctx.api;
    const auto bytes = VkDeviceSize(cfg.width) * cfg.height * 4;
    vk::Buffer source(api, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    auto* pixels = reinterpret_cast<std::uint8_t*>(source.mapped().data());
    for (unsigned y = 0; y < cfg.height; ++y) {
        for (unsigned x = 0; x < cfg.width; ++x) {
            const auto rgb = pattern(x, y, cfg.width, cfg.height);
            *pixels++ = bgra ? rgb.b : rgb.r;
            *pixels++ = rgb.g;
            *pixels++ = bgra ? rgb.r : rgb.b;
            *pixels++ = 255;
        }
    }
    source.flush();
    TemporaryPool commands{ctx.handle};
    VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool.queueFamilyIndex = ctx.family;
    vk::create_handle(ctx.handle, vkCreateCommandPool, pool, commands.pool, "upload command pool");
    const auto cmd = api.allocate_command(commands.pool);
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(cmd, &begin), "begin upload");
    vk::transition(api, cmd, image.handle(), VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                   VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {cfg.width, cfg.height, 1};
    vkCmdCopyBufferToImage(cmd, source.handle(), image.handle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &region);
    vk::transition(api, cmd, image.handle(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                   VK_ACCESS_SHADER_READ_BIT);
    check(vkEndCommandBuffer(cmd), "end upload");
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    check(vkQueueSubmit(ctx.queue, 1, &submit, VK_NULL_HANDLE), "submit upload");
    // Once per generation, outside the timed loop.
    check(vkQueueWaitIdle(ctx.queue), "wait for initial upload");
}

void verify(const Config& cfg, std::span<const std::byte> bytes) {
    double sum = 0;
    std::uint64_t samples = 0, flat_samples = 0;
    unsigned flat_max = 0;
    const auto stride = cfg.codec == Codec::bc1 ? 8u : 16u;
    for (unsigned y = 0; y < cfg.height; ++y) {
        for (unsigned x = 0; x < cfg.width; ++x) {
            const auto offset = ((y / 4) * blocks(cfg.width) + x / 4) * stride;
            const RGB actual = decode(bytes.data() + offset, cfg.codec, (y % 4) * 4 + x % 4);
            const auto expected = pattern(x, y, cfg.width, cfg.height);
            const int r = int(expected.r) - actual.r, g = int(expected.g) - actual.g;
            const int b = int(expected.b) - actual.b;
            sum += r * r + g * g + b * b;
            samples += 3;
            // Test solid bars and the interior gray ramp independently of
            // block-boundary loss on fine colored text.
            const auto left = x & ~3u, top = y & ~3u;
            const bool solid = (top + 3) * 4 < cfg.height &&
                               left * 6 / cfg.width == (left + 3) * 6 / cfg.width;
            const bool gray = cfg.width >= 128 && top * 4 >= cfg.height && (top + 3) * 2 < cfg.height;
            if (solid || gray) {
                ++flat_samples;
                flat_max = std::max(flat_max, unsigned(std::max({std::abs(r),std::abs(g),std::abs(b)})));
            }
        }
    }
    log(Level::info, "reference decode: RMSE %.3f, max color bar/ramp error %u (%llu pixels)",
        std::sqrt(sum / samples), flat_max, static_cast<unsigned long long>(flat_samples));
    if (flat_max > (cfg.codec == Codec::bc7 ? 5u : 14u))
        throw std::runtime_error("color verification failed: check bit layout, BGRA and sRGB conversion");
}

struct Measurements {
    std::uint64_t samples = 0;
    double encode = 0, readback = 0;
    double slowest = 0;

    void add(const vk::Timings& times) {
        ++samples;
        encode += times.encode_ms;
        readback += times.readback_ms;
        slowest = std::max(slowest, times.encode_ms);
    }
};

class Workload {
public:
    Workload(Context& ctx, const Config& cfg, const Options& opts,
             Producer* output, Measurements& totals)
        : ctx_(ctx), cfg_(cfg), output_(output), totals_(totals),
          source_(*ctx.api, vk::color_image_info(format(cfg, opts.bgra), {cfg.width, cfg.height},
                                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT)),
          encoder_(*ctx.api, cfg), verify_(opts.verify) {
        upload(ctx, cfg, source_, opts.bgra);
        VkFenceCreateInfo info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        try {
            for (auto& fence : fences_)
                vk::create_handle(ctx.handle, vkCreateFence, info, fence, "vkCreateFence");
        } catch (...) {
            destroy_fences();
            throw;
        }
    }
    ~Workload() {
        if (written_ != completed_) vkQueueWaitIdle(ctx_.queue);
        destroy_fences();
    }
    Workload(const Workload&) = delete;
    Workload& operator=(const Workload&) = delete;
    std::uint32_t generation() const noexcept { return cfg_.generation; }

    void submit() {
        if (written_ - completed_ == slot_count) retire();
        const auto slot = static_cast<std::uint32_t>(written_ % slot_count);
        const auto cmd = encoder_.record(slot, source_, ctx_.family, VK_IMAGE_LAYOUT_GENERAL,
                                         ctx_.timestamp_bits);
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &cmd;
        check(vkQueueSubmit(ctx_.queue, 1, &submit, fences_[slot]), "submit encode");
        ++written_;
    }

    void drain() {
        while (written_ != completed_) retire();
        if (output_) output_->flush();
    }

private:
    void destroy_fences() {
        for (auto fence : fences_)
            if (fence) vkDestroyFence(ctx_.handle, fence, nullptr);
    }

    void retire() {
        const auto slot = static_cast<std::uint32_t>(completed_ % slot_count);
        check(vkWaitForFences(ctx_.handle, 1, &fences_[slot], VK_TRUE, UINT64_MAX), "wait encode");
        vk::Timings times{};
        const auto bytes = encoder_.readback(slot, &times);
        if (verify_ && completed_ == 0) verify(cfg_, bytes);
        if (output_) output_->push(bytes);
        if (ctx_.timestamp_bits) totals_.add(times);
        check(vkResetFences(ctx_.handle, 1, &fences_[slot]), "reset encode fence");
        ++completed_;
    }

    Context& ctx_;
    Config cfg_;
    Producer* output_;
    Measurements& totals_;
    vk::Image source_;
    vk::Encoder encoder_;
    bool verify_;
    std::array<VkFence, slot_count> fences_{};
    std::uint64_t written_ = 0, completed_ = 0;
};

int run(int argc, char** argv) {
    const auto opts = parse(argc, argv, true);
    if (opts.help) return 0;
    Context ctx;
    ctx.open(opts);
    TestWindow window(opts, "LaneOne | Vulkan encoder benchmark");
    std::unique_ptr<Producer> output;
    if (!opts.headless) output = std::make_unique<Producer>(window.config());
    Measurements totals;
    auto make_workload = [&] {
        return std::make_unique<Workload>(ctx, window.config(), opts, output.get(), totals);
    };
    auto work = make_workload();
    Pacer pacer(opts.fps);
    std::uint64_t frames = 0;
    while ((!opts.frames || frames < opts.frames) && window.pump()) {
        if (work->generation() != window.config().generation) {
            work->drain();
            work.reset();
            if (output) output->configure(window.config());
            work = make_workload();
        }
        work->submit();
        ++frames;
        pacer.tick();
    }
    work->drain();
    std::printf("%llu frames, %.2f fps (producer)\n", static_cast<unsigned long long>(frames), pacer.rate());
    if (totals.samples)
        std::printf("GPU encode %.4f ms (max %.4f), staging %.4f ms\n",
                    totals.encode / totals.samples, totals.slowest, totals.readback / totals.samples);
    else std::puts("No GPU timestamp samples available");
    return 0;
}

} // namespace
} // namespace laneone::bench

int main(int argc, char** argv) {
    try {
        return laneone::bench::run(argc, argv);
    } catch (const std::exception& error) {
        laneone::log(laneone::Level::error, "%s", error.what());
        return 1;
    }
}
