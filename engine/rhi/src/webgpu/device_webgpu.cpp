// The WebGPU device (manual 08, "WebGPU device"): webgpu.h through emdawnwebgpu, WGSL from Slang, the texture slots of the GL classes.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <emscripten/threading.h>
#include <webgpu/webgpu.h>

#include "../common/device_base.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/rhi/webgpu.hpp"

namespace jage::rhi {
namespace {

using gles::kGlobalHandles;
using gles::kSlotMapEntries;
using gles::kWindowSlots;
using gles::slot_map_entry;
using gles::slot_map_index;

constexpr std::uint32_t kUniformAlign = 256;
constexpr std::uint32_t kSlotTypeCount = 4;
// the WGSL slot units' bindings in group 1: texture at base + 2k, its sampler at base + 2k + 1 (rhi/bindless.slang)
constexpr std::uint32_t kUnitBase[kSlotTypeCount] = {16, 48, 80, 112};
constexpr std::uint32_t kTableGroup = 1, kSlotMapBinding = 0;

WGPUStringView sv(std::string_view s) noexcept { return WGPUStringView{s.data(), s.size()}; }
std::string text(WGPUStringView s) { return s.data == nullptr ? std::string() : std::string(s.data, s.length == WGPU_STRLEN ? std::strlen(s.data) : s.length); }
std::uint64_t align_up(std::uint64_t v, std::uint64_t a) noexcept { return (v + a - 1) / a * a; }

// ---- the start: adapter and device, asked once per module ----
struct StartState {
    std::mutex mutex;
    std::atomic<webgpu::Start> state{webgpu::Start::NotAsked};
    std::string failure;
    WGPUInstance instance = nullptr;
    WGPUAdapter adapter = nullptr;
    WGPUDevice device = nullptr;
    std::vector<WGPUFeatureName> features;
    std::atomic<std::uint64_t> uncaptured{0};
    std::atomic<bool> pass_trace{false};
    std::string first_errors, lost;
};
StartState& start_state() {
    static StartState s;
    return s;
}
void fail_start(std::string why) {
    StartState& s = start_state();
    { std::lock_guard lock(s.mutex); s.failure = std::move(why); }
    s.state.store(webgpu::Start::Failed, std::memory_order_release);
    core::emit(core::Severity::Error, "rhi", "WebGPU: " + s.failure);
}
void on_uncaptured(WGPUDevice const*, WGPUErrorType type, WGPUStringView message, void*, void*) {
    StartState& s = start_state();
    const std::uint64_t n = s.uncaptured.fetch_add(1, std::memory_order_relaxed);
    const std::string m = text(message);
    if (n < 8) core::emit(core::Severity::Error, "rhi", "WebGPU validation (" + std::to_string(static_cast<int>(type)) + "): " + m);
    std::lock_guard lock(s.mutex);
    if (type == WGPUErrorType_OutOfMemory && s.lost.empty()) s.lost = "WebGPU: out of device memory: " + m;
    if (s.first_errors.size() < 4096) s.first_errors += m + "\n";
}
void on_lost(WGPUDevice const*, WGPUDeviceLostReason reason, WGPUStringView message, void*, void*) {
    if (reason == WGPUDeviceLostReason_Destroyed || reason == WGPUDeviceLostReason_CallbackCancelled) return;
    StartState& s = start_state();
    const std::string why = "WebGPU: the device was lost: " + text(message);
    { std::lock_guard lock(s.mutex); s.lost = why; }
    core::emit(core::Severity::Error, "rhi", why);
}
void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message, void*, void*) {
    if (status != WGPURequestDeviceStatus_Success || device == nullptr) { fail_start("the browser gave no device: " + text(message)); return; }
    StartState& s = start_state();
    { std::lock_guard lock(s.mutex); s.device = device; }
    s.state.store(webgpu::Start::Ready, std::memory_order_release);
}
void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message, void*, void*) {
    if (status != WGPURequestAdapterStatus_Success || adapter == nullptr) { fail_start("the browser gave no adapter: " + text(message)); return; }
    StartState& s = start_state();
    s.adapter = adapter;
    // optional features the device uses where the adapter has them
    for (const WGPUFeatureName f : {WGPUFeatureName_TimestampQuery, WGPUFeatureName_Float32Filterable, WGPUFeatureName_Float32Blendable, WGPUFeatureName_TextureCompressionBC,
                                    WGPUFeatureName_TextureCompressionETC2, WGPUFeatureName_TextureCompressionASTC, WGPUFeatureName_RG11B10UfloatRenderable,
                                    WGPUFeatureName_Depth32FloatStencil8, WGPUFeatureName_IndirectFirstInstance, WGPUFeatureName_Unorm16TextureFormats})
        if (wgpuAdapterHasFeature(adapter, f)) s.features.push_back(f);
    // the adapter's limits where they pass the specification's defaults the engine counts on; colour bytes stay at the 32 every browser has
    WGPULimits have = WGPU_LIMITS_INIT;
    WGPULimits want = WGPU_LIMITS_INIT;
    if (wgpuAdapterGetLimits(adapter, &have) == WGPUStatus_Success) {
        want.maxStorageBuffersPerShaderStage = have.maxStorageBuffersPerShaderStage;
        want.maxComputeWorkgroupStorageSize = have.maxComputeWorkgroupStorageSize;
        want.maxBufferSize = have.maxBufferSize;
        want.maxStorageBufferBindingSize = have.maxStorageBufferBindingSize;
        want.maxTextureDimension2D = have.maxTextureDimension2D;
    }
    WGPUDeviceDescriptor dd = WGPU_DEVICE_DESCRIPTOR_INIT;
    dd.label = sv("jage");
    dd.requiredFeatureCount = s.features.size();
    dd.requiredFeatures = s.features.data();
    dd.requiredLimits = &want;
    dd.uncapturedErrorCallbackInfo.callback = on_uncaptured;
    dd.deviceLostCallbackInfo.mode = WGPUCallbackMode_AllowSpontaneous;
    dd.deviceLostCallbackInfo.callback = on_lost;
    WGPURequestDeviceCallbackInfo info = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_device;
    wgpuAdapterRequestDevice(adapter, &dd, info);
}

// ---- WGSL declarations: what a module binds, read from its text (Slang emits only the resources an entry reads) ----
enum class DeclKind : std::uint8_t { Uniform, Storage, StorageRead, Texture, StorageTexture, Sampler, SamplerCompare };
struct Decl {
    std::uint32_t group = 0, binding = 0;
    DeclKind kind = DeclKind::Uniform;
    WGPUTextureSampleType sample = WGPUTextureSampleType_Float;
    WGPUTextureViewDimension dim = WGPUTextureViewDimension_2D;
    bool multisampled = false;
    WGPUTextureFormat storage_format = WGPUTextureFormat_Undefined;
    WGPUStorageTextureAccess access = WGPUStorageTextureAccess_WriteOnly;
    WGPUShaderStage visibility = WGPUShaderStage_None;
    bool push = false;  // the push block: gPush, or a binding the reflection names a push constant
    std::string name;
};

WGPUTextureFormat storage_format_of(std::string_view f) noexcept {
    static constexpr std::pair<std::string_view, WGPUTextureFormat> kFormats[] = {
        {"rgba8unorm", WGPUTextureFormat_RGBA8Unorm}, {"rgba8uint", WGPUTextureFormat_RGBA8Uint}, {"rgba16float", WGPUTextureFormat_RGBA16Float}, {"rgba32float", WGPUTextureFormat_RGBA32Float},
        {"r32float", WGPUTextureFormat_R32Float}, {"r32uint", WGPUTextureFormat_R32Uint}, {"rg32float", WGPUTextureFormat_RG32Float}, {"rg32uint", WGPUTextureFormat_RG32Uint},
        {"rgba32uint", WGPUTextureFormat_RGBA32Uint}, {"r16float", WGPUTextureFormat_R16Float}, {"rg16float", WGPUTextureFormat_RG16Float}, {"r8unorm", WGPUTextureFormat_R8Unorm},
        {"rg8unorm", WGPUTextureFormat_RG8Unorm}, {"bgra8unorm", WGPUTextureFormat_BGRA8Unorm}, {"rgb10a2unorm", WGPUTextureFormat_RGB10A2Unorm}, {"rg11b10ufloat", WGPUTextureFormat_RG11B10Ufloat}};
    for (const auto& [n, v] : kFormats) if (n == f) return v;
    return WGPUTextureFormat_Undefined;
}

bool parse_type(std::string_view addr, std::string_view type, Decl& d) {
    if (addr.starts_with("uniform")) { d.kind = DeclKind::Uniform; return true; }
    if (addr.starts_with("storage")) { d.kind = addr.find("read_write") != std::string_view::npos ? DeclKind::Storage : DeclKind::StorageRead; return true; }
    if (type.starts_with("sampler_comparison")) { d.kind = DeclKind::SamplerCompare; return true; }
    if (type.starts_with("sampler")) { d.kind = DeclKind::Sampler; return true; }
    const auto dim_of = [](std::string_view t) {
        if (t.starts_with("2d_array")) return WGPUTextureViewDimension_2DArray;
        if (t.starts_with("cube_array")) return WGPUTextureViewDimension_CubeArray;
        if (t.starts_with("cube")) return WGPUTextureViewDimension_Cube;
        if (t.starts_with("3d")) return WGPUTextureViewDimension_3D;
        if (t.starts_with("1d")) return WGPUTextureViewDimension_1D;
        return WGPUTextureViewDimension_2D;
    };
    if (type.starts_with("texture_storage_")) {
        d.kind = DeclKind::StorageTexture;
        const std::string_view rest = type.substr(16);
        d.dim = dim_of(rest);
        const std::size_t lt = rest.find('<'), comma = rest.find(',');
        if (lt == std::string_view::npos || comma == std::string_view::npos) return false;
        std::string_view fmt = rest.substr(lt + 1, comma - lt - 1);
        while (!fmt.empty() && fmt.front() == ' ') fmt.remove_prefix(1);
        d.storage_format = storage_format_of(fmt);
        const std::string_view access = rest.substr(comma + 1);
        d.access = access.find("read_write") != std::string_view::npos ? WGPUStorageTextureAccess_ReadWrite : access.find("read") != std::string_view::npos ? WGPUStorageTextureAccess_ReadOnly : WGPUStorageTextureAccess_WriteOnly;
        return d.storage_format != WGPUTextureFormat_Undefined;
    }
    if (type.starts_with("texture_depth_")) {
        d.kind = DeclKind::Texture;
        d.sample = WGPUTextureSampleType_Depth;
        std::string_view rest = type.substr(14);
        d.multisampled = rest.starts_with("multisampled");
        if (d.multisampled) rest = "2d";
        d.dim = dim_of(rest);
        return true;
    }
    if (type.starts_with("texture_")) {
        d.kind = DeclKind::Texture;
        std::string_view rest = type.substr(8);
        d.multisampled = rest.starts_with("multisampled_");
        if (d.multisampled) rest.remove_prefix(13);
        d.dim = dim_of(rest);
        d.sample = rest.find("<u32>") != std::string_view::npos ? WGPUTextureSampleType_Uint : rest.find("<i32>") != std::string_view::npos ? WGPUTextureSampleType_Sint : WGPUTextureSampleType_Float;
        return true;
    }
    return false;
}

// A texture its pass binds by name and reads without a slot ladder (manual 07, "Pass textures"), and its sampler <name>S.
bool pass_texture(std::string_view name) noexcept { return name.starts_with("gPass") && name.size() > 5 && name[5] >= 'A' && name[5] <= 'Z'; }

// Slang's names: gPush_0, gSlots2D3_texture_0, gSlots2D3_sampler_0; the engine's name without the suffixes.
std::string engine_name(std::string_view n) {
    std::string s(n);
    for (const std::string_view tail : {std::string_view("_texture"), std::string_view("_sampler")}) {
        const std::size_t at = s.rfind(tail);
        if (at != std::string::npos && at + tail.size() < s.size() && s[at + tail.size()] == '_') { s.resize(at); return s; }
    }
    const std::size_t us = s.rfind('_');
    if (us != std::string::npos && us + 1 < s.size() && std::all_of(s.begin() + static_cast<std::ptrdiff_t>(us) + 1, s.end(), [](char c) { return c >= '0' && c <= '9'; })) s.resize(us);
    return s;
}

bool parse_decls(std::string_view code, WGPUShaderStage stage, std::vector<Decl>& out, std::string& error) {
    for (std::size_t at = code.find("@binding("); at != std::string_view::npos; at = code.find("@binding(", at + 1)) {
        Decl d;
        d.visibility = stage;
        const std::size_t b0 = at + 9, b1 = code.find(')', b0);
        const std::size_t g = code.find("@group(", b1), g1 = g == std::string_view::npos ? g : code.find(')', g + 7);
        const std::size_t semi = code.find(';', at);
        if (b1 == std::string_view::npos || g1 == std::string_view::npos || semi == std::string_view::npos || g > semi) { error = "a @binding without @group in the WGSL text"; return false; }
        d.binding = static_cast<std::uint32_t>(std::strtoul(std::string(code.substr(b0, b1 - b0)).c_str(), nullptr, 10));
        d.group = static_cast<std::uint32_t>(std::strtoul(std::string(code.substr(g + 7, g1 - g - 7)).c_str(), nullptr, 10));
        const std::size_t var = code.find("var", g1);
        if (var == std::string_view::npos || var > semi) { error = "a binding without var in the WGSL text"; return false; }
        std::size_t p = var + 3;
        std::string_view addr;
        if (code[p] == '<') { const std::size_t e = code.find('>', p); addr = code.substr(p + 1, e - p - 1); p = e + 1; }
        const std::size_t colon = code.find(':', p);
        if (colon == std::string_view::npos || colon > semi) { error = "a binding without a type in the WGSL text"; return false; }
        std::string_view name = code.substr(p, colon - p), type = code.substr(colon + 1, semi - colon - 1);
        while (!name.empty() && name.front() == ' ') name.remove_prefix(1);
        while (!name.empty() && name.back() == ' ') name.remove_suffix(1);
        while (!type.empty() && type.front() == ' ') type.remove_prefix(1);
        d.name = engine_name(name);
        if (!parse_type(addr, type, d)) { error = "the WGSL binding " + std::string(name) + " has a type the WebGPU device does not bind: " + std::string(type); return false; }
        out.push_back(std::move(d));
    }
    return true;
}

