// The Vulkan backend: Vulkan 1.3 core, the loader opened at run time, memory in blocks of its own allocator (manual 08, "Vulkan").
#define VK_NO_PROTOTYPES 1
#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/api-level.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#endif
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <atomic>
#include <bit>
#include <cstring>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../common/block_allocator.hpp"
#include "../common/device_base.hpp"
#include "../common/device_refusal.hpp"
#include "../common/external_image.hpp"
#include "device_vulkan.hpp"
#include "vulkan_faults.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/gpu_runs.hpp"

namespace jage::rhi {
namespace {

// vulkan_faults::hold_next_graphics_submit: the semaphore the held submit waits for, signalled by release_held_queue
std::atomic<bool> g_hold_next{false};
std::atomic<bool> g_refuse_pipeline{false};
std::atomic<bool> g_lose_device{false};
std::atomic<bool> g_fail_copy{false}, g_lose_counter{false}, g_fail_counter{false};
constinit thread_local vulkan_faults::TransferTrace* g_trace = nullptr;
constexpr int kCopy = static_cast<int>(QueueType::Copy);
// "VK_ERROR_OUT_OF_DEVICE_MEMORY (-2)": the name of a failed call's result, or its number where the name is not one of these.
std::string vk_result_text(VkResult r) {
    const char* name = nullptr;
    switch (r) {
        case VK_NOT_READY: name = "VK_NOT_READY"; break;
        case VK_TIMEOUT: name = "VK_TIMEOUT"; break;
        case VK_INCOMPLETE: name = "VK_INCOMPLETE"; break;
        case VK_PIPELINE_COMPILE_REQUIRED: name = "VK_PIPELINE_COMPILE_REQUIRED"; break;
        case VK_ERROR_OUT_OF_HOST_MEMORY: name = "VK_ERROR_OUT_OF_HOST_MEMORY"; break;
        case VK_ERROR_OUT_OF_DEVICE_MEMORY: name = "VK_ERROR_OUT_OF_DEVICE_MEMORY"; break;
        case VK_ERROR_INITIALIZATION_FAILED: name = "VK_ERROR_INITIALIZATION_FAILED"; break;
        case VK_ERROR_DEVICE_LOST: name = "VK_ERROR_DEVICE_LOST"; break;
        case VK_ERROR_MEMORY_MAP_FAILED: name = "VK_ERROR_MEMORY_MAP_FAILED"; break;
        case VK_ERROR_LAYER_NOT_PRESENT: name = "VK_ERROR_LAYER_NOT_PRESENT"; break;
        case VK_ERROR_EXTENSION_NOT_PRESENT: name = "VK_ERROR_EXTENSION_NOT_PRESENT"; break;
        case VK_ERROR_FEATURE_NOT_PRESENT: name = "VK_ERROR_FEATURE_NOT_PRESENT"; break;
        case VK_ERROR_INCOMPATIBLE_DRIVER: name = "VK_ERROR_INCOMPATIBLE_DRIVER"; break;
        case VK_ERROR_TOO_MANY_OBJECTS: name = "VK_ERROR_TOO_MANY_OBJECTS"; break;
        case VK_ERROR_FORMAT_NOT_SUPPORTED: name = "VK_ERROR_FORMAT_NOT_SUPPORTED"; break;
        case VK_ERROR_FRAGMENTED_POOL: name = "VK_ERROR_FRAGMENTED_POOL"; break;
        case VK_ERROR_UNKNOWN: name = "VK_ERROR_UNKNOWN"; break;
        case VK_ERROR_OUT_OF_POOL_MEMORY: name = "VK_ERROR_OUT_OF_POOL_MEMORY"; break;
        case VK_ERROR_INVALID_EXTERNAL_HANDLE: name = "VK_ERROR_INVALID_EXTERNAL_HANDLE"; break;
        case VK_ERROR_FRAGMENTATION: name = "VK_ERROR_FRAGMENTATION"; break;
        case VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS: name = "VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS"; break;
        case VK_ERROR_SURFACE_LOST_KHR: name = "VK_ERROR_SURFACE_LOST_KHR"; break;
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR: name = "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR"; break;
        case VK_SUBOPTIMAL_KHR: name = "VK_SUBOPTIMAL_KHR"; break;
        case VK_ERROR_OUT_OF_DATE_KHR: name = "VK_ERROR_OUT_OF_DATE_KHR"; break;
        case VK_ERROR_INVALID_SHADER_NV: name = "VK_ERROR_INVALID_SHADER_NV"; break;
        default: break;
    }
    const std::string number = std::to_string(static_cast<int>(r));
    return name != nullptr ? std::string(name) + " (" + number + ")" : "VkResult " + number;
}
// After a run of failed presents: their count, when more than the first (which named its reason) failed.
void report_failed_presents(std::uint64_t& failed, std::string_view then) {
    if (failed > 1) core::emit(core::Severity::Error, "rhi", "present: vkQueuePresentKHR failed " + std::to_string(failed) + " times in a row; " + std::string(then));
    failed = 0;
}
std::mutex g_hold_mutex;
struct HeldQueue { PFN_vkSignalSemaphore signal = nullptr; VkDevice device = VK_NULL_HANDLE; VkSemaphore semaphore = VK_NULL_HANDLE; };
HeldQueue g_held;

constexpr std::uint32_t make_version(std::uint32_t major, std::uint32_t minor) noexcept { return major << 22 | minor << 12; }
constexpr std::uint32_t kApiVersion = make_version(1, 3);
constexpr std::uint64_t kBlockBytes = 64ull << 20;      // a shared block at most
constexpr std::uint64_t kFirstBlockBytes = 4ull << 20;  // the first shared block of a kind; each further one is as large as all before it together
constexpr std::uint32_t kSpirvMagic = 0x07230203u;
constexpr std::uint32_t kTableBindings = static_cast<std::uint32_t>(shaders::VulkanTable::TexturesMS) + 1;  // the handle tables of set 1
std::atomic<std::uint64_t> g_validation_messages{0};
std::atomic<std::uint32_t> g_validation_devices{0};

#define JAGE_VK_GLOBAL(X) X(vkCreateInstance) X(vkEnumerateInstanceVersion) X(vkEnumerateInstanceLayerProperties) X(vkEnumerateInstanceExtensionProperties)
#define JAGE_VK_INSTANCE(X)                                                                                                              \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) X(vkGetPhysicalDeviceProperties2)                \
    X(vkGetPhysicalDeviceFeatures2)                                                                                                      \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceFormatProperties)            \
    X(vkGetPhysicalDeviceMemoryProperties2)                                                                                              \
    X(vkGetPhysicalDeviceFormatProperties2)                                                                                              \
    X(vkCreateDevice) X(vkGetDeviceProcAddr) X(vkEnumerateDeviceExtensionProperties)
#define JAGE_VK_SURFACE(X)                                                                                                               \
    X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)                          \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) X(vkGetPhysicalDeviceSurfacePresentModesKHR)
#if defined(__ANDROID__)
#define JAGE_VK_PLATFORM_SURFACE(X) X(vkCreateAndroidSurfaceKHR)
#elif defined(__linux__)
#define JAGE_VK_PLATFORM_SURFACE(X) X(vkCreateXlibSurfaceKHR)
// vulkan_xlib.h's declarations without Xlib's headers: the connection and the window come from the platform layer, which loads libX11 itself
struct XlibSurfaceInfo {
    VkStructureType sType = VK_STRUCTURE_TYPE_XLIB_SURFACE_CREATE_INFO_KHR;
    const void* pNext = nullptr;
    VkFlags flags = 0;
    void* display = nullptr;
    unsigned long window = 0;
};
using PFN_vkCreateXlibSurfaceKHR = VkResult(VKAPI_PTR*)(VkInstance, const XlibSurfaceInfo*, const VkAllocationCallbacks*, VkSurfaceKHR*);
#else
#define JAGE_VK_PLATFORM_SURFACE(X)
#endif
#define JAGE_VK_HEADLESS_SURFACE(X) X(vkCreateHeadlessSurfaceEXT)
#if defined(__ANDROID__)
#define JAGE_VK_EXTERNAL_IMAGE(X) X(vkGetAndroidHardwareBufferPropertiesANDROID) X(vkCreateSamplerYcbcrConversion) X(vkDestroySamplerYcbcrConversion) X(vkFreeDescriptorSets)
#else
#define JAGE_VK_EXTERNAL_IMAGE(X)
#endif
#define JAGE_VK_FAULT(X) X(vkGetDeviceFaultInfoEXT)
#define JAGE_VK_SWAPCHAIN(X) X(vkCreateSwapchainKHR) X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)
#define JAGE_VK_DEBUG(X) X(vkCreateDebugUtilsMessengerEXT) X(vkDestroyDebugUtilsMessengerEXT) X(vkCmdBeginDebugUtilsLabelEXT) X(vkCmdEndDebugUtilsLabelEXT) X(vkSetDebugUtilsObjectNameEXT)
#define JAGE_VK_DEVICE(X)                                                                                                                \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkResetCommandPool)      \
    X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkCreateSemaphore) X(vkDestroySemaphore) \
    X(vkWaitSemaphores) X(vkSignalSemaphore) X(vkGetSemaphoreCounterValue) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkGetDeviceMemoryCommitment) \
    X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements2) X(vkBindBufferMemory) X(vkCreateImage) X(vkDestroyImage)        \
    X(vkGetImageMemoryRequirements2) X(vkBindImageMemory) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSampler)                  \
    X(vkDestroySampler) X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateQueryPool) X(vkDestroyQueryPool) X(vkResetQueryPool) X(vkGetQueryPoolResults)   \
    X(vkCmdCopyQueryPoolResults) X(vkCmdPipelineBarrier2) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer)         \
    X(vkCmdCopyImage) X(vkCmdClearColorImage) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdResetQueryPool) X(vkCmdWriteTimestamp2)  \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool)                  \
    X(vkResetDescriptorPool) X(vkAllocateDescriptorSets) X(vkUpdateDescriptorSets) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout)   \
    X(vkCreateGraphicsPipelines) X(vkCreateComputePipelines) X(vkDestroyPipeline) X(vkCreatePipelineCache) X(vkDestroyPipelineCache)      \
    X(vkGetPipelineCacheData) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdSetStencilReference) \
    X(vkCmdBindVertexBuffers) X(vkCmdBindIndexBuffer) X(vkCmdPushConstants) X(vkCmdDraw) X(vkCmdDrawIndexed) X(vkCmdDrawIndirect)        \
    X(vkCmdDrawIndexedIndirect) X(vkCmdDrawIndexedIndirectCount) X(vkCmdDrawIndirectCount) X(vkCmdDispatch) X(vkCmdDispatchIndirect)

#define JAGE_VK_MEMBER(name) PFN_##name name = nullptr;
struct Api {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    JAGE_VK_GLOBAL(JAGE_VK_MEMBER)
    JAGE_VK_INSTANCE(JAGE_VK_MEMBER)
    JAGE_VK_DEBUG(JAGE_VK_MEMBER)
    JAGE_VK_SURFACE(JAGE_VK_MEMBER)
    JAGE_VK_PLATFORM_SURFACE(JAGE_VK_MEMBER)
    JAGE_VK_HEADLESS_SURFACE(JAGE_VK_MEMBER)
    JAGE_VK_DEVICE(JAGE_VK_MEMBER)
    JAGE_VK_SWAPCHAIN(JAGE_VK_MEMBER)
    JAGE_VK_FAULT(JAGE_VK_MEMBER)
    JAGE_VK_EXTERNAL_IMAGE(JAGE_VK_MEMBER)
};
#undef JAGE_VK_MEMBER

// The drivers and layers an instance loaded stay mapped: the leak check scans their globals, which the loader's unload would drop.
void keep_instance_libraries() {
#if defined(__linux__) && !defined(__ANDROID__)
    static constexpr const char* kDefines[] = {"vk_icdGetInstanceProcAddr", "vkNegotiateLoaderLayerInterfaceVersion"};
    (void)platform::keep_libraries_defining(kDefines);
#endif
}

// The loader and its entry point, opened once and kept in a static: Mesa's drivers do not survive an unload, LSan sees it reachable.
PFN_vkGetInstanceProcAddr loader_entry() {
    static platform::Library* const lib = [] {
        auto* l = new platform::Library();
        std::string error;
#if defined(__ANDROID__)
        const char* name = "libvulkan.so";
#else
        const char* name = "libvulkan.so.1";
#endif
        if (!l->open(name, error)) { delete l; return static_cast<platform::Library*>(nullptr); }
        return l;
    }();
    static const PFN_vkGetInstanceProcAddr entry = lib != nullptr ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(lib->symbol("vkGetInstanceProcAddr")) : nullptr;
    return entry;
}

// A handle as the 64 bits object names take: a pointer on 64-bit targets, an integer elsewhere.
template <typename T> std::uint64_t handle_bits(T h) noexcept {
    if constexpr (std::is_pointer_v<T>) return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(h));
    else return static_cast<std::uint64_t>(h);
}

VkFormat vk_format(Format f) noexcept {
    switch (f) {
        case Format::R8Unorm: return VK_FORMAT_R8_UNORM;
        case Format::RG8Unorm: return VK_FORMAT_R8G8_UNORM;
        case Format::RGBA8Unorm: return VK_FORMAT_R8G8B8A8_UNORM;
        case Format::RGBA8Srgb: return VK_FORMAT_R8G8B8A8_SRGB;
        case Format::BGRA8Unorm: return VK_FORMAT_B8G8R8A8_UNORM;
        case Format::BGRA8Srgb: return VK_FORMAT_B8G8R8A8_SRGB;
        case Format::R16Float: return VK_FORMAT_R16_SFLOAT;
        case Format::RG16Float: return VK_FORMAT_R16G16_SFLOAT;
        case Format::RGBA16Float: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case Format::R16Uint: return VK_FORMAT_R16_UINT;
        case Format::R32Float: return VK_FORMAT_R32_SFLOAT;
        case Format::RG32Float: return VK_FORMAT_R32G32_SFLOAT;
        case Format::RGBA32Float: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case Format::R32Uint: return VK_FORMAT_R32_UINT;
        case Format::RG32Uint: return VK_FORMAT_R32G32_UINT;
        case Format::RGBA32Uint: return VK_FORMAT_R32G32B32A32_UINT;
        case Format::RG11B10Float: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;  // red in the low bits, as DXGI's R11G11B10
        case Format::RGB10A2Unorm: return VK_FORMAT_A2B10G10R10_UNORM_PACK32;  // red in the low bits, as DXGI's R10G10B10A2
        case Format::D32Float: return VK_FORMAT_D32_SFLOAT;
        case Format::D32FloatS8: return VK_FORMAT_D32_SFLOAT_S8_UINT;
        case Format::D16Unorm: return VK_FORMAT_D16_UNORM;
        case Format::BC1Srgb: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
        case Format::BC3Srgb: return VK_FORMAT_BC3_SRGB_BLOCK;
        case Format::BC4Unorm: return VK_FORMAT_BC4_UNORM_BLOCK;
        case Format::BC5Unorm: return VK_FORMAT_BC5_UNORM_BLOCK;
        case Format::BC6HFloat: return VK_FORMAT_BC6H_UFLOAT_BLOCK;
        case Format::BC7Srgb: return VK_FORMAT_BC7_SRGB_BLOCK;
        case Format::BC7Unorm: return VK_FORMAT_BC7_UNORM_BLOCK;
        case Format::R16Unorm: return VK_FORMAT_R16_UNORM;
        case Format::RGBA8Uint: return VK_FORMAT_R8G8B8A8_UINT;
        case Format::RG16Unorm: return VK_FORMAT_R16G16_UNORM;
        case Format::RGBA16Unorm: return VK_FORMAT_R16G16B16A16_UNORM;
        case Format::ASTC4x4Unorm: return VK_FORMAT_ASTC_4x4_UNORM_BLOCK;
        case Format::ASTC4x4Srgb: return VK_FORMAT_ASTC_4x4_SRGB_BLOCK;
        case Format::ASTC5x5Unorm: return VK_FORMAT_ASTC_5x5_UNORM_BLOCK;
        case Format::ASTC5x5Srgb: return VK_FORMAT_ASTC_5x5_SRGB_BLOCK;
        case Format::ASTC6x6Unorm: return VK_FORMAT_ASTC_6x6_UNORM_BLOCK;
        case Format::ASTC6x6Srgb: return VK_FORMAT_ASTC_6x6_SRGB_BLOCK;
        case Format::ASTC8x8Unorm: return VK_FORMAT_ASTC_8x8_UNORM_BLOCK;
        case Format::ASTC8x8Srgb: return VK_FORMAT_ASTC_8x8_SRGB_BLOCK;
        case Format::Etc2Rgb8Srgb: return VK_FORMAT_ETC2_R8G8B8_SRGB_BLOCK;
        case Format::Etc2Rgb8Unorm: return VK_FORMAT_ETC2_R8G8B8_UNORM_BLOCK;
        case Format::Etc2Rgba8Srgb: return VK_FORMAT_ETC2_R8G8B8A8_SRGB_BLOCK;
        case Format::Etc2Rgba8Unorm: return VK_FORMAT_ETC2_R8G8B8A8_UNORM_BLOCK;
        case Format::EacR11Unorm: return VK_FORMAT_EAC_R11_UNORM_BLOCK;
        case Format::EacRg11Unorm: return VK_FORMAT_EAC_R11G11_UNORM_BLOCK;
        case Format::Unknown: case Format::Count: break;
    }
    return VK_FORMAT_UNDEFINED;
}
bool has_stencil(Format f) noexcept { return f == Format::D32FloatS8; }
bool integer_format(Format f) noexcept { return format_is_integer(f); }
bool half_float(Format f) noexcept { return f == Format::R16Float || f == Format::RG16Float || f == Format::RGBA16Float; }
// The nearest half (ties to even): the specification leaves the rounding of a clear value into a 16-bit float to the device
float nearest_half(float v) noexcept {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(v), magnitude = x & 0x7FFFFFFFu;
    if (magnitude < 0x38800000u || magnitude >= 0x477FF000u) return v;
    return std::bit_cast<float>((x + 0x0FFFu + ((x >> 13) & 1u)) & ~0x1FFFu);
}
VkImageAspectFlags aspect_of(Format f) noexcept {
    if (!format_is_depth(f)) return VK_IMAGE_ASPECT_COLOR_BIT;
    return has_stencil(f) ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
}
// a buffer copy reads or writes one aspect: the depth of a depth format
VkImageAspectFlags copy_aspect(Format f) noexcept { return format_is_depth(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT; }

VkSamplerAddressMode address_mode(AddressMode m, bool mirror_clamp) noexcept {
    switch (m) {
        case AddressMode::Repeat: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        case AddressMode::MirrorRepeat: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        case AddressMode::ClampToEdge: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        case AddressMode::ClampToBorder: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        case AddressMode::MirrorOnce: return mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    }
    return VK_SAMPLER_ADDRESS_MODE_REPEAT;
}
VkCompareOp compare_op(CompareOp c) noexcept {
    switch (c) {
        case CompareOp::Never: return VK_COMPARE_OP_NEVER; case CompareOp::Less: return VK_COMPARE_OP_LESS; case CompareOp::Equal: return VK_COMPARE_OP_EQUAL;
        case CompareOp::LessEqual: return VK_COMPARE_OP_LESS_OR_EQUAL; case CompareOp::Greater: return VK_COMPARE_OP_GREATER;
        case CompareOp::NotEqual: return VK_COMPARE_OP_NOT_EQUAL; case CompareOp::GreaterEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL; case CompareOp::Always: return VK_COMPARE_OP_ALWAYS;
    }
    return VK_COMPARE_OP_ALWAYS;
}
VkStencilOp stencil_op(StencilOp o) noexcept {
    switch (o) {
        case StencilOp::Keep: return VK_STENCIL_OP_KEEP; case StencilOp::Zero: return VK_STENCIL_OP_ZERO;
        case StencilOp::Replace: return VK_STENCIL_OP_REPLACE; case StencilOp::IncClamp: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case StencilOp::DecClamp: return VK_STENCIL_OP_DECREMENT_AND_CLAMP; case StencilOp::Invert: return VK_STENCIL_OP_INVERT;
        case StencilOp::IncWrap: return VK_STENCIL_OP_INCREMENT_AND_WRAP; case StencilOp::DecWrap: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    }
    return VK_STENCIL_OP_KEEP;
}

// What a resource state means to a barrier: the layout of a texture, the stages and accesses on either side.
struct StateUse { VkImageLayout layout; VkPipelineStageFlags2 stages; VkAccessFlags2 access; };
constexpr VkPipelineStageFlags2 kShaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags2 kDepthStages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
constexpr VkAccessFlags2 kAnyAccess = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
// Sampled textures, depth included, are in the one read-only layout of synchronization2, the layout the bindless descriptors name.
StateUse state_use(ResourceState s, bool buffer) noexcept {
    switch (s) {
        case ResourceState::Undefined: return {VK_IMAGE_LAYOUT_UNDEFINED, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE};
        case ResourceState::Common: return {VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, kAnyAccess};
        case ResourceState::RenderTarget: return {VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
        case ResourceState::DepthWrite: return {VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, kDepthStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
        case ResourceState::DepthRead: return {VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, kDepthStages | kShaderStages, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        case ResourceState::ShaderRead:
            // a buffer shaders read may also feed the vertex input, as on D3D12
            if (buffer) return {VK_IMAGE_LAYOUT_UNDEFINED, kShaderStages | VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT,
                                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_2_INDEX_READ_BIT};
            return {VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL, kShaderStages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        case ResourceState::ShaderWrite: return {VK_IMAGE_LAYOUT_GENERAL, kShaderStages, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT};
        case ResourceState::CopySource: return {VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT};
        case ResourceState::CopyDest: return {VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT};
        case ResourceState::Present: return {VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_NONE};  // the semaphores order the presentation engine
        case ResourceState::IndirectArgument: return {VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT};
    }
    return {VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, kAnyAccess};
}

// One barrier of synchronization2: an image's layout change or, without an image, a buffer's or the whole memory's dependency.
void record_barrier(const Api& api, VkCommandBuffer cb, const VkImageMemoryBarrier2* image, const VkBufferMemoryBarrier2* buffer, const VkMemoryBarrier2* memory) {
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = image != nullptr ? 1u : 0u;
    di.pImageMemoryBarriers = image;
    di.bufferMemoryBarrierCount = buffer != nullptr ? 1u : 0u;
    di.pBufferMemoryBarriers = buffer;
    di.memoryBarrierCount = memory != nullptr ? 1u : 0u;
    di.pMemoryBarriers = memory;
    api.vkCmdPipelineBarrier2(cb, &di);
}
VkImageMemoryBarrier2 image_barrier(VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 dst_stages, VkAccessFlags2 dst_access) noexcept {
    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    b.dstStageMask = dst_stages;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = VkImageSubresourceRange{aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    return b;
}

VkFormat vertex_format(VertexFormat f) noexcept {
    switch (f) {
        case VertexFormat::Float: return VK_FORMAT_R32_SFLOAT;
        case VertexFormat::Float2: return VK_FORMAT_R32G32_SFLOAT;
        case VertexFormat::Float3: return VK_FORMAT_R32G32B32_SFLOAT;
        case VertexFormat::Float4: return VK_FORMAT_R32G32B32A32_SFLOAT;
        case VertexFormat::UByte4Norm: return VK_FORMAT_R8G8B8A8_UNORM;
        case VertexFormat::UShort2: return VK_FORMAT_R16G16_UINT;
        case VertexFormat::UInt: return VK_FORMAT_R32_UINT;
        case VertexFormat::Half2: return VK_FORMAT_R16G16_SFLOAT;
        case VertexFormat::Half4: return VK_FORMAT_R16G16B16A16_SFLOAT;
        case VertexFormat::Byte4Norm: return VK_FORMAT_R8G8B8A8_SNORM;
        case VertexFormat::Short2Norm: return VK_FORMAT_R16G16_SNORM;
        case VertexFormat::Short4Norm: return VK_FORMAT_R16G16B16A16_SNORM;
        case VertexFormat::UShort2Norm: return VK_FORMAT_R16G16_UNORM;
        case VertexFormat::UShort4Norm: return VK_FORMAT_R16G16B16A16_UNORM;
    }
    return VK_FORMAT_UNDEFINED;
}
VkBlendFactor blend_factor(BlendFactor f) noexcept {
    switch (f) {
        case BlendFactor::Zero: return VK_BLEND_FACTOR_ZERO;
        case BlendFactor::One: return VK_BLEND_FACTOR_ONE;
        case BlendFactor::SrcColor: return VK_BLEND_FACTOR_SRC_COLOR;
        case BlendFactor::OneMinusSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case BlendFactor::SrcAlpha: return VK_BLEND_FACTOR_SRC_ALPHA;
        case BlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case BlendFactor::DstColor: return VK_BLEND_FACTOR_DST_COLOR;
        case BlendFactor::OneMinusDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case BlendFactor::DstAlpha: return VK_BLEND_FACTOR_DST_ALPHA;
        case BlendFactor::OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
VkBlendOp blend_op(BlendOp o) noexcept {
    switch (o) {
        case BlendOp::Add: return VK_BLEND_OP_ADD;
        case BlendOp::Subtract: return VK_BLEND_OP_SUBTRACT;
        case BlendOp::ReverseSubtract: return VK_BLEND_OP_REVERSE_SUBTRACT;
        case BlendOp::Min: return VK_BLEND_OP_MIN;
        case BlendOp::Max: return VK_BLEND_OP_MAX;
    }
    return VK_BLEND_OP_ADD;
}
VkPrimitiveTopology topology(PrimitiveTopology t) noexcept {
    switch (t) {
        case PrimitiveTopology::TriangleList: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        case PrimitiveTopology::TriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        case PrimitiveTopology::LineList: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case PrimitiveTopology::PointList: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    }
    return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
}

// ---- memory ----

struct MemoryBlock {
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::uint64_t size = 0;
    std::uint8_t* mapped = nullptr;
    std::uint32_t type = 0;
    bool linear = false, dedicated = false, lazy = false;  // lazy: a lazily allocated memory type
    BlockAllocator ranges;
};
struct Allocation {
    MemoryBlock* block = nullptr;
    std::uint64_t offset = 0;
    [[nodiscard]] bool valid() const noexcept { return block != nullptr; }
    [[nodiscard]] void* mapped() const noexcept { return block != nullptr && block->mapped != nullptr ? block->mapped + offset : nullptr; }
};

// The conversion pass of one external format: its sampler Y'CbCr conversion, the immutable sampler in its own set layout, its pipeline.
struct ExternalConversion {
    std::uint64_t external_format = 0;
    VkSamplerYcbcrConversion conversion = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;  // set 0 the conversion's, the corners as push constants
    VkPipeline convert = VK_NULL_HANDLE;                 // into RGBA8 sRGB, made at the first convert_external_image
    struct Drawn { std::uint64_t key = 0; VkPipeline pipeline = VK_NULL_HANDLE; };
    std::vector<Drawn> backgrounds;                      // the background draw, one per render pass layout it drew in
    VkDescriptorPool pool = VK_NULL_HANDLE;
    ExternalImageInfo info;
};
// The attachments of an open render pass, which a pipeline drawing in it must name.
struct PassFormats {
    std::uint32_t count = 0;
    VkFormat colors[kMaxColorTargets] = {};
    VkFormat depth = VK_FORMAT_UNDEFINED;
    bool stencil = false;
    std::uint32_t samples = 1;
    [[nodiscard]] std::uint64_t key() const noexcept {
        std::uint64_t h = 1469598103934665603ull;
        const auto mix = [&](std::uint64_t v) { h = (h ^ v) * 1099511628211ull; };
        mix(count);
        for (std::uint32_t i = 0; i < count; ++i) mix(static_cast<std::uint64_t>(colors[i]));
        mix(static_cast<std::uint64_t>(depth));
        mix(stencil ? 1u : 0u);
        mix(samples);
        return h;
    }
};
[[maybe_unused]] constexpr std::uint32_t kMaxExternalImports = 32;
struct VkBufferRec : NamedDesc<BufferDesc> { VkBuffer buffer = VK_NULL_HANDLE; Allocation memory; void* mapped = nullptr; std::uint32_t bindless = kInvalidBindless; };
struct VkTextureRec : NamedDesc<TextureDesc> {
    VkImage image = VK_NULL_HANDLE;
    Allocation memory;
    VkImageView sampled = VK_NULL_HANDLE;  // the whole texture as its type, in the descriptor heap
    std::uint32_t bindless = kInvalidBindless;
    std::vector<std::pair<std::uint64_t, VkImageView>> views;  // attachment views by (layer << 32 | mip)
    struct ParameterView { BindingKind kind; TextureRange range; VkImageView view; };
    std::vector<ParameterView> parameter_views;  // what set_parameter_texture bound, by kind and range
    std::vector<VkImageView> mip_views;          // a storage texture's one-mip views of all layers, made at creation: sampled, then storage
    bool swapchain = false;  // the image and its view belong to a swapchain, which swaps them in at each acquire
    bool fresh = false;      // a swapchain image no submitted list moved out of its first layout yet: its contents are undefined
    // an imported external frame image: its own memory, its set of the conversion's layout, never in the bindless tables
    ExternalConversion* conversion = nullptr;
    VkDeviceMemory external_memory = VK_NULL_HANDLE;
    VkDescriptorSet external_set = VK_NULL_HANDLE;
    std::uint32_t external_format_code = 0;
    std::uint64_t bytes = 0;  // the memory requirement
};
// A window's swapchain: the surface, the images, the semaphores of acquire and present, the one texture handle of the frame's image.
struct VkSwapchainRec {
    OutputMode active = OutputMode::SDR;
    SwapchainDesc desc;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> rendered;  // per image: the frame's work is done, the presentation waits
    std::vector<std::uint8_t> shown;    // per image: presented once, so it holds the present layout
    VkSemaphore pending = VK_NULL_HANDLE;  // the last acquire's semaphore until a submission waits for it
    TextureHandle image;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent{};
    std::uint32_t turns = 0, index = 0;
    VkSurfaceTransformFlagBitsKHR transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    bool acquired = false, stale = false, lost = false;
    bool suboptimal = false;  // the last acquire or present said so: the next acquire asks the surface what changed
    std::uint64_t present_at = 0;  // set_present_time: the next present's desired time, 0 none
    std::uint64_t failed_presents = 0;  // since the last that succeeded: the first names its reason, the rest are counted
};
// The surface's capabilities in the backend kit's terms, the turns as quarters.
SurfaceState surface_state(const VkSurfaceCapabilitiesKHR& caps) noexcept {
    SurfaceState st;
    st.width = caps.currentExtent.width;
    st.height = caps.currentExtent.height;
    st.min_width = caps.minImageExtent.width;
    st.min_height = caps.minImageExtent.height;
    st.max_width = caps.maxImageExtent.width;
    st.max_height = caps.maxImageExtent.height;
    st.min_images = caps.minImageCount;
    st.max_images = caps.maxImageCount;
    const VkSurfaceTransformFlagBitsKHR turns[4] = {VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR, VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR};
    st.transforms = 0;
    st.current = kMirroredTransform;
    for (std::uint32_t n = 0; n < 4; ++n) {
        if ((caps.supportedTransforms & turns[n]) != 0) st.transforms |= 1u << n;
        if (caps.currentTransform == turns[n]) st.current = n;
    }
    return st;
}
VkSurfaceTransformFlagBitsKHR vk_transform(const SwapchainPlan& p, const VkSurfaceCapabilitiesKHR& caps) noexcept {
    switch (p.transform) {
        case 1: return VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR;
        case 2: return VK_SURFACE_TRANSFORM_ROTATE_180_BIT_KHR;
        case 3: return VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR;
        case kMirroredTransform: return caps.currentTransform;
        default: return VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    }
}
SwapchainPlan plan_for(const VkSurfaceCapabilitiesKHR& caps, const SwapchainDesc& desc) noexcept { return plan_swapchain(surface_state(caps), desc.width, desc.height, desc.images, desc.pre_rotate); }
struct VkSamplerRec { VkSampler sampler = VK_NULL_HANDLE; std::uint32_t bindless = kInvalidBindless; };
// A set-0 binding of a pipeline: what `set_parameter_buffer` names by kind and slot.
struct ParameterSlot { std::uint32_t binding; BindingKind kind; VkDescriptorType type; std::string name; };
struct VkPipelineRec {
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkDescriptorSetLayout set0 = VK_NULL_HANDLE;
    VkShaderStageFlags stages = 0;
    bool compute = false;
    bool listed = false;  // no driver object yet: make_listed makes it
    std::uint32_t push_bytes = 0;
    std::vector<ParameterSlot> slots;
    std::vector<std::pair<BindingKind, std::uint32_t>> unused;  // reflected buffers no stage's module uses: binding them does nothing
    std::vector<DeclaredParameterBuffer> declared_buffers;
    std::vector<DeclaredParameterTexture> declared_textures;
    std::uint64_t key = 0;
    std::string name;
};
struct VkQueryPoolRec {
    VkQueryPool pool = VK_NULL_HANDLE;
    VkBuffer readback_buffer = VK_NULL_HANDLE;
    Allocation readback_memory;
    void* mapped = nullptr;
    std::uint32_t count = 0;
    std::uint64_t last_fence[3] = {};
    bool written = false;
};

// What a module declares: the locations of its Input variables and the (set, binding) pairs of its resources, from OpDecorate.
struct ModuleInterface {
    std::uint64_t inputs = 0;              // bit n: an OpVariable of storage class Input at Location n
    std::vector<std::uint64_t> resources;  // set << 32 | binding
};
ModuleInterface module_interface(std::span<const std::uint32_t> words) {
    std::unordered_map<std::uint32_t, std::uint32_t> location, set, binding;
    std::unordered_set<std::uint32_t> inputs;
    for (std::size_t i = 5; i < words.size();) {
        const std::uint32_t count = words[i] >> 16, op = words[i] & 0xFFFFu;
        if (count == 0 || i + count > words.size()) break;
        if (op == 71 && count >= 4) {  // OpDecorate: Location 30, Binding 33, DescriptorSet 34
            if (words[i + 2] == 30) location[words[i + 1]] = words[i + 3];
            if (words[i + 2] == 33) binding[words[i + 1]] = words[i + 3];
            if (words[i + 2] == 34) set[words[i + 1]] = words[i + 3];
        }
        if (op == 59 && count >= 4 && words[i + 3] == 1) inputs.insert(words[i + 2]);  // OpVariable Input
        i += count;
    }
    ModuleInterface out;
    for (const auto& [id, n] : location) if (n < 64 && inputs.contains(id)) out.inputs |= 1ull << n;
    for (const auto& [id, n] : binding) {
        const auto it = set.find(id);
        out.resources.push_back(static_cast<std::uint64_t>(it != set.end() ? it->second : 0u) << 32 | n);
    }
    std::sort(out.resources.begin(), out.resources.end());
    return out;
}

// The SPIR-V words and the reflected bindings; the module is made once at creation, where the validation layer checks it.
class VulkanShader final : public ShaderObject {
public:
    VulkanShader(ShaderStage s, std::uint64_t h, std::uint64_t content, std::vector<std::uint32_t> words, std::vector<ShaderBinding> bindings, std::vector<std::string> names, std::string entry)
        : stage_(s), hash_(h), content_(content), words_(std::move(words)), bindings_(std::move(bindings)), names_(std::move(names)), entry_(std::move(entry)), interface_(module_interface(words_)) {
        for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
    }
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    std::uint64_t content_hash() const noexcept override { return content_; }
    std::span<const std::uint32_t> words() const noexcept JAGE_LIFETIMEBOUND { return words_; }
    std::span<const ShaderBinding> bindings() const noexcept JAGE_LIFETIMEBOUND { return bindings_; }
    const std::string& entry() const noexcept JAGE_LIFETIMEBOUND { return entry_; }
    bool reads_location(std::uint32_t location) const noexcept { return location < 64 && (interface_.inputs >> location & 1u) != 0; }
    // Slang reflects every global of the module, but the SPIR-V keeps only the resources the entry point uses
    bool uses(std::uint32_t set, std::uint32_t binding) const noexcept { return std::binary_search(interface_.resources.begin(), interface_.resources.end(), static_cast<std::uint64_t>(set) << 32 | binding); }

private:
    ShaderStage stage_;
    std::uint64_t hash_, content_;
    std::vector<std::uint32_t> words_;
    std::vector<ShaderBinding> bindings_;
    std::vector<std::string> names_;
    std::string entry_;
    ModuleInterface interface_;
};

// The same range and layouts are used on both sides of each ownership transfer.
struct Crossing {
    VkImage image = VK_NULL_HANDLE;
    VkImageLayout before = VK_IMAGE_LAYOUT_GENERAL, after = VK_IMAGE_LAYOUT_GENERAL;
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    std::uint64_t value = 0;

    bool same(const Crossing& other) const {
        return image == other.image && range.baseMipLevel == other.range.baseMipLevel && range.baseArrayLayer == other.range.baseArrayLayer;
    }
    void discard(const Api& api, VkCommandBuffer cb) const {
        auto b = image_barrier(image, range.aspectMask, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, kAnyAccess);
        b.subresourceRange = range;
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        record_barrier(api, cb, &b, nullptr, nullptr);
        if (g_trace != nullptr) ++g_trace->discarded;
    }
    void record(const Api& api, VkCommandBuffer cb, std::uint32_t from, std::uint32_t to, bool release) const {
        if (g_trace != nullptr) g_trace->barriers.push_back({handle_bits(image), range.baseMipLevel, range.baseArrayLayer, from, to, release});
        auto b = image_barrier(image, range.aspectMask, from == to && !release ? after : before, after, 0, 0);
        b.subresourceRange = range;
        b.srcQueueFamilyIndex = from == to ? VK_QUEUE_FAMILY_IGNORED : from;
        b.dstQueueFamilyIndex = from == to ? VK_QUEUE_FAMILY_IGNORED : to;
        b.srcStageMask = release ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_NONE;
        b.srcAccessMask = release ? kAnyAccess : VK_ACCESS_2_NONE;
        b.dstStageMask = release ? VK_PIPELINE_STAGE_2_NONE : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.dstAccessMask = release ? VK_ACCESS_2_NONE : kAnyAccess;
        record_barrier(api, cb, &b, nullptr, nullptr);
    }
};

class VulkanDevice;

class VulkanCommandList final : public CommandList {
public:
    VulkanCommandList(VulkanDevice& d, QueueType q, std::string name) : device_(d), queue_(q), name_(std::move(name)) {}
    ~VulkanCommandList() override;
    VulkanCommandList(const VulkanCommandList&) = delete;
    VulkanCommandList& operator=(const VulkanCommandList&) = delete;
    bool init();
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override;
    void begin() override;
    void end() override;
    void push_marker(std::string_view name) override;
    void pop_marker() override;
    void barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) override;
    void begin_render_pass(const RenderPassDesc& desc) override;
    void end_render_pass() override;
    void set_pipeline(PipelineHandle p) override;
    void set_viewport(const Viewport& vp) override;
    void set_scissor(const Rect& r) override;
    void set_stencil_reference(std::uint8_t ref) override;
    void set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) override;
    void set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) override;
    void push_constants(std::span<const std::uint8_t> data) override;
    void set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) override;
    void set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) override;
    void set_bindless_window(std::uint32_t textures, std::uint32_t buffers) override;
    void draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) override;
    void draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) override;
    void draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) override;
    void draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) override;
    void draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) override;
    void begin_compute_pass(const ComputePassDesc& desc) override;
    void end_compute_pass() override;
    void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) override;
    void dispatch_indirect(BufferHandle args, std::uint64_t offset) override;
    void copy_buffer(BufferHandle src, std::uint64_t src_offset, BufferHandle dst, std::uint64_t dst_offset, std::uint64_t size) override;
    void copy_buffer_to_texture(BufferHandle src, std::uint64_t src_offset, std::uint32_t src_row_pitch, TextureHandle dst, const TextureRegion& region) override;
    void copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t dst_offset, std::uint32_t dst_row_pitch) override;
    void copy_texture(TextureHandle src, const TextureRegion& src_region, TextureHandle dst, const TextureRegion& dst_region) override;
    void write_timestamp(QueryPoolHandle pool, std::uint32_t index) override;
    bool convert_external_image(TextureHandle image, TextureHandle target) override;
    bool draw_external_image(TextureHandle image, std::span<const float, 8> uv) override;
    bool acquire_external_image(TextureHandle image) override;
    void release_external_image(TextureHandle image) override;

    VkCommandBuffer buffer() const noexcept { return cb_; }
    bool recording() const noexcept { return recording_; }
    struct ResolvedQuery { QueryPoolHandle pool; std::uint32_t index = 0; };
    [[nodiscard]] std::span<const std::pair<TextureHandle, VkImage>> first_uses() const noexcept { return first_uses_; }
    [[nodiscard]] std::span<const ResolvedQuery> resolves() const noexcept { return resolves_; }
    void set_last_fence(std::uint64_t v) noexcept { last_fence_ = v; }
    std::uint32_t draws = 0, dispatches = 0;
    std::uint32_t render_encoders = 0, compute_encoders = 0, blit_encoders = 0;  // counted as Metal's encoders (FrameStats)

private:
    friend class VulkanDevice;
    void transfer_image(const VkTextureRec& t, VkImageSubresourceLayers layers, VkOffset3D offset, VkExtent3D extent, VkDeviceSize bytes);
    bool transferable_ = false;
    VkCommandPool transfer_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer transfer_cb_ = VK_NULL_HANDLE;
    std::vector<VkImage> images_;
    void record_transfer();
    void retire_commands();
    void touch(const VkTextureRec& texture) {
        if (device_transfer_ && !texture.swapchain && !format_is_depth(texture.desc.format)) images_.push_back(texture.image);
    }
    bool device_transfer_ = false;
    std::vector<Crossing> crossings_;
    std::vector<std::function<void(VkCommandBuffer)>> transfers_;
    void copy_run() { if (!blit_open_) { blit_open_ = true; ++blit_encoders; } }
    void timestamp(QueryPoolHandle pool, std::uint32_t index, VkPipelineStageFlags2 stage);
    bool buffer_rows(const VkTextureRec& t, std::uint32_t pitch, std::uint64_t offset, std::uint32_t& texels, std::string_view what);
    VkBufferImageCopy image_copy(const VkTextureRec& t, const TextureRegion& r, std::uint64_t offset, std::uint32_t row_texels) const;
    void host_read_barrier(const VkBufferRec& b);
    VkImageLayout copy_layout(TextureHandle t, std::uint32_t mip, std::uint32_t layer, bool destination) const noexcept;
    const VkPipelineRec* draw_state(std::string_view what, bool compute);
    bool bind_parameters(const VkPipelineRec& p, std::string_view what);
    VkDescriptorSet parameter_set(VkDescriptorSetLayout layout, std::string& why);
    VulkanDevice& device_;
    QueueType queue_;
    std::string name_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cb_ = VK_NULL_HANDLE;
    std::uint64_t last_fence_ = 0;
    void apply_name();
    bool recording_ = false, in_render_ = false, in_compute_ = false, blit_open_ = false, name_dirty_ = false;
    bool counted_ = false;  // a count draw was recorded (count_state_leaks_)
    PassFormats pass_formats_;  // the open render pass's
    int markers_ = 0;
    QueryPoolHandle end_timestamp_pool_;
    std::uint32_t end_timestamp_ = kNoTimestamp;
    PipelineHandle pipeline_;
    ParameterBufferTracker param_buffers_;
    bool parameters_dirty_ = false;
    std::uint64_t fixed_seen_[2] = {0, 0};  // the fixed tables' content bound for graphics and for compute
    struct BoundBuffer { BindingKind kind; std::uint32_t slot; BufferHandle buffer; std::uint64_t offset; };
    std::vector<BoundBuffer> bound_;
    struct BoundTexture { BindingKind kind; std::uint32_t slot; VkImageView view; VkImageLayout layout; };
    std::vector<BoundTexture> bound_textures_;
    std::vector<VkDescriptorPool> set_pools_;  // set 0 of the draws, reset when the list begins again
    std::size_t set_pool_ = 0;
    struct KnownLayout { TextureHandle texture; TextureRange range; VkImageLayout layout; };
    std::vector<KnownLayout> layouts_;  // the layouts of the barriers this list recorded, the latest last
    std::vector<std::pair<TextureHandle, VkImage>> first_uses_;  // swapchain images this list moves out of UNDEFINED; defined once it is submitted
    bool depth_resolve_ = false;  // the open pass resolves its depth
    std::vector<ResolvedQuery> resolves_;  // timestamps written by this list, copied into each pool's readback buffer at end()
    // one call's lists, kept so that a warmed list records without asking the heap
    std::vector<VkImageMemoryBarrier2> image_barriers_;
    std::vector<VkBufferMemoryBarrier2> buffer_barriers_;
    std::vector<VkDescriptorBufferInfo> set_buffers_;
    std::vector<VkDescriptorImageInfo> set_images_;
    std::vector<VkWriteDescriptorSet> set_writes_;
};

class VulkanDevice final : public DeviceBase {
public:
    explicit VulkanDevice(const DeviceDesc& desc) : DeviceBase(desc) {}
    ~VulkanDevice() override;
    VulkanDevice(const VulkanDevice&) = delete;
    VulkanDevice& operator=(const VulkanDevice&) = delete;
    bool init();
    const Capabilities& capabilities() const noexcept override { return caps_; }
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    DeviceClass native_class() const noexcept override { return class_; }
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override {
        const std::size_t i = static_cast<std::size_t>(format);
        if (i >= format_features_.size()) return false;
        const VkFormatFeatureFlags f = format_features_[i];
        if ((usage & TextureUsage::RenderTarget) != 0 && (f & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) == 0) return false;
        if ((usage & TextureUsage::DepthStencil) != 0 && (f & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) == 0) return false;
        if ((usage & TextureUsage::SampledLinear) != 0 && (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0) return false;
        // write-only storage images name no format in SPIR-V (manual 07): Vulkan 1.3's write-without-format bit; read-write ones name theirs
        const VkFormatFeatureFlags2 f2 = i < format_features2_.size() ? format_features2_[i] : 0;
        if ((usage & TextureUsage::Storage) != 0 && (f & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) == 0) return false;
        if ((usage & TextureUsage::Storage) != 0 && (!write_without_format_ || (f2 & VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT) == 0)) return false;
        // a read-write texture declares its SPIR-V format: none for BGRA, the extended ones behind their feature
        const bool extended = format == Format::R8Unorm || format == Format::RG8Unorm || format == Format::R16Float || format == Format::RG16Float || format == Format::R16Uint || format == Format::R16Unorm ||
                              format == Format::RG16Unorm || format == Format::RGBA16Unorm || format == Format::RG32Float || format == Format::RG32Uint || format == Format::RG11B10Float || format == Format::RGB10A2Unorm;
        if ((usage & TextureUsage::StorageRead) != 0 && (format == Format::BGRA8Unorm || (extended && !extended_formats_))) return false;
        if ((usage & (TextureUsage::Sampled | TextureUsage::Bindless)) != 0 && (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) == 0) return false;
        return (f & (VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) == (VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT);
    }

    BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) override { return create_buffer_impl(desc, initial, true); }
    BufferHandle create_buffer_impl(const BufferDesc& desc, std::span<const std::uint8_t> initial, bool count);
    TextureHandle create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) override;
    SamplerHandle create_sampler(const SamplerDesc& desc) override;
    std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& desc) override;
    PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& desc) override {
        JAGE_PROFILE_ZONE("create_pipeline", "rhi");
        return counted_pipeline(refuse_capture_outputs(desc) ? PipelineHandle{} : make_graphics_pipeline(desc));
    }
    PipelineHandle create_compute_pipeline(const ComputePipelineDesc& desc) override {
        JAGE_PROFILE_ZONE("create_pipeline", "rhi");
        return counted_pipeline(make_compute_pipeline(desc));
    }
    bool make_listed(PipelineHandle h, const GraphicsPipelineDesc& desc) override { return make_listed_in(pipelines_, h, desc); }
    void unmake_listed(PipelineHandle h) override {
        VkPipeline pipeline = VK_NULL_HANDLE;
        unmake_listed_in(pipelines_, h, [&](VkPipelineRec& p) { pipeline = std::exchange(p.pipeline, VK_NULL_HANDLE); return pipeline != VK_NULL_HANDLE; });
        if (pipeline != VK_NULL_HANDLE) api_.vkDestroyPipeline(device_, pipeline, nullptr);
    }
    PipelineHandle make_graphics_pipeline(const GraphicsPipelineDesc& desc);
    PipelineHandle make_compute_pipeline(const ComputePipelineDesc& desc);
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    bool in_device_memory(BufferHandle h) const noexcept override {
        const VkBufferRec* b = buffers_.get(h);
        return b != nullptr && b->memory.valid() && (caps_.unified_memory || (memory_props_.memoryTypes[b->memory.block->type].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0);
    }
    bool clear_at_creation(TextureHandle texture, ResourceState after) override;
    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override;
    void destroy(BufferHandle h) override {
        if (const VkBufferRec* b = buffers_.retire(h)) {
            if (b->memory.valid()) account_buffer_deferred(b->desc.size);
            leave_fixed_tables(7, b->bindless);
            defer(Deferred{Deferred::Buffer, h});
        } else (void)check(false, "destroy: buffer handle is not alive");
    }
    void destroy(TextureHandle h) override {
        if (const VkTextureRec* t = textures_.retire(h)) {
            if (!t->swapchain && t->conversion == nullptr && t->memory.valid())
                account_texture_deferred(t->memory.block->lazy ? 0 : t->bytes);
            leave_fixed_tables(2, t->bindless);
            defer(Deferred{Deferred::Texture, h});
        } else (void)check(false, "destroy: texture handle is not alive");
    }
    void destroy(SamplerHandle h) override {
        if (const VkSamplerRec* s = samplers_.retire(h)) { leave_fixed_tables(0, s->bindless); defer(Deferred{Deferred::Sampler, h}); }
        else (void)check(false, "destroy: sampler handle is not alive");
    }
    void destroy(PipelineHandle h) override { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
    void destroy(QueryPoolHandle h) override { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { const VkBufferRec* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { const VkTextureRec* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { const VkSamplerRec* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return textures_idx_.free_in(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return textures_idx_.rebind(index, bindless_index(to)); }
    std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) override { return fixed_tables_ ? kInvalidBindless : textures_idx_.share(bindless_index(h), residency); }
    void bindless_unshare(std::uint32_t index) override { textures_idx_.release(index); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { const VkTextureRec* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { const VkBufferRec* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
    void* map(BufferHandle h) override {
        VkBufferRec* b = buffers_.get(h);
        if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
        if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
        return b->mapped;
    }
    void unmap(BufferHandle) override {}
    CommandList* create_command_list(QueueType queue, std::string_view name) override {
        if (!check(queue != QueueType::Count, "create_command_list: no such queue")) return nullptr;
        auto l = std::make_unique<VulkanCommandList>(*this, queue, std::string(name));
        if (!l->init()) return nullptr;
        CommandList* raw = l.get();
        std::lock_guard lock(lists_mutex_);
        lists_.push_back(std::move(l));
        return raw;
    }
    void destroy_command_list(CommandList* list) override {
        std::unique_ptr<VulkanCommandList> gone;
        {
            std::lock_guard lock(lists_mutex_);
            for (auto it = lists_.begin(); it != lists_.end(); ++it)
                if (it->get() == list) { gone = std::move(*it); lists_.erase(it); break; }
        }
        if (!check(gone != nullptr, "destroy_command_list: unknown list")) return;
        gone.reset();
    }
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override { std::uint64_t value = 0; (void)try_submit(queue, lists, value); return value; }
    bool try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& value) override {
        const bool ok = submit_lists(queue, lists, value);
        if (!ok) ++refused_;
        return ok;
    }
    std::uint64_t refused_submits() const noexcept override { return refused_.load(); }
    SubmitState submit_state(QueueType queue, std::uint64_t value) const noexcept override {
        if (static_cast<int>(queue) >= 3 || lost_.load()) return SubmitState::Failed;
        if (queue == QueueType::Copy && value == 0) return SubmitState::Failed;
        const auto done = completed_value(queue);
        if (lost_.load()) return SubmitState::Failed;
        if (done >= value) return SubmitState::Done;
        if (queue == QueueType::Copy && copy_failed_.load() && value > submitted_value(queue)) return SubmitState::Failed;
        return SubmitState::Pending;
    }
    std::uint64_t completed_value(QueueType queue) const noexcept override {
        std::uint64_t v = 0;
        if (static_cast<int>(queue) >= 3) return 0;
        const VkResult result = queue == QueueType::Copy && g_lose_counter.exchange(false) ? VK_ERROR_DEVICE_LOST :
            queue == QueueType::Copy && g_fail_counter.exchange(false) ? VK_ERROR_OUT_OF_HOST_MEMORY :
            api_.vkGetSemaphoreCounterValue(device_, timeline_[static_cast<int>(queue)], &v);
        if (result != VK_SUCCESS) {
            VkResult previous = VK_SUCCESS;
            const bool first = counter_error_.compare_exchange_strong(previous, result);
            lost_.store(true, std::memory_order_release);
            if (first) {
                ++gpu_failures_;
                core::emit(core::Severity::Error, "rhi", "vkGetSemaphoreCounterValue failed: " + vk_result_text(result));
            }
            return 0;
        }
        return v;
    }
    std::uint64_t submitted_value(QueueType queue) const noexcept override {
        if (static_cast<int>(queue) >= 3) return 0;
        std::lock_guard lock(submit_mutex_);
        return submitted_[static_cast<int>(queue)];
    }
    bool hold_next_submit() noexcept override { vulkan_faults::hold_next_graphics_submit(); return true; }
    void release_held_submit() noexcept override { vulkan_faults::release_held_queue(); }
    std::uint64_t gpu_errors() const noexcept override { return gpu_failures_.load(std::memory_order_acquire); }
    std::string lost_reason() const override {
        if (!lost_.load(std::memory_order_acquire)) return {};
        const auto error = counter_error_.load();
        if (error != VK_SUCCESS) return "vkGetSemaphoreCounterValue failed: " + vk_result_text(error);
        return "the Vulkan device was lost (VK_ERROR_DEVICE_LOST)";
    }
    void wait(QueueType queue, std::uint64_t value) override;
    void queue_wait(QueueType waiting, QueueType signaling, std::uint64_t value) override {
        if (!check(static_cast<int>(waiting) < 3 && static_cast<int>(signaling) < 3, "queue_wait: no such queue")) return;
        std::lock_guard lock(submit_mutex_);
        std::uint64_t& w = pending_wait_[static_cast<int>(waiting)][static_cast<int>(signaling)];
        w = std::max(w, value);
    }
    void wait_idle() override {
        flush_uploads();
        for (int q = 0; q < 3; ++q) wait(static_cast<QueueType>(q), submitted(static_cast<QueueType>(q)));
        reclaim_uploads();
    }
    bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const override;
    bool frame_gpu_span_empty(std::uint64_t frame) const override {
        const std::lock_guard lock(span_mutex_);
        const auto& rec = frame_spans_[frame % kSpanFrames];
        return rec.frame != frame || rec.overflowed || rec.pairs.empty();
    }
    bool earlier_gpu_runs(std::uint64_t frame, std::vector<GpuRun>& merged) const override;
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override;
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override;
    SwapchainOutput swapchain_output(SwapchainHandle h) const override;
    void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override;
    void destroy_swapchain(SwapchainHandle sc) override;
    void set_vsync_count(SwapchainHandle sc, std::uint32_t count) override;
    std::uint32_t vsync_count(SwapchainHandle sc) const noexcept override { std::lock_guard lock(swapchain_mutex_); const VkSwapchainRec* r = swapchains_.get(sc); return r != nullptr ? r->desc.vsync_count : 1; }
    TextureHandle acquire_image(SwapchainHandle sc) override;
    std::uint32_t swapchain_quarter_turns(SwapchainHandle sc) const noexcept override { std::lock_guard lock(swapchain_mutex_); const VkSwapchainRec* r = swapchains_.get(sc); return r != nullptr ? r->turns : 0; }
    void present(SwapchainHandle sc) override;
    bool set_present_time(SwapchainHandle sc, std::int64_t ns) override;
    void pipeline_cache_flush() override;
    bool supports_external_images() const noexcept override { return external_ext_; }
    TextureHandle import_external_image(void* buffer, ExternalImageInfo& info) override;
    void release_external_images() override;
    ExternalImageStats external_image_stats() const noexcept override;
    void prepare_external_image_draw(Format color, std::uint32_t samples) override;
    MemoryTotals memory_totals() const noexcept override;
    std::uint64_t allocated_bytes() const noexcept override;
    std::optional<std::uint64_t> free_upload_memory() const noexcept override;

    std::uint64_t submitted(QueueType q) const {
        std::lock_guard lock(submit_mutex_);
        return submitted_[static_cast<int>(q)];
    }
    bool chk(bool ok, std::string_view what) const { return check(ok, what); }
    VkImageView attachment_view(VkTextureRec& t, std::uint32_t mip, std::uint32_t layer);
    // A view of `r` for a parameter slot: sampled views as the texture's type (a partial cube as a 2D array), storage views of one mip.
    VkImageView parameter_view(VkTextureRec& t, BindingKind kind, const TextureRange& r);
    VkImageView make_view(const VkTextureRec& t, BindingKind kind, const TextureRange& r);
    void report(VulkanDeviceReport& out) const;
    void count_validation_message() noexcept {
        validation_messages_.fetch_add(1, std::memory_order_relaxed);
        g_validation_messages.fetch_add(1, std::memory_order_relaxed);
    }

    Api api_;
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t family_ = 0, copy_family_ = 0, copy_timestamp_bits_ = 0;
    VkExtent3D granularity_{};
    bool transfer_ = false, sync_validation_ = false;
    bool debug_utils_ = false;
    std::uint32_t timestamp_bits_ = 0;
    Pool<VkBufferRec> buffers_;
    Pool<VkTextureRec> textures_;
    Pool<VkSamplerRec> samplers_;
    Pool<VkQueryPoolRec> pools_;
    Pool<VkPipelineRec> pipelines_;
    BindlessTable textures_idx_, buffers_idx_;
    VkDescriptorSet tables_set_ = VK_NULL_HANDLE, heap_set_ = VK_NULL_HANDLE;
    // external frame images (manual 08, "External frame images"): VK_ANDROID_external_memory_android_hardware_buffer with VK_EXT_queue_family_foreign
    bool external_ext_ = false;
#if defined(__ANDROID__)
    using AhbDescribeFn = void (*)(const AHardwareBuffer*, AHardwareBuffer_Desc*);
    AhbDescribeFn ahb_describe_ = nullptr;
#endif
    mutable std::mutex external_mutex_;
    std::vector<std::unique_ptr<ExternalConversion>> conversions_;
    struct ExternalImport { void* buffer = nullptr; TextureHandle texture; std::uint64_t used = 0; };
    std::vector<ExternalImport> external_imports_;
    std::vector<std::uint32_t> external_words_[4];  // vsConvert, fsConvert, fsBackground, fsBackgroundEncoded
    std::vector<PassFormats> external_warm_;  // prepare_external_image_draw's passes, made with every conversion
    std::uint64_t external_imported_ = 0, external_released_ = 0;
    std::atomic<std::uint64_t> external_converted_{0};
    std::atomic<std::uint32_t> lazy_textures_{0};
    ExternalConversion* conversion_for(std::uint64_t external_format, const void* format_properties);
    VkPipeline external_pipeline(ExternalConversion& c, bool background, const PassFormats& f);
    void destroy_conversion(ExternalConversion& c);

protected:
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const VkPipelineRec* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void each_memory_resource(MemoryVisitFn visit, void* ctx) const override;
    void release_deferred(const Deferred& d) override;
    void flush_uploads() override {
        {
            std::lock_guard lock(upload_mutex_);
            if (pending_copies_.empty()) return;
        }
        std::lock_guard lock(submit_mutex_);
        flush_locked();
    }
    void reclaim_uploads() override {
        {
            std::lock_guard lock(upload_mutex_);
            reclaim_locked();
        }
        fill_pages_.trim(*this);
        free_retired_pools(false);
    }
    // A list's command pool and descriptor pools whose last submit still runs when it begins again or goes: freed once that completed.
    void retire_pools(QueueType queue, std::uint64_t value, VkCommandPool pool, std::vector<VkDescriptorPool> sets) {
        std::lock_guard lock(retired_mutex_);
        retired_pools_.push_back(RetiredPools{queue, value, pool, std::move(sets)});
    }
    void free_retired_pools(bool all) {
        std::vector<RetiredPools> done;
        {
            std::lock_guard lock(retired_mutex_);
            for (auto it = retired_pools_.begin(); it != retired_pools_.end();) {
                if (all || completed_value(it->queue) >= it->value) {
                    done.push_back(std::move(*it));
                    it = retired_pools_.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (const RetiredPools& r : done) {
            if (r.pool != VK_NULL_HANDLE) api_.vkDestroyCommandPool(device_, r.pool, nullptr);
            for (VkDescriptorPool p : r.sets) api_.vkDestroyDescriptorPool(device_, p, nullptr);
        }
    }
    void submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) override {
        std::lock_guard lock(submit_mutex_);
        for (int q = 0; q < 3; ++q) out[q] = submitted_[q];
    }

private:
    bool create_instance();
    bool pick_physical_device();
    bool create_logical_device();
    void name_object(VkObjectType type, std::uint64_t handle, const std::string& name) const;
    // Creates with data (manual 08, "Creates with data"): lock order submit_mutex_, then upload_mutex_.
    struct UploadCopy {
        BufferHandle staging;  // invalid for the layout set-up of a texture without data
        VkBuffer src = VK_NULL_HANDLE, dst_buffer = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        VkImageAspectFlags aspect = 0;
        VkBufferImageCopy region{};
        VkDeviceSize size = 0, from = 0, at = 0;        // a buffer copy's bytes and where they lie in the staging and in the buffer
        std::shared_ptr<void> lease;                    // a fill's staging page
        ResourceState after = ResourceState::CopyDest;  // an image's state after the batch; Common: the general layout of a texture without data
        bool clear = false;                             // a clear at creation of an image in the general layout, no staging
    };
    struct UploadBatch { QueueType queue = QueueType::Graphics; VkCommandPool pool = VK_NULL_HANDLE; VkCommandBuffer cb = VK_NULL_HANDLE; std::vector<BufferHandle> staging; std::vector<std::shared_ptr<void>> leases; std::uint64_t bytes = 0, value = 0; };
    void append_upload(const UploadCopy& c, std::uint64_t bytes);  // under upload_mutex_ alone; a crossed cap is handled after it
    void flush_locked();
    void upload_part(std::vector<UploadCopy>& copies, std::uint64_t bytes, QueueType queue);
    bool begin_work(UploadBatch& batch, QueueType queue);
    bool end_work(UploadBatch& batch);
    bool submit_work(UploadBatch& batch, int wait_queue, std::uint64_t wait_value, bool copies);
    void keep_work(UploadBatch& batch, std::uint64_t value);
    bool graphics_acquire(std::span<const Crossing> ranges, std::uint64_t value);
    bool acquire_returns(std::uint64_t through);
    bool submit_lists(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& out);
    void discard_work(UploadBatch& batch);
    struct NewImage { std::uint32_t mips, layers; };
    struct TransferWork {
        explicit TransferWork(VulkanDevice& owner) : device(owner) {}
        ~TransferWork() { reset(); }
        void reset() {
            device.discard_work(release);
            device.discard_work(before);
            device.discard_work(after);
            released.clear();
            fresh.clear();
        }
        VulkanDevice& device;
        UploadBatch release, before, after;
        std::vector<Crossing> released;
        std::unordered_map<VkImage, NewImage> fresh;
    };
    bool prepare_transfer(TransferWork& work, std::vector<Crossing>& ranges);
    bool recover_images(std::span<CommandList* const> lists, bool fallback);
    void setup_image_locked(VkImage image);
    void copy_error(std::string_view where, VkResult result);
    VkResult submit_copy(VkQueue queue, const VkSubmitInfo& info, bool transfer);
    void reclaim_locked();                                           // under upload_mutex_: completed batches give back staging, pool and buffer
    void make_room(bool flush);
    void drop_copies(std::vector<UploadCopy>& copies, std::uint64_t bytes, std::string_view where, bool lost);
    void record_copies(VkCommandBuffer cb, std::span<const UploadCopy> copies, std::vector<Crossing>* returns);
    void destroy_staging(BufferHandle h);
    // A range of a shared block, or memory of its own for a large resource or one the driver wants alone (`buffer` or `image` names it).
    bool allocate(const VkMemoryRequirements2& req, bool dedicated, MemoryKind kind, VkBuffer buffer, VkImage image, Allocation& out, std::string_view what, bool lazy = false);
    void release(Allocation& a);
    std::uint32_t pick_type(std::uint32_t bits, MemoryKind kind, bool lazy = false) const;
    void destroy_buffer(VkBufferRec& b);
    void destroy_texture(VkTextureRec& t);
    void destroy_query_pool(VkQueryPoolRec& p);
    bool init_frame_spans();                       // under span_mutex_: the query pool, the readback and the command pool
    bool make_transfer_pair(std::uint32_t idx);
    bool make_span_pair(std::uint32_t idx);        // under span_mutex_
    void destroy_frame_spans(bool lost = false);
    bool create_descriptor_heap();
    // The swapchain on the surface's current size and transform, the old one handed over.
    enum class Built : std::uint8_t { Yes, NoSize, Failed };
    Built build_swapchain(VkSwapchainRec& rec);
    void release_swapchain(VkSwapchainRec& rec, bool surface);
    void consume_acquire_locked(VkSwapchainRec& rec);  // under submit_mutex_
    VkSemaphore binary_semaphore(VkResult& result);
    // The heap's element `element` of `binding` (0 samplers, 2 textures, 7 buffers) names the object; one of the three is set.
    void write_heap(std::uint32_t binding, std::uint32_t element, VkSampler sampler, VkImageView view, VkBuffer buffer);
    bool create_fixed_tables(const VkDescriptorSetLayoutBinding* heap, const VkDescriptorSetLayoutBinding* tables);
    VkDescriptorSet fixed_set(std::uint64_t& content);
    [[nodiscard]] std::string table_limit(std::uint32_t entries, const char* limit, std::uint32_t value) const {
        return fixed_tables_ ? ": its " + std::to_string(entries) + " entries are in use, the fixed tables of a device with " + limit + " " + std::to_string(value) + " hold no more" : std::string();
    }
    // a destroyed resource leaves the fixed tables at once: no later set names it
    void leave_fixed_tables(std::uint32_t binding, std::uint32_t element) { if (fixed_tables_ && element != kInvalidBindless) write_heap(binding, element, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); }
    // The heap's element of a released texture (binding 2) or buffer (7) names nothing: a null descriptor, or without them the white texture and a zeroed buffer.
    // Called with a pool's lock held, so it reads no pool.
    void leave_heap(std::uint32_t binding, std::uint32_t element);
    bool create_no_buffer();
    bool pipeline_layout(const VulkanShader& first, const VulkanShader* second, VkShaderStageFlags stages, VkPipelineRec& p, std::string_view what);
    // The pipeline from the archive that lists `key`, else made and kept in this device's own cache.
    template <typename Make> VkResult cached_pipeline(std::uint64_t key, Make&& make);
    // A pipeline taken from those made ahead, named for the description that took it.
    PipelineHandle named_ahead(PipelineHandle h, std::string_view name);
    void load_pipeline_archives();
    void destroy_pipeline(VkPipelineRec& p);
    VkQueue vk_queue(QueueType q) const noexcept { return queues_[queue_index_[static_cast<int>(q)]]; }

    Capabilities caps_;
    bool surface_ext_ = false, swapchain_ext_ = false, fault_ext_ = false;
    bool colorspace_ext_ = false;
    bool fragment_stores_ = false;  // fragmentStoresAndAtomics: fragment stages write storage textures
    bool extended_formats_ = false;
    bool write_without_format_ = false;  // shaderStorageImageWriteWithoutFormat: write-only storage textures at all  // shaderStorageImageExtendedFormats: a read-write texture may declare the extended formats
    bool headless_ext_ = false;  // VK_EXT_headless_surface: swapchains without a window (the tests')
    bool budget_ext_ = false;    // VK_EXT_memory_budget: what the process may still take of a heap
    bool timing_ext_ = false;    // VK_GOOGLE_display_timing: a present carries its image's timestamp (set_present_time)
    std::atomic<std::uint64_t> first_use_transitions_{0}, images_acquired_{0}, pass_dependencies_{0};
    std::atomic<bool> fault_reported_{false};
    mutable std::atomic<bool> lost_{false};
    void report_fault();  // a lost device's own account (VK_EXT_device_fault), once
    Pool<VkSwapchainRec> swapchains_;
    mutable std::mutex swapchain_mutex_;
    mutable std::mutex query_mutex_;  // protects VkQueryPoolRec::last_fence and written between submit and resolve_timestamps
    // Per-frame GPU span timestamp ring: start/end command buffers recorded once each at a pair's first use, resolved without waiting.
    static constexpr std::uint32_t kSpanFrames = static_cast<std::uint32_t>(FrameRuns::kKept);
    static constexpr std::uint32_t kSpanPairs = 512;
    struct SpanPair {
        QueueType queue = QueueType::Graphics;
        std::uint64_t fence = 0;
        std::uint64_t frame = ~std::uint64_t{0};
        bool transfer = false;
    };
    struct FrameSpanRecord {
        std::uint64_t frame = ~std::uint64_t{0};
        std::uint64_t max_fence[3] = {};
        std::vector<std::uint32_t> pairs;
        bool overflowed = false;
    };
    struct SpanToken {
        bool touched = false, active = false, rec_was_reset = false;
        VkCommandBuffer first = VK_NULL_HANDLE, last = VK_NULL_HANDLE;
        QueueType queue = QueueType::Graphics;
        std::uint32_t idx = 0;
        std::uint64_t frame = 0, saved_rec_frame = ~std::uint64_t{0};
        std::uint64_t saved_rec_fence[3] = {};
        bool saved_rec_overflowed = false;
        std::vector<std::uint32_t> saved_rec_pairs;
        SpanPair saved_span_pair{};
        std::uint64_t evicted_frame = ~std::uint64_t{0};
        bool saved_evicted_overflowed = false;
    };
    SpanToken begin_span_submit(QueueType queue, std::uint64_t value, bool transfer);
    void rollback_span_submit(SpanToken& tok);
    // The tick a reading counts from and its nanoseconds, so runs on both sides of a counter's wrap keep their order.
    struct SpanBase { std::uint64_t tick = 0; std::int64_t ns = 0; bool set = false; };
    enum class RunsRead : std::uint8_t { None, Pending, Read };
    RunsRead read_frame_runs(std::uint64_t frame, SpanBase& origin, std::vector<GpuRun>& runs) const;  // appends
    bool read_earlier_runs(std::uint64_t frame, SpanBase& origin, std::vector<GpuRun>& merged) const;
    mutable std::mutex span_mutex_;
    VkQueryPool span_query_pool_ = VK_NULL_HANDLE;
    VkBuffer span_readback_buffer_ = VK_NULL_HANDLE;
    Allocation span_readback_memory_;
    void* span_mapped_ = nullptr;
    VkCommandPool span_cmd_pool_ = VK_NULL_HANDLE, transfer_span_pool_ = VK_NULL_HANDLE;
    VkQueryPool transfer_queries_ = VK_NULL_HANDLE;
    std::vector<std::array<VkCommandBuffer, 2>> transfer_pairs_;
    std::vector<VkCommandBuffer> span_start_cbs_;
    std::vector<VkCommandBuffer> span_end_cbs_;
    std::array<SpanPair, kSpanPairs> span_pairs_{};
    std::array<FrameSpanRecord, kSpanFrames> frame_spans_{};
    std::uint32_t span_next_ = 0, span_made_ = 0;  // pairs recorded so far
    std::uint64_t span_newest_ = 0;                // the newest frame with a timed submission
    std::uint32_t span_cap_ = kSpanPairs;
    bool span_failed_ = false;
    std::vector<VkSemaphore> pending_acquires_;  // signalled by acquires no submission waited for yet; the next graphics submit waits for them, under submit_mutex_
    // An empty graphics batch that waits for `waits` and signals the timeline and `signal`; under submit_mutex_.
    VkResult submit_waits_locked(std::span<const VkSemaphore> waits, VkSemaphore signal);
    std::vector<std::pair<VkSemaphore, std::uint64_t>> acquire_semaphores_;  // free again once the graphics queue passed the value; ~0 while pending
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT messenger_ = VK_NULL_HANDLE;
    bool layer_ = false, mirror_clamp_ = false, anisotropy_ = false;
    std::uint32_t api_version_ = 0;
    VkPhysicalDeviceLimits limits_{};
    VkPhysicalDeviceMemoryProperties memory_props_{};
    std::vector<VkFormatFeatureFlags> format_features_;
    std::vector<VkFormatFeatureFlags2> format_features2_;  // optimal tiling, VkFormatProperties3
    bool texture_bc_ = false, texture_astc_ = false, texture_etc2_ = false;  // the compression features the device was created with
    VkQueue queues_[3] = {};
    std::uint32_t queue_count_ = 0;
    std::uint32_t queue_index_[3] = {};
    VkSemaphore timeline_[3] = {};
    std::uint64_t pending_wait_[3][3] = {};
    std::uint64_t buffer_upload_ = 0, buffer_waited_[3] = {};
    std::uint64_t upload_value_ = 0;          // graphics work that the other queues must see
    std::uint64_t upload_waited_[3] = {};     // what each queue's submits waited for of it
    std::vector<VkSemaphore> held_semaphores_;  // under submit_mutex_: vulkan_faults::hold_next_graphics_submit
    mutable std::atomic<std::uint64_t> gpu_failures_{0};
    std::atomic<std::uint64_t> validation_messages_{0};
    std::atomic<bool> copy_failed_{false};
    std::atomic<std::uint64_t> refused_{0};
    mutable std::atomic<VkResult> counter_error_{VK_SUCCESS};
    mutable std::mutex submit_mutex_;
    std::mutex lists_mutex_, views_mutex_;
    mutable std::mutex upload_mutex_;
    mutable std::mutex memory_mutex_;
    std::vector<UploadCopy> pending_copies_;   // under upload_mutex_
    std::uint64_t pending_bytes_ = 0;          // under upload_mutex_
    std::deque<UploadBatch> in_flight_;        // under upload_mutex_, oldest first
    std::uint64_t in_flight_bytes_ = 0;        // under upload_mutex_
    std::vector<Crossing> returns_;  // recorded copies released to the drawing family, under submit_mutex_
    std::unordered_map<VkImage, NewImage> new_images_;  // under upload_mutex_ until first use
    std::vector<Crossing> abandoned_;  // released on graphics before a refused Copy submit
    bool last_copy_transfer_ = true;
    std::atomic<std::uint64_t> transfer_submits_{0}, graphics_copies_{0}, acquired_ranges_{0};
    std::vector<UploadBatch> spare_batches_;   // reclaimed pools and buffers, under upload_mutex_
    std::atomic<bool> uploads_closed_{false};  // the device was lost with copies pending: creates with data make nothing
    std::atomic<std::uint32_t> staging_ranges_{0};  // staging buffers in the shared blocks, counted without a lock for report()
    std::vector<std::unique_ptr<MemoryBlock>> blocks_;
    std::vector<std::unique_ptr<VulkanCommandList>> lists_;
    struct RetiredPools { QueueType queue = QueueType::Graphics; std::uint64_t value = 0; VkCommandPool pool = VK_NULL_HANDLE; std::vector<VkDescriptorPool> sets; };
    std::mutex retired_mutex_;
    std::vector<RetiredPools> retired_pools_;
    bool independent_blend_ = false;
    bool wireframe_fill_ = false;
    bool count_state_leaks_ = false;  // Mesa's lavapipe: a count draw's count buffer stays on the later indirect draws of its command buffer
    BufferHandle one_count_;          // a count of 1 those draws read instead
    IndexAllocator samplers_idx_;
    BufferHandle table_textures_, table_samplers_, table_buffers_;
    VkDescriptorSetLayout tables_layout_ = VK_NULL_HANDLE, heap_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool tables_pool_ = VK_NULL_HANDLE, heap_pool_ = VK_NULL_HANDLE;
    std::mutex heap_mutex_;
    static constexpr std::uint32_t kNoFixedSet = 0xFFFFFFFFu;
    struct FixedSet { VkDescriptorSet set = VK_NULL_HANDLE; bool free = true; };
    bool fixed_tables_ = false;
    DeviceClass class_ = DeviceClass::Heap;
    BoundedTables bounded_;  // vk13-bounded: what the fixed arrays hold
    std::vector<VkSampler> fixed_samplers_;
    std::vector<VkImageView> fixed_views_;
    std::vector<VkBuffer> fixed_buffers_;
    std::vector<FixedSet> fixed_sets_;
    std::vector<VkDescriptorPool> fixed_pools_;
    VkSampler fixed_sampler_ = VK_NULL_HANDLE;
    BufferHandle fixed_buffer_;
    bool null_descriptor_ = false;               // the heap takes null descriptors (robustness2's nullDescriptor)
    std::atomic<VkImageView> heap_white_{VK_NULL_HANDLE};  // the view at element 0 while its texture lives
    VkBuffer no_buffer_ = VK_NULL_HANDLE;                  // fixed_buffer_'s buffer, for the device's life
    std::atomic<std::uint64_t> fixed_content_{1};
    std::uint64_t fixed_written_ = 0;
    std::uint32_t fixed_current_ = kNoFixedSet;
    // the pipeline cache: this device's own archive and the ones other devices stored, each with its stamped key list
    struct CacheHeader { std::uint32_t vendor = 0, device = 0; std::uint8_t uuid[VK_UUID_SIZE] = {}; } cache_header_;
    VkPipelineCache own_cache_ = VK_NULL_HANDLE;
    std::vector<VkPipelineCache> loaded_caches_;
    std::unordered_map<std::uint64_t, VkPipelineCache> cached_;
    std::unordered_map<std::uint64_t, std::uint32_t> loaded_index_;  // a key a loaded archive lists: add_loaded_archive's index of it
    std::unordered_set<std::uint64_t> own_keys_;
    std::string archive_name_;
    std::uint64_t identity_ = 0;  // the device and driver of cache_header_
    bool cache_dirty_ = false;
    core::MemoryDeviceSource memory_source_;
    std::mutex cache_mutex_, flush_mutex_;
    friend class VulkanCommandList;
};

VKAPI_ATTR VkBool32 VKAPI_CALL on_validation_message(VkDebugUtilsMessageSeverityFlagBitsEXT severity, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
    if (user != nullptr) static_cast<VulkanDevice*>(user)->count_validation_message();
    std::string text = "vulkan validation: ";
    if (data != nullptr && data->pMessageIdName != nullptr) { text += data->pMessageIdName; text += ": "; }
    if (data != nullptr && data->pMessage != nullptr) text += data->pMessage;
    core::emit(severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? core::Severity::Error : core::Severity::Warning, "rhi", text);
    return VK_FALSE;
}

VkDebugUtilsMessengerCreateInfoEXT messenger_info(void* user) {
    VkDebugUtilsMessengerCreateInfoEXT mi{};
    mi.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    mi.pfnUserCallback = &on_validation_message;
    mi.pUserData = user;
    return mi;
}

bool VulkanDevice::create_instance() {
    api_.vkGetInstanceProcAddr = loader_entry();
    if (api_.vkGetInstanceProcAddr == nullptr) { core::emit(core::Severity::Warning, "rhi", "no Vulkan loader (libvulkan) on this machine"); return false; }
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetInstanceProcAddr(VK_NULL_HANDLE, #name));
    JAGE_VK_GLOBAL(JAGE_VK_LOAD)
#undef JAGE_VK_LOAD
    std::uint32_t version = make_version(1, 0);
    if (api_.vkEnumerateInstanceVersion != nullptr) (void)api_.vkEnumerateInstanceVersion(&version);
    if (api_.vkCreateInstance == nullptr || version < kApiVersion) { core::emit(core::Severity::Warning, "rhi", "the Vulkan loader is older than Vulkan 1.3"); return false; }
    std::vector<const char*> layers, extensions;
    if (validation_) {
        std::uint32_t n = 0;
        (void)api_.vkEnumerateInstanceLayerProperties(&n, nullptr);
        std::vector<VkLayerProperties> props(n);
        (void)api_.vkEnumerateInstanceLayerProperties(&n, props.data());
        for (const VkLayerProperties& p : props) if (std::strcmp(p.layerName, "VK_LAYER_KHRONOS_validation") == 0) layer_ = true;
        if (layer_) { layers.push_back("VK_LAYER_KHRONOS_validation"); g_validation_devices.fetch_add(1, std::memory_order_relaxed); }
        else core::emit(core::Severity::Warning, "rhi", "validation requested but the Vulkan validation layer (VK_LAYER_KHRONOS_validation) is not installed");
        n = 0;
        (void)api_.vkEnumerateInstanceExtensionProperties(layer_ ? "VK_LAYER_KHRONOS_validation" : nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> exts(n);
        (void)api_.vkEnumerateInstanceExtensionProperties(layer_ ? "VK_LAYER_KHRONOS_validation" : nullptr, &n, exts.data());
        for (const VkExtensionProperties& e : exts) if (std::strcmp(e.extensionName, VK_EXT_DEBUG_UTILS_EXTENSION_NAME) == 0) debug_utils_ = true;
        if (debug_utils_) extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        std::string sync;
        if (layer_ && platform::get_env("JAGE_VULKAN_SYNC_VALIDATION", sync) && sync == "1") {
            for (const auto& e : exts) if (std::strcmp(e.extensionName, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME) == 0) sync_validation_ = true;
            if (sync_validation_) extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
        }
    }
    {
        // a window's surface: the activity's ANativeWindow or the X11 window (manual 08, "Vulkan swapchain"); a surface without a window where the loader offers one
        std::uint32_t n = 0;
        (void)api_.vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
        std::vector<VkExtensionProperties> exts(n);
        (void)api_.vkEnumerateInstanceExtensionProperties(nullptr, &n, exts.data());
        bool surface = false, window = false, headless = false;
#if defined(__ANDROID__)
        constexpr const char* kWindowSurface = "VK_KHR_android_surface";
#else
        constexpr const char* kWindowSurface = "VK_KHR_xlib_surface";
#endif
        for (const VkExtensionProperties& e : exts) {
            surface = surface || std::strcmp(e.extensionName, VK_KHR_SURFACE_EXTENSION_NAME) == 0;
            if (std::strcmp(e.extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0) colorspace_ext_ = true;
            window = window || std::strcmp(e.extensionName, kWindowSurface) == 0;
            headless = headless || std::strcmp(e.extensionName, VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME) == 0;
        }
        surface_ext_ = surface && window;
        if (surface_ext_) extensions.insert(extensions.end(), {VK_KHR_SURFACE_EXTENSION_NAME, kWindowSurface});
#if defined(__ANDROID__)
        else core::emit(core::Severity::Warning, "rhi", "the Vulkan loader offers no VK_KHR_android_surface: the device presents to no window");
#endif
        headless_ext_ = surface && headless;
        if (headless_ext_ && !surface_ext_) extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        if (headless_ext_) extensions.push_back(VK_EXT_HEADLESS_SURFACE_EXTENSION_NAME);
        surface_ext_ = surface_ext_ || headless_ext_;
        if (surface_ext_ && colorspace_ext_) extensions.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    }
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = name_.c_str();
    app.pEngineName = "JAGE";
    app.apiVersion = kApiVersion;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.data();
    ci.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();
    const VkDebugUtilsMessengerCreateInfoEXT mi = messenger_info(this);
    if (debug_utils_) ci.pNext = &mi;  // the messages of instance creation and destruction
    const VkValidationFeatureEnableEXT feature = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validation{};
    if (sync_validation_) {
        validation.sType = VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT;
        validation.enabledValidationFeatureCount = 1;
        validation.pEnabledValidationFeatures = &feature;
        validation.pNext = ci.pNext;
        ci.pNext = &validation;
    }
    if (const VkResult vr = api_.vkCreateInstance(&ci, nullptr, &instance_); vr != VK_SUCCESS) { core::emit(core::Severity::Warning, "rhi", "vkCreateInstance failed: " + vk_result_text(vr)); return false; }
    keep_instance_libraries();
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetInstanceProcAddr(instance_, #name));
    JAGE_VK_INSTANCE(JAGE_VK_LOAD)
    if (debug_utils_) { JAGE_VK_DEBUG(JAGE_VK_LOAD) }
    if (surface_ext_) { JAGE_VK_SURFACE(JAGE_VK_LOAD) JAGE_VK_PLATFORM_SURFACE(JAGE_VK_LOAD) }
    if (headless_ext_) { JAGE_VK_HEADLESS_SURFACE(JAGE_VK_LOAD) }
#undef JAGE_VK_LOAD
    if (debug_utils_ && api_.vkCreateDebugUtilsMessengerEXT != nullptr) (void)api_.vkCreateDebugUtilsMessengerEXT(instance_, &mi, nullptr, &messenger_);
    return api_.vkEnumeratePhysicalDevices != nullptr && api_.vkCreateDevice != nullptr && api_.vkGetDeviceProcAddr != nullptr;
}

bool VulkanDevice::pick_physical_device() {
    std::uint32_t n = 0;
    (void)api_.vkEnumeratePhysicalDevices(instance_, &n, nullptr);
    std::vector<VkPhysicalDevice> all(n);
    (void)api_.vkEnumeratePhysicalDevices(instance_, &n, all.data());
    std::string transfer_mode;
    (void)platform::get_env("JAGE_VULKAN_TRANSFER", transfer_mode);
    int best_rank = -1;
    for (VkPhysicalDevice pd : all) {
        VkPhysicalDeviceProperties props{};
        api_.vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < kApiVersion) continue;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !desc_.allow_software) continue;
        std::uint32_t qn = 0;
        api_.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, nullptr);
        std::vector<VkQueueFamilyProperties> families(qn);
        api_.vkGetPhysicalDeviceQueueFamilyProperties(pd, &qn, families.data());
        std::uint32_t family = qn;
        for (std::uint32_t i = 0; i < qn && family == qn; ++i)
            if ((families[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) family = i;
        if (family == qn) continue;
        const int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                       : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
        if (rank <= best_rank) continue;
        best_rank = rank;
        physical_ = pd;
        family_ = family;
        copy_family_ = family;
        if (transfer_mode != "0" && transfer_mode != "simulate") {
            for (std::uint32_t i = 0; i < qn; ++i) {
                constexpr VkQueueFlags work = VK_QUEUE_TRANSFER_BIT | VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
                if (families[i].queueCount == 0 || (families[i].queueFlags & work) != VK_QUEUE_TRANSFER_BIT) continue;
                if (copy_family_ == family) copy_family_ = i;
                if ((families[i].queueFlags & (VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR)) != 0) continue;
                copy_family_ = i;
                break;
            }
        }
        transfer_ = copy_family_ != family || transfer_mode == "simulate";
        granularity_ = transfer_mode == "simulate" ? VkExtent3D{4, 4, 1} : families[copy_family_].minImageTransferGranularity;
        copy_timestamp_bits_ = families[copy_family_].timestampValidBits;
        queue_count_ = std::min(transfer_ ? 2u : 3u, families[family].queueCount);
        timestamp_bits_ = families[family].timestampValidBits;
        api_version_ = props.apiVersion;
        limits_ = props.limits;
        cache_header_.vendor = props.vendorID;
        cache_header_.device = props.deviceID;
        std::memcpy(cache_header_.uuid, props.pipelineCacheUUID, VK_UUID_SIZE);
        caps_.device_name = props.deviceName;
        caps_.vendor_id = props.vendorID;
        caps_.device_id = props.deviceID;
        char raw_drv[32];
        std::snprintf(raw_drv, sizeof raw_drv, "%u.%u.%u (0x%x)", static_cast<unsigned>((props.driverVersion >> 22) & 0x3FFu),
                      static_cast<unsigned>((props.driverVersion >> 12) & 0x3FFu), static_cast<unsigned>(props.driverVersion & 0xFFFu),
                      static_cast<unsigned>(props.driverVersion));
        caps_.driver_version = raw_drv;
        facts_.vulkan = true;
        facts_.vendor_id = props.vendorID;
        facts_.device_name = props.deviceName;
        facts_.vulkan_api = props.apiVersion;
        facts_.driver_version = props.driverVersion;
        caps_.storage_offset_alignment = props.limits.minStorageBufferOffsetAlignment;
        caps_.max_storage_range = props.limits.maxStorageBufferRange;
        caps_.max_compute_invocations = std::min(props.limits.maxComputeWorkGroupInvocations, props.limits.maxComputeWorkGroupSize[0]);
        caps_.max_compute_shared_bytes = props.limits.maxComputeSharedMemorySize;
        caps_.max_compute_storage_blocks = props.limits.maxPerStageDescriptorStorageBuffers;
        caps_.max_compute_image_uniforms = props.limits.maxPerStageDescriptorStorageImages;
        caps_.software = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        caps_.unified_memory = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    }
    if (physical_ == VK_NULL_HANDLE) { core::emit(core::Severity::Warning, "rhi", "no Vulkan 1.3 device with a graphics and compute queue"); return false; }
    if (headless_ext_) {
        VkPhysicalDeviceVulkan12Properties p12{};
        p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
        VkPhysicalDeviceProperties2 p2{};
        p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        p2.pNext = &p12;
        api_.vkGetPhysicalDeviceProperties2(physical_, &p2);
        // the loader offers the headless surface when any driver has it; only Mesa's drivers do, and a surface of it crashes others
        constexpr VkDriverId kMesa[] = {VK_DRIVER_ID_MESA_RADV, VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, VK_DRIVER_ID_MESA_LLVMPIPE, VK_DRIVER_ID_MESA_TURNIP,
                                        VK_DRIVER_ID_MESA_V3DV, VK_DRIVER_ID_MESA_PANVK, VK_DRIVER_ID_MESA_VENUS, VK_DRIVER_ID_MESA_DOZEN, VK_DRIVER_ID_MESA_NVK,
                                        VK_DRIVER_ID_IMAGINATION_OPEN_SOURCE_MESA, VK_DRIVER_ID_MESA_HONEYKRISP, VK_DRIVER_ID_MESA_KOSMICKRISP,
                                        VK_DRIVER_ID_MESA_GFXSTREAM};
        headless_ext_ = std::find(std::begin(kMesa), std::end(kMesa), p12.driverID) != std::end(kMesa);
    }
    fill_android_identity(facts_);
    return true;
}

bool VulkanDevice::create_logical_device() {
    std::vector<VkExtensionProperties> exts;
    {
        std::uint32_t n = 0;
        (void)api_.vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, nullptr);
        exts.resize(n);
        (void)api_.vkEnumerateDeviceExtensionProperties(physical_, nullptr, &n, exts.data());
    }
    const auto has = [&exts](const char* name) { return std::any_of(exts.begin(), exts.end(), [name](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; }); };
    VkPhysicalDeviceFaultFeaturesEXT ffault{};
    ffault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
    VkPhysicalDeviceVulkan13Features f13{};
    f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    VkPhysicalDeviceVulkan12Features f12{};
    f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    f12.pNext = &f13;
    VkPhysicalDeviceVulkan11Features f11{};
    f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    f11.pNext = &f12;
    VkPhysicalDeviceFeatures2 f2{};
    f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    f2.pNext = &f11;
    if (has(VK_EXT_DEVICE_FAULT_EXTENSION_NAME)) f13.pNext = &ffault;
    VkPhysicalDeviceRobustness2FeaturesEXT frobust{};
    frobust.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    const char* const robustness = has("VK_KHR_robustness2") ? "VK_KHR_robustness2" : has(VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) ? VK_EXT_ROBUSTNESS_2_EXTENSION_NAME : nullptr;
    if (robustness != nullptr) { frobust.pNext = f2.pNext; f2.pNext = &frobust; }
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR fbary{};
    fbary.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR;
    if (has(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME)) { fbary.pNext = f2.pNext; f2.pNext = &fbary; }
    api_.vkGetPhysicalDeviceFeatures2(physical_, &f2);
    const VkPhysicalDeviceFeatures& f = f2.features;
    facts_.dynamic_rendering = f13.dynamicRendering == VK_TRUE;
    facts_.synchronization2 = f13.synchronization2 == VK_TRUE;
    facts_.maintenance4 = f13.maintenance4 == VK_TRUE;
    facts_.timeline_semaphore = f12.timelineSemaphore == VK_TRUE;
    facts_.host_query_reset = f12.hostQueryReset == VK_TRUE;
    facts_.runtime_descriptor_array = f12.runtimeDescriptorArray == VK_TRUE;
    facts_.partially_bound = f12.descriptorBindingPartiallyBound == VK_TRUE;
    facts_.sampled_image_update_after_bind = f12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
    facts_.storage_buffer_update_after_bind = f12.descriptorBindingStorageBufferUpdateAfterBind == VK_TRUE;
    facts_.update_unused_while_pending = f12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
    facts_.sampled_image_array_dynamic_indexing = f.shaderSampledImageArrayDynamicIndexing == VK_TRUE;
    facts_.storage_buffer_array_dynamic_indexing = f.shaderStorageBufferArrayDynamicIndexing == VK_TRUE;
    facts_.shader_draw_parameters = f11.shaderDrawParameters == VK_TRUE;
    facts_.sampled_images = limits_.maxPerStageDescriptorSampledImages;
    facts_.samplers = limits_.maxPerStageDescriptorSamplers;
    facts_.storage_buffers = limits_.maxPerStageDescriptorStorageBuffers;
    facts_.storage_images = limits_.maxPerStageDescriptorStorageImages;
    facts_.bound_sets = limits_.maxBoundDescriptorSets;
    facts_.stage_resources = limits_.maxPerStageResources;
    // the class decides heap or fixed tables (manual 08, "Device classes"); a forced class this device cannot take is restrict_to_class's refusal
    const LimitProfile* profile = desc_.limit_profile.empty() ? nullptr : find_limit_profile(desc_.limit_profile);
    const DeviceFacts facts = profile != nullptr ? limited_facts(facts_, *profile) : facts_;
    const std::span<const DeviceClass> runs = backend_classes(Backend::Vulkan);
    const bool asked = std::find(runs.begin(), runs.end(), desc_.device_class) != runs.end() && meets_class(desc_.device_class, facts);
    class_ = asked ? desc_.device_class : strongest_class(facts, runs);
    if (class_ == DeviceClass::None) {
        std::string lacks;
        for (const DeviceClass c : runs) lacks += (lacks.empty() ? "" : "; ") + std::string("for ") + std::string(device_class_name(c)) + " it lacks " + missing_requirements(c, facts);
        core::emit(core::Severity::Warning, "rhi", "the Vulkan device " + facts_.device_name + " meets no class it runs: " + lacks);
        return false;
    }
    fixed_tables_ = class_ == DeviceClass::Vk13Bounded;
    if (fixed_tables_) bounded_ = bounded_table_sizes(facts);
    mirror_clamp_ = f12.samplerMirrorClampToEdge == VK_TRUE;
    anisotropy_ = f.samplerAnisotropy == VK_TRUE;
    independent_blend_ = f.independentBlend == VK_TRUE;
    caps_.independent_blend = independent_blend_;
    wireframe_fill_ = f.fillModeNonSolid == VK_TRUE;
    caps_.wireframe_fill = wireframe_fill_;
    // wireframe (fillModeNonSolid) and draws with a count (draw_count) are enabled where the device supports them
    caps_.draw_count = f12.drawIndirectCount == VK_TRUE && f.multiDrawIndirect == VK_TRUE && f.drawIndirectFirstInstance == VK_TRUE && f11.shaderDrawParameters == VK_TRUE &&
                       limits_.maxDrawIndirectCount >= (1u << 16);
    VkPhysicalDeviceVulkan13Features e13{};
    e13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    e13.dynamicRendering = e13.synchronization2 = e13.maintenance4 = VK_TRUE;
    VkPhysicalDeviceVulkan12Features e12{};
    e12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    e12.pNext = &e13;
    e12.timelineSemaphore = e12.hostQueryReset = VK_TRUE;
    e12.runtimeDescriptorArray = e12.descriptorBindingPartiallyBound = e12.descriptorBindingUpdateUnusedWhilePending = fixed_tables_ ? VK_FALSE : VK_TRUE;
    e12.descriptorBindingSampledImageUpdateAfterBind = e12.descriptorBindingStorageBufferUpdateAfterBind = fixed_tables_ ? VK_FALSE : VK_TRUE;
    e12.shaderSampledImageArrayNonUniformIndexing = fixed_tables_ ? VK_FALSE : f12.shaderSampledImageArrayNonUniformIndexing;
    caps_.non_uniform_textures = e12.shaderSampledImageArrayNonUniformIndexing == VK_TRUE;
    e12.samplerMirrorClampToEdge = f12.samplerMirrorClampToEdge;
    e12.scalarBlockLayout = f12.scalarBlockLayout;
    e12.uniformBufferStandardLayout = f12.uniformBufferStandardLayout;
    e12.vulkanMemoryModel = f12.vulkanMemoryModel;
    e12.vulkanMemoryModelDeviceScope = f12.vulkanMemoryModelDeviceScope;
    caps_.device_scope_atomics = f12.vulkanMemoryModel != VK_TRUE || f12.vulkanMemoryModelDeviceScope == VK_TRUE;
    e12.shaderFloat16 = f12.shaderFloat16;
    e12.drawIndirectCount = caps_.draw_count ? VK_TRUE : VK_FALSE;
    VkPhysicalDeviceVulkan11Features e11{};
    e11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    e11.pNext = &e12;
    e11.shaderDrawParameters = f11.shaderDrawParameters;
    e11.storageBuffer16BitAccess = f11.storageBuffer16BitAccess;
    VkPhysicalDeviceFeatures2 e2{};
    e2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    e2.pNext = &e11;
    // no robustBufferAccess, which costs Mali buffer loads: every table and record index is bounded in the shader (manual 08)
    e2.features.samplerAnisotropy = f.samplerAnisotropy;
    e2.features.independentBlend = f.independentBlend;
    e2.features.fillModeNonSolid = wireframe_fill_ ? VK_TRUE : VK_FALSE;
    e2.features.drawIndirectFirstInstance = f.drawIndirectFirstInstance;
    e2.features.multiDrawIndirect = caps_.draw_count ? VK_TRUE : VK_FALSE;
    e2.features.imageCubeArray = f.imageCubeArray;
    e2.features.depthClamp = f.depthClamp;
    e2.features.depthBiasClamp = f.depthBiasClamp;
    e2.features.fragmentStoresAndAtomics = f.fragmentStoresAndAtomics;
    e2.features.shaderInt16 = f.shaderInt16;
    // compressed formats only with their feature on: a desktop GPU has BC, a phone ASTC LDR and ETC2; the other family's formats read unsupported
    e2.features.textureCompressionBC = f.textureCompressionBC;
    e2.features.textureCompressionASTC_LDR = f.textureCompressionASTC_LDR;
    e2.features.textureCompressionETC2 = f.textureCompressionETC2;
    texture_bc_ = f.textureCompressionBC == VK_TRUE;
    texture_astc_ = f.textureCompressionASTC_LDR == VK_TRUE;
    texture_etc2_ = f.textureCompressionETC2 == VK_TRUE;
    e2.features.shaderSampledImageArrayDynamicIndexing = e2.features.shaderStorageBufferArrayDynamicIndexing = VK_TRUE;
    e2.features.shaderUniformBufferArrayDynamicIndexing = f.shaderUniformBufferArrayDynamicIndexing;
    e2.features.shaderStorageImageArrayDynamicIndexing = f.shaderStorageImageArrayDynamicIndexing;
    e2.features.shaderStorageImageWriteWithoutFormat = f.shaderStorageImageWriteWithoutFormat;
    e2.features.shaderStorageImageReadWithoutFormat = f.shaderStorageImageReadWithoutFormat;
    e2.features.shaderStorageImageExtendedFormats = f.shaderStorageImageExtendedFormats;
    fragment_stores_ = f.fragmentStoresAndAtomics == VK_TRUE;
    write_without_format_ = f.shaderStorageImageWriteWithoutFormat == VK_TRUE;
    extended_formats_ = f.shaderStorageImageExtendedFormats == VK_TRUE;
    const float priorities[3] = {1.0f, 1.0f, 1.0f};
    VkDeviceQueueCreateInfo infos[2]{};
    VkDeviceQueueCreateInfo& qi = infos[0];
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = family_;
    qi.queueCount = queue_count_;
    qi.pQueuePriorities = priorities;
    std::vector<const char*> device_extensions;
    swapchain_ext_ = surface_ext_ && has(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (swapchain_ext_) device_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    budget_ext_ = has(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    if (budget_ext_) device_extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
    // a lost device says what it lost on: the fault's addresses and the vendor's codes
    VkPhysicalDeviceFaultFeaturesEXT efault{};
    efault.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT;
    fault_ext_ = ffault.deviceFault == VK_TRUE;
    if (fault_ext_) {
        efault.deviceFault = VK_TRUE;
        e13.pNext = &efault;
        device_extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
    }
    // a released heap element takes a null descriptor where the device has them; nothing else of robustness2 is on
    VkPhysicalDeviceRobustness2FeaturesEXT erobust{};
    erobust.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT;
    null_descriptor_ = !fixed_tables_ && robustness != nullptr && frobust.nullDescriptor == VK_TRUE;
    if (null_descriptor_) {
        erobust.nullDescriptor = VK_TRUE;
        erobust.pNext = e2.pNext;
        e2.pNext = &erobust;
        device_extensions.push_back(robustness);
    }
    // the coordinates of a pixel in its triangle, which the Scene view's wireframes read
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR ebary{};
    ebary.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR;
    caps_.shader_barycentrics = fbary.fragmentShaderBarycentric == VK_TRUE;
    if (caps_.shader_barycentrics) {
        ebary.fragmentShaderBarycentric = VK_TRUE;
        ebary.pNext = e2.pNext;
        e2.pNext = &ebary;
        device_extensions.push_back(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME);
    }
#if defined(__ANDROID__)
    // the camera's frames: hardware buffers imported with a sampler conversion of their external format, owned by a foreign queue between uses
    if (android_get_device_api_level() >= 26)
        ahb_describe_ = reinterpret_cast<AhbDescribeFn>(::dlsym(RTLD_DEFAULT, "AHardwareBuffer_describe"));
    external_ext_ = ahb_describe_ != nullptr && has(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME) && has(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME) && f11.samplerYcbcrConversion == VK_TRUE;
    if (external_ext_) {
        e11.samplerYcbcrConversion = VK_TRUE;
        device_extensions.push_back(VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME);
        device_extensions.push_back(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    }
#endif
    // a present's desired time becomes its image's timestamp, which an encoder's input surface takes as the frame's (manual 08)
    timing_ext_ = swapchain_ext_ && has(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if (timing_ext_) device_extensions.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
    if (has("VK_KHR_calibrated_timestamps")) device_extensions.push_back("VK_KHR_calibrated_timestamps");
    else if (has("VK_EXT_calibrated_timestamps")) device_extensions.push_back("VK_EXT_calibrated_timestamps");
    VkDeviceCreateInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    di.pNext = &e2;
    infos[1] = qi;
    infos[1].queueFamilyIndex = copy_family_;
    infos[1].queueCount = 1;
    di.queueCreateInfoCount = copy_family_ == family_ ? 1u : 2u;
    di.pQueueCreateInfos = infos;
    di.enabledExtensionCount = static_cast<std::uint32_t>(device_extensions.size());
    di.ppEnabledExtensionNames = device_extensions.data();
    if (const VkResult vr = api_.vkCreateDevice(physical_, &di, nullptr, &device_); vr != VK_SUCCESS) { core::emit(core::Severity::Warning, "rhi", "vkCreateDevice failed: " + vk_result_text(vr)); return false; }
    bool complete = true;
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetDeviceProcAddr(device_, #name)); complete = complete && api_.name != nullptr;
    JAGE_VK_DEVICE(JAGE_VK_LOAD)
#undef JAGE_VK_LOAD
    if (!complete) { core::emit(core::Severity::Warning, "rhi", "the Vulkan device lacks a Vulkan 1.3 entry point"); return false; }
    if (swapchain_ext_) {
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetDeviceProcAddr(device_, #name)); swapchain_ext_ = swapchain_ext_ && api_.name != nullptr;
        JAGE_VK_SWAPCHAIN(JAGE_VK_LOAD)
#undef JAGE_VK_LOAD
    }
    if (fault_ext_) {
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetDeviceProcAddr(device_, #name)); fault_ext_ = fault_ext_ && api_.name != nullptr;
        JAGE_VK_FAULT(JAGE_VK_LOAD)
#undef JAGE_VK_LOAD
    }
    if (external_ext_) {
#define JAGE_VK_LOAD(name) api_.name = reinterpret_cast<PFN_##name>(api_.vkGetDeviceProcAddr(device_, #name)); external_ext_ = external_ext_ && api_.name != nullptr;
        JAGE_VK_EXTERNAL_IMAGE(JAGE_VK_LOAD)
#undef JAGE_VK_LOAD
    }
    for (std::uint32_t i = 0; i < queue_count_; ++i) api_.vkGetDeviceQueue(device_, family_, i, &queues_[i]);
    for (int q = 0; q < 3; ++q) queue_index_[q] = std::min(static_cast<std::uint32_t>(q), queue_count_ - 1);
    if (copy_family_ != family_) {
        queue_index_[kCopy] = queue_count_++;
        api_.vkGetDeviceQueue(device_, copy_family_, 0, &queues_[queue_index_[kCopy]]);
    } else if (transfer_) queue_index_[kCopy] = 0;
    VkSemaphoreTypeCreateInfo st{};
    st.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    si.pNext = &st;
    for (int q = 0; q < 3; ++q)
        if (const VkResult vr = api_.vkCreateSemaphore(device_, &si, nullptr, &timeline_[q]); vr != VK_SUCCESS) {
            core::emit(core::Severity::Warning, "rhi", "vkCreateSemaphore failed for a queue timeline: " + vk_result_text(vr));
            return false;
        }
    return true;
}

void VulkanDevice::name_object(VkObjectType type, std::uint64_t handle, const std::string& name) const {
    if (!debug_utils_ || api_.vkSetDebugUtilsObjectNameEXT == nullptr || name.empty()) return;
    VkDebugUtilsObjectNameInfoEXT ni{};
    ni.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    ni.objectType = type;
    ni.objectHandle = handle;
    ni.pObjectName = name.c_str();
    (void)api_.vkSetDebugUtilsObjectNameEXT(device_, &ni);
}

bool VulkanDevice::init() {
    if (!create_instance() || !pick_physical_device() || !create_logical_device()) return false;
    api_.vkGetPhysicalDeviceMemoryProperties(physical_, &memory_props_);
    bool one_memory = memory_props_.memoryHeapCount != 0;  // every heap is the device's: it shares the computer's memory
    for (std::uint32_t i = 0; i < memory_props_.memoryHeapCount; ++i) one_memory = one_memory && (memory_props_.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0;
    caps_.unified_memory = caps_.unified_memory || one_memory;
    format_features_.assign(static_cast<std::size_t>(Format::Count), 0);
    format_features2_.assign(static_cast<std::size_t>(Format::Count), 0);
    for (std::size_t i = 1; i < format_features_.size(); ++i) {
        VkFormatProperties fp{};
        const VkFormat f = vk_format(static_cast<Format>(i));
        if (f == VK_FORMAT_UNDEFINED) continue;
        const Format format = static_cast<Format>(i);
        if (format_is_compressed(format) && !(format_is_astc(format) ? texture_astc_ : format_is_etc2(format) ? texture_etc2_ : texture_bc_)) continue;
        api_.vkGetPhysicalDeviceFormatProperties(physical_, f, &fp);
        format_features_[i] = fp.optimalTilingFeatures;
        VkFormatProperties3 fp3{};
        fp3.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3;
        VkFormatProperties2 fp2{};
        fp2.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        fp2.pNext = &fp3;
        api_.vkGetPhysicalDeviceFormatProperties2(physical_, f, &fp2);
        format_features2_[i] = fp3.optimalTilingFeatures;
    }
    caps_.backend = Backend::Vulkan;
    caps_.shader_code = ShaderCode::Spirv;
    caps_.hdr_targets = supports_format(Format::RGBA16Float, TextureUsage::RenderTarget | TextureUsage::Sampled);
    if (!create_descriptor_heap()) return false;
    caps_.bindless = true;
    caps_.bindless_textures = textures_idx_.capacity();
    caps_.bindless_global = textures_idx_.global();
    caps_.mesh_shaders = caps_.raytracing = false;
    caps_.timestamps = timestamp_bits_ > 0;
    for (std::uint32_t i = 0; i < memory_props_.memoryTypeCount; ++i)
        if ((memory_props_.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) == (VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) caps_.transient_attachments = true;
    caps_.async_copy = queue_index_[kCopy] != queue_index_[0];
    caps_.copy_queue_family = copy_family_;
    caps_.copy_whole_mips = transfer_ && (granularity_.width != 1 || granularity_.height != 1 || granularity_.depth != 1);
    caps_.async_compute = queue_index_[static_cast<int>(QueueType::Compute)] != queue_index_[static_cast<int>(QueueType::Graphics)];
    caps_.max_texture_size = limits_.maxImageDimension2D;
    caps_.max_texture_layers = limits_.maxImageArrayLayers;
    caps_.sample_counts = target_sample_counts(desc_.target_limits, limits_.framebufferColorSampleCounts & limits_.framebufferDepthSampleCounts & 0xFu);
    caps_.storage_textures = write_without_format_;  // a write-only texture's SPIR-V names no format (manual 07)
    caps_.fragment_storage_textures = write_without_format_ && fragment_stores_;
    caps_.timestamp_period_ns = static_cast<double>(limits_.timestampPeriod);
    caps_.frame_gpu_span = timestamp_bits_ > 0 && limits_.timestampPeriod > 0.0f;  // the ring is made by the first submit a consumer times
    caps_.sampler_lod_bias = true;
    for (std::uint32_t h = 0; h < memory_props_.memoryHeapCount; ++h)
        if ((memory_props_.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) caps_.device_memory = std::max<std::uint64_t>(caps_.device_memory, memory_props_.memoryHeaps[h].size);
    if (!anisotropy_) core::emit(core::Severity::Info, "rhi", "the Vulkan device has no sampler anisotropy: samplers filter without it");
    if (!mirror_clamp_) core::emit(core::Severity::Info, "rhi", "the Vulkan device has no mirror-clamp-to-edge address mode: MirrorOnce samples as MirrorRepeat");
    core::emit(core::Severity::Info, "rhi", std::string("the Vulkan device samples ") + (texture_astc_ ? "ASTC LDR" : "no ASTC") + ", " + (texture_etc2_ ? "ETC2" : "no ETC2") + " and " + (texture_bc_ ? "BC" : "no BC") + " textures");
    cache_dir_ = pipeline_cache_folder("vulkan");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    (void)platform::create_directories(cache_dir_);
    if (count_state_leaks_) {
        const std::uint32_t one = 1;
        BufferDesc bd;
        bd.size = sizeof one;
        bd.usage = BufferUsage::Indirect;
        bd.memory = MemoryKind::Upload;
        bd.name = "jage one draw count";
        one_count_ = create_buffer_impl(bd, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(&one), sizeof one), false);
        if (!one_count_.valid()) return fail("the Vulkan device gave no buffer for the draw count of lavapipe's indirect draws");
    }
    load_pipeline_archives();
    if (own_cache_ == VK_NULL_HANDLE) return false;
    const core::DeviceMemoryModel mem_model = caps_.software ? core::DeviceMemoryModel::SoftwareHostMemory : core::DeviceMemoryModel::SeparateDeviceMemory;
    memory_source_ = make_memory_device_source(this, "vkAllocateMemory", mem_model, 0);
    return true;
}

// Set 1 holds the handle tables, set 2 the descriptor heap the handles index (manual 07, "Vulkan binding layout").
bool VulkanDevice::create_descriptor_heap() {
    VkPhysicalDeviceVulkan12Properties p12{};
    p12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
    VkPhysicalDeviceProperties2 p2{};
    p2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    p2.pNext = &p12;
    api_.vkGetPhysicalDeviceProperties2(physical_, &p2);
    caps_.depth_resolve_farthest = (p12.supportedDepthResolveModes & VK_RESOLVE_MODE_MAX_BIT) != 0;
    caps_.depth_resolve_min = (p12.supportedDepthResolveModes & VK_RESOLVE_MODE_MIN_BIT) != 0;
    const auto info_end = std::find(p12.driverInfo, p12.driverInfo + VK_MAX_DRIVER_INFO_SIZE, '\0');
    const std::string_view info(p12.driverInfo, static_cast<std::size_t>(info_end - p12.driverInfo));
    if (!info.empty()) caps_.driver_version = std::string(info) + " [" + caps_.driver_version + "]";
    count_state_leaks_ = caps_.draw_count && p12.driverID == VK_DRIVER_ID_MESA_LLVMPIPE;
    // set 0 and the seven tables of set 1 also count against the per-stage limits
    constexpr std::uint32_t kOthers = kMaxParameterBuffers + kTableBindings;
    std::uint32_t textures = std::min({desc_.bindless_textures, p12.maxDescriptorSetUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSampledImages});
    std::uint32_t buffers = std::min({desc_.bindless_buffers, p12.maxDescriptorSetUpdateAfterBindStorageBuffers, p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers - std::min(kOthers, p12.maxPerStageDescriptorUpdateAfterBindStorageBuffers)});
    const std::uint32_t samplers = fixed_tables_ ? std::min({desc_.bindless_samplers, bounded_.samplers, limits_.maxDescriptorSetSamplers})
                                                 : std::min({desc_.bindless_samplers, p12.maxDescriptorSetUpdateAfterBindSamplers, p12.maxPerStageDescriptorUpdateAfterBindSamplers});
    const std::uint64_t room = p12.maxPerStageUpdateAfterBindResources > samplers + kOthers ? p12.maxPerStageUpdateAfterBindResources - samplers - kOthers : 0;
    if (static_cast<std::uint64_t>(textures) + buffers > room) textures = buffers = static_cast<std::uint32_t>(room / 2);
    if (!fixed_tables_ && (textures < desc_.bindless_textures || buffers < desc_.bindless_buffers || samplers < desc_.bindless_samplers))
        core::emit(core::Severity::Warning, "rhi", "the Vulkan device's descriptor limits hold " + std::to_string(textures) + " textures, " + std::to_string(buffers) + " buffers and " + std::to_string(samplers) + " samplers in its tables");
    if (fixed_tables_) {
        // the per-set limits count a whole pipeline layout: its own parameters and the tables come off
        const auto left = [](std::uint32_t limit, std::uint32_t others) { return limit > others ? limit - others : 0u; };
        textures = std::min({desc_.bindless_textures, bounded_.textures, left(limits_.maxDescriptorSetSampledImages, kMaxParameterTextures)});
        buffers = std::min({desc_.bindless_buffers, bounded_.buffers, left(limits_.maxDescriptorSetStorageBuffers, kOthers)});
    }
    if (textures == 0 || buffers == 0 || samplers == 0) return fail("the Vulkan device has no room for the descriptor heap");
    const auto table = [&](std::uint32_t entries, const char* name, BufferHandle& out) {
        BufferDesc bd;
        bd.size = table_bytes(entries);
        bd.usage = BufferUsage::Storage;
        bd.memory = MemoryKind::Upload;
        bd.name = name;
        out = create_buffer_impl(bd, {}, false);
        if (!out.valid()) return false;
        std::memset(buffers_.get(out)->mapped, 0, static_cast<std::size_t>(bd.size));  // an entry never written names heap element 0
        return true;
    };
    if (!table(kBindlessTableTextures, "jage bindless textures", table_textures_) || !table(kBindlessTableSamplers, "jage bindless samplers", table_samplers_) ||
        !table(kBindlessTableBuffers, "jage bindless buffers", table_buffers_))
        return false;
    // fixed tables are one window that every draw reads whole: all of it is the global range
    textures_idx_.reset(textures, fixed_tables_ ? textures : std::min(desc_.bindless_global, textures), buffers_.get(table_textures_)->mapped);
    texture_table_ = &textures_idx_;
    buffers_idx_.reset(buffers, fixed_tables_ ? buffers : std::min(desc_.bindless_global, buffers), buffers_.get(table_buffers_)->mapped);
    samplers_idx_.reset(samplers);
    VkDescriptorSetLayoutBinding tb[kTableBindings] = {};
    for (std::uint32_t i = 0; i < kTableBindings; ++i) tb[i] = VkDescriptorSetLayoutBinding{i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_ALL, nullptr};
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = kTableBindings;
    li.pBindings = tb;
    if (const VkResult vr = api_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &tables_layout_); vr != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout failed for the handle tables: " + vk_result_text(vr));
    const VkDescriptorSetLayoutBinding hb[3] = {{0, VK_DESCRIPTOR_TYPE_SAMPLER, samplers, VK_SHADER_STAGE_ALL, nullptr},
                                                {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, textures, VK_SHADER_STAGE_ALL, nullptr},
                                                {7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, buffers, VK_SHADER_STAGE_ALL, nullptr}};
    const VkDescriptorBindingFlags heap_flags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    const VkDescriptorBindingFlags flags[3] = {heap_flags, heap_flags, heap_flags};
    if (fixed_tables_) return create_fixed_tables(hb, tb);
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO;
    fi.bindingCount = 3;
    fi.pBindingFlags = flags;
    li.pNext = &fi;
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    li.bindingCount = 3;
    li.pBindings = hb;
    if (const VkResult vr = api_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &heap_layout_); vr != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout failed for the descriptor heap: " + vk_result_text(vr));
    const VkDescriptorPoolSize table_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kTableBindings};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = 1;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &table_size;
    if (const VkResult vr = api_.vkCreateDescriptorPool(device_, &pi, nullptr, &tables_pool_); vr != VK_SUCCESS) return fail("vkCreateDescriptorPool failed for the handle tables: " + vk_result_text(vr));
    const VkDescriptorPoolSize heap_sizes[3] = {{VK_DESCRIPTOR_TYPE_SAMPLER, samplers}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, textures}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, buffers}};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pi.poolSizeCount = 3;
    pi.pPoolSizes = heap_sizes;
    if (const VkResult vr = api_.vkCreateDescriptorPool(device_, &pi, nullptr, &heap_pool_); vr != VK_SUCCESS) return fail("vkCreateDescriptorPool failed for the descriptor heap: " + vk_result_text(vr));
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorSetCount = 1;
    ai.descriptorPool = tables_pool_;
    ai.pSetLayouts = &tables_layout_;
    if (const VkResult vr = api_.vkAllocateDescriptorSets(device_, &ai, &tables_set_); vr != VK_SUCCESS) return fail("vkAllocateDescriptorSets failed for the handle tables: " + vk_result_text(vr));
    ai.descriptorPool = heap_pool_;
    ai.pSetLayouts = &heap_layout_;
    if (const VkResult vr = api_.vkAllocateDescriptorSets(device_, &ai, &heap_set_); vr != VK_SUCCESS) return fail("vkAllocateDescriptorSets failed for the descriptor heap: " + vk_result_text(vr));
    // the five texture views read one table, so bindings 0 to 3 and 6 name one buffer
    const VkBuffer tables[kTableBindings] = {buffers_.get(table_textures_)->buffer, buffers_.get(table_textures_)->buffer, buffers_.get(table_textures_)->buffer,
                                             buffers_.get(table_textures_)->buffer, buffers_.get(table_samplers_)->buffer, buffers_.get(table_buffers_)->buffer,
                                             buffers_.get(table_textures_)->buffer};
    VkDescriptorBufferInfo infos[kTableBindings];
    VkWriteDescriptorSet writes[kTableBindings] = {};
    for (std::uint32_t i = 0; i < kTableBindings; ++i) {
        infos[i] = VkDescriptorBufferInfo{tables[i], 0, VK_WHOLE_SIZE};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = tables_set_;
        writes[i].dstBinding = i;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    api_.vkUpdateDescriptorSets(device_, kTableBindings, writes, 0, nullptr);
    return null_descriptor_ || create_no_buffer();
}

void VulkanDevice::write_heap(std::uint32_t binding, std::uint32_t element, VkSampler sampler, VkImageView view, VkBuffer buffer) {
    VkDescriptorImageInfo image{sampler, view, view != VK_NULL_HANDLE ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED};
    const VkDescriptorBufferInfo bi{buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = heap_set_;
    w.dstBinding = binding;
    w.dstArrayElement = element;
    w.descriptorCount = 1;
    w.descriptorType = binding == 0 ? VK_DESCRIPTOR_TYPE_SAMPLER : binding == 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    if (binding == 7) w.pBufferInfo = &bi;
    else w.pImageInfo = &image;
    std::lock_guard lock(heap_mutex_);
    if (fixed_tables_) {
        if (binding == 0) fixed_samplers_[element] = sampler;
        else if (binding == 2) fixed_views_[element] = view;
        else fixed_buffers_[element] = buffer;
        fixed_content_.fetch_add(1, std::memory_order_release);
        return;
    }
    api_.vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
}

bool VulkanDevice::create_no_buffer() {
    BufferDesc bd;
    bd.size = 256;
    bd.usage = BufferUsage::Storage;
    bd.memory = MemoryKind::Upload;
    bd.name = "jage bindless no buffer";
    fixed_buffer_ = create_buffer_impl(bd, {}, false);
    if (!fixed_buffer_.valid()) return false;
    std::memset(buffers_.get(fixed_buffer_)->mapped, 0, static_cast<std::size_t>(bd.size));
    no_buffer_ = buffers_.get(fixed_buffer_)->buffer;
    return true;
}

void VulkanDevice::leave_heap(std::uint32_t binding, std::uint32_t element) {
    if (fixed_tables_ || element == kInvalidBindless) return;
    if (null_descriptor_) { write_heap(binding, element, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE); return; }
    if (binding == 2) {
        if (element == 0) heap_white_.store(VK_NULL_HANDLE, std::memory_order_release);
        else if (const VkImageView white = heap_white_.load(std::memory_order_acquire); white != VK_NULL_HANDLE) write_heap(2, element, VK_NULL_HANDLE, white, VK_NULL_HANDLE);
        return;
    }
    if (no_buffer_ != VK_NULL_HANDLE) write_heap(7, element, VK_NULL_HANDLE, VK_NULL_HANDLE, no_buffer_);
}

bool VulkanDevice::create_fixed_tables(const VkDescriptorSetLayoutBinding* heap, const VkDescriptorSetLayoutBinding* tables) {
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 3;
    li.pBindings = heap;
    if (const VkResult vr = api_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &heap_layout_); vr != VK_SUCCESS) return fail("vkCreateDescriptorSetLayout failed for the fixed tables: " + vk_result_text(vr));
    fixed_samplers_.assign(heap[0].descriptorCount, VK_NULL_HANDLE);
    fixed_views_.assign(heap[1].descriptorCount, VK_NULL_HANDLE);
    fixed_buffers_.assign(heap[2].descriptorCount, VK_NULL_HANDLE);
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = VK_LOD_CLAMP_NONE;
    if (const VkResult vr = api_.vkCreateSampler(device_, &si, nullptr, &fixed_sampler_); vr != VK_SUCCESS) return fail("vkCreateSampler failed for the fixed tables: " + vk_result_text(vr));
    if (!create_no_buffer()) return false;
    const VkDescriptorPoolSize table_size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kTableBindings};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = 1;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &table_size;
    if (const VkResult vr = api_.vkCreateDescriptorPool(device_, &pi, nullptr, &tables_pool_); vr != VK_SUCCESS) return fail("vkCreateDescriptorPool failed for the handle tables: " + vk_result_text(vr));
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorSetCount = 1;
    ai.descriptorPool = tables_pool_;
    ai.pSetLayouts = &tables_layout_;
    if (const VkResult vr = api_.vkAllocateDescriptorSets(device_, &ai, &tables_set_); vr != VK_SUCCESS) return fail("vkAllocateDescriptorSets failed for the handle tables: " + vk_result_text(vr));
    const VkBuffer texture_table = buffers_.get(table_textures_)->buffer;
    const VkBuffer bound[kTableBindings] = {texture_table, texture_table, texture_table, texture_table, buffers_.get(table_samplers_)->buffer, buffers_.get(table_buffers_)->buffer, texture_table};
    VkDescriptorBufferInfo infos[kTableBindings];
    VkWriteDescriptorSet writes[kTableBindings] = {};
    for (std::uint32_t i = 0; i < kTableBindings; ++i) {
        infos[i] = VkDescriptorBufferInfo{bound[i], 0, VK_WHOLE_SIZE};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = tables_set_;
        writes[i].dstBinding = tables[i].binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    api_.vkUpdateDescriptorSets(device_, kTableBindings, writes, 0, nullptr);
    return true;
}

// The set of the tables' present content: written once, never while a list may read it; its predecessor waits out the frames in flight.
VkDescriptorSet VulkanDevice::fixed_set(std::uint64_t& content) {
    std::uint32_t retired = kNoFixedSet;
    VkDescriptorSet set = VK_NULL_HANDLE;
    {
        std::lock_guard lock(heap_mutex_);
        content = fixed_content_.load(std::memory_order_acquire);
        if (fixed_current_ != kNoFixedSet && fixed_written_ == content) return fixed_sets_[fixed_current_].set;
        const VkImageView white = fixed_views_.empty() ? VK_NULL_HANDLE : fixed_views_[0];
        if (white == VK_NULL_HANDLE) { (void)fail("the fixed tables have no texture at index 0 to stand in for an unused entry"); return VK_NULL_HANDLE; }
        std::uint32_t at = kNoFixedSet;
        for (std::uint32_t i = 0; i < fixed_sets_.size() && at == kNoFixedSet; ++i) if (fixed_sets_[i].free) at = i;
        if (at == kNoFixedSet) {
            constexpr std::uint32_t kSetsPerPool = 4;
            const VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_SAMPLER, kSetsPerPool * static_cast<std::uint32_t>(fixed_samplers_.size())},
                                                   {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSetsPerPool * static_cast<std::uint32_t>(fixed_views_.size())},
                                                   {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSetsPerPool * static_cast<std::uint32_t>(fixed_buffers_.size())}};
            VkDescriptorPoolCreateInfo pi{};
            pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            pi.maxSets = kSetsPerPool;
            pi.poolSizeCount = 3;
            pi.pPoolSizes = sizes;
            VkDescriptorPool pool = VK_NULL_HANDLE;
            if (const VkResult vr = api_.vkCreateDescriptorPool(device_, &pi, nullptr, &pool); vr != VK_SUCCESS) { (void)fail("vkCreateDescriptorPool failed for the fixed tables: " + vk_result_text(vr)); return VK_NULL_HANDLE; }
            fixed_pools_.push_back(pool);
            const VkDescriptorSetLayout layouts[kSetsPerPool] = {heap_layout_, heap_layout_, heap_layout_, heap_layout_};
            VkDescriptorSet sets[kSetsPerPool] = {};
            VkDescriptorSetAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            ai.descriptorPool = pool;
            ai.descriptorSetCount = kSetsPerPool;
            ai.pSetLayouts = layouts;
            if (const VkResult vr = api_.vkAllocateDescriptorSets(device_, &ai, sets); vr != VK_SUCCESS) { (void)fail("vkAllocateDescriptorSets failed for the fixed tables: " + vk_result_text(vr)); return VK_NULL_HANDLE; }
            at = static_cast<std::uint32_t>(fixed_sets_.size());
            for (VkDescriptorSet s : sets) fixed_sets_.push_back(FixedSet{s, true});
        }
        std::vector<VkDescriptorImageInfo> samplers(fixed_samplers_.size()), views(fixed_views_.size());
        std::vector<VkDescriptorBufferInfo> buffers(fixed_buffers_.size());
        const VkBuffer no_buffer = buffers_.get(fixed_buffer_)->buffer;
        for (std::size_t i = 0; i < samplers.size(); ++i) samplers[i] = VkDescriptorImageInfo{fixed_samplers_[i] != VK_NULL_HANDLE ? fixed_samplers_[i] : fixed_sampler_, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        for (std::size_t i = 0; i < views.size(); ++i) views[i] = VkDescriptorImageInfo{VK_NULL_HANDLE, fixed_views_[i] != VK_NULL_HANDLE ? fixed_views_[i] : white, VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL};
        for (std::size_t i = 0; i < buffers.size(); ++i) buffers[i] = VkDescriptorBufferInfo{fixed_buffers_[i] != VK_NULL_HANDLE ? fixed_buffers_[i] : no_buffer, 0, VK_WHOLE_SIZE};
        set = fixed_sets_[at].set;
        VkWriteDescriptorSet w[3] = {};
        for (VkWriteDescriptorSet& x : w) { x.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; x.dstSet = set; }
        w[0].dstBinding = 0; w[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; w[0].descriptorCount = static_cast<std::uint32_t>(samplers.size()); w[0].pImageInfo = samplers.data();
        w[1].dstBinding = 2; w[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[1].descriptorCount = static_cast<std::uint32_t>(views.size()); w[1].pImageInfo = views.data();
        w[2].dstBinding = 7; w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER; w[2].descriptorCount = static_cast<std::uint32_t>(buffers.size()); w[2].pBufferInfo = buffers.data();
        api_.vkUpdateDescriptorSets(device_, 3, w, 0, nullptr);
        fixed_sets_[at].free = false;
        retired = fixed_current_;
        fixed_current_ = at;
        fixed_written_ = content;
    }
    if (retired != kNoFixedSet) {
        Deferred d{Deferred::Backend, {}};
        d.backend_token = retired;
        defer(d);
    }
    return set;
}

VulkanDevice::~VulkanDevice() {
    memory_source_.reset();
    drop_ahead();
    if (device_ != VK_NULL_HANDLE) {
        pipeline_cache_flush();  // a player keeps what it compiled without calling the flush
        (void)api_.vkDeviceWaitIdle(device_);
        swapchains_.each_alive([&](Handle, VkSwapchainRec& r) { release_swapchain(r, true); });
        for (const auto& [sem, value] : acquire_semaphores_) api_.vkDestroySemaphore(device_, sem, nullptr);
        acquire_semaphores_.clear();
        std::vector<Deferred> rest = std::move(pending_);
        for (FrameRecord& f : frames_) rest.insert(rest.end(), f.deferred.begin(), f.deferred.end());
        frames_.clear();
        for (const Deferred& d : rest) release_deferred(d);
        buffers_.each_alive([&](Handle, VkBufferRec& b) { destroy_buffer(b); });
        textures_.each_alive([&](Handle, VkTextureRec& t) { destroy_texture(t); });
        samplers_.each_alive([&](Handle, VkSamplerRec& s) { api_.vkDestroySampler(device_, s.sampler, nullptr); s.sampler = VK_NULL_HANDLE; });
        pools_.each_alive([&](Handle, VkQueryPoolRec& p) { destroy_query_pool(p); });
        destroy_frame_spans(lost_.load(std::memory_order_acquire));
        pipelines_.each_alive([&](Handle, VkPipelineRec& p) { destroy_pipeline(p); });
        for (const std::unique_ptr<ExternalConversion>& c : conversions_) destroy_conversion(*c);
        conversions_.clear();
        lists_.clear();
        free_retired_pools(true);
        if (own_cache_ != VK_NULL_HANDLE) api_.vkDestroyPipelineCache(device_, own_cache_, nullptr);
        for (VkPipelineCache c : loaded_caches_) api_.vkDestroyPipelineCache(device_, c, nullptr);
        for (VkDescriptorPool dp : {tables_pool_, heap_pool_}) if (dp != VK_NULL_HANDLE) api_.vkDestroyDescriptorPool(device_, dp, nullptr);
        for (VkDescriptorPool dp : fixed_pools_) api_.vkDestroyDescriptorPool(device_, dp, nullptr);
        if (fixed_sampler_ != VK_NULL_HANDLE) api_.vkDestroySampler(device_, fixed_sampler_, nullptr);
        for (VkDescriptorSetLayout dl : {tables_layout_, heap_layout_}) if (dl != VK_NULL_HANDLE) api_.vkDestroyDescriptorSetLayout(device_, dl, nullptr);
        for (const UploadBatch& b : in_flight_) api_.vkDestroyCommandPool(device_, b.pool, nullptr);
        for (const UploadBatch& b : spare_batches_) api_.vkDestroyCommandPool(device_, b.pool, nullptr);
        in_flight_.clear();
        spare_batches_.clear();
        pending_copies_.clear();
        for (const std::unique_ptr<MemoryBlock>& b : blocks_) {
            if (b->mapped != nullptr) api_.vkUnmapMemory(device_, b->memory);
            api_.vkFreeMemory(device_, b->memory, nullptr);
        }
        blocks_.clear();
        for (VkSemaphore s : timeline_) if (s != VK_NULL_HANDLE) api_.vkDestroySemaphore(device_, s, nullptr);
        for (VkSemaphore s : held_semaphores_) api_.vkDestroySemaphore(device_, s, nullptr);
        {
            std::lock_guard held(g_hold_mutex);
            if (g_held.device == device_) g_held = HeldQueue{};
        }
        api_.vkDestroyDevice(device_, nullptr);
    }
    if (messenger_ != VK_NULL_HANDLE) api_.vkDestroyDebugUtilsMessengerEXT(instance_, messenger_, nullptr);
    if (instance_ != VK_NULL_HANDLE) api_.vkDestroyInstance(instance_, nullptr);
}

std::uint32_t VulkanDevice::pick_type(std::uint32_t bits, MemoryKind kind, bool lazy) const {
    const VkMemoryPropertyFlags required = lazy ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT
                                         : kind == MemoryKind::Device ? VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT : VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags preferred = kind == MemoryKind::Readback ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT : 0;
    std::uint32_t found = ~0u;
    for (std::uint32_t i = 0; i < memory_props_.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) == 0) continue;
        const VkMemoryPropertyFlags f = memory_props_.memoryTypes[i].propertyFlags;
        if ((f & required) != required) continue;
        if ((f & preferred) == preferred) return i;
        if (found == ~0u) found = i;
    }
    return found;
}

bool VulkanDevice::allocate(const VkMemoryRequirements2& req, bool dedicated, MemoryKind kind, VkBuffer buffer, VkImage image, Allocation& out, std::string_view what, bool lazy) {
    const VkMemoryRequirements& r = req.memoryRequirements;
    const bool linear = buffer != VK_NULL_HANDLE;  // buffers and optimal images never share a block, so bufferImageGranularity never applies
    const std::uint32_t lazy_type = lazy ? pick_type(r.memoryTypeBits, kind, true) : ~0u;
    if (lazy_type != ~0u) dedicated = true;  // a lazily allocated block per image: its commitment is the image's
    const std::uint32_t type = lazy_type != ~0u ? lazy_type : pick_type(r.memoryTypeBits, kind);
    if (type == ~0u) return fail(std::string(what) + ": no Vulkan memory type for the resource");
    const VkMemoryPropertyFlags flags = memory_props_.memoryTypes[type].propertyFlags;
    const std::uint64_t heap = memory_props_.memoryHeaps[memory_props_.memoryTypes[type].heapIndex].size;
    const std::uint64_t block_bytes = std::max<std::uint64_t>(std::min(kBlockBytes, std::bit_floor(std::max<std::uint64_t>(heap / 8, 1))), 1ull << 20);
    std::lock_guard lock(memory_mutex_);
    if (!dedicated && r.size <= block_bytes / 2) {
        for (const std::unique_ptr<MemoryBlock>& b : blocks_) {
            if (b->dedicated || b->type != type || b->linear != linear) continue;
            const std::uint64_t at = b->ranges.allocate(r.size, std::max<std::uint64_t>(r.alignment, 1));
            if (at != BlockAllocator::kNoRange) { out.block = b.get(); out.offset = at; return true; }
        }
    } else {
        dedicated = true;
    }
    if (blocks_.size() >= limits_.maxMemoryAllocationCount) return fail(std::string(what) + ": the device's memory allocation count is used up");
    auto block = std::make_unique<MemoryBlock>();
    std::uint64_t shared_bytes = kFirstBlockBytes;
    if (!dedicated)
        for (const std::unique_ptr<MemoryBlock>& b : blocks_)
            if (!b->dedicated && b->type == type && b->linear == linear) shared_bytes += b->size;
    block->size = dedicated ? r.size : std::min(block_bytes, std::max(std::bit_floor(shared_bytes), std::bit_ceil(r.size)));
    block->type = type;
    block->linear = linear;
    block->dedicated = dedicated;
    block->lazy = lazy_type != ~0u;
    VkMemoryDedicatedAllocateInfo da{};
    da.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    da.buffer = buffer;
    da.image = image;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = dedicated ? &da : nullptr;
    ai.allocationSize = block->size;
    ai.memoryTypeIndex = type;
    if (const VkResult vr = api_.vkAllocateMemory(device_, &ai, nullptr, &block->memory); vr != VK_SUCCESS) {
        if (what.empty() && vr == VK_ERROR_OUT_OF_DEVICE_MEMORY) return false;  // BufferDesc::may_fail
        return fail(std::string(what.empty() ? "create_buffer" : what) + ": vkAllocateMemory failed: " + vk_result_text(vr));
    }
    if ((flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        void* p = nullptr;
        if (const VkResult vr = api_.vkMapMemory(device_, block->memory, 0, VK_WHOLE_SIZE, 0, &p); vr != VK_SUCCESS) {
            api_.vkFreeMemory(device_, block->memory, nullptr);
            return fail(std::string(what) + ": vkMapMemory failed: " + vk_result_text(vr));
        }
        block->mapped = static_cast<std::uint8_t*>(p);
    }
    block->ranges.reset(block->size);
    out.offset = block->ranges.allocate(r.size, std::max<std::uint64_t>(r.alignment, 1));
    out.block = block.get();
    blocks_.push_back(std::move(block));
    return true;
}

void VulkanDevice::release(Allocation& a) {
    if (!a.valid()) return;
    std::lock_guard lock(memory_mutex_);
    MemoryBlock* b = a.block;
    (void)b->ranges.free(a.offset);
    a = Allocation{};
    if (b->ranges.live_ranges() != 0 && !b->dedicated) return;
    // one empty shared block of the first size stays as its kind's spare; a larger one, which a peak made, goes back
    if (!b->dedicated) {
        std::size_t empty_of_kind = 0;
        for (const std::unique_ptr<MemoryBlock>& o : blocks_) if (!o->dedicated && o->type == b->type && o->linear == b->linear && o->ranges.live_ranges() == 0) ++empty_of_kind;
        if (empty_of_kind < 2 && b->size <= kFirstBlockBytes) return;
    }
    for (auto it = blocks_.begin(); it != blocks_.end(); ++it) {
        if (it->get() != b) continue;
        if (b->mapped != nullptr) api_.vkUnmapMemory(device_, b->memory);
        api_.vkFreeMemory(device_, b->memory, nullptr);
        blocks_.erase(it);
        return;
    }
}

void VulkanDevice::destroy_staging(BufferHandle h) {
    if (buffers_.retire(h) == nullptr) return;
    buffers_.recycle_with(h, [&](VkBufferRec& b) {
        if (b.memory.valid()) {
            account_buffer_removed_live(b.desc.size);
            if (!b.memory.block->dedicated) staging_ranges_.fetch_sub(1, std::memory_order_relaxed);
        }
        destroy_buffer(b);
    });
}

void VulkanDevice::append_upload(const UploadCopy& c, std::uint64_t bytes) {
    bool over_pending = false, over_flight = false;
    {
        std::lock_guard lock(upload_mutex_);
        reclaim_locked();
        if (c.clear) setup_image_locked(c.image);
        pending_copies_.push_back(c);
        pending_bytes_ += bytes;
        uploads_.pending.store(pending_bytes_, std::memory_order_relaxed);
        over_pending = pending_bytes_ > desc_.upload_pending_cap;
        over_flight = in_flight_bytes_ > desc_.upload_in_flight_cap;
    }
    if (over_pending || over_flight) make_room(over_pending);
}

void VulkanDevice::reclaim_locked() {
    if (in_flight_.empty()) return;
    const std::uint64_t graphics = completed_value(QueueType::Graphics);
    const std::uint64_t copy = transfer_ ? completed_value(QueueType::Copy) : 0;
    for (auto it = in_flight_.begin(); it != in_flight_.end();) {
        if (it->value > (it->queue == QueueType::Copy ? copy : graphics)) { ++it; continue; }
        UploadBatch b = std::move(*it);
        it = in_flight_.erase(it);
        for (const BufferHandle staging : b.staging) destroy_staging(staging);
        b.staging.clear();
        b.leases.clear();
        (void)api_.vkResetCommandPool(device_, b.pool, 0);
        in_flight_bytes_ -= b.bytes;
        uploads_.reclaimed.fetch_add(b.bytes, std::memory_order_relaxed);
        b.bytes = b.value = 0;
        spare_batches_.push_back(std::move(b));
    }
    uploads_.set_in_flight(in_flight_bytes_);
}

void VulkanDevice::drop_copies(std::vector<UploadCopy>& copies, std::uint64_t bytes, std::string_view where, bool lost) {
    for (const UploadCopy& c : copies) if (c.staging.valid()) destroy_staging(c.staging);
    copies.clear();
    uploads_.dropped.fetch_add(bytes, std::memory_order_relaxed);
    if (lost && !uploads_closed_.exchange(true, std::memory_order_acq_rel))
        core::emit(core::Severity::Error, "rhi", "the copies of creates with data and the clears at creation pending at " + std::string(where) + " were dropped (" + std::to_string(bytes) + " bytes); a create with data after it makes nothing");
}

void VulkanDevice::record_copies(VkCommandBuffer cb, std::span<const UploadCopy> copies, std::vector<Crossing>* returns) {
    bool buffers = false;
    for (const UploadCopy& c : copies) {
        if (c.image == VK_NULL_HANDLE) {
            const VkBufferCopy region{c.from, c.at, c.size};
            api_.vkCmdCopyBuffer(cb, c.src, c.dst_buffer, 1, &region);
            buffers = true;
            continue;
        }
        if (c.clear) {
            const StateUse common = state_use(ResourceState::Common, false);
            VkImageMemoryBarrier2 ib = image_barrier(c.image, c.aspect, common.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            ib.srcStageMask = common.stages;
            ib.srcAccessMask = common.access;
            record_barrier(api_, cb, &ib, nullptr, nullptr);
            const VkClearColorValue zero{};
            const VkImageSubresourceRange range{c.aspect, 0, 1, 0, 1};
            api_.vkCmdClearColorImage(cb, c.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
            const StateUse use = state_use(c.after, false);
            VkImageMemoryBarrier2 rb = image_barrier(c.image, c.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, use.layout, use.stages, use.access);
            rb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            rb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            record_barrier(api_, cb, &rb, nullptr, nullptr);
            continue;
        }
        if (c.after == ResourceState::Common) {
            // the state of a new texture is Common, the general layout
            const VkImageMemoryBarrier2 ib = image_barrier(c.image, c.aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, kAnyAccess);
            record_barrier(api_, cb, &ib, nullptr, nullptr);
            continue;
        }
        // mip 0 of layer 0, tightly packed; the texture stays in CopyDest, as on D3D12, unless it asked ShaderRead
        const VkImageMemoryBarrier2 ib = image_barrier(c.image, c.aspect, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        record_barrier(api_, cb, &ib, nullptr, nullptr);
        api_.vkCmdCopyBufferToImage(cb, c.src, c.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c.region);
        if (returns != nullptr) {
            Crossing range;
            range.image = c.image;
            range.before = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            range.after = state_use(c.after, false).layout;
            returns->push_back(range);
        } else if (c.after == ResourceState::ShaderRead) {
            const StateUse read = state_use(ResourceState::ShaderRead, false);
            VkImageMemoryBarrier2 rb = image_barrier(c.image, c.aspect, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, read.layout, read.stages, read.access);
            rb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            rb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            record_barrier(api_, cb, &rb, nullptr, nullptr);
        }
    }
    if (buffers) {
        // later commands of every queue see the bytes: the state after an upload is Common
        VkMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.dstAccessMask = kAnyAccess;
        record_barrier(api_, cb, nullptr, nullptr, &mb);
    }
}

void VulkanDevice::setup_image_locked(VkImage image) {
    if (new_images_.erase(image) == 0) return;
    UploadCopy setup;
    setup.image = image;
    setup.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    setup.after = ResourceState::Common;
    pending_copies_.push_back(setup);
}

void VulkanDevice::flush_locked() {
    std::vector<UploadCopy> copies;
    std::uint64_t bytes = 0;
    {
        std::lock_guard lock(upload_mutex_);
        copies.swap(pending_copies_);
        bytes = std::exchange(pending_bytes_, 0);
        uploads_.pending.store(0, std::memory_order_relaxed);
    }
    if (copies.empty()) return;
    if (lost_.load(std::memory_order_acquire)) { drop_copies(copies, bytes, "a lost device", true); return; }
    if (!transfer_) {
        upload_part(copies, bytes, QueueType::Graphics);
        return;
    }
    std::vector<UploadCopy> graphics;
    const auto on_graphics = [](const UploadCopy& c) {
        return c.image != VK_NULL_HANDLE && (!c.staging.valid() || c.aspect != VK_IMAGE_ASPECT_COLOR_BIT);
    };
    for (const UploadCopy& c : copies) if (on_graphics(c)) graphics.push_back(c);
    std::erase_if(copies, on_graphics);
    std::uint64_t graphics_bytes = 0;
    for (const UploadCopy& c : graphics) graphics_bytes += c.size;
    if (!copies.empty()) upload_part(copies, bytes - graphics_bytes, QueueType::Copy);
    if (!graphics.empty()) upload_part(graphics, graphics_bytes, QueueType::Graphics);
}

void VulkanDevice::copy_error(std::string_view where, VkResult result) {
    ++gpu_failures_;
    copy_failed_.store(true);
    (void)fail(std::string(where) + " failed: " + vk_result_text(result) + ", the copies and clears keep no contents");
    if (result == VK_ERROR_DEVICE_LOST) report_fault();
}

void VulkanDevice::discard_work(UploadBatch& batch) {
    if (batch.pool != VK_NULL_HANDLE) api_.vkDestroyCommandPool(device_, batch.pool, nullptr);
    batch.pool = VK_NULL_HANDLE;
    batch.cb = VK_NULL_HANDLE;
}

bool VulkanDevice::begin_work(UploadBatch& batch, QueueType queue) {
    if (batch.pool == VK_NULL_HANDLE) {
        std::lock_guard lock(upload_mutex_);
        reclaim_locked();
        const auto spare = std::find_if(spare_batches_.begin(), spare_batches_.end(), [queue](const UploadBatch& b) { return b.queue == queue; });
        if (spare != spare_batches_.end()) {
            batch = std::move(*spare);
            spare_batches_.erase(spare);
        }
    }
    batch.queue = queue;
    const auto failed = [&](std::string_view what, VkResult r) {
        discard_work(batch);
        copy_error(what, r);
        return false;
    };
    if (batch.pool == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.queueFamilyIndex = queue == QueueType::Copy ? copy_family_ : family_;
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (const VkResult r = api_.vkCreateCommandPool(device_, &pi, nullptr, &batch.pool); r != VK_SUCCESS) return failed("uploads: vkCreateCommandPool", r);
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = batch.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (const VkResult r = api_.vkAllocateCommandBuffers(device_, &ai, &batch.cb); r != VK_SUCCESS) return failed("uploads: vkAllocateCommandBuffers", r);
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (const VkResult r = api_.vkBeginCommandBuffer(batch.cb, &bi); r != VK_SUCCESS) return failed("uploads: vkBeginCommandBuffer", r);
    return true;
}

bool VulkanDevice::end_work(UploadBatch& batch) {
    const VkResult r = api_.vkEndCommandBuffer(batch.cb);
    if (r == VK_SUCCESS) return true;
    discard_work(batch);
    copy_error("uploads: vkEndCommandBuffer", r);
    return false;
}

void VulkanDevice::keep_work(UploadBatch& batch, std::uint64_t value) {
    batch.value = value;
    std::lock_guard lock(upload_mutex_);
    in_flight_bytes_ += batch.bytes;
    in_flight_.push_back(std::move(batch));
    batch.pool = VK_NULL_HANDLE;
    batch.cb = VK_NULL_HANDLE;
    reclaim_locked();
}

VkResult VulkanDevice::submit_copy(VkQueue queue, const VkSubmitInfo& info, bool transfer) {
    JAGE_PROFILE_ZONE(transfer ? "copy: transfer family" : "copy: graphics family", "rhi");
    if (g_fail_copy.exchange(false)) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const VkResult result = api_.vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE);
    if (result == VK_SUCCESS) {
        if (transfer) ++transfer_submits_;
        else ++graphics_copies_;
        core::counter("rhi.copy_queue_family", "rhi", transfer ? copy_family_ : family_);
    }
    return result;
}

bool VulkanDevice::submit_work(UploadBatch& batch, int wait_queue, std::uint64_t wait_value, bool copies) {
    const int q = static_cast<int>(batch.queue);
    const std::uint64_t value = submitted_[q] + 1;
    const bool transfer = batch.queue == QueueType::Copy;
    SpanToken span_tok = begin_span_submit(batch.queue, value, transfer);
    const VkCommandBuffer span_cbs[3] = {span_tok.first, batch.cb, span_tok.last};
    VkTimelineSemaphoreSubmitInfo ts{};
    ts.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ts.signalSemaphoreValueCount = 1;
    ts.pSignalSemaphoreValues = &value;
    ts.waitSemaphoreValueCount = wait_value == 0 ? 0u : 1u;
    ts.pWaitSemaphoreValues = &wait_value;
    const VkPipelineStageFlags stages = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &ts;
    si.commandBufferCount = span_tok.active ? 3u : 1u;
    si.pCommandBuffers = span_tok.active ? span_cbs : &batch.cb;
    si.waitSemaphoreCount = ts.waitSemaphoreValueCount;
    si.pWaitSemaphores = &timeline_[wait_queue];
    si.pWaitDstStageMask = &stages;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &timeline_[q];
    const VkQueue queue = vk_queue(batch.queue);
    const VkResult r = copies ? submit_copy(queue, si, transfer) : api_.vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        rollback_span_submit(span_tok);
        discard_work(batch);
        copy_error("uploads: vkQueueSubmit", r);
        return false;
    }
    submitted_[q] = value;
    if (transfer) last_copy_transfer_ = true;
    else if (copies) upload_value_ = value;
    keep_work(batch, value);
    return true;
}

bool VulkanDevice::graphics_acquire(std::span<const Crossing> ranges, std::uint64_t value) {
    if (ranges.empty()) return true;
    UploadBatch work;
    if (!begin_work(work, QueueType::Graphics)) return false;
    for (const Crossing& r : ranges) r.record(api_, work.cb, copy_family_, family_, false);
    if (!end_work(work) || !submit_work(work, kCopy, value, false)) return false;
    upload_value_ = submitted_[0];
    acquired_ranges_ += ranges.size();
    return true;
}

bool VulkanDevice::acquire_returns(std::uint64_t through) {
    const auto stop = std::upper_bound(returns_.begin(), returns_.end(), through, [](std::uint64_t v, const Crossing& r) { return v < r.value; });
    if (stop == returns_.begin()) return true;
    if (lost_.load() || !graphics_acquire(std::span(returns_.begin(), stop), std::prev(stop)->value)) return false;
    returns_.erase(returns_.begin(), stop);
    return true;
}

void VulkanDevice::upload_part(std::vector<UploadCopy>& copies, std::uint64_t bytes, QueueType queue) {
    const bool transfer = queue == QueueType::Copy;
    const auto drop = [&] { drop_copies(copies, bytes, "a failed upload", lost_.load()); };
    UploadBatch batch;
    if (lost_.load() || !begin_work(batch, queue)) return drop();
    std::vector<Crossing> ranges;
    record_copies(batch.cb, copies, transfer ? &ranges : nullptr);
    for (const Crossing& r : ranges) r.record(api_, batch.cb, copy_family_, family_, true);
    if (!end_work(batch)) return drop();
    batch.bytes = bytes;
    for (UploadCopy& c : copies) {
        if (c.staging.valid()) batch.staging.push_back(c.staging);
        if (c.lease != nullptr) batch.leases.push_back(std::move(c.lease));
    }
    if (!submit_work(batch, kCopy, transfer && !last_copy_transfer_ ? submitted_[kCopy] : 0, true)) return drop();
    uploads_.batches.fetch_add(1, std::memory_order_relaxed);
    uploads_.clears.fetch_add(static_cast<std::uint64_t>(std::count_if(copies.begin(), copies.end(), [](const UploadCopy& c) { return c.clear; })), std::memory_order_relaxed);
    if (transfer && ranges.empty()) {
        buffer_upload_ = submitted_[kCopy];
    } else if (transfer) {
        if (!graphics_acquire(ranges, submitted_[kCopy])) uploads_.dropped.fetch_add(bytes, std::memory_order_relaxed);
    }
}

void VulkanDevice::make_room(bool flush) {
    for (;;) {
        std::uint64_t oldest = 0;
        QueueType queue = QueueType::Graphics;
        {
            std::lock_guard lock(upload_mutex_);
            reclaim_locked();
            if (in_flight_.empty() || in_flight_bytes_ + (flush ? pending_bytes_ : 0) <= desc_.upload_in_flight_cap) break;
            const auto first = std::find_if(in_flight_.begin(), in_flight_.end(), [](const UploadBatch& b) { return b.bytes != 0; });
            if (first == in_flight_.end()) break;
            oldest = first->value;
            queue = first->queue;
        }
        uploads_.cap_waits.fetch_add(1, std::memory_order_relaxed);
        const core::LoadWait waits("upload staging");
        wait(queue, oldest);
        if (completed_value(queue) < oldest) break;  // the device stopped: the wait said so
    }
    if (!flush) return;
    std::lock_guard lock(submit_mutex_);
    flush_locked();
}

void VulkanDevice::destroy_buffer(VkBufferRec& b) {
    if (b.buffer != VK_NULL_HANDLE) api_.vkDestroyBuffer(device_, b.buffer, nullptr);
    b.buffer = VK_NULL_HANDLE;
    release(b.memory);
}

void VulkanDevice::destroy_texture(VkTextureRec& t) {
    if (t.swapchain) {
        t.views.clear();
        t.image = VK_NULL_HANDLE;
        return;
    }
#if defined(__ANDROID__)
    if (t.conversion != nullptr) {
        if (t.external_set != VK_NULL_HANDLE) (void)api_.vkFreeDescriptorSets(device_, t.conversion->pool, 1, &t.external_set);
        t.external_set = VK_NULL_HANDLE;
        t.conversion = nullptr;
    }
#endif
    if (t.external_memory != VK_NULL_HANDLE) {
        if (t.sampled != VK_NULL_HANDLE) api_.vkDestroyImageView(device_, t.sampled, nullptr);
        if (t.image != VK_NULL_HANDLE) api_.vkDestroyImage(device_, t.image, nullptr);
        api_.vkFreeMemory(device_, t.external_memory, nullptr);  // and with it the memory's reference on the hardware buffer
        t.sampled = VK_NULL_HANDLE;
        t.image = VK_NULL_HANDLE;
        t.external_memory = VK_NULL_HANDLE;
        return;
    }
    for (const auto& v : t.views) api_.vkDestroyImageView(device_, v.second, nullptr);
    t.views.clear();
    for (const VkTextureRec::ParameterView& v : t.parameter_views) api_.vkDestroyImageView(device_, v.view, nullptr);
    t.parameter_views.clear();
    for (const VkImageView v : t.mip_views) if (v != VK_NULL_HANDLE) api_.vkDestroyImageView(device_, v, nullptr);
    t.mip_views.clear();
    if (t.sampled != VK_NULL_HANDLE) api_.vkDestroyImageView(device_, t.sampled, nullptr);
    t.sampled = VK_NULL_HANDLE;
    if (t.image != VK_NULL_HANDLE) api_.vkDestroyImage(device_, t.image, nullptr);
    t.image = VK_NULL_HANDLE;
    release(t.memory);
}

bool VulkanDevice::fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    const VkBufferRec* b = buffers_.get(h);
    if (!check_fill(b != nullptr ? &b->desc : nullptr, offset, bytes.size())) return false;
    if (uploads_closed_.load(std::memory_order_acquire) || lost_.load(std::memory_order_acquire)) return false;
    StagingPages::Range r = fill_pages_.take(*this, bytes.size(), "fill-staging");
    const VkBufferRec* staging = r.to != nullptr ? buffers_.get(r.buffer) : nullptr;
    if (staging == nullptr) return false;
    std::memcpy(r.to, bytes.data(), bytes.size());
    UploadCopy copy;
    copy.src = staging->buffer;
    copy.dst_buffer = b->buffer;
    copy.size = bytes.size();
    copy.from = r.offset;
    copy.at = offset;
    copy.lease = std::move(r.lease);
    uploads_.fills.fetch_add(1, std::memory_order_relaxed);
    append_upload(copy, copy.size);
    return true;
}

BufferHandle VulkanDevice::create_buffer_impl(const BufferDesc& desc, std::span<const std::uint8_t> initial, bool count) {
    if (!initial.empty() && desc.memory == MemoryKind::Device && (uploads_closed_.load(std::memory_order_acquire) || lost_.load(std::memory_order_acquire))) return {};
    if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
    if (!check(initial.empty() || initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
    VkBufferRec b;
    b.desc = desc;
    b.name = std::string(desc.name);
    b.desc.name = b.name;
    // copies may touch every buffer, as on D3D12 and Metal
    VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if ((desc.usage & BufferUsage::Vertex) != 0) usage |= VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    if ((desc.usage & BufferUsage::Index) != 0) usage |= VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
    if ((desc.usage & BufferUsage::Constant) != 0) usage |= VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if ((desc.usage & (BufferUsage::Storage | BufferUsage::Bindless)) != 0) usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    if ((desc.usage & BufferUsage::Indirect) != 0) usage |= VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = desc.size;
    bi.usage = usage;
    const std::uint32_t families[] = {family_, copy_family_};
    if (family_ != copy_family_) {
        bi.sharingMode = VK_SHARING_MODE_CONCURRENT;
        bi.queueFamilyIndexCount = 2;
        bi.pQueueFamilyIndices = families;
    } else bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (const VkResult vr = api_.vkCreateBuffer(device_, &bi, nullptr, &b.buffer); vr != VK_SUCCESS) { (void)fail("create_buffer: vkCreateBuffer failed: " + vk_result_text(vr)); return {}; }
    VkMemoryDedicatedRequirements dr{};
    dr.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 req{};
    req.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    req.pNext = &dr;
    VkBufferMemoryRequirementsInfo2 ri{};
    ri.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
    ri.buffer = b.buffer;
    api_.vkGetBufferMemoryRequirements2(device_, &ri, &req);
    if (!allocate(req, dr.prefersDedicatedAllocation == VK_TRUE || dr.requiresDedicatedAllocation == VK_TRUE, desc.memory, b.buffer, VK_NULL_HANDLE, b.memory, desc.may_fail ? std::string_view{} : "create_buffer")) { destroy_buffer(b); return {}; }
    if (const VkResult vr = api_.vkBindBufferMemory(device_, b.buffer, b.memory.block->memory, b.memory.offset); vr != VK_SUCCESS) { destroy_buffer(b); (void)fail("create_buffer: vkBindBufferMemory failed: " + vk_result_text(vr)); return {}; }
    name_object(VK_OBJECT_TYPE_BUFFER, handle_bits(b.buffer), b.name);
    b.mapped = b.memory.mapped();
    UploadCopy copy;
    if (desc.memory != MemoryKind::Device) {
        if (!initial.empty()) std::memcpy(b.mapped, initial.data(), initial.size());
    } else if (!initial.empty()) {
        BufferDesc sd;
        sd.size = initial.size();
        sd.memory = MemoryKind::Upload;
        sd.name = "staging";
        copy.staging = create_buffer_impl(sd, initial, false);
        const VkBufferRec* s = buffers_.get(copy.staging);
        if (s == nullptr) { destroy_buffer(b); return {}; }
        if (s->memory.valid() && !s->memory.block->dedicated) staging_ranges_.fetch_add(1, std::memory_order_relaxed);
        copy.src = s->buffer;
        copy.dst_buffer = b.buffer;
        copy.size = initial.size();
    }
    if ((desc.usage & BufferUsage::Bindless) != 0) {
        b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
        if (!check(b.bindless != kInvalidBindless, "create_buffer: the bindless buffer table is full" + table_limit(buffers_idx_.capacity(), "maxPerStageDescriptorStorageBuffers", limits_.maxPerStageDescriptorStorageBuffers))) {
            if (copy.staging.valid()) destroy_staging(copy.staging);
            destroy_buffer(b);
            return {};
        }
        write_heap(7, b.bindless, VK_NULL_HANDLE, VK_NULL_HANDLE, b.buffer);
        const std::uint32_t entry[2] = {b.bindless, 0};
        buffers_idx_.write(b.bindless, entry);
    }
    if (copy.staging.valid()) {
        count_create_with_data(desc.name);
        append_upload(copy, copy.size);
    }
    if (count) count_buffer_created();
    const std::uint64_t bytes = b.memory.valid() ? b.desc.size : 0;
    const bool valid_mem = b.memory.valid();
    const BufferHandle h{buffers_.allocate(std::move(b))};
    if (valid_mem) account_buffer_created(bytes);
    return h;
}

bool VulkanDevice::clear_at_creation(TextureHandle texture, ResourceState after) {
    if (lost_.load(std::memory_order_acquire)) return false;
    const VkTextureRec* t = textures_.get(texture);
    if (!check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after)) return false;
    UploadCopy c;
    c.image = t->image;
    c.aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    c.after = after;
    c.clear = true;
    append_upload(c, 0);
    return true;
}

TextureHandle VulkanDevice::create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) {
    if (!initial.empty() && (uploads_closed_.load(std::memory_order_acquire) || lost_.load(std::memory_order_acquire))) return {};
    if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0 && desc.depth > 0, "create_texture: empty extent")) return {};
    if (!check_upload_state(desc)) return {};
    if (!check(desc.format != Format::Unknown && vk_format(desc.format) != VK_FORMAT_UNDEFINED, "create_texture: unknown format")) return {};
    if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
    if (!check(supports_format(desc.format, desc.usage), "create_texture: the Vulkan device does not support " + std::string(format_name(desc.format)) + " with this usage")) return {};
    if (!check(desc.samples == 1 || desc.samples == 2 || desc.samples == 4 || desc.samples == 8 || desc.samples == 16, "create_texture: samples is not a power of two up to 16")) return {};
    if (desc.samples > 1) {
        const VkSampleCountFlags counts = format_is_depth(desc.format) ? limits_.framebufferDepthSampleCounts : limits_.framebufferColorSampleCounts;
        if (!check((counts & desc.samples) != 0 && desc.type == TextureType::Texture2D && desc.mips == 1, "create_texture: the Vulkan device has no " + std::to_string(desc.samples) + "-sample " + std::string(format_name(desc.format)) + " target")) return {};
    }
    VkTextureRec t;
    t.desc = desc;
    t.name = std::string(desc.name);
    t.desc.name = t.name;
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = desc.type == TextureType::Texture3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ii.format = vk_format(desc.format);
    ii.extent = VkExtent3D{desc.width, desc.height, desc.type == TextureType::Texture3D ? desc.depth : 1u};
    ii.mipLevels = desc.mips;
    ii.arrayLayers = desc.type == TextureType::Texture3D ? 1u : desc.type == TextureType::TextureCube ? desc.layers * 6u : desc.layers;
    ii.samples = static_cast<VkSampleCountFlagBits>(desc.samples);
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((desc.usage & (TextureUsage::Sampled | TextureUsage::Bindless)) != 0) ii.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((desc.usage & TextureUsage::Storage) != 0) ii.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if ((desc.usage & TextureUsage::RenderTarget) != 0) ii.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if ((desc.usage & TextureUsage::DepthStencil) != 0) ii.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    // an attachment that never leaves its pass: no transfer, its memory backed only where a tile spills
    const bool lazy = caps_.transient_attachments && TextureUsage::transient_only(desc.usage) && desc.type == TextureType::Texture2D && desc.mips == 1 && desc.layers == 1;
    if (lazy) ii.usage = (ii.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    if (desc.type == TextureType::TextureCube) ii.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    // a render pass draws into one depth slice of a 3D texture through a 2D view
    if (desc.type == TextureType::Texture3D && (desc.usage & TextureUsage::RenderTarget) != 0) ii.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (const VkResult vr = api_.vkCreateImage(device_, &ii, nullptr, &t.image); vr != VK_SUCCESS) { (void)fail("create_texture: vkCreateImage failed: " + vk_result_text(vr)); return {}; }
    VkMemoryDedicatedRequirements dr{};
    dr.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 req{};
    req.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    req.pNext = &dr;
    VkImageMemoryRequirementsInfo2 ri{};
    ri.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2;
    ri.image = t.image;
    api_.vkGetImageMemoryRequirements2(device_, &ri, &req);
    if (!allocate(req, lazy || dr.prefersDedicatedAllocation == VK_TRUE || dr.requiresDedicatedAllocation == VK_TRUE, MemoryKind::Device, VK_NULL_HANDLE, t.image, t.memory, "create_texture", lazy)) { destroy_texture(t); return {}; }
    t.bytes = req.memoryRequirements.size;
    if (const VkResult vr = api_.vkBindImageMemory(device_, t.image, t.memory.block->memory, t.memory.offset); vr != VK_SUCCESS) { destroy_texture(t); (void)fail("create_texture: vkBindImageMemory failed: " + vk_result_text(vr)); return {}; }
    name_object(VK_OBJECT_TYPE_IMAGE, handle_bits(t.image), t.name);
    if ((desc.usage & TextureUsage::Bindless) != 0) {
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = t.image;
        vi.viewType = desc.type == TextureType::Texture3D ? VK_IMAGE_VIEW_TYPE_3D : desc.type == TextureType::TextureCube ? (desc.layers > 1 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                    : desc.type == TextureType::Texture2DArray ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        vi.format = ii.format;
        vi.subresourceRange = VkImageSubresourceRange{copy_aspect(desc.format), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
        if (const VkResult vr = api_.vkCreateImageView(device_, &vi, nullptr, &t.sampled); vr != VK_SUCCESS) { destroy_texture(t); (void)fail("create_texture: vkCreateImageView failed: " + vk_result_text(vr)); return {}; }
        t.bindless = textures_idx_.allocate(desc.residency);
        if (!check(t.bindless != kInvalidBindless, "create_texture: the bindless texture table is full" + table_limit(textures_idx_.capacity(), "maxPerStageDescriptorSampledImages", limits_.maxPerStageDescriptorSampledImages))) { destroy_texture(t); return {}; }
        write_heap(2, t.bindless, VK_NULL_HANDLE, t.sampled, VK_NULL_HANDLE);
        if (t.bindless == 0 && !fixed_tables_) heap_white_.store(t.sampled, std::memory_order_release);
        const std::uint32_t entry[2] = {t.bindless, 0};
        textures_idx_.write(t.bindless, entry);
    }
    // a failure below releases the table entry with the record
    const auto failed = [&] { leave_fixed_tables(2, t.bindless); (void)textures_idx_.release(t.bindless, [&] { leave_heap(2, t.bindless); }); destroy_texture(t); return TextureHandle{}; };
    if ((desc.usage & TextureUsage::Storage) != 0 && desc.samples == 1) {
        t.mip_views.assign(std::size_t{desc.mips} * 2, VK_NULL_HANDLE);
        for (std::uint32_t m = 0; m < desc.mips; ++m) {
            const TextureRange r{m, 1, 0, texture_layers(desc)};
            if ((desc.usage & TextureUsage::Sampled) != 0 && (t.mip_views[m] = make_view(t, BindingKind::Texture, r)) == VK_NULL_HANDLE) return failed();
            if ((t.mip_views[desc.mips + m] = make_view(t, BindingKind::StorageTexture, r)) == VK_NULL_HANDLE) return failed();
        }
    }
    UploadCopy copy;
    copy.image = t.image;
    copy.aspect = aspect_of(desc.format);
    const auto allocate_texture = [&] {
        const bool valid_mem = t.memory.valid();
        const bool is_lazy = valid_mem && t.memory.block->lazy;
        const std::uint64_t bytes = t.bytes;
        const TextureHandle h{textures_.allocate(std::move(t))};
        if (valid_mem) {
            if (is_lazy) {
                lazy_textures_.fetch_add(1, std::memory_order_relaxed);
                account_texture_created(0);
            } else {
                account_texture_created(bytes);
            }
        }
        return h;
    };
    if (initial.empty()) {
        if (transfer_ && copy.aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
            std::lock_guard lock(upload_mutex_);
            new_images_.emplace(copy.image, NewImage{desc.mips, texture_layers(desc)});
        } else {
            copy.after = ResourceState::Common;
            append_upload(copy, 0);
        }
        return allocate_texture();
    }
    std::uint32_t row, w, h, depth;
    const std::uint64_t bytes = mip_bytes(desc, 0, row);
    mip_extent(desc, 0, w, h, depth);
    if (!check(initial.size() >= bytes, "create_texture: initial data smaller than mip 0")) return failed();
    BufferDesc sd;
    sd.size = bytes;
    sd.memory = MemoryKind::Upload;
    sd.name = "staging";
    copy.staging = create_buffer_impl(sd, initial.first(static_cast<std::size_t>(bytes)), false);
    const VkBufferRec* s = buffers_.get(copy.staging);
    if (s == nullptr) return failed();
    if (s->memory.valid() && !s->memory.block->dedicated) staging_ranges_.fetch_add(1, std::memory_order_relaxed);
    copy.src = s->buffer;
    copy.after = desc.upload_state;
    copy.region.imageSubresource = VkImageSubresourceLayers{copy_aspect(desc.format), 0, 0, 1};
    copy.region.imageExtent = VkExtent3D{w, h, depth};
    copy.size = bytes;
    count_create_with_data(desc.name);
    append_upload(copy, bytes);
    return allocate_texture();
}

VkImageView VulkanDevice::attachment_view(VkTextureRec& t, std::uint32_t mip, std::uint32_t layer) {
    const std::uint64_t key = static_cast<std::uint64_t>(layer) << 32 | mip;
    std::lock_guard lock(views_mutex_);
    for (const auto& v : t.views) if (v.first == key) return v.second;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = t.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = vk_format(t.desc.format);
    vi.subresourceRange = VkImageSubresourceRange{aspect_of(t.desc.format), mip, 1, layer, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (const VkResult vr = api_.vkCreateImageView(device_, &vi, nullptr, &view); vr != VK_SUCCESS) { (void)fail("begin_render_pass: vkCreateImageView failed: " + vk_result_text(vr)); return VK_NULL_HANDLE; }
    t.views.emplace_back(key, view);
    return view;
}

VkImageView VulkanDevice::parameter_view(VkTextureRec& t, BindingKind kind, const TextureRange& r) {
    if (!t.mip_views.empty() && r.mips == 1 && r.layer == 0 && r.layers == texture_layers(t.desc)) return t.mip_views[(kind == BindingKind::StorageTexture ? t.desc.mips : 0) + r.mip];
    std::lock_guard lock(views_mutex_);
    for (const VkTextureRec::ParameterView& v : t.parameter_views) if (v.kind == kind && v.range == r) return v.view;
    const VkImageView view = make_view(t, kind, r);
    if (view != VK_NULL_HANDLE) t.parameter_views.push_back(VkTextureRec::ParameterView{kind, r, view});
    return view;
}
VkImageView VulkanDevice::make_view(const VkTextureRec& t, BindingKind kind, const TextureRange& r) {
    const TextureDesc& d = t.desc;
    VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
    if (d.type == TextureType::Texture3D) type = VK_IMAGE_VIEW_TYPE_3D;
    else if (d.type == TextureType::TextureCube && kind == BindingKind::Texture && r.layer == 0 && r.layers == texture_layers(d)) type = d.layers > 1 ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE;
    else if (d.type == TextureType::Texture2DArray || d.type == TextureType::TextureCube) type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = t.image;
    vi.viewType = type;
    vi.format = vk_format(d.format);
    vi.subresourceRange = VkImageSubresourceRange{copy_aspect(d.format), r.mip, r.mips, d.type == TextureType::Texture3D ? 0u : r.layer, d.type == TextureType::Texture3D ? 1u : r.layers};
    VkImageView view = VK_NULL_HANDLE;
    if (const VkResult vr = api_.vkCreateImageView(device_, &vi, nullptr, &view); vr != VK_SUCCESS) { (void)fail("set_parameter_texture: vkCreateImageView failed: " + vk_result_text(vr)); return VK_NULL_HANDLE; }
    return view;
}

SamplerHandle VulkanDevice::create_sampler(const SamplerDesc& desc) {
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.magFilter = desc.mag == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.minFilter = desc.min == Filter::Linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    si.mipmapMode = desc.mip == Filter::Linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = address_mode(desc.u, mirror_clamp_);
    si.addressModeV = address_mode(desc.v, mirror_clamp_);
    si.addressModeW = address_mode(desc.w, mirror_clamp_);
    const float bias_limit = limits_.maxSamplerLodBias;
    si.mipLodBias = std::clamp(std::clamp(desc.mip_lod_bias, -16.0f, 15.99f), -bias_limit, bias_limit);
    si.anisotropyEnable = anisotropy_ && desc.max_anisotropy > 1.0f ? VK_TRUE : VK_FALSE;
    si.maxAnisotropy = std::clamp(desc.max_anisotropy, 1.0f, std::min(16.0f, limits_.maxSamplerAnisotropy));
    si.compareEnable = desc.compare ? VK_TRUE : VK_FALSE;
    si.compareOp = desc.compare ? compare_op(desc.compare_op) : VK_COMPARE_OP_NEVER;
    si.minLod = desc.lod_min;
    si.maxLod = std::max(desc.lod_min, desc.lod_max);
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;  // D3D12's and Metal's default border
    VkSamplerRec s;
    s.bindless = samplers_idx_.allocate();
    if (!check(s.bindless != kInvalidBindless, "create_sampler: the sampler table is full" + table_limit(samplers_idx_.capacity(), "maxPerStageDescriptorSamplers", limits_.maxPerStageDescriptorSamplers))) return {};
    if (const VkResult vr = api_.vkCreateSampler(device_, &si, nullptr, &s.sampler); vr != VK_SUCCESS) { samplers_idx_.release(s.bindless); (void)fail("create_sampler: vkCreateSampler failed: " + vk_result_text(vr)); return {}; }
    name_object(VK_OBJECT_TYPE_SAMPLER, handle_bits(s.sampler), std::string(desc.name));
    write_heap(0, s.bindless, s.sampler, VK_NULL_HANDLE, VK_NULL_HANDLE);
    const std::uint32_t entry[2] = {s.bindless, 0};
    std::memcpy(static_cast<std::uint8_t*>(buffers_.get(table_samplers_)->mapped) + static_cast<std::size_t>(s.bindless) * 8, entry, 8);
    return SamplerHandle{samplers_.allocate(std::move(s))};
}

std::unique_ptr<ShaderObject> VulkanDevice::create_shader(const ShaderDesc& desc) {
    JAGE_PROFILE_ZONE("create_shader", "rhi");
    CompiledObject counted(desc);
    if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
    if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
    std::uint32_t magic = 0;
    if (desc.code.size() >= 4) std::memcpy(&magic, desc.code.data(), 4);
    if (!check(desc.code.size() % 4 == 0 && magic == kSpirvMagic, "create_shader: code is not SPIR-V (compile with target spirv)")) return nullptr;
    if (!check_parameter_buffers(desc.bindings, {}, call_on("create_shader", desc.name))) return nullptr;
    std::vector<std::uint32_t> words(desc.code.size() / 4);
    std::memcpy(words.data(), desc.code.data(), desc.code.size());
    if (fixed_tables_) {
        const std::pair<std::uint32_t, std::uint32_t> sizes[3] = {{0u, static_cast<std::uint32_t>(fixed_samplers_.size())}, {2u, static_cast<std::uint32_t>(fixed_views_.size())},
                                                                   {7u, static_cast<std::uint32_t>(fixed_buffers_.size())}};
        std::string why;
        words = size_descriptor_arrays(words, shaders::kVulkanHeapSet, sizes, why);
        if (!check(!words.empty(), call_on("create_shader", desc.name) + ": " + why)) return nullptr;
    }
    VkShaderModuleCreateInfo mi{};
    mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    mi.codeSize = words.size() * 4;
    mi.pCode = words.data();
    VkShaderModule module = VK_NULL_HANDLE;
    if (const VkResult vr = api_.vkCreateShaderModule(device_, &mi, nullptr, &module); vr != VK_SUCCESS) { (void)fail(call_on("create_shader", desc.name) + ": vkCreateShaderModule failed: " + vk_result_text(vr)); return nullptr; }
    api_.vkDestroyShaderModule(device_, module, nullptr);
    std::vector<ShaderBinding> bindings(desc.bindings.begin(), desc.bindings.end());
    std::vector<std::string> names;
    for (const ShaderBinding& b : desc.bindings) names.emplace_back(b.name);
    return std::make_unique<VulkanShader>(desc.stage, desc.code_hash, shader_content_hash(desc), std::move(words), std::move(bindings), std::move(names), std::string(desc.entry));
}

// Set 0 from the stages' reflected buffers, sets 1 and 2 the device's, the push block over every stage of the pipeline.
bool VulkanDevice::pipeline_layout(const VulkanShader& first, const VulkanShader* second, VkShaderStageFlags stages, VkPipelineRec& p, std::string_view what) {
    const std::span<const ShaderBinding> a = first.bindings(), b = second != nullptr ? second->bindings() : std::span<const ShaderBinding>{};
    if (!check_parameter_buffers(a, b, what)) return false;
    p.push_bytes = push_block_bytes(a, b);
    p.declared_buffers = declared_parameter_buffers(a, b);
    p.declared_textures = declared_parameter_textures(a, b);
    std::vector<VkDescriptorSetLayoutBinding> bindings;
    const auto used = [&](const ShaderBinding& sb) { return first.uses(0, sb.slot) || (second != nullptr && second->uses(0, sb.slot)); };
    for (const std::span<const ShaderBinding> list : {a, b}) {
        for (const ShaderBinding& sb : list) {
            // sets 1 and 2 are the device's tables and heap; the shader compiler refuses a parameter there
            if (sb.kind == BindingKind::PushConstants || is_engine_binding(sb.name) || sb.set != 0) continue;
            if (!used(sb)) { p.unused.emplace_back(sb.kind, sb.slot); continue; }
            if (!check(sb.kind != BindingKind::Sampler, std::string(what) + ": " + std::string(sb.name) + " is a sampler parameter; samplers are read through the bindless tables")) return false;
            const VkDescriptorType type = sb.kind == BindingKind::ConstantBuffer ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : sb.kind == BindingKind::Texture ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                        : sb.kind == BindingKind::StorageTexture ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            // storage textures in compute and fragment stages only (manual 07, "Storage textures"); a fragment stage needs fragmentStoresAndAtomics
            for (const VulkanShader* s : {&first, second}) {
                if (type != VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || s == nullptr || !s->uses(0, sb.slot)) continue;
                if (!check(s->stage() != ShaderStage::Vertex, std::string(what) + ": the vertex stage writes the storage texture " + std::string(sb.name) + "; storage textures are written in compute and fragment stages only")) return false;
                if (!check(s->stage() != ShaderStage::Fragment || fragment_stores_, std::string(what) + ": the fragment stage writes the storage texture " + std::string(sb.name) + ", and this device has no fragmentStoresAndAtomics (Capabilities::fragment_storage_textures)")) return false;
            }
            bool seen = false;
            for (const ParameterSlot& ps : p.slots) {
                if (ps.binding != sb.slot) continue;
                if (!check(ps.type == type, std::string(what) + ": binding " + std::to_string(sb.slot) + " of set 0 has two descriptor types in the two stages")) return false;
                seen = true;
            }
            if (seen) continue;
            p.slots.push_back(ParameterSlot{sb.slot, sb.kind, type, std::string(sb.name)});
            bindings.push_back(VkDescriptorSetLayoutBinding{sb.slot, type, 1, stages, nullptr});
        }
    }
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = static_cast<std::uint32_t>(bindings.size());
    li.pBindings = bindings.data();
    if (const VkResult vr = api_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &p.set0); vr != VK_SUCCESS) return fail(std::string(what) + ": vkCreateDescriptorSetLayout failed: " + vk_result_text(vr));
    const VkDescriptorSetLayout sets[3] = {p.set0, tables_layout_, heap_layout_};
    const VkPushConstantRange push{stages, 0, kMaxPushConstantBytes};
    VkPipelineLayoutCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pi.setLayoutCount = 3;
    pi.pSetLayouts = sets;
    pi.pushConstantRangeCount = 1;
    pi.pPushConstantRanges = &push;
    if (const VkResult vr = api_.vkCreatePipelineLayout(device_, &pi, nullptr, &p.layout); vr != VK_SUCCESS) return fail(std::string(what) + ": vkCreatePipelineLayout failed: " + vk_result_text(vr));
    p.stages = stages;
    return true;
}

void VulkanDevice::destroy_pipeline(VkPipelineRec& p) {
    if (p.pipeline != VK_NULL_HANDLE) api_.vkDestroyPipeline(device_, p.pipeline, nullptr);
    if (p.layout != VK_NULL_HANDLE) api_.vkDestroyPipelineLayout(device_, p.layout, nullptr);
    if (p.set0 != VK_NULL_HANDLE) api_.vkDestroyDescriptorSetLayout(device_, p.set0, nullptr);
    p.pipeline = VK_NULL_HANDLE;
    p.layout = VK_NULL_HANDLE;
    p.set0 = VK_NULL_HANDLE;
}

namespace {
// Shader modules live for one pipeline creation; the driver keeps what it compiled.
struct Modules {
    const Api& api;
    VkDevice device;
    std::vector<VkShaderModule> list;
    VkResult result = VK_SUCCESS;  // the last refused module's
    VkShaderModule make(const VulkanShader& s) {
        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = s.words().size_bytes();
        mi.pCode = s.words().data();
        VkShaderModule m = VK_NULL_HANDLE;
        if (const VkResult vr = api.vkCreateShaderModule(device, &mi, nullptr, &m); vr != VK_SUCCESS) {
            result = vr;
            return VK_NULL_HANDLE;
        }
        list.push_back(m);
        return m;
    }
    ~Modules() { for (VkShaderModule m : list) api.vkDestroyShaderModule(device, m, nullptr); }
};
VkPipelineShaderStageCreateInfo stage_info(VkShaderStageFlagBits stage, VkShaderModule module) {
    VkPipelineShaderStageCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    si.stage = stage;
    si.module = module;
    si.pName = "main";  // the shader compiler's SPIR-V names its one entry point main
    return si;
}
}  // namespace

template <typename Make> VkResult VulkanDevice::cached_pipeline(std::uint64_t key, Make&& make) {
    VkPipelineCache cache = VK_NULL_HANDLE;
    {
        std::lock_guard lock(cache_mutex_);
        if (const auto it = cached_.find(key); it != cached_.end()) {
            count_archive_lookups(1);
            if (const auto li = loaded_index_.find(key); li != loaded_index_.end()) count_pipeline_hit(key, li->second);
            cache = it->second;
        } else if (own_keys_.contains(key)) {
            count_archive_lookups(1);  // made before in this process: the device's own cache serves it
            cache = own_cache_;
        } else {
            count_pipeline_miss();
        }
    }
    pipeline_make_point();
    if (cache != VK_NULL_HANDLE) return make(cache);
    if (const VkResult vr = make(own_cache_); vr != VK_SUCCESS) return vr;
    std::lock_guard lock(cache_mutex_);
    own_keys_.insert(key);
    cache_dirty_ = true;
    return VK_SUCCESS;
}

PipelineHandle VulkanDevice::named_ahead(PipelineHandle h, std::string_view name) {
    if (VkPipelineRec* p = pipelines_.get(h); p != nullptr) {
        p->name = std::string(name);
        if (p->pipeline != VK_NULL_HANDLE) name_object(VK_OBJECT_TYPE_PIPELINE, handle_bits(p->pipeline), p->name);
    }
    return h;
}

PipelineHandle VulkanDevice::make_graphics_pipeline(const GraphicsPipelineDesc& desc) {
    CompiledObject counted(desc);
    const std::string what = call_on("create_graphics_pipeline", desc.name);
    if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, what + ": vertex shader missing or wrong stage")) return {};
    if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, what + ": fragment shader of the wrong stage")) return {};
    if (!check(desc.color_count <= kMaxColorTargets && desc.attributes.size() <= limits_.maxVertexInputAttributes && desc.vertex_buffers.size() <= limits_.maxVertexInputBindings, what + ": too many color targets, attributes or vertex buffers")) return {};
    if (!check(!desc.raster.wireframe || wireframe_fill_, what + ": the Vulkan device draws no wireframe (fillModeNonSolid is unsupported)")) return {};
    const auto* vs = static_cast<const VulkanShader*>(desc.vertex);
    const auto* fs = static_cast<const VulkanShader*>(desc.fragment);
    if (!caps_.independent_blend)
        for (std::uint32_t i = 1; i < desc.color_count; ++i)
            if (!check(desc.blend[i] == desc.blend[0], what + ": colour target " + std::to_string(i) + " blends or masks differently from target 0 and the device has no independent blend")) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, named_ahead(ahead, desc.name), desc.name, vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}));
    VkPipelineRec p;
    const VkShaderStageFlags stages = VK_SHADER_STAGE_VERTEX_BIT | (fs != nullptr ? VK_SHADER_STAGE_FRAGMENT_BIT : 0u);
    if (!pipeline_layout(*vs, fs, stages, p, what)) { destroy_pipeline(p); return {}; }
    p.key = listed;
    p.name = std::string(desc.name);
    if (without_driver(desc, counted, p.listed)) return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
    Modules modules{api_, device_, {}};
    VkPipelineShaderStageCreateInfo shader_stages[2];
    std::uint32_t stage_count = 0;
    const VkShaderModule vm = modules.make(*vs);
    const VkShaderModule fm = fs != nullptr ? modules.make(*fs) : VK_NULL_HANDLE;
    if (!check(vm != VK_NULL_HANDLE && (fs == nullptr || fm != VK_NULL_HANDLE), what + ": vkCreateShaderModule failed: " + vk_result_text(modules.result))) { destroy_pipeline(p); return {}; }
    shader_stages[stage_count++] = stage_info(VK_SHADER_STAGE_VERTEX_BIT, vm);
    if (fs != nullptr) shader_stages[stage_count++] = stage_info(VK_SHADER_STAGE_FRAGMENT_BIT, fm);
    std::vector<VkVertexInputBindingDescription> vb;
    for (std::size_t i = 0; i < desc.vertex_buffers.size(); ++i) {
        const VertexBufferLayout& l = desc.vertex_buffers[i];
        // a constant buffer's first element serves every vertex: stride 0
        vb.push_back(VkVertexInputBindingDescription{static_cast<std::uint32_t>(i), l.constant ? 0u : l.stride, l.per_instance && !l.constant ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX});
    }
    std::vector<VkVertexInputAttributeDescription> va;
    // an attribute the vertex stage does not read is left out, as D3D12 ignores input elements its signature lacks
    for (const VertexAttribute& a : desc.attributes)
        if (vs->reads_location(a.location)) va.push_back(VkVertexInputAttributeDescription{a.location, a.buffer, vertex_format(a.format), a.offset});
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = static_cast<std::uint32_t>(vb.size());
    vi.pVertexBindingDescriptions = vb.data();
    vi.vertexAttributeDescriptionCount = static_cast<std::uint32_t>(va.size());
    vi.pVertexAttributeDescriptions = va.data();
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = topology(desc.topology);
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = desc.raster.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = desc.raster.cull == CullMode::None ? VK_CULL_MODE_NONE : desc.raster.cull == CullMode::Front ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    // the viewport is flipped (set_viewport), so the winding on the target reads as on D3D12 and Metal
    rs.frontFace = desc.raster.front == FrontFace::CounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.depthBiasEnable = desc.raster.depth_bias != 0.0f || desc.raster.slope_bias != 0.0f ? VK_TRUE : VK_FALSE;
    rs.depthBiasConstantFactor = desc.raster.depth_bias;
    rs.depthBiasSlopeFactor = desc.raster.slope_bias;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = static_cast<VkSampleCountFlagBits>(std::max(1u, desc.samples));
    ms.alphaToCoverageEnable = alpha_coverage_applies(desc) ? VK_TRUE : VK_FALSE;
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = desc.depth.test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = desc.depth.write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = compare_op(desc.depth.compare);
    ds.stencilTestEnable = desc.depth.stencil.enabled ? VK_TRUE : VK_FALSE;
    if (desc.depth.stencil.enabled) {
        VkStencilOpState st{};
        st.failOp = stencil_op(desc.depth.stencil.fail);
        st.passOp = stencil_op(desc.depth.stencil.pass);
        st.depthFailOp = stencil_op(desc.depth.stencil.depth_fail);
        st.compareOp = compare_op(desc.depth.stencil.compare);
        st.compareMask = desc.depth.stencil.read_mask;
        st.writeMask = desc.depth.stencil.write_mask;
        st.reference = 0;
        ds.front = st;
        ds.back = st;
    }
    VkPipelineColorBlendAttachmentState blends[kMaxColorTargets] = {};
    VkFormat colors[kMaxColorTargets] = {};
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        const BlendState& b = desc.blend[i];
        VkPipelineColorBlendAttachmentState& a = blends[i];
        a.blendEnable = b.enabled ? VK_TRUE : VK_FALSE;
        a.srcColorBlendFactor = blend_factor(b.src_color);
        a.dstColorBlendFactor = blend_factor(b.dst_color);
        a.colorBlendOp = blend_op(b.color_op);
        a.srcAlphaBlendFactor = blend_factor(b.src_alpha);
        a.dstAlphaBlendFactor = blend_factor(b.dst_alpha);
        a.alphaBlendOp = blend_op(b.alpha_op);
        a.colorWriteMask = b.write_mask & 0xFu;
        colors[i] = vk_format(desc.color_formats[i]);
    }
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = desc.color_count;
    cb.pAttachments = blends;
    const VkDynamicState dynamic[3] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    VkPipelineDynamicStateCreateInfo dy{};
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 3u;
    dy.pDynamicStates = dynamic;
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = desc.color_count;
    rendering.pColorAttachmentFormats = colors;
    rendering.depthAttachmentFormat = desc.depth_format == Format::Unknown ? VK_FORMAT_UNDEFINED : vk_format(desc.depth_format);
    rendering.stencilAttachmentFormat = has_stencil(desc.depth_format) ? rendering.depthAttachmentFormat : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gi{};
    gi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gi.pNext = &rendering;
    gi.stageCount = stage_count;
    gi.pStages = shader_stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = p.layout;
    // the test hook's refusal: Vulkan leaves an invalid description undefined, so the hook answers for the driver
    const bool refused = g_refuse_pipeline.exchange(false, std::memory_order_acq_rel);
    const VkResult made = refused ? VK_ERROR_OUT_OF_DEVICE_MEMORY : cached_pipeline(key, [&](VkPipelineCache cache) { return api_.vkCreateGraphicsPipelines(device_, cache, 1, &gi, nullptr, &p.pipeline); });
    if (made != VK_SUCCESS) { destroy_pipeline(p); (void)fail(what + ": vkCreateGraphicsPipelines failed: " + vk_result_text(made)); return {}; }
    name_object(VK_OBJECT_TYPE_PIPELINE, handle_bits(p.pipeline), std::string(desc.name));
    return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
}

PipelineHandle VulkanDevice::make_compute_pipeline(const ComputePipelineDesc& desc) {
    CompiledObject counted(desc);
    const std::string what = call_on("create_compute_pipeline", desc.name);
    if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, what + ": compute shader missing or wrong stage")) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    const auto* cs = static_cast<const VulkanShader*>(desc.compute);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, named_ahead(ahead, desc.name), desc.name, cs->bindings()));
    VkPipelineRec p;
    p.compute = true;
    if (!pipeline_layout(*cs, nullptr, VK_SHADER_STAGE_COMPUTE_BIT, p, what)) { destroy_pipeline(p); return {}; }
    Modules modules{api_, device_, {}};
    const VkShaderModule m = modules.make(*cs);
    if (!check(m != VK_NULL_HANDLE, what + ": vkCreateShaderModule failed: " + vk_result_text(modules.result))) { destroy_pipeline(p); return {}; }
    VkComputePipelineCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    ci.stage = stage_info(VK_SHADER_STAGE_COMPUTE_BIT, m);
    ci.layout = p.layout;
    p.key = listed;
    p.name = std::string(desc.name);
    const VkResult made = cached_pipeline(key, [&](VkPipelineCache cache) { return api_.vkCreateComputePipelines(device_, cache, 1, &ci, nullptr, &p.pipeline); });
    if (made != VK_SUCCESS) { destroy_pipeline(p); (void)fail(what + ": vkCreateComputePipelines failed: " + vk_result_text(made)); return {}; }
    name_object(VK_OBJECT_TYPE_PIPELINE, handle_bits(p.pipeline), std::string(desc.name));
    return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
}

// Each device writes an archive of its own and looks a pipeline up in the one archive whose stamped key list names it (manual 08, "Vulkan pipeline cache").
void VulkanDevice::load_pipeline_archives() {
    VkPipelineCacheCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    if (const VkResult vr = api_.vkCreatePipelineCache(device_, &ci, nullptr, &own_cache_); vr != VK_SUCCESS) { (void)fail("vkCreatePipelineCache failed: " + vk_result_text(vr)); return; }
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    archive_name_ = new_pipeline_archive_name(cache_dir_, ".bin");
    char driver[2 * VK_UUID_SIZE + 1] = {};
    for (std::size_t i = 0; i < VK_UUID_SIZE; ++i) std::snprintf(driver + 2 * i, 3, "%02x", static_cast<unsigned>(cache_header_.uuid[i]));
    identity_ = pipeline_device_identity("vulkan", std::to_string(cache_header_.vendor) + ":" + std::to_string(cache_header_.device), driver);
    std::uint32_t ignored = 0;
    for (const PipelineArchiveEntry& f : list_pipeline_archives(cache_dir_, ".bin", identity_, ignored)) {
        std::vector<std::uint8_t> blob;
        if (!platform::read_file(platform::join(cache_dir_, f.name), blob)) continue;  // pruned by another process in between
        // replaced since its key list was read, or shorter than the header of VkPipelineCacheHeaderVersionOne
        if (!pipeline_archive_matches(f, blob) || blob.size() < 16 + VK_UUID_SIZE) { ++ignored; continue; }
        std::uint32_t words[4];
        std::memcpy(words, blob.data(), sizeof words);
        if (words[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || words[2] != cache_header_.vendor || words[3] != cache_header_.device || std::memcmp(blob.data() + 16, cache_header_.uuid, VK_UUID_SIZE) != 0) {
            ++ignored;
            continue;
        }
        ci.initialDataSize = blob.size();
        ci.pInitialData = blob.data();
        VkPipelineCache cache = VK_NULL_HANDLE;
        if (const VkResult vr = api_.vkCreatePipelineCache(device_, &ci, nullptr, &cache); vr != VK_SUCCESS) {
            ++ignored;
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + f.name + " does not load: vkCreatePipelineCache failed: " + vk_result_text(vr));
            continue;
        }
        loaded_caches_.push_back(cache);
        const std::uint32_t index = add_loaded_archive(f.name, f.keys.size());
        for (const std::uint64_t k : f.keys) {
            if (cached_.emplace(k, cache).second) loaded_index_.emplace(k, index);
        }
    }
    cache_stats_.ignored.store(ignored, std::memory_order_relaxed);
}

void VulkanDevice::pipeline_cache_flush() {
    const std::lock_guard flushing(flush_mutex_);
    touch_used_archives();
    std::vector<std::uint8_t> blob;
    std::unordered_set<std::uint64_t> keys;
    {
        // the cache's bytes under the lock, the files outside it: a create in play waits for no disk
        std::lock_guard lock(cache_mutex_);
        if (!cache_dirty_ || own_cache_ == VK_NULL_HANDLE) return;
        std::size_t size = 0;
        VkResult got = api_.vkGetPipelineCacheData(device_, own_cache_, &size, nullptr);
        if (got == VK_SUCCESS) {
            blob.resize(size);
            got = api_.vkGetPipelineCacheData(device_, own_cache_, &size, blob.data());
            if (got != VK_SUCCESS) blob.clear();
            blob.resize(std::min(size, blob.size()));
        }
        if (got != VK_SUCCESS) {
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + archive_name_ + " could not be stored: vkGetPipelineCacheData failed: " + vk_result_text(got));
            return;
        }
        keys = own_keys_;
        cache_dirty_ = false;
    }
    // the archive first, then its stamped key list, so a reader never sees keys without their archive
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    pipeline_store_point();
    if (blob.empty() || !platform::write_file(platform::join(cache_dir_, archive_name_ + ".bin"), blob) ||
        !platform::write_text(platform::join(cache_dir_, archive_name_ + ".keys"), stamped_pipeline_keys(blob, keys, identity_))) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + archive_name_ + " could not be stored");
        std::lock_guard lock(cache_mutex_);
        cache_dirty_ = true;
        return;
    }
    cache_stats_.stored.store(static_cast<std::uint32_t>(keys.size()), std::memory_order_relaxed);
    cache_stats_.evicted.fetch_add(prune_pipeline_archives(cache_dir_, archive_name_, ".bin"), std::memory_order_relaxed);
}

void VulkanDevice::destroy_frame_spans(bool lost) {
    if (!lost && span_cmd_pool_ != VK_NULL_HANDLE) api_.vkDestroyCommandPool(device_, span_cmd_pool_, nullptr);
    span_cmd_pool_ = VK_NULL_HANDLE;
    if (!lost && transfer_span_pool_ != VK_NULL_HANDLE) api_.vkDestroyCommandPool(device_, transfer_span_pool_, nullptr);
    if (transfer_queries_ != VK_NULL_HANDLE) api_.vkDestroyQueryPool(device_, transfer_queries_, nullptr);
    transfer_queries_ = VK_NULL_HANDLE;
    transfer_span_pool_ = VK_NULL_HANDLE;
    transfer_pairs_.clear();
    span_start_cbs_.clear();
    span_end_cbs_.clear();
    if (span_query_pool_ != VK_NULL_HANDLE) api_.vkDestroyQueryPool(device_, span_query_pool_, nullptr);
    span_query_pool_ = VK_NULL_HANDLE;
    if (span_readback_buffer_ != VK_NULL_HANDLE) api_.vkDestroyBuffer(device_, span_readback_buffer_, nullptr);
    span_readback_buffer_ = VK_NULL_HANDLE;
    span_mapped_ = nullptr;
    release(span_readback_memory_);
}

bool VulkanDevice::init_frame_spans() {
    const std::uint32_t queries = 2u * kSpanPairs;
    VkQueryPoolCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = queries;
    if (api_.vkCreateQueryPool(device_, &qi, nullptr, &span_query_pool_) != VK_SUCCESS) return false;
    api_.vkResetQueryPool(device_, span_query_pool_, 0, queries);

    const VkDeviceSize readback_bytes = static_cast<VkDeviceSize>(queries) * 2 * sizeof(std::uint64_t);
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = readback_bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (api_.vkCreateBuffer(device_, &bi, nullptr, &span_readback_buffer_) != VK_SUCCESS) { destroy_frame_spans(); return false; }
    VkMemoryDedicatedRequirements dr{};
    dr.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 req{};
    req.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    req.pNext = &dr;
    VkBufferMemoryRequirementsInfo2 ri{};
    ri.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
    ri.buffer = span_readback_buffer_;
    api_.vkGetBufferMemoryRequirements2(device_, &ri, &req);
    if (!allocate(req, dr.prefersDedicatedAllocation == VK_TRUE || dr.requiresDedicatedAllocation == VK_TRUE, MemoryKind::Readback, span_readback_buffer_, VK_NULL_HANDLE, span_readback_memory_, "frame_gpu_span")) {
        destroy_frame_spans();
        return false;
    }
    if (api_.vkBindBufferMemory(device_, span_readback_buffer_, span_readback_memory_.block->memory, span_readback_memory_.offset) != VK_SUCCESS) {
        destroy_frame_spans();
        return false;
    }
    name_object(VK_OBJECT_TYPE_BUFFER, handle_bits(span_readback_buffer_), "frame-span-readback");
    span_mapped_ = span_readback_memory_.mapped();
    if (span_mapped_ == nullptr) { destroy_frame_spans(); return false; }
    std::memset(span_mapped_, 0, static_cast<std::size_t>(readback_bytes));

    VkCommandPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.queueFamilyIndex = family_;
    if (api_.vkCreateCommandPool(device_, &pi, nullptr, &span_cmd_pool_) != VK_SUCCESS) { destroy_frame_spans(); return false; }
    span_start_cbs_.assign(kSpanPairs, VK_NULL_HANDLE);
    span_end_cbs_.assign(kSpanPairs, VK_NULL_HANDLE);
    span_made_ = 0;
    return true;
}

// Pair `idx` of the ring: its two command buffers, recorded once. A driver keeps memory for each recorded buffer, so a pair exists from its first use.
bool VulkanDevice::make_span_pair(std::uint32_t idx) {
    VkCommandBuffer cbs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = span_cmd_pool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 2;
    if (api_.vkAllocateCommandBuffers(device_, &ai, cbs) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo cbi{};
    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    {
        const std::uint32_t q0 = 2u * idx;
        if (api_.vkBeginCommandBuffer(cbs[0], &cbi) != VK_SUCCESS) return false;
        api_.vkCmdResetQueryPool(cbs[0], span_query_pool_, q0, 2);
        api_.vkCmdWriteTimestamp2(cbs[0], VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, span_query_pool_, q0);
        if (api_.vkEndCommandBuffer(cbs[0]) != VK_SUCCESS) return false;

        if (api_.vkBeginCommandBuffer(cbs[1], &cbi) != VK_SUCCESS) return false;
        api_.vkCmdWriteTimestamp2(cbs[1], VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, span_query_pool_, q0 + 1u);
        const VkDeviceSize off = static_cast<VkDeviceSize>(q0) * 2 * sizeof(std::uint64_t);
        const VkDeviceSize bytes = 2 * 2 * sizeof(std::uint64_t);
        api_.vkCmdCopyQueryPoolResults(
            cbs[1], span_query_pool_, q0, 2, span_readback_buffer_, off, 2 * sizeof(std::uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WAIT_BIT);
        VkBufferMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mb.buffer = span_readback_buffer_;
        mb.offset = off;
        mb.size = bytes;
        VkDependencyInfo di{};
        di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        di.bufferMemoryBarrierCount = 1;
        di.pBufferMemoryBarriers = &mb;
        api_.vkCmdPipelineBarrier2(cbs[1], &di);
        if (api_.vkEndCommandBuffer(cbs[1]) != VK_SUCCESS) return false;
    }
    span_start_cbs_[idx] = cbs[0];
    span_end_cbs_[idx] = cbs[1];
    return true;
}

// Only timestamp writes run on the transfer family. The host resets free pairs and reads completed ones.
bool VulkanDevice::make_transfer_pair(std::uint32_t idx) {
    if (transfer_queries_ == VK_NULL_HANDLE) {
        VkQueryPoolCreateInfo qi{};
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2 * kSpanPairs;
        if (api_.vkCreateQueryPool(device_, &qi, nullptr, &transfer_queries_) != VK_SUCCESS) return false;
        transfer_pairs_.resize(kSpanPairs);
    }
    if (transfer_span_pool_ == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.queueFamilyIndex = copy_family_;
        if (api_.vkCreateCommandPool(device_, &pi, nullptr, &transfer_span_pool_) != VK_SUCCESS) return false;
    }
    if (transfer_pairs_[idx][0] != VK_NULL_HANDLE) return true;
    std::array<VkCommandBuffer, 2> cbs{};
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = transfer_span_pool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 2;
    if (api_.vkAllocateCommandBuffers(device_, &ai, cbs.data()) != VK_SUCCESS) return false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    for (std::uint32_t i = 0; i < 2; ++i) {
        if (api_.vkBeginCommandBuffer(cbs[i], &bi) != VK_SUCCESS) return false;
        api_.vkCmdWriteTimestamp2(cbs[i], i == 0 ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, transfer_queries_, 2 * idx + i);
        if (api_.vkEndCommandBuffer(cbs[i]) != VK_SUCCESS) return false;
    }
    transfer_pairs_[idx] = cbs;
    return true;
}

VulkanDevice::SpanToken VulkanDevice::begin_span_submit(QueueType queue, std::uint64_t value, bool transfer) {
    SpanToken tok;
    if (!caps_.frame_gpu_span || !frame_gpu_span_active() || (transfer && copy_timestamp_bits_ == 0)) return tok;
    const int q = static_cast<int>(queue);
    tok.queue = queue;
    tok.frame = frame_index();
    std::lock_guard slock(span_mutex_);
    if (span_cmd_pool_ == VK_NULL_HANDLE) {
        if (span_failed_ || !init_frame_spans()) { span_failed_ = true; return tok; }
    }
    tok.touched = true;
    span_newest_ = std::max(span_newest_, tok.frame);
    FrameSpanRecord& rec = frame_spans_[tok.frame % kSpanFrames];
    tok.saved_rec_frame = rec.frame;
    for (int i = 0; i < 3; ++i) tok.saved_rec_fence[i] = rec.max_fence[i];
    tok.saved_rec_overflowed = rec.overflowed;
    if (rec.frame != tok.frame) {
        tok.rec_was_reset = true;
        tok.saved_rec_pairs = std::move(rec.pairs);
        rec.pairs.clear();
        rec.frame = tok.frame;
        for (int i = 0; i < 3; ++i) rec.max_fence[i] = 0;
        rec.overflowed = false;
    }
    // a pair is taken again once the GPU is through with it and no frame that can still be read holds it; else the ring grows
    std::uint32_t cand = span_made_ != 0 ? span_next_ % span_made_ : 0u;
    const auto spare = [&](const SpanPair& p) {
        return (p.fence == 0 || completed_value(p.queue) >= p.fence) && (p.frame == ~std::uint64_t{0} || p.frame + kSpanFrames <= tok.frame);
    };
    if ((span_made_ == 0 || !spare(span_pairs_[cand])) && span_made_ < span_cap_) {
        if (make_span_pair(span_made_)) cand = span_made_++;
        else span_cap_ = span_made_;  // the driver gave no further pair: the ring stays as large as it is
    }
    const SpanPair& cur = span_pairs_[cand];
    if (span_made_ != 0 && (cur.fence == 0 || completed_value(cur.queue) >= cur.fence)) {
        if (transfer) {
            if (!make_transfer_pair(cand)) { rec.overflowed = true; return tok; }
            api_.vkResetQueryPool(device_, transfer_queries_, 2 * cand, 2);
            tok.first = transfer_pairs_[cand][0];
            tok.last = transfer_pairs_[cand][1];
        } else {
            tok.first = span_start_cbs_[cand];
            tok.last = span_end_cbs_[cand];
        }
        tok.saved_span_pair = cur;
        if (cur.frame != ~std::uint64_t{0}) {  // A frame can evict its own first pair.
            FrameSpanRecord& old_rec = frame_spans_[cur.frame % kSpanFrames];
            if (old_rec.frame == cur.frame) {
                tok.evicted_frame = cur.frame;
                tok.saved_evicted_overflowed = old_rec.overflowed;
                old_rec.overflowed = true;
            }
        }
        span_pairs_[cand] = SpanPair{queue, value, tok.frame, transfer};
        span_next_ = cand + 1u;
        rec.pairs.push_back(cand);
        rec.max_fence[q] = std::max(rec.max_fence[q], value);
        tok.idx = cand;
        tok.active = true;
    } else {
        rec.overflowed = true;
    }
    return tok;
}

void VulkanDevice::rollback_span_submit(SpanToken& tok) {
    if (!tok.touched) return;
    const int q = static_cast<int>(tok.queue);
    std::lock_guard slock(span_mutex_);
    if (tok.active) {
        span_pairs_[tok.idx] = tok.saved_span_pair;
        span_next_ = tok.idx;
        if (tok.evicted_frame != ~std::uint64_t{0}) frame_spans_[tok.evicted_frame % kSpanFrames].overflowed = tok.saved_evicted_overflowed;
    }
    FrameSpanRecord& rec = frame_spans_[tok.frame % kSpanFrames];
    if (tok.rec_was_reset) {
        rec.frame = tok.saved_rec_frame;
        rec.pairs = std::move(tok.saved_rec_pairs);
        for (int i = 0; i < 3; ++i) rec.max_fence[i] = tok.saved_rec_fence[i];
        rec.overflowed = tok.saved_rec_overflowed;
    } else {
        if (tok.active && !rec.pairs.empty()) rec.pairs.pop_back();
        rec.max_fence[q] = tok.saved_rec_fence[q];
        rec.overflowed = tok.saved_rec_overflowed;
    }
}

VulkanDevice::RunsRead VulkanDevice::read_frame_runs(std::uint64_t frame, SpanBase& origin, std::vector<GpuRun>& runs) const {
    std::uint64_t need[3] = {};
    std::vector<std::uint32_t> pairs;
    {
        std::lock_guard lock(span_mutex_);
        const FrameSpanRecord& rec = frame_spans_[frame % kSpanFrames];
        if (span_mapped_ == nullptr || rec.frame != frame || rec.overflowed || rec.pairs.empty()) return RunsRead::None;
        for (int q = 0; q < 3; ++q) need[q] = rec.max_fence[q];
        pairs = rec.pairs;
    }
    VkSemaphore wait_sems[3] = {};
    std::uint64_t wait_vals[3] = {};
    std::uint32_t wait_count = 0;
    for (int q = 0; q < 3; ++q) {
        if (need[q] == 0) continue;
        wait_sems[wait_count] = timeline_[q];
        wait_vals[wait_count] = need[q];
        ++wait_count;
    }
    if (wait_count > 0) {
        VkSemaphoreWaitInfo wi{};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = wait_count;
        wi.pSemaphores = wait_sems;
        wi.pValues = wait_vals;
        if (api_.vkWaitSemaphores(device_, &wi, 0) != VK_SUCCESS) return RunsRead::Pending;
    }
    const std::uint32_t bits = transfer_ && copy_timestamp_bits_ != 0 ? std::min(timestamp_bits_, copy_timestamp_bits_) : timestamp_bits_;
    const std::uint64_t mask = bits >= 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1u;
    const auto signed_diff = [bits, mask](std::uint64_t a, std::uint64_t b) noexcept -> std::int64_t {
        if (bits >= 64u) return static_cast<std::int64_t>(a - b);
        const std::uint64_t d = (a - b) & mask;
        const std::uint64_t half = std::uint64_t{1} << (bits - 1u);
        if (d < half) return static_cast<std::int64_t>(d);
        return -static_cast<std::int64_t>((b - a) & mask);
    };
    const auto* ticks = static_cast<const std::uint64_t*>(span_mapped_);
    const std::size_t had = runs.size();
    std::lock_guard lock(span_mutex_);
    const FrameSpanRecord& rec = frame_spans_[frame % kSpanFrames];
    if (rec.frame != frame || rec.overflowed) return RunsRead::None;
    for (const std::uint32_t idx : pairs) {
        const std::size_t base = static_cast<std::size_t>(idx) * 4;
        std::uint64_t read[2]{};
        bool there = span_pairs_[idx].frame == frame;
        if (there && span_pairs_[idx].transfer) {
            there = api_.vkGetQueryPoolResults(device_, transfer_queries_, 2 * idx, 2, sizeof(read), read, sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
        } else if (there) {
            there = ticks[base + 1] != 0 && ticks[base + 3] != 0;
            read[0] = ticks[base];
            read[1] = ticks[base + 2];
        }
        if (!there) { runs.resize(had); return RunsRead::None; }
        const std::uint64_t r0 = read[0] & mask, r1 = read[1] & mask;
        if (!origin.set) origin = SpanBase{r0, static_cast<std::int64_t>(static_cast<double>(r0) * caps_.timestamp_period_ns), true};
        const auto at = [&](std::int64_t d) { return origin.ns + static_cast<std::int64_t>(static_cast<double>(d) * caps_.timestamp_period_ns); };
        const std::int64_t from = signed_diff(r0, origin.tick);
        runs.push_back(GpuRun{at(from), at(from + std::max<std::int64_t>(0, signed_diff(r1, r0)))});
    }
    return RunsRead::Read;
}

bool VulkanDevice::read_earlier_runs(std::uint64_t frame, SpanBase& origin, std::vector<GpuRun>& merged) const {
    merged.clear();
    for (std::uint64_t k = 1; k <= std::min(FrameRuns::kBeside, frame); ++k)
        if (read_frame_runs(frame - k, origin, merged) == RunsRead::Pending) { merged.clear(); return false; }
    merge_runs(merged);
    return true;
}

bool VulkanDevice::frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const {
    ns = 0;
    if (!caps_.frame_gpu_span) return false;
    {
        std::lock_guard lock(span_mutex_);
        if (frame + FrameRuns::kReadable <= span_newest_) return false;
    }
    SpanBase origin;
    std::vector<GpuRun> mine, before;
    if (read_frame_runs(frame, origin, mine) != RunsRead::Read || !read_earlier_runs(frame, origin, before)) return false;
    merge_runs(mine);
    ns = std::max<std::uint64_t>(1, runs_ns(mine) - shared_ns(mine, before));
    return true;
}

bool VulkanDevice::earlier_gpu_runs(std::uint64_t frame, std::vector<GpuRun>& merged) const {
    SpanBase origin;
    return caps_.frame_gpu_span && read_earlier_runs(frame, origin, merged);
}

void VulkanDevice::destroy_query_pool(VkQueryPoolRec& p) {
    if (p.pool != VK_NULL_HANDLE) api_.vkDestroyQueryPool(device_, p.pool, nullptr);
    p.pool = VK_NULL_HANDLE;
    if (p.readback_buffer != VK_NULL_HANDLE) api_.vkDestroyBuffer(device_, p.readback_buffer, nullptr);
    p.readback_buffer = VK_NULL_HANDLE;
    p.mapped = nullptr;
    release(p.readback_memory);
}

QueryPoolHandle VulkanDevice::create_query_pool(std::uint32_t timestamps) {
    if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
    VkQueryPoolCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = timestamps;
    VkQueryPoolRec p;
    p.count = timestamps;
    if (const VkResult vr = api_.vkCreateQueryPool(device_, &qi, nullptr, &p.pool); vr != VK_SUCCESS) { (void)fail("create_query_pool: vkCreateQueryPool failed: " + vk_result_text(vr)); return {}; }
    api_.vkResetQueryPool(device_, p.pool, 0, timestamps);
    const VkDeviceSize readback_bytes = static_cast<VkDeviceSize>(timestamps) * 2 * sizeof(std::uint64_t);
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = readback_bytes;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (api_.vkCreateBuffer(device_, &bi, nullptr, &p.readback_buffer) != VK_SUCCESS) { destroy_query_pool(p); (void)fail("create_query_pool: vkCreateBuffer failed"); return {}; }
    VkMemoryDedicatedRequirements dr{};
    dr.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 req{};
    req.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    req.pNext = &dr;
    VkBufferMemoryRequirementsInfo2 ri{};
    ri.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
    ri.buffer = p.readback_buffer;
    api_.vkGetBufferMemoryRequirements2(device_, &ri, &req);
    if (!allocate(req, dr.prefersDedicatedAllocation == VK_TRUE || dr.requiresDedicatedAllocation == VK_TRUE, MemoryKind::Readback, p.readback_buffer, VK_NULL_HANDLE, p.readback_memory, "create_query_pool")) {
        destroy_query_pool(p);
        return {};
    }
    if (api_.vkBindBufferMemory(device_, p.readback_buffer, p.readback_memory.block->memory, p.readback_memory.offset) != VK_SUCCESS) {
        destroy_query_pool(p);
        (void)fail("create_query_pool: vkBindBufferMemory failed");
        return {};
    }
    name_object(VK_OBJECT_TYPE_BUFFER, handle_bits(p.readback_buffer), "query-readback");
    p.mapped = p.readback_memory.mapped();
    if (p.mapped != nullptr) std::memset(p.mapped, 0, static_cast<std::size_t>(readback_bytes));
    return QueryPoolHandle{pools_.allocate(std::move(p))};
}

bool VulkanDevice::resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) {
    std::fill(out_ns.begin(), out_ns.end(), 0u);
    const VkQueryPoolRec* p = pools_.get(pool);
    if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
    std::uint64_t need[3] = {};
    bool written = false;
    {
        std::lock_guard qlock(query_mutex_);
        for (int q = 0; q < 3; ++q) need[q] = p->last_fence[q];
        written = p->written;
    }
    if (!written) return true;
    VkSemaphore wait_sems[3] = {};
    std::uint64_t wait_vals[3] = {};
    std::uint32_t wait_count = 0;
    for (int q = 0; q < 3; ++q) {
        if (need[q] == 0) continue;
        wait_sems[wait_count] = timeline_[q];
        wait_vals[wait_count] = need[q];
        ++wait_count;
    }
    if (wait_count > 0) {
        // non-blocking semaphore wait (timeout 0) establishes the host-read visibility dependency (Vulkan 1.3 Synchronization, Semaphore Wait Operation)
        VkSemaphoreWaitInfo wi{};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = wait_count;
        wi.pSemaphores = wait_sems;
        wi.pValues = wait_vals;
        if (api_.vkWaitSemaphores(device_, &wi, 0) != VK_SUCCESS) return false;
    }
    if (p->mapped == nullptr) return false;
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(out_ns.size(), p->count));
    const auto* ticks = static_cast<const std::uint64_t*>(p->mapped);
    const std::uint64_t mask = timestamp_bits_ >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << timestamp_bits_) - 1;
    for (std::uint32_t i = 0; i < n; ++i)
        out_ns[i] = ticks[2 * i + 1] != 0 ? static_cast<std::uint64_t>(static_cast<double>(ticks[2 * i] & mask) * caps_.timestamp_period_ns) : 0;
    return true;
}

bool VulkanDevice::recover_images(std::span<CommandList* const> lists, bool fallback) {
    if (abandoned_.empty()) return true;
    const bool needed = std::any_of(lists.begin(), lists.end(), [&](CommandList* list) {
        const auto& images = static_cast<VulkanCommandList*>(list)->images_;
        return std::any_of(abandoned_.begin(), abandoned_.end(), [&](const Crossing& r) {
            return std::find(images.begin(), images.end(), r.image) != images.end();
        });
    });
    if (!needed && !fallback) return true;
    // Match the outstanding release before discarding the failed upload's contents.
    UploadBatch repair;
    if (!begin_work(repair, QueueType::Copy)) return false;
    for (const Crossing& r : abandoned_) {
        r.record(api_, repair.cb, family_, copy_family_, false);
        r.discard(api_, repair.cb);
        r.record(api_, repair.cb, copy_family_, family_, true);
    }
    if (!end_work(repair) || !submit_work(repair, 0, submitted_[0], false)) return false;
    if (!graphics_acquire(abandoned_, submitted_[kCopy])) {
        for (auto& r : abandoned_) {
            r.value = submitted_[kCopy];
            returns_.push_back(r);
        }
        abandoned_.clear();
        return false;
    }
    abandoned_.clear();
    return true;
}

bool VulkanDevice::prepare_transfer(TransferWork& work, std::vector<Crossing>& ranges) {
    auto& fresh = work.fresh;
    auto& released = work.released;
    {
        std::lock_guard lock(upload_mutex_);
        for (const auto& r : ranges) {
            const auto it = new_images_.find(r.image);
            if (it == new_images_.end()) released.push_back(r);
            else fresh.emplace(*it);
        }
    }
    if (!released.empty()) {
        if (!begin_work(work.release, QueueType::Graphics)) return false;
        for (const auto& r : released) r.record(api_, work.release.cb, family_, copy_family_, true);
        if (!end_work(work.release)) return false;
    }
    auto& before = work.before;
    if (!begin_work(before, QueueType::Copy)) return false;
    for (const Crossing& r : released) r.record(api_, before.cb, family_, copy_family_, false);
    if (!fresh.empty()) {
        // Initialise every slice once. Subsequent copies can take back a single mip and layer.
        ranges = released;
        for (const auto& [image, shape] : fresh) {
            Crossing r;
            r.image = image;
            r.discard(api_, before.cb);
            for (std::uint32_t mip = 0; mip < shape.mips; ++mip)
                for (std::uint32_t layer = 0; layer < shape.layers; ++layer) {
                    r.range = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1};
                    ranges.push_back(r);
                }
        }
    }
    if (!end_work(before) || !begin_work(work.after, QueueType::Copy)) return false;
    for (const Crossing& r : ranges) r.record(api_, work.after.cb, copy_family_, family_, true);
    return end_work(work.after);
}

bool VulkanDevice::submit_lists(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& out) {
    JAGE_PROFILE_ZONE("submit", "rhi");
    out = 0;
    if (!check(static_cast<int>(queue) < 3, "submit: no such queue")) return false;
    const int q = static_cast<int>(queue);
    bool transfer = transfer_ && q == kCopy;
    for (CommandList* l : lists) {
        auto* vl = static_cast<VulkanCommandList*>(l);
        if (!check(vl != nullptr && vl->queue() == queue, "submit: a list recorded for another queue")) return false;
        if (!check(!vl->recording(), "submit: a list that is still recording")) return false;
        transfer = transfer && vl->transferable_;
    }
    std::vector<VkCommandBuffer> cbs;
    cbs.reserve(lists.size() + 2);
    std::vector<Crossing> ranges;
    std::set<std::tuple<std::uint64_t, std::uint32_t, std::uint32_t>> seen;
    for (CommandList* list : lists) {
        const auto& vl = *static_cast<VulkanCommandList*>(list);
        cbs.push_back(transfer ? vl.transfer_cb_ : vl.buffer());
        if (transfer) for (const Crossing& r : vl.crossings_) {
            if (seen.emplace(handle_bits(r.image), r.range.baseMipLevel, r.range.baseArrayLayer).second) ranges.push_back(r);
        }
    }
    const bool fallback = transfer_ && q == kCopy && !transfer;
    TransferWork work(*this);
    std::unique_lock lock(submit_mutex_, std::defer_lock);
    if (ranges.empty()) lock.lock();
    else {
        const auto requested = ranges;
        for (;;) {
            if (!prepare_transfer(work, ranges)) return false;
            lock.lock();
            // An earlier submit can take a new image while its barriers are recorded.
            bool current = true;
            if (!work.fresh.empty()) {
                std::lock_guard uploads(upload_mutex_);
                for (const auto& item : work.fresh) if (!new_images_.contains(item.first)) current = false;
            }
            if (current) break;
            lock.unlock();
            work.reset();
            ranges = requested;
        }
    }
    if (lost_.load()) return false;
    if (transfer_ && !transfer) {
        std::lock_guard uploads(upload_mutex_);
        if (!new_images_.empty()) for (CommandList* list : lists)
            for (VkImage image : static_cast<VulkanCommandList*>(list)->images_) setup_image_locked(image);
    }
    const auto errors = gpu_errors();
    flush_locked();
    if (lost_.load() || (q == kCopy && gpu_errors() != errors)) return false;
    if (!recover_images(lists, fallback)) return false;
    // A graphics fallback is itself a consumer of the preceding Copy submit.
    const auto through = fallback ? submitted_[kCopy] : pending_wait_[q][kCopy];
    if (transfer_ && !acquire_returns(through)) return false;
    if (!ranges.empty()) {
        std::uint64_t prior = 0;
        for (const auto& r : returns_)
            if (seen.contains({handle_bits(r.image), r.range.baseMipLevel, r.range.baseArrayLayer})) prior = r.value;
        if (!acquire_returns(prior)) return false;
        constexpr int compute = static_cast<int>(QueueType::Compute);
        if (!work.released.empty() && !submit_work(work.release, compute, pending_wait_[kCopy][compute], false)) return false;
        cbs.insert(cbs.begin(), work.before.cb);
        cbs.push_back(work.after.cb);
    }
    const VkQueue target = vk_queue(fallback ? QueueType::Graphics : queue);
    std::vector<VkSemaphore> waits;
    std::vector<std::uint64_t> wait_values;
    for (int s = 0; s < 3; ++s) {
        std::uint64_t value = pending_wait_[q][s];
        if (s == 0 && !transfer && target != vk_queue(QueueType::Graphics) && upload_value_ > upload_waited_[q]) value = std::max(value, upload_value_);
        if (s == 0 && !work.released.empty()) value = std::max(value, submitted_[0]);
        if (s == kCopy && q != kCopy && buffer_upload_ > buffer_waited_[q]) value = std::max(value, buffer_upload_);
        if (s == kCopy && q == kCopy && transfer_ && transfer != last_copy_transfer_) value = std::max(value, submitted_[kCopy]);
        if (value == 0) continue;
        waits.push_back(timeline_[s]);
        wait_values.push_back(value);
    }
    // the swapchain images acquired since: the first graphics work after an acquire waits until the presentation engine let the image go
    const std::vector<VkSemaphore> acquired = queue == QueueType::Graphics ? std::move(pending_acquires_) : std::vector<VkSemaphore>{};
    if (queue == QueueType::Graphics) pending_acquires_.clear();
    for (const VkSemaphore a : acquired) {
        waits.push_back(a);
        wait_values.push_back(0);
    }
    if (q == 0 && g_hold_next.exchange(false, std::memory_order_acq_rel)) {
        VkSemaphoreTypeCreateInfo hold_type{};
        hold_type.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
        hold_type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo hold_info{};
        hold_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        hold_info.pNext = &hold_type;
        VkSemaphore hold = VK_NULL_HANDLE;
        if (api_.vkCreateSemaphore(device_, &hold_info, nullptr, &hold) == VK_SUCCESS) {
            waits.push_back(hold);
            wait_values.push_back(1);
            held_semaphores_.push_back(hold);
            std::lock_guard held(g_hold_mutex);
            g_held = HeldQueue{api_.vkSignalSemaphore, device_, hold};
        }
    }
    const std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    const std::uint64_t value = submitted_[q] + 1;
    // record each touched pool's target fence before vkQueueSubmit so another thread cannot read stale data while the GPU copies
    struct SavedQuery { QueryPoolHandle pool; std::uint64_t prev_fence = 0; bool prev_written = false; };
    std::vector<SavedQuery> saved_queries;
    {
        std::lock_guard qlock(query_mutex_);
        for (CommandList* l : lists) {
            auto* vl = static_cast<VulkanCommandList*>(l);
            if (vl == nullptr || vl->queue() != queue || vl->recording()) continue;
            for (const VulkanCommandList::ResolvedQuery& rq : vl->resolves()) {
                if (VkQueryPoolRec* p = pools_.get(rq.pool); p != nullptr) {
                    if (std::none_of(saved_queries.begin(), saved_queries.end(), [&](const SavedQuery& s) { return s.pool == rq.pool; }))
                        saved_queries.push_back(SavedQuery{rq.pool, p->last_fence[q], p->written});
                    p->last_fence[q] = std::max(p->last_fence[q], value);
                    p->written = true;
                }
            }
        }
    }
    // bracket non-empty submits on every queue with pre-recorded start/end timestamp buffers while a span consumer is active
    std::vector<VkCommandBuffer> submit_cbs;
    SpanToken span_tok = !cbs.empty() ? begin_span_submit(queue, value, transfer) : SpanToken{};
    if (span_tok.active) {
        submit_cbs.reserve(cbs.size() + 2);
        submit_cbs.push_back(span_tok.first);
        submit_cbs.insert(submit_cbs.end(), cbs.begin(), cbs.end());
        submit_cbs.push_back(span_tok.last);
    }
    const std::span<const VkCommandBuffer> batch_cbs = span_tok.active ? std::span<const VkCommandBuffer>(submit_cbs) : std::span<const VkCommandBuffer>(cbs);
    VkTimelineSemaphoreSubmitInfo ts{};
    ts.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ts.waitSemaphoreValueCount = static_cast<std::uint32_t>(wait_values.size());
    ts.pWaitSemaphoreValues = wait_values.data();
    ts.signalSemaphoreValueCount = 1;
    ts.pSignalSemaphoreValues = &value;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &ts;
    si.waitSemaphoreCount = static_cast<std::uint32_t>(waits.size());
    si.pWaitSemaphores = waits.data();
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = static_cast<std::uint32_t>(batch_cbs.size());
    si.pCommandBuffers = batch_cbs.data();
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &timeline_[q];
    const VkResult r = g_lose_device.exchange(false, std::memory_order_acq_rel) ? VK_ERROR_DEVICE_LOST :
        q == kCopy ? submit_copy(target, si, transfer) : api_.vkQueueSubmit(target, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        rollback_span_submit(span_tok);
        if (!saved_queries.empty()) {
            std::lock_guard qlock(query_mutex_);
            for (const SavedQuery& s : saved_queries) {
                if (VkQueryPoolRec* p = pools_.get(s.pool); p != nullptr) {
                    p->last_fence[q] = s.prev_fence;
                    p->written = s.prev_written;
                }
            }
        }
        gpu_failures_.fetch_add(1, std::memory_order_acq_rel);
        (void)fail("submit: vkQueueSubmit failed: " + vk_result_text(r) + ", nothing was submitted");
        if (r == VK_ERROR_DEVICE_LOST) report_fault();
        if (queue == QueueType::Graphics) pending_acquires_ = acquired;
        abandoned_.insert(abandoned_.end(), work.released.begin(), work.released.end());
        if (q == kCopy) copy_failed_.store(true);
        else out = submitted_[q];
        return false;
    }
    submitted_[q] = value;
    if (q == kCopy) last_copy_transfer_ = transfer;
    if (work.before.pool != VK_NULL_HANDLE) {
        keep_work(work.before, value);
        keep_work(work.after, value);
        std::lock_guard uploads(upload_mutex_);
        for (const auto& item : work.fresh) new_images_.erase(item.first);
    }
    for (Crossing& range : ranges) {
        range.value = value;
        returns_.push_back(range);
    }
    for (int s = 0; s < 3; ++s) pending_wait_[q][s] = 0;
    for (const VkSemaphore a : acquired)
        for (auto& [sem, free_at] : acquire_semaphores_) if (sem == a) free_at = value;
    if (target != vk_queue(QueueType::Graphics) && !transfer) upload_waited_[q] = upload_value_;
    if (q != kCopy) buffer_waited_[q] = buffer_upload_;
    for (CommandList* l : lists) {
        auto* vl = static_cast<VulkanCommandList*>(l);
        if (vl == nullptr || vl->queue() != queue) continue;
        vl->set_last_fence(value);
        // a swapchain image this batch moved out of UNDEFINED has its layout now: a later list (a read-back before the present) keeps its pixels
        for (const auto& [handle, image] : vl->first_uses())
            if (VkTextureRec* t = textures_.get(handle); t != nullptr && t->image == image) t->fresh = false;
        stats_.draws += vl->draws;
        stats_.dispatches += vl->dispatches;
        stats_.render_encoders += vl->render_encoders;
        stats_.compute_encoders += vl->compute_encoders;
        stats_.blit_encoders += vl->blit_encoders;
        ++stats_.command_lists;
    }
    out = value;
    return true;
}

void VulkanDevice::wait(QueueType queue, std::uint64_t value) {
    JAGE_PROFILE_ZONE("wait", "rhi");
    if (static_cast<int>(queue) >= 3 || value == 0) return;
    if (completed_value(queue) >= value || lost_.load()) return;
    if (queue == QueueType::Copy && copy_failed_.load() && value > submitted_value(queue)) return;
    count_gpu_wait();
    VkSemaphoreWaitInfo wi{};
    wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline_[static_cast<int>(queue)];
    wi.pValues = &value;
    for (;;) {
        const VkResult r = api_.vkWaitSemaphores(device_, &wi, 1'000'000'000ull);
        if (r == VK_SUCCESS) return;
        if (r != VK_TIMEOUT) {
            gpu_failures_.fetch_add(1, std::memory_order_acq_rel);
            (void)fail("wait: vkWaitSemaphores failed: " + vk_result_text(r) + ", the device is lost");
            if (r == VK_ERROR_DEVICE_LOST) report_fault();
            return;
        }
        if (gpu_errors() != 0) { (void)fail("wait: the queue did not advance for one second after a GPU failure"); return; }
    }
}

void VulkanDevice::report_fault() {
    lost_.store(true, std::memory_order_release);
    if (!fault_ext_ || fault_reported_.exchange(true)) return;
    VkDeviceFaultCountsEXT counts{};
    counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
    if (api_.vkGetDeviceFaultInfoEXT(device_, &counts, nullptr) != VK_SUCCESS) return;
    counts.vendorBinarySize = 0;
    std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
    std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
    VkDeviceFaultInfoEXT info{};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
    info.pAddressInfos = addresses.data();
    info.pVendorInfos = vendor.data();
    const VkResult r = api_.vkGetDeviceFaultInfoEXT(device_, &counts, &info);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return;
    core::emit(core::Severity::Error, "rhi", "device fault: " + std::string(info.description));
    char line[160];
    for (std::uint32_t i = 0; i < counts.addressInfoCount && i < addresses.size(); ++i) {
        std::snprintf(line, sizeof line, "device fault address: type %d at 0x%llx, precision %llu", static_cast<int>(addresses[i].addressType), static_cast<unsigned long long>(addresses[i].reportedAddress),
                      static_cast<unsigned long long>(addresses[i].addressPrecision));
        core::emit(core::Severity::Error, "rhi", line);
    }
    for (std::uint32_t i = 0; i < counts.vendorInfoCount && i < vendor.size(); ++i) {
        std::snprintf(line, sizeof line, ": code 0x%llx, data 0x%llx", static_cast<unsigned long long>(vendor[i].vendorFaultCode), static_cast<unsigned long long>(vendor[i].vendorFaultData));
        core::emit(core::Severity::Error, "rhi", "device fault vendor: " + std::string(vendor[i].description) + line);
    }
}

void VulkanDevice::release_deferred(const Deferred& d) {
    if (transfer_ && d.kind == Deferred::Texture) {
        std::lock_guard lock(submit_mutex_);
        if (const auto* t = textures_.get_held(d.handle)) {
            const auto matches = [&](const Crossing& r) { return r.image == t->image; };
            std::erase_if(returns_, matches);
            std::erase_if(abandoned_, matches);
            std::lock_guard uploads(upload_mutex_);
            new_images_.erase(t->image);
        }
    }
    switch (d.kind) {
        case Deferred::Buffer: buffers_.recycle_with(d.handle, [&](VkBufferRec& b) {
            if (b.memory.valid()) account_buffer_retired(b.desc.size);
            (void)buffers_idx_.release(b.bindless, [&] { leave_heap(7, b.bindless); });
            destroy_buffer(b);
        }); break;
        case Deferred::Texture: textures_.recycle_with(d.handle, [&](VkTextureRec& t) {
            if (!t.swapchain && t.conversion == nullptr && t.memory.valid()) {
                if (t.memory.block->lazy) lazy_textures_.fetch_sub(1, std::memory_order_relaxed);
                else account_texture_retired(t.bytes);
            }
            (void)textures_idx_.release(t.bindless, [&] { leave_heap(2, t.bindless); });
            destroy_texture(t);
        }); break;
        case Deferred::Sampler: samplers_.recycle_with(d.handle, [&](VkSamplerRec& s) { samplers_idx_.release(s.bindless); api_.vkDestroySampler(device_, s.sampler, nullptr); }); break;
        case Deferred::QueryPool: pools_.recycle_with(d.handle, [&](VkQueryPoolRec& p) { destroy_query_pool(p); }); break;
        case Deferred::Pipeline: pipelines_.recycle_with(d.handle, [&](VkPipelineRec& p) { destroy_pipeline(p); }); break;
        case Deferred::Backend: { std::lock_guard lock(heap_mutex_); if (d.backend_token < fixed_sets_.size()) fixed_sets_[static_cast<std::size_t>(d.backend_token)].free = true; break; }
    }
}

void VulkanDevice::report(VulkanDeviceReport& out) const {
    out.validation_layer = layer_;
    out.null_descriptors = null_descriptor_;
    out.validation_messages = validation_messages_.load(std::memory_order_relaxed);
    out.api_version = api_version_;
    out.queues = queue_count_;
    out.graphics_family = family_;
    out.transfer = transfer_;
    out.sync_validation = sync_validation_;
    out.transfer_submits = transfer_submits_.load();
    out.graphics_copies = graphics_copies_.load();
    out.acquired_ranges = acquired_ranges_.load();
    {
        std::lock_guard lock(submit_mutex_);
        out.pending_ranges = returns_.size();
    }
    out.first_use_transitions = first_use_transitions_.load(std::memory_order_relaxed);
    out.images_acquired = images_acquired_.load(std::memory_order_relaxed);
    out.pass_dependencies = pass_dependencies_.load(std::memory_order_relaxed);
    // the memory lock alone: a buffer pool's lock is taken before it (destroy_buffer), never after
    std::lock_guard lock(memory_mutex_);
    out.memory = {};
    for (const std::unique_ptr<MemoryBlock>& b : blocks_) {
        ++out.memory.device_memories;
        if (b->dedicated) continue;
        ++out.memory.blocks;
        out.memory.ranges += static_cast<std::uint32_t>(b->ranges.live_ranges());
        out.memory.block_bytes += b->size;
        out.memory.used_bytes += b->ranges.used();
    }
    // the upload batches' staging is counted apart: it lives until its batch completed, whenever a caller reads the count
    out.memory.staging_ranges = staging_ranges_.load(std::memory_order_relaxed);
    out.memory.ranges -= std::min(out.memory.ranges, out.memory.staging_ranges);
}

// ---- swapchain ----

VkSemaphore VulkanDevice::binary_semaphore(VkResult& result) {
    VkSemaphoreCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore s = VK_NULL_HANDLE;
    result = api_.vkCreateSemaphore(device_, &si, nullptr, &s);
    return result == VK_SUCCESS ? s : VK_NULL_HANDLE;
}

namespace {
const char* transform_name(std::uint32_t turns) noexcept {
    switch (turns) {
        case 1: return "rotate-90";
        case 2: return "rotate-180";
        case 3: return "rotate-270";
        default: return "identity";
    }
}
// The formats of a frame's image in the order a request for `wanted` takes them: itself, then its partner with red and blue swapped.
std::vector<VkFormat> swap_formats(Format wanted) {
    switch (wanted) {
        case Format::BGRA8Unorm: case Format::RGBA8Unorm: return {vk_format(wanted), vk_format(wanted == Format::BGRA8Unorm ? Format::RGBA8Unorm : Format::BGRA8Unorm)};
        case Format::BGRA8Srgb: case Format::RGBA8Srgb: return {vk_format(wanted), vk_format(wanted == Format::BGRA8Srgb ? Format::RGBA8Srgb : Format::BGRA8Srgb)};
        default: return {vk_format(wanted)};
    }
}
Format rhi_format(VkFormat f) noexcept {
    for (std::size_t i = 1; i < static_cast<std::size_t>(Format::Count); ++i) if (vk_format(static_cast<Format>(i)) == f) return static_cast<Format>(i);
    return Format::Unknown;
}
}  // namespace

static DisplayCaps surface_colors(std::span<const VkSurfaceFormatKHR> formats) {
    DisplayCaps caps;
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 && f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) caps.hdr10 = true;
        if (f.format == VK_FORMAT_R16G16B16A16_SFLOAT && f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT) caps.scrgb = true;
    }
    return caps;
}

SwapchainOutput VulkanDevice::swapchain_output(SwapchainHandle h) const {
    std::lock_guard lock(swapchain_mutex_);
    const VkSwapchainRec* rec = swapchains_.get(h);
    if (!colorspace_ext_ || rec == nullptr || rec->desc.headless) return {};
    std::uint32_t count = 0;
    if (api_.vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, rec->surface, &count, nullptr) != VK_SUCCESS || count == 0) return {{}, rec->active};
    std::vector<VkSurfaceFormatKHR> formats(count);
    if (api_.vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, rec->surface, &count, formats.data()) != VK_SUCCESS) return {{}, rec->active};
    return {surface_colors(formats), rec->active};
}

void VulkanDevice::consume_acquire_locked(VkSwapchainRec& rec) {
    // an image acquired and not presented: an empty batch waits for its semaphore, which then goes back to the pool
    const auto it = std::find(pending_acquires_.begin(), pending_acquires_.end(), rec.pending);
    if (rec.pending != VK_NULL_HANDLE && it != pending_acquires_.end()) {
        pending_acquires_.erase(it);
        if (const VkResult vr = submit_waits_locked(std::span<const VkSemaphore>(&rec.pending, 1), VK_NULL_HANDLE); vr != VK_SUCCESS) (void)fail("swapchain: vkQueueSubmit of an acquire's wait failed: " + vk_result_text(vr));
    }
    rec.pending = VK_NULL_HANDLE;
}

void VulkanDevice::release_swapchain(VkSwapchainRec& rec, bool surface) {
    if (rec.swapchain != VK_NULL_HANDLE || (surface && rec.surface != VK_NULL_HANDLE)) {
        // the queue's present operations too, which no timeline value covers; an acquire no batch waited for is waited for first
        std::lock_guard sl(submit_mutex_);
        consume_acquire_locked(rec);
        count_gpu_wait();  // a resize inside a frame waits for the whole device: counted as any wait
        (void)api_.vkDeviceWaitIdle(device_);
    }
    if (VkTextureRec* t = textures_.get(rec.image)) {
        t->image = VK_NULL_HANDLE;
        t->views.clear();
        t->fresh = false;
    }
    for (VkImageView v : rec.views) api_.vkDestroyImageView(device_, v, nullptr);
    rec.views.clear();
    rec.images.clear();
    rec.shown.clear();
    for (VkSemaphore s : rec.rendered) api_.vkDestroySemaphore(device_, s, nullptr);
    rec.rendered.clear();
    if (rec.swapchain != VK_NULL_HANDLE) api_.vkDestroySwapchainKHR(device_, rec.swapchain, nullptr);
    rec.swapchain = VK_NULL_HANDLE;
    if (surface && rec.surface != VK_NULL_HANDLE) api_.vkDestroySurfaceKHR(instance_, rec.surface, nullptr);
    if (surface) rec.surface = VK_NULL_HANDLE;
    rec.acquired = false;
}

VulkanDevice::Built VulkanDevice::build_swapchain(VkSwapchainRec& rec) {
    const auto failed = [&](const std::string& what) { (void)fail("swapchain: " + what); return Built::Failed; };
    VkSurfaceCapabilitiesKHR caps{};
    const VkResult cr = api_.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, rec.surface, &caps);
    if (cr == VK_ERROR_SURFACE_LOST_KHR) { rec.lost = true; return failed("the window's surface is lost"); }
    if (cr != VK_SUCCESS) return failed("vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: " + vk_result_text(cr));
    // pre-rotation: the image keeps the display's own orientation and the frame is drawn turned into it, so the compositor turns nothing
    const SwapchainPlan plan = plan_for(caps, rec.desc);
    const std::uint32_t turns = plan.turns;
    const VkSurfaceTransformFlagBitsKHR transform = vk_transform(plan, caps);
    const VkExtent2D window{plan.window_width, plan.window_height}, extent{plan.width, plan.height};
    if (extent.width == 0 || extent.height == 0) return Built::NoSize;  // a hidden window: the next acquire tries again
    std::uint32_t n = 0;
    (void)api_.vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, rec.surface, &n, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(n);
    (void)api_.vkGetPhysicalDeviceSurfaceFormatsKHR(physical_, rec.surface, &n, formats.data());
    VkSurfaceFormatKHR chosen{VK_FORMAT_UNDEFINED, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    for (const VkFormat want : swap_formats(rec.desc.format)) {
        for (const VkSurfaceFormatKHR& f : formats) if (f.format == want && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { chosen = f; break; }
        if (chosen.format != VK_FORMAT_UNDEFINED) break;
    }
    if (chosen.format == VK_FORMAT_UNDEFINED) return failed("the surface offers no " + std::string(format_name(rec.desc.format)) + " image and no partner of it with red and blue swapped");
    n = 0;
    (void)api_.vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, rec.surface, &n, nullptr);
    std::vector<VkPresentModeKHR> modes(n);
    (void)api_.vkGetPhysicalDeviceSurfacePresentModesKHR(physical_, rec.surface, &n, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;  // every surface has it
    if (rec.desc.vsync_count == 0)
        for (const VkPresentModeKHR m : {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR})
            if (mode == VK_PRESENT_MODE_FIFO_KHR && std::find(modes.begin(), modes.end(), m) != modes.end()) mode = m;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (const VkCompositeAlphaFlagBitsKHR a : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR})
        if ((caps.supportedCompositeAlpha & a) != 0) { alpha = a; break; }
    const std::uint32_t count = plan.images;
    const bool readable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    VkSwapchainCreateInfoKHR ci{};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = rec.surface;
    ci.minImageCount = count;
    ci.imageFormat = chosen.format;
    ci.imageColorSpace = chosen.colorSpace;
    ci.imageExtent = extent;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (readable ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = transform;
    ci.compositeAlpha = alpha;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = rec.swapchain;
    VkSwapchainKHR made = VK_NULL_HANDLE;
    rec.active = colorspace_ext_ && !rec.desc.headless ? surface_colors(formats).choose(rec.desc.output) : OutputMode::SDR;
    if (rec.active != OutputMode::SDR) {
        const bool pq = rec.active == OutputMode::HDR10;
        ci.imageFormat = pq ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;
        ci.imageColorSpace = pq ? VK_COLOR_SPACE_HDR10_ST2084_EXT : VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT;
    }
    VkResult r = api_.vkCreateSwapchainKHR(device_, &ci, nullptr, &made);
    if (r != VK_SUCCESS && rec.active != OutputMode::SDR) {
        rec.active = OutputMode::SDR;
        ci.imageFormat = chosen.format;
        ci.imageColorSpace = chosen.colorSpace;
        ci.oldSwapchain = VK_NULL_HANDLE;
        r = api_.vkCreateSwapchainKHR(device_, &ci, nullptr, &made);
    }
    chosen = {ci.imageFormat, ci.imageColorSpace};
    release_swapchain(rec, false);  // the old one retires once the new one exists; its images are no frame's any more
    rec.stale = true;               // until the whole swapchain stands: the next acquire builds again
    if (r != VK_SUCCESS) return failed("vkCreateSwapchainKHR failed: " + vk_result_text(r));
    rec.swapchain = made;
    const auto unwind = [&](const std::string& what) { release_swapchain(rec, false); return failed(what); };
    n = 0;
    if (const VkResult vr = api_.vkGetSwapchainImagesKHR(device_, made, &n, nullptr); vr != VK_SUCCESS) return unwind("vkGetSwapchainImagesKHR failed: " + vk_result_text(vr));
    if (n == 0) return unwind("vkGetSwapchainImagesKHR failed: the swapchain has no images");
    rec.images.resize(n);
    if (const VkResult vr = api_.vkGetSwapchainImagesKHR(device_, made, &n, rec.images.data()); vr != VK_SUCCESS) return unwind("vkGetSwapchainImagesKHR failed: " + vk_result_text(vr));
    rec.images.resize(n);
    rec.shown.assign(n, 0);
    for (VkImage image : rec.images) {
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = chosen.format;
        vi.subresourceRange = VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view = VK_NULL_HANDLE;
        if (const VkResult vr = api_.vkCreateImageView(device_, &vi, nullptr, &view); vr != VK_SUCCESS) return unwind("vkCreateImageView failed: " + vk_result_text(vr));
        rec.views.push_back(view);
        VkResult made_semaphore = VK_SUCCESS;
        const VkSemaphore rendered = binary_semaphore(made_semaphore);
        if (rendered == VK_NULL_HANDLE) return unwind("vkCreateSemaphore failed: " + vk_result_text(made_semaphore));
        rec.rendered.push_back(rendered);
    }
    rec.format = chosen.format;
    rec.extent = extent;
    rec.turns = turns;
    rec.transform = transform;
    rec.stale = rec.suboptimal = false;
    if (VkTextureRec* t = textures_.get(rec.image)) {
        t->desc.width = extent.width;
        t->desc.height = extent.height;
        t->desc.format = rhi_format(chosen.format);
        t->desc.usage = TextureUsage::RenderTarget | (readable ? TextureUsage::CopySource : 0u);
    }
    core::emit(core::Severity::Info, "rhi", "vulkan swapchain " + std::to_string(extent.width) + "x" + std::to_string(extent.height) + " for a window of " + std::to_string(window.width) + "x" +
                                            std::to_string(window.height) + ", transform " + transform_name(turns) + ", " + std::to_string(rec.images.size()) + " images of " +
                                            std::string(format_name(rhi_format(chosen.format))) + ", " + (mode == VK_PRESENT_MODE_FIFO_KHR ? "fifo" : mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "immediate"));
    return Built::Yes;
}

SwapchainHandle VulkanDevice::create_swapchain(const SwapchainDesc& desc) {
    if (!check(surface_ext_ && swapchain_ext_, "create_swapchain: this Vulkan device presents to no window: the loader or the driver offers no surface for one (manual 08, \"Vulkan swapchain\")")) return {};
    if (!check(desc.headless || desc.surface.layer_or_hwnd != nullptr, "create_swapchain: the surface names no window")) return {};
    VkSwapchainRec rec;
    rec.desc = desc;
    rec.desc.vsync_count = std::min(desc.vsync_count, 4u);
    if (desc.headless) {
        if (!check(headless_ext_ && api_.vkCreateHeadlessSurfaceEXT != nullptr, "create_swapchain: the Vulkan loader or this device's driver offers no VK_EXT_headless_surface")) return {};
        VkHeadlessSurfaceCreateInfoEXT hi{};
        hi.sType = VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT;
        if (const VkResult vr = api_.vkCreateHeadlessSurfaceEXT(instance_, &hi, nullptr, &rec.surface); vr != VK_SUCCESS) { (void)fail("create_swapchain: vkCreateHeadlessSurfaceEXT failed: " + vk_result_text(vr)); return {}; }
    } else {
#if defined(__ANDROID__)
        VkAndroidSurfaceCreateInfoKHR si{};
        si.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        si.window = static_cast<ANativeWindow*>(desc.surface.layer_or_hwnd);
        if (!check(api_.vkCreateAndroidSurfaceKHR != nullptr, "create_swapchain: the Vulkan loader offers no vkCreateAndroidSurfaceKHR")) return {};
        if (const VkResult vr = api_.vkCreateAndroidSurfaceKHR(instance_, &si, nullptr, &rec.surface); vr != VK_SUCCESS) { (void)fail("create_swapchain: vkCreateAndroidSurfaceKHR failed: " + vk_result_text(vr)); return {}; }
#elif defined(__linux__)
        if (!check(desc.surface.display != nullptr, "create_swapchain: the surface names a window without its X display")) return {};
        XlibSurfaceInfo si;
        si.display = desc.surface.display;
        si.window = reinterpret_cast<unsigned long>(desc.surface.layer_or_hwnd);
        if (!check(api_.vkCreateXlibSurfaceKHR != nullptr, "create_swapchain: the Vulkan loader offers no vkCreateXlibSurfaceKHR")) return {};
        if (const VkResult vr = api_.vkCreateXlibSurfaceKHR(instance_, &si, nullptr, &rec.surface); vr != VK_SUCCESS) { (void)fail("create_swapchain: vkCreateXlibSurfaceKHR failed: " + vk_result_text(vr)); return {}; }
#endif
    }
    VkBool32 presents = VK_FALSE;
    const VkResult support = rec.surface == VK_NULL_HANDLE ? VK_ERROR_SURFACE_LOST_KHR : api_.vkGetPhysicalDeviceSurfaceSupportKHR(physical_, family_, rec.surface, &presents);
    if (support != VK_SUCCESS || presents == VK_FALSE) {
        if (rec.surface != VK_NULL_HANDLE) api_.vkDestroySurfaceKHR(instance_, rec.surface, nullptr);
        if (rec.surface == VK_NULL_HANDLE) (void)fail("create_swapchain: no surface was made for the window");
        else if (support != VK_SUCCESS) (void)fail("create_swapchain: vkGetPhysicalDeviceSurfaceSupportKHR failed: " + vk_result_text(support));
        else (void)fail("create_swapchain: the graphics queue family cannot present to the window");
        return {};
    }
    VkTextureRec t;
    t.desc.format = desc.format;
    t.desc.usage = TextureUsage::RenderTarget;
    t.name = "swapchain";
    t.desc.name = t.name;
    t.swapchain = true;
    rec.image = TextureHandle{textures_.allocate(std::move(t))};
    std::lock_guard lock(swapchain_mutex_);
    const Built built = build_swapchain(rec);
    if (built == Built::Failed) {
        release_swapchain(rec, true);
        if (textures_.retire(rec.image) != nullptr) textures_.recycle(rec.image);
        return {};
    }
    rec.stale = built == Built::NoSize;  // a window without a size yet: built at the first acquire that finds one
    return SwapchainHandle{swapchains_.allocate(std::move(rec))};
}

void VulkanDevice::resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) {
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.get(sc);
    if (!check(rec != nullptr, "resize_swapchain: swapchain handle is not alive")) return;
    rec->desc.width = width;
    rec->desc.height = height;
    if (build_swapchain(*rec) == Built::NoSize) rec->stale = true;
}

void VulkanDevice::set_vsync_count(SwapchainHandle sc, std::uint32_t count) {
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.get(sc);
    if (!check(rec != nullptr, "set_vsync_count: swapchain handle is not alive")) return;
    const std::uint32_t c = std::min(count, 4u);
    if ((c == 0) != (rec->desc.vsync_count == 0)) rec->stale = true;  // another present mode: the next acquire builds it
    rec->desc.vsync_count = c;
}

void VulkanDevice::destroy_swapchain(SwapchainHandle sc) {
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.retire(sc);
    if (!check(rec != nullptr, "destroy_swapchain: swapchain handle is not alive")) return;
    report_failed_presents(rec->failed_presents, "the swapchain was destroyed");
    release_swapchain(*rec, true);
    if (textures_.retire(rec->image) != nullptr) defer(Deferred{Deferred::Texture, rec->image});
    swapchains_.recycle(sc);
}

TextureHandle VulkanDevice::acquire_image(SwapchainHandle sc) {
    JAGE_PROFILE_ZONE("acquire_image", "rhi");
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.get(sc);
    if (!check(rec != nullptr, "acquire_image: swapchain handle is not alive")) return {};
    if (rec->lost) return {};
    // a frame that acquired and did not present (its graph failed): the image is still the frame's, and no second one is taken
    if (rec->acquired && !rec->stale && rec->swapchain != VK_NULL_HANDLE) return rec->image;
    if (rec->suboptimal && rec->swapchain != VK_NULL_HANDLE) {
        // a turn or a new size builds anew; a frame the compositor turns on purpose (pre_rotate off) stays
        VkSurfaceCapabilitiesKHR caps{};
        if (api_.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_, rec->surface, &caps) == VK_SUCCESS) {
            const SwapchainPlan p = plan_for(caps, rec->desc);
            rec->stale = rec->stale || vk_transform(p, caps) != rec->transform || p.width != rec->extent.width || p.height != rec->extent.height;
        }
        rec->suboptimal = false;
    }
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (rec->stale || rec->swapchain == VK_NULL_HANDLE) {
            if (build_swapchain(*rec) != Built::Yes) return {};
        }
        VkSemaphore sem = VK_NULL_HANDLE;
        VkResult made_semaphore = VK_SUCCESS;
        {
            std::lock_guard sl(submit_mutex_);
            const std::uint64_t done = completed_value(QueueType::Graphics);
            for (auto& [s, free_at] : acquire_semaphores_) if (free_at != ~0ull && free_at <= done) { sem = s; free_at = ~0ull; break; }
            if (sem == VK_NULL_HANDLE && (sem = binary_semaphore(made_semaphore)) != VK_NULL_HANDLE) acquire_semaphores_.emplace_back(sem, ~0ull);
        }
        if (sem == VK_NULL_HANDLE) { (void)fail("acquire_image: vkCreateSemaphore failed: " + vk_result_text(made_semaphore)); return {}; }
        std::uint32_t index = 0;
        const VkResult r = api_.vkAcquireNextImageKHR(device_, rec->swapchain, 1'000'000'000ull, sem, VK_NULL_HANDLE, &index);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            if (r == VK_SUBOPTIMAL_KHR) rec->suboptimal = true;  // drawn and shown once more, asked about at the next acquire
            {
                std::lock_guard sl(submit_mutex_);
                pending_acquires_.push_back(sem);
            }
            rec->pending = sem;
            rec->index = index;
            rec->acquired = true;
            images_acquired_.fetch_add(1, std::memory_order_relaxed);
            if (VkTextureRec* t = textures_.get(rec->image)) {
                t->image = rec->images[index];
                t->views.assign(1, {0, rec->views[index]});
                t->fresh = rec->shown[index] == 0;
            }
            return rec->image;
        }
        {
            std::lock_guard sl(submit_mutex_);
            for (auto& [s, free_at] : acquire_semaphores_) if (s == sem) free_at = 0;  // nothing signals it: free at once
        }
        if (r == VK_ERROR_OUT_OF_DATE_KHR) { rec->stale = true; continue; }
        if (r == VK_ERROR_SURFACE_LOST_KHR) { rec->lost = true; (void)fail("acquire_image: the window's surface is lost"); return {}; }
        if (r != VK_TIMEOUT && r != VK_NOT_READY) (void)fail("acquire_image: vkAcquireNextImageKHR failed: " + vk_result_text(r));
        return {};
    }
    return {};
}

VkResult VulkanDevice::submit_waits_locked(std::span<const VkSemaphore> waits, VkSemaphore signal) {
    const std::uint64_t value = submitted_[0] + 1;
    const VkSemaphore signals[2] = {timeline_[0], signal};
    const std::uint64_t signal_values[2] = {value, 0};
    const std::vector<std::uint64_t> wait_values(waits.size(), 0);
    const std::vector<VkPipelineStageFlags> stages(waits.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkTimelineSemaphoreSubmitInfo ts{};
    ts.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    ts.waitSemaphoreValueCount = static_cast<std::uint32_t>(wait_values.size());
    ts.pWaitSemaphoreValues = wait_values.data();
    ts.signalSemaphoreValueCount = signal != VK_NULL_HANDLE ? 2u : 1u;
    ts.pSignalSemaphoreValues = signal_values;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &ts;
    si.waitSemaphoreCount = static_cast<std::uint32_t>(waits.size());
    si.pWaitSemaphores = waits.data();
    si.pWaitDstStageMask = stages.data();
    si.signalSemaphoreCount = ts.signalSemaphoreValueCount;
    si.pSignalSemaphores = signals;
    const VkResult r = api_.vkQueueSubmit(vk_queue(QueueType::Graphics), 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) {
        gpu_failures_.fetch_add(1, std::memory_order_acq_rel);
        if (r == VK_ERROR_DEVICE_LOST) report_fault();
        return r;
    }
    submitted_[0] = value;
    for (const VkSemaphore w : waits)
        for (auto& [sem, free_at] : acquire_semaphores_) if (sem == w) free_at = value;
    return r;
}

void VulkanDevice::present(SwapchainHandle sc) {
    JAGE_PROFILE_ZONE("present", "rhi");
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.get(sc);
    if (!check(rec != nullptr, "present: swapchain handle is not alive")) return;
    if (!rec->acquired) return;
    rec->acquired = false;
    VkResult r = VK_SUCCESS;
    {
        // a batch without work after the frame's: it signals the image's semaphore once everything submitted before it is done
        std::lock_guard sl(submit_mutex_);
        VkSemaphore acquired = VK_NULL_HANDLE;  // an image presented without a frame's work: the batch waits for its acquire
        const auto it = std::find(pending_acquires_.begin(), pending_acquires_.end(), rec->pending);
        if (rec->pending != VK_NULL_HANDLE && it != pending_acquires_.end()) {
            acquired = rec->pending;
            pending_acquires_.erase(it);
        }
        rec->pending = VK_NULL_HANDLE;
        if (const VkResult vr = submit_waits_locked(acquired != VK_NULL_HANDLE ? std::span<const VkSemaphore>(&acquired, 1) : std::span<const VkSemaphore>{}, rec->rendered[rec->index]); vr != VK_SUCCESS) {
            (void)fail("present: vkQueueSubmit failed: " + vk_result_text(vr));
            return;
        }
        rec->shown[rec->index] = 1;
        if (VkTextureRec* t = textures_.get(rec->image)) t->fresh = false;
        VkPresentInfoKHR pi{};
        pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &rec->rendered[rec->index];
        pi.swapchainCount = 1;
        pi.pSwapchains = &rec->swapchain;
        pi.pImageIndices = &rec->index;
        VkPresentTimeGOOGLE when{};
        VkPresentTimesInfoGOOGLE times{};
        if (timing_ext_ && rec->present_at != 0) {
            when.desiredPresentTime = rec->present_at;
            times.sType = VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE;
            times.swapchainCount = 1;
            times.pTimes = &when;
            pi.pNext = &times;
        }
        rec->present_at = 0;
        r = api_.vkQueuePresentKHR(vk_queue(QueueType::Graphics), &pi);
    }
    if (r == VK_SUBOPTIMAL_KHR) rec->suboptimal = true;  // turned or resized: the next acquire asks the surface
    else if (r == VK_ERROR_OUT_OF_DATE_KHR) rec->stale = true;
    else if (r == VK_ERROR_SURFACE_LOST_KHR) rec->lost = true;
    else if (r == VK_ERROR_DEVICE_LOST) report_fault();
    else if (r != VK_SUCCESS) {
        if (rec->failed_presents++ == 0) (void)fail("present: vkQueuePresentKHR failed: " + vk_result_text(r));
        return;
    }
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) report_failed_presents(rec->failed_presents, "it presents again");
}

bool VulkanDevice::set_present_time(SwapchainHandle sc, std::int64_t ns) {
    std::lock_guard lock(swapchain_mutex_);
    VkSwapchainRec* rec = swapchains_.get(sc);
    if (!check(rec != nullptr, "set_present_time: swapchain handle is not alive")) return false;
    if (!timing_ext_ || ns <= 0) return false;
    rec->present_at = static_cast<std::uint64_t>(ns);
    return true;
}

// ---- command list ----

// ---- external frame images (manual 08, "External frame images") ----

void VulkanDevice::destroy_conversion(ExternalConversion& c) {
#if defined(__ANDROID__)
    if (c.convert != VK_NULL_HANDLE) api_.vkDestroyPipeline(device_, c.convert, nullptr);
    for (const ExternalConversion::Drawn& d : c.backgrounds) api_.vkDestroyPipeline(device_, d.pipeline, nullptr);
    if (c.pipeline_layout != VK_NULL_HANDLE) api_.vkDestroyPipelineLayout(device_, c.pipeline_layout, nullptr);
    if (c.pool != VK_NULL_HANDLE) api_.vkDestroyDescriptorPool(device_, c.pool, nullptr);
    if (c.layout != VK_NULL_HANDLE) api_.vkDestroyDescriptorSetLayout(device_, c.layout, nullptr);
    if (c.sampler != VK_NULL_HANDLE) api_.vkDestroySampler(device_, c.sampler, nullptr);
    if (c.conversion != VK_NULL_HANDLE) api_.vkDestroySamplerYcbcrConversion(device_, c.conversion, nullptr);
#endif
    c = ExternalConversion{};
}

#if defined(__ANDROID__)
// One conversion per external format: hardware buffers of one external format share the conversion, its sampler and pipeline (the spec's rule).
ExternalConversion* VulkanDevice::conversion_for(std::uint64_t external_format, const void* format_properties) {
    for (const std::unique_ptr<ExternalConversion>& c : conversions_) if (c->external_format == external_format) return c.get();
    const auto& fp = *static_cast<const VkAndroidHardwareBufferFormatPropertiesANDROID*>(format_properties);
    auto c = std::make_unique<ExternalConversion>();
    c->external_format = external_format;
    const bool linear = (fp.formatFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT) != 0;
    const VkFilter filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkExternalFormatANDROID ef{};
    ef.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    ef.externalFormat = external_format;
    VkSamplerYcbcrConversionCreateInfo yc{};
    yc.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;
    yc.pNext = &ef;
    yc.format = VK_FORMAT_UNDEFINED;  // an external format conversion (VUID-VkSamplerYcbcrConversionCreateInfo-format-01904)
    yc.ycbcrModel = fp.suggestedYcbcrModel;
    yc.ycbcrRange = fp.suggestedYcbcrRange;
    yc.components = fp.samplerYcbcrConversionComponents;
    yc.xChromaOffset = fp.suggestedXChromaOffset;
    yc.yChromaOffset = fp.suggestedYChromaOffset;
    yc.chromaFilter = filter;
    yc.forceExplicitReconstruction = VK_FALSE;
    const auto failed = [&](const std::string& what) { destroy_conversion(*c); (void)fail("import_external_image: " + what); return nullptr; };
    if (const VkResult vr = api_.vkCreateSamplerYcbcrConversion(device_, &yc, nullptr, &c->conversion); vr != VK_SUCCESS) return failed("vkCreateSamplerYcbcrConversion failed: " + vk_result_text(vr));
    VkSamplerYcbcrConversionInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    ci.conversion = c->conversion;
    VkSamplerCreateInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    si.pNext = &ci;
    si.magFilter = si.minFilter = filter;  // the conversion's chroma filter (VUID-VkSamplerCreateInfo-minFilter-01645)
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;  // VUID-VkSamplerCreateInfo-addressModeU-01646
    si.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    if (const VkResult vr = api_.vkCreateSampler(device_, &si, nullptr, &c->sampler); vr != VK_SUCCESS) return failed("vkCreateSampler failed for the conversion: " + vk_result_text(vr));
    // the conversion's sampler is immutable in the pass's own set layout (VUID-VkWriteDescriptorSet-descriptorType-02738); the heap never sees it
    const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, &c->sampler};
    VkDescriptorSetLayoutCreateInfo li{};
    li.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    li.bindingCount = 1;
    li.pBindings = &binding;
    if (const VkResult vr = api_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &c->layout); vr != VK_SUCCESS) return failed("vkCreateDescriptorSetLayout failed for the conversion: " + vk_result_text(vr));
    // a multi-planar image may take one descriptor per plane, three at most
    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kMaxExternalImports * 3};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pi.maxSets = kMaxExternalImports;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &size;
    if (const VkResult vr = api_.vkCreateDescriptorPool(device_, &pi, nullptr, &c->pool); vr != VK_SUCCESS) return failed("vkCreateDescriptorPool failed for the conversion: " + vk_result_text(vr));
    const VkPushConstantRange corners{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pl{};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &c->layout;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &corners;
    if (const VkResult vr = api_.vkCreatePipelineLayout(device_, &pl, nullptr, &c->pipeline_layout); vr != VK_SUCCESS) return failed("vkCreatePipelineLayout failed for the conversion: " + vk_result_text(vr));
    c->info.external_format = external_format;
    c->info.model = static_cast<std::uint32_t>(yc.ycbcrModel);
    c->info.range = static_cast<std::uint32_t>(yc.ycbcrRange);
    c->info.x_chroma = static_cast<std::uint32_t>(yc.xChromaOffset);
    c->info.y_chroma = static_cast<std::uint32_t>(yc.yChromaOffset);
    c->info.linear_chroma = linear;
    conversions_.push_back(std::move(c));
    return conversions_.back().get();
}

// The conversion's pipeline into RGBA8 sRGB, or its background draw for a render pass of the attachments `f`; null with an Error line.
VkPipeline VulkanDevice::external_pipeline(ExternalConversion& c, bool background, const PassFormats& f) {
    const std::uint64_t key = f.key();
    if (!background && c.convert != VK_NULL_HANDLE) return c.convert;
    if (background)
        for (const ExternalConversion::Drawn& d : c.backgrounds)
            if (d.key == key) return d.pipeline;
    const std::string_view entries[4] = {"vsConvert", "fsConvert", "fsBackground", "fsBackgroundEncoded"};
    // an 8-bit UNORM target holds sRGB-encoded bytes: the background writes the camera's values as they are
    const bool encoded = background && f.count > 0 && (f.colors[0] == VK_FORMAT_R8G8B8A8_UNORM || f.colors[0] == VK_FORMAT_B8G8R8A8_UNORM);
    const int fragment = background ? (encoded ? 3 : 2) : 1;
    for (const int i : {0, fragment}) {
        std::vector<std::uint32_t>& words = external_words_[i];
        if (!words.empty()) continue;
        const shaders::CompileResult r = shaders::compile(external_image_request(entries[i], shaders::Target::Spirv));
        if (!r.ok || r.code.size() % 4 != 0 || r.code.empty()) { (void)fail("external_image.slang " + std::string(entries[i]) + ": " + r.diagnostics); return VK_NULL_HANDLE; }
        words.resize(r.code.size() / 4);
        std::memcpy(words.data(), r.code.data(), r.code.size());
    }
    VkShaderModule modules[2] = {};
    for (int i = 0; i < 2; ++i) {
        const std::vector<std::uint32_t>& words = external_words_[i == 0 ? 0 : fragment];
        VkShaderModuleCreateInfo mi{};
        mi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        mi.codeSize = words.size() * 4;
        mi.pCode = words.data();
        if (const VkResult vr = api_.vkCreateShaderModule(device_, &mi, nullptr, &modules[i]); vr != VK_SUCCESS) {
            if (i == 1) api_.vkDestroyShaderModule(device_, modules[0], nullptr);
            (void)fail("external image: vkCreateShaderModule failed: " + vk_result_text(vr));
            return VK_NULL_HANDLE;
        }
    }
    VkPipelineShaderStageCreateInfo stages[2] = {stage_info(VK_SHADER_STAGE_VERTEX_BIT, modules[0]), stage_info(VK_SHADER_STAGE_FRAGMENT_BIT, modules[1])};
    VkPipelineVertexInputStateCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo ia{};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{};
    vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = background ? static_cast<VkSampleCountFlagBits>(f.samples) : VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    // the first colour target takes the image; the pass's other targets keep what their load gave them
    VkPipelineColorBlendAttachmentState blend[kMaxColorTargets] = {};
    blend[0].colorWriteMask = 0xFu;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = background ? f.count : 1;
    cb.pAttachments = blend;
    const VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{};
    dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dy.dynamicStateCount = 2;
    dy.pDynamicStates = dynamic;
    const VkFormat rgba = VK_FORMAT_R8G8B8A8_SRGB;
    VkPipelineRenderingCreateInfo rendering{};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = background ? f.count : 1;
    rendering.pColorAttachmentFormats = background ? f.colors : &rgba;
    if (background) {
        rendering.depthAttachmentFormat = f.depth;
        rendering.stencilAttachmentFormat = f.stencil ? f.depth : VK_FORMAT_UNDEFINED;
    }
    VkGraphicsPipelineCreateInfo gi{};
    gi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gi.pNext = &rendering;
    gi.stageCount = 2;
    gi.pStages = stages;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = c.pipeline_layout;
    VkPipeline pipeline = VK_NULL_HANDLE;
    const VkResult made = api_.vkCreateGraphicsPipelines(device_, own_cache_, 1, &gi, nullptr, &pipeline);
    for (VkShaderModule m : modules) api_.vkDestroyShaderModule(device_, m, nullptr);
    if (made != VK_SUCCESS) { (void)fail("external image: vkCreateGraphicsPipelines failed: " + vk_result_text(made)); return VK_NULL_HANDLE; }
    name_object(VK_OBJECT_TYPE_PIPELINE, handle_bits(pipeline), background ? "external-image-background" : "external-image-convert");
    if (background) c.backgrounds.push_back({key, pipeline});
    else c.convert = pipeline;
    return pipeline;
}
#else
ExternalConversion* VulkanDevice::conversion_for(std::uint64_t, const void*) { return nullptr; }
VkPipeline VulkanDevice::external_pipeline(ExternalConversion&, bool, const PassFormats&) { return VK_NULL_HANDLE; }
#endif

TextureHandle VulkanDevice::import_external_image(void* buffer, ExternalImageInfo& info) {
    info = {};
#if defined(__ANDROID__)
    if (!check(external_ext_, "import_external_image: the Vulkan device has no VK_ANDROID_external_memory_android_hardware_buffer with VK_EXT_queue_family_foreign")) return {};
    if (!check(buffer != nullptr, "import_external_image: no hardware buffer")) return {};
    const std::lock_guard lock(external_mutex_);
    const std::uint64_t now = frame_index();
    for (ExternalImport& e : external_imports_) {
        const VkTextureRec* t = e.buffer == buffer ? textures_.get(e.texture) : nullptr;
        if (t == nullptr) continue;
        e.used = now;
        info = t->conversion->info;
        info.width = t->desc.width;
        info.height = t->desc.height;
        info.format = t->external_format_code;
        return e.texture;
    }
    // held past their last use by more imports than the pools hold: the longest unused goes
    if (external_imports_.size() >= kMaxExternalImports) {
        const auto oldest = std::min_element(external_imports_.begin(), external_imports_.end(), [](const ExternalImport& a, const ExternalImport& b) { return a.used < b.used; });
        destroy(oldest->texture);
        ++external_released_;
        external_imports_.erase(oldest);
    }
    auto* ahb = static_cast<AHardwareBuffer*>(buffer);
    AHardwareBuffer_Desc ad{};
    ahb_describe_(ahb, &ad);
    VkAndroidHardwareBufferFormatPropertiesANDROID fp{};
    fp.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
    VkAndroidHardwareBufferPropertiesANDROID props{};
    props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    props.pNext = &fp;
    if (const VkResult vr = api_.vkGetAndroidHardwareBufferPropertiesANDROID(device_, ahb, &props); vr != VK_SUCCESS) { (void)fail("import_external_image: vkGetAndroidHardwareBufferPropertiesANDROID failed: " + vk_result_text(vr)); return {}; }
    if (!check(props.memoryTypeBits != 0 && fp.externalFormat != 0 && ad.width > 0 && ad.height > 0, "import_external_image: the buffer has no memory type, external format or size")) return {};
    ExternalConversion* conv = conversion_for(fp.externalFormat, &fp);
    if (conv == nullptr) return {};
    for (const PassFormats& f : external_warm_) (void)external_pipeline(*conv, true, f);
    VkTextureRec t;
    t.desc.width = ad.width;
    t.desc.height = ad.height;
    t.desc.format = Format::Unknown;
    t.desc.usage = TextureUsage::Sampled;
    t.name = "external-frame-image";
    t.desc.name = t.name;
    t.conversion = conv;
    t.external_format_code = ad.format;
    VkExternalFormatANDROID ef{};
    ef.sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    ef.externalFormat = fp.externalFormat;
    VkExternalMemoryImageCreateInfo em{};
    em.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    em.pNext = &ef;
    em.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    // an external-format image: format UNDEFINED, optimal tiling, sampled only, one mip and layer (VUID-VkImageCreateInfo-pNext-01974, 02397, 02398)
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.pNext = &em;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_UNDEFINED;
    ii.extent = VkExtent3D{ad.width, ad.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const auto failed = [&](const std::string& what) { destroy_texture(t); (void)fail("import_external_image: " + what); return TextureHandle{}; };
    if (const VkResult vr = api_.vkCreateImage(device_, &ii, nullptr, &t.image); vr != VK_SUCCESS) return failed("vkCreateImage failed: " + vk_result_text(vr));
    VkImportAndroidHardwareBufferInfoANDROID imp{};
    imp.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    imp.buffer = ahb;
    VkMemoryDedicatedAllocateInfo da{};
    da.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    da.pNext = &imp;
    da.image = t.image;
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.pNext = &da;
    ai.allocationSize = props.allocationSize;  // VUID-VkMemoryAllocateInfo-allocationSize-02383
    ai.memoryTypeIndex = static_cast<std::uint32_t>(std::countr_zero(props.memoryTypeBits));
    // a successful import takes its own reference on the buffer, released when the memory is freed
    if (const VkResult vr = api_.vkAllocateMemory(device_, &ai, nullptr, &t.external_memory); vr != VK_SUCCESS) return failed("vkAllocateMemory failed to import the hardware buffer: " + vk_result_text(vr));
    if (const VkResult vr = api_.vkBindImageMemory(device_, t.image, t.external_memory, 0); vr != VK_SUCCESS) return failed("vkBindImageMemory failed: " + vk_result_text(vr));
    VkSamplerYcbcrConversionInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_INFO;
    ci.conversion = conv->conversion;
    // the view carries the same conversion as the sampler (VUID-VkImageViewCreateInfo-image-02400), identity swizzle (01970)
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.pNext = &ci;
    vi.image = t.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_UNDEFINED;
    vi.subresourceRange = VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (const VkResult vr = api_.vkCreateImageView(device_, &vi, nullptr, &t.sampled); vr != VK_SUCCESS) return failed("vkCreateImageView failed: " + vk_result_text(vr));
    VkDescriptorSetAllocateInfo sa{};
    sa.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sa.descriptorPool = conv->pool;
    sa.descriptorSetCount = 1;
    sa.pSetLayouts = &conv->layout;
    if (const VkResult vr = api_.vkAllocateDescriptorSets(device_, &sa, &t.external_set); vr != VK_SUCCESS) return failed("vkAllocateDescriptorSets failed for the conversion: " + vk_result_text(vr));
    const VkDescriptorImageInfo image{conv->sampler, t.sampled, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{};
    w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w.dstSet = t.external_set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &image;
    api_.vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
    name_object(VK_OBJECT_TYPE_IMAGE, handle_bits(t.image), t.name);
    info = conv->info;
    info.width = ad.width;
    info.height = ad.height;
    info.format = ad.format;
    const TextureHandle h{textures_.allocate(std::move(t))};
    external_imports_.push_back(ExternalImport{buffer, h, now});
    ++external_imported_;
    return h;
#else
    (void)buffer;
    (void)check(false, "import_external_image: this Vulkan device imports no external frame images (Android only)");
    return {};
#endif
}

void VulkanDevice::release_external_images() {
    const std::lock_guard lock(external_mutex_);
    for (const ExternalImport& e : external_imports_) destroy(e.texture);
    external_released_ += external_imports_.size();
    external_imports_.clear();
}

// Live memory by name; a lazily allocated image counts what the driver committed (vkGetDeviceMemoryCommitment).
void VulkanDevice::each_memory_resource(MemoryVisitFn visit, void* ctx) const {
    textures_.each_held([&](const VkTextureRec& t, bool alive) {
        if (t.swapchain || t.conversion != nullptr || !t.memory.valid()) return;
        if (!t.memory.block->lazy) {
            visit(ctx, MemoryResourceEntry{t.name, t.bytes, 0, MemoryUse::Kind::Texture, !alive});
            return;
        }
        VkDeviceSize committed = 0;
        api_.vkGetDeviceMemoryCommitment(device_, t.memory.block->memory, &committed);
        visit(ctx, MemoryResourceEntry{t.name, static_cast<std::uint64_t>(committed), t.bytes, MemoryUse::Kind::Texture, !alive});
    });
    buffers_.each_held([&](const VkBufferRec& b, bool alive) {
        if (b.memory.valid()) visit(ctx, MemoryResourceEntry{b.name, b.desc.size, 0, MemoryUse::Kind::Buffer, !alive});
    });
}

MemoryTotals VulkanDevice::memory_totals() const noexcept {
    MemoryTotals totals = DeviceBase::memory_totals();
    if (lazy_textures_.load(std::memory_order_relaxed) == 0) return totals;
    textures_.each_held([&](const VkTextureRec& t, bool alive) {
        if (t.swapchain || t.conversion != nullptr || !t.memory.valid() || !t.memory.block->lazy) return;
        VkDeviceSize committed = 0;
        api_.vkGetDeviceMemoryCommitment(device_, t.memory.block->memory, &committed);
        if (alive) totals.texture_bytes += static_cast<std::uint64_t>(committed);
        else totals.deferred_bytes += static_cast<std::uint64_t>(committed);
    });
    return totals;
}

std::optional<std::uint64_t> VulkanDevice::free_upload_memory() const noexcept {
    const std::uint32_t type = pick_type(~0u, MemoryKind::Upload);
    if (type == ~0u) return {};
    const std::uint32_t heap = memory_props_.memoryTypes[type].heapIndex;
    if (budget_ext_) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
        budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
        VkPhysicalDeviceMemoryProperties2 now{};
        now.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        now.pNext = &budget;
        api_.vkGetPhysicalDeviceMemoryProperties2(physical_, &now);
        return budget.heapBudget[heap] - std::min(budget.heapBudget[heap], budget.heapUsage[heap]);
    }
    std::uint64_t used = 0;
    const std::lock_guard lock(memory_mutex_);
    for (const std::unique_ptr<MemoryBlock>& b : blocks_) if (memory_props_.memoryTypes[b->type].heapIndex == heap) used += b->size;
    return memory_props_.memoryHeaps[heap].size - std::min(memory_props_.memoryHeaps[heap].size, used);
}

std::uint64_t VulkanDevice::allocated_bytes() const noexcept {
    std::lock_guard lock(memory_mutex_);
    std::uint64_t total = 0;
    for (const std::unique_ptr<MemoryBlock>& b : blocks_) {
        if (b->lazy) {
            VkDeviceSize committed = 0;
            api_.vkGetDeviceMemoryCommitment(device_, b->memory, &committed);
            total += static_cast<std::uint64_t>(committed);
        } else {
            total += b->size;
        }
    }
    return total;
}

void VulkanDevice::prepare_external_image_draw(Format color, std::uint32_t samples) {
    PassFormats f;
    f.count = 1;
    f.colors[0] = vk_format(color);
    f.samples = std::max(1u, samples);
    const std::lock_guard lock(external_mutex_);
    for (const PassFormats& w : external_warm_) if (w.key() == f.key()) return;
    external_warm_.push_back(f);
    for (const std::unique_ptr<ExternalConversion>& c : conversions_) (void)external_pipeline(*c, true, f);
}

ExternalImageStats VulkanDevice::external_image_stats() const noexcept {
    const std::lock_guard lock(external_mutex_);
    ExternalImageStats st;
    st.held = static_cast<std::uint32_t>(external_imports_.size());
    st.imported = external_imported_;
    st.released = external_released_;
    st.converted = external_converted_.load(std::memory_order_relaxed);
    st.conversions = static_cast<std::uint32_t>(conversions_.size());
    return st;
}

#if defined(__ANDROID__)
namespace {
// The camera hands the image over: an acquire from the foreign queue family, which owns it between frames.
VkImageMemoryBarrier2 external_acquire(VkImage image, std::uint32_t family) noexcept {
    VkImageMemoryBarrier2 b = image_barrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    b.dstQueueFamilyIndex = family;
    return b;
}
// And back to the camera: a release to the foreign queue family, the layout kept.
VkImageMemoryBarrier2 external_release(VkImage image, std::uint32_t family) noexcept {
    VkImageMemoryBarrier2 b = image_barrier(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE);
    b.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    b.srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    b.srcQueueFamilyIndex = family;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT;
    return b;
}
}  // namespace
#endif

bool VulkanCommandList::acquire_external_image(TextureHandle image) {
#if defined(__ANDROID__)
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && queue_ == QueueType::Graphics, "acquire_external_image: not recording on the graphics queue or inside a pass")) return false;
    const VkTextureRec* src = device_.textures_.get(image);
    if (!device_.chk(src != nullptr && src->conversion != nullptr, "acquire_external_image: the image is no imported external frame image")) return false;
    const VkImageMemoryBarrier2 acquire = external_acquire(src->image, device_.family_);
    record_barrier(device_.api_, cb_, &acquire, nullptr, nullptr);
    blit_open_ = false;
    return true;
#else
    (void)image;
    return device_.chk(false, "acquire_external_image: this Vulkan device imports no external frame images (Android only)");
#endif
}

void VulkanCommandList::release_external_image(TextureHandle image) {
#if defined(__ANDROID__)
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "release_external_image: not recording or inside a pass")) return;
    const VkTextureRec* src = device_.textures_.get(image);
    if (!device_.chk(src != nullptr && src->conversion != nullptr, "release_external_image: the image is no imported external frame image")) return;
    const VkImageMemoryBarrier2 release = external_release(src->image, device_.family_);
    record_barrier(device_.api_, cb_, &release, nullptr, nullptr);
    blit_open_ = false;
#else
    (void)image;
#endif
}

bool VulkanCommandList::draw_external_image(TextureHandle image, std::span<const float, 8> uv) {
#if defined(__ANDROID__)
    if (!device_.chk(recording_ && in_render_ && pass_formats_.count > 0, "draw_external_image: no render pass with a colour target is open")) return false;
    const VkTextureRec* src = device_.textures_.get(image);
    if (!device_.chk(src != nullptr && src->conversion != nullptr && src->external_set != VK_NULL_HANDLE, "draw_external_image: the image is no imported external frame image")) return false;
    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        const std::lock_guard lock(device_.external_mutex_);
        pipeline = device_.external_pipeline(*src->conversion, true, pass_formats_);
    }
    if (pipeline == VK_NULL_HANDLE) return false;
    const Api& api = device_.api_;
    api.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    api.vkCmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, src->conversion->pipeline_layout, 0, 1, &src->external_set, 0, nullptr);
    api.vkCmdPushConstants(cb_, src->conversion->pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32, uv.data());
    api.vkCmdDraw(cb_, 3, 1, 0, 0);
    ++draws;
    pipeline_ = {};  // the next draw sets its pipeline, which binds the device's sets again
    device_.external_converted_.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    (void)image;
    (void)uv;
    return device_.chk(false, "draw_external_image: this Vulkan device draws no external frame images (Android only)");
#endif
}

bool VulkanCommandList::convert_external_image(TextureHandle image, TextureHandle target) {
#if defined(__ANDROID__)
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && queue_ == QueueType::Graphics, "convert_external_image: not recording on the graphics queue or inside a pass")) return false;
    const VkTextureRec* src = device_.textures_.get(image);
    VkTextureRec* dst = device_.textures_.get(target);
    if (!device_.chk(src != nullptr && src->conversion != nullptr && src->external_set != VK_NULL_HANDLE, "convert_external_image: the image is no imported external frame image")) return false;
    if (!device_.chk(dst != nullptr && dst->image != VK_NULL_HANDLE && dst->desc.format == Format::RGBA8Srgb && (dst->desc.usage & TextureUsage::RenderTarget) != 0 &&
                         dst->desc.width == src->desc.width && dst->desc.height == src->desc.height,
                     "convert_external_image: the target is no RGBA8Srgb render target of the image's size")) return false;
    const VkImageView view = device_.attachment_view(*dst, 0, 0);
    if (view == VK_NULL_HANDLE) return false;
    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        const std::lock_guard lock(device_.external_mutex_);
        pipeline = device_.external_pipeline(*src->conversion, false, PassFormats{});
    }
    if (pipeline == VK_NULL_HANDLE) return false;
    const Api& api = device_.api_;
    const VkImageMemoryBarrier2 acquire = external_acquire(src->image, device_.family_);
    VkMemoryBarrier2 order{};
    order.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    order.srcStageMask = order.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    order.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    order.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    record_barrier(api, cb_, &acquire, nullptr, &order);
    blit_open_ = false;
    ++render_encoders;
    VkRenderingAttachmentInfo a{};
    a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    a.imageView = view;
    a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;  // every texel is written
    a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    const std::uint32_t w = src->desc.width, h = src->desc.height;
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = VkRect2D{{0, 0}, {w, h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &a;
    api.vkCmdBeginRendering(cb_, &ri);
    const VkViewport vp{0, static_cast<float>(h), static_cast<float>(w), -static_cast<float>(h), 0, 1};
    const VkRect2D scissor{{0, 0}, {w, h}};
    api.vkCmdSetViewport(cb_, 0, 1, &vp);
    api.vkCmdSetScissor(cb_, 0, 1, &scissor);
    api.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    api.vkCmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, src->conversion->pipeline_layout, 0, 1, &src->external_set, 0, nullptr);
    api.vkCmdDraw(cb_, 3, 1, 0, 0);
    api.vkCmdEndRendering(cb_);
    ++draws;
    const VkImageMemoryBarrier2 release = external_release(src->image, device_.family_);
    record_barrier(api, cb_, &release, nullptr, nullptr);
    pipeline_ = {};
    device_.external_converted_.fetch_add(1, std::memory_order_relaxed);
    return true;
#else
    (void)image;
    (void)target;
    (void)device_.chk(false, "convert_external_image: this Vulkan device converts no external frame images (Android only)");
    return false;
#endif
}

bool VulkanCommandList::init() {
    VkCommandPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.queueFamilyIndex = device_.family_;
    if (const VkResult vr = device_.api_.vkCreateCommandPool(device_.device_, &pi, nullptr, &pool_); vr != VK_SUCCESS) { (void)device_.chk(false, "command list: vkCreateCommandPool failed: " + vk_result_text(vr)); return false; }
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = pool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (const VkResult vr = device_.api_.vkAllocateCommandBuffers(device_.device_, &ai, &cb_); vr != VK_SUCCESS) { (void)device_.chk(false, "command list: vkAllocateCommandBuffers failed: " + vk_result_text(vr)); return false; }
    device_.name_object(VK_OBJECT_TYPE_COMMAND_BUFFER, handle_bits(cb_), name_);
    name_dirty_ = false;
    return true;
}
void VulkanCommandList::retire_commands() {
    device_.retire_pools(queue_, last_fence_, pool_, std::move(set_pools_));
    if (transfer_pool_ != VK_NULL_HANDLE) device_.retire_pools(queue_, last_fence_, transfer_pool_, {});
    transfer_pool_ = VK_NULL_HANDLE;
    transfer_cb_ = VK_NULL_HANDLE;
}

void VulkanCommandList::record_transfer() {
    VulkanDevice::UploadBatch batch;
    batch.pool = std::exchange(transfer_pool_, VK_NULL_HANDLE);
    batch.cb = std::exchange(transfer_cb_, nullptr);
    if (batch.pool != VK_NULL_HANDLE) (void)device_.api_.vkResetCommandPool(device_.device_, batch.pool, 0);
    if (!device_.begin_work(batch, QueueType::Copy)) { transferable_ = false; return; }
    if (g_trace != nullptr) ++g_trace->lists;
    for (const auto& command : transfers_) command(batch.cb);
    transfers_.clear();
    if (!device_.end_work(batch)) { transferable_ = false; return; }
    transfer_pool_ = batch.pool;
    transfer_cb_ = batch.cb;
}

VulkanCommandList::~VulkanCommandList() {
    // still on the GPU: its pools go to the device, freed once the last submit completed; no wait
    if (last_fence_ != 0 && device_.completed_value(queue_) < last_fence_) {
        retire_commands();
        return;
    }
    if (transfer_pool_ != VK_NULL_HANDLE) device_.api_.vkDestroyCommandPool(device_.device_, transfer_pool_, nullptr);
    if (pool_ != VK_NULL_HANDLE) device_.api_.vkDestroyCommandPool(device_.device_, pool_, nullptr);
    for (VkDescriptorPool p : set_pools_) device_.api_.vkDestroyDescriptorPool(device_.device_, p, nullptr);
}
void VulkanCommandList::apply_name() {
    name_dirty_ = false;
    if (!device_.debug_utils_ || device_.api_.vkSetDebugUtilsObjectNameEXT == nullptr || cb_ == VK_NULL_HANDLE) return;
    VkDebugUtilsObjectNameInfoEXT ni{};
    ni.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
    ni.objectType = VK_OBJECT_TYPE_COMMAND_BUFFER;
    ni.objectHandle = handle_bits(cb_);
    ni.pObjectName = name_.empty() ? nullptr : name_.c_str();
    (void)device_.api_.vkSetDebugUtilsObjectNameEXT(device_.device_, &ni);
}
void VulkanCommandList::set_name(std::string_view name) {
    if (name_ == name) return;
    name_.assign(name.data(), name.size());
    name_dirty_ = true;
    if (recording_ && cb_ != VK_NULL_HANDLE) apply_name();
}
void VulkanCommandList::transfer_image(const VkTextureRec& t, VkImageSubresourceLayers layers, VkOffset3D offset, VkExtent3D extent, VkDeviceSize bytes) {
    touch(t);
    if (!transferable_) return;
    std::uint32_t w, h, depth;
    mip_extent(t.desc, layers.mipLevel, w, h, depth);
    const bool whole = offset.x == 0 && offset.y == 0 && offset.z == 0 && extent.width == w && extent.height == h && extent.depth == depth;
    if (t.swapchain || t.conversion != nullptr || format_is_depth(t.desc.format) || bytes % 4 != 0 || (device_.caps_.copy_whole_mips && !whole)) {
        transferable_ = false;
        return;
    }
    Crossing range;
    range.image = t.image;
    range.range = {layers.aspectMask, layers.mipLevel, 1, layers.baseArrayLayer, 1};
    crossings_.push_back(range);
}

void VulkanCommandList::begin() {
    device_transfer_ = device_.transfer_;
    transferable_ = device_transfer_ && queue_ == QueueType::Copy;
    images_.clear();
    crossings_.clear();
    transfers_.clear();
    if (last_fence_ != 0 && device_.completed_value(queue_) < last_fence_) {
        // the last submit still runs: its pools are retired by completion and the list records into fresh ones, no wait
        retire_commands();
        set_pools_.clear();
        pool_ = VK_NULL_HANDLE;
        cb_ = VK_NULL_HANDLE;
        last_fence_ = 0;
        if (!init()) return;
    } else {
        (void)device_.api_.vkResetCommandPool(device_.device_, pool_, 0);
        for (VkDescriptorPool p : set_pools_) (void)device_.api_.vkResetDescriptorPool(device_.device_, p, 0);
        if (name_dirty_ && cb_ != VK_NULL_HANDLE) apply_name();
    }
    set_pool_ = 0;
    pipeline_ = {};
    param_buffers_.reset();
    counted_ = false;
    bound_.clear();
    bound_textures_.clear();
    layouts_.clear();
    first_uses_.clear();
    resolves_.clear();
    parameters_dirty_ = false;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (const VkResult vr = device_.api_.vkBeginCommandBuffer(cb_, &bi); vr != VK_SUCCESS) { (void)device_.chk(false, "begin: vkBeginCommandBuffer failed: " + vk_result_text(vr)); return; }
    recording_ = true;
    in_render_ = in_compute_ = blit_open_ = false;
    render_encoders = compute_encoders = blit_encoders = 0;
    draws = dispatches = 0;
    markers_ = 0;
}
void VulkanCommandList::end() {
    if (!device_.chk(recording_, "end: list is not recording")) return;
    (void)device_.chk(!in_render_ && !in_compute_, "end: a pass is still open");
    (void)device_.chk(markers_ == 0, "end: unbalanced markers");
    if (in_render_) { device_.api_.vkCmdEndRendering(cb_); in_render_ = false; }
    in_compute_ = false;
    // copy written timestamps into each pool's readback buffer on the GPU so resolve_timestamps never calls vkGetQueryPoolResults on the CPU
    if (!resolves_.empty()) {
        std::vector<VkBuffer> readbacks;
        for (const ResolvedQuery& q : resolves_) {
            const VkQueryPoolRec* p = device_.pools_.get(q.pool);
            if (p == nullptr || p->readback_buffer == VK_NULL_HANDLE) continue;
            if (std::find(readbacks.begin(), readbacks.end(), p->readback_buffer) == readbacks.end())
                readbacks.push_back(p->readback_buffer);
        }
        if (!readbacks.empty()) {
            std::vector<VkBufferMemoryBarrier2> pre;
            pre.reserve(readbacks.size());
            for (const VkBuffer buf : readbacks) {
                VkBufferMemoryBarrier2 mb{};
                mb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
                mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mb.buffer = buf;
                mb.size = VK_WHOLE_SIZE;
                pre.push_back(mb);
            }
            VkDependencyInfo pre_di{};
            pre_di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            pre_di.bufferMemoryBarrierCount = static_cast<std::uint32_t>(pre.size());
            pre_di.pBufferMemoryBarriers = pre.data();
            device_.api_.vkCmdPipelineBarrier2(cb_, &pre_di);

            // merge contiguous indices per pool into one vkCmdCopyQueryPoolResults call
            std::vector<ResolvedQuery> sorted = resolves_;
            std::sort(sorted.begin(), sorted.end(), [](const ResolvedQuery& a, const ResolvedQuery& b) {
                if (a.pool.index != b.pool.index) return a.pool.index < b.pool.index;
                if (a.pool.generation != b.pool.generation) return a.pool.generation < b.pool.generation;
                return a.index < b.index;
            });
            for (std::size_t i = 0; i < sorted.size();) {
                const QueryPoolHandle pool = sorted[i].pool;
                const std::uint32_t first = sorted[i].index;
                std::uint32_t run = 1;
                while (i + run < sorted.size() && sorted[i + run].pool == pool && sorted[i + run].index == first + run) ++run;
                i += run;
                const VkQueryPoolRec* p = device_.pools_.get(pool);
                if (p == nullptr || p->readback_buffer == VK_NULL_HANDLE || first >= p->count) continue;
                const std::uint32_t count = std::min(run, p->count - first);
                device_.api_.vkCmdCopyQueryPoolResults(
                    cb_, p->pool, first, count, p->readback_buffer,
                    static_cast<VkDeviceSize>(first) * 2 * sizeof(std::uint64_t),
                    2 * sizeof(std::uint64_t),
                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT | VK_QUERY_RESULT_WAIT_BIT);
            }

            std::vector<VkBufferMemoryBarrier2> post;
            post.reserve(readbacks.size());
            for (const VkBuffer buf : readbacks) {
                VkBufferMemoryBarrier2 mb{};
                mb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
                mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
                mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                mb.buffer = buf;
                mb.size = VK_WHOLE_SIZE;
                post.push_back(mb);
            }
            VkDependencyInfo post_di{};
            post_di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            post_di.bufferMemoryBarrierCount = static_cast<std::uint32_t>(post.size());
            post_di.pBufferMemoryBarriers = post.data();
            device_.api_.vkCmdPipelineBarrier2(cb_, &post_di);
        }
    }
    while (markers_ > 0) pop_marker();
    if (transferable_) record_transfer();
    if (const VkResult vr = device_.api_.vkEndCommandBuffer(cb_); vr != VK_SUCCESS) (void)device_.chk(false, "end: vkEndCommandBuffer failed: " + vk_result_text(vr));
    recording_ = false;
}
void VulkanCommandList::push_marker(std::string_view name) {
    ++markers_;
    if (device_.api_.vkCmdBeginDebugUtilsLabelEXT == nullptr) return;
    const std::string text(name);
    VkDebugUtilsLabelEXT label{};
    label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = text.c_str();
    device_.api_.vkCmdBeginDebugUtilsLabelEXT(cb_, &label);
    if (transferable_) transfers_.emplace_back([this, text](VkCommandBuffer cb) {
        VkDebugUtilsLabelEXT marker{};
        marker.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
        marker.pLabelName = text.c_str();
        device_.api_.vkCmdBeginDebugUtilsLabelEXT(cb, &marker);
    });
}
void VulkanCommandList::pop_marker() {
    if (!device_.chk(markers_ > 0, "pop_marker without push")) return;
    --markers_;
    if (device_.api_.vkCmdEndDebugUtilsLabelEXT != nullptr) {
        device_.api_.vkCmdEndDebugUtilsLabelEXT(cb_);
        if (transferable_) transfers_.emplace_back([this](VkCommandBuffer cb) { device_.api_.vkCmdEndDebugUtilsLabelEXT(cb); });
    }
}
void VulkanCommandList::barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) {
    if (!device_.chk(recording_ && !in_render_, "barrier: not recording or inside a render pass")) return;
    std::vector<VkImageMemoryBarrier2>& images = image_barriers_;
    std::vector<VkBufferMemoryBarrier2>& bufs = buffer_barriers_;
    images.clear();
    bufs.clear();
    for (const TextureBarrier& tb : textures) {
        const VkTextureRec* t = device_.textures_.get(tb.texture);
        if (!device_.chk(t != nullptr && t->image != VK_NULL_HANDLE, "barrier: texture is not alive")) continue;
        if (!device_.chk((tb.before != ResourceState::Present && tb.after != ResourceState::Present) || t->swapchain, "barrier: Present names a texture that is no swapchain image")) continue;
        touch(*t);
        if (tb.before == tb.after && tb.before != ResourceState::ShaderWrite) continue;
        if (tb.after == ResourceState::Undefined) continue;  // its contents may go: no layout to move into
        StateUse a = state_use(tb.before, false);
        const StateUse b = state_use(tb.after, false);
        if (t->fresh && tb.before == ResourceState::Present) {
            a.layout = VK_IMAGE_LAYOUT_UNDEFINED;  // no submitted list moved it yet: no layout
            first_uses_.emplace_back(tb.texture, t->image);
            device_.first_use_transitions_.fetch_add(1, std::memory_order_relaxed);
        }
        TextureRange r;
        if (!resolve_range(t->desc, tb.range, r)) { (void)device_.chk(false, "barrier: the range leaves the texture " + t->name); continue; }
        VkImageMemoryBarrier2 ib = image_barrier(t->image, aspect_of(t->desc.format), a.layout, b.layout, b.stages, b.access);
        ib.srcStageMask = a.stages;
        ib.srcAccessMask = a.access;
        if (!whole_range(t->desc, r)) ib.subresourceRange = VkImageSubresourceRange{ib.subresourceRange.aspectMask, r.mip, r.mips, r.layer, r.layers};
        images.push_back(ib);
        if (whole_range(t->desc, r)) std::erase_if(layouts_, [&](const KnownLayout& e) { return e.texture == tb.texture; });
        layouts_.push_back(KnownLayout{tb.texture, r, b.layout});
    }
    for (const BufferBarrier& bb : buffers) {
        const VkBufferRec* buf = device_.buffers_.get(bb.buffer);
        if (!device_.chk(buf != nullptr, "barrier: buffer is not alive")) continue;
        if (bb.before == bb.after && bb.before != ResourceState::ShaderWrite) continue;
        const StateUse a = state_use(bb.before, true), b = state_use(bb.after, true);
        VkBufferMemoryBarrier2 mb{};
        mb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
        mb.srcStageMask = a.stages;
        mb.srcAccessMask = a.access;
        mb.dstStageMask = b.stages;
        mb.dstAccessMask = b.access;
        mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        mb.buffer = buf->buffer;
        mb.size = VK_WHOLE_SIZE;
        bufs.push_back(mb);
    }
    if (images.empty() && bufs.empty()) return;
    if (transferable_) {
        const auto legal = [](ResourceState s) { return s == ResourceState::Common || s == ResourceState::CopyDest || s == ResourceState::CopySource; };
        for (const auto& b : buffers) if (!legal(b.before) || !legal(b.after)) transferable_ = false;
        if (!images.empty()) transferable_ = false;
        if (transferable_) transfers_.emplace_back([this, bufs](VkCommandBuffer cb) {
            VkDependencyInfo barriers{};
            barriers.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
            barriers.bufferMemoryBarrierCount = static_cast<std::uint32_t>(bufs.size());
            barriers.pBufferMemoryBarriers = bufs.data();
            device_.api_.vkCmdPipelineBarrier2(cb, &barriers);
        });
    }
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.bufferMemoryBarrierCount = static_cast<std::uint32_t>(bufs.size());
    di.pBufferMemoryBarriers = bufs.data();
    di.imageMemoryBarrierCount = static_cast<std::uint32_t>(images.size());
    di.pImageMemoryBarriers = images.data();
    device_.api_.vkCmdPipelineBarrier2(cb_, &di);
}
void VulkanCommandList::timestamp(QueryPoolHandle pool, std::uint32_t index, VkPipelineStageFlags2 stage) {
    const VkQueryPoolRec* p = device_.pools_.get(pool);
    if (p == nullptr || index >= p->count || device_.timestamp_bits_ == 0) return;
    device_.api_.vkCmdResetQueryPool(cb_, p->pool, index, 1);
    device_.api_.vkCmdWriteTimestamp2(cb_, stage, p->pool, index);
    for (const ResolvedQuery& q : resolves_)
        if (q.pool == pool && q.index == index) return;
    resolves_.push_back(ResolvedQuery{pool, index});
}
void VulkanCommandList::begin_render_pass(const RenderPassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_render_pass: not recording or a pass is open")) return;
    if (!device_.chk(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
    if (!device_.chk(queue_ == QueueType::Graphics, "begin_render_pass on a non-graphics queue")) return;
    if (!device_.chk(desc.color_count > 0 || desc.depth.texture.valid(), "begin_render_pass: no attachments")) return;
    VkRenderingAttachmentInfo colors[kMaxColorTargets] = {};
    VkRenderingAttachmentInfo depth{}, stencil{};
    std::uint32_t width = ~0u, height = ~0u;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        const ColorAttachment& c = desc.colors[i];
        VkTextureRec* t = device_.textures_.get(c.texture);
        if (!device_.chk(t != nullptr && t->image != VK_NULL_HANDLE, "begin_render_pass: color attachment is not alive")) return;
        const std::uint32_t layers = t->desc.type == TextureType::Texture3D ? std::max(1u, t->desc.depth >> c.mip) : t->desc.type == TextureType::TextureCube ? t->desc.layers * 6 : t->desc.layers;
        if (!device_.chk(c.mip < t->desc.mips && c.layer < layers, "begin_render_pass: color attachment mip or layer beyond the texture")) return;
        if (!device_.chk(transient_attachment_valid(t->desc.usage, c.load, c.store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
        const VkImageView view = device_.attachment_view(*t, c.mip, c.layer);
        if (view == VK_NULL_HANDLE) return;
        VkRenderingAttachmentInfo& a = colors[i];
        a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        a.imageView = view;
        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a.loadOp = c.load == LoadOp::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : c.load == LoadOp::Load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.storeOp = c.store == StoreOp::Store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        for (int k = 0; k < 4; ++k) {
            if (integer_format(t->desc.format)) a.clearValue.color.uint32[k] = static_cast<std::uint32_t>(std::max(0.0f, c.clear[k]));
            else a.clearValue.color.float32[k] = half_float(t->desc.format) ? nearest_half(c.clear[k]) : c.clear[k];
        }
        if (c.resolve.valid()) {
            VkTextureRec* r = device_.textures_.get(c.resolve);
            if (!device_.chk(r != nullptr && r->image != VK_NULL_HANDLE && t->desc.samples > 1 && r->desc.samples == 1, "begin_render_pass: the resolve target is not alive or the attachment is not multisampled")) return;
            a.resolveImageView = device_.attachment_view(*r, 0, 0);
            if (a.resolveImageView == VK_NULL_HANDLE) return;
            a.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            a.resolveMode = integer_format(t->desc.format) ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
        }
        width = std::min(width, std::max(1u, t->desc.width >> c.mip));
        height = std::min(height, std::max(1u, t->desc.height >> c.mip));
    }
    bool with_stencil = false;
    if (desc.depth.texture.valid()) {
        VkTextureRec* t = device_.textures_.get(desc.depth.texture);
        if (!device_.chk(t != nullptr && t->image != VK_NULL_HANDLE && format_is_depth(t->desc.format), "begin_render_pass: depth attachment is not alive or not a depth format")) return;
        if (!device_.chk(transient_attachment_valid(t->desc.usage, desc.depth.load, desc.depth.store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
        const VkImageView view = device_.attachment_view(*t, 0, 0);
        if (view == VK_NULL_HANDLE) return;
        depth.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        depth.imageView = view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        depth.loadOp = desc.depth.load == LoadOp::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : desc.depth.load == LoadOp::Load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.storeOp = desc.depth.store == StoreOp::Store ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
        depth.clearValue.depthStencil = VkClearDepthStencilValue{desc.depth.clear_depth, desc.depth.clear_stencil};
        with_stencil = has_stencil(t->desc.format);
        if (with_stencil) stencil = depth;
        if (desc.depth.resolve.valid()) {
            VkTextureRec* r = device_.textures_.get(desc.depth.resolve);
            const bool minimum = desc.depth.resolve_mode == DepthResolve::Minimum;
            if (!device_.chk((minimum ? device_.caps_.depth_resolve_min : device_.caps_.depth_resolve_farthest) && !with_stencil && r != nullptr && r->image != VK_NULL_HANDLE && t->desc.samples > 1 && r->desc.samples == 1 && r->desc.format == t->desc.format, "begin_render_pass: the depth resolve needs the capability, a multisampled depth attachment without stencil and a live single-sample target of its format")) return;
            depth.resolveImageView = device_.attachment_view(*r, 0, 0);
            if (depth.resolveImageView == VK_NULL_HANDLE) return;
            depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            depth.resolveMode = minimum ? VK_RESOLVE_MODE_MIN_BIT : VK_RESOLVE_MODE_MAX_BIT;
        }
        width = std::min(width, t->desc.width);
        height = std::min(height, t->desc.height);
    }
    blit_open_ = false;
    ++render_encoders;
    // the attachments' loads and stores wait for every earlier pass's stores: two passes on one target never overlap (manual 08)
    VkMemoryBarrier2 order{};
    order.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    if (desc.color_count > 0) {
        order.srcStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        order.srcAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        order.dstStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        order.dstAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    depth_resolve_ = desc.depth.resolve.valid();
    if (depth_resolve_) {
        // a depth resolve writes in the colour output stage
        order.dstStageMask |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        order.dstAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    if (desc.depth.texture.valid()) {
        order.srcStageMask |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        order.srcAccessMask |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        order.dstStageMask |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        order.dstAccessMask |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    record_barrier(device_.api_, cb_, nullptr, nullptr, &order);
    device_.pass_dependencies_.fetch_add(1, std::memory_order_relaxed);
    if (desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp) timestamp(desc.timestamps, desc.timestamp_begin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = VkRect2D{{0, 0}, {width, height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = desc.color_count;
    ri.pColorAttachments = desc.color_count > 0 ? colors : nullptr;
    ri.pDepthAttachment = desc.depth.texture.valid() ? &depth : nullptr;
    ri.pStencilAttachment = with_stencil ? &stencil : nullptr;
    device_.api_.vkCmdBeginRendering(cb_, &ri);
    device_.api_.vkCmdSetStencilReference(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
    in_render_ = true;
    pipeline_ = {};
    param_buffers_.reset();
    pass_formats_ = {};
    pass_formats_.count = desc.color_count;
    for (std::uint32_t i = 0; i < desc.color_count; ++i)
        if (const VkTextureRec* t = device_.textures_.get(desc.colors[i].texture)) { pass_formats_.colors[i] = vk_format(t->desc.format); pass_formats_.samples = std::max(1u, t->desc.samples); }
    if (const VkTextureRec* t = desc.depth.texture.valid() ? device_.textures_.get(desc.depth.texture) : nullptr) {
        pass_formats_.depth = vk_format(t->desc.format);
        pass_formats_.stencil = with_stencil;
        pass_formats_.samples = std::max(1u, t->desc.samples);
    }
    end_timestamp_pool_ = desc.timestamps;
    end_timestamp_ = desc.timestamp_end;
}
void VulkanCommandList::end_render_pass() {
    if (!device_.chk(in_render_, "end_render_pass without begin")) return;
    device_.api_.vkCmdEndRendering(cb_);
    in_render_ = false;
    if (depth_resolve_) {
        // the target's next barrier starts at the depth tests: the resolve's write reaches them
        VkMemoryBarrier2 order{};
        order.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
        order.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        order.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        order.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        order.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        record_barrier(device_.api_, cb_, nullptr, nullptr, &order);
        depth_resolve_ = false;
    }
    pipeline_ = {};
    param_buffers_.reset();
    if (end_timestamp_pool_.valid() && end_timestamp_ != kNoTimestamp) timestamp(end_timestamp_pool_, end_timestamp_, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}
void VulkanCommandList::set_pipeline(PipelineHandle h) {
    const VkPipelineRec* p = device_.pipelines_.get(h);
    if (!device_.chk(recording_ && p != nullptr, "set_pipeline: not recording or the pipeline is not alive")) return;
    if (!device_.chk(p->compute ? in_compute_ : in_render_, p->compute ? "set_pipeline: a compute pipeline outside a compute pass" : "set_pipeline: a graphics pipeline outside a render pass")) return;
    const VkPipelineBindPoint point = p->compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (p->pipeline != VK_NULL_HANDLE) device_.api_.vkCmdBindPipeline(cb_, point, p->pipeline);
    // set 0 differs per pipeline, so sets 1 and 2 are bound again under its layout
    const VkDescriptorSet sets[2] = {device_.tables_set_, device_.fixed_tables_ ? device_.fixed_set(fixed_seen_[p->compute ? 1 : 0]) : device_.heap_set_};
    if (sets[1] == VK_NULL_HANDLE) { pipeline_ = {}; return; }
    device_.api_.vkCmdBindDescriptorSets(cb_, point, p->layout, 1, 2, sets, 0, nullptr);
    pipeline_ = h;
    param_buffers_.reset();
    parameters_dirty_ = !p->slots.empty();
}
// The viewport is flipped (a negative height, core since Vulkan 1.1) so clip space points up as on D3D12 and Metal.
void VulkanCommandList::set_viewport(const Viewport& v) {
    if (!device_.chk(in_render_, "set_viewport outside a render pass")) return;
    if (!device_.chk(v.width > 0.0f, "set_viewport: a viewport without a width (VUID-VkViewport-width-01770)")) return;
    const VkViewport vp{v.x, v.y + v.height, v.width, -v.height, v.min_depth, v.max_depth};
    device_.api_.vkCmdSetViewport(cb_, 0, 1, &vp);
}
void VulkanCommandList::set_scissor(const Rect& r) {
    if (!device_.chk(in_render_, "set_scissor outside a render pass")) return;
    const VkRect2D rect{{std::max(0, r.x), std::max(0, r.y)}, {r.width, r.height}};
    device_.api_.vkCmdSetScissor(cb_, 0, 1, &rect);
}
void VulkanCommandList::set_stencil_reference(std::uint8_t ref) {
    if (!device_.chk(in_render_, "set_stencil_reference outside a render pass")) return;
    device_.api_.vkCmdSetStencilReference(cb_, VK_STENCIL_FACE_FRONT_AND_BACK, ref);
}
void VulkanCommandList::set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    const VkBufferRec* b = device_.buffers_.get(buffer);
    if (!device_.chk(recording_ && b != nullptr && offset < b->desc.size, "set_vertex_buffer: buffer is not alive or the offset lies beyond it")) return;
    device_.api_.vkCmdBindVertexBuffers(cb_, slot, 1, &b->buffer, &offset);
}
void VulkanCommandList::set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) {
    const VkBufferRec* b = device_.buffers_.get(buffer);
    if (!device_.chk(recording_ && b != nullptr && offset < b->desc.size, "set_index_buffer: buffer is not alive or the offset lies beyond it")) return;
    device_.api_.vkCmdBindIndexBuffer(cb_, b->buffer, offset, type == IndexType::UInt16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
}
void VulkanCommandList::push_constants(std::span<const std::uint8_t> data) {
    const VkPipelineRec* p = device_.pipelines_.get(pipeline_);
    if (!device_.chk(p != nullptr, "push_constants: no pipeline is set")) return;
    if (!device_.chk(!data.empty() && data.size() <= kMaxPushConstantBytes && data.size() % 4 == 0, "push_constants: the block is empty, over 128 bytes or not whole words")) return;
    if (data.size() < p->push_bytes) { (void)device_.chk(false, short_push_message(data.size(), p->push_bytes)); return; }
    device_.api_.vkCmdPushConstants(cb_, p->layout, p->stages, 0, static_cast<std::uint32_t>(data.size()), data.data());
}
void VulkanCommandList::set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    if (slot == kNoParameterSlot) return;
    const VkPipelineRec* p = device_.pipelines_.get(pipeline_);
    if (!device_.chk(p != nullptr, "set_parameter_buffer: no pipeline is set")) return;
    const ParameterSlot* ps = nullptr;
    for (const ParameterSlot& s : p->slots) if (s.binding == slot && s.kind == kind) ps = &s;
    if (ps == nullptr && std::find(p->unused.begin(), p->unused.end(), std::pair<BindingKind, std::uint32_t>{kind, slot}) != p->unused.end()) {
        const VkBufferRec* b = device_.buffers_.get(buffer);
        if (!device_.chk(b != nullptr && offset < b->desc.size, "set_parameter_buffer: buffer is not alive or the offset lies beyond it")) return;
        param_buffers_.set(kind, slot);
        return;
    }
    if (ps == nullptr) { (void)device_.chk(false, "set_parameter_buffer: the pipeline has no buffer of this kind at binding " + std::to_string(slot) + " of set 0"); return; }
    const VkBufferRec* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr && offset < b->desc.size, "set_parameter_buffer: buffer is not alive or the offset lies beyond it")) return;
    const std::uint64_t align = kind == BindingKind::ConstantBuffer ? device_.limits_.minUniformBufferOffsetAlignment : device_.limits_.minStorageBufferOffsetAlignment;
    if (offset % std::max<std::uint64_t>(1, align) != 0) { (void)device_.chk(false, "set_parameter_buffer: the offset is not a multiple of " + std::to_string(align) + " bytes"); return; }
    param_buffers_.set(kind, slot);
    for (BoundBuffer& bb : bound_)
        if (bb.kind == kind && bb.slot == slot) { bb.buffer = buffer; bb.offset = offset; parameters_dirty_ = true; return; }
    bound_.push_back(BoundBuffer{kind, slot, buffer, offset});
    parameters_dirty_ = true;
}
void VulkanCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    const VkPipelineRec* p = device_.pipelines_.get(pipeline_);
    if (!device_.chk(p != nullptr, "set_parameter_texture: no pipeline is set")) return;
    const ParameterSlot* ps = nullptr;
    for (const ParameterSlot& s : p->slots) if (s.binding == slot && s.kind == kind) ps = &s;
    if (ps == nullptr && std::find(p->unused.begin(), p->unused.end(), std::pair<BindingKind, std::uint32_t>{kind, slot}) != p->unused.end()) return;
    if (ps == nullptr) { (void)device_.chk(false, "set_parameter_texture: the pipeline has no texture of this kind at binding " + std::to_string(slot) + " of set 0"); return; }
    VkTextureRec* t = device_.textures_.get(texture);
    if (!device_.chk(t != nullptr && t->image != VK_NULL_HANDLE, "set_parameter_texture: texture is not alive")) return;
    TextureRange r;
    if (!resolve_range(t->desc, range, r)) { (void)device_.chk(false, "set_parameter_texture: the range leaves the texture " + t->name); return; }
    if (!param_buffers_.texture(kind, slot, device_.check_texture_kind(p->name, p->declared_textures, kind, slot, t->desc, r))) return;
    if (device_.validation()) {
        if (const std::string error = parameter_texture_error(t->desc, kind, r); !error.empty()) { (void)device_.chk(false, error); return; }
    }
    const VkImageView view = device_.parameter_view(*t, kind, r);
    if (view == VK_NULL_HANDLE) return;
    // the layouts of ShaderRead and DepthRead, and of ShaderWrite
    const VkImageLayout layout = kind == BindingKind::Texture ? VK_IMAGE_LAYOUT_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    for (BoundTexture& bt : bound_textures_)
        if (bt.kind == kind && bt.slot == slot) { bt.view = view; bt.layout = layout; parameters_dirty_ = true; return; }
    bound_textures_.push_back(BoundTexture{kind, slot, view, layout});
    parameters_dirty_ = true;
}
// The storage path reads the whole tables, so a window only has to exist.
void VulkanCommandList::set_bindless_window(std::uint32_t textures, std::uint32_t buffers) {
    if (!device_.chk(recording_, "set_bindless_window: list is not recording")) return;
    (void)device_.chk(textures < std::max(1u, device_.textures_idx_.windows()) && buffers < std::max(1u, device_.buffers_idx_.windows()), "set_bindless_window: window beyond the bindless table");
}
VkDescriptorSet VulkanCommandList::parameter_set(VkDescriptorSetLayout layout, std::string& why) {
    VkDescriptorSetAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &layout;
    for (; set_pool_ < set_pools_.size(); ++set_pool_) {
        ai.descriptorPool = set_pools_[set_pool_];
        VkDescriptorSet set = VK_NULL_HANDLE;
        if (device_.api_.vkAllocateDescriptorSets(device_.device_, &ai, &set) == VK_SUCCESS) return set;
    }
    // a pool holds 256 sets of up to twelve buffers and eight textures; a full one is followed by a new one
    const VkDescriptorPoolSize sizes[4] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 256 * kMaxParameterBuffers}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256 * kMaxParameterBuffers},
                                           {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256 * kMaxParameterTextures}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256 * kMaxParameterTextures}};
    VkDescriptorPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pi.maxSets = 256;
    pi.poolSizeCount = 4;
    pi.pPoolSizes = sizes;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (const VkResult vr = device_.api_.vkCreateDescriptorPool(device_.device_, &pi, nullptr, &pool); vr != VK_SUCCESS) {
        why = "vkCreateDescriptorPool failed: " + vk_result_text(vr);
        return VK_NULL_HANDLE;
    }
    set_pools_.push_back(pool);
    ai.descriptorPool = pool;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (const VkResult vr = device_.api_.vkAllocateDescriptorSets(device_.device_, &ai, &set); vr != VK_SUCCESS) {
        why = "vkAllocateDescriptorSets failed: " + vk_result_text(vr);
        return VK_NULL_HANDLE;
    }
    return set;
}
// Set 0 with the buffers the list set for the pipeline's bindings; a binding without one is an error and the draw is skipped.
bool VulkanCommandList::bind_parameters(const VkPipelineRec& p, std::string_view what) {
    if (!parameters_dirty_) return true;
    std::vector<VkDescriptorBufferInfo>& infos = set_buffers_;
    std::vector<VkDescriptorImageInfo>& images = set_images_;
    std::vector<VkWriteDescriptorSet>& writes = set_writes_;
    infos.resize(p.slots.size());
    images.resize(p.slots.size());
    writes.resize(p.slots.size());
    for (std::size_t i = 0; i < p.slots.size(); ++i) {
        const ParameterSlot& s = p.slots[i];
        if (s.kind == BindingKind::Texture || s.kind == BindingKind::StorageTexture) {
            const BoundTexture* bt = nullptr;
            for (const BoundTexture& x : bound_textures_) if (x.kind == s.kind && x.slot == s.binding) bt = &x;
            if (bt == nullptr) return device_.chk(false, std::string(what) + ": no texture for " + s.name + " (binding " + std::to_string(s.binding) + " of set 0 of pipeline " + p.name + ")");
            images[i] = VkDescriptorImageInfo{VK_NULL_HANDLE, bt->view, bt->layout};
            writes[i] = VkWriteDescriptorSet{};
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstBinding = s.binding;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = s.type;
            writes[i].pImageInfo = &images[i];
            continue;
        }
        const BoundBuffer* found = nullptr;
        for (const BoundBuffer& bb : bound_) if (bb.kind == s.kind && bb.slot == s.binding) found = &bb;
        const VkBufferRec* b = found != nullptr ? device_.buffers_.get(found->buffer) : nullptr;
        if (b == nullptr) return device_.chk(false, std::string(what) + ": no buffer for " + s.name + " (binding " + std::to_string(s.binding) + " of set 0 of pipeline " + p.name + ")");
        const std::uint64_t rest = b->desc.size - found->offset;
        const std::uint64_t range = s.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? std::min<std::uint64_t>(rest, device_.limits_.maxUniformBufferRange) : std::min<std::uint64_t>(rest, device_.limits_.maxStorageBufferRange);
        infos[i] = VkDescriptorBufferInfo{b->buffer, found->offset, range};
        writes[i] = VkWriteDescriptorSet{};
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstBinding = s.binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = s.type;
        writes[i].pBufferInfo = &infos[i];
    }
    std::string why;
    const VkDescriptorSet set = parameter_set(p.set0, why);
    if (set == VK_NULL_HANDLE) return device_.chk(false, std::string(what) + ": no descriptor set for the parameter buffers: " + why);
    for (VkWriteDescriptorSet& w : writes) w.dstSet = set;
    device_.api_.vkUpdateDescriptorSets(device_.device_, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    device_.api_.vkCmdBindDescriptorSets(cb_, p.compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, p.layout, 0, 1, &set, 0, nullptr);
    parameters_dirty_ = false;
    return true;
}
const VkPipelineRec* VulkanCommandList::draw_state(std::string_view what, bool compute) {
    const VkPipelineRec* p = device_.pipelines_.get(pipeline_);
    if (!(compute ? in_compute_ : in_render_)) { (void)device_.chk(false, std::string(what) + (compute ? " outside a compute pass" : " outside a render pass")); return nullptr; }
    if (p == nullptr || p->compute != compute) { (void)device_.chk(false, std::string(what) + (compute ? ": no compute pipeline is set" : ": no graphics pipeline is set")); return nullptr; }
    if (param_buffers_.refused()) return nullptr;
    if (p->pipeline == VK_NULL_HANDLE) return nullptr;  // a proven pipeline draws nothing
    if (device_.validation()) {
        if (const std::string err = param_buffers_.unset_error(what, p->name, p->declared_buffers); !err.empty()) { (void)device_.chk(false, err); return nullptr; }
    }
    // a texture made since the pipeline was set is in a newer set of the fixed tables
    if (device_.fixed_tables_ && device_.fixed_content_.load(std::memory_order_acquire) != fixed_seen_[compute ? 1 : 0]) {
        const VkDescriptorSet set = device_.fixed_set(fixed_seen_[compute ? 1 : 0]);
        if (set == VK_NULL_HANDLE) return nullptr;
        device_.api_.vkCmdBindDescriptorSets(cb_, compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, shaders::kVulkanHeapSet, 1, &set, 0, nullptr);
    }
    return bind_parameters(*p, what) ? p : nullptr;
}
void VulkanCommandList::draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (draw_state("draw", false) == nullptr) return;
    device_.api_.vkCmdDraw(cb_, vertices, instances, first_vertex, first_instance);
    ++draws;
}
void VulkanCommandList::draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (draw_state("draw_indexed", false) == nullptr) return;
    device_.api_.vkCmdDrawIndexed(cb_, indices, instances, first_index, vertex_offset, first_instance);
    ++draws;
}
// One indirect draw per record: a Mali-G57 has no multi-draw indirect (maxDrawIndirectCount 1).
void VulkanCommandList::draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const VkBufferRec* b = device_.buffers_.get(args);
    if (!device_.chk(b != nullptr && (count <= 1 || stride >= 16) && offset % 4 == 0, "draw_indirect: argument buffer is not alive or the stride or offset is invalid")) return;
    if (draw_state("draw_indirect", false) == nullptr) return;
    const VkBufferRec* one = counted_ && device_.count_state_leaks_ ? device_.buffers_.get(device_.one_count_) : nullptr;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (one != nullptr) device_.api_.vkCmdDrawIndirectCount(cb_, b->buffer, offset + static_cast<std::uint64_t>(i) * stride, one->buffer, 0, 1, 16);
        else device_.api_.vkCmdDrawIndirect(cb_, b->buffer, offset + static_cast<std::uint64_t>(i) * stride, 1, 16);
    }
    draws += count;
}
void VulkanCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const VkBufferRec* b = device_.buffers_.get(args);
    if (!device_.chk(b != nullptr && (count <= 1 || stride >= 20) && offset % 4 == 0, "draw_indexed_indirect: argument buffer is not alive or the stride or offset is invalid")) return;
    if (draw_state("draw_indexed_indirect", false) == nullptr) return;
    const VkBufferRec* one = counted_ && device_.count_state_leaks_ ? device_.buffers_.get(device_.one_count_) : nullptr;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (one != nullptr) device_.api_.vkCmdDrawIndexedIndirectCount(cb_, b->buffer, offset + static_cast<std::uint64_t>(i) * stride, one->buffer, 0, 1, 20);
        else device_.api_.vkCmdDrawIndexedIndirect(cb_, b->buffer, offset + static_cast<std::uint64_t>(i) * stride, 1, 20);
    }
    draws += count;
}
// The records' draws past their base word, each instance at gl_InstanceIndex: the vertex stages add the base instance (manual 07).
void VulkanCommandList::draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) {
    const VkBufferRec* b = device_.buffers_.get(records);
    const VkBufferRec* r = device_.buffers_.get(ranges);
    if (!device_.chk(device_.caps_.draw_count && b != nullptr && r != nullptr && range_offset % 4 == 0, "draw_indexed_indirect_count: no draw counts, or records or ranges not alive")) return;
    if (max_draws == 0 || draw_state("draw_indexed_indirect_count", false) == nullptr) return;
    device_.api_.vkCmdDrawIndexedIndirectCount(cb_, b->buffer, static_cast<std::uint64_t>(first) * sizeof(DrawCountRecord) + 4, r->buffer, range_offset + 4, max_draws, sizeof(DrawCountRecord));
    counted_ = true;
    ++draws;
}
void VulkanCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_compute_pass: not recording or a pass is open")) return;
    if (!device_.chk(queue_ != QueueType::Copy, "begin_compute_pass on the copy queue")) return;
    blit_open_ = false;
    ++compute_encoders;
    if (desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp) timestamp(desc.timestamps, desc.timestamp_begin, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    in_compute_ = true;
    pipeline_ = {};
    param_buffers_.reset();
    end_timestamp_pool_ = desc.timestamps;
    end_timestamp_ = desc.timestamp_end;
}
void VulkanCommandList::end_compute_pass() {
    if (!device_.chk(in_compute_, "end_compute_pass without begin")) return;
    if (end_timestamp_pool_.valid() && end_timestamp_ != kNoTimestamp) timestamp(end_timestamp_pool_, end_timestamp_, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
    in_compute_ = false;
    pipeline_ = {};
    param_buffers_.reset();
}
void VulkanCommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (draw_state("dispatch", true) == nullptr) return;
    device_.api_.vkCmdDispatch(cb_, x, y, z);
    ++dispatches;
}
void VulkanCommandList::dispatch_indirect(BufferHandle args, std::uint64_t offset) {
    const VkBufferRec* b = device_.buffers_.get(args);
    if (!device_.chk(b != nullptr && offset % 4 == 0 && offset + 12 <= b->desc.size, "dispatch_indirect: argument buffer is not alive or the offset is invalid")) return;
    if (draw_state("dispatch_indirect", true) == nullptr) return;
    device_.api_.vkCmdDispatchIndirect(cb_, b->buffer, offset);
    ++dispatches;
}

// A readback buffer the host maps after the wait: the copy's writes are made visible to host reads.
void VulkanCommandList::host_read_barrier(const VkBufferRec& b) {
    if (b.desc.memory != MemoryKind::Readback) return;
    VkBufferMemoryBarrier2 mb{};
    mb.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    mb.srcQueueFamilyIndex = mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.buffer = b.buffer;
    mb.size = VK_WHOLE_SIZE;
    record_barrier(device_.api_, cb_, nullptr, &mb, nullptr);
    if (transferable_) transfers_.emplace_back([this, mb](VkCommandBuffer cb) { record_barrier(device_.api_, cb, nullptr, &mb, nullptr); });
}
void VulkanCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    const VkBufferRec* s = device_.buffers_.get(src);
    const VkBufferRec* d = device_.buffers_.get(dst);
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && s != nullptr && d != nullptr, "copy_buffer: inside a pass or a buffer is not alive")) return;
    if (!device_.chk(size > 0 && so + size <= s->desc.size && doff + size <= d->desc.size, "copy_buffer: the range lies outside a buffer")) return;
    copy_run();
    const VkBufferCopy region{so, doff, size};
    device_.api_.vkCmdCopyBuffer(cb_, s->buffer, d->buffer, 1, &region);
    if (transferable_) transfers_.emplace_back([this, s, d, region](VkCommandBuffer cb) {
        device_.api_.vkCmdCopyBuffer(cb, s->buffer, d->buffer, 1, &region);
    });
    host_read_barrier(*d);
}
bool VulkanCommandList::buffer_rows(const VkTextureRec& t, std::uint32_t pitch, std::uint64_t offset, std::uint32_t& texels, std::string_view what) {
    const FormatInfo& fi = format_info(t.desc.format);
    const std::uint32_t block = fi.block_w;
    const std::uint32_t bytes = format_is_depth(t.desc.format) ? (t.desc.format == Format::D16Unorm ? 2u : 4u) : fi.bytes;
    if (!device_.chk(pitch % kTextureCopyPitchAlignment == 0, std::string(what) + ": the row pitch is not a multiple of 256 bytes")) return false;
    if (!device_.chk(offset % bytes == 0 && (!format_is_depth(t.desc.format) || offset % 4 == 0), std::string(what) + ": the buffer offset is not a multiple of the texel size")) return false;
    texels = pitch / bytes * block;
    return true;
}
VkBufferImageCopy VulkanCommandList::image_copy(const VkTextureRec& t, const TextureRegion& r, std::uint64_t offset, std::uint32_t row_texels) const {
    std::uint32_t w, h, depth;
    mip_extent(t.desc, r.mip, w, h, depth);
    VkBufferImageCopy c{};
    c.bufferOffset = offset;
    c.bufferRowLength = row_texels;
    c.imageSubresource = VkImageSubresourceLayers{copy_aspect(t.desc.format), r.mip, t.desc.type == TextureType::Texture3D ? 0u : r.layer, 1};
    c.imageOffset = VkOffset3D{static_cast<std::int32_t>(r.x), static_cast<std::int32_t>(r.y), static_cast<std::int32_t>(r.z)};
    c.imageExtent = VkExtent3D{r.width == 0 ? w : r.width, r.height == 0 ? h : r.height, r.depth == 0 ? 1u : r.depth};
    return c;
}
// The layout of this list's last barrier on the texture; else Common (general) on the copy queue, as D3D12's takes it, or a copy state.
VkImageLayout VulkanCommandList::copy_layout(TextureHandle t, std::uint32_t mip, std::uint32_t layer, bool destination) const noexcept {
    for (auto e = layouts_.rbegin(); e != layouts_.rend(); ++e)
        if (e->texture == t && mip >= e->range.mip && mip < e->range.mip + e->range.mips && layer >= e->range.layer && layer < e->range.layer + e->range.layers) return e->layout;
    if (queue_ == QueueType::Copy) return VK_IMAGE_LAYOUT_GENERAL;
    return destination ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
}
void VulkanCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& r) {
    const VkBufferRec* s = device_.buffers_.get(src);
    const VkTextureRec* t = device_.textures_.get(dst);
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && s != nullptr && t != nullptr, "copy_buffer_to_texture: inside a pass or a resource is not alive")) return;
    std::uint32_t texels = 0;
    if (!buffer_rows(*t, pitch, so, texels, "copy_buffer_to_texture")) return;
    copy_run();
    const VkBufferImageCopy c = image_copy(*t, r, so, texels);
    transfer_image(*t, c.imageSubresource, c.imageOffset, c.imageExtent, so);
    if (transferable_) transfers_.emplace_back([this, s, t, c](VkCommandBuffer cb) {
        device_.api_.vkCmdCopyBufferToImage(cb, s->buffer, t->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    });
    device_.api_.vkCmdCopyBufferToImage(cb_, s->buffer, t->image, copy_layout(dst, r.mip, t->desc.type == TextureType::Texture3D ? 0u : r.layer, true), 1, &c);
}
void VulkanCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& r, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    const VkTextureRec* t = device_.textures_.get(src);
    const VkBufferRec* d = device_.buffers_.get(dst);
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && t != nullptr && d != nullptr, "copy_texture_to_buffer: inside a pass or a resource is not alive")) return;
    std::uint32_t texels = 0;
    if (!buffer_rows(*t, pitch, doff, texels, "copy_texture_to_buffer")) return;
    copy_run();
    const VkBufferImageCopy c = image_copy(*t, r, doff, texels);
    transfer_image(*t, c.imageSubresource, c.imageOffset, c.imageExtent, doff);
    if (transferable_) transfers_.emplace_back([this, t, d, c](VkCommandBuffer cb) {
        device_.api_.vkCmdCopyImageToBuffer(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, d->buffer, 1, &c);
    });
    device_.api_.vkCmdCopyImageToBuffer(cb_, t->image, copy_layout(src, r.mip, t->desc.type == TextureType::Texture3D ? 0u : r.layer, false), d->buffer, 1, &c);
    host_read_barrier(*d);
}
void VulkanCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    const VkTextureRec* s = device_.textures_.get(src);
    const VkTextureRec* d = device_.textures_.get(dst);
    if (!device_.chk(recording_ && !in_render_ && !in_compute_ && s != nullptr && d != nullptr, "copy_texture: inside a pass or a resource is not alive")) return;
    copy_run();
    std::uint32_t w, h, depth;
    mip_extent(s->desc, sr.mip, w, h, depth);
    VkImageCopy c{};
    c.srcSubresource = VkImageSubresourceLayers{copy_aspect(s->desc.format), sr.mip, s->desc.type == TextureType::Texture3D ? 0u : sr.layer, 1};
    c.srcOffset = VkOffset3D{static_cast<std::int32_t>(sr.x), static_cast<std::int32_t>(sr.y), static_cast<std::int32_t>(sr.z)};
    c.dstSubresource = VkImageSubresourceLayers{copy_aspect(d->desc.format), dr.mip, d->desc.type == TextureType::Texture3D ? 0u : dr.layer, 1};
    c.dstOffset = VkOffset3D{static_cast<std::int32_t>(dr.x), static_cast<std::int32_t>(dr.y), static_cast<std::int32_t>(dr.z)};
    c.extent = VkExtent3D{sr.width == 0 ? w : sr.width, sr.height == 0 ? h : sr.height, sr.depth == 0 ? 1u : sr.depth};
    transfer_image(*s, c.srcSubresource, c.srcOffset, c.extent, 0);
    transfer_image(*d, c.dstSubresource, c.dstOffset, c.extent, 0);
    if (transferable_) transfers_.emplace_back([this, s, d, c](VkCommandBuffer cb) {
        device_.api_.vkCmdCopyImage(cb, s->image, VK_IMAGE_LAYOUT_GENERAL, d->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    });
    device_.api_.vkCmdCopyImage(cb_, s->image, copy_layout(src, sr.mip, c.srcSubresource.baseArrayLayer, false), d->image, copy_layout(dst, dr.mip, c.dstSubresource.baseArrayLayer, true), 1, &c);
}
void VulkanCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    transferable_ = false;
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "write_timestamp inside a pass; use the pass descriptors")) return;
    blit_open_ = false;
    ++blit_encoders;
    timestamp(pool, index, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT);
}

}  // namespace

bool vulkan_device_present() {
    static const bool present = [] {
        const PFN_vkGetInstanceProcAddr gipa = loader_entry();
        if (gipa == nullptr) return false;
        const auto version_of = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
        const auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        std::uint32_t version = 0;
        if (version_of == nullptr || create == nullptr || version_of(&version) != VK_SUCCESS || version < kApiVersion) return false;
        VkApplicationInfo app{};
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        app.apiVersion = kApiVersion;
        VkInstanceCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ci.pApplicationInfo = &app;
        VkInstance instance = VK_NULL_HANDLE;
        if (create(&ci, nullptr, &instance) != VK_SUCCESS) return false;
        keep_instance_libraries();
        const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
        const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
        const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
        const auto queues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        bool found = false;
        if (enumerate != nullptr && properties != nullptr && queues != nullptr) {
            std::uint32_t n = 0;
            (void)enumerate(instance, &n, nullptr);
            std::vector<VkPhysicalDevice> all(n);
            (void)enumerate(instance, &n, all.data());
            for (VkPhysicalDevice pd : all) {
                VkPhysicalDeviceProperties props{};
                properties(pd, &props);
                std::uint32_t qn = 0;
                queues(pd, &qn, nullptr);
                std::vector<VkQueueFamilyProperties> families(qn);
                queues(pd, &qn, families.data());
                for (const VkQueueFamilyProperties& f : families)
                    found = found || (props.apiVersion >= kApiVersion && (f.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT));
            }
        }
        if (destroy != nullptr) destroy(instance, nullptr);
        return found;
    }();
    return present;
}

bool vulkan_device_facts(DeviceFacts& out, bool allow_software, FactsProbe level) {
    if (level == FactsProbe::None) return false;
    const bool minimal = level == FactsProbe::Minimal;
    const PFN_vkGetInstanceProcAddr gipa = loader_entry();
    if (gipa == nullptr) return false;
    const auto version_of = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(gipa(VK_NULL_HANDLE, "vkEnumerateInstanceVersion"));
    const auto create = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
    std::uint32_t version = 0;
    if (version_of == nullptr || create == nullptr || version_of(&version) != VK_SUCCESS || version < make_version(1, 1)) return false;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = minimal ? make_version(1, 1) : std::min(version, kApiVersion);
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    VkInstance instance = VK_NULL_HANDLE;
    if (create(&ci, nullptr, &instance) != VK_SUCCESS) return false;
    keep_instance_libraries();
    const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"));
    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(gipa(instance, "vkEnumeratePhysicalDevices"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(gipa(instance, "vkGetPhysicalDeviceProperties"));
    const auto features2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(instance, "vkGetPhysicalDeviceFeatures2"));
    const auto queues = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    bool found = false;
    if (enumerate != nullptr && properties != nullptr && features2 != nullptr && queues != nullptr) {
        std::uint32_t n = 0;
        (void)enumerate(instance, &n, nullptr);
        std::vector<VkPhysicalDevice> all(n);
        (void)enumerate(instance, &n, all.data());
        int best_rank = -1;
        for (VkPhysicalDevice pd : all) {
            VkPhysicalDeviceProperties props{};
            properties(pd, &props);
            if (props.apiVersion < make_version(1, 1) || (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !allow_software)) continue;
            std::uint32_t qn = 0;
            queues(pd, &qn, nullptr);
            std::vector<VkQueueFamilyProperties> families(qn);
            queues(pd, &qn, families.data());
            const bool queue = std::any_of(families.begin(), families.end(), [](const VkQueueFamilyProperties& f) {
                return (f.queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT);
            });
            const int rank = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                           : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2 : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 0 : 1;
            if (!queue || rank <= best_rank) continue;
            best_rank = rank;
            found = true;
            // the 1.2 and 1.3 feature structs exist only on a device of that version; a 1.1 device answers the draw-parameters struct
            const std::uint32_t effective = std::min(props.apiVersion, app.apiVersion);
            VkPhysicalDeviceVulkan13Features f13{};
            f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
            VkPhysicalDeviceVulkan12Features f12{};
            f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
            f12.pNext = effective >= make_version(1, 3) ? &f13 : nullptr;
            VkPhysicalDeviceShaderDrawParametersFeatures fdp{};
            fdp.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
            fdp.pNext = !minimal && effective >= make_version(1, 2) ? &f12 : nullptr;
            VkPhysicalDeviceFeatures2 f2{};
            f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
            f2.pNext = &fdp;
            features2(pd, &f2);
            DeviceFacts f;
            f.vulkan = true;
            f.vendor_id = props.vendorID;
            f.device_name = props.deviceName;
            f.vulkan_api = props.apiVersion;
            f.driver_version = props.driverVersion;
            f.dynamic_rendering = f13.dynamicRendering == VK_TRUE;
            f.synchronization2 = f13.synchronization2 == VK_TRUE;
            f.maintenance4 = f13.maintenance4 == VK_TRUE;
            f.timeline_semaphore = f12.timelineSemaphore == VK_TRUE;
            f.host_query_reset = f12.hostQueryReset == VK_TRUE;
            f.runtime_descriptor_array = f12.runtimeDescriptorArray == VK_TRUE;
            f.partially_bound = f12.descriptorBindingPartiallyBound == VK_TRUE;
            f.sampled_image_update_after_bind = f12.descriptorBindingSampledImageUpdateAfterBind == VK_TRUE;
            f.storage_buffer_update_after_bind = f12.descriptorBindingStorageBufferUpdateAfterBind == VK_TRUE;
            f.update_unused_while_pending = f12.descriptorBindingUpdateUnusedWhilePending == VK_TRUE;
            f.sampled_image_array_dynamic_indexing = f2.features.shaderSampledImageArrayDynamicIndexing == VK_TRUE;
            f.storage_buffer_array_dynamic_indexing = f2.features.shaderStorageBufferArrayDynamicIndexing == VK_TRUE;
            f.shader_draw_parameters = fdp.shaderDrawParameters == VK_TRUE;
            f.sampled_images = props.limits.maxPerStageDescriptorSampledImages;
            f.samplers = props.limits.maxPerStageDescriptorSamplers;
            f.storage_buffers = props.limits.maxPerStageDescriptorStorageBuffers;
            f.storage_images = props.limits.maxPerStageDescriptorStorageImages;
            f.bound_sets = props.limits.maxBoundDescriptorSets;
            f.stage_resources = props.limits.maxPerStageResources;
            f.probes_skipped = minimal;
            fill_android_identity(f);
            out = std::move(f);
        }
    }
    if (destroy != nullptr) destroy(instance, nullptr);
    return found;
}

VulkanFacts vulkan_start_facts() {
    VulkanFacts out;
    out.loader = loader_entry() != nullptr;
    DeviceFacts f;
    if (!out.loader || !vulkan_device_facts(f, true, FactsProbe::Minimal)) return out;
    out.device = true;
    out.card = f.device_name;
    out.api = (f.vulkan_api >> 22) << 8 | ((f.vulkan_api >> 12) & 0x3FFu);
    return out;
}

std::string vulkan_absence_text() {
    const VulkanFacts f = vulkan_start_facts();
    if (!f.loader) return "the Vulkan loader (libvulkan.so.1) is not installed";
    if (!f.device) return "no installed Vulkan driver finds a graphics card";
    if (f.api < 0x0103) return f.card + " has a driver with Vulkan " + std::to_string(f.api >> 8) + "." + std::to_string(f.api & 0xFFu) + ", the game needs 1.3";
    return "the driver of " + f.card + " refused the device, the log names the reason";
}

namespace vulkan_faults {
void hold_next_graphics_submit() noexcept { g_hold_next.store(true, std::memory_order_release); }
void fail_next_copy() noexcept { g_fail_copy.store(true); }
void trace_transfers(TransferTrace* trace) noexcept { g_trace = trace; }
void fail_copy_counter() noexcept { g_fail_counter.store(true); }
void lose_at_copy_counter() noexcept { g_lose_counter.store(true); }
void lose_device_at_next_submit() noexcept { g_lose_device.store(true, std::memory_order_release); }
void refuse_next_graphics_pipeline() noexcept { g_refuse_pipeline.store(true, std::memory_order_release); }
void release_held_queue() noexcept {
    std::lock_guard held(g_hold_mutex);
    g_hold_next.store(false, std::memory_order_release);
    if (g_held.signal != nullptr && g_held.semaphore != VK_NULL_HANDLE) {
        VkSemaphoreSignalInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        si.semaphore = g_held.semaphore;
        si.value = 1;
        (void)g_held.signal(g_held.device, &si);
    }
    g_held = HeldQueue{};
}
}  // namespace vulkan_faults

std::unique_ptr<Device> create_vulkan_device(const DeviceDesc& desc) {
    auto d = std::make_unique<VulkanDevice>(desc);
    if (!d->init()) return nullptr;
    return d;
}

std::uint64_t vulkan_validation_messages_in_process() noexcept { return g_validation_messages.load(std::memory_order_relaxed); }
ValidationCount validation_count_in_process() noexcept {
    ValidationCount c{g_validation_devices.load(std::memory_order_relaxed), g_validation_messages.load(std::memory_order_relaxed), 0};
#if defined(JAGE_RHI_GLES)
    const ValidationCount gl = gles_validation_count();
    c.devices += gl.devices;
    c.messages += gl.messages;
#endif
    return c;
}

bool vulkan_device_report(const Device& device, VulkanDeviceReport& out) {
    if (device.capabilities().backend != Backend::Vulkan) return false;
    static_cast<const VulkanDevice&>(device).report(out);
    return true;
}

}  // namespace jage::rhi
