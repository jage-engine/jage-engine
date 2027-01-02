// The D3D12 backend: feature level 12_0, Shader Model 6.6 with directly indexed descriptor heaps; Windows only.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../common/crash_markers.hpp"
#include "../common/device_base.hpp"
#include "../common/device_refusal.hpp"
#include "d3d12_adapter.hpp"
#include "d3d12_runtime.hpp"
#include "d3d12_faults.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/probes.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/stall_clock.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/gpu_runs.hpp"

namespace jage::rhi {
namespace {

using Microsoft::WRL::ComPtr;

constexpr std::uint32_t kRtvRing = 256, kDsvRing = 64, kMaxVertexStreams = 8;

// A clear value rounded to the nearest half (ties to even), as Metal stores it: WARP truncates ClearRenderTargetView's floats
float nearest_half(float v) noexcept {
    const std::uint32_t x = std::bit_cast<std::uint32_t>(v), magnitude = x & 0x7FFFFFFFu;
    if (magnitude < 0x38800000u || magnitude >= 0x477FF000u) return v;  // below half's normals or rounding past its largest value
    return std::bit_cast<float>((x + 0x0FFFu + ((x >> 13) & 1u)) & ~0x1FFFu);
}
bool half_float(Format f) noexcept { return f == Format::R16Float || f == Format::RG16Float || f == Format::RGBA16Float; }

DXGI_FORMAT dxgi_format(Format f) {
    switch (f) {
        case Format::R8Unorm: return DXGI_FORMAT_R8_UNORM;
        case Format::RG8Unorm: return DXGI_FORMAT_R8G8_UNORM;
        case Format::RGBA8Unorm: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case Format::RGBA8Srgb: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case Format::BGRA8Unorm: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Format::BGRA8Srgb: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        case Format::R16Float: return DXGI_FORMAT_R16_FLOAT;
        case Format::RG16Float: return DXGI_FORMAT_R16G16_FLOAT;
        case Format::RGBA16Float: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case Format::R16Uint: return DXGI_FORMAT_R16_UINT;
        case Format::R32Float: return DXGI_FORMAT_R32_FLOAT;
        case Format::RG32Float: return DXGI_FORMAT_R32G32_FLOAT;
        case Format::RGBA32Float: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case Format::R32Uint: return DXGI_FORMAT_R32_UINT;
        case Format::RG32Uint: return DXGI_FORMAT_R32G32_UINT;
        case Format::RGBA32Uint: return DXGI_FORMAT_R32G32B32A32_UINT;
        case Format::RG11B10Float: return DXGI_FORMAT_R11G11B10_FLOAT;
        case Format::RGB10A2Unorm: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case Format::D32Float: return DXGI_FORMAT_D32_FLOAT;
        case Format::D32FloatS8: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        case Format::D16Unorm: return DXGI_FORMAT_D16_UNORM;
        case Format::BC1Srgb: return DXGI_FORMAT_BC1_UNORM_SRGB;
        case Format::BC3Srgb: return DXGI_FORMAT_BC3_UNORM_SRGB;
        case Format::BC4Unorm: return DXGI_FORMAT_BC4_UNORM;
        case Format::BC5Unorm: return DXGI_FORMAT_BC5_UNORM;
        case Format::BC6HFloat: return DXGI_FORMAT_BC6H_UF16;
        case Format::BC7Srgb: return DXGI_FORMAT_BC7_UNORM_SRGB;
        case Format::BC7Unorm: return DXGI_FORMAT_BC7_UNORM;
        case Format::R16Unorm: return DXGI_FORMAT_R16_UNORM;
        case Format::RGBA8Uint: return DXGI_FORMAT_R8G8B8A8_UINT;
        case Format::RG16Unorm: return DXGI_FORMAT_R16G16_UNORM;
        case Format::RGBA16Unorm: return DXGI_FORMAT_R16G16B16A16_UNORM;
        // D3D12 has no ASTC or ETC2/EAC: supports_format answers false and a pack for it carries BC
        case Format::ASTC4x4Unorm: case Format::ASTC4x4Srgb: case Format::ASTC5x5Unorm: case Format::ASTC5x5Srgb:
        case Format::ASTC6x6Unorm: case Format::ASTC6x6Srgb: case Format::ASTC8x8Unorm: case Format::ASTC8x8Srgb:
        case Format::Etc2Rgb8Srgb: case Format::Etc2Rgb8Unorm: case Format::Etc2Rgba8Srgb: case Format::Etc2Rgba8Unorm:
        case Format::EacR11Unorm: case Format::EacRg11Unorm:
        case Format::Unknown: case Format::Count: break;
    }
    return DXGI_FORMAT_UNKNOWN;
}
// depth formats need typeless resources with a depth view and an R32 shader view
DXGI_FORMAT resource_format(Format f) {
    switch (f) {
        case Format::D32Float: return DXGI_FORMAT_R32_TYPELESS;
        case Format::D32FloatS8: return DXGI_FORMAT_R32G8X24_TYPELESS;
        case Format::D16Unorm: return DXGI_FORMAT_R16_TYPELESS;
        default: return dxgi_format(f);
    }
}
DXGI_FORMAT srv_format(Format f) {
    switch (f) {
        case Format::D32Float: return DXGI_FORMAT_R32_FLOAT;
        case Format::D32FloatS8: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case Format::D16Unorm: return DXGI_FORMAT_R16_UNORM;
        default: return dxgi_format(f);
    }
}
// The view of a whole texture in its bindless heap element; with no resource it is the null view a released element holds.
D3D12_SHADER_RESOURCE_VIEW_DESC bindless_srv(const TextureDesc& desc) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = srv_format(desc.format);
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (desc.type) {
        case TextureType::Texture2D:
            if (desc.samples > 1) sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            else { sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = desc.mips; }
            break;
        case TextureType::Texture2DArray: sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; sv.Texture2DArray.MipLevels = desc.mips; sv.Texture2DArray.ArraySize = desc.layers; break;
        case TextureType::Texture3D: sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; sv.Texture3D.MipLevels = desc.mips; break;
        case TextureType::TextureCube: sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; sv.TextureCube.MipLevels = desc.mips; break;
    }
    return sv;
}
D3D12_SHADER_RESOURCE_VIEW_DESC bindless_srv(const BufferDesc& desc) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT_R32_TYPELESS;
    sv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Buffer.NumElements = static_cast<UINT>(desc.size / 4);
    sv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return sv;
}
DXGI_FORMAT vertex_format(VertexFormat f) {
    switch (f) {
        case VertexFormat::Float: return DXGI_FORMAT_R32_FLOAT;
        case VertexFormat::Float2: return DXGI_FORMAT_R32G32_FLOAT;
        case VertexFormat::Float3: return DXGI_FORMAT_R32G32B32_FLOAT;
        case VertexFormat::Float4: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case VertexFormat::UByte4Norm: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case VertexFormat::UShort2: return DXGI_FORMAT_R16G16_UINT;
        case VertexFormat::UInt: return DXGI_FORMAT_R32_UINT;
        case VertexFormat::Half2: return DXGI_FORMAT_R16G16_FLOAT;
        case VertexFormat::Half4: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case VertexFormat::Byte4Norm: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case VertexFormat::Short2Norm: return DXGI_FORMAT_R16G16_SNORM;
        case VertexFormat::Short4Norm: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case VertexFormat::UShort2Norm: return DXGI_FORMAT_R16G16_UNORM;
        case VertexFormat::UShort4Norm: return DXGI_FORMAT_R16G16B16A16_UNORM;
    }
    return DXGI_FORMAT_UNKNOWN;
}
D3D12_BLEND blend_factor(BlendFactor f) {
    switch (f) {
        case BlendFactor::Zero: return D3D12_BLEND_ZERO; case BlendFactor::One: return D3D12_BLEND_ONE;
        case BlendFactor::SrcColor: return D3D12_BLEND_SRC_COLOR; case BlendFactor::OneMinusSrcColor: return D3D12_BLEND_INV_SRC_COLOR;
        case BlendFactor::SrcAlpha: return D3D12_BLEND_SRC_ALPHA; case BlendFactor::OneMinusSrcAlpha: return D3D12_BLEND_INV_SRC_ALPHA;
        case BlendFactor::DstColor: return D3D12_BLEND_DEST_COLOR; case BlendFactor::OneMinusDstColor: return D3D12_BLEND_INV_DEST_COLOR;
        case BlendFactor::DstAlpha: return D3D12_BLEND_DEST_ALPHA; case BlendFactor::OneMinusDstAlpha: return D3D12_BLEND_INV_DEST_ALPHA;
    }
    return D3D12_BLEND_ONE;
}
// the alpha slots take no colour factor; a colour factor's alpha is the alpha factor
D3D12_BLEND alpha_blend_factor(BlendFactor f) {
    switch (f) {
        case BlendFactor::SrcColor: return D3D12_BLEND_SRC_ALPHA; case BlendFactor::OneMinusSrcColor: return D3D12_BLEND_INV_SRC_ALPHA;
        case BlendFactor::DstColor: return D3D12_BLEND_DEST_ALPHA; case BlendFactor::OneMinusDstColor: return D3D12_BLEND_INV_DEST_ALPHA;
        default: return blend_factor(f);
    }
}
D3D12_BLEND_OP blend_op(BlendOp o) {
    switch (o) {
        case BlendOp::Add: return D3D12_BLEND_OP_ADD; case BlendOp::Subtract: return D3D12_BLEND_OP_SUBTRACT; case BlendOp::ReverseSubtract: return D3D12_BLEND_OP_REV_SUBTRACT;
        case BlendOp::Min: return D3D12_BLEND_OP_MIN; case BlendOp::Max: return D3D12_BLEND_OP_MAX;
    }
    return D3D12_BLEND_OP_ADD;
}
D3D12_COMPARISON_FUNC compare_fn(CompareOp c) {
    switch (c) {
        case CompareOp::Never: return D3D12_COMPARISON_FUNC_NEVER; case CompareOp::Less: return D3D12_COMPARISON_FUNC_LESS; case CompareOp::Equal: return D3D12_COMPARISON_FUNC_EQUAL;
        case CompareOp::LessEqual: return D3D12_COMPARISON_FUNC_LESS_EQUAL; case CompareOp::Greater: return D3D12_COMPARISON_FUNC_GREATER; case CompareOp::NotEqual: return D3D12_COMPARISON_FUNC_NOT_EQUAL;
        case CompareOp::GreaterEqual: return D3D12_COMPARISON_FUNC_GREATER_EQUAL; case CompareOp::Always: return D3D12_COMPARISON_FUNC_ALWAYS;
    }
    return D3D12_COMPARISON_FUNC_ALWAYS;
}
D3D12_STENCIL_OP stencil_op(StencilOp o) {
    switch (o) {
        case StencilOp::Keep: return D3D12_STENCIL_OP_KEEP; case StencilOp::Zero: return D3D12_STENCIL_OP_ZERO;
        case StencilOp::Replace: return D3D12_STENCIL_OP_REPLACE; case StencilOp::IncClamp: return D3D12_STENCIL_OP_INCR_SAT;
        case StencilOp::DecClamp: return D3D12_STENCIL_OP_DECR_SAT; case StencilOp::Invert: return D3D12_STENCIL_OP_INVERT;
        case StencilOp::IncWrap: return D3D12_STENCIL_OP_INCR; case StencilOp::DecWrap: return D3D12_STENCIL_OP_DECR;
    }
    return D3D12_STENCIL_OP_KEEP;
}
D3D12_TEXTURE_ADDRESS_MODE address_mode(AddressMode m) {
    switch (m) {
        case AddressMode::Repeat: return D3D12_TEXTURE_ADDRESS_MODE_WRAP; case AddressMode::MirrorRepeat: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case AddressMode::ClampToEdge: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP; case AddressMode::ClampToBorder: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        case AddressMode::MirrorOnce: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
    }
    return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
}
D3D12_RESOURCE_STATES resource_state(ResourceState s) {
    switch (s) {
        case ResourceState::Undefined: case ResourceState::Common: return D3D12_RESOURCE_STATE_COMMON;
        case ResourceState::RenderTarget: return D3D12_RESOURCE_STATE_RENDER_TARGET;
        case ResourceState::DepthWrite: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
        case ResourceState::DepthRead: return D3D12_RESOURCE_STATE_DEPTH_READ;
        case ResourceState::ShaderRead: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        case ResourceState::ShaderWrite: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        case ResourceState::CopySource: return D3D12_RESOURCE_STATE_COPY_SOURCE;
        case ResourceState::CopyDest: return D3D12_RESOURCE_STATE_COPY_DEST;
        case ResourceState::Present: return D3D12_RESOURCE_STATE_PRESENT;
        case ResourceState::IndirectArgument: return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
    }
    return D3D12_RESOURCE_STATE_COMMON;
}
// a buffer that shaders read may also be a vertex or index buffer (vertices a compute pass wrote, VFX expansion)
D3D12_RESOURCE_STATES buffer_state(ResourceState s) {
    return s == ResourceState::ShaderRead ? resource_state(s) | D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER : resource_state(s);
}
D3D12_PRIMITIVE_TOPOLOGY topology(PrimitiveTopology t) {
    switch (t) {
        case PrimitiveTopology::TriangleList: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; case PrimitiveTopology::TriangleStrip: return D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        case PrimitiveTopology::LineList: return D3D_PRIMITIVE_TOPOLOGY_LINELIST; case PrimitiveTopology::PointList: return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    }
    return D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}