// ---- formats ----
WGPUTextureFormat wgpu_format(Format f) noexcept {
    switch (f) {
        case Format::R8Unorm: return WGPUTextureFormat_R8Unorm;
        case Format::RG8Unorm: return WGPUTextureFormat_RG8Unorm;
        case Format::RGBA8Unorm: return WGPUTextureFormat_RGBA8Unorm;
        case Format::RGBA8Srgb: return WGPUTextureFormat_RGBA8UnormSrgb;
        case Format::BGRA8Unorm: return WGPUTextureFormat_BGRA8Unorm;
        case Format::BGRA8Srgb: return WGPUTextureFormat_BGRA8UnormSrgb;
        case Format::R16Float: return WGPUTextureFormat_R16Float;
        case Format::RG16Float: return WGPUTextureFormat_RG16Float;
        case Format::RGBA16Float: return WGPUTextureFormat_RGBA16Float;
        case Format::R16Uint: return WGPUTextureFormat_R16Uint;
        case Format::R32Float: return WGPUTextureFormat_R32Float;
        case Format::RG32Float: return WGPUTextureFormat_RG32Float;
        case Format::RGBA32Float: return WGPUTextureFormat_RGBA32Float;
        case Format::R32Uint: return WGPUTextureFormat_R32Uint;
        case Format::RG32Uint: return WGPUTextureFormat_RG32Uint;
        case Format::RGBA32Uint: return WGPUTextureFormat_RGBA32Uint;
        case Format::RG11B10Float: return WGPUTextureFormat_RG11B10Ufloat;
        case Format::RGB10A2Unorm: return WGPUTextureFormat_RGB10A2Unorm;
        case Format::D32Float: return WGPUTextureFormat_Depth32Float;
        case Format::D32FloatS8: return WGPUTextureFormat_Depth32FloatStencil8;
        case Format::D16Unorm: return WGPUTextureFormat_Depth16Unorm;
        case Format::BC1Srgb: return WGPUTextureFormat_BC1RGBAUnormSrgb;
        case Format::BC3Srgb: return WGPUTextureFormat_BC3RGBAUnormSrgb;
        case Format::BC4Unorm: return WGPUTextureFormat_BC4RUnorm;
        case Format::BC5Unorm: return WGPUTextureFormat_BC5RGUnorm;
        case Format::BC6HFloat: return WGPUTextureFormat_BC6HRGBUfloat;
        case Format::BC7Srgb: return WGPUTextureFormat_BC7RGBAUnormSrgb;
        case Format::BC7Unorm: return WGPUTextureFormat_BC7RGBAUnorm;
        case Format::R16Unorm: return WGPUTextureFormat_R16Unorm;
        case Format::RGBA8Uint: return WGPUTextureFormat_RGBA8Uint;
        case Format::RG16Unorm: return WGPUTextureFormat_RG16Unorm;
        case Format::RGBA16Unorm: return WGPUTextureFormat_RGBA16Unorm;
        case Format::ASTC4x4Unorm: return WGPUTextureFormat_ASTC4x4Unorm;
        case Format::ASTC4x4Srgb: return WGPUTextureFormat_ASTC4x4UnormSrgb;
        case Format::ASTC5x5Unorm: return WGPUTextureFormat_ASTC5x5Unorm;
        case Format::ASTC5x5Srgb: return WGPUTextureFormat_ASTC5x5UnormSrgb;
        case Format::ASTC6x6Unorm: return WGPUTextureFormat_ASTC6x6Unorm;
        case Format::ASTC6x6Srgb: return WGPUTextureFormat_ASTC6x6UnormSrgb;
        case Format::ASTC8x8Unorm: return WGPUTextureFormat_ASTC8x8Unorm;
        case Format::ASTC8x8Srgb: return WGPUTextureFormat_ASTC8x8UnormSrgb;
        case Format::Etc2Rgb8Srgb: return WGPUTextureFormat_ETC2RGB8UnormSrgb;
        case Format::Etc2Rgb8Unorm: return WGPUTextureFormat_ETC2RGB8Unorm;
        case Format::Etc2Rgba8Srgb: return WGPUTextureFormat_ETC2RGBA8UnormSrgb;
        case Format::Etc2Rgba8Unorm: return WGPUTextureFormat_ETC2RGBA8Unorm;
        case Format::EacR11Unorm: return WGPUTextureFormat_EACR11Unorm;
        case Format::EacRg11Unorm: return WGPUTextureFormat_EACRG11Unorm;
        case Format::Unknown: case Format::Count: break;
    }
    return WGPUTextureFormat_Undefined;
}
WGPUVertexFormat wgpu_vertex(VertexFormat f) noexcept {
    switch (f) {
        case VertexFormat::Float: return WGPUVertexFormat_Float32;
        case VertexFormat::Float2: return WGPUVertexFormat_Float32x2;
        case VertexFormat::Float3: return WGPUVertexFormat_Float32x3;
        case VertexFormat::Float4: return WGPUVertexFormat_Float32x4;
        case VertexFormat::UByte4Norm: return WGPUVertexFormat_Unorm8x4;
        case VertexFormat::UShort2: return WGPUVertexFormat_Uint16x2;
        case VertexFormat::UInt: return WGPUVertexFormat_Uint32;
        case VertexFormat::Half2: return WGPUVertexFormat_Float16x2;
        case VertexFormat::Half4: return WGPUVertexFormat_Float16x4;
        case VertexFormat::Byte4Norm: return WGPUVertexFormat_Snorm8x4;
        case VertexFormat::Short2Norm: return WGPUVertexFormat_Snorm16x2;
        case VertexFormat::Short4Norm: return WGPUVertexFormat_Snorm16x4;
        case VertexFormat::UShort2Norm: return WGPUVertexFormat_Unorm16x2;
        case VertexFormat::UShort4Norm: return WGPUVertexFormat_Unorm16x4;
    }
    return WGPUVertexFormat_Float32x3;
}
WGPUCompareFunction wgpu_compare(CompareOp c) noexcept {
    switch (c) {
        case CompareOp::Never: return WGPUCompareFunction_Never;
        case CompareOp::Less: return WGPUCompareFunction_Less;
        case CompareOp::Equal: return WGPUCompareFunction_Equal;
        case CompareOp::LessEqual: return WGPUCompareFunction_LessEqual;
        case CompareOp::Greater: return WGPUCompareFunction_Greater;
        case CompareOp::NotEqual: return WGPUCompareFunction_NotEqual;
        case CompareOp::GreaterEqual: return WGPUCompareFunction_GreaterEqual;
        case CompareOp::Always: return WGPUCompareFunction_Always;
    }
    return WGPUCompareFunction_Always;
}
WGPUBlendFactor wgpu_blend(BlendFactor f) noexcept {
    switch (f) {
        case BlendFactor::Zero: return WGPUBlendFactor_Zero;
        case BlendFactor::One: return WGPUBlendFactor_One;
        case BlendFactor::SrcColor: return WGPUBlendFactor_Src;
        case BlendFactor::OneMinusSrcColor: return WGPUBlendFactor_OneMinusSrc;
        case BlendFactor::SrcAlpha: return WGPUBlendFactor_SrcAlpha;
        case BlendFactor::OneMinusSrcAlpha: return WGPUBlendFactor_OneMinusSrcAlpha;
        case BlendFactor::DstColor: return WGPUBlendFactor_Dst;
        case BlendFactor::OneMinusDstColor: return WGPUBlendFactor_OneMinusDst;
        case BlendFactor::DstAlpha: return WGPUBlendFactor_DstAlpha;
        case BlendFactor::OneMinusDstAlpha: return WGPUBlendFactor_OneMinusDstAlpha;
    }
    return WGPUBlendFactor_One;
}
WGPUBlendOperation wgpu_blend_op(BlendOp o) noexcept {
    switch (o) {
        case BlendOp::Add: return WGPUBlendOperation_Add;
        case BlendOp::Subtract: return WGPUBlendOperation_Subtract;
        case BlendOp::ReverseSubtract: return WGPUBlendOperation_ReverseSubtract;
        case BlendOp::Min: return WGPUBlendOperation_Min;
        case BlendOp::Max: return WGPUBlendOperation_Max;
    }
    return WGPUBlendOperation_Add;
}
WGPUStencilOperation wgpu_stencil(StencilOp o) noexcept {
    switch (o) {
        case StencilOp::Keep: return WGPUStencilOperation_Keep;
        case StencilOp::Zero: return WGPUStencilOperation_Zero;
        case StencilOp::Replace: return WGPUStencilOperation_Replace;
        case StencilOp::IncClamp: return WGPUStencilOperation_IncrementClamp;
        case StencilOp::DecClamp: return WGPUStencilOperation_DecrementClamp;
        case StencilOp::Invert: return WGPUStencilOperation_Invert;
        case StencilOp::IncWrap: return WGPUStencilOperation_IncrementWrap;
        case StencilOp::DecWrap: return WGPUStencilOperation_DecrementWrap;
    }
    return WGPUStencilOperation_Keep;
}
WGPUAddressMode wgpu_address(AddressMode a) noexcept {
    switch (a) {
        case AddressMode::Repeat: return WGPUAddressMode_Repeat;
        case AddressMode::MirrorRepeat: return WGPUAddressMode_MirrorRepeat;
        case AddressMode::ClampToEdge: case AddressMode::ClampToBorder: case AddressMode::MirrorOnce: return WGPUAddressMode_ClampToEdge;
    }
    return WGPUAddressMode_Repeat;
}

// ---- objects ----
struct WgBuffer : NamedDesc<BufferDesc> {
    WGPUBuffer buffer = nullptr;
    std::uint64_t gpu_size = 0;
    std::uint32_t bindless = kInvalidBindless;
    std::vector<std::uint8_t> shadow;   // Upload: what map() hands out, written to the GPU at each submit that reads it; Readback: the bytes of the last read-back
    std::uint64_t uploaded_submit = 0;
    std::uint64_t readback_asked = 0;   // the ticket of the read-back in flight, 0 when none
};
struct WgTexture : NamedDesc<TextureDesc> {
    WGPUTexture texture = nullptr;
    std::uint32_t bindless = kInvalidBindless;
    bool swapchain = false;
    std::unordered_map<std::uint64_t, WGPUTextureView> views;
};
struct WgSampler { SamplerDesc desc; WGPUSampler sampler = nullptr; std::uint32_t bindless = kInvalidBindless; };
struct WgPipeline {
    bool reported_overflow = false;
    bool compute = false;
    WGPURenderPipeline render = nullptr;
    WGPUComputePipeline comp = nullptr;
    std::vector<WGPUBindGroupLayout> layouts;  // per group
    std::vector<Decl> decls;
    std::uint32_t groups = 0;
    std::uint32_t push_bytes = 0;
    std::uint32_t units[kSlotTypeCount] = {};
    bool slot_map = false;
    std::string name;
    std::vector<DeclaredParameterTexture> declared_textures;
    std::uint32_t vertex_buffers = 0;
    std::uint64_t key = 0;
};
// The browser reads an unset pass timestamp index as the number 0xFFFFFFFF and refuses it: an index left out writes the pool's spare query.
struct WgQueryPool {
    WGPUQuerySet set = nullptr;
    WGPUBuffer resolve = nullptr, read = nullptr;
    std::uint32_t count = 0;
    std::vector<std::uint64_t> values;
    std::atomic<bool> mapping{false};
    bool written = false, have = false;
    WgQueryPool() = default;
    WgQueryPool(WgQueryPool&& o) noexcept : set(o.set), resolve(o.resolve), read(o.read), count(o.count), values(std::move(o.values)), mapping(o.mapping.load()), written(o.written), have(o.have) {}
    WgQueryPool& operator=(WgQueryPool&& o) noexcept {
        set = o.set; resolve = o.resolve; read = o.read; count = o.count; values = std::move(o.values); mapping = o.mapping.load(); written = o.written; have = o.have;
        return *this;
    }
};
struct WgSwapchain { SwapchainDesc desc; std::string selector; WGPUSurface surface = nullptr; WGPUTextureFormat format = WGPUTextureFormat_BGRA8Unorm; TextureHandle image; };

// A shader keeps its WGSL: modules are made with the pipeline on the presenter, so a shader may be made on any thread.
class WgShader final : public ShaderObject {
public:
    WgShader(ShaderStage s, std::uint64_t h, std::uint64_t content, std::string code, std::string entry, std::string name, std::vector<Decl> decls, std::uint32_t push, std::span<const ShaderBinding> bindings)
        : stage_(s), hash_(h), content_(content), code_(std::move(code)), entry_(std::move(entry)), name_(std::move(name)), decls_(std::move(decls)), push_(push), bindings_(bindings.begin(), bindings.end()) {
        for (const ShaderBinding& b : bindings) names_.emplace_back(b.name);
        for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
    }
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    std::uint64_t content_hash() const noexcept override { return content_; }
    const std::string& code() const noexcept { return code_; }
    const std::string& entry() const noexcept { return entry_; }
    const std::string& name() const noexcept { return name_; }
    const std::vector<Decl>& decls() const noexcept { return decls_; }
    std::uint32_t push_bytes() const noexcept { return push_; }
    std::span<const ShaderBinding> bindings() const noexcept { return bindings_; }
private:
    ShaderStage stage_;
    std::uint64_t hash_, content_;
    std::string code_, entry_, name_;
    std::vector<Decl> decls_;
    std::uint32_t push_;
    std::vector<ShaderBinding> bindings_;
    std::deque<std::string> names_;
};

// What a pipeline made on the presenter needs, copied when another thread asks for it.
struct StageSource { std::string code, entry, name; };
struct GraphicsSource {
    StageSource vs, fs;
    bool has_fs = false;
    GraphicsPipelineDesc desc;
    std::vector<VertexAttribute> attributes;
    std::vector<VertexBufferLayout> buffers;
    std::string name;
};

class WgDevice;

// The state a list's commands replay against on the presenter.
struct Replay {
    WGPUCommandEncoder encoder = nullptr;
    WGPURenderPassEncoder render = nullptr;
    WGPUComputePassEncoder compute = nullptr;
    WgPipeline* pipeline = nullptr;
    struct Bound { BufferHandle buffer; std::uint64_t offset = 0; };
    std::array<Bound, kParameterSlotLimit> buffers{};
    struct Tex { TextureHandle texture; TextureRange range; BindingKind kind = BindingKind::Texture; };
    std::array<Tex, kParameterTextureSlotLimit> textures{};
    ParameterBufferTracker slots;  // the texture slots refused since the pipeline was set
    std::array<std::uint8_t, kMaxPushConstantBytes> push{};
    std::uint32_t push_size = 0;
    std::uint32_t window = 0;
    std::vector<TextureHandle> uses;
    std::uint32_t stencil_ref = 0;
    std::string marker;  // the open marker, the name the pass trace reports
    std::string pass;    // the open pass's name, for the errors of its draws
};
using Op = std::function<void(WgDevice&, Replay&)>;

class WgCommandList final : public CommandList {
public:
    WgCommandList(WgDevice& d, QueueType q, std::string name) : device_(d), queue_(q), name_(std::move(name)) {}
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override { name_.assign(name.data(), name.size()); }
    void begin() override { ops_.clear(); referenced_.clear(); pending_uses_.clear(); pass_uses_.clear(); recording_ = true; in_render_ = in_compute_ = false; draws = dispatches = render_passes = compute_passes = 0; }
    void end() override;
    void push_marker(std::string_view name) override { ops_.push_back([n = std::string(name)](WgDevice&, Replay& r) { r.marker = n; }); }
    void pop_marker() override {}
    void barrier(std::span<const TextureBarrier>, std::span<const BufferBarrier>) override {}
    void use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle> buffers) override;
    void named_pass_textures(std::span<const TextureHandle> textures) {
        const auto removed = std::erase_if(pass_uses_, [&](TextureHandle h) { return std::find(textures.begin(), textures.end(), h) != textures.end(); });
        if (removed != 0) ops_.push_back([list = pass_uses_](WgDevice&, Replay& r) { r.uses = list; });
    }
    void begin_render_pass(const RenderPassDesc& desc) override;
    void end_render_pass() override;
    void set_pipeline(PipelineHandle pipeline) override;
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
    void draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) override;
    void begin_compute_pass(const ComputePassDesc& desc) override;
    void end_compute_pass() override;
    void dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) override;
    void dispatch_indirect(BufferHandle args, std::uint64_t offset) override;
    void copy_buffer(BufferHandle src, std::uint64_t src_offset, BufferHandle dst, std::uint64_t dst_offset, std::uint64_t size) override;
    void copy_buffer_to_texture(BufferHandle src, std::uint64_t src_offset, std::uint32_t src_row_pitch, TextureHandle dst, const TextureRegion& region) override;
    void copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t dst_offset, std::uint32_t dst_row_pitch) override;
    void copy_texture(TextureHandle src, const TextureRegion& src_region, TextureHandle dst, const TextureRegion& dst_region) override;
    void write_timestamp(QueryPoolHandle pool, std::uint32_t index) override;

    void replay(Replay& r);
    const std::vector<BufferHandle>& referenced() const noexcept { return referenced_; }
    std::uint32_t draws = 0, dispatches = 0, render_passes = 0, compute_passes = 0;

private:
    bool check(bool ok, std::string_view what) const;
    void touch(BufferHandle b) { referenced_.push_back(b); }
    WgDevice& device_;
    QueueType queue_;
    std::string name_;
    std::vector<Op> ops_;
    std::vector<BufferHandle> referenced_;
    // the textures the next pass and the open pass declared: every declaration adds to them, a pass's end drops them
    std::vector<TextureHandle> pending_uses_, pass_uses_;
    void open_pass_uses();
    void close_pass_uses();
    bool recording_ = false, in_render_ = false, in_compute_ = false;
};

