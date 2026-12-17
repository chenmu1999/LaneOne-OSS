#include "layer.hpp"

namespace laneone::layer {
namespace {

template<class Handle>
Handle handle_from_bits(std::uint64_t bits) {
    if constexpr (std::is_pointer_v<Handle>)
        return reinterpret_cast<Handle>(static_cast<std::uintptr_t>(bits));
    else
        return static_cast<Handle>(bits);
}

bool virtual_object(DeviceState& d, VkObjectType type, std::uint64_t bits) {
    if (type == VK_OBJECT_TYPE_SURFACE_KHR)
        return bool(d.instance->surface(handle_from_bits<VkSurfaceKHR>(bits)));
    if (type == VK_OBJECT_TYPE_SWAPCHAIN_KHR)
        return bool(d.chain(handle_from_bits<VkSwapchainKHR>(bits)));
    return false;
}

bool virtual_marker(DeviceState& d, VkDebugReportObjectTypeEXT type, std::uint64_t bits) {
    if (type == VK_DEBUG_REPORT_OBJECT_TYPE_SURFACE_KHR_EXT)
        return virtual_object(d, VK_OBJECT_TYPE_SURFACE_KHR, bits);
    if (type == VK_DEBUG_REPORT_OBJECT_TYPE_SWAPCHAIN_KHR_EXT)
        return virtual_object(d, VK_OBJECT_TYPE_SWAPCHAIN_KHR, bits);
    return false;
}

} // namespace

// WSI objects are not ICD handles. Do not forward their raw pointer values
// through the untyped objectHandle fields of optional debugging extensions.
VkResult VKAPI_CALL SetDebugUtilsObjectNameEXT(VkDevice handle, const VkDebugUtilsObjectNameInfoEXT* info) {
    auto d = device(handle);
    if (virtual_object(*d, info->objectType, info->objectHandle)) return VK_SUCCESS;
    auto next = LO_NEXT(d, SetDebugUtilsObjectNameEXT);
    return next ? next(handle, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL SetDebugUtilsObjectTagEXT(VkDevice handle, const VkDebugUtilsObjectTagInfoEXT* info) {
    auto d = device(handle);
    if (virtual_object(*d, info->objectType, info->objectHandle)) return VK_SUCCESS;
    auto next = LO_NEXT(d, SetDebugUtilsObjectTagEXT);
    return next ? next(handle, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL DebugMarkerSetObjectNameEXT(VkDevice handle, const VkDebugMarkerObjectNameInfoEXT* info) {
    auto d = device(handle);
    if (virtual_marker(*d, info->objectType, info->object)) return VK_SUCCESS;
    auto next = LO_NEXT(d, DebugMarkerSetObjectNameEXT);
    return next ? next(handle, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL DebugMarkerSetObjectTagEXT(VkDevice handle, const VkDebugMarkerObjectTagInfoEXT* info) {
    auto d = device(handle);
    if (virtual_marker(*d, info->objectType, info->object)) return VK_SUCCESS;
    auto next = LO_NEXT(d, DebugMarkerSetObjectTagEXT);
    return next ? next(handle, info) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetSwapchainCounterEXT(VkDevice handle, VkSwapchainKHR chain,
                                           VkSurfaceCounterFlagBitsEXT counter, std::uint64_t* value) {
    auto d = device(handle);
    if (d->chain(chain)) return VK_ERROR_FEATURE_NOT_PRESENT;
    auto next = LO_NEXT(d, GetSwapchainCounterEXT);
    return next ? next(handle, chain, counter, value) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetPastPresentationTimingGOOGLE(VkDevice handle, VkSwapchainKHR chain,
                                                    std::uint32_t* count, VkPastPresentationTimingGOOGLE* times) {
    auto d = device(handle);
    if (d->chain(chain)) {
        // glXSwapBuffers returning does not provide a physical scan-out time.
        *count = 0;
        return VK_SUCCESS;
    }
    auto next = LO_NEXT(d, GetPastPresentationTimingGOOGLE);
    return next ? next(handle, chain, count, times) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

VkResult VKAPI_CALL GetRefreshCycleDurationGOOGLE(VkDevice handle, VkSwapchainKHR chain,
                                                  VkRefreshCycleDurationGOOGLE* duration) {
    auto d = device(handle);
    if (d->chain(chain)) return VK_ERROR_FEATURE_NOT_PRESENT;
    auto next = LO_NEXT(d, GetRefreshCycleDurationGOOGLE);
    return next ? next(handle, chain, duration) : VK_ERROR_EXTENSION_NOT_PRESENT;
}

} // namespace laneone::layer
