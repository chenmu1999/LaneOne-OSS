#pragma once

#include "common/log.hpp"
#include "common/protocol.hpp"
#include "encoder/device.hpp"

#include <vulkan/vk_layer.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <vector>

// Xlib uses these as macros, including in qualified C++ names.
#undef None
#undef Status
#undef Success

namespace laneone::layer {

#define LO_DECLARE(name) extern std::remove_pointer_t<PFN_vk##name> name;
#define LO_GLOBAL LO_DECLARE
#define LO_INSTANCE LO_DECLARE
#define LO_PHYSICAL LO_DECLARE
#define LO_DEVICE LO_DECLARE
#include "commands.inc"
#undef LO_DEVICE
#undef LO_PHYSICAL
#undef LO_INSTANCE
#undef LO_GLOBAL
#undef LO_DECLARE

template<typename T>
const T* find_node(const void* chain, VkStructureType type) noexcept {
    auto* base = static_cast<const VkBaseInStructure*>(chain);
    for (; base; base = base->pNext)
        if (base->sType == type) return reinterpret_cast<const T*>(base);
    return nullptr;
}

template<typename Function>
VkResult guarded(Function&& f) noexcept {
    try {
        return f();
    } catch (const vk::Error& e) {
        log(Level::error, "%s", e.what());
        return e.result;
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    } catch (const std::exception& e) {
        log(Level::error, "%s", e.what());
        return VK_ERROR_INITIALIZATION_FAILED;
    } catch (...) {
        return VK_ERROR_UNKNOWN;
    }
}

// Vulkan dispatchable objects start with the loader's dispatch table pointer.
// Physical devices share their instance key, queues and CBs share the device key.
template<typename T>
void* dispatch_key(T obj) noexcept {
    void* key = nullptr;
    if (obj) std::memcpy(&key, obj, sizeof(key));
    return key;
}

template<typename Handle, typename T>
Handle token(T* object) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<Handle>(object);
    else return static_cast<Handle>(reinterpret_cast<std::uintptr_t>(object));
}

template<typename T>
VkResult enumerate(std::uint32_t* count, T* out, const T* source, std::size_t length) {
    const auto n = static_cast<std::uint32_t>(length);
    if (!out) {
        *count = n;
        return VK_SUCCESS;
    }
    *count = std::min(*count, n);
    std::copy_n(source, *count, out);
    return *count == n ? VK_SUCCESS : VK_INCOMPLETE;
}

class Surface {
public:
    Surface(std::uint32_t xid, xcb_connection_t* connection, bool own);
    ~Surface();
    Surface(const Surface&) = delete;
    Surface& operator=(const Surface&) = delete;
    std::optional<VkExtent2D> extent() const;
    const std::uint32_t window;
    std::atomic<std::uint32_t> generation{0};
private:
    xcb_connection_t* connection_;
    bool own_;
};

inline constexpr VkSurfaceFormatKHR formats[]{
    {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}
};
inline constexpr VkPresentModeKHR modes[]{
    VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR
};
inline constexpr VkImageUsageFlags supported_usage =
    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
inline constexpr std::uint32_t min_images = 2, max_images = 8;

struct Instance {
    VkInstance handle;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_GetPhysicalDeviceProcAddr pgpa;
    std::shared_mutex mutex;
    std::unordered_map<VkSurfaceKHR, std::shared_ptr<Surface>> surfaces;

    Instance(VkInstance inst, PFN_vkGetInstanceProcAddr get, PFN_GetPhysicalDeviceProcAddr physical)
        : handle(inst), gipa(get), pgpa(physical) {}
    template<class Fn> Fn next(const char* name) const noexcept {
        return reinterpret_cast<Fn>(gipa(handle, name));
    }
    std::shared_ptr<Surface> surface(VkSurfaceKHR id) {
        std::shared_lock lock(mutex);
        auto it = surfaces.find(id);
        return it != surfaces.end() ? it->second : nullptr;
    }
    bool can_present(VkPhysicalDevice physical, std::uint32_t family) const;
    std::vector<VkQueueFamilyProperties> families(VkPhysicalDevice physical) const;
};

struct Queue {
    VkQueue handle = VK_NULL_HANDLE;
    std::uint32_t family = 0;
    VkQueueFlags flags = 0;
    // Acquire borrows this queue for an empty signal submit. Serialize it
    // against application submissions, including synchronization2 entry points.
    std::mutex mutex;
};

class Swapchain;

struct DeviceState {
    std::shared_ptr<Instance> instance;
    VkPhysicalDevice physical;
    PFN_vkGetDeviceProcAddr gdpa;
    vk::Device api;
    PFN_vkCmdPipelineBarrier2 barrier2 = nullptr;
    PFN_vkCmdWaitEvents wait_events = nullptr;
    PFN_vkCmdWaitEvents2 wait_events2 = nullptr;
    PFN_vkQueueSubmit2 submit2 = nullptr;
    std::vector<std::unique_ptr<Queue>> queues;
    Queue* signal_queue = nullptr;
    std::mutex present_mutex;
    std::shared_mutex mutex;
    std::unordered_map<VkSwapchainKHR, std::shared_ptr<Swapchain>> chains;
    std::mutex fence_mutex;
    std::array<VkFence, slot_count * 4> idle_fences{};
    std::size_t idle_count = 0;

    DeviceState(std::shared_ptr<Instance> parent, VkPhysicalDevice gpu, VkDevice device,
                PFN_vkGetDeviceProcAddr get, vk::SetLoaderData set,
                const VkDeviceCreateInfo& create, std::uint32_t reserved_family);

    VkFence borrow_fence();
    void recycle_fence(VkFence fence) noexcept;
    void destroy_idle_fences() noexcept;

    template<class Fn> Fn next(const char* name) const noexcept {
        return reinterpret_cast<Fn>(gdpa(api.handle, name));
    }
    Queue* queue(VkQueue handle) const noexcept {
        for (const auto& q : queues)
            if (q->handle == handle) return q.get();
        return nullptr;
    }
    std::shared_ptr<Swapchain> chain(VkSwapchainKHR id) {
        std::shared_lock lock(mutex);
        auto it = chains.find(id);
        return it != chains.end() ? it->second : nullptr;
    }
};

std::shared_ptr<Instance> lookup_instance(void* key);
std::shared_ptr<DeviceState> lookup_device(void* key);
template<class T> auto instance(T handle) { return lookup_instance(dispatch_key(handle)); }
template<class T> auto device(T handle) { return lookup_device(dispatch_key(handle)); }

#define LO_NEXT(object, name) (object)->next<PFN_vk##name>("vk" #name)

} // namespace laneone::layer