class WgDevice final : public DeviceBase {
public:
    struct Callbacks { std::mutex mutex; WgDevice* device = nullptr; };
    explicit WgDevice(const DeviceDesc& desc) : DeviceBase(desc) {
        callbacks_->device = this;
        StartState& s = start_state();
        device_ = s.device;
        instance_ = s.instance;
        queue_ = wgpuDeviceGetQueue(device_);
        presenter_ = std::this_thread::get_id();
        caps_.backend = Backend::WebGpu;
        caps_.shader_code = ShaderCode::Wgsl;
        caps_.bindless = true;
        caps_.unified_memory = false;
        caps_.software = false;
        for (const WGPUFeatureName f : s.features) features_.insert(static_cast<std::uint32_t>(f));
        caps_.timestamps = has(WGPUFeatureName_TimestampQuery);
        caps_.timestamp_period_ns = 1.0;
        WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
        if (s.adapter != nullptr && wgpuAdapterGetInfo(s.adapter, &info) == WGPUStatus_Success) {
            caps_.device_name = text(info.device).empty() ? text(info.description) : text(info.device);
            caps_.driver_version = text(info.architecture);
            caps_.vendor_id = info.vendorID;
            caps_.device_id = info.deviceID;
            caps_.software = info.adapterType == WGPUAdapterType_CPU;
            wgpuAdapterInfoFreeMembers(info);
        }
        if (caps_.device_name.empty()) caps_.device_name = "WebGPU";
        WGPULimits lim = WGPU_LIMITS_INIT;
        if (wgpuDeviceGetLimits(device_, &lim) == WGPUStatus_Success) {
            limits_ = lim;
            facts_.webgpu = true;
            facts_.webgpu_textures = lim.maxSampledTexturesPerShaderStage;
            facts_.webgpu_samplers = lim.maxSamplersPerShaderStage;
            facts_.webgpu_storage_buffers = lim.maxStorageBuffersPerShaderStage;
            facts_.webgpu_bind_groups = lim.maxBindGroups;
            facts_.webgpu_color_bytes = lim.maxColorAttachmentBytesPerSample;
            facts_.device_name = caps_.device_name;
            caps_.max_texture_size = lim.maxTextureDimension2D;
            caps_.max_texture_layers = lim.maxTextureArrayLayers;
            caps_.max_storage_range = lim.maxStorageBufferBindingSize;
            caps_.storage_offset_alignment = std::max<std::uint64_t>(lim.minStorageBufferOffsetAlignment, 1);
            caps_.max_compute_invocations = std::min(lim.maxComputeInvocationsPerWorkgroup, lim.maxComputeWorkgroupSizeX);
            caps_.max_compute_shared_bytes = lim.maxComputeWorkgroupStorageSize;
            caps_.max_compute_storage_blocks = lim.maxStorageBuffersPerShaderStage;
            caps_.max_compute_image_uniforms = lim.maxStorageTexturesPerShaderStage;
        }
        caps_.sample_counts = 0x5u;
        caps_.hdr_targets = true;
        textures_idx_.reset(desc.bindless_textures, kGlobalHandles, texture_entries_.data(), kWindowSlots, kWindowSlots, kGlobalHandles);
        texture_table_ = &textures_idx_;
        buffers_idx_.reset(desc.bindless_buffers, kGlobalHandles, nullptr);
        samplers_idx_.reset(desc.bindless_samplers);
        caps_.bindless_textures = textures_idx_.capacity();
        caps_.bindless_global = textures_idx_.global();
        caps_.window_handles = kWindowSlots;
        caps_.window_first = kGlobalHandles;
        apply_class_capabilities(caps_, DeviceClass::WebGpu, facts_);
        cache_dir_ = std::string(desc.pipeline_cache_directory.empty() ? platform::join(platform::user_cache_directory("jage"), "pipelines/webgpu") : std::string(desc.pipeline_cache_directory));
        make_defaults();
    }
    ~WgDevice() override {
        { std::lock_guard lock(callbacks_->mutex); callbacks_->device = nullptr; }
        drop_ahead();
        release_all_deferred();
        for (RingSegment& seg : ring_) { wgpuBufferDestroy(seg.buffer); wgpuBufferRelease(seg.buffer); }
        for (auto& [k, v] : default_views_) wgpuTextureViewRelease(v);
        for (WGPUTexture t : default_textures_) { wgpuTextureDestroy(t); wgpuTextureRelease(t); }
        if (default_sampler_) wgpuSamplerRelease(default_sampler_);
        if (compare_sampler_) wgpuSamplerRelease(compare_sampler_);
        if (dummy_buffer_) { wgpuBufferDestroy(dummy_buffer_); wgpuBufferRelease(dummy_buffer_); }
        if (queue_) wgpuQueueRelease(queue_);
    }

    bool has(WGPUFeatureName f) const noexcept { return features_.contains(static_cast<std::uint32_t>(f)); }
    std::uint64_t gpu_errors() const noexcept override { return start_state().uncaptured.load(std::memory_order_relaxed); }
    std::string lost_reason() const override {
        StartState& s = start_state();
        std::lock_guard lock(s.mutex);
        return s.lost;
    }
    bool on_presenter() const noexcept { return std::this_thread::get_id() == presenter_; }
    // a create or destroy of another thread runs on the presenter at its next submit or poll
    void on_presenter_or_queue(std::function<void()> fn) {
        if (on_presenter()) { fn(); return; }
        std::lock_guard lock(queued_mutex_);
        queued_.push_back(std::move(fn));
        stats_wg_.queued_calls.fetch_add(1, std::memory_order_relaxed);
    }
    void drain_queued() {
        std::vector<std::function<void()>> run;
        { std::lock_guard lock(queued_mutex_); run.swap(queued_); }
        for (auto& fn : run) fn();
    }

    const Capabilities& capabilities() const noexcept override { return caps_; }
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    DeviceClass native_class() const noexcept override { return DeviceClass::WebGpu; }
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override {
        if (wgpu_format(format) == WGPUTextureFormat_Undefined) return false;
        if (format_is_compressed(format)) {
            if ((usage & ~(TextureUsage::Sampled | TextureUsage::SampledLinear | TextureUsage::CopyDest | TextureUsage::Bindless | TextureUsage::CopySource)) != 0) return false;
            if (format_is_astc(format)) return has(WGPUFeatureName_TextureCompressionASTC);
            if (format_is_etc2(format)) return has(WGPUFeatureName_TextureCompressionETC2);
            return has(WGPUFeatureName_TextureCompressionBC);
        }
        if (format == Format::D32FloatS8 && !has(WGPUFeatureName_Depth32FloatStencil8)) return false;
        if ((format == Format::R16Unorm || format == Format::RG16Unorm || format == Format::RGBA16Unorm) && !has(WGPUFeatureName_Unorm16TextureFormats)) return false;
        if (format == Format::RG11B10Float && (usage & TextureUsage::RenderTarget) != 0 && !has(WGPUFeatureName_RG11B10UfloatRenderable)) return false;
        const bool float32 = format == Format::R32Float || format == Format::RG32Float || format == Format::RGBA32Float;
        if (float32 && (usage & (TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::SampledLinear)) != 0 && !has(WGPUFeatureName_Float32Filterable)) return false;
        if ((usage & TextureUsage::SampledLinear) != 0 && format_is_integer(format)) return false;
        if ((usage & TextureUsage::Storage) != 0 && !storage_floor(format, (usage & TextureUsage::StorageRead) != 0)) return false;
        return true;
    }

