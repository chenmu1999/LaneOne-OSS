#include "layer.hpp"

#include <string_view>
#include <utility>

#define LO_EXPORT extern "C" __attribute__((visibility("default"))) VKAPI_ATTR

LO_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance, const char*);
LO_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char*);

namespace laneone::layer {
namespace {

struct Registry {
    std::shared_mutex mutex;
    std::unordered_map<void*, std::shared_ptr<Instance>> instances;
    std::unordered_map<void*, std::shared_ptr<DeviceState>> devices;
};

Registry& registry() {
    // A game may exit without vkDestroyDevice. Do not run Vulkan work during
    // C++ static teardown after the loader or its ICDs have already unloaded.
    static auto* state = new Registry;
    return *state;
}

template<typename Link>
Link* loader_info(const void* pNext, VkStructureType type, VkLayerFunction function) {
    for (auto* p = static_cast<const VkBaseInStructure*>(pNext); p; p = p->pNext) {
        if (p->sType != type) continue;
        auto* info = reinterpret_cast<const Link*>(p);
        if (info->function == function) return const_cast<Link*>(info);
    }
    return nullptr;
}

VkPhysicalDeviceMemoryProperties memory(const Instance& parent, VkPhysicalDevice physical) {
    VkPhysicalDeviceMemoryProperties props{};
    parent.next<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(
        physical, &props);
    return props;
}

VkPhysicalDeviceLimits limits(const Instance& parent, VkPhysicalDevice physical) {
    VkPhysicalDeviceProperties props{};
    parent.next<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(physical, &props);
    return props.limits;
}

// A binary semaphore cannot be signaled by the host. If the application left
// a queue unused in a compute-capable family, reserve one for Acquire submits
// so they never queue behind the application's rendering or timeline waits.
// The copied structures and priorities live through the downstream CreateDevice.
struct DeviceQueues {
    VkDeviceCreateInfo create;
    std::vector<VkDeviceQueueCreateInfo> queues;
    std::vector<float> priorities;
    std::uint32_t reserved = VK_QUEUE_FAMILY_IGNORED;

