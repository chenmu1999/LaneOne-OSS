#include "layer.hpp"

#include <cstdlib>
#include <iterator>

namespace laneone::layer {
namespace {

VkResult register_surface(const std::shared_ptr<Instance>& parent,
                          std::shared_ptr<Surface> surface, VkSurfaceKHR* out) {
    const auto handle = token<VkSurfaceKHR>(surface.get());
    std::unique_lock lock(parent->mutex);
    parent->surfaces.emplace(handle, std::move(surface));
    *out = handle;
    return VK_SUCCESS;
}

VkResult capabilities(const Surface& surface, VkSurfaceCapabilitiesKHR* caps) {
    auto extent = surface.extent();
    if (!extent) return VK_ERROR_SURFACE_LOST_KHR;
    *caps = {};
    caps->minImageCount = min_images;
    caps->maxImageCount = max_images;
    caps->currentExtent = *extent;
    caps->minImageExtent = {1, 1};
    caps->maxImageExtent = {max_dimension, max_dimension};
    caps->maxImageArrayLayers = 1;
    caps->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    caps->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    caps->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    caps->supportedUsageFlags = supported_usage;
    return VK_SUCCESS;
}

void extended_caps(const VkPhysicalDeviceSurfaceInfo2KHR* info, void* chain) {
    for (auto* item = static_cast<VkBaseOutStructure*>(chain); item; item = item->pNext) {
        switch (item->sType) {
        case VK_STRUCTURE_TYPE_SURFACE_PROTECTED_CAPABILITIES_KHR:
            reinterpret_cast<VkSurfaceProtectedCapabilitiesKHR*>(item)->supportsProtected = VK_FALSE;
            break;
        case VK_STRUCTURE_TYPE_SHARED_PRESENT_SURFACE_CAPABILITIES_KHR:
            reinterpret_cast<VkSharedPresentSurfaceCapabilitiesKHR*>(item)->sharedPresentSupportedUsageFlags = 0;
            break;
#ifdef VK_EXT_surface_maintenance1
        case VK_STRUCTURE_TYPE_SURFACE_PRESENT_SCALING_CAPABILITIES_EXT: {
            auto* scale = reinterpret_cast<VkSurfacePresentScalingCapabilitiesEXT*>(item);
            scale->supportedPresentScaling = 0;
            scale->supportedPresentGravityX = scale->supportedPresentGravityY = 0;
            scale->minScaledImageExtent = scale->maxScaledImageExtent = {};
            break;
        }
        case VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_COMPATIBILITY_EXT: {
            const auto* requested = find_node<VkSurfacePresentModeEXT>(
                info->pNext, VK_STRUCTURE_TYPE_SURFACE_PRESENT_MODE_EXT);
            auto* compat = reinterpret_cast<VkSurfacePresentModeCompatibilityEXT*>(item);
            if (compat->pPresentModes) {
                if (compat->presentModeCount && requested) {
                    compat->pPresentModes[0] = requested->presentMode;
                    compat->presentModeCount = 1;
                } else compat->presentModeCount = 0;
            } else compat->presentModeCount = requested ? 1u : 0u;
            break;
        }
#endif
        default: break;
        }
    }
}

} // namespace

Surface::Surface(std::uint32_t xid, xcb_connection_t* connection, bool own)
    : window(xid), connection_(connection), own_(own) {}

Surface::~Surface() {
    if (own_ && connection_) xcb_disconnect(connection_);
}

std::optional<VkExtent2D> Surface::extent() const {
    if (!connection_ || xcb_connection_has_error(connection_)) return std::nullopt;
    // A checked XCB request handles a concurrent DestroyWindow locally. Never
    // install a global X error handler in the host application.
    const auto cookie = xcb_get_geometry(connection_, window);
    xcb_generic_error_t* error = nullptr;
    auto* reply = xcb_get_geometry_reply(connection_, cookie, &error);
    if (error || !reply) {
        std::free(error);
        std::free(reply);
        return std::nullopt;
    }
    VkExtent2D value{reply->width, reply->height};
    std::free(reply);
    return value;
}

std::vector<VkQueueFamilyProperties> Instance::families(VkPhysicalDevice physical) const {
    auto query = next<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
        "vkGetPhysicalDeviceQueueFamilyProperties");
    std::uint32_t n = 0;
    query(physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> result(n);
    query(physical, &n, result.data());
    result.resize(n);
    return result;
}

bool Instance::can_present(VkPhysicalDevice physical, std::uint32_t family) const {
    auto props = families(physical);
    // vkQueuePresent executes our compute dispatch on the application's
    // queue. A transfer-only or graphics-only queue cannot run that dispatch.
    return family < props.size() && props[family].queueCount &&
           (props[family].queueFlags & VK_QUEUE_COMPUTE_BIT);
}

VkResult VKAPI_CALL CreateXlibSurfaceKHR(VkInstance inst, const VkXlibSurfaceCreateInfoKHR* create,
                                         const VkAllocationCallbacks*, VkSurfaceKHR* out) {
    return guarded([&] {
        Window root;
        int x, y;
        unsigned width, height, border, depth;
        // Complete the application's buffered CreateWindow before using our
        // own connection. Subsequent geometry checks do not touch its Xlib queue.
        if (!XGetGeometry(create->dpy, create->window, &root, &x, &y, &width, &height, &border, &depth))
            return VK_ERROR_SURFACE_LOST_KHR;
        using OwnedConnection = std::unique_ptr<xcb_connection_t, decltype(&xcb_disconnect)>;
        OwnedConnection connection(xcb_connect(DisplayString(create->dpy), nullptr), xcb_disconnect);
        if (!connection || xcb_connection_has_error(connection.get())) return VK_ERROR_SURFACE_LOST_KHR;
        auto target = std::make_shared<Surface>(static_cast<std::uint32_t>(create->window),
                                                connection.get(), true);
        connection.release();
        return register_surface(instance(inst), std::move(target), out);
    });
}

VkResult VKAPI_CALL CreateXcbSurfaceKHR(VkInstance inst, const VkXcbSurfaceCreateInfoKHR* create,
                                        const VkAllocationCallbacks*, VkSurfaceKHR* out) {
    return guarded([&] {
        return register_surface(instance(inst),
            std::make_shared<Surface>(create->window, create->connection, false), out);
    });
}

void VKAPI_CALL DestroySurfaceKHR(VkInstance inst, VkSurfaceKHR handle, const VkAllocationCallbacks* alloc) {
    if (!handle) return;
    auto parent = instance(inst);
    {
        std::unique_lock lock(parent->mutex);
        if (parent->surfaces.erase(handle)) return;
    }
    if (auto next = LO_NEXT(parent, DestroySurfaceKHR)) next(inst, handle, alloc);
}

VkBool32 VKAPI_CALL GetPhysicalDeviceXlibPresentationSupportKHR(
    VkPhysicalDevice gpu, std::uint32_t family, Display*, VisualID) {
    try { return instance(gpu)->can_present(gpu, family); }
    catch (...) { return VK_FALSE; }
}

VkBool32 VKAPI_CALL GetPhysicalDeviceXcbPresentationSupportKHR(
    VkPhysicalDevice gpu, std::uint32_t family, xcb_connection_t*, xcb_visualid_t) {
    try { return instance(gpu)->can_present(gpu, family); }
    catch (...) { return VK_FALSE; }
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceSupportKHR(
    VkPhysicalDevice gpu, std::uint32_t family, VkSurfaceKHR handle, VkBool32* supported) {
    return guarded([&] {
        auto parent = instance(gpu);
        auto surface = parent->surface(handle);
        if (!surface)
            return LO_NEXT(parent, GetPhysicalDeviceSurfaceSupportKHR)(gpu, family, handle, supported);
        *supported = parent->can_present(gpu, family);
        return VK_SUCCESS;
    });
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilitiesKHR(
    VkPhysicalDevice gpu, VkSurfaceKHR handle, VkSurfaceCapabilitiesKHR* caps) {
    auto parent = instance(gpu);
    if (auto s = parent->surface(handle)) return capabilities(*s, caps);
    return LO_NEXT(parent, GetPhysicalDeviceSurfaceCapabilitiesKHR)(gpu, handle, caps);
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilities2KHR(
    VkPhysicalDevice gpu, const VkPhysicalDeviceSurfaceInfo2KHR* info, VkSurfaceCapabilities2KHR* caps) {
    auto parent = instance(gpu);
    if (auto s = parent->surface(info->surface)) {
        const auto result = capabilities(*s, &caps->surfaceCapabilities);
        if (result == VK_SUCCESS) extended_caps(info, caps->pNext);
        return result;
    }
    auto next = LO_NEXT(parent, GetPhysicalDeviceSurfaceCapabilities2KHR);
    return next ? next(gpu, info, caps) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceCapabilities2EXT(
    VkPhysicalDevice gpu, VkSurfaceKHR handle, VkSurfaceCapabilities2EXT* caps) {
    auto parent = instance(gpu);
    if (auto s = parent->surface(handle)) {
        VkSurfaceCapabilitiesKHR base{};
        const auto status = capabilities(*s, &base);
        if (status != VK_SUCCESS) return status;
        caps->minImageCount = base.minImageCount;
        caps->maxImageCount = base.maxImageCount;
        caps->currentExtent = base.currentExtent;
        caps->minImageExtent = base.minImageExtent;
        caps->maxImageExtent = base.maxImageExtent;
        caps->maxImageArrayLayers = base.maxImageArrayLayers;
        caps->supportedTransforms = base.supportedTransforms;
        caps->currentTransform = base.currentTransform;
        caps->supportedCompositeAlpha = base.supportedCompositeAlpha;
        caps->supportedUsageFlags = base.supportedUsageFlags;
        caps->supportedSurfaceCounters = 0;
        return VK_SUCCESS;
    }
    auto next = LO_NEXT(parent, GetPhysicalDeviceSurfaceCapabilities2EXT);
    return next ? next(gpu, handle, caps) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice gpu, VkSurfaceKHR handle, std::uint32_t* count, VkSurfaceFormatKHR* out) {
    auto parent = instance(gpu);
    if (parent->surface(handle)) return enumerate(count, out, formats, std::size(formats));
    return LO_NEXT(parent, GetPhysicalDeviceSurfaceFormatsKHR)(gpu, handle, count, out);
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfaceFormats2KHR(
    VkPhysicalDevice gpu, const VkPhysicalDeviceSurfaceInfo2KHR* info, std::uint32_t* count,
    VkSurfaceFormat2KHR* out) {
    auto parent = instance(gpu);
    if (!parent->surface(info->surface)) {
        auto next = LO_NEXT(parent, GetPhysicalDeviceSurfaceFormats2KHR);
        return next ? next(gpu, info, count, out) : VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    constexpr std::uint32_t total = std::size(formats);
    if (!out) {
        *count = total;
        return VK_SUCCESS;
    }
    *count = std::min(*count, total);
    for (std::uint32_t i = 0; i < *count; ++i) out[i].surfaceFormat = formats[i];
    return *count < total ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult VKAPI_CALL GetPhysicalDeviceSurfacePresentModesKHR(
    VkPhysicalDevice gpu, VkSurfaceKHR handle, std::uint32_t* count, VkPresentModeKHR* out) {
    auto parent = instance(gpu);
    if (parent->surface(handle)) return enumerate(count, out, modes, std::size(modes));
    return LO_NEXT(parent, GetPhysicalDeviceSurfacePresentModesKHR)(gpu, handle, count, out);
}

VkResult VKAPI_CALL GetPhysicalDevicePresentRectanglesKHR(
    VkPhysicalDevice gpu, VkSurfaceKHR handle, std::uint32_t* count, VkRect2D* out) {
    auto parent = instance(gpu);
    if (auto s = parent->surface(handle)) {
        auto extent = s->extent();
        if (!extent) return VK_ERROR_SURFACE_LOST_KHR;
        const VkRect2D rect{{0,0}, *extent};
        return enumerate(count, out, &rect, 1);
    }
    auto next = LO_NEXT(parent, GetPhysicalDevicePresentRectanglesKHR);
    return next ? next(gpu, handle, count, out) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetDeviceGroupPresentCapabilitiesKHR(
    VkDevice, VkDeviceGroupPresentCapabilitiesKHR* caps) {
    std::fill(std::begin(caps->presentMask), std::end(caps->presentMask), 0u);
    caps->presentMask[0] = 1;
    caps->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}

VkResult VKAPI_CALL GetDeviceGroupSurfacePresentModesKHR(
    VkDevice dev, VkSurfaceKHR handle, VkDeviceGroupPresentModeFlagsKHR* out) {
    auto d = device(dev);
    if (d->instance->surface(handle)) {
        *out = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
        return VK_SUCCESS;
    }
    auto next = LO_NEXT(d, GetDeviceGroupSurfacePresentModesKHR);
    return next ? next(dev, handle, out) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

} // namespace laneone::layer