std::wstring wide(std::string_view s) {
    std::wstring out;
    if (s.empty()) return out;
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    out.resize(static_cast<std::size_t>(n));
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}
std::atomic<std::uint64_t> g_remove_in{0};
// the debug layer over the process: devices whose info queue it gave, warnings, errors and corruptions it stored
std::atomic<std::uint32_t> g_validation_devices{0};
std::atomic<std::uint64_t> g_validation_messages{0};
std::atomic<std::uint32_t> g_gpu_validation_devices{0};
std::atomic<bool> g_hide_debug_queue{false};
std::atomic<bool> g_gpu_validation_enabled{false};
std::atomic<bool> g_hold_next{false}, g_fail_signal{false};
std::atomic<bool> g_refuse_pipeline{false}, g_refuse_root_signature{false}, g_warn_before_root_signature{false}, g_warn_at_destroy{false};
std::mutex g_hold_mutex;
ID3D12Fence* g_held = nullptr;  // the device that holds keeps the fence alive
// The adapters whose device was given up with work still on a queue: every device of the process there is that one, and it gets no other.
struct LeftAdapters {
    std::atomic<bool> any{false};
    std::mutex mutex;
    struct Left {
        LUID id{};
        std::string probe;  // the test-scene probe that ran
    };
    std::vector<Left> adapters;
    bool contains(LUID id, std::string* probe = nullptr) {
        if (!any.load(std::memory_order_acquire)) return false;
        std::lock_guard lock(mutex);
        const auto it = std::find_if(adapters.begin(), adapters.end(), [id](const Left& a) { return a.id.HighPart == id.HighPart && a.id.LowPart == id.LowPart; });
        if (it != adapters.end() && probe != nullptr) *probe = it->probe;
        return it != adapters.end();
    }
};
LeftAdapters& left_adapters() {
    static auto* const left = new LeftAdapters;
    return *left;
}
// Moves `value` to where nothing destroys it: what it holds stays to the end of the process.
template <typename T> void leave(T& value) { (void)new T(std::move(value)); }
bool removal_due() noexcept {
    std::uint64_t n = g_remove_in.load(std::memory_order_acquire);
    while (n != 0 && !g_remove_in.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel)) {}
    return n == 1;
}
std::string narrow(const wchar_t* s) {
    std::string out;
    const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return out;
    out.resize(static_cast<std::size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    out.pop_back();
    return out;
}
std::string breadcrumb_op_name(D3D12_AUTO_BREADCRUMB_OP op) {
    switch (op) {
        case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
        case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
        case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
        case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
        case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
        case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
        case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
        case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
        case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
        case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
        case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
        case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE: return "WriteBufferImmediate";
        default: return "op " + std::to_string(static_cast<int>(op));
    }
}
std::string removed_reason_text(HRESULT hr) {
    char code[16];
    std::snprintf(code, sizeof code, "0x%08lx", static_cast<unsigned long>(hr));
    switch (hr) {
        case DXGI_ERROR_DEVICE_HUNG: return std::string("the GPU took too long and Windows reset it (DXGI_ERROR_DEVICE_HUNG, ") + code + ")";
        case DXGI_ERROR_DEVICE_REMOVED: return std::string("the GPU was removed (DXGI_ERROR_DEVICE_REMOVED, ") + code + ")";
        case DXGI_ERROR_DEVICE_RESET: return std::string("the GPU was reset by a bad command (DXGI_ERROR_DEVICE_RESET, ") + code + ")";
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return std::string("the graphics driver failed (DXGI_ERROR_DRIVER_INTERNAL_ERROR, ") + code + ")";
        case DXGI_ERROR_INVALID_CALL: return std::string("the device was removed by an invalid call (DXGI_ERROR_INVALID_CALL, ") + code + ")";
        default: return std::string("the device was removed (") + code + ")";
    }
}

// "E_INVALIDARG (0x80070057)": the name of a failed call's result where it is one of the API's, else the code alone.
std::string hresult_text(HRESULT hr) {
    char code[16];
    std::snprintf(code, sizeof code, "0x%08lx", static_cast<unsigned long>(hr));
    const char* name = nullptr;
    switch (hr) {
        case E_INVALIDARG: name = "E_INVALIDARG"; break;
        case E_OUTOFMEMORY: name = "E_OUTOFMEMORY"; break;
        case E_FAIL: name = "E_FAIL"; break;
        case E_NOTIMPL: name = "E_NOTIMPL"; break;
        case E_NOINTERFACE: name = "E_NOINTERFACE"; break;
        case E_POINTER: name = "E_POINTER"; break;
        case E_ACCESSDENIED: name = "E_ACCESSDENIED"; break;
        case DXGI_ERROR_INVALID_CALL: name = "DXGI_ERROR_INVALID_CALL"; break;
        case DXGI_ERROR_UNSUPPORTED: name = "DXGI_ERROR_UNSUPPORTED"; break;
        case DXGI_ERROR_DEVICE_REMOVED: name = "DXGI_ERROR_DEVICE_REMOVED"; break;
        case DXGI_ERROR_DEVICE_HUNG: name = "DXGI_ERROR_DEVICE_HUNG"; break;
        case DXGI_ERROR_DEVICE_RESET: name = "DXGI_ERROR_DEVICE_RESET"; break;
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR: name = "DXGI_ERROR_DRIVER_INTERNAL_ERROR"; break;
        case DXGI_ERROR_WAS_STILL_DRAWING: name = "DXGI_ERROR_WAS_STILL_DRAWING"; break;
        case D3D12_ERROR_ADAPTER_NOT_FOUND: name = "D3D12_ERROR_ADAPTER_NOT_FOUND"; break;
        case D3D12_ERROR_DRIVER_VERSION_MISMATCH: name = "D3D12_ERROR_DRIVER_VERSION_MISMATCH"; break;
        default: break;
    }
    return name != nullptr ? std::string(name) + " (" + code + ")" : std::string("HRESULT ") + code;
}

// table: 0 caller-bound parameter buffer, 1 gTextures family, 2 gSamplers, 3 gBuffers (bound at set_pipeline)
struct RootParam { BindingKind kind; std::uint32_t slot; std::uint32_t index; bool writable; std::uint32_t table; };
struct RootLayout {
    std::vector<RootParam> params;
    int push_index = -1;
    std::uint32_t push_dwords = 0, push_bytes = 0;
    int find(BindingKind kind, std::uint32_t slot) const {
        for (std::size_t i = 0; i < params.size(); ++i) if (params[i].slot == slot && params[i].kind == kind) return static_cast<int>(i);
        return -1;
    }
    // the buffer a caller binds at a slot: a table that shares the register in the other stage is the device's
    int find_buffer(BindingKind kind, std::uint32_t slot) const {
        for (std::size_t i = 0; i < params.size(); ++i) if (params[i].slot == slot && params[i].kind == kind && params[i].table == 0) return static_cast<int>(i);
        return find(kind, slot);
    }
};

struct D3DBuffer : NamedDesc<BufferDesc> { ComPtr<ID3D12Resource> resource; void* mapped = nullptr; std::uint32_t bindless = kInvalidBindless; std::uint32_t heap_index = kInvalidBindless; std::uint64_t allocated_bytes = 0; };
// A descriptor per kind and range that set_parameter_texture made, in the views part of the shader-visible heap.
struct D3DView { BindingKind kind; TextureRange range; std::uint32_t heap_index; };
struct D3DTexture : NamedDesc<TextureDesc> { ComPtr<ID3D12Resource> resource; std::uint32_t bindless = kInvalidBindless; std::uint32_t heap_index = kInvalidBindless; bool external = false; std::uint64_t allocated_bytes = 0; std::vector<D3DView> views;
                    std::vector<std::uint32_t> mip_views; };  // a storage texture's one-mip views of all layers, made at creation: sampled, then storage
struct D3DSampler { std::uint32_t bindless = kInvalidBindless; };
struct D3DPipeline {
    ComPtr<ID3D12PipelineState> state;
    ComPtr<ID3D12RootSignature> root;
    RootLayout layout;
    D3D12_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    std::uint32_t strides[kMaxVertexStreams] = {};
    std::uint32_t vertex_buffer_count = 0;
    bool is_compute = false;
    bool listed = false;  // no driver object yet: make_listed makes it
    std::uint64_t key = 0;
    std::string name;
    std::vector<DeclaredParameterBuffer> declared_buffers;
    std::vector<DeclaredParameterTexture> declared_textures;
};
struct D3DQueryPool {
    ComPtr<ID3D12QueryHeap> heap;
    ComPtr<ID3D12Resource> readback;
    std::uint32_t count = 0;
    std::uint64_t allocated_bytes = 0;
    std::vector<std::uint8_t> queues;  // the queue of the index's last stamp, whose clock reads it; a copy list writes none
};
struct D3DSwapchain {
    struct Pending { UINT id = 0; DisplayTime stamp; };
    std::array<Pending, 16> pending{};
    mutable ComPtr<IDXGIFactory4> display_factory;
    ComPtr<IDXGISwapChain3> swapchain;
    SwapchainDesc desc;
    TextureHandle image;
    std::vector<ComPtr<ID3D12Resource>> buffers;
    bool tearing = false;
    std::uint64_t failed_presents = 0;  // since the last that succeeded: the first names its reason, the rest are counted
};

class D3DShader final : public ShaderObject {
public:
    D3DShader(ShaderStage s, std::uint64_t h, std::uint64_t content, std::vector<std::uint8_t> code, std::vector<ShaderBinding> bindings, std::vector<std::string> names, std::string entry)
        : stage_(s), hash_(h), content_(content), code_(std::move(code)), bindings_(std::move(bindings)), names_(std::move(names)), entry_(std::move(entry)) {
        for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
    }
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    std::uint64_t content_hash() const noexcept override { return content_; }
    D3D12_SHADER_BYTECODE bytecode() const { return D3D12_SHADER_BYTECODE{code_.data(), code_.size()}; }
    std::span<const ShaderBinding> bindings() const { return bindings_; }
private:
    ShaderStage stage_;
    std::uint64_t hash_, content_;
    std::vector<std::uint8_t> code_;
    std::vector<ShaderBinding> bindings_;
    std::vector<std::string> names_;
    std::string entry_;
};

class D3DDevice;

class D3DCommandList final : public CommandList {
public:
    D3DCommandList(D3DDevice& d, QueueType q, std::string name) : device_(d), queue_(q), name_(std::move(name)) {}
    bool init();
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override {
        if (name_ == name) return;
        name_.assign(name.data(), name.size());
        name_dirty_ = true;
        if (recording_ && list_ != nullptr) {
            list_->SetName(wide(name_).c_str());
            name_dirty_ = false;
        }
    }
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
    bool run_native(std::span<const NativeTexture> textures, NativeCommandFn fn, void* user) override;

    ID3D12GraphicsCommandList* list() const { return list_.Get(); }
    void set_last_fence(std::uint64_t v) { last_fence_ = v; }
    std::uint64_t last_fence() const noexcept { return last_fence_; }
    std::uint32_t draws = 0, dispatches = 0;
    std::uint32_t render_encoders = 0, compute_encoders = 0, blit_encoders = 0;  // counted as Metal's encoders (FrameStats)

private:
    void copy_run() { if (!blit_open_) { blit_open_ = true; ++blit_encoders; } }  // a run of copies is one blit encoder of Metal
    bool blit_open_ = false;
    void timestamp(QueryPoolHandle pool, std::uint32_t index);
    bool records_events() const noexcept;
    void bind_tables();
    void bind_vertex_buffers();
    D3DDevice& device_;
    std::uint32_t window_textures_ = 0, window_buffers_ = 0;
    QueueType queue_;
    std::string name_;
    ComPtr<ID3D12CommandAllocator> allocator_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    std::uint64_t last_fence_ = 0;
    bool check_declared_buffers(std::string_view call) const;
    const D3DPipeline* pipeline_ = nullptr;
    ParameterBufferTracker param_buffers_;
    bool recording_ = false, in_render_ = false, in_compute_ = false, name_dirty_ = false;
    bool silent_ = false;  // begun on a device given up while this list's last submit still ran: it records nothing
    int markers_ = 0;
    struct PendingResolve { QueryPoolHandle pool; std::uint32_t index; };
    std::vector<PendingResolve> resolves_;
    std::uint32_t pass_width_ = 0, pass_height_ = 0;
    QueryPoolHandle end_timestamp_pool_;
    std::pair<TextureHandle, TextureHandle> depth_resolve_;  // multisampled depth -> its single-sample target
    std::vector<std::pair<TextureHandle, TextureHandle>> pending_resolves_;  // MSAA attachment -> resolve target, executed at end_render_pass
    std::uint32_t end_timestamp_ = kNoTimestamp;
    struct BoundVertexBuffer {
        D3D12_GPU_VIRTUAL_ADDRESS addr = 0;
        UINT size = 0;
        bool bound = false;
    };
    BoundVertexBuffer vertex_buffers_[kMaxVertexStreams]{};
};

// A list made after the device was removed: it records nothing and its submit runs nothing.
class RemovedCommandList final : public CommandList {
public:
    RemovedCommandList(QueueType q, std::string name = {}) : queue_(q), name_(std::move(name)) {}
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override { name_.assign(name.data(), name.size()); }
    void begin() override {}
    void end() override {}
    void push_marker(std::string_view) override {}
    void pop_marker() override {}
    void barrier(std::span<const TextureBarrier>, std::span<const BufferBarrier>) override {}
    void begin_render_pass(const RenderPassDesc&) override {}
    void end_render_pass() override {}
    void set_pipeline(PipelineHandle) override {}
    void set_viewport(const Viewport&) override {}
    void set_scissor(const Rect&) override {}
    void set_vertex_buffer(std::uint32_t, BufferHandle, std::uint64_t) override {}
    void set_index_buffer(BufferHandle, IndexType, std::uint64_t) override {}
    void push_constants(std::span<const std::uint8_t>) override {}
    void set_parameter_buffer(BindingKind, std::uint32_t, BufferHandle, std::uint64_t) override {}
    void set_parameter_texture(BindingKind, std::uint32_t, TextureHandle, const TextureRange&) override {}
    void set_bindless_window(std::uint32_t, std::uint32_t) override {}
    void draw(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) override {}
    void draw_indexed(std::uint32_t, std::uint32_t, std::uint32_t, std::int32_t, std::uint32_t) override {}
    void draw_indirect(BufferHandle, std::uint64_t, std::uint32_t, std::uint32_t) override {}
    void draw_indexed_indirect(BufferHandle, std::uint64_t, std::uint32_t, std::uint32_t) override {}
    void draw_indexed_indirect_count(BufferHandle, std::uint32_t, BufferHandle, std::uint64_t, std::uint32_t) override {}
    void begin_compute_pass(const ComputePassDesc&) override {}
    void end_compute_pass() override {}
    void dispatch(std::uint32_t, std::uint32_t, std::uint32_t) override {}
    void dispatch_indirect(BufferHandle, std::uint64_t) override {}
    void copy_buffer(BufferHandle, std::uint64_t, BufferHandle, std::uint64_t, std::uint64_t) override {}
    void copy_buffer_to_texture(BufferHandle, std::uint64_t, std::uint32_t, TextureHandle, const TextureRegion&) override {}
    void copy_texture_to_buffer(TextureHandle, const TextureRegion&, BufferHandle, std::uint64_t, std::uint32_t) override {}
    void copy_texture(TextureHandle, const TextureRegion&, TextureHandle, const TextureRegion&) override {}
    void write_timestamp(QueryPoolHandle, std::uint32_t) override {}

private:
    QueueType queue_;
    std::string name_;
};

// The info queue's message count and drain count before a call; its failure takes the messages from that count on.
struct MessageMark {
    std::uint64_t count = ~std::uint64_t{0};  // none: no info queue, or a failure without a call
    std::uint64_t drains = 0;
};

class D3DDevice final : public DeviceBase {
public:
    explicit D3DDevice(const DeviceDesc& desc) : DeviceBase(desc) {}
    ~D3DDevice() override {
        memory_source_.reset();
        // nothing below dies under a submitted list
        for (int q = 0; q < 3; ++q) {
            if (fences_[q].Get() != nullptr) wait(static_cast<QueueType>(q), submitted_[q]);
        }
        if (work_left()) { leave_objects(); return; }
        drop_ahead();
        release_all_deferred();
        pipeline_cache_flush();  // a player keeps what it compiled without calling the flush
        drain_messages();
        if (wait_event_ != nullptr) CloseHandle(wait_event_);
    }
    bool init();
    const Capabilities& capabilities() const noexcept override { return caps_; }
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    // D3D12_FEATURE_FORMAT_SUPPORT per usage bit; depth formats sample through their SRV format
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override {
        const DXGI_FORMAT f = dxgi_format(format);
        if (f == DXGI_FORMAT_UNKNOWN || device_.Get() == nullptr) return false;
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
        fs.Format = f;
        if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, static_cast<UINT>(sizeof fs)))) return false;
        const UINT s1 = static_cast<UINT>(fs.Support1);
        if ((usage & TextureUsage::RenderTarget) != 0 && (s1 & static_cast<UINT>(D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) == 0) return false;
        if ((usage & TextureUsage::DepthStencil) != 0 && (s1 & static_cast<UINT>(D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL)) == 0) return false;
        if ((usage & TextureUsage::Storage) != 0) {
            if ((s1 & static_cast<UINT>(D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW)) == 0) return false;
            const UINT s2 = static_cast<UINT>(fs.Support2);
            if ((s2 & static_cast<UINT>(D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) == 0) return false;
            if ((usage & TextureUsage::StorageRead) != 0 && (s2 & static_cast<UINT>(D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD)) == 0) return false;
        }
        if ((usage & TextureUsage::Sampled) != 0) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT ss{};
            ss.Format = format_is_depth(format) ? srv_format(format) : f;
            if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &ss, static_cast<UINT>(sizeof ss)))) return false;
            const UINT need = (usage & TextureUsage::SampledLinear) != 0
                ? static_cast<UINT>(D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE)
                : static_cast<UINT>(D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD);
            if ((static_cast<UINT>(ss.Support1) & need) == 0) return false;
        }
        return true;
    }

    BufferHandle create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) override;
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
        ComPtr<ID3D12PipelineState> state;
        unmake_listed_in(pipelines_, h, [&](D3DPipeline& p) { state = std::move(p.state); return state != nullptr; });
    }
    PipelineHandle make_graphics_pipeline(const GraphicsPipelineDesc& desc);
    PipelineHandle make_compute_pipeline(const ComputePipelineDesc& desc);
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override;
    bool in_device_memory(BufferHandle h) const noexcept override {
        const D3DBuffer* b = buffers_.get(h);
        D3D12_HEAP_PROPERTIES heap{};
        if (b == nullptr || b->resource == nullptr || FAILED(b->resource->GetHeapProperties(&heap, nullptr))) return false;
        return caps_.unified_memory || heap.Type == D3D12_HEAP_TYPE_DEFAULT;
    }
    bool clear_at_creation(TextureHandle texture, ResourceState after) override;
    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override;
    void destroy(BufferHandle h) override {
        warn_at_destroy();
        if (const D3DBuffer* b = buffers_.retire(h)) {
            if (b->resource.Get() != nullptr) account_buffer_deferred(b->allocated_bytes);
            defer(Deferred{Deferred::Buffer, h});
        } else (void)check(false, "destroy: buffer handle is not alive");
    }
    void destroy(TextureHandle h) override {
        if (const D3DTexture* t = textures_.retire(h)) {
            if (!t->external && t->resource.Get() != nullptr) account_texture_deferred(t->allocated_bytes);
            defer(Deferred{Deferred::Texture, h});
        } else (void)check(false, "destroy: texture handle is not alive");
    }
    void destroy(SamplerHandle h) override { if (samplers_.retire(h) != nullptr) defer(Deferred{Deferred::Sampler, h}); else (void)check(false, "destroy: sampler handle is not alive"); }
    void destroy(PipelineHandle h) override { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
    void destroy(QueryPoolHandle h) override { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { const D3DBuffer* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { const D3DTexture* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { const D3DSampler* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return textures_idx_.free_in(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return textures_idx_.rebind(index, bindless_index(to)); }
    std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) override { return textures_idx_.share(bindless_index(h), residency); }
    void bindless_unshare(std::uint32_t index) override { textures_idx_.release(index); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { const D3DTexture* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { const D3DBuffer* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
    void* map(BufferHandle h) override {
        D3DBuffer* b = buffers_.get(h);
        if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
        if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
        return b->mapped;
    }
    void unmap(BufferHandle) override {}
    CommandList* create_command_list(QueueType queue, std::string_view name) override {
        auto l = std::make_unique<D3DCommandList>(*this, queue, std::string(name));
        if (removed_.load(std::memory_order_acquire) || !l->init()) {
            if (!note_removal("create_command_list")) return nullptr;
            auto inert = std::make_unique<RemovedCommandList>(queue, std::string(name));
            CommandList* raw = inert.get();
            std::lock_guard lock(lists_mutex_);
            removed_lists_.push_back(std::move(inert));
            return raw;
        }
        CommandList* raw = l.get();
        std::lock_guard lock(lists_mutex_);
        lists_.push_back(std::move(l));
        return raw;
    }
    void destroy_command_list(CommandList* list) override {
        std::unique_ptr<D3DCommandList> gone;
        {
            std::lock_guard lock(lists_mutex_);
            for (auto it = removed_lists_.begin(); it != removed_lists_.end(); ++it) {
                if (it->get() == list) { removed_lists_.erase(it); return; }
            }
            for (auto it = lists_.begin(); it != lists_.end(); ++it) {
                if (it->get() == list) {
                    gone = std::move(*it);
                    lists_.erase(it);
                    break;
                }
            }
        }
        if (!check(gone != nullptr, "destroy_command_list: unknown list")) return;
        if (gone->last_fence() == 0 || ended_value(gone->queue()) >= gone->last_fence()) return;
        // still on the GPU: released with the frame records once their fences, at least its last one, completed
        const std::uint64_t token = reinterpret_cast<std::uintptr_t>(gone.get());
        {
            std::lock_guard lock(lists_mutex_);
            retired_lists_.push_back(std::move(gone));
        }
        defer(Deferred{Deferred::Backend, {}, token});
    }
    TimelineObjects timeline_objects() const override {
        TimelineObjects o;
        std::lock_guard lock(lists_mutex_);
        o.retired_command_lists = static_cast<std::uint32_t>(retired_lists_.size());
        std::lock_guard spare(spare_mutex_);
        o.spare_allocators = static_cast<std::uint32_t>(spare_allocators_.size());
        return o;
    }
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override { std::uint64_t value = 0; (void)try_submit(queue, lists, value); return value; }
    bool try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& value) override;
    SubmitState submit_state(QueueType queue, std::uint64_t value) const noexcept override {
        const std::uint64_t done = completed_value(queue);
        if (removed_.load(std::memory_order_acquire) || done == ~std::uint64_t{0}) return SubmitState::Failed;  // a removed device's fences report every value
        return done >= value ? SubmitState::Done : SubmitState::Pending;
    }
    std::uint64_t completed_value(QueueType queue) const noexcept override { return fences_[static_cast<int>(queue)]->GetCompletedValue(); }
    std::uint64_t submitted_value(QueueType queue) const noexcept override {
        if (static_cast<int>(queue) >= 3) return 0;
        std::lock_guard lock(submit_mutex_);
        return submitted_[static_cast<int>(queue)];
    }
    bool hold_next_submit() noexcept override { d3d12_faults::hold_next_graphics_submit(); return true; }
    void release_held_submit() noexcept override { d3d12_faults::release_held_queue(); }
    std::uint64_t gpu_errors() const noexcept override { return gone() || (device_.Get() != nullptr && FAILED(device_->GetDeviceRemovedReason())) ? 1u : 0u; }
    void* native_device() const noexcept override { return device_.Get(); }
    std::string lost_reason() const override {
        (void)note_removal("the device check");
        std::lock_guard lock(removed_mutex_);
        return removed_reason_;
    }
    std::uint64_t resource_allocation_bytes(ID3D12Resource* resource) const noexcept {
        if (resource == nullptr || device_.Get() == nullptr) return 0;
        const D3D12_RESOURCE_DESC rd = resource->GetDesc();
        const D3D12_RESOURCE_ALLOCATION_INFO info = device_->GetResourceAllocationInfo(0, 1, &rd);
        if (info.SizeInBytes != ~UINT64{0}) return static_cast<std::uint64_t>(info.SizeInBytes);
        // fallback for buffers when a driver rejects GetResourceAllocationInfo (64 KiB alignment)
        return rd.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? ((static_cast<std::uint64_t>(rd.Width) + 65535ull) & ~65535ull) : 0;
    }
    std::uint64_t committed_bytes() const noexcept {
        std::uint64_t total = tables_allocated_bytes_ + span_bytes_.load(std::memory_order_relaxed);
        textures_.each_held([&](const D3DTexture& t, bool) { if (!t.external && t.resource.Get() != nullptr) total += t.allocated_bytes; });
        buffers_.each_held([&](const D3DBuffer& b, bool) { if (b.resource.Get() != nullptr) total += b.allocated_bytes; });
        pools_.each_held([&](const D3DQueryPool& p, bool) { if (p.readback.Get() != nullptr) total += p.allocated_bytes; });
        {
            std::lock_guard lock(upload_mutex_);
            for (const UploadCopy& c : pending_copies_) total += c.staging_allocated_bytes;
            for (const UploadBatch& batch : in_flight_)
                for (const UploadCopy& c : batch.copies) total += c.staging_allocated_bytes;
        }
        return total;
    }
    void each_memory_resource(MemoryVisitFn visit, void* ctx) const override {
        textures_.each_held([&](const D3DTexture& t, bool alive) {
            if (!t.external && t.resource.Get() != nullptr) visit(ctx, MemoryResourceEntry{t.name, t.allocated_bytes, 0, MemoryUse::Kind::Texture, !alive});
        });
        buffers_.each_held([&](const D3DBuffer& b, bool alive) {
            if (b.resource.Get() != nullptr) visit(ctx, MemoryResourceEntry{b.name, b.allocated_bytes, 0, MemoryUse::Kind::Buffer, !alive});
        });
    }
    std::uint64_t allocated_bytes() const noexcept override { return committed_bytes(); }
    std::optional<std::uint64_t> free_upload_memory() const noexcept override {
        DXGI_QUERY_VIDEO_MEMORY_INFO now{};
        const DXGI_MEMORY_SEGMENT_GROUP group = caps_.unified_memory ? DXGI_MEMORY_SEGMENT_GROUP_LOCAL : DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL;
        if (budget_adapter_ == nullptr || FAILED(budget_adapter_->QueryVideoMemoryInfo(0, group, &now))) return {};
        return now.Budget - std::min(now.Budget, now.CurrentUsage);
    }
    // A removed device's fences report UINT64_MAX, so a wait it interrupts ends at the next slice.
    void wait(QueueType queue, std::uint64_t value) override {
        JAGE_PROFILE_ZONE("wait", "rhi");
        const int q = static_cast<int>(queue);
        ID3D12Fence* f = fences_[q].Get();
        if (f->GetCompletedValue() >= value) return;
        count_gpu_wait();
        std::lock_guard lock(wait_mutex_);
        auto completed = f->GetCompletedValue();
        if (gone() || completed >= value) return;
        const auto abandon = [&](std::string why) {
            if (note_removal("wait")) return;
            const bool busy = queues_busy();
            if (f->GetCompletedValue() >= value) return;
            std::string reason = "D3D12 wait on queue " + std::to_string(static_cast<int>(queue)) + " for fence " +
                                 std::to_string(value) + " stopped at " + std::to_string(completed) + ": " + why + (busy ? ", work is still on a queue" : "");
            {
                std::lock_guard guard(removed_mutex_);
                if (gone()) return;
                if (busy) {
                    LeftAdapters& left = left_adapters();
                    std::lock_guard hold(left.mutex);
                    left.adapters.push_back({adapter_luid_, core::running_probe()});
                    left.any.store(true, std::memory_order_release);
                }
                removed_reason_ = reason;
                removed_.store(true, std::memory_order_release);
            }
            core::emit(core::Severity::Error, "rhi", reason);
            ComPtr<ID3D12Device5> device5;
            if (SUCCEEDED(device_.As(&device5))) {
                device5->RemoveDevice();
                const std::string crumbs = report_removal();
                if (!crumbs.empty()) {
                    std::lock_guard guard(removed_mutex_);
                    removed_reason_ += "; " + crumbs;
                }
            }
        };
        if (const HRESULT hr = f->SetEventOnCompletion(value, wait_event_); FAILED(hr)) {
            abandon("SetEventOnCompletion failed: " + hresult_text(hr));
            return;
        }
        constexpr DWORD kPollMs = 100;
        platform::StallClock idle(platform::awake_ns(), kPollMs * 1'000'000);
        bool saw_failure = false;
        while (!gone()) {
            if (WaitForSingleObject(wait_event_, kPollMs) == WAIT_FAILED) {
                abandon("WaitForSingleObject failed: " + std::to_string(GetLastError()));
                return;
            }
            const auto next = f->GetCompletedValue();
            if (next >= value) return;
            const auto now = platform::awake_ns();
            const bool advanced = next > completed;
            if (advanced) completed = next;
            const HRESULT failed = signal_failure(q, completed, value);
            const bool first_failure = FAILED(failed) && !saw_failure;
            if (first_failure) saw_failure = true;
            const std::int64_t limit = FAILED(failed) ? 1 : (caps_.software ? 600 : 30);
            if (idle.sample(now, advanced || first_failure) >= limit * 1'000'000'000) {
                abandon("no progress for " + std::to_string(limit) + " s" +
                        (FAILED(failed) ? " after Signal failed: " + hresult_text(failed) : ""));
                return;
            }
        }
    }
    void queue_wait(QueueType waiting, QueueType signaling, std::uint64_t value) override {
        std::lock_guard lock(submit_mutex_);
        pending_wait_[static_cast<int>(waiting)][static_cast<int>(signaling)] = std::max(pending_wait_[static_cast<int>(waiting)][static_cast<int>(signaling)], value);
    }
    void wait_idle() override {
        flush_uploads();
        std::uint64_t values[3] = {};
        submitted_values(values);
        for (int q = 0; q < 3; ++q) wait(static_cast<QueueType>(q), values[q]);
        reclaim_uploads();
        drain_messages();
    }
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override;
    bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const override {
        std::lock_guard lock(span_mutex_);
        collect_spans();
        return span_runs_.time(frame, ns);
    }
    bool frame_gpu_span_empty(std::uint64_t frame) const override { return span_runs_.empty(frame); }
    bool earlier_gpu_runs(std::uint64_t frame, std::vector<GpuRun>& merged) const override {
        std::lock_guard lock(span_mutex_);
        collect_spans();
        return caps_.frame_gpu_span && span_runs_.earlier(frame, merged);
    }
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override;
    SwapchainOutput swapchain_output(SwapchainHandle h) const override;
    void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override;
    void set_vsync_count(SwapchainHandle sc, std::uint32_t count) override;
    std::uint32_t vsync_count(SwapchainHandle sc) const noexcept override;
    void destroy_swapchain(SwapchainHandle sc) override;
    TextureHandle acquire_image(SwapchainHandle sc) override;
    void present(SwapchainHandle sc) override;
    void present_timed(SwapchainHandle sc, DisplayTime stamp, std::int64_t refresh_ns) override;
    void pipeline_cache_flush() override;

    // used by command lists
    ComPtr<ID3D12Device> device_;
    ComPtr<IDXGIAdapter3> budget_adapter_;  // asked for what the process may still take
    LUID adapter_luid_{};
    core::MemoryDeviceSource memory_source_;
    ComPtr<ID3D12CommandQueue> queues_[3];
    ComPtr<ID3D12Fence> fences_[3];
    ComPtr<ID3D12DescriptorHeap> resource_heap_, sampler_heap_, rtv_heap_, dsv_heap_;
    std::uint32_t resource_inc_ = 0, sampler_inc_ = 0, rtv_inc_ = 0, dsv_inc_ = 0;
    // command lists record render passes on job threads in parallel: the ring cursors are atomic
    std::atomic<std::uint32_t> rtv_next_{0}, dsv_next_{0};
    ComPtr<ID3D12Resource> table_textures_, table_samplers_, table_buffers_;
    std::uint64_t tables_allocated_bytes_ = 0;
    Pool<D3DBuffer> buffers_;
    Pool<D3DTexture> textures_;
    Pool<D3DSampler> samplers_;
    Pool<D3DPipeline> pipelines_;
    Pool<D3DQueryPool> pools_;
    Pool<D3DSwapchain> swapchains_;
    // a list of a device given up with work left refuses without a word: its owner has the reason
    bool chk(bool ok, std::string_view what) const { return ok || (!work_left() && check(false, what)); }
    // Whether this device was given up with work still on a queue: nothing it holds is released or used again, for that work may still read it.
    bool work_left() const { return device_ != nullptr && left_adapters().contains(adapter_luid_); }
    // completed_value for a release or a reuse: 0 on a device given up with work left, whose fences then say that everything ended
    std::uint64_t ended_value(QueueType queue) const {
        const std::uint64_t completed = completed_value(queue);
        return work_left() ? 0 : completed;
    }
    // under submit_mutex_: the view the upload batch's clears record with, outside the ring other threads take from
    D3D12_CPU_DESCRIPTOR_HANDLE batch_rtv() { auto h = rtv_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(kRtvRing) * rtv_inc_; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE rtv_slot() { const std::uint32_t i = rtv_next_.fetch_add(1, std::memory_order_relaxed) % kRtvRing; auto h = rtv_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(i) * rtv_inc_; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE dsv_slot() { const std::uint32_t i = dsv_next_.fetch_add(1, std::memory_order_relaxed) % kDsvRing; auto h = dsv_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(i) * dsv_inc_; return h; }
    std::uint64_t submitted(QueueType q) const { return submitted_[static_cast<int>(q)]; }
    ID3D12CommandSignature* draw_signature(std::uint32_t stride) { return signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, stride); }
    ID3D12CommandSignature* draw_indexed_signature(std::uint32_t stride) { return signature(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED, stride); }
    ID3D12CommandSignature* dispatch_signature() { return signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH, sizeof(D3D12_DISPATCH_ARGUMENTS)); }

protected:
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const D3DPipeline* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void release_deferred(const Deferred& d) override;
    void release_bindless(const D3DTexture& t) {
        (void)textures_idx_.release(t.bindless, [&] {
            const D3D12_SHADER_RESOURCE_VIEW_DESC sv = bindless_srv(t.desc);
            device_->CreateShaderResourceView(nullptr, &sv, resource_cpu(t.heap_index));
        });
    }
    void flush_uploads() override {
        {
            std::lock_guard lock(upload_mutex_);
            if (pending_copies_.empty()) return;
        }
        std::lock_guard lock(submit_mutex_);
        flush_locked();
    }
    void reclaim_uploads() override {
        { std::lock_guard lock(upload_mutex_); reclaim_locked(); }
        fill_pages_.trim(*this);
    }
    void submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) override {
        std::lock_guard lock(submit_mutex_);
        for (int q = 0; q < 3; ++q) out[q] = submitted_[q];
    }

private:
    D3D12_GPU_DESCRIPTOR_HANDLE resource_gpu(std::uint32_t heap_index) { auto h = resource_heap_->GetGPUDescriptorHandleForHeapStart(); h.ptr += static_cast<UINT64>(heap_index) * resource_inc_; return h; }
    // The heap element of a parameter texture's view, made once per kind and range; kInvalidBindless when the views part is full.
    std::uint32_t parameter_view(D3DTexture& t, BindingKind kind, const TextureRange& r);
    std::uint32_t make_view(const D3DTexture& t, BindingKind kind, const TextureRange& r);  // under views_mutex_
    D3D12_CPU_DESCRIPTOR_HANDLE resource_cpu(std::uint32_t heap_index) { auto h = resource_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(heap_index) * resource_inc_; return h; }
    D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu(std::uint32_t heap_index) { auto h = sampler_heap_->GetCPUDescriptorHandleForHeapStart(); h.ptr += static_cast<SIZE_T>(heap_index) * sampler_inc_; return h; }
    void write_table(ID3D12Resource* table, void* mapped, std::uint32_t index, std::uint32_t heap_index) {
        (void)table;
        const std::uint32_t entry[2] = {heap_index, 0};
        std::memcpy(static_cast<std::uint8_t*>(mapped) + static_cast<std::size_t>(index) * 8, entry, 8);
    }
    ComPtr<ID3D12Resource> create_committed(D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC& rd, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, std::string_view name, HRESULT* result = nullptr);
    // Creates with data (manual 08, "Creates with data"): lock order submit_mutex_, then upload_mutex_.
    struct UploadCopy {
        ComPtr<ID3D12Resource> staging, dst;  // dst lives until its batch ran
        bool texture = false;
        D3D12_SUBRESOURCE_FOOTPRINT footprint{};  // a texture's mip 0 in the staging buffer
        std::uint64_t size = 0, from = 0, at = 0;  // a buffer copy's bytes and where they lie in the staging and in the buffer
        std::shared_ptr<void> lease;              // a fill's staging page
        std::uint64_t staging_allocated_bytes = 0;
        ResourceState after = ResourceState::CopyDest;
        DXGI_FORMAT clear_format = DXGI_FORMAT_UNKNOWN;  // a clear at creation of a COMMON render target, no staging
    };
    struct UploadBatch {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        std::vector<UploadCopy> copies;  // their staging and resources, held until the batch completed
        std::uint64_t bytes = 0, value = 0;
    };
    void append_upload(UploadCopy&& c, std::uint64_t bytes);  // under upload_mutex_ alone; a crossed cap is handled after it
    void flush_locked();                                       // under submit_mutex_: the pending copies as one batch on the graphics queue
    void reclaim_locked();                                     // under upload_mutex_: completed batches give back staging, allocator and list
    void make_room(bool flush);
    void drop_copies(std::vector<UploadCopy>& copies, std::uint64_t bytes, std::string_view where, bool lost);
    mutable std::mutex upload_mutex_;
    std::vector<UploadCopy> pending_copies_;  // under upload_mutex_
    std::uint64_t pending_bytes_ = 0;         // under upload_mutex_
    std::deque<UploadBatch> in_flight_;       // under upload_mutex_, oldest first
    std::uint64_t in_flight_bytes_ = 0;       // under upload_mutex_
    std::vector<UploadBatch> spare_batches_;  // under upload_mutex_
    std::uint64_t newest_batch_ = 0;          // under submit_mutex_
    std::uint64_t batch_waited_[3] = {};      // under submit_mutex_: what each queue's submits waited for of it
    std::vector<ComPtr<ID3D12Fence>> held_fences_;  // under submit_mutex_: d3d12_faults::hold_next_graphics_submit
    std::atomic<bool> uploads_closed_{false};
    bool build_root_signature(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b, D3DPipeline& p);
    // A pipeline taken from those made ahead, named for the description that took it.
    PipelineHandle named_ahead(PipelineHandle h, std::string_view name);
    ID3D12CommandSignature* signature(D3D12_INDIRECT_ARGUMENT_TYPE type, std::uint32_t stride) {
        std::lock_guard lock(signature_mutex_);
        const std::uint64_t key = static_cast<std::uint64_t>(type) << 32 | stride;
        auto it = signatures_.find(key);
        if (it != signatures_.end()) return it->second.Get();
        D3D12_INDIRECT_ARGUMENT_DESC arg{};
        arg.Type = type;
        D3D12_COMMAND_SIGNATURE_DESC sd{};
        sd.ByteStride = stride;
        sd.NumArgumentDescs = 1;
        sd.pArgumentDescs = &arg;
        ComPtr<ID3D12CommandSignature> sig;
        const MessageMark mark = message_mark();
        if (const HRESULT hr = device_->CreateCommandSignature(&sd, nullptr, IID_PPV_ARGS(&sig)); FAILED(hr)) { (void)fail_call("indirect: CreateCommandSignature failed", hr, mark); return nullptr; }
        return signatures_.emplace(key, sig).first->second.Get();
    }

    // A draw-count record's signature: the base into the push block's first word, then the indexed draw.
    ID3D12CommandSignature* count_signature(ID3D12RootSignature* root, int push_index) {
        std::lock_guard lock(signature_mutex_);
        for (const CountSignature& c : count_signatures_) if (c.root.Get() == root && c.push == push_index) return c.sig.Get();
        D3D12_INDIRECT_ARGUMENT_DESC args[2]{};
        UINT n = 0;
        args[n].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
        args[n].Constant.RootParameterIndex = static_cast<UINT>(push_index);
        args[n].Constant.DestOffsetIn32BitValues = 0;
        args[n].Constant.Num32BitValuesToSet = 1;
        ++n;
        args[n++].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
        D3D12_COMMAND_SIGNATURE_DESC sd{};
        sd.ByteStride = sizeof(DrawCountRecord);
        sd.NumArgumentDescs = n;
        sd.pArgumentDescs = args;
        ComPtr<ID3D12CommandSignature> sig;
        const MessageMark mark = message_mark();
        if (const HRESULT hr = device_->CreateCommandSignature(&sd, root, IID_PPV_ARGS(&sig)); FAILED(hr)) { (void)fail_call("draw count: CreateCommandSignature failed", hr, mark); return nullptr; }
        count_signatures_.push_back(CountSignature{root, push_index, sig});
        return count_signatures_.back().sig.Get();
    }

    Capabilities caps_;
    std::unordered_map<std::uint64_t, ComPtr<ID3D12CommandSignature>> signatures_;
    struct CountSignature { ComPtr<ID3D12RootSignature> root; int push = -1; ComPtr<ID3D12CommandSignature> sig; };  // holds its root signature alive
    std::vector<CountSignature> count_signatures_;
    BindlessTable textures_idx_, buffers_idx_;
    IndexAllocator samplers_idx_;
    void* table_textures_mapped_ = nullptr;
    void* table_samplers_mapped_ = nullptr;
    void* table_buffers_mapped_ = nullptr;
    std::mutex cache_mutex_, wait_mutex_, views_mutex_;
    mutable std::mutex submit_mutex_;
    std::mutex signature_mutex_;  // the indirect signatures: a frame's draws never wait for the pipeline cache
    std::mutex flush_mutex_;      // one pipeline_cache_flush at a time; its files are written outside cache_mutex_
    std::condition_variable loads_done_;  // with cache_mutex_: a key left loading_
    mutable std::mutex info_mutex_;
    mutable std::mutex lists_mutex_;
    IndexAllocator views_idx_;  // the heap's views part after the texture and buffer tables
    static constexpr std::uint32_t kParameterViews = 16384;
    std::uint32_t null_srv_ = 0, null_uav_ = 0;  // heap elements of the null parameter texture views
    ComPtr<ID3D12InfoQueue> info_;  // validation: the debug layer's messages, drained into core::emit
    bool gpu_validation_ = false;   // validation with GPU-based validation on
    // The debug layer's stored messages: emitted one by one; those after `from` appended to `into` ("; " between them) instead.
    void drain_messages(std::string* into = nullptr, MessageMark from = {}, bool refused_library = false) const;
    void warn_at_destroy() const {
        if (!g_warn_at_destroy.exchange(false, std::memory_order_acq_rel) || info_ == nullptr) return;
        std::lock_guard lock(info_mutex_);
        (void)info_->AddApplicationMessage(D3D12_MESSAGE_SEVERITY_WARNING, "jage: a message stored at a destroy after the last submit");
    }
    MessageMark message_mark() const;
    // After a run of failed presents: their count, when more than the first (which named its reason) failed.
    void report_failed_presents(D3DSwapchain& sc, std::string_view then) const;
    mutable std::uint64_t drains_ = 0;  // under info_mutex_
    std::string report_removal() const;  // the breadcrumbs' lines, emitted; empty without validation
    // Whether the device is removed; the first call that finds it so names the reason once, with the breadcrumbs under validation.
    bool note_removal(std::string_view where) const;
    // A failed device call: the removal named once, or else the failure with the call's result (S_OK: none) and the debug layer's messages; false either way.
    bool fail_call(std::string_view what, HRESULT hr = S_OK, MessageMark mark = {}) const;
    // Every entry point returns at once on a removed device, without a call into it.
    bool gone() const noexcept { return removed_.load(std::memory_order_acquire); }
    // Whether a queue still works: a signal behind its work does not come within a second. The signal's fence is then left to the queue.
    bool queues_busy() {
        ComPtr<ID3D12Fence> after[3];
        bool signalled = true;
        for (int q = 0; q < 3 && signalled; ++q)
            signalled = SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&after[q]))) && SUCCEEDED(queues_[q]->Signal(after[q].Get(), 1));
        const std::int64_t began = platform::monotonic_ns();
        while (signalled && platform::monotonic_ns() - began < 1'000'000'000) {
            if (std::all_of(std::begin(after), std::end(after), [](const ComPtr<ID3D12Fence>& f) { return f->GetCompletedValue() != 0; })) return false;
            Sleep(1);
        }
        for (ComPtr<ID3D12Fence>& f : after) leave(f);
        return true;
    }
    // The end of a device given up with work left: WARP waits in a queue's release for work that may never end, and its threads read what the work uses.
    void leave_objects() {
        drain_messages();
        core::emit(core::Severity::Warning, "rhi", "the D3D12 device was given up with work still on a queue: its objects (" + std::to_string(committed_bytes() >> 20) +
                                                       " MB of buffers and textures) stay to the end of the process");
        const auto keep = [](auto&... each) { (leave(each), ...); };
        for (ComPtr<ID3D12CommandQueue>& q : queues_) leave(q);
        for (ComPtr<ID3D12Fence>& f : fences_) leave(f);
        for (SpanRing& r : span_rings_) leave(r);
        buffers_.leave();
        textures_.leave();
        pipelines_.leave();
        pools_.leave();
        swapchains_.leave();
        keep(resource_heap_, sampler_heap_, rtv_heap_, dsv_heap_, table_textures_, table_samplers_, table_buffers_);
        keep(pending_copies_, in_flight_, spare_batches_, held_fences_, lists_, retired_lists_, spare_allocators_);
        keep(signatures_, count_signatures_, library_, loaded_, info_, device_);
    }
    mutable std::atomic<bool> removed_{false};
    mutable std::mutex removed_mutex_;
    mutable std::string removed_reason_;
    std::vector<std::unique_ptr<RemovedCommandList>> removed_lists_;
    HANDLE wait_event_ = nullptr;
    std::mutex failure_mutex_;
    std::vector<std::pair<std::uint64_t, HRESULT>> failed_signals_[3];
    HRESULT signal_failure(int q, std::uint64_t completed, std::uint64_t target) {
        std::lock_guard guard(failure_mutex_);
        auto& failures = failed_signals_[q];
        std::erase_if(failures, [completed](const auto& entry) { return entry.first <= completed; });
        return !failures.empty() && failures.front().first <= target ? failures.front().second : S_OK;
    }
    void signal_queue(int q, std::uint64_t value) {
        const HRESULT hr = q == 0 && g_fail_signal.exchange(false) ? E_FAIL : queues_[q]->Signal(fences_[q].Get(), value);
        if (FAILED(hr)) {
            std::lock_guard guard(failure_mutex_);
            failed_signals_[q].emplace_back(value, hr);
        }
    }
    // What brings a queue's ticks onto the graphics queue's clock, in nanoseconds.
    struct QueueClock { double period = 1.0, shift = 0; };
    QueueClock clocks_[3];
    void read_clocks();
    std::int64_t clock_ns(int q, std::uint64_t ticks) const noexcept { return static_cast<std::int64_t>(static_cast<double>(ticks) * clocks_[q].period + clocks_[q].shift); }
    // Frame GPU spans (manual 08): a queue's ring of stamp pairs, each a list before and one after a submission's lists, made at first use.
    static constexpr std::uint32_t kSpanPairs = 512;  // submissions of a queue the GPU holds at once
    struct SpanRing {
        struct Open { std::uint32_t pair; std::uint64_t frame, value; };
        ComPtr<ID3D12QueryHeap> heap;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12CommandAllocator> allocator;
        std::vector<ComPtr<ID3D12GraphicsCommandList>> lists;  // a pair's start and end
        const std::uint64_t* ticks = nullptr;                  // the readback buffer, mapped as long as the ring lives
        std::deque<Open> open;                                 // submitted and not read, oldest first
        std::uint32_t next = 0;
        bool failed = false;
    };
    mutable std::mutex span_mutex_;  // after submit_mutex_
    mutable SpanRing span_rings_[3];
    mutable FrameRuns span_runs_;
    std::atomic<std::uint64_t> span_bytes_{0};
    bool copy_stamps_ = false;  // the copy queue writes timestamps
    bool make_span_ring(int q);
    bool make_span_pair(int q, std::uint32_t pair);
    void collect_spans() const;  // under span_mutex_: hands every pair the GPU is through with to span_runs_, without a wait
    // Under submit_mutex_: runs the lists that `value` will signal, between a pair's stamps while a consumer times the frame.
    void execute(int q, std::uint64_t value, std::vector<ID3D12CommandList*>& lists);
    std::uint64_t pending_wait_[3][3] = {};
    std::vector<std::unique_ptr<D3DCommandList>> lists_;
    std::vector<std::unique_ptr<D3DCommandList>> retired_lists_;  // destroyed while on the GPU, until their Deferred::Backend is released
    // The allocators of lists begun again while their last submit ran: each is reused once its fence completed.
    struct SpareAllocator {
        QueueType queue = QueueType::Graphics;
        std::uint64_t fence = 0;
        ComPtr<ID3D12CommandAllocator> allocator;
    };
    static constexpr std::size_t kSpareAllocatorsPerQueue = 16;  // completed spares kept per queue; running ones are never capped
    mutable std::mutex spare_mutex_;
    std::vector<SpareAllocator> spare_allocators_;
    // Retires an allocator until `fence` completes; completed spares of the queue beyond kSpareAllocatorsPerQueue are let go.
    void retire_allocator(QueueType queue, std::uint64_t fence, ComPtr<ID3D12CommandAllocator> allocator) {
        const std::uint64_t completed = ended_value(queue);
        std::lock_guard lock(spare_mutex_);
        std::size_t idle = 0;
        for (auto it = spare_allocators_.begin(); it != spare_allocators_.end();) {
            if (it->queue == queue && it->fence <= completed && ++idle > kSpareAllocatorsPerQueue) it = spare_allocators_.erase(it);
            else ++it;
        }
        spare_allocators_.push_back(SpareAllocator{queue, fence, std::move(allocator)});
    }
    // A retired allocator of the queue whose work completed, or null: the caller creates one.
    ComPtr<ID3D12CommandAllocator> take_allocator(QueueType queue) {
        const std::uint64_t completed = ended_value(queue);
        std::lock_guard lock(spare_mutex_);
        for (auto it = spare_allocators_.begin(); it != spare_allocators_.end(); ++it) {
            if (it->queue != queue || it->fence > completed) continue;
            ComPtr<ID3D12CommandAllocator> a = std::move(it->allocator);
            spare_allocators_.erase(it);
            return a;
        }
        return nullptr;
    }
    // The pipeline cache: one library per writer in the shared directory (common/device_base.hpp).
    struct LoadedLibrary {
        std::vector<std::uint8_t> blob;  // the library reads its pipelines from these bytes while it lives
        ComPtr<ID3D12PipelineLibrary> library;
    };
    ComPtr<ID3D12PipelineLibrary> library_;  // this device's own: only the pipelines it missed
    std::string library_name_;               // "pipelines-<pid>-<n>", the own library's file stem
    std::vector<LoadedLibrary> loaded_;      // every other writer's library in the directory
    std::unordered_map<std::uint64_t, ID3D12PipelineLibrary*> cached_;  // key: the library holding it (stamped key lists, own stores)
    std::unordered_set<std::uint64_t> own_keys_;                        // in library_
    std::unordered_map<std::uint64_t, std::uint32_t> loaded_index_;     // a key a loaded library lists: add_loaded_archive's index of it
    std::string identity_text_;                                         // adapter ids, driver version and active runtime modes
    std::uint64_t identity_ = 0;
    bool library_dirty_ = false;
    std::unordered_set<std::uint64_t> loading_;  // under cache_mutex_: keys a thread loads from a library outside the lock
    // The library holding `key`, the key marked loading until end_load; null for a miss. Two threads never load one pipeline at once.
    ID3D12PipelineLibrary* begin_load(std::uint64_t key) {
        std::unique_lock lock(cache_mutex_);
        loads_done_.wait(lock, [&] { return !loading_.contains(key); });
        const auto it = cached_.find(key);
        if (it == cached_.end()) return nullptr;
        count_archive_lookups(1);
        loading_.insert(key);
        return it->second;
    }
    void end_load(std::uint64_t key, bool began, bool loaded) {
        {
            std::lock_guard lock(cache_mutex_);
            if (began) loading_.erase(key);
            if (loaded) count_loaded(key);
            else count_pipeline_miss();
        }
        if (began) loads_done_.notify_all();
    }
    // under cache_mutex_: a pipeline that came out of a loaded library is a hit of that library
    void count_loaded(std::uint64_t key) {
        if (const auto it = loaded_index_.find(key); it != loaded_index_.end()) count_pipeline_hit(key, it->second);
    }
    void load_pipeline_libraries(ID3D12Device1* device1, bool debug_active);
    void store_missed(std::uint64_t key, const wchar_t* name, ID3D12PipelineState* state) {  // under cache_mutex_
        if (library_ == nullptr || own_keys_.contains(key)) return;
        if (const HRESULT hr = library_->StorePipeline(name, state); FAILED(hr)) {
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: StorePipeline failed: " + hresult_text(hr) + "; the pipeline compiles again in the next process");
            return;
        }
        own_keys_.insert(key);
        cached_[key] = library_.Get();
        library_dirty_ = true;
    }
    friend class D3DCommandList;
};

namespace {
std::string utf8(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

bool brings_runtime() {
    const HMODULE exe = GetModuleHandleW(nullptr);
    return exe != nullptr && GetProcAddress(exe, "D3D12SDKVersion") != nullptr;
}

// JAGE_D3D12_START_AS=<build>.<revision>,<shader model>: the start answers as that Windows with a card of that shader model (manual 26)
struct StartAs {
    unsigned build = 0, revision = 0, major = 0, minor = 0;
    [[nodiscard]] std::uint32_t shader_model() const noexcept { return major << 4 | minor; }
};
std::optional<StartAs> start_as() {
    StartAs as;
    std::string text;
    if (!platform::get_fault_switch("JAGE_D3D12_START_AS", text) || std::sscanf(text.c_str(), "%u.%u,%u.%u", &as.build, &as.revision, &as.major, &as.minor) != 4) return std::nullopt;
    return as;
}

// What this Windows and this program's folder say; the card's part is the caller's.
Direct3DFacts program_facts() {
    Direct3DFacts facts;
    const wchar_t* key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    wchar_t build[32] = {};
    DWORD build_bytes = sizeof build, revision = 0, revision_bytes = sizeof revision;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, build, &build_bytes) == ERROR_SUCCESS &&
        RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UBR", RRF_RT_REG_DWORD, nullptr, &revision, &revision_bytes) == ERROR_SUCCESS) {
        facts.build = static_cast<std::uint32_t>(std::wcstoul(build, nullptr, 10));
        facts.revision = revision;
    }
    if (const auto as = start_as()) { facts.build = as->build; facts.revision = as->revision; }
    facts.own_runtime = brings_runtime();
    if (!facts.own_runtime) return facts;
    std::vector<wchar_t> path(32768);
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (n == 0 || n >= path.size()) return facts;
    std::wstring file(path.data(), n);
    file.erase(file.find_last_of(L"\\/") + 1);
    file += L"D3D12\\D3D12Core.dll";
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) facts.missing_file = utf8(file);
    return facts;
}