    // ---- creation ----
    BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) override {
        if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
        if (!check(initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
        WgBuffer b;
        b.desc = desc;
        b.name = std::string(desc.name);
        b.desc.name = b.name;
        b.gpu_size = align_up(desc.size, 4);
        if (desc.memory != MemoryKind::Device) b.shadow.assign(static_cast<std::size_t>(desc.size), 0);
        if (!initial.empty() && desc.memory != MemoryKind::Device) std::memcpy(b.shadow.data(), initial.data(), initial.size());
        if (desc.usage & BufferUsage::Bindless) b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
        count_buffer_created();
        const BufferHandle h{buffers_.allocate(std::move(b))};
        std::vector<std::uint8_t> bytes;
        if (!initial.empty() && desc.memory == MemoryKind::Device) { bytes.assign(initial.begin(), initial.end()); count_create_with_data(desc.name); }
        on_presenter_or_queue([this, h, bytes = std::move(bytes)] { make_buffer(h, bytes); });
        return h;
    }
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override {
        const WgBuffer* b = buffers_.get(h);
        if (!check_fill(b != nullptr ? &b->desc : nullptr, offset, bytes.size())) return false;
        uploads_.fills.fetch_add(1, std::memory_order_relaxed);
        on_presenter_or_queue([this, h, offset, held = std::vector<std::uint8_t>(bytes.begin(), bytes.end())] {
            if (const WgBuffer* to = buffers_.get_held(h); to != nullptr && to->buffer != nullptr) write_buffer(to->buffer, offset, held.data(), held.size());
        });
        return true;
    }
    bool in_device_memory(BufferHandle h) const noexcept override { const WgBuffer* b = buffers_.get(h); return b != nullptr && b->desc.memory == MemoryKind::Device; }
    void make_buffer(BufferHandle h, const std::vector<std::uint8_t>& initial) {
        WgBuffer* b = buffers_.get_held(h);
        if (b == nullptr) return;
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.label = sv(b->name);
        bd.size = b->gpu_size;
        if (b->desc.memory == MemoryKind::Readback) bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
        else {
            WGPUBufferUsage u = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
            const std::uint32_t usage = b->desc.usage;
            if (usage & BufferUsage::Vertex) u |= WGPUBufferUsage_Vertex;
            if (usage & BufferUsage::Index) u |= WGPUBufferUsage_Index;
            if (usage & BufferUsage::Constant) u |= WGPUBufferUsage_Uniform;
            // the slots form reads some record buffers as uniform blocks
            if (usage & (BufferUsage::Storage | BufferUsage::Bindless)) u |= WGPUBufferUsage_Storage | WGPUBufferUsage_Uniform;
            if (usage & BufferUsage::Indirect) u |= WGPUBufferUsage_Indirect | WGPUBufferUsage_Storage;
            bd.usage = u;
        }
        b->buffer = wgpuDeviceCreateBuffer(device_, &bd);
        if (!initial.empty()) write_buffer(b->buffer, 0, initial.data(), initial.size());
        else if (b->desc.memory == MemoryKind::Upload && !b->shadow.empty()) { write_buffer(b->buffer, 0, b->shadow.data(), b->shadow.size()); b->uploaded_submit = submit_count_; }
    }
    void write_buffer(WGPUBuffer buffer, std::uint64_t offset, const void* data, std::size_t size) {
        if (size == 0) return;
        if (size % 4 == 0) { wgpuQueueWriteBuffer(queue_, buffer, offset, data, size); return; }
        std::vector<std::uint8_t> padded(static_cast<std::size_t>(align_up(size, 4)), 0);
        std::memcpy(padded.data(), data, size);
        wgpuQueueWriteBuffer(queue_, buffer, offset, padded.data(), padded.size());
    }

    TextureHandle create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) override {
        if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0, "create_texture: empty extent")) return {};
        if (!check(wgpu_format(desc.format) != WGPUTextureFormat_Undefined, "create_texture: " + std::string(format_name(desc.format)) + " has no WebGPU format")) return {};
        if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
        if (!check_upload_state(desc)) return {};
        if (!check(!format_is_compressed(desc.format) || (desc.width % format_block_width(desc.format) == 0 && desc.height % format_block_height(desc.format) == 0),
                   "create_texture: a compressed base level must span whole blocks")) return {};
        WgTexture t;
        t.desc = desc;
        t.name = std::string(desc.name);
        t.desc.name = t.name;
        if (desc.usage & TextureUsage::Bindless) t.bindless = textures_idx_.allocate(desc.residency);
        const TextureHandle h{textures_.allocate(std::move(t))};
        if (WgTexture* made = textures_.get(h); made != nullptr && made->bindless != kInvalidBindless) {
            const std::uint64_t entry = std::uint64_t{h.index} | (std::uint64_t{h.generation} << 32);
            textures_idx_.write(made->bindless, &entry);
        }
        std::vector<std::uint8_t> bytes(initial.begin(), initial.end());
        if (!bytes.empty()) count_create_with_data(desc.name);
        on_presenter_or_queue([this, h, bytes = std::move(bytes)] { make_texture(h, bytes); });
        return h;
    }
    void make_texture(TextureHandle h, const std::vector<std::uint8_t>& initial) {
        WgTexture* t = textures_.get_held(h);
        if (t == nullptr) return;
        const TextureDesc& d = t->desc;
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.label = sv(t->name);
        td.dimension = d.type == TextureType::Texture3D ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
        td.size = WGPUExtent3D{d.width, d.height, d.type == TextureType::Texture3D ? d.depth : texture_layers(d)};
        td.format = wgpu_format(d.format);
        td.mipLevelCount = d.mips;
        td.sampleCount = d.samples;
        WGPUTextureUsage u = WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc;
        if (d.usage & (TextureUsage::Sampled | TextureUsage::Bindless)) u |= WGPUTextureUsage_TextureBinding;
        if (d.usage & TextureUsage::Storage) u |= WGPUTextureUsage_StorageBinding;
        if (d.usage & (TextureUsage::RenderTarget | TextureUsage::DepthStencil)) u |= WGPUTextureUsage_RenderAttachment;
        if (d.samples > 1) u &= ~(WGPUTextureUsage_CopyDst | WGPUTextureUsage_CopySrc | WGPUTextureUsage_StorageBinding);
        if (d.samples > 1 && (d.usage & TextureUsage::Sampled) == 0) u &= ~WGPUTextureUsage_TextureBinding;
        td.usage = u;
        t->texture = wgpuDeviceCreateTexture(device_, &td);
        if (!initial.empty()) {
            std::uint32_t pitch = 0;
            const std::uint64_t bytes = mip_bytes(d, 0, pitch);
            WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
            dst.texture = t->texture;
            WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
            layout.bytesPerRow = pitch;
            layout.rowsPerImage = copy_rows(d.format, d.height);
            const WGPUExtent3D extent{d.width, d.height, 1};
            wgpuQueueWriteTexture(queue_, &dst, initial.data(), static_cast<std::size_t>(std::min<std::uint64_t>(bytes, initial.size())), &layout, &extent);
        }
    }

    SamplerHandle create_sampler(const SamplerDesc& desc) override {
        WgSampler s;
        s.desc = desc;
        s.desc.name = {};
        s.bindless = samplers_idx_.allocate();
        const SamplerHandle h{samplers_.allocate(std::move(s))};
        on_presenter_or_queue([this, h] {
            WgSampler* sm = samplers_.get_held(h);
            if (sm != nullptr) sm->sampler = make_sampler(sm->desc);
        });
        return h;
    }
    WGPUSampler make_sampler(const SamplerDesc& d) {
        WGPUSamplerDescriptor sd = WGPU_SAMPLER_DESCRIPTOR_INIT;
        sd.addressModeU = wgpu_address(d.u);
        sd.addressModeV = wgpu_address(d.v);
        sd.addressModeW = wgpu_address(d.w);
        sd.magFilter = d.mag == Filter::Linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
        sd.minFilter = d.min == Filter::Linear ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
        sd.mipmapFilter = d.mip == Filter::Linear ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
        sd.lodMinClamp = d.lod_min;
        sd.lodMaxClamp = std::min(d.lod_max, 32.0f);
        if (d.compare) sd.compare = wgpu_compare(d.compare_op);
        const bool linear = d.mag == Filter::Linear && d.min == Filter::Linear && d.mip == Filter::Linear;
        sd.maxAnisotropy = linear ? static_cast<std::uint16_t>(std::clamp(d.max_anisotropy, 1.0f, 16.0f)) : 1;
        return wgpuDeviceCreateSampler(device_, &sd);
    }

    std::unique_ptr<ShaderObject> create_shader(const ShaderDesc& desc) override {
        CompiledObject counted(desc);
        if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
        if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
        if (!check_parameter_buffers(desc.bindings, {}, "create_shader " + std::string(desc.name))) return nullptr;
        const std::string_view code(reinterpret_cast<const char*>(desc.code.data()), desc.code.size());
        const WGPUShaderStage stage = desc.stage == ShaderStage::Vertex ? WGPUShaderStage_Vertex : desc.stage == ShaderStage::Fragment ? WGPUShaderStage_Fragment : WGPUShaderStage_Compute;
        std::vector<Decl> decls;
        std::string error;
        if (!parse_decls(code, stage, decls, error)) { (void)check(false, "create_shader " + std::string(desc.name) + ": " + error); return nullptr; }
        for (Decl& d : decls)
            d.push = d.kind == DeclKind::Uniform && (d.name == "gPush" || std::any_of(desc.bindings.begin(), desc.bindings.end(), [&](const ShaderBinding& b) { return b.kind == BindingKind::PushConstants && b.name == d.name; }));
        return std::make_unique<WgShader>(desc.stage, desc.code_hash, shader_content_hash(desc), std::string(code), std::string(desc.entry), std::string(desc.name), std::move(decls),
                                          push_block_bytes(desc.bindings), desc.bindings);
    }
    WGPUShaderModule make_module(const StageSource& src) {
        WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
        wgsl.code = sv(src.code);
        WGPUShaderModuleDescriptor md = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        md.nextInChain = &wgsl.chain;
        md.label = sv(src.name);
        return wgpuDeviceCreateShaderModule(device_, &md);
    }

    // A pipeline's declarations: the union of its stages', and the slot units each sampler type takes.
    bool prepare_decls(WgPipeline& p, std::string_view name) {
        std::uint32_t groups = 0;
        std::vector<Decl> merged;
        for (const Decl& d : p.decls) {
            groups = std::max(groups, d.group + 1);
            auto it = std::find_if(merged.begin(), merged.end(), [&](const Decl& m) { return m.group == d.group && m.binding == d.binding; });
            if (it == merged.end()) merged.push_back(d);
            else it->visibility |= d.visibility;
        }
        if (!check(groups <= limits_.maxBindGroups, call_on("create_pipeline", name) + ": more bind groups than the device has")) return false;
        p.decls = std::move(merged);
        p.groups = groups;
        p.name = std::string(name);
        for (const Decl& d : p.decls) {
            if (d.group == kTableGroup && d.binding == kSlotMapBinding) p.slot_map = true;
            if (d.group != kTableGroup || d.kind != DeclKind::Texture) continue;
            for (std::uint32_t type = 0; type < kSlotTypeCount; ++type)
                if (d.binding >= kUnitBase[type] && d.binding < kUnitBase[type] + 32) p.units[type] = std::max(p.units[type], (d.binding - kUnitBase[type]) / 2 + 1);
        }
        return true;
    }
    // The bind group layouts, a group without a declaration empty; on the presenter.
    void make_bind_layouts(WgPipeline& p) {
        for (std::uint32_t g = 0; g < p.groups; ++g) {
            std::vector<WGPUBindGroupLayoutEntry> entries;
            for (const Decl& d : p.decls) {
                if (d.group != g) continue;
                WGPUBindGroupLayoutEntry e = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
                e.binding = d.binding;
                e.visibility = d.visibility;
                switch (d.kind) {
                    case DeclKind::Uniform: e.buffer.type = WGPUBufferBindingType_Uniform; break;
                    case DeclKind::Storage: e.buffer.type = WGPUBufferBindingType_Storage; break;
                    case DeclKind::StorageRead: e.buffer.type = WGPUBufferBindingType_ReadOnlyStorage; break;
                    case DeclKind::Texture:
                        e.texture.sampleType = d.sample;
                        e.texture.viewDimension = d.dim;
                        e.texture.multisampled = d.multisampled;
                        if (d.multisampled && d.sample == WGPUTextureSampleType_Float) e.texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
                        break;
                    case DeclKind::StorageTexture: e.storageTexture.access = d.access; e.storageTexture.format = d.storage_format; e.storageTexture.viewDimension = d.dim; break;
                    case DeclKind::Sampler: e.sampler.type = WGPUSamplerBindingType_Filtering; break;
                    case DeclKind::SamplerCompare: e.sampler.type = WGPUSamplerBindingType_Comparison; break;
                }
                entries.push_back(e);
            }
            WGPUBindGroupLayoutDescriptor ld = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
            ld.entryCount = entries.size();
            ld.entries = entries.data();
            p.layouts.push_back(wgpuDeviceCreateBindGroupLayout(device_, &ld));
        }
    }
    WGPUPipelineLayout pipeline_layout(const WgPipeline& p) {
        WGPUPipelineLayoutDescriptor pd = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pd.bindGroupLayoutCount = p.layouts.size();
        pd.bindGroupLayouts = p.layouts.data();
        return wgpuDeviceCreatePipelineLayout(device_, &pd);
    }

    PipelineHandle create_graphics_pipeline(const GraphicsPipelineDesc& desc) override { return counted_pipeline(refuse_capture_outputs(desc) ? PipelineHandle{} : make_graphics(desc)); }
    PipelineHandle make_graphics(const GraphicsPipelineDesc& desc) {
        CompiledObject counted(desc);
        if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, "create_graphics_pipeline: vertex shader missing or wrong stage")) return {};
        if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, "create_graphics_pipeline: fragment shader has the wrong stage")) return {};
        if (!check(desc.color_count <= kMaxColorTargets, "create_graphics_pipeline: too many color targets")) return {};
        std::uint32_t color_bytes = 0;
        for (std::uint32_t i = 0; i < desc.color_count; ++i) color_bytes = static_cast<std::uint32_t>(align_up(color_bytes, std::min(4u, format_info(desc.color_formats[i]).bytes)) + format_info(desc.color_formats[i]).bytes);
        if (!check(color_bytes <= limits_.maxColorAttachmentBytesPerSample, call_on("create_graphics_pipeline", desc.name) + ": " + std::to_string(color_bytes) + " bytes a sample over the colour targets, the device takes " + std::to_string(limits_.maxColorAttachmentBytesPerSample) + " (manual 08, \"WebGPU device\")")) return {};
        for (const VertexAttribute& a : desc.attributes)
            if (!check(a.buffer < desc.vertex_buffers.size(), call_on("create_graphics_pipeline", desc.name) + ": an attribute names a vertex buffer the pipeline lacks")) return {};
        const std::uint64_t listed = listed_pipeline_key(desc);
        const auto* vs = static_cast<const WgShader*>(desc.vertex);
        const auto* fs = static_cast<const WgShader*>(desc.fragment);
        if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}));
        if (!check_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, call_on("create_graphics_pipeline", desc.name))) return {};
        WgPipeline p;
        p.key = listed;
        p.declared_textures = declared_parameter_textures(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{});
        p.decls = vs->decls();
        if (fs != nullptr) p.decls.insert(p.decls.end(), fs->decls().begin(), fs->decls().end());
        p.push_bytes = push_block_bytes(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{});
        p.vertex_buffers = static_cast<std::uint32_t>(desc.vertex_buffers.size());
        if (!prepare_decls(p, desc.name)) return {};
        auto src = std::make_shared<GraphicsSource>();
        src->vs = StageSource{vs->code(), vs->entry(), vs->name()};
        if (fs != nullptr) { src->fs = StageSource{fs->code(), fs->entry(), fs->name()}; src->has_fs = true; }
        src->attributes.assign(desc.attributes.begin(), desc.attributes.end());
        src->buffers.assign(desc.vertex_buffers.begin(), desc.vertex_buffers.end());
        src->name = std::string(desc.name);
        src->desc = desc;
        src->desc.attributes = src->attributes;
        src->desc.vertex_buffers = src->buffers;
        src->desc.capture_outputs = {};
        src->desc.vertex = src->desc.fragment = nullptr;
        src->desc.name = src->name;
        stats_wg_.pipelines.fetch_add(1, std::memory_order_relaxed);
        count_pipeline_miss();
        const PipelineHandle h{pipelines_.allocate(std::move(p))};
        on_presenter_or_queue([this, h, src] { build_graphics(h, *src); });
        return counted.made(h);
    }
    void build_graphics(PipelineHandle h, const GraphicsSource& src) {
        WgPipeline* p = pipelines_.get_held(h);
        if (p == nullptr) return;
        const GraphicsPipelineDesc& desc = src.desc;
        make_bind_layouts(*p);
        std::vector<std::vector<WGPUVertexAttribute>> attrs(desc.vertex_buffers.size());
        for (const VertexAttribute& a : desc.attributes) {
            WGPUVertexAttribute va = WGPU_VERTEX_ATTRIBUTE_INIT;
            va.format = wgpu_vertex(a.format);
            va.offset = a.offset;
            va.shaderLocation = a.location;
            attrs[a.buffer].push_back(va);
        }
        std::vector<WGPUVertexBufferLayout> buffers;
        for (std::size_t i = 0; i < desc.vertex_buffers.size(); ++i) {
            WGPUVertexBufferLayout l = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
            l.stepMode = desc.vertex_buffers[i].per_instance ? WGPUVertexStepMode_Instance : WGPUVertexStepMode_Vertex;
            l.arrayStride = desc.vertex_buffers[i].constant ? 0 : desc.vertex_buffers[i].stride;
            l.attributeCount = attrs[i].size();
            l.attributes = attrs[i].data();
            buffers.push_back(l);
        }
        WGPUShaderModule vm = make_module(src.vs);
        WGPUShaderModule fm = src.has_fs ? make_module(src.fs) : nullptr;
        WGPURenderPipelineDescriptor rd = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        rd.label = sv(src.name);
        WGPUPipelineLayout layout = pipeline_layout(*p);
        rd.layout = layout;
        rd.vertex.module = vm;
        rd.vertex.entryPoint = sv(src.vs.entry);
        rd.vertex.bufferCount = buffers.size();
        rd.vertex.buffers = buffers.data();
        switch (desc.topology) {
            case PrimitiveTopology::TriangleList: rd.primitive.topology = WGPUPrimitiveTopology_TriangleList; break;
            case PrimitiveTopology::TriangleStrip: rd.primitive.topology = WGPUPrimitiveTopology_TriangleStrip; break;
            case PrimitiveTopology::LineList: rd.primitive.topology = WGPUPrimitiveTopology_LineList; break;
            case PrimitiveTopology::PointList: rd.primitive.topology = WGPUPrimitiveTopology_PointList; break;
        }
        rd.primitive.frontFace = desc.raster.front == FrontFace::CounterClockwise ? WGPUFrontFace_CCW : WGPUFrontFace_CW;
        rd.primitive.cullMode = desc.raster.cull == CullMode::None ? WGPUCullMode_None : desc.raster.cull == CullMode::Front ? WGPUCullMode_Front : WGPUCullMode_Back;
        WGPUDepthStencilState ds = WGPU_DEPTH_STENCIL_STATE_INIT;
        if (desc.depth_format != Format::Unknown) {
            ds.format = wgpu_format(desc.depth_format);
            ds.depthWriteEnabled = desc.depth.write ? WGPUOptionalBool_True : WGPUOptionalBool_False;
            ds.depthCompare = desc.depth.test ? wgpu_compare(desc.depth.compare) : WGPUCompareFunction_Always;
            if (desc.depth.stencil.enabled) {
                const StencilState& st = desc.depth.stencil;
                ds.stencilFront = WGPUStencilFaceState{wgpu_compare(st.compare), wgpu_stencil(st.fail), wgpu_stencil(st.depth_fail), wgpu_stencil(st.pass)};
                ds.stencilBack = ds.stencilFront;
                ds.stencilReadMask = st.read_mask;
                ds.stencilWriteMask = st.write_mask;
            }
            ds.depthBias = static_cast<std::int32_t>(desc.raster.depth_bias);
            ds.depthBiasSlopeScale = desc.raster.slope_bias;
            rd.depthStencil = &ds;
        }
        rd.multisample.count = desc.samples;
        rd.multisample.alphaToCoverageEnabled = desc.alpha_to_coverage && desc.color_count > 0 && src.has_fs;
        WGPUFragmentState fsd = WGPU_FRAGMENT_STATE_INIT;
        std::array<WGPUColorTargetState, kMaxColorTargets> targets{};
        std::array<WGPUBlendState, kMaxColorTargets> blends{};
        if (src.has_fs) {
            for (std::uint32_t i = 0; i < desc.color_count; ++i) {
                WGPUColorTargetState t = WGPU_COLOR_TARGET_STATE_INIT;
                t.format = wgpu_format(desc.color_formats[i]);
                t.writeMask = desc.blend[i].write_mask & 0xFu;
                if (desc.blend[i].enabled) {
                    const BlendState& b = desc.blend[i];
                    blends[i].color = WGPUBlendComponent{wgpu_blend_op(b.color_op), wgpu_blend(b.src_color), wgpu_blend(b.dst_color)};
                    blends[i].alpha = WGPUBlendComponent{wgpu_blend_op(b.alpha_op), wgpu_blend(b.src_alpha), wgpu_blend(b.dst_alpha)};
                    t.blend = &blends[i];
                }
                targets[i] = t;
            }
            fsd.module = fm;
            fsd.entryPoint = sv(src.fs.entry);
            fsd.targetCount = desc.color_count;
            fsd.targets = targets.data();
            rd.fragment = &fsd;
        }
        p->render = wgpuDeviceCreateRenderPipeline(device_, &rd);
        trace_point("pipeline " + std::string(src.name));
        wgpuPipelineLayoutRelease(layout);
        wgpuShaderModuleRelease(vm);
        if (fm != nullptr) wgpuShaderModuleRelease(fm);
    }
    PipelineHandle create_compute_pipeline(const ComputePipelineDesc& desc) override { return counted_pipeline(make_compute(desc)); }
    PipelineHandle make_compute(const ComputePipelineDesc& desc) {
        CompiledObject counted(desc);
        if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, "create_compute_pipeline: compute shader missing or wrong stage")) return {};
        const std::uint64_t listed = listed_pipeline_key(desc);
        const auto* cs = static_cast<const WgShader*>(desc.compute);
        if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, cs->bindings()));
        WgPipeline p;
        p.compute = true;
        p.key = listed;
        p.declared_textures = declared_parameter_textures(cs->bindings());
        p.decls = cs->decls();
        p.push_bytes = cs->push_bytes();
        if (!prepare_decls(p, desc.name)) return {};
        auto src = std::make_shared<StageSource>(StageSource{cs->code(), cs->entry(), cs->name()});
        auto name = std::make_shared<std::string>(desc.name);
        stats_wg_.pipelines.fetch_add(1, std::memory_order_relaxed);
        count_pipeline_miss();
        const PipelineHandle h{pipelines_.allocate(std::move(p))};
        on_presenter_or_queue([this, h, src, name] {
            WgPipeline* q = pipelines_.get_held(h);
            if (q == nullptr) return;
            make_bind_layouts(*q);
            WGPUShaderModule m = make_module(*src);
            WGPUComputePipelineDescriptor cd = WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
            cd.label = sv(*name);
            WGPUPipelineLayout layout = pipeline_layout(*q);
            cd.layout = layout;
            cd.compute.module = m;
            cd.compute.entryPoint = sv(src->entry);
            q->comp = wgpuDeviceCreateComputePipeline(device_, &cd);
            trace_point("pipeline " + *name);
            wgpuPipelineLayoutRelease(layout);
            wgpuShaderModuleRelease(m);
        });
        return counted.made(h);
    }

    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override {
        if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
        WgQueryPool p;
        p.count = timestamps;
        p.values.assign(timestamps, 0);
        const QueryPoolHandle h{pools_.allocate(std::move(p))};
        on_presenter_or_queue([this, h] {
            WgQueryPool* q = pools_.get_held(h);
            if (q == nullptr || !caps_.timestamps) return;
            WGPUQuerySetDescriptor qd = WGPU_QUERY_SET_DESCRIPTOR_INIT;
            qd.type = WGPUQueryType_Timestamp;
            qd.count = q->count + 1;  // the last query takes the write a pass leaves out
            q->set = wgpuDeviceCreateQuerySet(device_, &qd);
            WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
            bd.size = std::uint64_t{q->count} * 8;
            bd.usage = WGPUBufferUsage_QueryResolve | WGPUBufferUsage_CopySrc;
            q->resolve = wgpuDeviceCreateBuffer(device_, &bd);
            bd.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
            q->read = wgpuDeviceCreateBuffer(device_, &bd);
        });
        return h;
    }
    bool clear_at_creation(TextureHandle h, ResourceState after) override {
        const WgTexture* t = textures_.get(h);
        return check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after);  // WebGPU textures start zeroed
    }

    void destroy(BufferHandle h) override { if (buffers_.retire(h) != nullptr) defer(Deferred{Deferred::Buffer, h}); else (void)check(false, "destroy: buffer handle is not alive"); }
    void destroy(TextureHandle h) override { if (textures_.retire(h) != nullptr) defer(Deferred{Deferred::Texture, h}); else (void)check(false, "destroy: texture handle is not alive"); }
    void destroy(SamplerHandle h) override { if (samplers_.retire(h) != nullptr) defer(Deferred{Deferred::Sampler, h}); else (void)check(false, "destroy: sampler handle is not alive"); }
    void destroy(PipelineHandle h) override { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
    void destroy(QueryPoolHandle h) override { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { const WgBuffer* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { const WgTexture* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { const WgSampler* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_alias_again(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias_again(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return textures_idx_.free_in(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return textures_idx_.rebind(index, bindless_index(to)); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { const WgTexture* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { const WgBuffer* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
    void set_table_sampler(std::uint32_t texture_index, SamplerHandle sampler) override {
        std::lock_guard lock(table_sampler_mutex_);
        if (sampler.valid() && samplers_.alive(sampler)) table_samplers_[texture_index] = sampler;
        else table_samplers_.erase(texture_index);
    }

    void* map(BufferHandle h) override {
        WgBuffer* b = buffers_.get(h);
        if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
        if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
        return b->shadow.data();
    }
    void unmap(BufferHandle) override {}

    // ---- read-back: mapAsync after the submit, the bytes copied into the shadow when the browser answers ----
    ReadbackTicket request_readback(BufferHandle h) override {
        WgBuffer* b = buffers_.get(h);
        if (!check(b != nullptr && b->desc.memory == MemoryKind::Readback, "request_readback: not a live Readback buffer")) return {};
        if (!check(on_presenter(), "request_readback: the WebGPU device reads back on its presenter thread")) return {};
        drain_queued();
        if (b->buffer == nullptr) return {};
        if (!check(b->readback_asked == 0, "request_readback: the buffer's last read-back is not in yet")) return {};
        const std::uint64_t ticket = ++readback_next_;
        b->readback_asked = ticket;
        auto* ctx = new MapContext{callbacks_, h, ticket};
        WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
        info.mode = WGPUCallbackMode_AllowSpontaneous;
        info.callback = on_mapped;
        info.userdata1 = ctx;
        wgpuBufferMapAsync(b->buffer, WGPUMapMode_Read, 0, static_cast<std::size_t>(b->gpu_size), info);
        stats_wg_.readbacks.fetch_add(1, std::memory_order_relaxed);
        return ReadbackTicket{ticket};
    }
    bool readback_ready(ReadbackTicket ticket) const noexcept override {
        std::lock_guard lock(ready_mutex_);
        return ticket.valid() && (ticket.value <= ready_below_ || ready_.contains(ticket.value));
    }
    struct MapContext { std::shared_ptr<Callbacks> callbacks; BufferHandle buffer; std::uint64_t ticket; };
    static void on_mapped(WGPUMapAsyncStatus status, WGPUStringView message, void* user, void*) {
        std::unique_ptr<MapContext> ctx(static_cast<MapContext*>(user));
        std::lock_guard guard(ctx->callbacks->mutex);
        if (!ctx->callbacks->device) return;
        WgDevice& d = *ctx->callbacks->device;
        WgBuffer* b = d.buffers_.get_held(ctx->buffer);
        if (status != WGPUMapAsyncStatus_Success || b == nullptr) {
            if (status != WGPUMapAsyncStatus_CallbackCancelled) core::emit(core::Severity::Error, "rhi", "WebGPU: a read-back failed: " + text(message));
        } else {
            const void* p = wgpuBufferGetConstMappedRange(b->buffer, 0, static_cast<std::size_t>(b->gpu_size));
            if (p != nullptr) std::memcpy(b->shadow.data(), p, b->shadow.size());
            wgpuBufferUnmap(b->buffer);
        }
        if (b != nullptr && b->readback_asked == ctx->ticket) b->readback_asked = 0;
        std::lock_guard lock(d.ready_mutex_);
        d.ready_.insert(ctx->ticket);
        // tickets count up one a mapAsync: the answered run below the first open one leaves the set
        while (d.ready_.erase(d.ready_below_ + 1) != 0) ++d.ready_below_;
        d.stats_wg_.readbacks_done.fetch_add(1, std::memory_order_relaxed);
    }
    void poll_completions() override {
        if (!on_presenter()) return;
        drain_queued();
        if (instance_ != nullptr) wgpuInstanceProcessEvents(instance_);
    }

    // ---- lists and submits ----
    CommandList* create_command_list(QueueType queue, std::string_view name) override {
        auto l = std::make_unique<WgCommandList>(*this, queue, std::string(name));
        CommandList* raw = l.get();
        std::lock_guard lock(lists_mutex_);
        lists_.push_back(std::move(l));
        return raw;
    }
    void destroy_command_list(CommandList* list) override {
        std::lock_guard lock(lists_mutex_);
        for (auto it = lists_.begin(); it != lists_.end(); ++it) if (it->get() == list) { lists_.erase(it); return; }
        (void)check(false, "destroy_command_list: unknown list");
    }
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override {
        if (!check(on_presenter(), "submit: the WebGPU device submits on its presenter thread (manual 08, \"WebGPU device\")")) return completed_[0];
        drain_queued();
        ++submit_count_;
        // every Upload buffer a list reads gets the bytes the CPU wrote, before the commands that read them
        for (CommandList* l : lists)
            for (const BufferHandle h : static_cast<WgCommandList*>(l)->referenced()) {
                WgBuffer* b = buffers_.get_held(h);
                if (b == nullptr || b->buffer == nullptr || b->desc.memory != MemoryKind::Upload || b->uploaded_submit == submit_count_) continue;
                write_buffer(b->buffer, 0, b->shadow.data(), b->shadow.size());
                b->uploaded_submit = submit_count_;
            }
        WGPUCommandEncoderDescriptor ed = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
        Replay r;
        r.encoder = wgpuDeviceCreateCommandEncoder(device_, &ed);
        for (CommandList* l : lists) {
            auto* wl = static_cast<WgCommandList*>(l);
            if (!check(wl->queue() == queue, "submit: a list recorded for another queue")) continue;
            wl->replay(r);
            stats_.draws += wl->draws;
            stats_.dispatches += wl->dispatches;
            stats_.render_encoders += wl->render_passes;
            stats_.compute_encoders += wl->compute_passes;
            ++stats_.command_lists;
        }
        resolve_written_pools(r.encoder);
        flush_ring();
        WGPUCommandBuffer cb = wgpuCommandEncoderFinish(r.encoder, nullptr);
        wgpuQueueSubmit(queue_, 1, &cb);
        wgpuCommandBufferRelease(cb);
        wgpuCommandEncoderRelease(r.encoder);
        for (WGPUBindGroup g : frame_groups_) wgpuBindGroupRelease(g);
        frame_groups_.clear();
        map_written_pools();
        stats_wg_.submits.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t value;
        {
            std::lock_guard lock(frame_mutex_);
            value = ++submitted_[static_cast<int>(queue)];
        }
        auto* ctx = new DoneContext{callbacks_, queue, value};
        WGPUQueueWorkDoneCallbackInfo info = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
        info.mode = WGPUCallbackMode_AllowSpontaneous;
        info.callback = on_done;
        info.userdata1 = ctx;
        wgpuQueueOnSubmittedWorkDone(queue_, info);
        return value;
    }
    struct DoneContext { std::shared_ptr<Callbacks> callbacks; QueueType queue; std::uint64_t value; };
    static void on_done(WGPUQueueWorkDoneStatus, WGPUStringView, void* user, void*) {
        std::unique_ptr<DoneContext> ctx(static_cast<DoneContext*>(user));
        std::lock_guard guard(ctx->callbacks->mutex);
        if (!ctx->callbacks->device) return;
        std::atomic<std::uint64_t>& c = ctx->callbacks->device->completed_[static_cast<int>(ctx->queue)];
        std::uint64_t cur = c.load(std::memory_order_relaxed);
        while (cur < ctx->value && !c.compare_exchange_weak(cur, ctx->value, std::memory_order_release)) {}
    }
    std::uint64_t submitted_value(QueueType queue) const noexcept override {
        if (queue >= QueueType::Count) return 0;
        std::lock_guard lock(frame_mutex_);
        return submitted_[static_cast<int>(queue)];
    }
    std::uint64_t completed_value(QueueType queue) const noexcept override { return completed_[static_cast<int>(queue)].load(std::memory_order_acquire); }
    // the browser answers between two frame callbacks: nothing here waits (manual 08, "WebGPU device")
    void wait(QueueType, std::uint64_t) override { poll_completions(); }
    void queue_wait(QueueType, QueueType, std::uint64_t) override {}
    void wait_idle() override { poll_completions(); }
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override {
        WgQueryPool* p = pools_.get(pool);
        if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
        poll_completions();
        if (!p->have) return false;
        const std::size_t n = std::min(out_ns.size(), p->values.size());
        std::memcpy(out_ns.data(), p->values.data(), n * sizeof(std::uint64_t));
        return true;
    }
    void resolve_written_pools(WGPUCommandEncoder enc) {
        for (const QueryPoolHandle h : written_pools_) {
            WgQueryPool* p = pools_.get_held(h);
            if (p == nullptr || p->set == nullptr || p->mapping.load()) continue;
            wgpuCommandEncoderResolveQuerySet(enc, p->set, 0, p->count, p->resolve, 0);
            wgpuCommandEncoderCopyBufferToBuffer(enc, p->resolve, 0, p->read, 0, std::uint64_t{p->count} * 8);
            p->written = true;
        }
    }
    struct PoolContext { std::shared_ptr<Callbacks> callbacks; QueryPoolHandle pool; };
    void map_written_pools() {
        for (const QueryPoolHandle h : written_pools_) {
            WgQueryPool* p = pools_.get_held(h);
            if (p == nullptr || !p->written || p->mapping.exchange(true)) continue;
            p->written = false;
            WGPUBufferMapCallbackInfo info = WGPU_BUFFER_MAP_CALLBACK_INFO_INIT;
            info.mode = WGPUCallbackMode_AllowSpontaneous;
            info.callback = [](WGPUMapAsyncStatus status, WGPUStringView, void* user, void*) {
                std::unique_ptr<PoolContext> ctx(static_cast<PoolContext*>(user));
                std::lock_guard guard(ctx->callbacks->mutex);
                if (!ctx->callbacks->device) return;
                WgQueryPool* q = ctx->callbacks->device->pools_.get_held(ctx->pool);
                if (q == nullptr) return;
                if (status == WGPUMapAsyncStatus_Success) {
                    const void* m = wgpuBufferGetConstMappedRange(q->read, 0, std::size_t{q->count} * 8);
                    if (m != nullptr) { std::memcpy(q->values.data(), m, std::size_t{q->count} * 8); q->have = true; }
                    wgpuBufferUnmap(q->read);
                }
                q->mapping.store(false);
            };
            info.userdata1 = new PoolContext{callbacks_, h};
            wgpuBufferMapAsync(p->read, WGPUMapMode_Read, 0, std::size_t{p->count} * 8, info);
        }
        written_pools_.clear();
    }

    // ---- the canvas ----
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override {
        if (!check(on_presenter(), "create_swapchain: the WebGPU device presents on its presenter thread")) return {};
        WgSwapchain sc;
        sc.desc = desc;
        sc.selector = desc.surface.layer_or_hwnd != nullptr ? std::string(static_cast<const char*>(desc.surface.layer_or_hwnd)) : std::string(webgpu::kDefaultCanvas);
        WGPUEmscriptenSurfaceSourceCanvasHTMLSelector canvas = WGPU_EMSCRIPTEN_SURFACE_SOURCE_CANVAS_HTML_SELECTOR_INIT;
        canvas.selector = sv(sc.selector);
        WGPUSurfaceDescriptor sd = WGPU_SURFACE_DESCRIPTOR_INIT;
        sd.nextInChain = &canvas.chain;
        sc.surface = wgpuInstanceCreateSurface(instance_, &sd);
        if (!check(sc.surface != nullptr, "create_swapchain: no surface for the canvas " + sc.selector)) return {};
        sc.format = desc.format == Format::RGBA8Unorm ? WGPUTextureFormat_RGBA8Unorm : WGPUTextureFormat_BGRA8Unorm;
        const SwapchainHandle h{swapchains_.allocate(std::move(sc))};
        configure(h, desc.width, desc.height);
        return h;
    }
    void configure(SwapchainHandle h, std::uint32_t w, std::uint32_t hgt) {
        WgSwapchain* sc = swapchains_.get(h);
        if (sc == nullptr) return;
        sc->desc.width = std::max(1u, w);
        sc->desc.height = std::max(1u, hgt);
        WGPUSurfaceConfiguration cfg = WGPU_SURFACE_CONFIGURATION_INIT;
        cfg.device = device_;
        cfg.format = sc->format;
        cfg.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_CopySrc;
        cfg.width = sc->desc.width;
        cfg.height = sc->desc.height;
        cfg.alphaMode = WGPUCompositeAlphaMode_Opaque;
        cfg.presentMode = WGPUPresentMode_Fifo;
        wgpuSurfaceConfigure(sc->surface, &cfg);
        if (!sc->image.valid()) {
            WgTexture t;
            t.desc.width = sc->desc.width;
            t.desc.height = sc->desc.height;
            t.desc.format = sc->format == WGPUTextureFormat_RGBA8Unorm ? Format::RGBA8Unorm : Format::BGRA8Unorm;
            t.desc.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
            t.name = "canvas";
            t.desc.name = t.name;
            t.swapchain = true;
            sc->image = TextureHandle{textures_.allocate(std::move(t))};
        } else if (WgTexture* t = textures_.get(sc->image)) {
            t->desc.width = sc->desc.width;
            t->desc.height = sc->desc.height;
        }
    }
    void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override { if (check(on_presenter(), "resize_swapchain: on the presenter thread")) configure(sc, width, height); }
    void destroy_swapchain(SwapchainHandle h) override {
        WgSwapchain* sc = swapchains_.retire(h);
        if (!check(sc != nullptr, "destroy_swapchain: not alive")) return;
        if (WgTexture* t = textures_.get(sc->image)) { release_views(*t); if (t->texture) wgpuTextureRelease(t->texture); t->texture = nullptr; }
        if (textures_.retire(sc->image) != nullptr) textures_.recycle(sc->image);
        if (sc->surface != nullptr) { wgpuSurfaceUnconfigure(sc->surface); wgpuSurfaceRelease(sc->surface); }
        swapchains_.recycle(h);
    }
    TextureHandle acquire_image(SwapchainHandle h) override {
        WgSwapchain* sc = swapchains_.get(h);
        if (!check(sc != nullptr, "acquire_image: not alive")) return {};
        WgTexture* t = textures_.get(sc->image);
        if (t == nullptr) return {};
        WGPUSurfaceTexture st = WGPU_SURFACE_TEXTURE_INIT;
        wgpuSurfaceGetCurrentTexture(sc->surface, &st);
        release_views(*t);
        if (t->texture != nullptr) wgpuTextureRelease(t->texture);
        t->texture = st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessOptimal || st.status == WGPUSurfaceGetCurrentTextureStatus_SuccessSuboptimal ? st.texture : nullptr;
        return t->texture != nullptr ? sc->image : TextureHandle{};
    }
    // the browser shows the canvas when the presenter's task ends
    void present(SwapchainHandle) override {}
    void pipeline_cache_flush() override {}

    // ---- what the replay needs ----
    WGPUTextureView view_of(WgTexture& t, WGPUTextureViewDimension dim, std::uint32_t mip, std::uint32_t mips, std::uint32_t layer, std::uint32_t layers, bool depth_only = false) {
        const std::uint64_t key = (std::uint64_t{static_cast<std::uint32_t>(dim)} << 56) ^ (std::uint64_t{mip} << 48) ^ (std::uint64_t{mips} << 40) ^ (std::uint64_t{layer} << 20) ^ (std::uint64_t{layers} << 4) ^ (depth_only ? 1u : 0u);
        if (const auto it = t.views.find(key); it != t.views.end()) return it->second;
        if (t.texture == nullptr) return nullptr;
        WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
        vd.dimension = dim;
        vd.baseMipLevel = mip;
        vd.mipLevelCount = mips;
        vd.baseArrayLayer = layer;
        vd.arrayLayerCount = layers;
        vd.aspect = depth_only ? WGPUTextureAspect_DepthOnly : WGPUTextureAspect_All;
        WGPUTextureView v = wgpuTextureCreateView(t.texture, &vd);
        t.views.emplace(key, v);
        return v;
    }
    WGPUTextureView attachment_view(WgTexture& t, std::uint32_t mip, std::uint32_t layer) {
        if (t.swapchain) return view_of(t, WGPUTextureViewDimension_2D, 0, 1, 0, 1);
        return view_of(t, WGPUTextureViewDimension_2D, mip, 1, t.desc.type == TextureType::Texture3D ? 0 : layer, 1);
    }
    WGPUTextureView binding_view(WgTexture& t, WGPUTextureViewDimension dim, const TextureRange& range, bool storage) {
        TextureRange r;
        if (!resolve_range(t.desc, range, r)) return nullptr;
        if (storage) r.mips = 1;
        if (dim == WGPUTextureViewDimension_2D) r.layers = 1;
        if (dim == WGPUTextureViewDimension_Cube) r.layers = 6;
        if (dim == WGPUTextureViewDimension_3D) { r.layer = 0; r.layers = 1; }
        return view_of(t, dim, r.mip, r.mips, r.layer, r.layers, format_is_depth(t.desc.format));
    }
    WGPUTextureView default_view(WGPUTextureViewDimension dim, WGPUTextureSampleType sample) {
        const std::uint32_t key = static_cast<std::uint32_t>(dim) * 16 + static_cast<std::uint32_t>(sample);
        if (const auto it = default_views_.find(key); it != default_views_.end()) return it->second;
        WGPUTextureDescriptor td = WGPU_TEXTURE_DESCRIPTOR_INIT;
        td.size = WGPUExtent3D{1, 1, dim == WGPUTextureViewDimension_Cube || dim == WGPUTextureViewDimension_CubeArray ? 6u : 1u};
        td.dimension = dim == WGPUTextureViewDimension_3D ? WGPUTextureDimension_3D : WGPUTextureDimension_2D;
        td.format = sample == WGPUTextureSampleType_Depth ? WGPUTextureFormat_Depth32Float : sample == WGPUTextureSampleType_Uint ? WGPUTextureFormat_RGBA8Uint : sample == WGPUTextureSampleType_Sint ? WGPUTextureFormat_RGBA8Sint : WGPUTextureFormat_RGBA8Unorm;
        td.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        WGPUTexture tex = wgpuDeviceCreateTexture(device_, &td);
        default_textures_.push_back(tex);
        if (sample == WGPUTextureSampleType_Float || sample == WGPUTextureSampleType_UnfilterableFloat) {
            const std::uint8_t white[24] = {255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255};
            for (std::uint32_t layer = 0; layer < td.size.depthOrArrayLayers; ++layer) {
                WGPUTexelCopyTextureInfo dst = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
                dst.texture = tex;
                dst.origin = WGPUOrigin3D{0, 0, layer};
                WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
                layout.bytesPerRow = 4;
                layout.rowsPerImage = 1;
                const WGPUExtent3D extent{1, 1, 1};
                wgpuQueueWriteTexture(queue_, &dst, white, 4, &layout, &extent);
            }
        }
        WGPUTextureViewDescriptor vd = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
        vd.dimension = dim;
        WGPUTextureView v = wgpuTextureCreateView(tex, &vd);
        default_views_.emplace(key, v);
        return v;
    }
    WGPUSampler sampler_for(const WgTexture& t, std::uint32_t index) {
        if (index != kInvalidBindless) {
            std::lock_guard lock(table_sampler_mutex_);
            if (const auto it = table_samplers_.find(index); it != table_samplers_.end())
                if (const WgSampler* s = samplers_.get(it->second); s != nullptr && s->sampler != nullptr && !s->desc.compare) return s->sampler;
        }
        (void)t;
        return default_sampler_;
    }
    // a pass texture's sampler <name>S: the one set_table_sampler gave the texture bound as <name>, as its unit would have had
    WGPUSampler named_sampler(const Replay& r, const WgPipeline& p, const Decl& d) {
        if (!pass_texture(d.name) || !d.name.ends_with('S')) return default_sampler_;
        const std::string_view texture(d.name.data(), d.name.size() - 1);
        for (const Decl& t : p.decls) {
            if (t.group != 0 || t.kind != DeclKind::Texture || t.name != texture || t.binding >= r.textures.size()) continue;
            if (WgTexture* bound = textures_.get_held(r.textures[t.binding].texture); bound != nullptr && bound->texture != nullptr) return sampler_for(*bound, bound->bindless);
        }
        return default_sampler_;
    }
    WgTexture* table_texture(std::uint32_t index) {
        std::uint64_t entry = 0;
        if (!textures_idx_.read(index, &entry) || entry == 0) return nullptr;
        return textures_.get_held(Handle{static_cast<std::uint32_t>(entry), static_cast<std::uint32_t>(entry >> 32)});
    }
    void declared_indices(const WgTexture& t, std::uint32_t window, std::vector<std::uint32_t>& out) const {
        out.clear();
        if (t.bindless == kInvalidBindless) return;
        const std::uint32_t entry = slot_map_index(t.bindless);
        if (entry < kGlobalHandles || (entry < kSlotMapEntries && gles::slot_window(t.bindless) == window)) out.push_back(t.bindless);
        textures_idx_.global_aliases(t.bindless, out);
    }
    // per-draw uniform bytes (push block, slot map), 256-byte aligned in segments of the submit's uniform ring
    struct RingSegment { WGPUBuffer buffer = nullptr; std::vector<std::uint8_t> bytes; std::uint64_t used = 0; };
    static constexpr std::uint64_t kRingSegment = 1u << 20;
    std::pair<WGPUBuffer, std::uint64_t> ring_put(const void* data, std::uint32_t size) {
        if (ring_live_ == 0 || align_up(ring_[ring_live_ - 1].used, kUniformAlign) + size > kRingSegment) {
            if (ring_live_ == ring_.size()) {
                RingSegment seg;
                WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
                bd.size = kRingSegment;
                bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
                bd.label = sv("webgpu-uniform-ring");
                seg.buffer = wgpuDeviceCreateBuffer(device_, &bd);
                seg.bytes.assign(static_cast<std::size_t>(kRingSegment), 0);
                ring_.push_back(std::move(seg));
            }
            ring_[ring_live_++].used = 0;
        }
        RingSegment& seg = ring_[ring_live_ - 1];
        const std::uint64_t at = align_up(seg.used, kUniformAlign);
        std::memcpy(seg.bytes.data() + at, data, size);
        seg.used = at + size;
        return {seg.buffer, at};
    }
    // the pass trace: a line when a pass or a pipeline is sent and one when the browser has run it
    void trace_point(std::string what) {
        if (!start_state().pass_trace.load(std::memory_order_relaxed)) return;
        core::emit(core::Severity::Info, "rhi", "WebGPU sent: " + what);
        WGPUQueueWorkDoneCallbackInfo info = WGPU_QUEUE_WORK_DONE_CALLBACK_INFO_INIT;
        info.mode = WGPUCallbackMode_AllowSpontaneous;
        info.callback = [](WGPUQueueWorkDoneStatus, WGPUStringView, void* user, void*) {
            const std::unique_ptr<std::string> name(static_cast<std::string*>(user));
            core::emit(core::Severity::Info, "rhi", "WebGPU done: " + *name);
        };
        info.userdata1 = new std::string(std::move(what));
        wgpuQueueOnSubmittedWorkDone(queue_, info);
    }
    // under the trace each pass is a submit of its own
    void trace_pass(Replay& r) {
        if (!start_state().pass_trace.load(std::memory_order_relaxed)) return;
        flush_ring();
        WGPUCommandBuffer cb = wgpuCommandEncoderFinish(r.encoder, nullptr);
        wgpuQueueSubmit(queue_, 1, &cb);
        wgpuCommandBufferRelease(cb);
        wgpuCommandEncoderRelease(r.encoder);
        WGPUCommandEncoderDescriptor ed = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
        r.encoder = wgpuDeviceCreateCommandEncoder(device_, &ed);
        trace_point("pass " + r.marker);
    }
    void flush_ring() {
        for (std::size_t i = 0; i < ring_live_; ++i) write_buffer(ring_[i].buffer, 0, ring_[i].bytes.data(), static_cast<std::size_t>(align_up(ring_[i].used, 4)));
        ring_live_ = 0;
    }

    bool bind_for_draw(Replay& r, bool compute);
    void note_pool(QueryPoolHandle h) { if (std::find(written_pools_.begin(), written_pools_.end(), h) == written_pools_.end()) written_pools_.push_back(h); }

    Pool<WgBuffer> buffers_;
    Pool<WgTexture> textures_;
    Pool<WgSampler> samplers_;
    Pool<WgPipeline> pipelines_;
    Pool<WgQueryPool> pools_;
    Pool<WgSwapchain> swapchains_;
    BindlessTable textures_idx_, buffers_idx_;
    IndexAllocator samplers_idx_;
    WGPUDevice device_ = nullptr;
    WGPUInstance instance_ = nullptr;
    WGPUQueue queue_ = nullptr;
    WGPULimits limits_ = WGPU_LIMITS_INIT;
    WGPUSampler default_sampler_ = nullptr, compare_sampler_ = nullptr;
    WGPUBuffer dummy_buffer_ = nullptr;
    std::vector<WGPUBindGroup> frame_groups_;
    struct WgStats { std::atomic<std::uint64_t> submits{0}, bind_groups{0}, pipelines{0}, readbacks{0}, readbacks_done{0}, queued_calls{0}, draws_skipped{0}; };
    WgStats stats_wg_;
    bool chk(bool ok, std::string_view what) const { return check(ok, what); }

protected:
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const WgPipeline* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void release_deferred(const Deferred& d) override {
        switch (d.kind) {
            case Deferred::Buffer: buffers_.recycle_with(d.handle, [&](WgBuffer& b) { buffers_idx_.release(b.bindless); if (b.buffer) { wgpuBufferDestroy(b.buffer); wgpuBufferRelease(b.buffer); } }); break;
            case Deferred::Texture: textures_.recycle_with(d.handle, [&](WgTexture& t) { textures_idx_.release(t.bindless); release_views(t); if (t.texture && !t.swapchain) { wgpuTextureDestroy(t.texture); wgpuTextureRelease(t.texture); } }); break;
            case Deferred::Sampler: samplers_.recycle_with(d.handle, [&](WgSampler& s) { samplers_idx_.release(s.bindless); if (s.sampler) wgpuSamplerRelease(s.sampler); }); break;
            case Deferred::Pipeline: pipelines_.recycle_with(d.handle, [&](WgPipeline& p) {
                if (p.render) wgpuRenderPipelineRelease(p.render);
                if (p.comp) wgpuComputePipelineRelease(p.comp);
                for (WGPUBindGroupLayout l : p.layouts) wgpuBindGroupLayoutRelease(l);
            }); break;
            case Deferred::QueryPool: pools_.recycle_with(d.handle, [&](WgQueryPool& p) {
                if (p.set) wgpuQuerySetRelease(p.set);
                if (p.resolve) { wgpuBufferDestroy(p.resolve); wgpuBufferRelease(p.resolve); }
                if (p.read) { wgpuBufferDestroy(p.read); wgpuBufferRelease(p.read); }
            }); break;
            case Deferred::Backend: break;
        }
    }

private:
    void release_views(WgTexture& t) { for (auto& [k, v] : t.views) wgpuTextureViewRelease(v); t.views.clear(); }
    void make_defaults() {
        SamplerDesc sd;
        sd.min = sd.mag = sd.mip = Filter::Linear;
        default_sampler_ = make_sampler(sd);
        sd.compare = true;
        compare_sampler_ = make_sampler(sd);
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.size = 256;
        bd.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
        bd.label = sv("webgpu-unbound");
        dummy_buffer_ = wgpuDeviceCreateBuffer(device_, &bd);
    }

    std::shared_ptr<Callbacks> callbacks_ = std::make_shared<Callbacks>();
    Capabilities caps_;
    std::unordered_set<std::uint32_t> features_;
    std::thread::id presenter_;
    std::mutex queued_mutex_;
    std::vector<std::function<void()>> queued_;
    std::mutex lists_mutex_;
    std::vector<std::unique_ptr<WgCommandList>> lists_;
    std::atomic<std::uint64_t> completed_[static_cast<int>(QueueType::Count)] = {};
    std::uint64_t submit_count_ = 0, readback_next_ = 0;
    mutable std::mutex ready_mutex_;
    std::unordered_set<std::uint64_t> ready_;
    std::uint64_t ready_below_ = 0;  // every ticket up to it has been answered
    std::mutex table_sampler_mutex_;
    std::unordered_map<std::uint32_t, SamplerHandle> table_samplers_;
    std::vector<RingSegment> ring_;
    std::size_t ring_live_ = 0;
    std::unordered_map<std::uint32_t, WGPUTextureView> default_views_;
    std::vector<WGPUTexture> default_textures_;
    std::vector<QueryPoolHandle> written_pools_;
    std::vector<std::uint64_t> texture_entries_ = std::vector<std::uint64_t>(kBindlessTableTextures, 0);
    friend class WgCommandList;
    friend webgpu::Stats webgpu_stats_of(const WgDevice&) noexcept;
};

// The bind groups of the draw or dispatch about to run: parameters in group 0, the slot map and units in group 1.
bool WgDevice::bind_for_draw(Replay& r, bool compute) {
    WgPipeline* p = r.pipeline;
    if (p == nullptr || (compute ? p->comp == nullptr : p->render == nullptr)) return false;
    if (r.slots.refused()) { stats_wg_.draws_skipped.fetch_add(1, std::memory_order_relaxed); return false; }
    std::uint32_t placed_map[kSlotMapEntries] = {};
    struct Unit { WGPUTextureView view = nullptr; WGPUSampler sampler = nullptr; };
    std::array<std::array<Unit, 16>, kSlotTypeCount> units{};
    if (p->slot_map || p->units[0] + p->units[1] + p->units[2] + p->units[3] > 0) {
        std::uint32_t next[kSlotTypeCount] = {}, wanted[kSlotTypeCount] = {}, declared_reads[kSlotTypeCount] = {};
        std::array<const WgTexture*, kSlotTypeCount> left_out{};
        std::array<std::uint32_t, kSlotTypeCount> left_out_entry{};
        const auto type_of = [](const TextureDesc& d) { return d.type == TextureType::TextureCube ? 1u : d.type == TextureType::Texture2DArray ? 2u : d.type == TextureType::Texture3D ? 3u : 0u; };
        const auto dim_of = [](std::uint32_t type) { return type == 1 ? WGPUTextureViewDimension_Cube : type == 2 ? WGPUTextureViewDimension_2DArray : type == 3 ? WGPUTextureViewDimension_3D : WGPUTextureViewDimension_2D; };
        // a type the pipeline has no units of is one its entries do not read: its textures want none
        const auto place = [&](WgTexture& t, std::uint32_t index, std::uint32_t entry) {
            const std::uint32_t type = type_of(t.desc);
            if (p->units[type] == 0 || t.desc.samples > 1 || entry >= kSlotMapEntries || placed_map[entry] != 0) return;  // samples are read by name alone
            ++wanted[type];
            if (next[type] >= p->units[type]) {
                if (left_out[type] == nullptr && entry >= kGlobalHandles) { left_out[type] = &t; left_out_entry[type] = entry - kGlobalHandles; }
                return;
            }
            const std::uint32_t ordinal = next[type]++;
            units[type][ordinal] = Unit{binding_view(t, dim_of(type), TextureRange{}, false), sampler_for(t, index)};
            placed_map[entry] = slot_map_entry(ordinal);
        };
        // a pass texture the draw binds by name takes no unit: its reads are the declared texture's
        std::vector<TextureHandle> named;
        for (const Decl& d : p->decls)
            if (d.group == 0 && d.kind == DeclKind::Texture && pass_texture(d.name) && d.binding < r.textures.size() && r.textures[d.binding].texture.valid()) named.push_back(r.textures[d.binding].texture);
        std::vector<std::uint32_t> declared;
        for (const TextureHandle h : r.uses) {
            if (std::find(named.begin(), named.end(), h) != named.end()) continue;
            WgTexture* t = textures_.get_held(h);
            if (t == nullptr || t->texture == nullptr) continue;
            declared_indices(*t, r.window, declared);
            for (const std::uint32_t index : declared) place(*t, index, slot_map_index(index));
        }
        std::copy(std::begin(wanted), std::end(wanted), std::begin(declared_reads));
        const std::uint32_t first = textures_idx_.window_base(r.window);
        for (std::uint32_t o = 0; o < kWindowSlots; ++o) {
            WgTexture* t = table_texture(first + o);
            if (t == nullptr || t->texture == nullptr) continue;
            place(*t, first + o, kGlobalHandles + o);
        }
        static constexpr std::string_view kTypeNames[kSlotTypeCount] = {"2D", "cube", "2D array", "3D"};
        for (std::uint32_t type = 0; type < kSlotTypeCount; ++type) {
            if (wanted[type] <= p->units[type]) continue;
            stats_wg_.draws_skipped.fetch_add(1, std::memory_order_relaxed);
            if (p->reported_overflow) return false;
            p->reported_overflow = true;
            const std::string what = std::string(compute ? "a dispatch" : "a draw") + " with the pipeline " + (p->name.empty() ? std::string("(unnamed)") : p->name) + " in " + (r.pass.empty() ? std::string("a pass") : "the pass " + r.pass);
            const std::string tn(kTypeNames[type]), units_text = std::to_string(p->units[type]) + " " + tn + " units (manual 08, \"WebGPU device\")";
            if (declared_reads[type] > p->units[type])
                core::emit(core::Severity::Error, "rhi", "WebGPU: " + what + ": " + std::to_string(declared_reads[type]) + " " + tn + " textures declared with use_resources, the pipeline has " + units_text);
            else
                core::emit(core::Severity::Error, "rhi", "WebGPU: " + what + ": the texture " + (left_out[type] != nullptr ? std::string(left_out[type]->desc.name) : std::string("(unnamed)")) + " (window " + std::to_string(r.window) + ", entry " +
                                                             std::to_string(left_out_entry[type]) + ") has no " + tn + " unit: " + std::to_string(wanted[type]) + " " + tn + " textures for the pass and its window, the pipeline has " + units_text);
            return false;
        }
    }
    std::pair<WGPUBuffer, std::uint64_t> push_at{}, map_at{};
    bool push_put = false, map_put = false;
    for (std::uint32_t g = 0; g < p->layouts.size(); ++g) {
        std::vector<WGPUBindGroupEntry> entries;
        for (const Decl& d : p->decls) {
            if (d.group != g) continue;
            WGPUBindGroupEntry e = WGPU_BIND_GROUP_ENTRY_INIT;
            e.binding = d.binding;
            if (g == kTableGroup && d.binding == kSlotMapBinding) {
                if (!map_put) { map_at = ring_put(placed_map, sizeof placed_map); map_put = true; }
                e.buffer = map_at.first; e.offset = map_at.second; e.size = sizeof placed_map;
            } else if (g == kTableGroup && (d.kind == DeclKind::Texture || d.kind == DeclKind::Sampler)) {
                std::uint32_t type = 0;
                for (std::uint32_t t = 0; t < kSlotTypeCount; ++t) if (d.binding >= kUnitBase[t] && d.binding < kUnitBase[t] + 32) type = t;
                const std::uint32_t unit = (d.binding - kUnitBase[type]) / 2;
                const Unit& u = units[type][std::min(unit, 15u)];
                if (d.kind == DeclKind::Texture) e.textureView = u.view != nullptr ? u.view : default_view(d.dim, d.sample);
                else e.sampler = u.sampler != nullptr ? u.sampler : default_sampler_;
            } else if (d.push) {
                if (!push_put) { push_at = ring_put(r.push.data(), static_cast<std::uint32_t>(align_up(std::max(16u, p->push_bytes), 16))); push_put = true; }
                e.buffer = push_at.first; e.offset = push_at.second; e.size = align_up(std::max(16u, p->push_bytes), 16);
            } else if (d.kind == DeclKind::Uniform || d.kind == DeclKind::Storage || d.kind == DeclKind::StorageRead) {
                const Replay::Bound& bound = d.binding < r.buffers.size() ? r.buffers[d.binding] : Replay::Bound{};
                WgBuffer* b = buffers_.get_held(bound.buffer);
                if (b != nullptr && b->buffer != nullptr) { e.buffer = b->buffer; e.offset = bound.offset; e.size = b->gpu_size - bound.offset; }
                else { e.buffer = dummy_buffer_; e.size = 256; }
                e.size = std::min<std::uint64_t>(e.size, d.kind == DeclKind::Uniform ? limits_.maxUniformBufferBindingSize : limits_.maxStorageBufferBindingSize);
            } else if (d.kind == DeclKind::Texture || d.kind == DeclKind::StorageTexture) {
                const Replay::Tex& bound = d.binding < r.textures.size() ? r.textures[d.binding] : Replay::Tex{};
                WgTexture* t = textures_.get_held(bound.texture);
                e.textureView = t != nullptr && t->texture != nullptr ? binding_view(*t, d.dim, bound.range, d.kind == DeclKind::StorageTexture) : nullptr;
                if (e.textureView == nullptr) {
                    if (d.kind == DeclKind::StorageTexture) { core::emit(core::Severity::Error, "rhi", "WebGPU: a dispatch or draw writes a storage texture no set_parameter_texture bound"); return false; }
                    e.textureView = default_view(d.dim, d.sample);
                }
            } else if (d.kind == DeclKind::Sampler) e.sampler = named_sampler(r, *p, d);
            else if (d.kind == DeclKind::SamplerCompare) e.sampler = compare_sampler_;
            entries.push_back(e);
        }
        WGPUBindGroupDescriptor bd = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        bd.layout = p->layouts[g];
        bd.entryCount = entries.size();
        bd.entries = entries.data();
        WGPUBindGroup group = wgpuDeviceCreateBindGroup(device_, &bd);
        frame_groups_.push_back(group);
        stats_wg_.bind_groups.fetch_add(1, std::memory_order_relaxed);
        if (compute) wgpuComputePassEncoderSetBindGroup(r.compute, g, group, 0, nullptr);
        else wgpuRenderPassEncoderSetBindGroup(r.render, g, group, 0, nullptr);
    }
    return true;
}

webgpu::Stats webgpu_stats_of(const WgDevice& d) noexcept {
    webgpu::Stats s;
    s.submits = d.stats_wg_.submits.load();
    s.bind_groups = d.stats_wg_.bind_groups.load();
    s.pipelines = d.stats_wg_.pipelines.load();
    s.readbacks = d.stats_wg_.readbacks.load();
    s.readbacks_done = d.stats_wg_.readbacks_done.load();
    s.queued_calls = d.stats_wg_.queued_calls.load();
    s.draws_skipped = d.stats_wg_.draws_skipped.load();
    s.uncaptured_errors = start_state().uncaptured.load();
    return s;
}

// ---- the list: commands recorded on any thread, replayed by submit on the presenter ----
bool WgCommandList::check(bool ok, std::string_view what) const { return device_.chk(ok, what); }
void WgCommandList::end() {
    (void)check(recording_, "end: list is not recording");
    (void)check(!in_render_ && !in_compute_, "end: a pass is still open");
    recording_ = false;
}
void WgCommandList::use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle>) {
    const bool open = in_render_ || in_compute_;
    std::vector<TextureHandle>& uses = open ? pass_uses_ : pending_uses_;
    const std::size_t before = uses.size();
    for (const TextureHandle t : textures)
        if (std::find(uses.begin(), uses.end(), t) == uses.end()) uses.push_back(t);
    if (!open || uses.size() == before) return;
    ops_.push_back([list = uses](WgDevice&, Replay& r) { r.uses = list; });
}
void WgCommandList::open_pass_uses() {
    pass_uses_.swap(pending_uses_);
    pending_uses_.clear();
    ops_.push_back([list = pass_uses_](WgDevice&, Replay& r) { r.uses = list; });
}
void WgCommandList::close_pass_uses() {
    pass_uses_.clear();
    ops_.push_back([](WgDevice&, Replay& r) { r.uses.clear(); });
}
void WgCommandList::begin_render_pass(const RenderPassDesc& desc) {
    if (!check(recording_ && !in_render_ && !in_compute_, "begin_render_pass: not recording or a pass is open")) return;
    if (!check(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
    in_render_ = true;
    ++render_passes;
    open_pass_uses();
    ops_.push_back([n = std::string(desc.name)](WgDevice&, Replay& r) { r.pass = n; });
    RenderPassDesc copy = desc;
    copy.name = {};
    ops_.push_back([copy](WgDevice& d, Replay& r) {
        std::array<WGPURenderPassColorAttachment, kMaxColorTargets> colors{};
        for (std::uint32_t i = 0; i < copy.color_count; ++i) {
            WGPURenderPassColorAttachment a = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
            WgTexture* t = d.textures_.get_held(copy.colors[i].texture);
            if (t != nullptr) a.view = d.attachment_view(*t, copy.colors[i].mip, copy.colors[i].layer);
            if (t != nullptr && t->desc.type == TextureType::Texture3D) a.depthSlice = copy.colors[i].layer;
            if (WgTexture* res = d.textures_.get_held(copy.colors[i].resolve)) a.resolveTarget = d.attachment_view(*res, 0, 0);
            a.loadOp = copy.colors[i].load == LoadOp::Load ? WGPULoadOp_Load : WGPULoadOp_Clear;
            a.storeOp = copy.colors[i].store == StoreOp::Store ? WGPUStoreOp_Store : WGPUStoreOp_Discard;
            a.clearValue = WGPUColor{static_cast<double>(copy.colors[i].clear[0]), static_cast<double>(copy.colors[i].clear[1]), static_cast<double>(copy.colors[i].clear[2]), static_cast<double>(copy.colors[i].clear[3])};
            colors[i] = a;
        }
        WGPURenderPassDescriptor rp = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        rp.colorAttachmentCount = copy.color_count;
        rp.colorAttachments = colors.data();
        WGPURenderPassDepthStencilAttachment ds = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
        if (WgTexture* t = d.textures_.get_held(copy.depth.texture)) {
            ds.view = d.attachment_view(*t, 0, 0);
            ds.depthLoadOp = copy.depth.load == LoadOp::Load ? WGPULoadOp_Load : WGPULoadOp_Clear;
            ds.depthStoreOp = copy.depth.store == StoreOp::Store ? WGPUStoreOp_Store : WGPUStoreOp_Discard;
            ds.depthClearValue = copy.depth.clear_depth;
            if (t->desc.format == Format::D32FloatS8) {
                ds.stencilLoadOp = ds.depthLoadOp;
                ds.stencilStoreOp = ds.depthStoreOp;
                ds.stencilClearValue = copy.depth.clear_stencil;
            }
            rp.depthStencilAttachment = &ds;
        }
        WGPUPassTimestampWrites tw = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        if (WgQueryPool* q = d.pools_.get_held(copy.timestamps); q != nullptr && q->set != nullptr && (copy.timestamp_begin < q->count || copy.timestamp_end < q->count)) {
            tw.querySet = q->set;
            tw.beginningOfPassWriteIndex = std::min(copy.timestamp_begin, q->count);
            tw.endOfPassWriteIndex = std::min(copy.timestamp_end, q->count);
            rp.timestampWrites = &tw;
            d.note_pool(copy.timestamps);
        }
        r.render = wgpuCommandEncoderBeginRenderPass(r.encoder, &rp);
        r.pipeline = nullptr;
    });
}
void WgCommandList::end_render_pass() {
    if (!check(in_render_, "end_render_pass without begin")) return;
    in_render_ = false;
    close_pass_uses();
    ops_.push_back([](WgDevice& d, Replay& r) { wgpuRenderPassEncoderEnd(r.render); wgpuRenderPassEncoderRelease(r.render); r.render = nullptr; r.pipeline = nullptr; d.trace_pass(r); });
}
void WgCommandList::set_pipeline(PipelineHandle pipeline) {
    if (!check(device_.pipelines_.alive(pipeline), "set_pipeline: pipeline is not alive")) return;
    ops_.push_back([pipeline](WgDevice& d, Replay& r) {
        WgPipeline* p = d.pipelines_.get_held(pipeline);
        r.pipeline = p;
        r.slots.reset();
        if (p == nullptr) return;
        if (p->compute && r.compute != nullptr && p->comp != nullptr) wgpuComputePassEncoderSetPipeline(r.compute, p->comp);
        else if (!p->compute && r.render != nullptr && p->render != nullptr) wgpuRenderPassEncoderSetPipeline(r.render, p->render);
    });
}
void WgCommandList::set_viewport(const Viewport& vp) {
    ops_.push_back([vp](WgDevice&, Replay& r) { if (r.render) wgpuRenderPassEncoderSetViewport(r.render, vp.x, vp.y, vp.width, vp.height, vp.min_depth, vp.max_depth); });
}
void WgCommandList::set_scissor(const Rect& rect) {
    ops_.push_back([rect](WgDevice&, Replay& r) {
        if (r.render) wgpuRenderPassEncoderSetScissorRect(r.render, static_cast<std::uint32_t>(std::max(0, rect.x)), static_cast<std::uint32_t>(std::max(0, rect.y)), rect.width, rect.height);
    });
}
void WgCommandList::set_stencil_reference(std::uint8_t ref) {
    ops_.push_back([ref](WgDevice&, Replay& r) { if (r.render) wgpuRenderPassEncoderSetStencilReference(r.render, ref); });
}
void WgCommandList::set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    touch(buffer);
    ops_.push_back([slot, buffer, offset](WgDevice& d, Replay& r) {
        WgBuffer* b = d.buffers_.get_held(buffer);
        if (r.render && b != nullptr && b->buffer != nullptr) wgpuRenderPassEncoderSetVertexBuffer(r.render, slot, b->buffer, offset, b->gpu_size - offset);
    });
}
void WgCommandList::set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) {
    touch(buffer);
    ops_.push_back([buffer, type, offset](WgDevice& d, Replay& r) {
        WgBuffer* b = d.buffers_.get_held(buffer);
        if (r.render && b != nullptr && b->buffer != nullptr) wgpuRenderPassEncoderSetIndexBuffer(r.render, b->buffer, type == IndexType::UInt16 ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32, offset, b->gpu_size - offset);
    });
}
void WgCommandList::push_constants(std::span<const std::uint8_t> data) {
    if (!check(data.size() <= kMaxPushConstantBytes, "push_constants: more than kMaxPushConstantBytes")) return;
    std::array<std::uint8_t, kMaxPushConstantBytes> bytes{};
    std::memcpy(bytes.data(), data.data(), data.size());
    const std::uint32_t size = static_cast<std::uint32_t>(data.size());
    ops_.push_back([bytes, size](WgDevice&, Replay& r) { r.push = bytes; r.push_size = size; });
}
void WgCommandList::set_parameter_buffer(BindingKind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    if (slot == kNoParameterSlot) return;
    if (!check(slot < kParameterSlotLimit, "set_parameter_buffer: slot out of range")) return;
    touch(buffer);
    ops_.push_back([slot, buffer, offset](WgDevice&, Replay& r) { r.buffers[slot] = Replay::Bound{buffer, offset}; });
}
void WgCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    if (!check(slot < kParameterTextureSlotLimit, "set_parameter_texture: slot out of range")) return;
    ops_.push_back([slot, texture, range, kind](WgDevice& d, Replay& r) {
        const WgTexture* t = d.textures_.get_held(texture);
        TextureRange resolved;
        if (r.pipeline != nullptr && t != nullptr && resolve_range(t->desc, range, resolved) &&
            !r.slots.texture(kind, slot, d.check_texture_kind(r.pipeline->name, r.pipeline->declared_textures, kind, slot, t->desc, resolved))) return;
        r.textures[slot] = Replay::Tex{texture, range, kind};
    });
}
void WgCommandList::set_bindless_window(std::uint32_t textures, std::uint32_t) {
    ops_.push_back([textures](WgDevice&, Replay& r) { r.window = textures; });
}
void WgCommandList::draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (!check(in_render_, "draw: no render pass")) return;
    ++draws;
    ops_.push_back([=](WgDevice& d, Replay& r) { if (d.bind_for_draw(r, false)) wgpuRenderPassEncoderDraw(r.render, vertices, instances, first_vertex, first_instance); });
}
void WgCommandList::draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (!check(in_render_, "draw_indexed: no render pass")) return;
    ++draws;
    ops_.push_back([=](WgDevice& d, Replay& r) { if (d.bind_for_draw(r, false)) wgpuRenderPassEncoderDrawIndexed(r.render, indices, instances, first_index, vertex_offset, first_instance); });
}
void WgCommandList::draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    if (!check(in_render_, "draw_indirect: no render pass")) return;
    touch(args);
    draws += count;
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgBuffer* b = d.buffers_.get_held(args);
        if (b == nullptr || b->buffer == nullptr || !d.bind_for_draw(r, false)) return;
        for (std::uint32_t i = 0; i < count; ++i) wgpuRenderPassEncoderDrawIndirect(r.render, b->buffer, offset + std::uint64_t{i} * (stride == 0 ? 16u : stride));
    });
}
void WgCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    if (!check(in_render_, "draw_indexed_indirect: no render pass")) return;
    touch(args);
    draws += count;
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgBuffer* b = d.buffers_.get_held(args);
        if (b == nullptr || b->buffer == nullptr || !d.bind_for_draw(r, false)) return;
        for (std::uint32_t i = 0; i < count; ++i) wgpuRenderPassEncoderDrawIndexedIndirect(r.render, b->buffer, offset + std::uint64_t{i} * (stride == 0 ? 20u : stride));
    });
}
void WgCommandList::draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) {
    (void)check(false, "draw_indexed_indirect_count: WebGPU has no draw with a count (Capabilities::draw_count)");
}
void WgCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    if (!check(recording_ && !in_render_ && !in_compute_, "begin_compute_pass: not recording or a pass is open")) return;
    in_compute_ = true;
    ++compute_passes;
    open_pass_uses();
    ops_.push_back([n = std::string(desc.name)](WgDevice&, Replay& r) { r.pass = n; });
    const QueryPoolHandle pool = desc.timestamps;
    const std::uint32_t b = desc.timestamp_begin, e = desc.timestamp_end;
    ops_.push_back([pool, b, e](WgDevice& d, Replay& r) {
        WGPUComputePassDescriptor cp = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        WGPUPassTimestampWrites tw = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        if (WgQueryPool* q = d.pools_.get_held(pool); q != nullptr && q->set != nullptr && (b < q->count || e < q->count)) {
            tw.querySet = q->set;
            tw.beginningOfPassWriteIndex = std::min(b, q->count);
            tw.endOfPassWriteIndex = std::min(e, q->count);
            cp.timestampWrites = &tw;
            d.note_pool(pool);
        }
        r.compute = wgpuCommandEncoderBeginComputePass(r.encoder, &cp);
        r.pipeline = nullptr;
    });
}
void WgCommandList::end_compute_pass() {
    if (!check(in_compute_, "end_compute_pass without begin")) return;
    in_compute_ = false;
    close_pass_uses();
    ops_.push_back([](WgDevice& d, Replay& r) { wgpuComputePassEncoderEnd(r.compute); wgpuComputePassEncoderRelease(r.compute); r.compute = nullptr; r.pipeline = nullptr; d.trace_pass(r); });
}
void WgCommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (!check(in_compute_, "dispatch: no compute pass")) return;
    ++dispatches;
    ops_.push_back([=](WgDevice& d, Replay& r) { if (d.bind_for_draw(r, true)) wgpuComputePassEncoderDispatchWorkgroups(r.compute, x, y, z); });
}
void WgCommandList::dispatch_indirect(BufferHandle args, std::uint64_t offset) {
    if (!check(in_compute_, "dispatch_indirect: no compute pass")) return;
    touch(args);
    ++dispatches;
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgBuffer* b = d.buffers_.get_held(args);
        if (b != nullptr && b->buffer != nullptr && d.bind_for_draw(r, true)) wgpuComputePassEncoderDispatchWorkgroupsIndirect(r.compute, b->buffer, offset);
    });
}
void WgCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    if (!check(!in_render_ && !in_compute_, "copy_buffer inside a pass")) return;
    if (!check(so % 4 == 0 && doff % 4 == 0 && size % 4 == 0, "copy_buffer: WebGPU copies offsets and sizes in multiples of 4 bytes")) return;
    touch(src);
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgBuffer* s = d.buffers_.get_held(src);
        WgBuffer* t = d.buffers_.get_held(dst);
        if (s != nullptr && t != nullptr && s->buffer != nullptr && t->buffer != nullptr) wgpuCommandEncoderCopyBufferToBuffer(r.encoder, s->buffer, so, t->buffer, doff, size);
    });
}
// WebGPU copies texture rows at 256-byte pitches: a pitch of the caller that is no multiple goes through a staging buffer, row by row.
WGPUExtent3D copy_extent(Format format, std::uint32_t width, std::uint32_t height, std::uint32_t depth) {
    return {copy_columns(format, width) * format_block_width(format), copy_rows(format, height) * format_block_height(format), std::max(1u, depth)};
}

void WgCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& region) {
    if (!check(!in_render_ && !in_compute_, "copy_buffer_to_texture inside a pass")) return;
    touch(src);
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgBuffer* s = d.buffers_.get_held(src);
        WgTexture* t = d.textures_.get_held(dst);
        if (s == nullptr || t == nullptr || s->buffer == nullptr || t->texture == nullptr) return;
        std::uint32_t w, h, depth;
        mip_extent(t->desc, region.mip, w, h, depth);
        const std::uint32_t cw = region.width == 0 ? w : region.width, ch = region.height == 0 ? h : region.height;
        const std::uint32_t rows = copy_rows(t->desc.format, ch), row_bytes = copy_columns(t->desc.format, cw) * format_info(t->desc.format).bytes;
        WGPUTexelCopyBufferInfo from = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        WGPUBuffer staging = nullptr;
        if (pitch % 256 == 0 && so % 4 == 0) { from.buffer = s->buffer; from.layout.offset = so; from.layout.bytesPerRow = pitch; }
        else {
            const std::uint32_t aligned = static_cast<std::uint32_t>(align_up(row_bytes, 256));
            WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
            bd.size = std::uint64_t{aligned} * rows * std::max(1u, region.depth);
            bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
            staging = wgpuDeviceCreateBuffer(d.device_, &bd);
            for (std::uint32_t y = 0; y < rows * std::max(1u, region.depth); ++y) wgpuCommandEncoderCopyBufferToBuffer(r.encoder, s->buffer, so + std::uint64_t{y} * pitch, staging, std::uint64_t{y} * aligned, align_up(row_bytes, 4));
            from.buffer = staging;
            from.layout.bytesPerRow = aligned;
        }
        from.layout.rowsPerImage = rows;
        WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        to.texture = t->texture;
        to.mipLevel = region.mip;
        to.origin = WGPUOrigin3D{region.x, region.y, t->desc.type == TextureType::Texture3D ? region.z : region.layer};
        const WGPUExtent3D extent = copy_extent(t->desc.format, cw, ch, region.depth);
        wgpuCommandEncoderCopyBufferToTexture(r.encoder, &from, &to, &extent);
        if (staging != nullptr) wgpuBufferRelease(staging);
    });
}
void WgCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& region, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    if (!check(!in_render_ && !in_compute_, "copy_texture_to_buffer inside a pass")) return;
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgTexture* s = d.textures_.get_held(src);
        WgBuffer* t = d.buffers_.get_held(dst);
        if (s == nullptr || t == nullptr || s->texture == nullptr || t->buffer == nullptr) return;
        std::uint32_t w, h, depth;
        mip_extent(s->desc, region.mip, w, h, depth);
        const std::uint32_t cw = region.width == 0 ? w : region.width, ch = region.height == 0 ? h : region.height;
        const std::uint32_t rows = copy_rows(s->desc.format, ch), row_bytes = copy_columns(s->desc.format, cw) * format_info(s->desc.format).bytes;
        WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        from.texture = s->texture;
        from.mipLevel = region.mip;
        from.origin = WGPUOrigin3D{region.x, region.y, s->desc.type == TextureType::Texture3D ? region.z : region.layer};
        if (format_is_depth(s->desc.format)) from.aspect = WGPUTextureAspect_DepthOnly;
        const WGPUExtent3D extent = copy_extent(s->desc.format, cw, ch, region.depth);
        WGPUTexelCopyBufferInfo to = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
        if (pitch % 256 == 0 && doff % 256 == 0) {
            to.buffer = t->buffer;
            to.layout.offset = doff;
            to.layout.bytesPerRow = pitch;
            to.layout.rowsPerImage = rows;
            wgpuCommandEncoderCopyTextureToBuffer(r.encoder, &from, &to, &extent);
            return;
        }
        const std::uint32_t aligned = static_cast<std::uint32_t>(align_up(row_bytes, 256));
        WGPUBufferDescriptor bd = WGPU_BUFFER_DESCRIPTOR_INIT;
        bd.size = std::uint64_t{aligned} * rows * std::max(1u, region.depth);
        bd.usage = WGPUBufferUsage_CopyDst | WGPUBufferUsage_CopySrc;
        WGPUBuffer staging = wgpuDeviceCreateBuffer(d.device_, &bd);
        to.buffer = staging;
        to.layout.bytesPerRow = aligned;
        to.layout.rowsPerImage = rows;
        wgpuCommandEncoderCopyTextureToBuffer(r.encoder, &from, &to, &extent);
        for (std::uint32_t y = 0; y < rows * std::max(1u, region.depth); ++y) wgpuCommandEncoderCopyBufferToBuffer(r.encoder, staging, std::uint64_t{y} * aligned, t->buffer, doff + std::uint64_t{y} * pitch, align_up(row_bytes, 4));
        wgpuBufferRelease(staging);
    });
}
void WgCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    if (!check(!in_render_ && !in_compute_, "copy_texture inside a pass")) return;
    ops_.push_back([=](WgDevice& d, Replay& r) {
        WgTexture* s = d.textures_.get_held(src);
        WgTexture* t = d.textures_.get_held(dst);
        if (s == nullptr || t == nullptr || s->texture == nullptr || t->texture == nullptr) return;
        std::uint32_t w, h, depth;
        mip_extent(s->desc, sr.mip, w, h, depth);
        WGPUTexelCopyTextureInfo from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        from.texture = s->texture;
        from.mipLevel = sr.mip;
        from.origin = WGPUOrigin3D{sr.x, sr.y, s->desc.type == TextureType::Texture3D ? sr.z : sr.layer};
        WGPUTexelCopyTextureInfo to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        to.texture = t->texture;
        to.mipLevel = dr.mip;
        to.origin = WGPUOrigin3D{dr.x, dr.y, t->desc.type == TextureType::Texture3D ? dr.z : dr.layer};
        const WGPUExtent3D extent = copy_extent(s->desc.format, sr.width == 0 ? w : sr.width, sr.height == 0 ? h : sr.height, sr.depth);
        wgpuCommandEncoderCopyTextureToTexture(r.encoder, &from, &to, &extent);
    });
}
// WebGPU writes timestamps only at pass boundaries: an empty compute pass carries one outside passes
void WgCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    if (!check(!in_render_ && !in_compute_, "write_timestamp inside a pass; use the pass descriptors")) return;
    ops_.push_back([pool, index](WgDevice& d, Replay& r) {
        WgQueryPool* q = d.pools_.get_held(pool);
        if (q == nullptr || q->set == nullptr || index >= q->count) return;
        WGPUPassTimestampWrites tw = WGPU_PASS_TIMESTAMP_WRITES_INIT;
        tw.querySet = q->set;
        tw.beginningOfPassWriteIndex = index;
        tw.endOfPassWriteIndex = q->count;
        WGPUComputePassDescriptor cp = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
        cp.timestampWrites = &tw;
        WGPUComputePassEncoder e = wgpuCommandEncoderBeginComputePass(r.encoder, &cp);
        wgpuComputePassEncoderEnd(e);
        wgpuComputePassEncoderRelease(e);
        d.note_pool(pool);
    });
}
void WgCommandList::replay(Replay& r) {
    if (!check(!recording_, "submit: list is still recording")) return;
    for (Op& op : ops_) op(device_, r);
}

}  // namespace