    DeviceQueues(const Instance& parent, VkPhysicalDevice physical, const VkDeviceCreateInfo& original)
        : create(original) {
        bool swapchain = false;
        for (std::uint32_t i = 0; i < original.enabledExtensionCount; ++i)
            if (std::strcmp(original.ppEnabledExtensionNames[i], VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                swapchain = true;
        if (!swapchain || !original.queueCreateInfoCount) return;
        const auto families = parent.families(physical);
        queues.assign(original.pQueueCreateInfos,
                      original.pQueueCreateInfos + original.queueCreateInfoCount);
        std::vector<std::uint32_t> used(families.size());
        for (const auto& q : queues)
            if (q.queueFamilyIndex < used.size()) used[q.queueFamilyIndex] += q.queueCount;
        for (auto& q : queues) {
            const auto index = q.queueFamilyIndex;
            if (q.flags || index >= families.size() ||
                !(families[index].queueFlags & VK_QUEUE_COMPUTE_BIT) ||
                used[index] >= families[index].queueCount) continue;
            priorities.assign(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
            priorities.push_back(1.0f);
            q.pQueuePriorities = priorities.data();
            ++q.queueCount;
            reserved = index;
            create.pQueueCreateInfos = queues.data();
            return;
        }
    }
};

} // namespace

std::shared_ptr<Instance> lookup_instance(void* key) {
    auto& reg = registry();
    std::shared_lock lock(reg.mutex);
    const auto it = reg.instances.find(key);
    return it != reg.instances.end() ? it->second : nullptr;
}

std::shared_ptr<DeviceState> lookup_device(void* key) {
    auto& reg = registry();
    std::shared_lock lock(reg.mutex);
    const auto it = reg.devices.find(key);
    return it != reg.devices.end() ? it->second : nullptr;
}

DeviceState::DeviceState(std::shared_ptr<Instance> parent, VkPhysicalDevice gpu, VkDevice handle,
                         PFN_vkGetDeviceProcAddr get, vk::SetLoaderData set,
                         const VkDeviceCreateInfo& create, std::uint32_t reserved_family)
    : instance(std::move(parent)), physical(gpu), gdpa(get),
      api(handle, get, memory(*instance, gpu), limits(*instance, gpu), set) {
    // Avoid a loader lookup per command buffer barrier. The KHR names have
    // the same signatures as their Vulkan 1.3 core counterparts.
    barrier2 = next<PFN_vkCmdPipelineBarrier2>("vkCmdPipelineBarrier2");
    if (!barrier2) barrier2 = next<PFN_vkCmdPipelineBarrier2KHR>("vkCmdPipelineBarrier2KHR");
    wait_events = next<PFN_vkCmdWaitEvents>("vkCmdWaitEvents");
    wait_events2 = next<PFN_vkCmdWaitEvents2>("vkCmdWaitEvents2");
    if (!wait_events2) wait_events2 = next<PFN_vkCmdWaitEvents2KHR>("vkCmdWaitEvents2KHR");
    submit2 = next<PFN_vkQueueSubmit2>("vkQueueSubmit2");
    if (!submit2) submit2 = next<PFN_vkQueueSubmit2KHR>("vkQueueSubmit2KHR");
    const auto families = instance->families(physical);
    const auto fetch = next<PFN_vkGetDeviceQueue>("vkGetDeviceQueue");
    for (std::uint32_t i = 0; i < create.queueCreateInfoCount; ++i) {
        const auto& info = create.pQueueCreateInfos[i];
        if (info.flags || info.queueFamilyIndex >= families.size()) continue;
        for (std::uint32_t index = 0; index < info.queueCount; ++index) {
            auto q = std::make_unique<Queue>();
            q->family = info.queueFamilyIndex;
            q->flags = families[q->family].queueFlags;
            fetch(handle, q->family, index, &q->handle);
            if (set) vk::check(set(handle, q->handle), "set queue loader data");
            if (q->family == reserved_family && index + 1 == info.queueCount)
                signal_queue = q.get();
            else if (reserved_family == VK_QUEUE_FAMILY_IGNORED && (q->flags & VK_QUEUE_COMPUTE_BIT) &&
                     (!signal_queue || (!(signal_queue->flags & VK_QUEUE_GRAPHICS_BIT) &&
                                         (q->flags & VK_QUEUE_GRAPHICS_BIT))))
                signal_queue = q.get();
            queues.emplace_back(std::move(q));
        }
    }
    if (signal_queue)
        log(Level::debug, "acquire signals use a %s queue in family %u",
            reserved_family == VK_QUEUE_FAMILY_IGNORED ? "shared" : "reserved", signal_queue->family);
}

VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* create,
                                    const VkAllocationCallbacks* alloc, VkInstance* out) {
    return guarded([&] {
        auto* link = loader_info<VkLayerInstanceCreateInfo>(create->pNext,
            VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO, VK_LAYER_LINK_INFO);
        if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
        auto* current = link->u.pLayerInfo;
        auto get = current->pfnNextGetInstanceProcAddr;
        auto pgpa = current->pfnNextGetPhysicalDeviceProcAddr;
        link->u.pLayerInfo = current->pNext;
        auto create_next = reinterpret_cast<PFN_vkCreateInstance>(get(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!create_next) return VK_ERROR_INITIALIZATION_FAILED;
        const auto result = create_next(create, alloc, out);
        if (result != VK_SUCCESS) return result;
        try {
            auto inst = std::make_shared<Instance>(*out, get, pgpa);
            auto& reg = registry();
            std::unique_lock lock(reg.mutex);
            reg.instances.emplace(dispatch_key(*out), std::move(inst));
        } catch (...) {
            reinterpret_cast<PFN_vkDestroyInstance>(get(*out, "vkDestroyInstance"))(*out, alloc);
            *out = VK_NULL_HANDLE;
            throw;
        }
        log(Level::debug, "installed X11 WSI dispatch");
        return VK_SUCCESS;
    });
}

void VKAPI_CALL DestroyInstance(VkInstance handle, const VkAllocationCallbacks* alloc) {
    if (!handle) return;
    auto inst = instance(handle);
    if (!inst) return;
    const auto destroy = LO_NEXT(inst, DestroyInstance);
    {
        auto& reg = registry();
        std::unique_lock lock(reg.mutex);
        reg.instances.erase(dispatch_key(handle));
    }
    inst->surfaces.clear();
    destroy(handle, alloc);
}

VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice physical, const VkDeviceCreateInfo* create,
                                  const VkAllocationCallbacks* alloc, VkDevice* out) {
    return guarded([&] {
        auto parent = instance(physical);
        auto* link = loader_info<VkLayerDeviceCreateInfo>(create->pNext,
            VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LAYER_LINK_INFO);
        auto* data = loader_info<VkLayerDeviceCreateInfo>(create->pNext,
            VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO, VK_LOADER_DATA_CALLBACK);
        if (!parent || !link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
        DeviceQueues requests(*parent, physical, *create);
        auto* current = link->u.pLayerInfo;
        auto get = current->pfnNextGetInstanceProcAddr;
        auto gdpa = current->pfnNextGetDeviceProcAddr;
        auto set = data ? data->u.pfnSetDeviceLoaderData : nullptr;
        link->u.pLayerInfo = current->pNext;
        auto create_next = reinterpret_cast<PFN_vkCreateDevice>(get(parent->handle, "vkCreateDevice"));
        if (!create_next) return VK_ERROR_INITIALIZATION_FAILED;
        const auto result = create_next(physical, &requests.create, alloc, out);
        if (result != VK_SUCCESS) return result;
        try {
            auto d = std::make_shared<DeviceState>(parent, physical, *out, gdpa, set, requests.create,
                                                    requests.reserved);
            auto& reg = registry();
            std::unique_lock lock(reg.mutex);
            reg.devices.emplace(dispatch_key(*out), std::move(d));
        } catch (...) {
            reinterpret_cast<PFN_vkDestroyDevice>(gdpa(*out, "vkDestroyDevice"))(*out, alloc);
            *out = VK_NULL_HANDLE;
            throw;
        }
        return VK_SUCCESS;
    });
}

void VKAPI_CALL DestroyDevice(VkDevice handle, const VkAllocationCallbacks* alloc) {
    if (!handle) return;
    auto d = device(handle);
    if (!d) return;
    const auto destroy = LO_NEXT(d, DestroyDevice);
    {
        auto& reg = registry();
        std::unique_lock lock(reg.mutex);
        reg.devices.erase(dispatch_key(handle));
    }
    // Join all readback workers while their function table and ICD still exist.
    d->chains.clear();
    d->destroy_idle_fences();
    destroy(handle, alloc);
}

namespace {

template<typename F>
PFN_vkVoidFunction address_of(F fn) {
    return reinterpret_cast<PFN_vkVoidFunction>(fn);
}

PFN_vkVoidFunction resolve_device(std::string_view proc) {
#define LO_GLOBAL(name)
#define LO_INSTANCE(name)
#define LO_PHYSICAL(name)
#define LO_DEVICE(name) if (proc == "vk" #name) return address_of(&name);
#include "commands.inc"
#undef LO_DEVICE
#undef LO_PHYSICAL
#undef LO_INSTANCE
#undef LO_GLOBAL
    return nullptr;
}

PFN_vkVoidFunction resolve_physical(std::string_view proc) {
#define LO_GLOBAL(name)
#define LO_INSTANCE(name)
#define LO_DEVICE(name)
#define LO_PHYSICAL(name) if (proc == "vk" #name) return address_of(&name);
#include "commands.inc"
#undef LO_PHYSICAL
#undef LO_DEVICE
#undef LO_INSTANCE
#undef LO_GLOBAL
    return nullptr;
}

PFN_vkVoidFunction VKAPI_CALL physical_proc(VkInstance handle, const char* proc) {
    if (!proc || !handle) return nullptr;
    if (auto fn = resolve_physical(proc)) return fn;
    auto parent = instance(handle);
    return parent && parent->pgpa ? parent->pgpa(handle, proc) : nullptr;
}

PFN_vkVoidFunction resolve_instance(std::string_view proc) {
    if (proc == "vkGetInstanceProcAddr") return address_of(&vkGetInstanceProcAddr);
    if (proc == "vkGetDeviceProcAddr") return address_of(&vkGetDeviceProcAddr);
    if (proc == "vk_layerGetPhysicalDeviceProcAddr") return address_of(&physical_proc);
#define LO_GLOBAL(name) if (proc == "vk" #name) return address_of(&name);
#define LO_INSTANCE LO_GLOBAL
#define LO_DEVICE(name)
#define LO_PHYSICAL(name)
#include "commands.inc"
#undef LO_PHYSICAL
#undef LO_DEVICE
#undef LO_INSTANCE
#undef LO_GLOBAL
    if (auto fn = resolve_physical(proc)) return fn;
    return resolve_device(proc);
}

} // namespace
} // namespace laneone::layer

LO_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance inst, const char* proc) {
    using namespace laneone::layer;
    if (!proc) return nullptr;
    if (auto fn = resolve_instance(proc)) return fn;
    if (!inst) return nullptr;
    auto state = instance(inst);
    return state ? state->gipa(inst, proc) : nullptr;
}

LO_EXPORT PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice dev, const char* proc) {
    using namespace laneone::layer;
    if (!proc) return nullptr;
    if (std::strcmp(proc, "vkGetDeviceProcAddr") == 0) return address_of(&vkGetDeviceProcAddr);
    if (!dev) return nullptr;
    auto d = device(dev);
    if (!d) return nullptr;
    auto next = d->gdpa(dev, proc);
    // Do not advertise optional extensions the application has not enabled.
    if (!next) return nullptr;
    if (auto fn = resolve_device(proc)) return fn;
    return next;
}

LO_EXPORT VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(
    VkNegotiateLayerInterface* version) {
    if (!version || version->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT ||
        version->loaderLayerInterfaceVersion < 2)
        return VK_ERROR_INITIALIZATION_FAILED;
    version->loaderLayerInterfaceVersion = 2;
    version->pfnGetInstanceProcAddr = &vkGetInstanceProcAddr;
    version->pfnGetDeviceProcAddr = &vkGetDeviceProcAddr;
    version->pfnGetPhysicalDeviceProcAddr = &laneone::layer::physical_proc;
    return VK_SUCCESS;
}