// 0x65 for 6.5, the highest shader model the device answers; 0 when it answers none
std::uint32_t highest_shader_model(ID3D12Device* device) {
    for (const auto model : {D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5, D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3,
                             D3D_SHADER_MODEL_6_2, D3D_SHADER_MODEL_6_1, D3D_SHADER_MODEL_6_0, D3D_SHADER_MODEL_5_1}) {
        D3D12_FEATURE_DATA_SHADER_MODEL sm{model};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm))) return static_cast<std::uint32_t>(sm.HighestShaderModel);
    }
    return 0;
}
}  // namespace

bool D3DDevice::init() {
    note_native_device_failure({});
    UINT factory_flags = 0;
    if (std::string at; platform::get_fault_switch("JAGE_D3D12_REMOVE_AT_SUBMIT", at)) d3d12_faults::remove_at_submit(std::strtoull(at.c_str(), nullptr, 10));
    if (validation_) {
        // device-removed extended data: breadcrumbs and the faulting address reach core::emit on removal
        ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred)))) {
            dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> names;  // the markers' names beside the breadcrumbs: Windows 10 2004 and newer
            if (SUCCEEDED(dred.As(&names))) names->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        }
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
            // the switch is the process's: set for every validating device, so one test's choice does not carry into the next device
            ComPtr<ID3D12Debug1> gpu;
            if (SUCCEEDED(debug.As(&gpu))) {
                gpu->SetEnableGPUBasedValidation(desc_.gpu_validation ? TRUE : FALSE);
                g_gpu_validation_enabled.store(desc_.gpu_validation, std::memory_order_relaxed);
            }
            else if (desc_.gpu_validation) core::emit(core::Severity::Warning, "rhi", "GPU-based validation requested but the D3D12 debug layer has no ID3D12Debug1");
        }
        else core::emit(core::Severity::Warning, "rhi", "validation requested but the D3D12 debug layer is not installed: " + d3d12_runtime::layer_help(brings_runtime()) + " to get it");
    }
    ComPtr<IDXGIFactory6> factory;
    if (const HRESULT hr = CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(&factory)); FAILED(hr)) {
        const std::string why = "no DXGI factory: CreateDXGIFactory2 failed: " + hresult_text(hr);
        core::emit(core::Severity::Warning, "rhi", why);
        note_native_device_failure(why);
        return false;
    }
    std::string software_switch, no_fallback_switch;
    const bool software = desc_.software_adapter || (platform::get_env("JAGE_D3D12_SOFTWARE", software_switch) && !software_switch.empty() && software_switch != "0");
    const bool no_fallback = platform::get_env("JAGE_D3D12_NO_SOFTWARE_FALLBACK", no_fallback_switch) && !no_fallback_switch.empty() && no_fallback_switch != "0";
    const bool allow_software = desc_.allow_software && !no_fallback;
    std::string failed_hardware_name;
    HRESULT failed_hardware_hr = S_OK;
    bool hardware_failed = false;
    bool given_up = false;
    std::string lost_by;
    // the start ends here: the technical line for the log, and the text for a person where the machine is the cause
    const auto refuse = [&](core::Severity severity, std::string why, bool machine = true) {
        Direct3DFacts facts = program_facts();
        facts.card = hardware_failed ? failed_hardware_name : caps_.software ? std::string() : caps_.device_name;
        if (hardware_failed) facts.card_error = hresult_text(failed_hardware_hr);
        if (device_ != nullptr) {
            const auto as = start_as();
            facts.shader_model = as ? as->shader_model() : highest_shader_model(device_.Get());
            D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
            (void)device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options);
            facts.binding_tier = static_cast<std::uint32_t>(options.ResourceBindingTier);
        }
        if (std::string program = direct3d_program_shortfall(facts); !program.empty()) why = std::move(program);
        why += " (" + direct3d_facts_text(facts) + ")";
        core::emit(severity, "rhi", why);
        note_native_device_failure(why, machine ? direct3d_refusal(facts) : DeviceRefusal{});
        return false;
    };
    const auto make_device = [&](IDXGIAdapter1* on, const DXGI_ADAPTER_DESC1* desc) -> HRESULT {
        if (desc != nullptr && left_adapters().contains(desc->AdapterLuid, &lost_by)) {
            given_up = true;
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        if (const HRESULT hr = D3D12CreateDevice(on, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device_)); FAILED(hr)) return hr;
        adapter_luid_ = device_->GetAdapterLuid();
        if (left_adapters().contains(adapter_luid_, &lost_by)) {
            given_up = true;
            device_ = nullptr;
            return DXGI_ERROR_DEVICE_REMOVED;
        }
        const HRESULT state = device_->GetDeviceRemovedReason();
        if (FAILED(state)) device_ = nullptr;
        return state;
    };
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 ad{};
        if (FAILED(adapter->GetDesc1(&ad))) continue;
        if (d3d12_software_adapter(ad.Flags, ad.VendorId, ad.DeviceId) != software) continue;
        const HRESULT hr = make_device(adapter.Get(), &ad);
        if (SUCCEEDED(hr) && device_ != nullptr) {
            caps_.device_name = narrow(ad.Description);
            caps_.vendor_id = static_cast<std::uint32_t>(ad.VendorId);
            caps_.device_id = static_cast<std::uint32_t>(ad.DeviceId);
            caps_.device_memory = ad.DedicatedVideoMemory;
            caps_.software = d3d12_software_adapter(ad.Flags, ad.VendorId, ad.DeviceId);
            LARGE_INTEGER umd{};
            (void)adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
            if (umd.QuadPart != 0) {
                const std::uint64_t v = static_cast<std::uint64_t>(umd.QuadPart);
                char ver[32];
                std::snprintf(ver, sizeof ver, "%u.%u.%u.%u", static_cast<unsigned>((v >> 48) & 0xFFFFu), static_cast<unsigned>((v >> 32) & 0xFFFFu),
                              static_cast<unsigned>((v >> 16) & 0xFFFFu), static_cast<unsigned>(v & 0xFFFFu));
                caps_.driver_version = ver;
            }
            char ids[96];
            std::snprintf(ids, sizeof ids, "%04x:%04x:%08x:%02x driver %016llx", static_cast<unsigned>(ad.VendorId), static_cast<unsigned>(ad.DeviceId), static_cast<unsigned>(ad.SubSysId),
                          static_cast<unsigned>(ad.Revision), static_cast<unsigned long long>(umd.QuadPart));
            identity_text_ = ids;
            break;
        }
        if (!software && !hardware_failed) {
            hardware_failed = true;
            failed_hardware_name = narrow(ad.Description);
            failed_hardware_hr = hr;
        }
        device_ = nullptr;
    }
    if (device_ == nullptr && (allow_software || software)) {
        // no hardware adapter (CI virtual machines), or fallback after every hardware adapter failed: WARP
        ComPtr<IDXGIAdapter1> warp;
        DXGI_ADAPTER_DESC1 ad{};
        const bool found = SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)));
        const bool described = found && SUCCEEDED(warp->GetDesc1(&ad));
        if (found && SUCCEEDED(make_device(warp.Get(), described ? &ad : nullptr))) {
            caps_.device_name = "Microsoft Basic Render Driver (WARP)";
            if (described) {
                caps_.vendor_id = static_cast<std::uint32_t>(ad.VendorId);
                caps_.device_id = static_cast<std::uint32_t>(ad.DeviceId);
            }
            caps_.software = !described || d3d12_software_adapter(ad.Flags, ad.VendorId, ad.DeviceId);
            LARGE_INTEGER umd{};
            (void)warp->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
            if (umd.QuadPart != 0) {
                const std::uint64_t v = static_cast<std::uint64_t>(umd.QuadPart);
                char ver[32];
                std::snprintf(ver, sizeof ver, "%u.%u.%u.%u", static_cast<unsigned>((v >> 48) & 0xFFFFu), static_cast<unsigned>((v >> 32) & 0xFFFFu),
                              static_cast<unsigned>((v >> 16) & 0xFFFFu), static_cast<unsigned>(v & 0xFFFFu));
                caps_.driver_version = ver;
            }
            identity_text_ = "warp driver " + std::to_string(umd.QuadPart);
            if (!software && hardware_failed) {
                core::emit(core::Severity::Warning, "rhi",
                           "D3D12 hardware adapter '" + failed_hardware_name + "' failed D3D12CreateDevice (" + hresult_text(failed_hardware_hr) + "); falling back to WARP");
            }
        }
    }
    if (device_ == nullptr) {
        std::string why;
        if (hardware_failed) why = "D3D12 hardware adapter '" + failed_hardware_name + "' failed D3D12CreateDevice (" + hresult_text(failed_hardware_hr) + "). ";
        if (given_up) why += d3d12_runtime::given_up_text(lost_by);
        else why += !allow_software && !software ? "no hardware D3D12 device at feature level 12_0; software fallback is refused. Update the graphics driver or use a graphics card with Direct3D 12" : "no D3D12 device at feature level 12_0";
        return refuse(core::Severity::Warning, std::move(why), !given_up);
    }
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    const auto as = start_as();
    if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof sm)) || sm.HighestShaderModel < D3D_SHADER_MODEL_6_6 || (as && as->shader_model() < 0x66))
        return refuse(core::Severity::Error, caps_.device_name + " lacks Shader Model 6.6. Update the graphics driver or use a compatible graphics card");
    D3D12_FEATURE_DATA_D3D12_OPTIONS opts{};
    (void)device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opts, sizeof opts);
    if (opts.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3)
        return refuse(core::Severity::Error, caps_.device_name + " lacks resource binding tier 3. Update the graphics driver or use a compatible graphics card");
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 opts3{};
    (void)device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &opts3, sizeof opts3);
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 opts5{};
    (void)device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opts5, sizeof opts5);
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 opts7{};
    (void)device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opts7, sizeof opts7);
    D3D12_FEATURE_DATA_ARCHITECTURE arch{};
    (void)device_->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE, &arch, sizeof arch);
    caps_.async_copy = true;
    caps_.backend = Backend::D3D12;
    caps_.shader_code = ShaderCode::Dxil;
    caps_.unified_memory = arch.UMA != 0;
    DXGI_QUERY_VIDEO_MEMORY_INFO local_memory{};
    if (SUCCEEDED(factory->EnumAdapterByLuid(adapter_luid_, IID_PPV_ARGS(&budget_adapter_))) &&
        SUCCEEDED(budget_adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local_memory)))
        caps_.local_memory_budget = local_memory.Budget;
    caps_.raytracing = opts5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0;
    caps_.mesh_shaders = opts7.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
    caps_.max_texture_size = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    caps_.max_texture_layers = D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
    caps_.max_compute_invocations = D3D12_CS_THREAD_GROUP_MAX_THREADS_PER_GROUP;
    caps_.max_compute_shared_bytes = D3D12_CS_TGSM_REGISTER_COUNT * 4;
    caps_.max_compute_storage_blocks = 64;
    caps_.max_compute_image_uniforms = 64;
    caps_.draw_count = true;  // ExecuteIndirect's count buffer and root constants: every D3D12 device
    caps_.wireframe_fill = true;
    caps_.depth_resolve_farthest = false;  // ResolveSubresourceRegion with the maximum mode loses the WARP device
    caps_.shader_barycentrics = opts3.BarycentricsSupported != FALSE;
    caps_.hdr_targets = supports_format(Format::RGBA16Float, TextureUsage::RenderTarget | TextureUsage::Sampled);
    caps_.sample_counts = target_sample_counts(desc_.target_limits, caps_.sample_counts);
    caps_.storage_textures = caps_.fragment_storage_textures = true;  // feature level 12_0: typed UAV stores in every stage
    ComPtr<ID3D12InfoQueue> active_queue;
    const bool hidden_queue = validation_ && g_hide_debug_queue.exchange(false, std::memory_order_acq_rel);
    const bool debug_active = !hidden_queue && SUCCEEDED(device_.As(&active_queue));
    if (validation_ && !debug_active) {
        std::string required;
        if (platform::get_env("JAGE_REQUIRE_D3D12_LAYER", required) && !required.empty() && required != "0") {
            const std::string reason = "JAGE_REQUIRE_D3D12_LAYER asks for the D3D12 debug layer and there is none: " + d3d12_runtime::layer_help(brings_runtime()) + " or run without JAGE_REQUIRE_D3D12_LAYER";
            note_native_device_failure(reason);
            core::emit(core::Severity::Error, "rhi", reason);
            return false;
        }
    }
    gpu_validation_ = debug_active && g_gpu_validation_enabled.load(std::memory_order_relaxed);
    if (validation_ && debug_active) {
        info_ = active_queue;
        g_validation_devices.fetch_add(1, std::memory_order_relaxed);
        if (gpu_validation_) g_gpu_validation_devices.fetch_add(1, std::memory_order_relaxed);
        // expected by design: a pipeline-library miss, a cached library of another driver or adapter (skipped), clears to a non-optimised colour, unbound outputs
        D3D12_MESSAGE_ID quiet[] = {D3D12_MESSAGE_ID_LOADPIPELINE_NAMENOTFOUND, D3D12_MESSAGE_ID_CREATEPIPELINELIBRARY_DRIVERVERSIONMISMATCH, D3D12_MESSAGE_ID_CREATEPIPELINELIBRARY_ADAPTERVERSIONMISMATCH,
                                    D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE, D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
                                    D3D12_MESSAGE_ID_CREATEGRAPHICSPIPELINESTATE_RENDERTARGETVIEW_NOT_SET};
        D3D12_INFO_QUEUE_FILTER filter{};
        filter.DenyList.NumIDs = static_cast<UINT>(std::size(quiet));
        filter.DenyList.pIDList = quiet;
        (void)info_->AddStorageFilterEntries(&filter);
        if (IsDebuggerPresent()) {
            // a break without a debugger is a crash; without one the messages reach core::emit instead
            info_->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            info_->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
        }
    }
    const D3D12_COMMAND_LIST_TYPE types[3] = {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY};
    for (int q = 0; q < 3; ++q) {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = types[q];
        if (const HRESULT hr = device_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queues_[q])); FAILED(hr)) return fail_call("init: CreateCommandQueue failed", hr);
        if (const HRESULT hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fences_[q])); FAILED(hr)) return fail_call("init: CreateFence failed", hr);
        queues_[q]->SetName(q == 0 ? L"jage graphics" : q == 1 ? L"jage compute" : L"jage copy");
    }
    wait_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (wait_event_ == nullptr) return false;
    copy_stamps_ = opts3.CopyQueueTimestampQueriesSupported != FALSE;
    read_clocks();
    // descriptor heaps: one shader-visible heap for textures and buffers, one for samplers
    samplers_idx_.reset(desc_.bindless_samplers);
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = desc_.bindless_textures + desc_.bindless_buffers + kParameterViews;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    views_idx_.reset(kParameterViews);
    if (const HRESULT hr = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&resource_heap_)); FAILED(hr)) return fail_call("init: CreateDescriptorHeap failed for the resource heap", hr);
    // null SRV and UAV descriptors for the parameter textures a pass leaves unbound (binding tiers 1 and 2 need every table populated)
    {
        resource_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        null_srv_ = desc_.bindless_textures + desc_.bindless_buffers + views_idx_.allocate();
        null_uav_ = desc_.bindless_textures + desc_.bindless_buffers + views_idx_.allocate();
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        device_->CreateShaderResourceView(nullptr, &sv, resource_cpu(null_srv_));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device_->CreateUnorderedAccessView(nullptr, nullptr, &uv, resource_cpu(null_uav_));
    }
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    hd.NumDescriptors = std::min<std::uint32_t>(desc_.bindless_samplers, 2048);
    if (const HRESULT hr = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&sampler_heap_)); FAILED(hr)) return fail_call("init: CreateDescriptorHeap failed for the sampler heap", hr);
    samplers_idx_.reset(hd.NumDescriptors);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = kRtvRing + 1;  // the ring, then the upload batch's own view
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (const HRESULT hr = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)); FAILED(hr)) return fail_call("init: CreateDescriptorHeap failed for the render target views", hr);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    hd.NumDescriptors = kDsvRing;
    if (const HRESULT hr = device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap_)); FAILED(hr)) return fail_call("init: CreateDescriptorHeap failed for the depth views", hr);
    resource_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    sampler_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    rtv_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    dsv_inc_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    // bindless tables in upload memory, persistently mapped
    auto make_table = [&](std::uint32_t entries, ComPtr<ID3D12Resource>& res, void*& mapped, const wchar_t* name) {
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = static_cast<UINT64>(table_bytes(entries));
        rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT made = S_OK;
        res = create_committed(D3D12_HEAP_TYPE_UPLOAD, rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, {}, &made);
        if (res == nullptr) return fail_call("init: CreateCommittedResource failed for a bindless table", made);
        res->SetName(name);
        if (const HRESULT hr = res->Map(0, nullptr, &mapped); FAILED(hr)) return fail_call("init: Map failed for a bindless table", hr);
        std::memset(mapped, 0, static_cast<std::size_t>(rd.Width));
        return true;
    };
    if (!make_table(kBindlessTableTextures, table_textures_, table_textures_mapped_, L"jage bindless textures")) return false;
    if (!make_table(kBindlessTableSamplers, table_samplers_, table_samplers_mapped_, L"jage bindless samplers")) return false;
    if (!make_table(kBindlessTableBuffers, table_buffers_, table_buffers_mapped_, L"jage bindless buffers")) return false;
    tables_allocated_bytes_ = resource_allocation_bytes(table_textures_.Get()) + resource_allocation_bytes(table_samplers_.Get()) + resource_allocation_bytes(table_buffers_.Get());
    textures_idx_.reset(desc_.bindless_textures, desc_.bindless_global, table_textures_mapped_);
    texture_table_ = &textures_idx_;
    buffers_idx_.reset(desc_.bindless_buffers, desc_.bindless_global, table_buffers_mapped_);
    caps_.bindless_textures = textures_idx_.capacity();
    caps_.bindless_global = textures_idx_.global();
    cache_dir_ = pipeline_cache_folder("d3d12");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    (void)platform::create_directories(cache_dir_);
    ComPtr<ID3D12Device1> device1;
    if (SUCCEEDED(device_.As(&device1))) load_pipeline_libraries(device1.Get(), debug_active);
    const core::DeviceMemoryModel mem_model = caps_.software ? core::DeviceMemoryModel::SoftwareHostMemory : core::DeviceMemoryModel::SeparateDeviceMemory;
    memory_source_ = make_memory_device_source(this, "D3D12 committed resources", mem_model, 0);
    return true;
}