std::unique_ptr<Device> create_webgpu_device(const DeviceDesc& desc) {
    StartState& s = start_state();
    if (s.state.load(std::memory_order_acquire) != webgpu::Start::Ready) {
        core::emit(core::Severity::Error, "rhi", "WebGPU: the device is not ready; webgpu::request_device() asks for it and the browser answers after the presenter returned to its event loop (manual 08, \"WebGPU device\")");
        return nullptr;
    }
    return std::make_unique<WgDevice>(desc);
}

namespace webgpu {
void request_device() {
    StartState& s = start_state();
    webgpu::Start expected = Start::NotAsked;
    if (!s.state.compare_exchange_strong(expected, Start::Pending)) return;
    s.instance = wgpuCreateInstance(nullptr);
    if (s.instance == nullptr) { fail_start("no WebGPU instance: the browser has no navigator.gpu"); return; }
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.powerPreference = WGPUPowerPreference_HighPerformance;
    WGPURequestAdapterCallbackInfo info = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    info.mode = WGPUCallbackMode_AllowSpontaneous;
    info.callback = on_adapter;
    wgpuInstanceRequestAdapter(s.instance, &options, info);
}
Start device_state() noexcept { return start_state().state.load(std::memory_order_acquire); }
std::string device_failure() {
    StartState& s = start_state();
    std::lock_guard lock(s.mutex);
    return s.failure;
}
void named_pass_textures(CommandList& list, std::span<const TextureHandle> textures) {
    static_cast<WgCommandList&>(list).named_pass_textures(textures);
}
void set_pass_trace(bool on) noexcept { start_state().pass_trace.store(on, std::memory_order_relaxed); }
Stats stats(const Device& device) noexcept {
    if (device.capabilities().backend != Backend::WebGpu) return {};
    return webgpu_stats_of(static_cast<const WgDevice&>(device));
}
}  // namespace webgpu

}  // namespace jage::rhi