namespace {
// Hash the loaded module's VERSIONINFO, independent of its install directory.
std::uint64_t module_version(const wchar_t* name) {
    const HMODULE module = GetModuleHandleW(name);
    if (module == nullptr) return 0;
    const HRSRC resource = FindResourceW(module, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));
    if (resource == nullptr) return 0;
    const HGLOBAL loaded = LoadResource(module, resource);
    const void* bytes = loaded != nullptr ? LockResource(loaded) : nullptr;
    return bytes != nullptr ? core::xxh64(bytes, SizeofResource(module, resource)) : 0;
}

}  // namespace

// Each device writes a library of its own and looks up every library in the directory.
void D3DDevice::load_pipeline_libraries(ID3D12Device1* device1, bool debug_active) {
    // remove the legacy single shared library
    (void)platform::remove_file(platform::join(cache_dir_, "pipelines.bin"));
    (void)platform::remove_file(platform::join(cache_dir_, "keys.txt"));
    if (const HRESULT hr = device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_)); FAILED(hr)) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: CreatePipelineLibrary failed: " + hresult_text(hr) + "; this device caches no pipelines");
        return;
    }
    library_name_ = new_pipeline_archive_name(cache_dir_, ".bin");
    d3d12_runtime::PipelineRuntime runtime;
    if (brings_runtime()) runtime.sdk = d3d12_runtime::kSdkVersion;
    runtime.loader = module_version(L"d3d12.dll");
    runtime.core = module_version(L"D3D12Core.dll");
    if (caps_.software) runtime.warp = module_version(L"d3d10warp.dll");
    runtime.debug = debug_active;
    runtime.gpu_validation = gpu_validation_;
    identity_text_ = runtime.driver_key(identity_text_);
    identity_ = pipeline_device_identity("d3d12", caps_.device_name, identity_text_);
    std::uint32_t ignored = 0;
    const std::vector<PipelineArchiveEntry> files = list_pipeline_archives(cache_dir_, ".bin", identity_, ignored);
    loaded_.reserve(files.size());
    for (const PipelineArchiveEntry& f : files) {
        const std::string path = platform::join(cache_dir_, f.name);
        LoadedLibrary l;
        if (!platform::read_file(path, l.blob)) continue;  // pruned by another process in between
        // replaced since its key list was read: the next start takes it
        if (l.blob.empty() || !pipeline_archive_matches(f, l.blob)) { ++ignored; continue; }
        const MessageMark mark = message_mark();
        const HRESULT hr = device1->CreatePipelineLibrary(l.blob.data(), l.blob.size(), IID_PPV_ARGS(&l.library));
        // another driver or adapter wrote it under this identity: left to the pruning
        if (hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH || hr == D3D12_ERROR_ADAPTER_NOT_FOUND) { ++ignored; continue; }
        if (FAILED(hr)) {
            ++ignored;
            if (hr == E_INVALIDARG) drain_messages(nullptr, mark, true);
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + f.name + " could not be loaded: CreatePipelineLibrary failed: "
                       + hresult_text(hr) + " (" + identity_text_ + "); removed, its pipelines compile again");
            (void)platform::remove_file(path);
            continue;
        }
        const std::uint32_t index = add_loaded_archive(f.name, f.keys.size());
        for (const std::uint64_t k : f.keys) {
            if (cached_.emplace(k, l.library.Get()).second) loaded_index_.emplace(k, index);
        }
        loaded_.push_back(std::move(l));
    }
    cache_stats_.ignored.store(ignored, std::memory_order_relaxed);
}

ComPtr<ID3D12Resource> D3DDevice::create_committed(D3D12_HEAP_TYPE heap, const D3D12_RESOURCE_DESC& rd, D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, std::string_view name, HRESULT* result) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    ComPtr<ID3D12Resource> res;
    const HRESULT hr = device_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, clear, IID_PPV_ARGS(&res));
    if (result != nullptr) *result = hr;
    if (FAILED(hr)) return nullptr;
    if (!name.empty()) res->SetName(wide(name).c_str());
    return res;
}

void D3DDevice::append_upload(UploadCopy&& c, std::uint64_t bytes) {
    bool over_pending = false, over_flight = false;
    {
        std::lock_guard lock(upload_mutex_);
        reclaim_locked();
        pending_copies_.push_back(std::move(c));
        pending_bytes_ += bytes;
        uploads_.pending.store(pending_bytes_, std::memory_order_relaxed);
        over_pending = pending_bytes_ > desc_.upload_pending_cap;
        over_flight = in_flight_bytes_ > desc_.upload_in_flight_cap;
    }
    if (over_pending || over_flight) make_room(over_pending);
}

void D3DDevice::reclaim_locked() {
    const std::uint64_t done = ended_value(QueueType::Graphics);
    while (!in_flight_.empty() && in_flight_.front().value <= done) {
        UploadBatch b = std::move(in_flight_.front());
        in_flight_.pop_front();
        b.copies.clear();
        in_flight_bytes_ -= b.bytes;
        uploads_.reclaimed.fetch_add(b.bytes, std::memory_order_relaxed);
        b.bytes = b.value = 0;
        spare_batches_.push_back(std::move(b));
    }
    uploads_.set_in_flight(in_flight_bytes_);
}

void D3DDevice::drop_copies(std::vector<UploadCopy>& copies, std::uint64_t bytes, std::string_view where, bool lost) {
    if (work_left()) leave(copies);
    copies.clear();
    uploads_.dropped.fetch_add(bytes, std::memory_order_relaxed);
    if (lost && !uploads_closed_.exchange(true, std::memory_order_acq_rel))
        core::emit(core::Severity::Error, "rhi", "the copies of creates with data and the clears at creation pending at " + std::string(where) + " were dropped (" + std::to_string(bytes) + " bytes); a create with data after it makes nothing");
}

void D3DDevice::flush_locked() {
    std::vector<UploadCopy> copies;
    std::uint64_t bytes = 0;
    {
        std::lock_guard lock(upload_mutex_);
        copies.swap(pending_copies_);
        bytes = std::exchange(pending_bytes_, 0);
        uploads_.pending.store(0, std::memory_order_relaxed);
    }
    if (copies.empty()) return;
    if (gone()) { drop_copies(copies, bytes, "a removed device", true); return; }
    UploadBatch batch;
    {
        std::lock_guard lock(upload_mutex_);
        if (!spare_batches_.empty()) {
            batch = std::move(spare_batches_.back());
            spare_batches_.pop_back();
        }
    }
    HRESULT hr = S_OK;
    const MessageMark mark = message_mark();
    if (batch.allocator == nullptr) {
        hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&batch.allocator));
        if (SUCCEEDED(hr)) hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, batch.allocator.Get(), nullptr, IID_PPV_ARGS(&batch.list));
        if (SUCCEEDED(hr)) batch.list->SetName(L"jage uploads");
    } else {
        hr = batch.allocator->Reset();
        if (SUCCEEDED(hr)) hr = batch.list->Reset(batch.allocator.Get(), nullptr);
    }
    if (FAILED(hr)) {
        (void)fail_call("uploads: CreateCommandList failed", hr, mark);
        const bool lost = gone();
        drop_copies(copies, bytes, lost ? "a removed device" : "a failed command list", lost);
        return;
    }
    std::vector<D3D12_RESOURCE_BARRIER> after;
    after.reserve(copies.size());
    std::vector<D3D12_RESOURCE_BARRIER> to_target;
    std::unordered_set<ID3D12Resource*> filled;
    for (const UploadCopy& c : copies) {
        if (c.clear_format == DXGI_FORMAT_UNKNOWN) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = c.dst.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        to_target.push_back(b);
    }
    if (!to_target.empty()) {
        batch.list->ResourceBarrier(static_cast<UINT>(to_target.size()), to_target.data());
        const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (const UploadCopy& c : copies) {
            if (c.clear_format == DXGI_FORMAT_UNKNOWN) continue;
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = c.clear_format;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            const D3D12_CPU_DESCRIPTOR_HANDLE rtv = batch_rtv();
            device_->CreateRenderTargetView(c.dst.Get(), &rv, rtv);
            batch.list->ClearRenderTargetView(rtv, zero, 0, nullptr);
            if (c.after == ResourceState::RenderTarget) continue;
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = c.dst.Get();
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
            b.Transition.StateAfter = resource_state(c.after);
            after.push_back(b);
        }
        uploads_.clears.fetch_add(to_target.size(), std::memory_order_relaxed);
    }
    for (const UploadCopy& c : copies) {
        if (c.clear_format != DXGI_FORMAT_UNKNOWN) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = c.dst.Get();
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (!c.texture) {
            batch.list->CopyBufferRegion(c.dst.Get(), c.at, c.staging.Get(), c.from, c.size);
            b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
            if (filled.insert(c.dst.Get()).second) after.push_back(b);  // several fills of one buffer: one way back
            continue;
        }
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = c.staging.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Footprint = c.footprint;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = c.dst.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        batch.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        // the texture stays in COPY_DEST, which the caller transitions as the reference set does, unless it asked ShaderRead
        if (c.after == ResourceState::ShaderRead) {
            b.Transition.StateAfter = resource_state(ResourceState::ShaderRead);
            after.push_back(b);
        }
    }
    if (!after.empty()) batch.list->ResourceBarrier(static_cast<UINT>(after.size()), after.data());
    const MessageMark close_mark = message_mark();
    if (const HRESULT closed = batch.list->Close(); FAILED(closed)) {
        (void)fail_call("uploads: Close failed", closed, close_mark);
        const bool lost = gone();
        drop_copies(copies, bytes, lost ? "a removed device" : "a failed command list", lost);
        return;
    }
    std::vector<ID3D12CommandList*> lists{batch.list.Get()};
    const std::uint64_t value = ++submitted_[0];
    execute(0, value, lists);
    signal_queue(0, value);
    newest_batch_ = value;
    batch.value = value;
    batch.bytes = bytes;
    batch.copies = std::move(copies);
    std::lock_guard lock(upload_mutex_);
    in_flight_bytes_ += bytes;
    in_flight_.push_back(std::move(batch));
    uploads_.batches.fetch_add(1, std::memory_order_relaxed);
    reclaim_locked();
}

void D3DDevice::make_room(bool flush) {
    for (;;) {
        std::uint64_t oldest = 0;
        {
            std::lock_guard lock(upload_mutex_);
            reclaim_locked();
            if (in_flight_.empty() || in_flight_bytes_ + (flush ? pending_bytes_ : 0) <= desc_.upload_in_flight_cap) break;
            oldest = in_flight_.front().value;
        }
        uploads_.cap_waits.fetch_add(1, std::memory_order_relaxed);
        wait(QueueType::Graphics, oldest);
        if (ended_value(QueueType::Graphics) < oldest) break;  // the wait gave up: the device reported why
    }
    if (!flush) return;
    std::lock_guard lock(submit_mutex_);
    flush_locked();
}

BufferHandle D3DDevice::create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) {
    if (gone()) return {};
    if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
    if (!check(initial.empty() || initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = (desc.usage & BufferUsage::Constant) ? (desc.size + 255) & ~std::uint64_t{255} : desc.size;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if ((desc.usage & BufferUsage::Storage) && desc.memory == MemoryKind::Device) rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_TYPE heap = desc.memory == MemoryKind::Upload ? D3D12_HEAP_TYPE_UPLOAD : desc.memory == MemoryKind::Readback ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
    // a Device buffer starts in COMMON (D3D12 ignores another state for a buffer): its batch copy promotes it to COPY_DEST
    const D3D12_RESOURCE_STATES state = desc.memory == MemoryKind::Upload ? D3D12_RESOURCE_STATE_GENERIC_READ : desc.memory == MemoryKind::Readback ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
    D3DBuffer b;
    b.desc = desc;
    b.name = std::string(desc.name);
    b.desc.name = b.name;
    HRESULT made = S_OK;
    const MessageMark made_mark = message_mark();
    b.resource = create_committed(heap, rd, state, nullptr, b.name, &made);
    if (b.resource == nullptr && desc.may_fail && made == E_OUTOFMEMORY) return {};
    if (b.resource == nullptr) { (void)fail_call("create_buffer: CreateCommittedResource failed", made, made_mark); return {}; }
    b.allocated_bytes = resource_allocation_bytes(b.resource.Get());
    if (heap != D3D12_HEAP_TYPE_DEFAULT) {
        const MessageMark mark = message_mark();
        if (const HRESULT hr = b.resource->Map(0, nullptr, &b.mapped); FAILED(hr)) { (void)fail_call("create_buffer: map failed", hr, mark); return {}; }
        if (!initial.empty()) std::memcpy(b.mapped, initial.data(), initial.size());
    }
    UploadCopy copy;
    if (heap == D3D12_HEAP_TYPE_DEFAULT && !initial.empty()) {
        D3D12_RESOURCE_DESC sd = rd;
        sd.Flags = D3D12_RESOURCE_FLAG_NONE;
        HRESULT staged = S_OK;
        const MessageMark staged_mark = message_mark();
        copy.staging = create_committed(D3D12_HEAP_TYPE_UPLOAD, sd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, "staging", &staged);
        void* p = nullptr;
        if (copy.staging == nullptr) { (void)fail_call("create_buffer: the staging buffer's CreateCommittedResource failed", staged, staged_mark); return {}; }
        copy.staging_allocated_bytes = resource_allocation_bytes(copy.staging.Get());
        const MessageMark mark = message_mark();
        if (const HRESULT hr = copy.staging->Map(0, nullptr, &p); FAILED(hr)) { (void)fail_call("create_buffer: staging map failed", hr, mark); return {}; }
        std::memcpy(p, initial.data(), initial.size());
        copy.staging->Unmap(0, nullptr);
        copy.dst = b.resource;
        copy.size = initial.size();
    }
    if (desc.usage & BufferUsage::Bindless) {
        b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
        if (b.bindless != kInvalidBindless) {
            b.heap_index = desc_.bindless_textures + b.bindless;
            const D3D12_SHADER_RESOURCE_VIEW_DESC sv = bindless_srv(desc);
            device_->CreateShaderResourceView(b.resource.Get(), &sv, resource_cpu(b.heap_index));
            { const std::uint32_t entry[2] = {b.heap_index, 0}; buffers_idx_.write(b.bindless, entry); }
        }
    }
    if (copy.staging != nullptr) {
        count_create_with_data(desc.name);
        append_upload(std::move(copy), initial.size());
    }
    count_buffer_created();
    const std::uint64_t bytes = b.allocated_bytes;
    const BufferHandle h{buffers_.allocate(std::move(b))};
    account_buffer_created(bytes);
    return h;
}

bool D3DDevice::fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    if (gone()) return false;
    const D3DBuffer* b = buffers_.get(h);
    if (!check_fill(b != nullptr ? &b->desc : nullptr, offset, bytes.size())) return false;
    StagingPages::Range r = fill_pages_.take(*this, bytes.size(), "fill-staging");
    const D3DBuffer* staging = r.to != nullptr ? buffers_.get(r.buffer) : nullptr;
    if (staging == nullptr) return false;
    std::memcpy(r.to, bytes.data(), bytes.size());
    UploadCopy copy;
    copy.staging = staging->resource;
    copy.dst = b->resource;
    copy.size = bytes.size();
    copy.from = r.offset;
    copy.at = offset;
    copy.lease = std::move(r.lease);
    uploads_.fills.fetch_add(1, std::memory_order_relaxed);
    append_upload(std::move(copy), bytes.size());
    return true;
}

bool D3DDevice::clear_at_creation(TextureHandle texture, ResourceState after) {
    if (gone()) return false;
    const D3DTexture* t = textures_.get(texture);
    if (!check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after)) return false;
    UploadCopy c;
    c.dst = t->resource;
    c.after = after;
    c.clear_format = dxgi_format(t->desc.format);
    append_upload(std::move(c), 0);
    return true;
}

TextureHandle D3DDevice::create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) {
    if (gone()) return {};
    if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
    if (!check_upload_state(desc)) return {};
    if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0, "create_texture: empty extent")) return {};
    if (!check(desc.format != Format::Unknown, "create_texture: unknown format")) return {};
    if (!check((desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)) == 0 || supports_format(desc.format, desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)),
               "create_texture: the D3D12 device cannot write " + std::string(format_name(desc.format)) + ((desc.usage & TextureUsage::StorageRead) != 0 ? " read-write" : "") + " in shaders")) return {};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = desc.type == TextureType::Texture3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = desc.width;
    rd.Height = desc.height;
    rd.DepthOrArraySize = static_cast<UINT16>(desc.type == TextureType::Texture3D ? desc.depth : desc.type == TextureType::TextureCube ? desc.layers * 6 : desc.layers);
    rd.MipLevels = static_cast<UINT16>(desc.mips);
    rd.Format = resource_format(desc.format);
    rd.SampleDesc.Count = desc.samples;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (desc.usage & TextureUsage::RenderTarget) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (desc.usage & TextureUsage::DepthStencil) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (desc.usage & TextureUsage::Storage) rd.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_CLEAR_VALUE clear{};
    const D3D12_CLEAR_VALUE* clear_ptr = nullptr;
    if (desc.usage & TextureUsage::DepthStencil) { clear.Format = dxgi_format(desc.format); clear.DepthStencil.Depth = 1.0f; clear_ptr = &clear; }
    else if (desc.usage & TextureUsage::RenderTarget) { clear.Format = dxgi_format(desc.format); clear_ptr = &clear; }
    D3DTexture t;
    t.desc = desc;
    t.name = std::string(desc.name);
    t.desc.name = t.name;
    HRESULT made = S_OK;
    const MessageMark made_mark = message_mark();
    t.resource = create_committed(D3D12_HEAP_TYPE_DEFAULT, rd, initial.empty() ? D3D12_RESOURCE_STATE_COMMON : D3D12_RESOURCE_STATE_COPY_DEST, clear_ptr, t.name, &made);
    if (t.resource == nullptr) { (void)fail_call("create_texture: CreateCommittedResource failed", made, made_mark); return {}; }
    t.allocated_bytes = resource_allocation_bytes(t.resource.Get());
    UploadCopy copy;
    std::uint64_t staged = 0;
    if (!initial.empty()) {
        std::uint32_t row, w, h, depth;
        const std::uint64_t bytes = mip_bytes(desc, 0, row);
        mip_extent(desc, 0, w, h, depth);
        if (!check(initial.size() >= bytes, "create_texture: initial data smaller than mip 0")) return {};
        // D3D12 footprints need rows aligned to 256 bytes; a compressed format's rows are its block rows
        const std::uint32_t aligned_row = (row + 255u) & ~255u, rows = copy_rows(desc.format, h);
        D3D12_RESOURCE_DESC sd{};
        sd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        sd.Width = static_cast<UINT64>(aligned_row) * rows * depth;
        sd.Height = 1; sd.DepthOrArraySize = 1; sd.MipLevels = 1;
        sd.SampleDesc.Count = 1;
        sd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        HRESULT staged_hr = S_OK;
        const MessageMark staged_mark = message_mark();
        copy.staging = create_committed(D3D12_HEAP_TYPE_UPLOAD, sd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, "staging", &staged_hr);
        void* p = nullptr;
        if (copy.staging == nullptr) { (void)fail_call("create_texture: the staging buffer's CreateCommittedResource failed", staged_hr, staged_mark); return {}; }
        copy.staging_allocated_bytes = resource_allocation_bytes(copy.staging.Get());
        const MessageMark mark = message_mark();
        if (const HRESULT hr = copy.staging->Map(0, nullptr, &p); FAILED(hr)) { (void)fail_call("create_texture: staging map failed", hr, mark); return {}; }
        for (std::uint32_t z = 0; z < depth; ++z)
            for (std::uint32_t y = 0; y < rows; ++y)
                std::memcpy(static_cast<std::uint8_t*>(p) + (static_cast<std::size_t>(z) * rows + y) * aligned_row, initial.data() + (static_cast<std::size_t>(z) * rows + y) * row, row);
        copy.staging->Unmap(0, nullptr);
        copy.dst = t.resource;
        copy.texture = true;
        copy.footprint.Format = rd.Format;
        copy.footprint.Width = copy_columns(desc.format, w) * format_block_width(desc.format);
        copy.footprint.Height = rows * format_block_height(desc.format);
        copy.footprint.Depth = depth;
        copy.footprint.RowPitch = aligned_row;
        copy.after = desc.upload_state;
        staged = sd.Width;
    }
    if (desc.usage & TextureUsage::Bindless) {
        t.bindless = textures_idx_.allocate(desc.residency);
        if (t.bindless != kInvalidBindless) {
            t.heap_index = t.bindless;
            const D3D12_SHADER_RESOURCE_VIEW_DESC sv = bindless_srv(desc);
            device_->CreateShaderResourceView(t.resource.Get(), &sv, resource_cpu(t.heap_index));
            { const std::uint32_t entry[2] = {t.heap_index, 0}; textures_idx_.write(t.bindless, entry); }
        }
    }
    if ((desc.usage & TextureUsage::Storage) != 0 && desc.samples == 1) {
        std::lock_guard lock(views_mutex_);
        t.mip_views.assign(std::size_t{desc.mips} * 2, kInvalidBindless);
        for (std::uint32_t m = 0; m < desc.mips; ++m) {
            const TextureRange r{m, 1, 0, texture_layers(desc)};
            if ((desc.usage & TextureUsage::Sampled) != 0) t.mip_views[m] = make_view(t, BindingKind::Texture, r);
            t.mip_views[desc.mips + m] = make_view(t, BindingKind::StorageTexture, r);
        }
        if (std::find(t.mip_views.begin() + desc.mips, t.mip_views.end(), kInvalidBindless) != t.mip_views.end() ||
            ((desc.usage & TextureUsage::Sampled) != 0 && std::find(t.mip_views.begin(), t.mip_views.begin() + desc.mips, kInvalidBindless) != t.mip_views.begin() + desc.mips)) {
            for (const std::uint32_t v : t.mip_views) if (v != kInvalidBindless) views_idx_.release(v - desc_.bindless_textures - desc_.bindless_buffers);
            release_bindless(t);
            (void)fail("create_texture: the heap's parameter views are used up");
            return {};
        }
    }
    if (copy.staging != nullptr) {
        count_create_with_data(desc.name);
        append_upload(std::move(copy), staged);
    }
    const std::uint64_t bytes = t.allocated_bytes;
    const TextureHandle h{textures_.allocate(std::move(t))};
    account_texture_created(bytes);
    return h;
}

SamplerHandle D3DDevice::create_sampler(const SamplerDesc& desc) {
    D3DSampler s;
    s.bindless = samplers_idx_.allocate();
    if (!check(s.bindless != kInvalidBindless, "create_sampler: sampler heap is full")) return {};
    D3D12_SAMPLER_DESC sd{};
    const bool aniso = desc.max_anisotropy > 1.0f;
    const bool linear_min = desc.min == Filter::Linear, linear_mag = desc.mag == Filter::Linear, linear_mip = desc.mip == Filter::Linear;
    D3D12_FILTER_TYPE fmin = linear_min ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmag = linear_mag ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = linear_mip ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    const D3D12_FILTER_REDUCTION_TYPE red = desc.compare ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    sd.Filter = aniso ? D3D12_ENCODE_ANISOTROPIC_FILTER(red) : D3D12_ENCODE_BASIC_FILTER(fmin, fmag, fmip, red);
    sd.AddressU = address_mode(desc.u);
    sd.AddressV = address_mode(desc.v);
    sd.AddressW = address_mode(desc.w);
    sd.MaxAnisotropy = static_cast<UINT>(std::clamp(desc.max_anisotropy, 1.0f, 16.0f));
    sd.ComparisonFunc = desc.compare ? compare_fn(desc.compare_op) : D3D12_COMPARISON_FUNC_NEVER;
    sd.MinLOD = desc.lod_min;
    sd.MaxLOD = desc.lod_max;
    sd.MipLODBias = std::clamp(desc.mip_lod_bias, -16.0f, 15.99f);
    device_->CreateSampler(&sd, sampler_cpu(s.bindless));
    write_table(table_samplers_.Get(), table_samplers_mapped_, s.bindless, s.bindless);
    return SamplerHandle{samplers_.allocate(std::move(s))};
}

std::unique_ptr<ShaderObject> D3DDevice::create_shader(const ShaderDesc& desc) {
    JAGE_PROFILE_ZONE("create_shader", "rhi");
    CompiledObject counted(desc);
    if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
    if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
    if (!check(desc.code.size() > 4 && std::memcmp(desc.code.data(), "DXBC", 4) == 0, "create_shader: code is not a DXIL container (compile with target dxil)")) return nullptr;
    if (!check_parameter_buffers(desc.bindings, {}, "create_shader " + std::string(desc.name))) return nullptr;
    std::vector<ShaderBinding> bindings(desc.bindings.begin(), desc.bindings.end());
    std::vector<std::string> names;
    for (const ShaderBinding& b : desc.bindings) names.emplace_back(b.name);
    return std::make_unique<D3DShader>(desc.stage, desc.code_hash, shader_content_hash(desc), std::vector<std::uint8_t>(desc.code.begin(), desc.code.end()), std::move(bindings), std::move(names), std::string(desc.entry));
}

bool D3DDevice::build_root_signature(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b, D3DPipeline& p) {
    p.declared_buffers = declared_parameter_buffers(a, b);
    p.declared_textures = declared_parameter_textures(a, b);
    std::vector<D3D12_ROOT_PARAMETER1> params;
    std::vector<D3D12_DESCRIPTOR_RANGE1> ranges;
    ranges.reserve(a.size() + b.size());  // the parameters point into it until the signature is serialised
    // the register class of a root parameter: b for constants, t for read-only buffers and textures, u for writable storage, s for samplers
    auto register_class = [](const ShaderBinding& sb) {
        if (sb.name == "gPush" || sb.kind == BindingKind::ConstantBuffer || sb.kind == BindingKind::PushConstants) return 0;
        if (sb.kind == BindingKind::StorageBuffer) return sb.writable ? 2 : 1;
        if (sb.kind == BindingKind::Texture) return 1;
        return sb.kind == BindingKind::StorageTexture ? 2 : 3;
    };
    // a register the other stage gives to another resource: a stand-alone vertex stage compiled from its own module
    auto clashes = [&](const ShaderBinding& sb, std::span<const ShaderBinding> other) {
        for (const ShaderBinding& o : other) if (o.slot == sb.slot && o.set == sb.set && register_class(o) == register_class(sb) && register_class(sb) != 3 && o.name != sb.name) return true;
        return false;
    };
    auto add = [&](const ShaderBinding& sb, D3D12_SHADER_VISIBILITY visibility) {
        const std::uint32_t table = sb.name == "gTextures" || sb.name == "gTexturesCube" || sb.name == "gTexturesArray" || sb.name == "gTextures3D" || sb.name == "gTexturesMS" ? 1u : sb.name == "gSamplers" ? 2u : sb.name == "gBuffers" ? 3u : 0u;
        if (visibility == D3D12_SHADER_VISIBILITY_ALL)
            for (const RootParam& rp : p.layout.params) if (rp.slot == sb.slot && rp.kind == sb.kind) return;  // shared by both stages
        D3D12_ROOT_PARAMETER1 rp{};
        rp.ShaderVisibility = visibility;
        if (sb.name == "gPush" || sb.kind == BindingKind::PushConstants) {
            if (p.layout.push_index >= 0) return;
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            rp.Constants.ShaderRegister = sb.slot;
            rp.Constants.RegisterSpace = sb.set;
            // one root constant range for both stages: the larger of their blocks
            p.layout.push_bytes = std::min<std::uint32_t>(push_block_bytes(a, b), kMaxPushConstantBytes);
            rp.Constants.Num32BitValues = std::max<std::uint32_t>(1, (p.layout.push_bytes + 3) / 4);
            p.layout.push_index = static_cast<int>(params.size());
            p.layout.push_dwords = rp.Constants.Num32BitValues;
            params.push_back(rp);
            return;
        }
        if (sb.kind == BindingKind::Texture || sb.kind == BindingKind::StorageTexture) {
            // a parameter texture: a table of one SRV or UAV in the shader-visible heap, one root DWORD
            D3D12_DESCRIPTOR_RANGE1 range{};
            range.RangeType = sb.kind == BindingKind::Texture ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            range.NumDescriptors = 1;
            range.BaseShaderRegister = sb.kind == BindingKind::StorageTexture ? sb.slot - shaders::kDxilUavSlotOffset : sb.slot;
            range.RegisterSpace = sb.set;
            range.Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
            range.OffsetInDescriptorsFromTableStart = 0;
            ranges.push_back(range);
            rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            rp.DescriptorTable.NumDescriptorRanges = 1;
            rp.DescriptorTable.pDescriptorRanges = &ranges.back();
            p.layout.params.push_back(RootParam{sb.kind, sb.slot, static_cast<std::uint32_t>(params.size()), sb.kind == BindingKind::StorageTexture, 0});
            params.push_back(rp);
            return;
        }
        if (sb.kind == BindingKind::ConstantBuffer) rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        else if (sb.kind == BindingKind::StorageBuffer) rp.ParameterType = sb.writable ? D3D12_ROOT_PARAMETER_TYPE_UAV : D3D12_ROOT_PARAMETER_TYPE_SRV;
        else return;  // samplers come through the heap
        rp.Descriptor.ShaderRegister = rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_UAV ? sb.slot - shaders::kDxilUavSlotOffset : sb.slot;
        rp.Descriptor.RegisterSpace = sb.set;
        rp.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE;
        p.layout.params.push_back(RootParam{sb.kind, sb.slot, static_cast<std::uint32_t>(params.size()), sb.writable, table});
        params.push_back(rp);
    };
    for (const ShaderBinding& sb : a) add(sb, clashes(sb, b) ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_ALL);
    for (const ShaderBinding& sb : b) add(sb, clashes(sb, a) ? D3D12_SHADER_VISIBILITY_PIXEL : D3D12_SHADER_VISIBILITY_ALL);
    // the portable model every backend checks (root_signature_dwords) is this signature's size
    std::uint32_t dwords = 0;
    for (const D3D12_ROOT_PARAMETER1& rp : params)
        dwords += rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS ? rp.Constants.Num32BitValues : rp.ParameterType == D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE ? 1u : 2u;
    if (!check(dwords == root_signature_dwords(a, b), "root signature: " + std::to_string(dwords) + " DWORDs where root_signature_dwords counts " + std::to_string(root_signature_dwords(a, b)))) return false;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
    rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    rs.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
    rs.Desc_1_1.pParameters = params.data();
    rs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> blob, error;
    if (const HRESULT hr = D3D12SerializeVersionedRootSignature(&rs, &blob, &error); FAILED(hr)) {
        std::string msg = "root signature: D3D12SerializeVersionedRootSignature failed: " + hresult_text(hr);
        if (error != nullptr && error->GetBufferSize() > 0) msg += "; " + std::string(static_cast<const char*>(error->GetBufferPointer()), strnlen(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize()));
        (void)fail(msg);
        return false;
    }
    // the test hook's refusal: a blob cut to its first four bytes, which the runtime cannot read
    const SIZE_T size = g_refuse_root_signature.exchange(false, std::memory_order_acq_rel) ? 4 : blob->GetBufferSize();
    if (g_warn_before_root_signature.exchange(false, std::memory_order_acq_rel) && info_ != nullptr) {
        std::lock_guard lock(info_mutex_);
        (void)info_->AddApplicationMessage(D3D12_MESSAGE_SEVERITY_WARNING, "jage: a message stored before the root signature's call");
    }
    const MessageMark mark = message_mark();
    if (const HRESULT hr = device_->CreateRootSignature(0, blob->GetBufferPointer(), size, IID_PPV_ARGS(&p.root)); FAILED(hr)) return fail_call("root signature: CreateRootSignature failed", hr, mark);
    return true;
}

PipelineHandle D3DDevice::named_ahead(PipelineHandle h, std::string_view name) {
    if (D3DPipeline* p = pipelines_.get(h); p != nullptr && !name.empty()) {
        p->name = std::string(name);
        if (p->state != nullptr) p->state->SetName(wide(name).c_str());
    }
    return h;
}

PipelineHandle D3DDevice::make_graphics_pipeline(const GraphicsPipelineDesc& desc) {
    CompiledObject counted(desc);
    if (gone()) return {};
    if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, "create_graphics_pipeline: vertex shader missing or wrong stage")) return {};
    if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, "create_graphics_pipeline: fragment shader has the wrong stage")) return {};
    if (!check(desc.color_count <= kMaxColorTargets, "create_graphics_pipeline: too many color targets")) return {};
    if (!caps_.independent_blend)
        for (std::uint32_t i = 1; i < desc.color_count; ++i)
            if (!check(desc.blend[i] == desc.blend[0], call_on("create_graphics_pipeline", desc.name) + ": colour target " + std::to_string(i) + " blends or masks differently from target 0 and the device has no independent blend")) return {};
    const auto* vs = static_cast<const D3DShader*>(desc.vertex);
    const auto* fs = static_cast<const D3DShader*>(desc.fragment);
    if (!check_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, call_on("create_graphics_pipeline", desc.name))) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, named_ahead(ahead, desc.name), desc.name, vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}));
    D3DPipeline p;
    if (!build_root_signature(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, p)) return {};
    const auto finish = [&] {
        p.topology = topology(desc.topology);
        p.vertex_buffer_count = static_cast<std::uint32_t>(std::min<std::size_t>(desc.vertex_buffers.size(), kMaxVertexStreams));
        for (std::uint32_t i = 0; i < p.vertex_buffer_count; ++i) p.strides[i] = desc.vertex_buffers[i].stride;
        p.key = listed;
        p.name = std::string(desc.name);
        return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
    };
    if (without_driver(desc, counted, p.listed)) return finish();
    std::vector<std::string> semantics;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    for (const VertexAttribute& a : desc.attributes) semantics.emplace_back(a.semantic);
    for (std::size_t i = 0; i < desc.attributes.size(); ++i) {
        const VertexAttribute& a = desc.attributes[i];
        D3D12_INPUT_ELEMENT_DESC e{};
        e.SemanticName = semantics[i].c_str();
        e.SemanticIndex = a.semantic_index;
        e.Format = vertex_format(a.format);
        e.InputSlot = a.buffer;
        e.AlignedByteOffset = a.offset;
        // a constant buffer is per-instance data that never steps (rate 0): every vertex and instance reads its first element
        const bool constant = a.buffer < desc.vertex_buffers.size() && desc.vertex_buffers[a.buffer].constant;
        const bool instanced = constant || (a.buffer < desc.vertex_buffers.size() && desc.vertex_buffers[a.buffer].per_instance);
        e.InputSlotClass = instanced ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
        e.InstanceDataStepRate = instanced && !constant ? 1 : 0;
        elements.push_back(e);
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = p.root.Get();
    pd.VS = vs->bytecode();
    if (fs != nullptr) pd.PS = fs->bytecode();
    pd.InputLayout = {elements.data(), static_cast<UINT>(elements.size())};
    pd.PrimitiveTopologyType = desc.topology == PrimitiveTopology::PointList ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT : desc.topology == PrimitiveTopology::LineList ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = desc.color_count;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        pd.RTVFormats[i] = dxgi_format(desc.color_formats[i]);
        const BlendState& b = desc.blend[i];
        D3D12_RENDER_TARGET_BLEND_DESC& rb = pd.BlendState.RenderTarget[i];
        rb.BlendEnable = b.enabled;
        rb.SrcBlend = blend_factor(b.src_color);
        rb.DestBlend = blend_factor(b.dst_color);
        rb.BlendOp = blend_op(b.color_op);
        rb.SrcBlendAlpha = alpha_blend_factor(b.src_alpha);
        rb.DestBlendAlpha = alpha_blend_factor(b.dst_alpha);
        rb.BlendOpAlpha = blend_op(b.alpha_op);
        rb.RenderTargetWriteMask = b.write_mask;
    }
    pd.BlendState.IndependentBlendEnable = TRUE;
    pd.BlendState.AlphaToCoverageEnable = alpha_coverage_applies(desc) ? TRUE : FALSE;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = desc.raster.wireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = desc.raster.cull == CullMode::None ? D3D12_CULL_MODE_NONE : desc.raster.cull == CullMode::Front ? D3D12_CULL_MODE_FRONT : D3D12_CULL_MODE_BACK;
    pd.RasterizerState.FrontCounterClockwise = desc.raster.front == FrontFace::CounterClockwise;
    pd.RasterizerState.DepthBias = static_cast<INT>(desc.raster.depth_bias);
    pd.RasterizerState.SlopeScaledDepthBias = desc.raster.slope_bias;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.DepthStencilState.DepthEnable = desc.depth.test;
    pd.DepthStencilState.DepthWriteMask = desc.depth.write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc = compare_fn(desc.depth.compare);
    pd.DepthStencilState.StencilEnable = desc.depth.stencil.enabled;
    if (desc.depth.stencil.enabled) {
        pd.DepthStencilState.StencilReadMask = desc.depth.stencil.read_mask;
        pd.DepthStencilState.StencilWriteMask = desc.depth.stencil.write_mask;
        D3D12_DEPTH_STENCILOP_DESC op{};
        op.StencilFailOp = stencil_op(desc.depth.stencil.fail);
        op.StencilDepthFailOp = stencil_op(desc.depth.stencil.depth_fail);
        op.StencilPassOp = stencil_op(desc.depth.stencil.pass);
        op.StencilFunc = compare_fn(desc.depth.stencil.compare);
        pd.DepthStencilState.FrontFace = op;
        pd.DepthStencilState.BackFace = op;
    }
    pd.DSVFormat = desc.depth_format == Format::Unknown ? DXGI_FORMAT_UNKNOWN : dxgi_format(desc.depth_format);
    pd.SampleDesc.Count = desc.samples;
    // the test hook's refusal: a vertex stage of bytes that are no shader container
    static constexpr std::uint8_t kNoShader[16] = {};
    const bool refused = g_refuse_pipeline.exchange(false, std::memory_order_acq_rel);
    if (refused) pd.VS = {kNoShader, sizeof kNoShader};
    wchar_t keyname[24];
    swprintf_s(keyname, L"%016llx", static_cast<unsigned long long>(key));
    HRESULT hr = E_FAIL;
    bool loaded = false;
    const MessageMark mark = message_mark();
    // the library loads and the device creates outside cache_mutex_, so no other create and no frame waits for the driver
    if (ID3D12PipelineLibrary* library = refused ? nullptr : begin_load(key); library != nullptr) {
        pipeline_make_point();
        hr = library->LoadGraphicsPipeline(keyname, &pd, IID_PPV_ARGS(&p.state));
        loaded = SUCCEEDED(hr);
        end_load(key, true, loaded);
    } else {
        end_load(key, false, false);
    }
    if (!loaded) {
        pipeline_make_point();
        hr = device_->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&p.state));
        // a pipeline library holds a reference to each pipeline stored in it
        if (SUCCEEDED(hr) && !refused && !(desc.given_back && caps_.software)) {
            std::lock_guard lock(cache_mutex_);
            store_missed(key, keyname, p.state.Get());
        }
    }
    if (FAILED(hr)) { (void)fail_call(call_on("create_graphics_pipeline", desc.name) + ": CreateGraphicsPipelineState failed", hr, mark); return {}; }
    if (!desc.name.empty()) p.state->SetName(wide(desc.name).c_str());
    return finish();
}

PipelineHandle D3DDevice::make_compute_pipeline(const ComputePipelineDesc& desc) {
    CompiledObject counted(desc);
    if (gone()) return {};
    if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, "create_compute_pipeline: compute shader missing or wrong stage")) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    const auto* cs = static_cast<const D3DShader*>(desc.compute);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, named_ahead(ahead, desc.name), desc.name, cs->bindings()));
    D3DPipeline p;
    if (!build_root_signature(cs->bindings(), {}, p)) return {};
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = p.root.Get();
    cd.CS = cs->bytecode();
    wchar_t keyname[24];
    swprintf_s(keyname, L"%016llx", static_cast<unsigned long long>(key));
    HRESULT hr = E_FAIL;
    bool loaded = false;
    const MessageMark mark = message_mark();
    if (ID3D12PipelineLibrary* library = begin_load(key); library != nullptr) {
        pipeline_make_point();
        hr = library->LoadComputePipeline(keyname, &cd, IID_PPV_ARGS(&p.state));
        loaded = SUCCEEDED(hr);
        end_load(key, true, loaded);
    } else {
        end_load(key, false, false);
    }
    if (!loaded) {
        pipeline_make_point();
        hr = device_->CreateComputePipelineState(&cd, IID_PPV_ARGS(&p.state));
        if (SUCCEEDED(hr)) {
            std::lock_guard lock(cache_mutex_);
            store_missed(key, keyname, p.state.Get());
        }
    }
    if (FAILED(hr)) { (void)fail_call(call_on("create_compute_pipeline", desc.name) + ": CreateComputePipelineState failed", hr, mark); return {}; }
    if (!desc.name.empty()) p.state->SetName(wide(desc.name).c_str());
    p.is_compute = true;
    p.key = listed;
    p.name = std::string(desc.name);
    return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
}

QueryPoolHandle D3DDevice::create_query_pool(std::uint32_t timestamps) {
    if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
    if (gone()) return {};
    D3DQueryPool p;
    p.count = timestamps;
    p.queues.assign(timestamps, 0);
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = timestamps;
    const MessageMark mark = message_mark();
    if (const HRESULT hr = device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&p.heap)); FAILED(hr)) { (void)fail_call("create_query_pool: CreateQueryHeap failed", hr, mark); return {}; }
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = static_cast<UINT64>(timestamps) * 8;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT made = S_OK;
    const MessageMark made_mark = message_mark();
    p.readback = create_committed(D3D12_HEAP_TYPE_READBACK, rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, "timestamps", &made);
    if (p.readback == nullptr) { (void)fail_call("create_query_pool: the readback buffer's CreateCommittedResource failed", made, made_mark); return {}; }
    p.allocated_bytes = resource_allocation_bytes(p.readback.Get());
    return QueryPoolHandle{pools_.allocate(std::move(p))};
}

bool D3DDevice::resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) {
    const D3DQueryPool* p = pools_.get(pool);
    if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
    const std::size_t n = std::min<std::size_t>(out_ns.size(), p->count);
    void* mapped = nullptr;
    const D3D12_RANGE range{0, n * 8};
    if (gone()) return false;
    const MessageMark mark = message_mark();
    if (const HRESULT hr = p->readback->Map(0, &range, &mapped); FAILED(hr)) { (void)fail_call("resolve_timestamps: Map failed", hr, mark); return false; }
    const auto* ticks = static_cast<const std::uint64_t*>(mapped);
    // an index a copy list stamped last reads 0, never the ticks an earlier list left in the buffer
    for (std::size_t i = 0; i < n; ++i) {
        const int q = p->queues[i];
        out_ns[i] = q == static_cast<int>(QueueType::Copy) || ticks[i] == 0 ? 0 : static_cast<std::uint64_t>(clock_ns(q, ticks[i]));
    }
    const D3D12_RANGE none{0, 0};
    p->readback->Unmap(0, &none);
    return true;
}

void D3DDevice::read_clocks() {
    LARGE_INTEGER cpu_rate{};
    (void)QueryPerformanceFrequency(&cpu_rate);
    UINT64 ticks[3] = {}, cpu[3] = {};
    bool sampled[3] = {};
    for (int q = 0; q < 3; ++q) {
        const bool copy = q == static_cast<int>(QueueType::Copy);
        UINT64 rate = 0;
        const bool stamps = (!copy || copy_stamps_) && SUCCEEDED(queues_[q]->GetTimestampFrequency(&rate)) && rate > 0;
        if (q == 0) caps_.frame_gpu_span = stamps;
        if (copy) copy_stamps_ = stamps;
        clocks_[q].period = stamps ? 1e9 / static_cast<double>(rate) : clocks_[0].period;
        sampled[q] = stamps && SUCCEEDED(queues_[q]->GetClockCalibration(&ticks[q], &cpu[q]));
        if (q == 0 || !sampled[0] || !sampled[q] || cpu_rate.QuadPart <= 0) continue;
        const double cpu_ns = static_cast<double>(static_cast<std::int64_t>(cpu[q] - cpu[0])) * 1e9 / static_cast<double>(cpu_rate.QuadPart);
        clocks_[q].shift = static_cast<double>(ticks[0]) * clocks_[0].period + cpu_ns - static_cast<double>(ticks[q]) * clocks_[q].period;
    }
    caps_.timestamp_period_ns = clocks_[0].period;
}

bool D3DDevice::make_span_ring(int q) {
    SpanRing& r = span_rings_[q];
    if (r.ticks != nullptr) return true;
    if (r.failed) return false;
    r.failed = true;
    D3D12_QUERY_HEAP_DESC qd{};
    qd.Type = q == static_cast<int>(QueueType::Copy) ? D3D12_QUERY_HEAP_TYPE_COPY_QUEUE_TIMESTAMP : D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 2 * kSpanPairs;
    MessageMark mark = message_mark();
    if (const HRESULT hr = device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&r.heap)); FAILED(hr)) return fail_call("frame GPU span: CreateQueryHeap failed", hr, mark);
    mark = message_mark();
    if (const HRESULT hr = device_->CreateCommandAllocator(queues_[q]->GetDesc().Type, IID_PPV_ARGS(&r.allocator)); FAILED(hr)) return fail_call("frame GPU span: CreateCommandAllocator failed", hr, mark);
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = static_cast<UINT64>(qd.Count) * 8;
    rd.Height = 1; rd.DepthOrArraySize = 1; rd.MipLevels = 1;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = S_OK;
    mark = message_mark();
    r.readback = create_committed(D3D12_HEAP_TYPE_READBACK, rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, "frame-span-readback", &hr);
    void* mapped = nullptr;
    if (r.readback != nullptr) hr = r.readback->Map(0, nullptr, &mapped);
    if (FAILED(hr) || mapped == nullptr) return fail_call("frame GPU span: the readback buffer failed", hr, mark);
    span_bytes_.fetch_add(resource_allocation_bytes(r.readback.Get()), std::memory_order_relaxed);
    r.lists.resize(2 * static_cast<std::size_t>(kSpanPairs));
    r.ticks = static_cast<const std::uint64_t*>(mapped);
    return true;
}

bool D3DDevice::make_span_pair(int q, std::uint32_t pair) {
    SpanRing& r = span_rings_[q];
    for (std::uint32_t end = 0; end < 2; ++end) {
        ComPtr<ID3D12GraphicsCommandList>& list = r.lists[2 * static_cast<std::size_t>(pair) + end];
        if (list != nullptr) continue;
        const MessageMark mark = message_mark();
        ComPtr<ID3D12GraphicsCommandList> made;
        HRESULT hr = device_->CreateCommandList(0, queues_[q]->GetDesc().Type, r.allocator.Get(), nullptr, IID_PPV_ARGS(&made));
        if (SUCCEEDED(hr)) {
            made->SetName(L"frame-span");
            made->EndQuery(r.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * pair + end);
            if (end != 0) made->ResolveQueryData(r.heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * pair, 2, r.readback.Get(), static_cast<UINT64>(pair) * 16);
            hr = made->Close();
        }
        if (FAILED(hr)) {
            r.failed = true;
            r.ticks = nullptr;
            r.open.clear();
            return fail_call("frame GPU span: a stamp's command list failed", hr, mark);
        }
        list = std::move(made);
    }
    return true;
}

void D3DDevice::collect_spans() const {
    for (int q = 0; q < 3; ++q) {
        SpanRing& r = span_rings_[q];
        if (r.open.empty()) continue;
        const std::uint64_t done = fences_[q]->GetCompletedValue();
        if (done == ~std::uint64_t{0}) continue;  // a removed device wrote nothing
        for (; !r.open.empty() && r.open.front().value <= done; r.open.pop_front()) {
            const SpanRing::Open& o = r.open.front();
            const std::int64_t begin = clock_ns(q, r.ticks[2 * static_cast<std::size_t>(o.pair)]);
            span_runs_.end(o.frame, GpuRun{begin, std::max(begin + 1, clock_ns(q, r.ticks[2 * static_cast<std::size_t>(o.pair) + 1]))});
        }
    }
}

void D3DDevice::execute(int q, std::uint64_t value, std::vector<ID3D12CommandList*>& lists) {
    if (caps_.frame_gpu_span && frame_gpu_span_active() && (q != static_cast<int>(QueueType::Copy) || copy_stamps_)) {
        std::lock_guard lock(span_mutex_);
        collect_spans();
        const std::uint64_t frame = frame_index();
        span_runs_.begin(frame);  // without a pair it never ends: the frame has no time instead of one that lacks work
        if (SpanRing& r = span_rings_[q]; make_span_ring(q) && r.open.size() < kSpanPairs && make_span_pair(q, r.next)) {
            lists.insert(lists.begin(), r.lists[2 * static_cast<std::size_t>(r.next)].Get());
            lists.push_back(r.lists[2 * static_cast<std::size_t>(r.next) + 1].Get());
            r.open.push_back(SpanRing::Open{r.next, frame, value});
            r.next = (r.next + 1) % kSpanPairs;
        }
    }
    queues_[q]->ExecuteCommandLists(static_cast<UINT>(lists.size()), lists.data());
}

bool D3DDevice::try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& out) {
    JAGE_PROFILE_ZONE("submit", "rhi");
    const int q = static_cast<int>(queue);
    std::lock_guard lock(submit_mutex_);
    if (removal_due()) {
        ComPtr<ID3D12Device5> device5;
        if (SUCCEEDED(device_.As(&device5))) device5->RemoveDevice();
    }
    if (note_removal("submit")) {
        flush_locked();  // drops the pending batch, reported once
        out = ++submitted_[q];  // nothing runs on a removed device; its fences report every value done
        return false;
    }
    flush_locked();
    // upload batches run on the graphics queue: a submit on another queue waits for the newest
    if (q != 0 && newest_batch_ > batch_waited_[q]) {
        pending_wait_[q][0] = std::max(pending_wait_[q][0], newest_batch_);
        batch_waited_[q] = newest_batch_;
    }
    if (q == 0 && g_hold_next.exchange(false, std::memory_order_acq_rel)) {
        ComPtr<ID3D12Fence> hold;
        if (SUCCEEDED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hold)))) {
            queues_[0]->Wait(hold.Get(), 1);
            std::lock_guard held(g_hold_mutex);
            g_held = hold.Get();
            held_fences_.push_back(std::move(hold));
        }
    }
    for (int s = 0; s < 3; ++s) {
        if (pending_wait_[q][s] != 0) { queues_[q]->Wait(fences_[s].Get(), pending_wait_[q][s]); pending_wait_[q][s] = 0; }
    }
    std::vector<ID3D12CommandList*> native;
    const std::uint64_t value = ++submitted_[q];
    for (CommandList* l : lists) {
        auto* dl = static_cast<D3DCommandList*>(l);
        if (!check(dl->queue() == queue, "submit: a list recorded for another queue")) continue;
        native.push_back(dl->list());
        dl->set_last_fence(value);
        stats_.draws += dl->draws;
        stats_.dispatches += dl->dispatches;
        stats_.render_encoders += dl->render_encoders;
        stats_.compute_encoders += dl->compute_encoders;
        stats_.blit_encoders += dl->blit_encoders;
        ++stats_.command_lists;
    }
    if (!native.empty()) execute(q, value, native);
    signal_queue(q, value);
    drain_messages();
    out = value;
    return true;
}

bool D3DDevice::note_removal(std::string_view where) const {
    if (removed_.load(std::memory_order_acquire)) return true;
    const HRESULT reason = device_->GetDeviceRemovedReason();
    if (SUCCEEDED(reason)) return false;
    {
        std::lock_guard lock(removed_mutex_);
        if (removed_.load(std::memory_order_relaxed)) return true;
        removed_reason_ = removed_reason_text(reason);
        removed_.store(true, std::memory_order_release);
    }
    core::emit(core::Severity::Error, "rhi", "device removed, found by " + std::string(where) + ": " + removed_reason_text(reason));
    drain_messages();
    const std::string crumbs = report_removal();
    std::lock_guard lock(removed_mutex_);
    removed_reason_ = removed_reason_text(reason) + (crumbs.empty() ? std::string() : "; " + crumbs);
    return true;
}

namespace {
constexpr UINT kOperationsKept = 65536;  // DRED keeps the last ones of a longer list, operation n at n % 65536
constexpr std::size_t kMarkersAfter = 7;
static_assert(static_cast<std::uint32_t>(D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT) == kMarkerOpens && static_cast<std::uint32_t>(D3D12_AUTO_BREADCRUMB_OP_ENDEVENT) == kMarkerCloses);

void say_removed(const std::string& line) { core::emit(core::Severity::Error, "rhi", "device removed: " + line); }

// Says that a list did not complete; the operations it completed, 0 for a list that did complete or never began.
template <class Node>
UINT report_list(const Node& n, std::string& summary) {
    const UINT done = n.pLastBreadcrumbValue != nullptr ? *n.pLastBreadcrumbValue : 0;
    if (done >= n.BreadcrumbCount) return 0;
    const std::string list = n.pCommandListDebugNameW != nullptr ? narrow(n.pCommandListDebugNameW) : "(unnamed)";
    const std::string queue = n.pCommandQueueDebugNameW != nullptr ? narrow(n.pCommandQueueDebugNameW) : "(unnamed)";
    const std::string next = n.BreadcrumbCount - done <= kOperationsKept ? breadcrumb_op_name(n.pCommandHistory[done % kOperationsKept]) : std::string("one that is no longer kept");
    const std::string line = "list " + list + " on " + queue + " stopped after " + std::to_string(done) + " of " + std::to_string(n.BreadcrumbCount) + " operations, next " + next;
    say_removed(line);
    summary += (summary.empty() ? "" : "; ") + line;
    return done;
}

// The card works on several draws at once: the one it stood at and those after it, by their markers.
void report_draws(const D3D12_AUTO_BREADCRUMB_NODE1& n, UINT done, std::string& summary) {
    std::vector<std::uint32_t> operations(std::min<std::size_t>(n.BreadcrumbCount, kOperationsKept));
    for (std::size_t i = 0; i < operations.size(); ++i) operations[i] = static_cast<std::uint32_t>(n.pCommandHistory[i]);
    std::vector<std::pair<std::uint32_t, std::string>> names;
    names.reserve(n.BreadcrumbContextsCount);
    for (UINT i = 0; i < n.BreadcrumbContextsCount; ++i) {
        const D3D12_DRED_BREADCRUMB_CONTEXT& c = n.pBreadcrumbContexts[i];
        if (c.pContextString != nullptr) names.emplace_back(c.BreadcrumbIndex, narrow(c.pContextString));
    }
    const StoppedIn found = open_markers(RecordedList{operations, n.BreadcrumbCount, names}, done, kMarkersAfter);
    if (!found.at.empty()) {
        say_removed("it stopped in " + found.at);
        summary += " in " + found.at;
    }
    for (const std::string& name : found.after) say_removed("then came " + name);
}

// DRED 1.3; a runtime without it does not tell.
CardEnd card_end(const ComPtr<ID3D12Device>& device) {
    ComPtr<ID3D12DeviceRemovedExtendedData2> dred;
    if (FAILED(device.As(&dred))) return CardEnd::Untold;
    switch (dred->GetDeviceState()) {
        case D3D12_DRED_DEVICE_STATE_HUNG: return CardEnd::Hung;
        case D3D12_DRED_DEVICE_STATE_FAULT: return CardEnd::Fault;
        case D3D12_DRED_DEVICE_STATE_PAGEFAULT: return CardEnd::PageFault;
        default: return CardEnd::Untold;
    }
}
}  // namespace

std::string D3DDevice::report_removal() const {
    std::string summary;
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    if (!validation_ || FAILED(device_.As(&dred))) return summary;
    D3D12_DRED_PAGE_FAULT_OUTPUT fault{};
    if (FAILED(dred->GetPageFaultAllocationOutput(&fault))) fault = D3D12_DRED_PAGE_FAULT_OUTPUT{};
    for (const std::string& line : card_end_lines(card_end(device_), fault.PageFaultVA)) {
        say_removed(line);
        summary += (summary.empty() ? "" : "; ") + line;
    }
    if (fault.PageFaultVA != 0) {
        for (const D3D12_DRED_ALLOCATION_NODE* n = fault.pHeadExistingAllocationNode; n != nullptr; n = n->pNext)
            if (n->ObjectNameA != nullptr) say_removed(std::string("fault inside ") + n->ObjectNameA);
    }
    ComPtr<ID3D12DeviceRemovedExtendedData1> named;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 with_names{};
    if (SUCCEEDED(device_.As(&named)) && SUCCEEDED(named->GetAutoBreadcrumbsOutput1(&with_names))) {
        for (const D3D12_AUTO_BREADCRUMB_NODE1* n = with_names.pHeadAutoBreadcrumbNode; n != nullptr; n = n->pNext)
            if (const UINT done = report_list(*n, summary); done != 0) report_draws(*n, done, summary);
        return summary;
    }
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs{};
    if (FAILED(dred->GetAutoBreadcrumbsOutput(&crumbs))) return summary;
    for (const D3D12_AUTO_BREADCRUMB_NODE* n = crumbs.pHeadAutoBreadcrumbNode; n != nullptr; n = n->pNext) (void)report_list(*n, summary);
    return summary;
}

MessageMark D3DDevice::message_mark() const {
    if (info_ == nullptr) return {};
    std::lock_guard lock(info_mutex_);
    return MessageMark{info_->GetNumStoredMessages(), drains_};
}

bool D3DDevice::fail_call(std::string_view what, HRESULT hr, MessageMark mark) const {
    if (note_removal(what.substr(0, what.find(':')))) return false;
    std::string layer;
    drain_messages(&layer, mark);
    return fail(std::string(what) + (FAILED(hr) ? ": " + hresult_text(hr) : std::string()) + (layer.empty() ? std::string() : "; the debug layer: " + layer));
}

void D3DDevice::drain_messages(std::string* into, MessageMark mark, bool refused_library) const {
    if (info_ == nullptr) return;
    std::lock_guard lock(info_mutex_);
    const UINT64 n = info_->GetNumStoredMessages();
    // a drain since the mark emptied the queue: everything stored now came after the mark
    const std::uint64_t from = mark.count == MessageMark{}.count || mark.drains == drains_ ? mark.count : 0;
    refused_library = refused_library && mark.drains == drains_;
    ++drains_;
    std::vector<std::uint8_t> buf;
    for (UINT64 i = 0; i < n; ++i) {
        SIZE_T size = 0;
        if (FAILED(info_->GetMessage(i, nullptr, &size)) || size == 0) continue;
        buf.resize(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(info_->GetMessage(i, m, &size))) continue;
        if (refused_library && i >= from && m->ID == D3D12_MESSAGE_ID_CREATEPIPELINELIBRARY_INVALIDLIBRARYBLOB && m->Severity == D3D12_MESSAGE_SEVERITY_ERROR) {
            refused_library = false;
            continue;
        }
        if (m->Severity == D3D12_MESSAGE_SEVERITY_INFO || m->Severity == D3D12_MESSAGE_SEVERITY_MESSAGE) continue;
        g_validation_messages.fetch_add(1, std::memory_order_relaxed);
        const bool error = m->Severity == D3D12_MESSAGE_SEVERITY_ERROR || m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION;
        const std::string text(m->pDescription, m->DescriptionByteLength > 0 ? m->DescriptionByteLength - 1 : 0);
        if (into != nullptr && i >= from) *into += (into->empty() ? "" : "; ") + text;
        else core::emit(error ? core::Severity::Error : core::Severity::Warning, "rhi", "d3d12 debug layer: " + text);
    }
    info_->ClearStoredMessages();
}

void D3DDevice::release_deferred(const Deferred& d) {
    if (work_left()) return;  // the slot stays retired
    switch (d.kind) {
        // an index its resource still owns leaves a null view in the element, written before the index can be handed out again
        case Deferred::Buffer: buffers_.recycle_with(d.handle, [&](D3DBuffer& b) {
            if (b.resource.Get() != nullptr) account_buffer_retired(b.allocated_bytes);
            (void)buffers_idx_.release(b.bindless, [&] {
                const D3D12_SHADER_RESOURCE_VIEW_DESC sv = bindless_srv(b.desc);
                device_->CreateShaderResourceView(nullptr, &sv, resource_cpu(b.heap_index));
            });
        }); break;
        case Deferred::Texture: textures_.recycle_with(d.handle, [&](D3DTexture& t) {
            if (!t.external && t.resource.Get() != nullptr) account_texture_retired(t.allocated_bytes);
            release_bindless(t);
            std::lock_guard lock(views_mutex_);
            for (const D3DView& v : t.views) views_idx_.release(v.heap_index - desc_.bindless_textures - desc_.bindless_buffers);
            for (const std::uint32_t v : t.mip_views) if (v != kInvalidBindless) views_idx_.release(v - desc_.bindless_textures - desc_.bindless_buffers);
        }); break;
        case Deferred::Sampler: samplers_.recycle_with(d.handle, [&](D3DSampler& s) { samplers_idx_.release(s.bindless); }); break;
        case Deferred::Pipeline: pipelines_.recycle(d.handle); break;
        case Deferred::QueryPool: pools_.recycle(d.handle); break;
        case Deferred::Backend: {
            std::unique_ptr<D3DCommandList> gone;
            {
                std::lock_guard lock(lists_mutex_);
                const auto it = std::find_if(retired_lists_.begin(), retired_lists_.end(), [&](const std::unique_ptr<D3DCommandList>& l) { return reinterpret_cast<std::uintptr_t>(l.get()) == d.backend_token; });
                if (it != retired_lists_.end()) {
                    gone = std::move(*it);
                    *it = std::move(retired_lists_.back());
                    retired_lists_.pop_back();
                }
            }
            gone.reset();  // outside the list lock
            break;
        }
    }
}

static DisplayCaps dxgi_display(const D3DSwapchain& sc) {
    auto& factory = sc.display_factory;
    if (!factory || !factory->IsCurrent()) {
        factory.Reset();
        if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return {};
    }
    RECT window{};
    if (!GetWindowRect(static_cast<HWND>(sc.desc.surface.layer_or_hwnd), &window)) return {};
    DisplayCaps result;
    std::int64_t largest = 0;
    for (UINT a = 0; ; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        if (FAILED(factory->EnumAdapters1(a, &adapter))) break;
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIOutput> output;
            if (FAILED(adapter->EnumOutputs(i, &output))) break;
            ComPtr<IDXGIOutput6> advanced;
            DXGI_OUTPUT_DESC1 info{};
            RECT area{};
            if (FAILED(output.As(&advanced)) || FAILED(advanced->GetDesc1(&info)) || !info.AttachedToDesktop ||
                !IntersectRect(&area, &window, &info.DesktopCoordinates)) continue;
            const auto pixels = static_cast<std::int64_t>(area.right - area.left) * (area.bottom - area.top);
            if (pixels <= largest) continue;
            largest = pixels;
            const bool hdr = info.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
            result = {hdr, hdr, info.MinLuminance, info.MaxLuminance, info.MaxFullFrameLuminance, 0};
        }
    }
    return result;
}

SwapchainOutput D3DDevice::swapchain_output(SwapchainHandle h) const {
    const D3DSwapchain* sc = swapchains_.get(h);
    if (sc == nullptr) return {};
    return {dxgi_display(*sc), sc->desc.output};
}

SwapchainHandle D3DDevice::create_swapchain(const SwapchainDesc& desc) {
    HWND hwnd = static_cast<HWND>(desc.surface.layer_or_hwnd);
    if (!check(hwnd != nullptr, "create_swapchain: the surface is not an HWND")) return {};
    if (gone()) return {};
    ComPtr<IDXGIFactory4> factory;
    if (const HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)); FAILED(hr)) { (void)fail_call("create_swapchain: CreateDXGIFactory2 failed", hr); return {}; }
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = desc.width;
    sd.Height = desc.height;
    sd.Format = dxgi_format(desc.format == Format::BGRA8Srgb ? Format::BGRA8Unorm : desc.format == Format::RGBA8Srgb ? Format::RGBA8Unorm : desc.format);
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = std::clamp<UINT>(desc.images, 2, 3);
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    // tearing is a creation flag: with it a live swapchain can switch to count 0 later
    BOOL tearing_allowed = FALSE;
    ComPtr<IDXGIFactory5> factory5;
    if (SUCCEEDED(factory.As(&factory5))) factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing_allowed, sizeof tearing_allowed);
    sd.Flags = tearing_allowed ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    const MessageMark mark = message_mark();
    if (const HRESULT hr = factory->CreateSwapChainForHwnd(queues_[0].Get(), hwnd, &sd, nullptr, nullptr, &sc1); FAILED(hr)) { (void)fail_call("create_swapchain: CreateSwapChainForHwnd failed", hr, mark); return {}; }
    D3DSwapchain sc;
    sc.desc = desc;
    sc.desc.vsync_count = std::min(desc.vsync_count, 4u);
    sc.tearing = tearing_allowed != FALSE;
    sc1.As(&sc.swapchain);
    sc.desc.output = OutputMode::SDR;
    sc.display_factory = factory;
    if (desc.output != OutputMode::SDR && dxgi_display(sc).choose(desc.output) == desc.output) {
        const bool pq = desc.output == OutputMode::HDR10;
        const auto color = pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        const Format format = pq ? Format::RGB10A2Unorm : Format::RGBA16Float;
        if (SUCCEEDED(sc.swapchain->ResizeBuffers(sd.BufferCount, sd.Width, sd.Height, dxgi_format(format), sd.Flags))) {
            UINT support = 0;
            if (SUCCEEDED(sc.swapchain->CheckColorSpaceSupport(color, &support)) &&
                (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0 &&
                SUCCEEDED(sc.swapchain->SetColorSpace1(color))) {
                sc.desc.format = format;
                sc.desc.output = desc.output;
            } else if (FAILED(sc.swapchain->ResizeBuffers(sd.BufferCount, sd.Width, sd.Height, sd.Format, sd.Flags))) {
                return {};
            }
        }
    }
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    for (UINT i = 0; i < sd.BufferCount; ++i) { ComPtr<ID3D12Resource> buf; sc.swapchain->GetBuffer(i, IID_PPV_ARGS(&buf)); sc.buffers.push_back(buf); }
    D3DTexture t;
    t.desc.width = std::max(1u, desc.width);
    t.desc.height = std::max(1u, desc.height);
    t.desc.format = sc.desc.format;
    t.desc.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
    t.name = "swapchain";
    t.desc.name = t.name;
    t.external = true;
    sc.image = TextureHandle{textures_.allocate(std::move(t))};
    return SwapchainHandle{swapchains_.allocate(std::move(sc))};
}
void D3DDevice::resize_swapchain(SwapchainHandle h, std::uint32_t width, std::uint32_t height) {
    D3DSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "resize_swapchain: not alive") || gone()) return;
    wait_idle();
    if (work_left()) return;
    sc->buffers.clear();
    if (D3DTexture* t = textures_.get(sc->image)) t->resource = nullptr;
    DXGI_SWAP_CHAIN_DESC1 d{};
    sc->swapchain->GetDesc1(&d);
    const MessageMark mark = message_mark();
    if (const HRESULT hr = sc->swapchain->ResizeBuffers(d.BufferCount, width, height, d.Format, d.Flags); FAILED(hr)) (void)fail_call("resize_swapchain: ResizeBuffers failed", hr, mark);
    for (UINT i = 0; i < d.BufferCount; ++i) { ComPtr<ID3D12Resource> buf; sc->swapchain->GetBuffer(i, IID_PPV_ARGS(&buf)); sc->buffers.push_back(buf); }
    sc->desc.width = width;
    sc->desc.height = height;
    if (D3DTexture* t = textures_.get(sc->image)) { t->desc.width = std::max(1u, width); t->desc.height = std::max(1u, height); }
}
void D3DDevice::set_vsync_count(SwapchainHandle h, std::uint32_t count) {
    D3DSwapchain* sc = swapchains_.get(h);
    if (check(sc != nullptr, "set_vsync_count: not alive")) sc->desc.vsync_count = std::min(count, 4u);
}
std::uint32_t D3DDevice::vsync_count(SwapchainHandle h) const noexcept {
    const D3DSwapchain* sc = swapchains_.get(h);
    return sc != nullptr ? sc->desc.vsync_count : 1;
}
void D3DDevice::destroy_swapchain(SwapchainHandle h) {
    D3DSwapchain* sc = swapchains_.retire(h);
    if (!check(sc != nullptr, "destroy_swapchain: not alive")) return;
    report_failed_presents(*sc, "the swapchain was destroyed");
    wait_idle();
    if (work_left()) return;  // the slot stays retired with its images
    if (D3DTexture* t = textures_.get(sc->image)) t->resource = nullptr;
    if (textures_.retire(sc->image) != nullptr) defer(Deferred{Deferred::Texture, sc->image});
    swapchains_.recycle(h);
}
TextureHandle D3DDevice::acquire_image(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("acquire_image", "rhi");
    D3DSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "acquire_image: swapchain is not alive")) return {};
    const UINT index = sc->swapchain->GetCurrentBackBufferIndex();
    if (D3DTexture* t = textures_.get(sc->image)) t->resource = sc->buffers[index];
    return sc->image;
}
void D3DDevice::present_timed(SwapchainHandle h, DisplayTime stamp, std::int64_t refresh_ns) {
    present(h);
    D3DSwapchain* sc = swapchains_.get(h);
    if (!sc || sc->failed_presents || gone() || refresh_ns <= 0) return;
    UINT id = 0;
    if (SUCCEEDED(sc->swapchain->GetLastPresentCount(&id))) sc->pending[id % sc->pending.size()] = {id, std::move(stamp)};
    DXGI_FRAME_STATISTICS stats{};
    if (FAILED(sc->swapchain->GetFrameStatistics(&stats)) || stats.SyncQPCTime.QuadPart <= 0) return;
    auto& picture = sc->pending[stats.PresentCount % sc->pending.size()];
    if (picture.id != stats.PresentCount || !picture.stamp) return;
    // The QPC sample belongs to SyncRefreshCount. The picture can belong to a different blank.
    const auto ticks = static_cast<std::int32_t>(stats.PresentRefreshCount - stats.SyncRefreshCount);
    if (ticks < -16 || ticks > 16) return;
    LARGE_INTEGER hz{};
    if (!::QueryPerformanceFrequency(&hz) || hz.QuadPart <= 0) return;
    const auto qpc = stats.SyncQPCTime.QuadPart;
    const auto sync = qpc / hz.QuadPart * 1'000'000'000LL + qpc % hz.QuadPart * 1'000'000'000LL / hz.QuadPart;
    picture.stamp->store(sync + ticks * refresh_ns, std::memory_order_relaxed);
    picture.stamp.reset();
}

void D3DDevice::present(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("present", "rhi");
    D3DSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "present: swapchain is not alive") || gone()) return;
    const MessageMark mark = message_mark();
    const HRESULT hr = sc->swapchain->Present(sc->desc.vsync_count, (sc->desc.vsync_count == 0 && sc->tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (FAILED(hr)) {
        if (sc->failed_presents++ == 0) (void)fail_call("present: Present failed", hr, mark);
        else (void)note_removal("present");
        return;
    }
    report_failed_presents(*sc, "it presents again");
}

void D3DDevice::report_failed_presents(D3DSwapchain& sc, std::string_view then) const {
    if (sc.failed_presents > 1) core::emit(core::Severity::Error, "rhi", "present: Present failed " + std::to_string(sc.failed_presents) + " times in a row; " + std::string(then));
    sc.failed_presents = 0;
}

void D3DDevice::pipeline_cache_flush() {
    const std::lock_guard flushing(flush_mutex_);
    touch_used_archives();
    if (work_left()) return;
    std::vector<std::uint8_t> blob;
    std::unordered_set<std::uint64_t> keys;
    {
        // the library's bytes under the lock, the files outside it: a create in play waits for no disk
        std::lock_guard lock(cache_mutex_);
        if (!library_dirty_ || library_ == nullptr) return;
        blob.resize(library_->GetSerializedSize());
        if (const HRESULT hr = library_->Serialize(blob.data(), blob.size()); FAILED(hr)) {
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + library_name_ + " could not be stored: Serialize failed: " + hresult_text(hr));
            return;
        }
        keys = own_keys_;
        library_dirty_ = false;
    }
    // the library first, then its stamped key list, so a reader never sees keys without their library
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    pipeline_store_point();
    if (!platform::write_file(platform::join(cache_dir_, library_name_ + ".bin"), blob) || !platform::write_text(platform::join(cache_dir_, library_name_ + ".keys"), stamped_pipeline_keys(blob, keys, identity_))) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + library_name_ + " could not be stored");
        std::lock_guard lock(cache_mutex_);
        library_dirty_ = true;
        return;
    }
    cache_stats_.stored.store(static_cast<std::uint32_t>(keys.size()), std::memory_order_relaxed);
    cache_stats_.evicted.fetch_add(prune_pipeline_archives(cache_dir_, library_name_, ".bin"), std::memory_order_relaxed);
}

// ---- Command list ----

namespace {
D3D12_COMMAND_LIST_TYPE list_type(QueueType queue) {
    return queue == QueueType::Graphics ? D3D12_COMMAND_LIST_TYPE_DIRECT : queue == QueueType::Compute ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_COPY;
}
}  // namespace

bool D3DCommandList::init() {
    const D3D12_COMMAND_LIST_TYPE type = list_type(queue_);
    HRESULT hr = device_.device_->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator_));
    if (SUCCEEDED(hr)) hr = device_.device_->CreateCommandList(0, type, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_));
    if (FAILED(hr)) {
        if (SUCCEEDED(device_.device_->GetDeviceRemovedReason())) {
            char text[96];
            std::snprintf(text, sizeof text, "command list: creation failed (hr 0x%08lx)", static_cast<unsigned long>(hr));
            core::emit(core::Severity::Error, "rhi", text);
        }
        return false;
    }
    list_->Close();
    if (!name_.empty()) list_->SetName(wide(name_).c_str());
    name_dirty_ = false;
    return true;
}
void D3DCommandList::begin() {
    silent_ = last_fence_ != 0 && device_.work_left();
    if (silent_) return;
    if (last_fence_ != 0 && device_.ended_value(queue_) < last_fence_) {
        // the last submit still runs: the list records into another allocator, no wait; its own is retired until that completes
        ComPtr<ID3D12CommandAllocator> next = device_.take_allocator(queue_);
        if (next == nullptr) {
            const HRESULT hr = device_.device_->CreateCommandAllocator(list_type(queue_), IID_PPV_ARGS(&next));
            if (FAILED(hr)) {
                next = nullptr;
                if (!device_.note_removal("begin")) {
                    char text[96];
                    std::snprintf(text, sizeof text, "begin: no command allocator (hr 0x%08lx), the list waits for its last submit", static_cast<unsigned long>(hr));
                    core::emit(core::Severity::Error, "rhi", text);
                }
            }
        }
        if (next != nullptr) {
            device_.retire_allocator(queue_, last_fence_, allocator_);
            allocator_ = std::move(next);
        } else {
            device_.wait(queue_, last_fence_);  // no allocator to be had: a counted wait
            silent_ = device_.gone();
            if (silent_) return;
        }
    }
    last_fence_ = 0;
    allocator_->Reset();
    list_->Reset(allocator_.Get(), nullptr);
    if (name_dirty_) {
        list_->SetName(wide(name_).c_str());
        name_dirty_ = false;
    }
    if (queue_ != QueueType::Copy) {
        ID3D12DescriptorHeap* heaps[] = {device_.resource_heap_.Get(), device_.sampler_heap_.Get()};
        list_->SetDescriptorHeaps(2, heaps);
    }
    recording_ = true;
    in_render_ = in_compute_ = false;
    render_encoders = compute_encoders = blit_encoders = 0;
    blit_open_ = false;
    pipeline_ = nullptr;
    param_buffers_.reset();
    for (BoundVertexBuffer& vb : vertex_buffers_) vb = {};
    window_textures_ = window_buffers_ = 0;
    draws = dispatches = 0;
    markers_ = 0;
    resolves_.clear();
}
void D3DCommandList::end() {
    if (silent_) return;
    (void)device_.chk(recording_, "end: list is not recording");
    (void)device_.chk(!in_render_ && !in_compute_, "end: a pass is still open");
    (void)device_.chk(markers_ == 0, "end: unbalanced markers");
    for (const PendingResolve& r : resolves_) {
        const D3DQueryPool* p = device_.pools_.get(r.pool);
        if (p != nullptr) list_->ResolveQueryData(p->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, r.index, 1, p->readback.Get(), static_cast<UINT64>(r.index) * 8);
    }
    list_->Close();
    recording_ = false;
}
// GPU-based validation ends the process at an event on a copy list
bool D3DCommandList::records_events() const noexcept { return queue_ != QueueType::Copy || !device_.gpu_validation_; }
void D3DCommandList::push_marker(std::string_view name) {
    if (silent_) return;
    ++markers_;
    if (!records_events()) return;
    const std::wstring w = wide(name);
    list_->BeginEvent(0, w.c_str(), static_cast<UINT>((w.size() + 1) * sizeof(wchar_t)));
}
void D3DCommandList::pop_marker() {
    if (silent_) return;
    if (!device_.chk(markers_ > 0, "pop_marker without push")) return;
    --markers_;
    if (!records_events()) return;
    list_->EndEvent();
}
void D3DCommandList::barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) {
    if (silent_) return;
    std::vector<D3D12_RESOURCE_BARRIER> out;
    for (const TextureBarrier& tb : textures) {
        const D3DTexture* t = device_.textures_.get(tb.texture);
        if (!device_.chk(t != nullptr && t->resource != nullptr, "barrier: texture is not alive")) continue;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = t->resource.Get();
        if (tb.before == ResourceState::ShaderWrite && tb.after == ResourceState::ShaderWrite) {
            D3D12_RESOURCE_BARRIER u{};
            u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            u.UAV.pResource = t->resource.Get();
            out.push_back(u);
            continue;
        }
        b.Transition.StateBefore = resource_state(tb.before);
        b.Transition.StateAfter = resource_state(tb.after);
        if (b.Transition.StateBefore == b.Transition.StateAfter) continue;
        TextureRange r;
        if (!resolve_range(t->desc, tb.range, r)) { (void)device_.chk(false, "barrier: the range leaves the texture " + t->name); continue; }
        // a copy queue takes a texture in COMMON and leaves it there: it has no layout transitions
        if (queue_ == QueueType::Copy && (b.Transition.StateBefore == D3D12_RESOURCE_STATE_COMMON || b.Transition.StateAfter == D3D12_RESOURCE_STATE_COMMON) &&
            ((b.Transition.StateBefore | b.Transition.StateAfter) & ~(D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_COPY_SOURCE)) == 0) continue;
        if (whole_range(t->desc, r)) { b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES; out.push_back(b); continue; }
        // one transition per subresource: mip + layer * mips + plane * mips * layers, both planes of a depth-stencil format
        const std::uint32_t mips = std::max(1u, t->desc.mips), layers = texture_layers(t->desc), planes = t->desc.format == Format::D32FloatS8 ? 2u : 1u;
        for (std::uint32_t plane = 0; plane < planes; ++plane)
            for (std::uint32_t l = r.layer; l < r.layer + r.layers; ++l)
                for (std::uint32_t m = r.mip; m < r.mip + r.mips; ++m) {
                    b.Transition.Subresource = m + l * mips + plane * mips * layers;
                    out.push_back(b);
                }
    }
    for (const BufferBarrier& bb : buffers) {
        const D3DBuffer* buf = device_.buffers_.get(bb.buffer);
        if (!device_.chk(buf != nullptr, "barrier: buffer is not alive")) continue;
        if (buf->desc.memory != MemoryKind::Device) continue;  // upload and readback heaps have fixed states
        D3D12_RESOURCE_BARRIER b{};
        if (bb.before == ResourceState::ShaderWrite && bb.after == ResourceState::ShaderWrite) {
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = buf->resource.Get();
            out.push_back(b);
            continue;
        }
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = buf->resource.Get();
        b.Transition.StateBefore = buffer_state(bb.before);
        b.Transition.StateAfter = buffer_state(bb.after);
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        if (b.Transition.StateBefore != b.Transition.StateAfter) out.push_back(b);
    }
    if (!out.empty()) list_->ResourceBarrier(static_cast<UINT>(out.size()), out.data());
}
void D3DCommandList::timestamp(QueryPoolHandle pool, std::uint32_t index) {
    D3DQueryPool* p = device_.pools_.get(pool);
    if (p == nullptr || index >= p->count) return;
    // A copy list may only write into a COPY_QUEUE_TIMESTAMP heap; a TIMESTAMP heap there removes the device.
    p->queues[index] = static_cast<std::uint8_t>(queue_);
    if (queue_ == QueueType::Copy) return;
    list_->EndQuery(p->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    resolves_.push_back(PendingResolve{pool, index});
}
void D3DCommandList::begin_render_pass(const RenderPassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_render_pass: not recording or a pass is open")) return;
    if (!device_.chk(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
    if (!device_.chk(queue_ == QueueType::Graphics, "begin_render_pass on a non-graphics queue")) return;
    blit_open_ = false;
    ++render_encoders;
    if (desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp) timestamp(desc.timestamps, desc.timestamp_begin);
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[kMaxColorTargets];
    D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
    bool has_dsv = false;
    pass_width_ = pass_height_ = 0;
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        const D3DTexture* t = device_.textures_.get(desc.colors[i].texture);
        if (!device_.chk(t != nullptr && t->resource != nullptr, "begin_render_pass: color attachment is not alive")) return;
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = dxgi_format(t->desc.format);
        if (t->desc.type == TextureType::Texture2DArray || t->desc.type == TextureType::TextureCube) { rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; rv.Texture2DArray.MipSlice = desc.colors[i].mip; rv.Texture2DArray.FirstArraySlice = desc.colors[i].layer; rv.Texture2DArray.ArraySize = 1; }
        else if (t->desc.type == TextureType::Texture3D) { rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D; rv.Texture3D.MipSlice = desc.colors[i].mip; rv.Texture3D.FirstWSlice = desc.colors[i].layer; rv.Texture3D.WSize = 1; }
        else if (t->desc.samples > 1) rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
        else { rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; rv.Texture2D.MipSlice = desc.colors[i].mip; }
        rtvs[i] = device_.rtv_slot();
        device_.device_->CreateRenderTargetView(t->resource.Get(), &rv, rtvs[i]);
        if (desc.colors[i].load == LoadOp::Clear) {
            float clear[4];
            for (int c = 0; c < 4; ++c) clear[c] = half_float(t->desc.format) ? nearest_half(desc.colors[i].clear[c]) : desc.colors[i].clear[c];
            list_->ClearRenderTargetView(rtvs[i], clear, 0, nullptr);
        }
        if (desc.colors[i].resolve.valid()) pending_resolves_.emplace_back(desc.colors[i].texture, desc.colors[i].resolve);
        pass_width_ = std::max(1u, t->desc.width >> desc.colors[i].mip);
        pass_height_ = std::max(1u, t->desc.height >> desc.colors[i].mip);
    }
    if (desc.depth.texture.valid()) {
        const D3DTexture* t = device_.textures_.get(desc.depth.texture);
        if (!device_.chk(t != nullptr, "begin_render_pass: depth attachment is not alive")) return;
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = dxgi_format(t->desc.format);
        dv.ViewDimension = t->desc.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        dsv = device_.dsv_slot();
        device_.device_->CreateDepthStencilView(t->resource.Get(), &dv, dsv);
        has_dsv = true;
        if (desc.depth.load == LoadOp::Clear) {
            D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAG_DEPTH;
            if (t->desc.format == Format::D32FloatS8) flags |= D3D12_CLEAR_FLAG_STENCIL;
            list_->ClearDepthStencilView(dsv, flags, desc.depth.clear_depth, desc.depth.clear_stencil, 0, nullptr);
        }
        pass_width_ = t->desc.width;
        pass_height_ = t->desc.height;
        depth_resolve_ = {};
        if (desc.depth.resolve.valid()) {
            const D3DTexture* r = device_.textures_.get(desc.depth.resolve);
            if (!device_.chk(device_.caps_.depth_resolve_farthest && r != nullptr && r->resource != nullptr && t->desc.samples > 1 && r->desc.samples == 1 && r->desc.format == t->desc.format, "begin_render_pass: the depth resolve needs the capability, a multisampled depth attachment and a live single-sample target of its format")) return;
            depth_resolve_ = {desc.depth.texture, desc.depth.resolve};
        }
    }
    if (!device_.chk(desc.color_count > 0 || has_dsv, "begin_render_pass: no attachments")) return;
    list_->OMSetRenderTargets(desc.color_count, desc.color_count > 0 ? rtvs : nullptr, FALSE, has_dsv ? &dsv : nullptr);
    const D3D12_VIEWPORT vp{0, 0, static_cast<float>(pass_width_), static_cast<float>(pass_height_), 0, 1};
    const D3D12_RECT sc{0, 0, static_cast<LONG>(pass_width_), static_cast<LONG>(pass_height_)};
    list_->RSSetViewports(1, &vp);
    list_->RSSetScissorRects(1, &sc);
    list_->OMSetStencilRef(0);
    in_render_ = true;
    pipeline_ = nullptr;
    param_buffers_.reset();
    for (BoundVertexBuffer& vb : vertex_buffers_) vb = {};
    // the end timestamp is written at end_render_pass
    end_timestamp_pool_ = desc.timestamps;
    end_timestamp_ = desc.timestamp_end;
}
void D3DCommandList::end_render_pass() {
    if (!device_.chk(in_render_, "end_render_pass without begin")) return;
    if (end_timestamp_pool_.valid() && end_timestamp_ != kNoTimestamp) timestamp(end_timestamp_pool_, end_timestamp_);
    in_render_ = false;
    pipeline_ = nullptr;
    param_buffers_.reset();
    for (BoundVertexBuffer& vb : vertex_buffers_) vb = {};
    // MSAA resolves: subresource 0 of both, the one ResolveSubresource reads and writes, sits in the render-target state around it
    for (const auto& [src_h, dst_h] : pending_resolves_) {
        const D3DTexture* src = device_.textures_.get(src_h);
        const D3DTexture* dst = device_.textures_.get(dst_h);
        if (src == nullptr || dst == nullptr) continue;
        D3D12_RESOURCE_BARRIER to[2] = {};
        to[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; to[0].Transition.pResource = src->resource.Get(); to[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; to[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE; to[0].Transition.Subresource = 0;
        to[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; to[1].Transition.pResource = dst->resource.Get(); to[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET; to[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST; to[1].Transition.Subresource = 0;
        list_->ResourceBarrier(2, to);
        list_->ResolveSubresource(dst->resource.Get(), 0, src->resource.Get(), 0, dxgi_format(dst->desc.format));
        D3D12_RESOURCE_BARRIER back[2] = {to[0], to[1]};
        std::swap(back[0].Transition.StateBefore, back[0].Transition.StateAfter);
        std::swap(back[1].Transition.StateBefore, back[1].Transition.StateAfter);
        list_->ResourceBarrier(2, back);
    }
    pending_resolves_.clear();
    const D3DTexture* deep = depth_resolve_.first.valid() ? device_.textures_.get(depth_resolve_.first) : nullptr;
    const D3DTexture* farthest = depth_resolve_.second.valid() ? device_.textures_.get(depth_resolve_.second) : nullptr;
    depth_resolve_ = {};
    ComPtr<ID3D12GraphicsCommandList1> list1;
    if (deep != nullptr && farthest != nullptr && device_.chk(SUCCEEDED(list_.As(&list1)), "end_render_pass: the depth resolve needs ID3D12GraphicsCommandList1")) {
        D3D12_RESOURCE_BARRIER to[2] = {};
        for (D3D12_RESOURCE_BARRIER& b : to) { b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE; }
        to[0].Transition.pResource = deep->resource.Get();
        to[0].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
        to[1].Transition.pResource = farthest->resource.Get();
        to[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
        list1->ResourceBarrier(2, to);
        list1->ResolveSubresourceRegion(farthest->resource.Get(), 0, 0, 0, deep->resource.Get(), 0, nullptr, dxgi_format(farthest->desc.format), D3D12_RESOLVE_MODE_MAX);
        for (D3D12_RESOURCE_BARRIER& b : to) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        list1->ResourceBarrier(2, to);
    }
}
void D3DCommandList::set_pipeline(PipelineHandle h) {
    const D3DPipeline* p = device_.pipelines_.get(h);
    if (!device_.chk(p != nullptr, "set_pipeline: pipeline is not alive")) return;
    if (!device_.chk(p->is_compute ? in_compute_ : in_render_, "set_pipeline: pipeline kind does not match the open pass")) return;
    pipeline_ = p;
    param_buffers_.reset();
    if (p->state != nullptr) list_->SetPipelineState(p->state.Get());
    if (p->is_compute) list_->SetComputeRootSignature(p->root.Get());
    else { list_->SetGraphicsRootSignature(p->root.Get()); list_->IASetPrimitiveTopology(p->topology); bind_vertex_buffers(); }
    bind_tables();
    for (const RootParam& rp : p->layout.params) {
        if (rp.kind != BindingKind::Texture && rp.kind != BindingKind::StorageTexture) continue;
        const D3D12_GPU_DESCRIPTOR_HANDLE null_view = device_.resource_gpu(rp.kind == BindingKind::Texture ? device_.null_srv_ : device_.null_uav_);
        if (p->is_compute) list_->SetComputeRootDescriptorTable(rp.index, null_view);
        else list_->SetGraphicsRootDescriptorTable(rp.index, null_view);
    }
}
// Bindless tables by reflected slot: a root SRV over the whole table or a root CBV at the selected window.
void D3DCommandList::bind_tables() {
    const D3DPipeline* p = pipeline_;
    if (p == nullptr) return;
    for (const RootParam& rp : p->layout.params) {
        ID3D12Resource* table = nullptr;
        std::uint64_t window = 0;
        if (rp.table == 1) { table = device_.table_textures_.Get(); window = window_textures_; }
        else if (rp.table == 2) table = device_.table_samplers_.Get();
        else if (rp.table == 3) { table = device_.table_buffers_.Get(); window = window_buffers_; }
        if (table == nullptr) continue;
        if (rp.kind == BindingKind::ConstantBuffer) {
            const D3D12_GPU_VIRTUAL_ADDRESS addr = table->GetGPUVirtualAddress() + window * kBindlessWindowBytes;
            if (p->is_compute) list_->SetComputeRootConstantBufferView(rp.index, addr);
            else list_->SetGraphicsRootConstantBufferView(rp.index, addr);
            continue;
        }
        if (p->is_compute) list_->SetComputeRootShaderResourceView(rp.index, table->GetGPUVirtualAddress());
        else list_->SetGraphicsRootShaderResourceView(rp.index, table->GetGPUVirtualAddress());
    }
}
void D3DCommandList::set_bindless_window(std::uint32_t textures, std::uint32_t buffers) {
    if (!device_.chk(recording_, "set_bindless_window: list is not recording")) return;
    if (!device_.chk(textures < std::max(1u, device_.textures_idx_.windows()) && buffers < std::max(1u, device_.buffers_idx_.windows()), "set_bindless_window: window beyond the bindless table")) return;
    window_textures_ = textures;
    window_buffers_ = buffers;
    if (pipeline_ != nullptr && (in_render_ || in_compute_)) bind_tables();
}
void D3DCommandList::set_viewport(const Viewport& vp) {
    if (!device_.chk(in_render_, "set_viewport outside a render pass")) return;
    const D3D12_VIEWPORT v{vp.x, vp.y, vp.width, vp.height, vp.min_depth, vp.max_depth};
    list_->RSSetViewports(1, &v);
}
void D3DCommandList::set_scissor(const Rect& r) {
    if (!device_.chk(in_render_, "set_scissor outside a render pass")) return;
    const D3D12_RECT rc{r.x, r.y, static_cast<LONG>(r.x + static_cast<std::int32_t>(r.width)), static_cast<LONG>(r.y + static_cast<std::int32_t>(r.height))};
    list_->RSSetScissorRects(1, &rc);
}
void D3DCommandList::set_stencil_reference(std::uint8_t ref) {
    if (!device_.chk(in_render_, "set_stencil_reference outside a render pass")) return;
    list_->OMSetStencilRef(ref);
}
void D3DCommandList::bind_vertex_buffers() {
    if (pipeline_ == nullptr || pipeline_->is_compute) return;
    for (std::uint32_t slot = 0; slot < pipeline_->vertex_buffer_count; ++slot) {
        if (!vertex_buffers_[slot].bound) continue;
        D3D12_VERTEX_BUFFER_VIEW v{};
        v.BufferLocation = vertex_buffers_[slot].addr;
        v.SizeInBytes = vertex_buffers_[slot].size;
        v.StrideInBytes = pipeline_->strides[slot];
        list_->IASetVertexBuffers(slot, 1, &v);
    }
}
void D3DCommandList::set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    const D3DBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(in_render_ && b != nullptr, "set_vertex_buffer: no render pass or buffer not alive")) return;
    if (!device_.chk(slot < kMaxVertexStreams, "set_vertex_buffer: slot out of range")) return;
    if (!device_.chk(offset < b->desc.size, "set_vertex_buffer: offset beyond the buffer")) return;
    vertex_buffers_[slot] = BoundVertexBuffer{b->resource->GetGPUVirtualAddress() + offset, static_cast<UINT>(b->desc.size - offset), true};
    if (pipeline_ != nullptr && !pipeline_->is_compute && slot < pipeline_->vertex_buffer_count) {
        D3D12_VERTEX_BUFFER_VIEW v{};
        v.BufferLocation = vertex_buffers_[slot].addr;
        v.SizeInBytes = vertex_buffers_[slot].size;
        v.StrideInBytes = pipeline_->strides[slot];
        list_->IASetVertexBuffers(slot, 1, &v);
    }
}
void D3DCommandList::set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) {
    if (silent_) return;
    const D3DBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr, "set_index_buffer: buffer not alive")) return;
    D3D12_INDEX_BUFFER_VIEW v{};
    v.BufferLocation = b->resource->GetGPUVirtualAddress() + offset;
    v.SizeInBytes = static_cast<UINT>(b->desc.size - offset);
    v.Format = type == IndexType::UInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    list_->IASetIndexBuffer(&v);
}
void D3DCommandList::push_constants(std::span<const std::uint8_t> data) {
    if (!device_.chk(pipeline_ != nullptr, "push_constants: no pipeline set")) return;
    if (!device_.chk(data.size() <= kMaxPushConstantBytes, "push_constants: more than kMaxPushConstantBytes")) return;
    if (pipeline_->layout.push_index < 0) return;
    if (data.size() < pipeline_->layout.push_bytes) { (void)device_.chk(false, short_push_message(data.size(), pipeline_->layout.push_bytes)); return; }
    std::uint32_t words[kMaxPushConstantBytes / 4] = {};
    std::memcpy(words, data.data(), data.size());
    const UINT n = std::min<UINT>(pipeline_->layout.push_dwords, static_cast<UINT>((data.size() + 3) / 4));
    if (pipeline_->is_compute) list_->SetComputeRoot32BitConstants(static_cast<UINT>(pipeline_->layout.push_index), n, words, 0);
    else list_->SetGraphicsRoot32BitConstants(static_cast<UINT>(pipeline_->layout.push_index), n, words, 0);
}
std::uint32_t D3DDevice::parameter_view(D3DTexture& t, BindingKind kind, const TextureRange& r) {
    if (!t.mip_views.empty() && r.mips == 1 && r.layer == 0 && r.layers == texture_layers(t.desc)) return t.mip_views[(kind == BindingKind::StorageTexture ? t.desc.mips : 0) + r.mip];
    std::lock_guard lock(views_mutex_);
    for (const D3DView& v : t.views) if (v.kind == kind && v.range == r) return v.heap_index;
    const std::uint32_t index = make_view(t, kind, r);
    if (index != kInvalidBindless) t.views.push_back(D3DView{kind, r, index});
    return index;
}
std::uint32_t D3DDevice::make_view(const D3DTexture& t, BindingKind kind, const TextureRange& r) {
    const std::uint32_t slot = views_idx_.allocate();
    if (slot == kInvalidBindless) return kInvalidBindless;
    const std::uint32_t index = desc_.bindless_textures + desc_.bindless_buffers + slot;
    const TextureDesc& d = t.desc;
    const bool array = d.type == TextureType::Texture2DArray || d.type == TextureType::TextureCube;
    if (kind == BindingKind::Texture) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = srv_format(d.format);
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (d.type == TextureType::Texture3D) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            sv.Texture3D.MostDetailedMip = r.mip;
            sv.Texture3D.MipLevels = r.mips;
        } else if (d.type == TextureType::TextureCube && r.layer == 0 && r.layers == texture_layers(d)) {
            sv.ViewDimension = d.layers > 1 ? D3D12_SRV_DIMENSION_TEXTURECUBEARRAY : D3D12_SRV_DIMENSION_TEXTURECUBE;
            if (d.layers > 1) { sv.TextureCubeArray.MostDetailedMip = r.mip; sv.TextureCubeArray.MipLevels = r.mips; sv.TextureCubeArray.NumCubes = d.layers; }
            else { sv.TextureCube.MostDetailedMip = r.mip; sv.TextureCube.MipLevels = r.mips; }
        } else if (array) {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            sv.Texture2DArray.MostDetailedMip = r.mip;
            sv.Texture2DArray.MipLevels = r.mips;
            sv.Texture2DArray.FirstArraySlice = r.layer;
            sv.Texture2DArray.ArraySize = r.layers;
        } else {
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MostDetailedMip = r.mip;
            sv.Texture2D.MipLevels = r.mips;
        }
        device_->CreateShaderResourceView(t.resource.Get(), &sv, resource_cpu(index));
    } else {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
        uv.Format = dxgi_format(d.format);
        if (d.type == TextureType::Texture3D) {
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            uv.Texture3D.MipSlice = r.mip;
            uv.Texture3D.FirstWSlice = 0;
            uv.Texture3D.WSize = std::max(1u, d.depth >> r.mip);
        } else if (array) {
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            uv.Texture2DArray.MipSlice = r.mip;
            uv.Texture2DArray.FirstArraySlice = r.layer;
            uv.Texture2DArray.ArraySize = r.layers;
        } else {
            uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uv.Texture2D.MipSlice = r.mip;
        }
        device_->CreateUnorderedAccessView(t.resource.Get(), nullptr, &uv, resource_cpu(index));
    }
    return index;
}
void D3DCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    D3DTexture* t = device_.textures_.get(texture);
    if (!device_.chk(pipeline_ != nullptr && t != nullptr && t->resource != nullptr, "set_parameter_texture: no pipeline or texture not alive")) return;
    TextureRange r;
    if (!resolve_range(t->desc, range, r)) { (void)device_.chk(false, "set_parameter_texture: the range leaves the texture " + t->name); return; }
    if (!param_buffers_.texture(kind, slot, device_.check_texture_kind(pipeline_->name, pipeline_->declared_textures, kind, slot, t->desc, r))) return;
    if (device_.validation()) {
        if (const std::string error = parameter_texture_error(t->desc, kind, r); !error.empty()) { (void)device_.chk(false, error); return; }
    }
    if (pipeline_->layout.find(kind, slot) < 0) return;  // a texture the pipeline does not read, as an unread buffer slot
    const std::uint32_t heap_index = device_.parameter_view(*t, kind, r);
    if (!device_.chk(heap_index != kInvalidBindless, "set_parameter_texture: the heap's parameter views are used up")) return;
    // every table at the slot: two stages of separate modules get one table each (vertex and pixel visibility)
    for (const RootParam& rp : pipeline_->layout.params) {
        if (rp.slot != slot || rp.kind != kind) continue;
        if (pipeline_->is_compute) list_->SetComputeRootDescriptorTable(rp.index, device_.resource_gpu(heap_index));
        else list_->SetGraphicsRootDescriptorTable(rp.index, device_.resource_gpu(heap_index));
    }
}
void D3DCommandList::set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    if (slot == kNoParameterSlot) return;
    const D3DBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(pipeline_ != nullptr && b != nullptr, "set_parameter_buffer: no pipeline or buffer not alive")) return;
    const int index = pipeline_->layout.find_buffer(kind, slot);
    if (!device_.chk(index >= 0, "set_parameter_buffer: the pipeline has no buffer parameter at this kind and slot")) return;
    if (!device_.chk(pipeline_->layout.params[static_cast<std::size_t>(index)].table == 0, "set_parameter_buffer: the bindless tables are bound by the device")) return;
    param_buffers_.set(kind, slot);
    const D3D12_GPU_VIRTUAL_ADDRESS addr = b->resource->GetGPUVirtualAddress() + offset;
    // every stage's own parameter at the slot: two stages of separate modules get one each (vertex and pixel visibility)
    for (const RootParam& rp : pipeline_->layout.params) {
        if (rp.slot != slot || rp.kind != kind || rp.table != 0) continue;
        if (pipeline_->is_compute) {
            if (rp.kind == BindingKind::ConstantBuffer) list_->SetComputeRootConstantBufferView(rp.index, addr);
            else if (rp.writable) list_->SetComputeRootUnorderedAccessView(rp.index, addr);
            else list_->SetComputeRootShaderResourceView(rp.index, addr);
        } else {
            if (rp.kind == BindingKind::ConstantBuffer) list_->SetGraphicsRootConstantBufferView(rp.index, addr);
            else if (rp.writable) list_->SetGraphicsRootUnorderedAccessView(rp.index, addr);
            else list_->SetGraphicsRootShaderResourceView(rp.index, addr);
        }
    }
}
bool D3DCommandList::check_declared_buffers(std::string_view call) const {
    if (param_buffers_.refused()) return false;
    if (pipeline_ != nullptr && pipeline_->state == nullptr) return false;  // a proven pipeline draws nothing
    if (!device_.validation() || pipeline_ == nullptr) return true;
    const std::string err = param_buffers_.unset_error(call, pipeline_->name, pipeline_->declared_buffers);
    return err.empty() || device_.chk(false, err);
}
void D3DCommandList::draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (!device_.chk(in_render_ && pipeline_ != nullptr, "draw: no render pass or pipeline")) return;
    if (!check_declared_buffers("draw")) return;
    list_->DrawInstanced(vertices, instances, first_vertex, first_instance);
    ++draws;
}
void D3DCommandList::draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (!device_.chk(in_render_ && pipeline_ != nullptr, "draw_indexed: no render pass or pipeline")) return;
    if (!check_declared_buffers("draw_indexed")) return;
    list_->DrawIndexedInstanced(indices, instances, first_index, vertex_offset, first_instance);
    ++draws;
}
void D3DCommandList::draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const D3DBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(in_render_ && pipeline_ != nullptr && b != nullptr, "draw_indirect: no render pass, pipeline or args")) return;
    if (!check_declared_buffers("draw_indirect")) return;
    ID3D12CommandSignature* sig = device_.draw_signature(stride);
    if (sig != nullptr) list_->ExecuteIndirect(sig, count, b->resource.Get(), offset, nullptr, 0);
    draws += count;
}
void D3DCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const D3DBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(in_render_ && pipeline_ != nullptr && b != nullptr, "draw_indexed_indirect: no render pass, pipeline or args")) return;
    if (!check_declared_buffers("draw_indexed_indirect")) return;
    ID3D12CommandSignature* sig = device_.draw_indexed_signature(stride);
    if (sig != nullptr) list_->ExecuteIndirect(sig, count, b->resource.Get(), offset, nullptr, 0);
    draws += count;
}
void D3DCommandList::draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) {
    const D3DBuffer* b = device_.buffers_.get(records);
    const D3DBuffer* r = device_.buffers_.get(ranges);
    if (!device_.chk(in_render_ && pipeline_ != nullptr && b != nullptr && r != nullptr && range_offset % 4 == 0, "draw_indexed_indirect_count: no render pass, pipeline, records or ranges")) return;
    // SV_InstanceID leaves out the start instance on D3D12: only the push block's first word carries the base
    if (!device_.chk(pipeline_->layout.push_index >= 0, "draw_indexed_indirect_count: the pipeline has no push block for the instance base")) return;
    if (max_draws == 0 || !check_declared_buffers("draw_indexed_indirect_count")) return;
    ID3D12CommandSignature* sig = device_.count_signature(pipeline_->root.Get(), pipeline_->layout.push_index);
    if (sig != nullptr) list_->ExecuteIndirect(sig, max_draws, b->resource.Get(), static_cast<std::uint64_t>(first) * sizeof(DrawCountRecord), r->resource.Get(), range_offset + 4);
    ++draws;
}
void D3DCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    if (!device_.chk(recording_ && !in_render_ && !in_compute_, "begin_compute_pass: not recording or a pass is open")) return;
    if (!device_.chk(queue_ != QueueType::Copy, "begin_compute_pass on the copy queue")) return;
    blit_open_ = false;
    ++compute_encoders;
    if (desc.timestamps.valid() && desc.timestamp_begin != kNoTimestamp) timestamp(desc.timestamps, desc.timestamp_begin);
    in_compute_ = true;
    pipeline_ = nullptr;
    param_buffers_.reset();
    end_timestamp_pool_ = desc.timestamps;
    end_timestamp_ = desc.timestamp_end;
}
void D3DCommandList::end_compute_pass() {
    if (!device_.chk(in_compute_, "end_compute_pass without begin")) return;
    if (end_timestamp_pool_.valid() && end_timestamp_ != kNoTimestamp) timestamp(end_timestamp_pool_, end_timestamp_);
    in_compute_ = false;
    pipeline_ = nullptr;
    param_buffers_.reset();
}
// Restore descriptor heaps now. The next pipeline bind restores the rest.
bool D3DCommandList::run_native(std::span<const NativeTexture> textures, NativeCommandFn fn, void* user) {
    if (!device_.chk(recording_ && !in_render_ && queue_ != QueueType::Copy, "run_native: not recording, in a render pass or on the copy queue")) return false;
    if (!device_.chk(fn != nullptr && textures.size() <= kMaxNativeTextures, "run_native: no function or more textures than a native context holds")) return false;
    NativeCommandContext context;
    context.backend = Backend::D3D12;
    context.device = device_.device_.Get();
    context.command_list = list_.Get();
    for (std::size_t i = 0; i < textures.size(); ++i) {
        const D3DTexture* t = device_.textures_.get(textures[i].texture);
        if (!device_.chk(t != nullptr && t->resource != nullptr, "run_native: texture is not alive")) return false;
        context.textures[i] = t->resource.Get();
        context.states[i] = static_cast<std::uint32_t>(resource_state(textures[i].state));
    }
    blit_open_ = false;
    const bool ok = fn(context, user);
    ID3D12DescriptorHeap* heaps[] = {device_.resource_heap_.Get(), device_.sampler_heap_.Get()};
    list_->SetDescriptorHeaps(2, heaps);
    pipeline_ = nullptr;
    return ok;
}
void D3DCommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (!device_.chk(in_compute_ && pipeline_ != nullptr, "dispatch: no compute pass or pipeline")) return;
    if (!check_declared_buffers("dispatch")) return;
    list_->Dispatch(x, y, z);
    ++dispatches;
}
void D3DCommandList::dispatch_indirect(BufferHandle args, std::uint64_t offset) {
    const D3DBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(in_compute_ && pipeline_ != nullptr && b != nullptr, "dispatch_indirect: no compute pass, pipeline or args")) return;
    if (!check_declared_buffers("dispatch_indirect")) return;
    ID3D12CommandSignature* sig = device_.dispatch_signature();
    if (sig != nullptr) list_->ExecuteIndirect(sig, 1, b->resource.Get(), offset, nullptr, 0);
    ++dispatches;
}
void D3DCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    if (silent_) return;
    const D3DBuffer* s = device_.buffers_.get(src);
    const D3DBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(!in_render_ && !in_compute_ && s != nullptr && d != nullptr, "copy_buffer: inside a pass or a buffer is not alive")) return;
    copy_run();
    list_->CopyBufferRegion(d->resource.Get(), doff, s->resource.Get(), so, size);
}
void D3DCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& r) {
    if (silent_) return;
    const D3DBuffer* s = device_.buffers_.get(src);
    const D3DTexture* t = device_.textures_.get(dst);
    if (!device_.chk(!in_render_ && !in_compute_ && s != nullptr && t != nullptr, "copy_buffer_to_texture: inside a pass or a resource is not alive")) return;
    copy_run();
    if (!device_.chk(pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0, "copy_buffer_to_texture: D3D12 needs a 256-byte aligned row pitch")) return;
    std::uint32_t w, h, depth;
    mip_extent(t->desc, r.mip, w, h, depth);
    const std::uint32_t rw = r.width == 0 ? w : r.width, rh = r.height == 0 ? h : r.height, rd = r.depth == 0 ? 1 : r.depth;
    D3D12_TEXTURE_COPY_LOCATION sl{};
    sl.pResource = s->resource.Get();
    sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Offset = so;
    // a compressed footprint spans whole blocks, the copy at a mip's edge included
    sl.PlacedFootprint.Footprint.Format = resource_format(t->desc.format);
    sl.PlacedFootprint.Footprint.Width = copy_columns(t->desc.format, rw) * format_block_width(t->desc.format);
    sl.PlacedFootprint.Footprint.Height = copy_rows(t->desc.format, rh) * format_block_height(t->desc.format);
    sl.PlacedFootprint.Footprint.Depth = rd;
    sl.PlacedFootprint.Footprint.RowPitch = pitch;
    D3D12_TEXTURE_COPY_LOCATION dl{};
    dl.pResource = t->resource.Get();
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.SubresourceIndex = r.mip + r.layer * t->desc.mips;
    list_->CopyTextureRegion(&dl, r.x, r.y, r.z, &sl, nullptr);
}
void D3DCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& r, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    if (silent_) return;
    const D3DTexture* t = device_.textures_.get(src);
    const D3DBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(!in_render_ && !in_compute_ && t != nullptr && d != nullptr, "copy_texture_to_buffer: inside a pass or a resource is not alive")) return;
    copy_run();
    if (!device_.chk(pitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0, "copy_texture_to_buffer: D3D12 needs a 256-byte aligned row pitch")) return;
    std::uint32_t w, h, depth;
    mip_extent(t->desc, r.mip, w, h, depth);
    const std::uint32_t rw = r.width == 0 ? w : r.width, rh = r.height == 0 ? h : r.height, rd = r.depth == 0 ? 1 : r.depth;
    D3D12_TEXTURE_COPY_LOCATION sl{};
    sl.pResource = t->resource.Get();
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.SubresourceIndex = r.mip + r.layer * t->desc.mips;
    D3D12_TEXTURE_COPY_LOCATION dl{};
    dl.pResource = d->resource.Get();
    dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dl.PlacedFootprint.Offset = doff;
    dl.PlacedFootprint.Footprint.Format = resource_format(t->desc.format);
    dl.PlacedFootprint.Footprint.Width = copy_columns(t->desc.format, rw) * format_block_width(t->desc.format);
    dl.PlacedFootprint.Footprint.Height = copy_rows(t->desc.format, rh) * format_block_height(t->desc.format);
    dl.PlacedFootprint.Footprint.Depth = rd;
    dl.PlacedFootprint.Footprint.RowPitch = pitch;
    const D3D12_BOX box{r.x, r.y, r.z, r.x + dl.PlacedFootprint.Footprint.Width, r.y + dl.PlacedFootprint.Footprint.Height, r.z + rd};
    list_->CopyTextureRegion(&dl, 0, 0, 0, &sl, &box);
}
void D3DCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    if (silent_) return;
    const D3DTexture* s = device_.textures_.get(src);
    const D3DTexture* d = device_.textures_.get(dst);
    if (!device_.chk(!in_render_ && !in_compute_ && s != nullptr && d != nullptr, "copy_texture: inside a pass or a resource is not alive")) return;
    copy_run();
    std::uint32_t w, h, depth;
    mip_extent(s->desc, sr.mip, w, h, depth);
    const std::uint32_t rw = sr.width == 0 ? w : sr.width, rh = sr.height == 0 ? h : sr.height, rd = sr.depth == 0 ? 1 : sr.depth;
    D3D12_TEXTURE_COPY_LOCATION sl{};
    sl.pResource = s->resource.Get();
    sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.SubresourceIndex = sr.mip + sr.layer * s->desc.mips;
    D3D12_TEXTURE_COPY_LOCATION dl{};
    dl.pResource = d->resource.Get();
    dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dl.SubresourceIndex = dr.mip + dr.layer * d->desc.mips;
    const D3D12_BOX box{sr.x, sr.y, sr.z, sr.x + rw, sr.y + rh, sr.z + rd};
    list_->CopyTextureRegion(&dl, dr.x, dr.y, dr.z, &sl, &box);
}
void D3DCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    if (silent_) return;
    if (!device_.chk(!in_render_ && !in_compute_, "write_timestamp inside a pass; use the pass descriptors")) return;
    blit_open_ = false;
    ++blit_encoders;
    timestamp(pool, index);
}

}  // namespace

bool d3d12_software_adapter(std::uint32_t flags, std::uint32_t vendor_id, std::uint32_t device_id) noexcept {
    return (flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || (vendor_id == 0x1414u && device_id == 0x8Cu);
}

namespace d3d12_faults {
void remove_at_submit(std::uint64_t count) noexcept { g_remove_in.store(count, std::memory_order_release); }
void fail_next_signal() noexcept { g_fail_signal.store(true); }
void hold_next_graphics_submit() noexcept { g_hold_next.store(true, std::memory_order_release); }
void refuse_next_graphics_pipeline() noexcept { g_refuse_pipeline.store(true, std::memory_order_release); }
void refuse_next_root_signature(bool warn_first) noexcept {
    g_warn_before_root_signature.store(warn_first, std::memory_order_release);
    g_refuse_root_signature.store(true, std::memory_order_release);
}
void hide_next_debug_queue() noexcept { g_hide_debug_queue.store(true, std::memory_order_release); }
void warn_at_next_destroy() noexcept { g_warn_at_destroy.store(true, std::memory_order_release); }
void release_held_queue() noexcept {
    std::lock_guard held(g_hold_mutex);
    g_hold_next.store(false, std::memory_order_release);
    if (g_held != nullptr) (void)g_held->Signal(1);
    g_held = nullptr;
}
}  // namespace d3d12_faults

std::unique_ptr<Device> create_d3d12_device(const DeviceDesc& desc) {
    auto d = std::make_unique<D3DDevice>(desc);
    if (!d->init()) return nullptr;
    return d;
}

ValidationCount validation_count_in_process() noexcept { return {g_validation_devices.load(std::memory_order_relaxed), g_validation_messages.load(std::memory_order_relaxed), g_gpu_validation_devices.load(std::memory_order_relaxed)}; }

}  // namespace jage::rhi
