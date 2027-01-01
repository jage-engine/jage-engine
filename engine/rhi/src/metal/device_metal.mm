// The Metal backend: Apple silicon, Metal 3 with argument buffer tier 2 and residency sets (macOS 15, iOS 18).
#include "jage/core/apple_system.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/application.hpp"
#include <cerrno>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if JAGE_OS_MACOS
#import <AppKit/AppKit.h>
#import <QuartzCore/CABase.h>
#import <IOKit/IOKitLib.h>
#else
#include "jage/platform/ios.hpp"
#endif
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/runtime.h>
#include <sys/sysctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../common/device_base.hpp"
#include "../common/device_refusal.hpp"
#include "../common/external_image.hpp"
#include "../common/gpu_failure_log.hpp"
#include "../common/gpu_hang_guard.hpp"
#include "../common/held_waits.hpp"
#include "metal_cache.hpp"
#include "metal_faults.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/stall_clock.hpp"
#include "jage/platform/time.hpp"
#include "jage/rhi/gpu_runs.hpp"
#include "jage/rhi/metal_set.hpp"
#include "jage/shaders/compiler.hpp"

// Rides on a drawable as an associated object and counts it until it is freed.
@interface JageDrawableCount : NSObject
- (instancetype)initWithCount:(std::shared_ptr<std::atomic<std::uint32_t>>)count;
@end
@implementation JageDrawableCount {
    std::shared_ptr<std::atomic<std::uint32_t>> count_;
}
- (instancetype)initWithCount:(std::shared_ptr<std::atomic<std::uint32_t>>)count {
    if ((self = [super init]) != nil) {
        count_ = std::move(count);
        count_->fetch_add(1, std::memory_order_acq_rel);
    }
    return self;
}
- (void)dealloc {
    if (count_ != nullptr) count_->fetch_sub(1, std::memory_order_acq_rel);
}
@end

namespace jage::rhi {

namespace metal_faults {
namespace {
std::atomic<std::uint32_t> g_no_shared_events{0}, g_no_submit_buffers{0}, g_refused_submits{0}, g_failed_batches{0}, g_drop_unsignalled{0}, g_fail_lists{0};
std::atomic<bool> g_drop_unsignalled_recovery{false};
std::atomic<std::uint8_t> g_fail_lists_kind{static_cast<std::uint8_t>(ListFailure::None)};
std::atomic<std::uint64_t> g_batch_waits{0};
std::atomic<bool> g_hold_next{false};
std::atomic<bool> g_refuse_pipeline{false};
std::atomic<std::uint8_t> g_unlink_archive_on_load{0};
std::mutex g_hold_mutex;
std::deque<id<MTLSharedEvent>> g_held;  // oldest first
bool take(std::atomic<std::uint32_t>& left) noexcept {
    std::uint32_t n = left.load(std::memory_order_acquire);
    while (n != 0 && !left.compare_exchange_weak(n, n - 1, std::memory_order_acq_rel)) {}
    return n != 0;
}
constexpr std::uint32_t kHangNumbers = 4;
std::atomic<std::uint64_t> g_list_submits{0}, g_hang_at[kHangNumbers]{};  // 0: no submit
std::atomic<std::uint32_t> g_hang_next{0};
// `hangs_over`: the device's hangs whose pause has ended; a submit already on its way when the hang before it came is part of that one.
ListFailure take_list_failure(std::uint64_t hangs_over) noexcept {
    const std::uint64_t number = g_list_submits.fetch_add(1, std::memory_order_acq_rel) + 1;
    std::uint32_t next = g_hang_next.load(std::memory_order_acquire);
    if (next < kHangNumbers && hangs_over >= next) {
        const std::uint64_t at = g_hang_at[next].load(std::memory_order_acquire);
        if (at != 0 && number >= at && g_hang_next.compare_exchange_strong(next, next + 1, std::memory_order_acq_rel)) return ListFailure::Hang;
    }
    if (!take(g_fail_lists)) return ListFailure::None;
    return static_cast<ListFailure>(g_fail_lists_kind.load(std::memory_order_acquire));
}
}  // namespace
void fail_shared_events(std::uint32_t count) noexcept { g_no_shared_events.store(count, std::memory_order_release); }
void fail_submit_buffers(std::uint32_t count) noexcept { g_no_submit_buffers.store(count, std::memory_order_release); }
void refuse_submits(std::uint32_t count) noexcept { g_refused_submits.store(count, std::memory_order_release); }
void fail_batches(std::uint32_t count) noexcept { g_failed_batches.store(count, std::memory_order_release); }
std::uint64_t batch_waits() noexcept { return g_batch_waits.load(std::memory_order_acquire); }
void hold_next_graphics_submit() noexcept { g_hold_next.store(true, std::memory_order_release); }
void refuse_next_graphics_pipeline() noexcept { g_refuse_pipeline.store(true, std::memory_order_release); }
void release_held_queue() noexcept {
    std::lock_guard held(g_hold_mutex);
    g_hold_next.store(false, std::memory_order_release);
    for (id<MTLSharedEvent> hold : g_held) hold.signaledValue = 1;
    g_held.clear();
}
void release_oldest_hold() noexcept {
    std::lock_guard held(g_hold_mutex);
    if (g_held.empty()) return;
    g_held.front().signaledValue = 1;
    g_held.pop_front();
}
void drop_submits_unsignalled(std::uint32_t count, bool recovery) noexcept {
    g_drop_unsignalled_recovery.store(recovery, std::memory_order_release);
    g_drop_unsignalled.store(count, std::memory_order_release);
}
void fail_list_submits(std::uint32_t count, ListFailure kind) noexcept {
    g_fail_lists_kind.store(static_cast<std::uint8_t>(kind), std::memory_order_release);
    g_fail_lists.store(count, std::memory_order_release);
}
void hang_at_submits(std::string_view numbers) noexcept {
    g_list_submits.store(0, std::memory_order_release);
    g_hang_next.store(0, std::memory_order_release);
    for (std::atomic<std::uint64_t>& at : g_hang_at) {
        std::uint64_t number = 0;
        const auto end = std::from_chars(numbers.data(), numbers.data() + numbers.size(), number).ptr;
        at.store(number, std::memory_order_release);
        numbers.remove_prefix(std::min(numbers.size(), static_cast<std::size_t>(end - numbers.data()) + 1));
    }
}
void unlink_next_archive_on_load(bool before_stage) noexcept {
    g_unlink_archive_on_load.store(before_stage ? 1u : 2u, std::memory_order_release);
}
void clear_unlink_archive_on_load() noexcept {
    g_unlink_archive_on_load.store(0u, std::memory_order_release);
}
}  // namespace metal_faults

namespace {

const char kDrawableCountKey = 0;

constexpr bool kKeepsGpuarchiver = metal_cache::keeps_gpuarchiver(metal_cache::this_system());
constexpr bool kUsesBinaryArchives = metal_cache::uses_binary_archives(metal_cache::this_system());

std::string jage_owned_bundle_cache_dir() {
    if constexpr (!kKeepsGpuarchiver) return {};
    char buf[4096] = {};
    const std::size_t n = ::confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
    if (n == 0 || n > sizeof(buf)) return {};
    NSBundle* bundle = NSBundle.mainBundle;
    NSString* bid = bundle.bundleIdentifier;
    const std::string bundle_id = bid != nil ? std::string([bid UTF8String]) : std::string();
    const bool has_build_id = [bundle.infoDictionary objectForKey:@"JageBuildId"] != nil;
    if (!metal_cache::is_jage_owned_bundle(bundle_id, has_build_id)) return {};
    return platform::join(std::string(buf), bundle_id);
}

// Process-wide shared .jage-live lock matching Metal's shared system MTLDevice lifetime; closed by the kernel on process exit.
void acquire_process_live_lock(const std::string& bundle_cache_dir) {
    if (bundle_cache_dir.empty()) return;
    static std::mutex lock_mutex;
    static int lock_fd = -1;
    std::lock_guard guard(lock_mutex);
    if (lock_fd >= 0) return;
    (void)metal_cache::make_bundle_cache(bundle_cache_dir);
    const std::string live_lock = platform::join(bundle_cache_dir, ".jage-live");
    const int fd = ::open(live_lock.c_str(), O_CREAT | O_RDONLY | O_CLOEXEC, 0644);
    if (fd < 0) return;
    int rc = 0;
    while ((rc = ::flock(fd, LOCK_SH)) != 0 && errno == EINTR) {}
    if (rc == 0) lock_fd = fd;
    else ::close(fd);
}

constexpr std::uint32_t kVertexBufferBase = kParameterSlotLimit;  // Metal buffer indices of vertex streams, above the parameter slots
constexpr NSUInteger kMaxLiveCommandBuffers = 4096;               // a queue's command buffers recorded or running at once
constexpr NSUInteger kFreedBufferBytes = 65536;                   // the zeros a released bindless buffer index reads

struct StageSlots {
    int push = -1, textures = -1, texture_cubes = -1, texture_arrays = -1, texture_volumes = -1, texture_samples = -1, samplers = -1, buffers = -1;
    std::uint32_t push_size = 0;
    bool windowed = false;  // the shader reads the constant-buffer handle table: bind each table at its window
};

StageSlots slots_from(std::span<const ShaderBinding> bindings) {
    StageSlots s;
    for (const ShaderBinding& b : bindings) {
        if (b.name == "gPush") { s.push = static_cast<int>(b.slot); s.push_size = b.size; }
        else if (b.name == "gTextures") s.textures = static_cast<int>(b.slot);
        else if (b.name == "gTexturesCube") s.texture_cubes = static_cast<int>(b.slot);  // the texture table again, read as cubes
        else if (b.name == "gTexturesArray") s.texture_arrays = static_cast<int>(b.slot);  // and read as 2D texture arrays
        else if (b.name == "gTextures3D") s.texture_volumes = static_cast<int>(b.slot);  // and read as 3D textures
        else if (b.name == "gTexturesMS") s.texture_samples = static_cast<int>(b.slot);  // and read as multisampled textures
        else if (b.name == "gSamplers") s.samplers = static_cast<int>(b.slot);
        else if (b.name == "gBuffers") s.buffers = static_cast<int>(b.slot);
        if ((b.name == "gTextures" || b.name == "gTexturesCube" || b.name == "gTexturesArray" || b.name == "gTextures3D" || b.name == "gTexturesMS" || b.name == "gSamplers" || b.name == "gBuffers") && b.kind == BindingKind::ConstantBuffer) s.windowed = true;
    }
    return s;
}

MTLPixelFormat pixel_format(Format f) {
    switch (f) {
        case Format::R8Unorm: return MTLPixelFormatR8Unorm;
        case Format::RG8Unorm: return MTLPixelFormatRG8Unorm;
        case Format::RGBA8Unorm: return MTLPixelFormatRGBA8Unorm;
        case Format::RGBA8Srgb: return MTLPixelFormatRGBA8Unorm_sRGB;
        case Format::BGRA8Unorm: return MTLPixelFormatBGRA8Unorm;
        case Format::BGRA8Srgb: return MTLPixelFormatBGRA8Unorm_sRGB;
        case Format::R16Float: return MTLPixelFormatR16Float;
        case Format::RG16Float: return MTLPixelFormatRG16Float;
        case Format::RGBA16Float: return MTLPixelFormatRGBA16Float;
        case Format::R16Uint: return MTLPixelFormatR16Uint;
        case Format::R32Float: return MTLPixelFormatR32Float;
        case Format::RG32Float: return MTLPixelFormatRG32Float;
        case Format::RGBA32Float: return MTLPixelFormatRGBA32Float;
        case Format::R32Uint: return MTLPixelFormatR32Uint;
        case Format::RG32Uint: return MTLPixelFormatRG32Uint;
        case Format::RGBA32Uint: return MTLPixelFormatRGBA32Uint;
        case Format::RG11B10Float: return MTLPixelFormatRG11B10Float;
        case Format::RGB10A2Unorm: return MTLPixelFormatRGB10A2Unorm;
        case Format::D32Float: return MTLPixelFormatDepth32Float;
        case Format::D32FloatS8: return MTLPixelFormatDepth32Float_Stencil8;
        case Format::D16Unorm: return MTLPixelFormatDepth16Unorm;
        case Format::BC1Srgb: return MTLPixelFormatBC1_RGBA_sRGB;
        case Format::BC3Srgb: return MTLPixelFormatBC3_RGBA_sRGB;
        case Format::BC4Unorm: return MTLPixelFormatBC4_RUnorm;
        case Format::BC5Unorm: return MTLPixelFormatBC5_RGUnorm;
        case Format::BC6HFloat: return MTLPixelFormatBC6H_RGBFloat;
        case Format::BC7Srgb: return MTLPixelFormatBC7_RGBAUnorm_sRGB;
        case Format::BC7Unorm: return MTLPixelFormatBC7_RGBAUnorm;
        case Format::R16Unorm: return MTLPixelFormatR16Unorm;
        case Format::RGBA8Uint: return MTLPixelFormatRGBA8Uint;
        case Format::RG16Unorm: return MTLPixelFormatRG16Unorm;
        case Format::RGBA16Unorm: return MTLPixelFormatRGBA16Unorm;
        case Format::ASTC4x4Unorm: return MTLPixelFormatASTC_4x4_LDR;
        case Format::ASTC4x4Srgb: return MTLPixelFormatASTC_4x4_sRGB;
        case Format::ASTC5x5Unorm: return MTLPixelFormatASTC_5x5_LDR;
        case Format::ASTC5x5Srgb: return MTLPixelFormatASTC_5x5_sRGB;
        case Format::ASTC6x6Unorm: return MTLPixelFormatASTC_6x6_LDR;
        case Format::ASTC6x6Srgb: return MTLPixelFormatASTC_6x6_sRGB;
        case Format::ASTC8x8Unorm: return MTLPixelFormatASTC_8x8_LDR;
        case Format::ASTC8x8Srgb: return MTLPixelFormatASTC_8x8_sRGB;
        case Format::Etc2Rgb8Srgb: return MTLPixelFormatETC2_RGB8_sRGB;
        case Format::Etc2Rgb8Unorm: return MTLPixelFormatETC2_RGB8;
        case Format::Etc2Rgba8Srgb: return MTLPixelFormatEAC_RGBA8_sRGB;
        case Format::Etc2Rgba8Unorm: return MTLPixelFormatEAC_RGBA8;
        case Format::EacR11Unorm: return MTLPixelFormatEAC_R11Unorm;
        case Format::EacRg11Unorm: return MTLPixelFormatEAC_RG11Unorm;
        case Format::Unknown: case Format::Count: break;
    }
    return MTLPixelFormatInvalid;
}
MTLVertexFormat vertex_format(VertexFormat f) {
    switch (f) {
        case VertexFormat::Float: return MTLVertexFormatFloat;
        case VertexFormat::Float2: return MTLVertexFormatFloat2;
        case VertexFormat::Float3: return MTLVertexFormatFloat3;
        case VertexFormat::Float4: return MTLVertexFormatFloat4;
        case VertexFormat::UByte4Norm: return MTLVertexFormatUChar4Normalized;
        case VertexFormat::UShort2: return MTLVertexFormatUShort2;
        case VertexFormat::UInt: return MTLVertexFormatUInt;
        case VertexFormat::Half2: return MTLVertexFormatHalf2;
        case VertexFormat::Half4: return MTLVertexFormatHalf4;
        case VertexFormat::Byte4Norm: return MTLVertexFormatChar4Normalized;
        case VertexFormat::Short2Norm: return MTLVertexFormatShort2Normalized;
        case VertexFormat::Short4Norm: return MTLVertexFormatShort4Normalized;
        case VertexFormat::UShort2Norm: return MTLVertexFormatUShort2Normalized;
        case VertexFormat::UShort4Norm: return MTLVertexFormatUShort4Normalized;
    }
    return MTLVertexFormatInvalid;
}
MTLBlendFactor blend_factor(BlendFactor f) {
    switch (f) {
        case BlendFactor::Zero: return MTLBlendFactorZero; case BlendFactor::One: return MTLBlendFactorOne;
        case BlendFactor::SrcColor: return MTLBlendFactorSourceColor; case BlendFactor::OneMinusSrcColor: return MTLBlendFactorOneMinusSourceColor;
        case BlendFactor::SrcAlpha: return MTLBlendFactorSourceAlpha; case BlendFactor::OneMinusSrcAlpha: return MTLBlendFactorOneMinusSourceAlpha;
        case BlendFactor::DstColor: return MTLBlendFactorDestinationColor; case BlendFactor::OneMinusDstColor: return MTLBlendFactorOneMinusDestinationColor;
        case BlendFactor::DstAlpha: return MTLBlendFactorDestinationAlpha; case BlendFactor::OneMinusDstAlpha: return MTLBlendFactorOneMinusDestinationAlpha;
    }
    return MTLBlendFactorOne;
}
MTLBlendOperation blend_op(BlendOp o) {
    switch (o) {
        case BlendOp::Add: return MTLBlendOperationAdd; case BlendOp::Subtract: return MTLBlendOperationSubtract; case BlendOp::ReverseSubtract: return MTLBlendOperationReverseSubtract;
        case BlendOp::Min: return MTLBlendOperationMin; case BlendOp::Max: return MTLBlendOperationMax;
    }
    return MTLBlendOperationAdd;
}
MTLCompareFunction compare_fn(CompareOp c) {
    switch (c) {
        case CompareOp::Never: return MTLCompareFunctionNever; case CompareOp::Less: return MTLCompareFunctionLess; case CompareOp::Equal: return MTLCompareFunctionEqual;
        case CompareOp::LessEqual: return MTLCompareFunctionLessEqual; case CompareOp::Greater: return MTLCompareFunctionGreater; case CompareOp::NotEqual: return MTLCompareFunctionNotEqual;
        case CompareOp::GreaterEqual: return MTLCompareFunctionGreaterEqual; case CompareOp::Always: return MTLCompareFunctionAlways;
    }
    return MTLCompareFunctionAlways;
}
MTLStencilOperation stencil_op(StencilOp o) {
    switch (o) {
        case StencilOp::Keep: return MTLStencilOperationKeep; case StencilOp::Zero: return MTLStencilOperationZero;
        case StencilOp::Replace: return MTLStencilOperationReplace; case StencilOp::IncClamp: return MTLStencilOperationIncrementClamp;
        case StencilOp::DecClamp: return MTLStencilOperationDecrementClamp; case StencilOp::Invert: return MTLStencilOperationInvert;
        case StencilOp::IncWrap: return MTLStencilOperationIncrementWrap; case StencilOp::DecWrap: return MTLStencilOperationDecrementWrap;
    }
    return MTLStencilOperationKeep;
}
MTLSamplerAddressMode address_mode(AddressMode m) {
    switch (m) {
        case AddressMode::Repeat: return MTLSamplerAddressModeRepeat; case AddressMode::MirrorRepeat: return MTLSamplerAddressModeMirrorRepeat;
        case AddressMode::ClampToEdge: return MTLSamplerAddressModeClampToEdge; case AddressMode::ClampToBorder: return MTLSamplerAddressModeClampToBorderColor;
        case AddressMode::MirrorOnce: return MTLSamplerAddressModeMirrorClampToEdge;
    }
    return MTLSamplerAddressModeRepeat;
}
MTLPrimitiveType primitive(PrimitiveTopology t) {
    switch (t) {
        case PrimitiveTopology::TriangleList: return MTLPrimitiveTypeTriangle; case PrimitiveTopology::TriangleStrip: return MTLPrimitiveTypeTriangleStrip;
        case PrimitiveTopology::LineList: return MTLPrimitiveTypeLine; case PrimitiveTopology::PointList: return MTLPrimitiveTypePoint;
    }
    return MTLPrimitiveTypeTriangle;
}
MTLLoadAction load_action(LoadOp o) { return o == LoadOp::Load ? MTLLoadActionLoad : o == LoadOp::Clear ? MTLLoadActionClear : MTLLoadActionDontCare; }
MTLStoreAction store_action(StoreOp o) { return o == StoreOp::Store ? MTLStoreActionStore : MTLStoreActionDontCare; }
NS_RETURNS_RETAINED NSString* ns(std::string_view s) { return [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding]; }
std::string error_text(NSError* e) { return e != nil ? std::string([[e localizedDescription] UTF8String]) : std::string(); }
// "<description> (MTLLibraryErrorDomain 3)": the Error text of a call Metal refused
std::string nserror_text(NSError* e) {
    if (e == nil) return "Metal gave no reason";
    return error_text(e) + " (" + std::string([e.domain UTF8String]) + " " + std::to_string(static_cast<long>(e.code)) + ")";
}
// metal_faults::refuse_next_graphics_pipeline: a fragment stage that reads a vertex output no vertex stage writes, which the link refuses
NS_RETURNS_RETAINED id<MTLFunction> refused_fragment(id<MTLDevice> device) {
    NSString* source = @"#include <metal_stdlib>\nusing namespace metal;\nstruct Refused { float4 position [[position]]; float4 v [[user(jage_refused)]]; };\n"
                       @"fragment float4 jage_refused(Refused in [[stage_in]]) { return in.v; }\n";
    NSError* err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    return lib != nil ? [lib newFunctionWithName:@"jage_refused"] : nil;
}
// warns that the compiler service died under a request and the compile is tried once more
void warn_retry(std::string_view what, std::string_view name, const std::string& error, CompileRetry retry) {
    std::string msg(what);
    if (!name.empty()) msg += " " + std::string(name);
    msg += ": the Metal compiler service stopped (" + error + "), trying once more";
    if (retry == CompileRetry::WithoutArchives) msg += " without the pipeline cache";
    if (retry == CompileRetry::WithoutValidation) msg += " without GPU validation of this pipeline";
    core::emit(core::Severity::Warning, "rhi", msg);
}

std::string text_of(NSString* s) { return s != nil && s.UTF8String != nullptr ? std::string(s.UTF8String) : std::string(); }

// What `ioclasscount IOSurfaceSharedEvent` prints: the kernel's live shared events of every process, 0 when the registry does not say.
std::uint32_t system_shared_events() {
#if JAGE_OS_IOS
    return 0;
#else
    @autoreleasepool {
        const io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
        if (root == IO_OBJECT_NULL) return 0;
        const CFTypeRef found = IORegistryEntryCreateCFProperty(root, CFSTR(kIOKitDiagnosticsKey), kCFAllocatorDefault, 0);
        IOObjectRelease(root);
        if (found == nullptr) return 0;
        id diagnostics = CFBridgingRelease(found);
        if (![diagnostics isKindOfClass:NSDictionary.class]) return 0;
        id classes = static_cast<NSDictionary*>(diagnostics)[@"Classes"];
        if (![classes isKindOfClass:NSDictionary.class]) return 0;
        id count = static_cast<NSDictionary*>(classes)[@"IOSurfaceSharedEvent"];
        return [count isKindOfClass:NSNumber.class] ? static_cast<NSNumber*>(count).unsignedIntValue : 0;
    }
#endif
}

// Why a device got no shared event: the kernel has one table for every process, and a full one is another process's leak.
std::string no_shared_event_text() {
    const std::uint32_t held = system_shared_events();
    const std::string limit = std::to_string(kSystemSharedEventLimit);
    std::string text = "the Metal device gave no shared event for its queue timeline";
    if (held >= kSystemSharedEventLimit) return text + ": all " + limit + " of the kernel are in use on this machine; they come back when the process that holds them ends (the one with the most ports in `top -l 1 -o ports -n 6`)";
    if (held != 0) text += " (" + std::to_string(held) + " of the kernel's " + limit + " are in use on this machine)";
    return text;
}

// A command buffer that ended in error: its pass's name, Metal's code and text, and the encoders that did not complete.
CommandBufferFailure failure_of(id<MTLCommandBuffer> cb) {
    CommandBufferFailure f;
    f.label = text_of(cb.label);
    f.wall_ns = platform::wall_ns();
    NSError* e = cb.error;
    if (e == nil) return f;
    f.code = static_cast<long>(e.code);
    f.description = text_of(e.localizedDescription);
    f.gpu_ms = failed_gpu_ms(cb.GPUStartTime, cb.GPUEndTime);
    static const char* const kStates[] = {"unknown", "completed", "affected", "pending", "faulted"};
    for (id<MTLCommandBufferEncoderInfo> info in static_cast<NSArray*>(e.userInfo[MTLCommandBufferEncoderInfoErrorKey])) {
        if (info.errorState == MTLCommandEncoderErrorStateCompleted) continue;
        const auto state = static_cast<std::size_t>(info.errorState);
        f.encoders.push_back({text_of(info.label), kStates[state < 5 ? state : 0]});
    }
    return f;
}

// A command buffer's run on the host clock in seconds, the clock resolve_timestamps converts to; 0 and 0 for one that never ran.
GpuRun gpu_run(double start, double finish) noexcept {
    return start > 0 && finish > start ? GpuRun{static_cast<std::int64_t>(start * 1e9), static_cast<std::int64_t>(finish * 1e9)} : GpuRun{};
}

// Upload batches whose command buffer failed on the GPU: their bytes and reported flag; read by completion handlers.
struct FailedBatches { std::atomic<std::uint64_t> bytes{0}; std::atomic<bool> reported{false}; };
struct QueueEvents {
    std::mutex mutex;
    id<MTLSharedEvent> events[3] = {nil, nil, nil};
    std::vector<std::uint64_t> failed[3];  // the newest values whose buffer ended in error
    void set(int queue, id<MTLSharedEvent> event) {
        std::lock_guard lock(mutex);
        events[queue] = event;
    }
    void raise(int queue, std::uint64_t value) {
        if (queue < 0 || queue >= 3 || value == 0) return;
        std::lock_guard lock(mutex);
        failed[queue].push_back(value);
        if (failed[queue].size() > 256) failed[queue].erase(failed[queue].begin());
        id<MTLSharedEvent> ev = events[queue];
        if (ev != nil && ev.signaledValue < value) ev.signaledValue = value;
    }
    bool has_failed(int queue, std::uint64_t value) {
        std::lock_guard lock(mutex);
        return std::find(failed[queue].begin(), failed[queue].end(), value) != failed[queue].end();
    }
};
struct LostState {
    mutable std::mutex mutex;
    std::string reason;
    void set(std::string_view text) {
        std::lock_guard lock(mutex);
        if (reason.empty()) reason = std::string(text);
    }
    std::string get() const {
        std::lock_guard lock(mutex);
        return reason;
    }
};
constexpr const char* kQueues[] = {"graphics", "compute", "copy"};
struct Watched {
    std::shared_ptr<GpuFailureLog> log;
    std::shared_ptr<FrameRuns> runs;
    std::shared_ptr<FailedBatches> failed;
    std::shared_ptr<QueueEvents> events;
    std::shared_ptr<LostState> lost;
    std::shared_ptr<HeldWaits> held;
    std::shared_ptr<GpuHangGuard> guard;
};
class WatchedDevices {
public:
    std::uint64_t add(Watched watched) {
        std::lock_guard lock(mutex_);
        devices_.emplace(++last_id_, std::move(watched));
        return last_id_;
    }
    void remove(std::uint64_t id) {
        std::lock_guard lock(mutex_);
        devices_.erase(id);
    }
    void set_queue_event(std::uint64_t device, int queue, id<MTLSharedEvent> event) {
        std::shared_ptr<QueueEvents> target;
        {
            std::lock_guard lock(mutex_);
            if (const auto it = devices_.find(device); it != devices_.end()) target = it->second.events;
        }
        if (target != nullptr) target->set(queue, event);
    }
    Watched find(std::uint64_t id) const {
        std::lock_guard lock(mutex_);
        const auto it = devices_.find(id);
        return it != devices_.end() ? it->second : Watched{};
    }

private:
    mutable std::mutex mutex_;
    std::uint64_t last_id_ = 0;
    std::unordered_map<std::uint64_t, Watched> devices_;
};

WatchedDevices& watched_devices() {
    static auto* devices = new WatchedDevices();
    return *devices;
}

// Tells the device's held waits when the buffer that signals `value` is about to be committed, is scheduled and has ended.
void release_waits_with(id<MTLCommandBuffer> cb, std::uint64_t watch_id, int queue, std::uint64_t value) {
    if (const std::shared_ptr<HeldWaits> held = watched_devices().find(watch_id).held; held != nullptr) held->sent(queue, value);
    [cb addScheduledHandler:^(id<MTLCommandBuffer>) {
        if (const std::shared_ptr<HeldWaits> held = watched_devices().find(watch_id).held; held != nullptr) held->scheduled(queue, value);
    }];
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) {
        if (const std::shared_ptr<HeldWaits> held = watched_devices().find(watch_id).held; held != nullptr) held->ended(queue, value);
    }];
}

struct MetalTexture;

struct MetalExternalTracker {
    std::mutex mutex;
    CVMetalTextureCacheRef cache = nullptr;
    Pool<MetalTexture>* textures = nullptr;
    bool alive = false;
    std::uint32_t held = 0;
    std::uint64_t imported = 0;
    std::uint64_t released = 0;
};

struct MetalExternalImage {
    CVPixelBufferRef pb = nullptr;
    CVMetalTextureRef y_ref = nullptr;
    CVMetalTextureRef cbcr_ref = nullptr;
    id<MTLTexture> y_tex = nil;
    id<MTLTexture> cbcr_tex = nil;
    std::uint32_t width = 0, height = 0;
    OSType pixel_format = 0;
    TextureHandle handle{};
    std::shared_ptr<MetalExternalTracker> tracker;
    ~MetalExternalImage();
};

struct ExternalPassLayout {
    std::uint32_t color_count = 0;
    std::array<Format, kMaxColorTargets> colors{};
    Format depth = Format::Unknown;
    Format stencil = Format::Unknown;
    std::uint32_t samples = 1;
    bool operator==(const ExternalPassLayout&) const noexcept = default;
};

struct ExternalStageSlots {
    int luma = -1, chroma = -1, sampler = -1, push = -1;
};

struct MetalExternalConverter {
    struct CachedPipeline {
        ExternalPassLayout layout;
        id<MTLRenderPipelineState> state = nil;
    };
    bool initialized = false;
    std::unique_ptr<ShaderObject> vs, fs_linear, fs_encoded;
    ExternalStageSlots linear_slots, encoded_slots;
    id<MTLSamplerState> linear_sampler = nil;
    id<MTLDepthStencilState> no_depth = nil;
    std::vector<CachedPipeline> pipelines;
};

BindingKind to_rhi_binding_kind(shaders::BindingKind k) noexcept {
    switch (k) {
        case shaders::BindingKind::ConstantBuffer: return BindingKind::ConstantBuffer;
        case shaders::BindingKind::Texture: return BindingKind::Texture;
        case shaders::BindingKind::Sampler: return BindingKind::Sampler;
        case shaders::BindingKind::StorageBuffer: return BindingKind::StorageBuffer;
        case shaders::BindingKind::StorageTexture: return BindingKind::StorageTexture;
        case shaders::BindingKind::PushConstant: return BindingKind::PushConstants;
        case shaders::BindingKind::Unknown: break;
    }
    return BindingKind::ConstantBuffer;
}

ExternalStageSlots external_slots_from(std::span<const ShaderBinding> bindings) noexcept {
    ExternalStageSlots s;
    for (const ShaderBinding& b : bindings) {
        if (b.name == "gLuma" && b.kind == BindingKind::Texture) s.luma = static_cast<int>(b.slot);
        else if (b.name == "gChroma" && b.kind == BindingKind::Texture) s.chroma = static_cast<int>(b.slot);
        else if (b.name == "gLinear" && b.kind == BindingKind::Sampler) s.sampler = static_cast<int>(b.slot);
        else if (b.name == "gPush" && (b.kind == BindingKind::PushConstants || b.kind == BindingKind::ConstantBuffer)) s.push = static_cast<int>(b.slot);
    }
    return s;
}

// The drawn images of one buffer, handed to its completion handler under the mutex.
struct HeldExternalImages {
    std::mutex mutex;
    std::vector<std::shared_ptr<MetalExternalImage>> images;
};

// Counts the buffer while it runs, records its GPU run for its frame, reports errors, releases held external images, and raises its event value if a signalling buffer failed.
void watch_command_buffer(id<MTLCommandBuffer> cb, GpuFailureLog& log, std::uint64_t watch_id, std::uint64_t frame, bool awaited, bool timed,
                          int signal_queue = -1, std::uint64_t signal_value = 0, metal_faults::ListFailure injected = metal_faults::ListFailure::None,
                          std::vector<std::shared_ptr<MetalExternalImage>> held_images = {}) {
    if (awaited) log.begin_buffer();
    const std::uint64_t seq = log.next_seq();
    HeldExternalImages* held = held_images.empty() ? nullptr : new HeldExternalImages;
    if (held != nullptr) {
        const std::lock_guard<std::mutex> lock(held->mutex);
        held->images = std::move(held_images);
    }
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        const Watched live = watched_devices().find(watch_id);
        if (live.log == nullptr) count_orphaned_completion();
        if (live.runs != nullptr && timed) live.runs->end(frame, gpu_run(done.GPUStartTime, done.GPUEndTime));
        if (done.status == MTLCommandBufferStatusError || injected != metal_faults::ListFailure::None) {
            CommandBufferFailure failure = done.status == MTLCommandBufferStatusError ? failure_of(done) : CommandBufferFailure{};
            if (done.status != MTLCommandBufferStatusError) {
                failure.label = text_of(done.label);
                failure.wall_ns = platform::wall_ns();
                failure.code = injected == metal_faults::ListFailure::SubmissionsIgnored ? 4 : 2;
                switch (injected) {
                    case metal_faults::ListFailure::SubmissionsIgnored: failure.description = "Discarded (00000004:kIOGPUCommandBufferCallbackErrorSubmissionsIgnored)"; break;
                    case metal_faults::ListFailure::Hang:
                        failure.description = "Caused GPU Hang Error (00000003:kIOGPUCommandBufferCallbackErrorHang)";
                        failure.encoders.push_back({failure.label, "faulted"});
                        break;
                    default: failure.description = "Caused GPU Hang Error (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)"; break;
                }
            }
            const std::string text = live.log != nullptr ? live.log->record(failure) : record_orphaned_failure(failure);
            if (!text.empty()) core::emit(core::Severity::Error, "rhi", text);
            if (live.guard != nullptr)
                if (const std::string pause = live.guard->failed(failure, seq, platform::monotonic_ns()); !pause.empty()) core::emit(core::Severity::Warning, "rhi", pause);
            if (live.lost != nullptr && failure.description.find("kIOGPUCommandBufferCallbackErrorSubmissionsIgnored") != std::string::npos)
                live.lost->set("the Metal queue stopped accepting submissions (" + failure.description + ")");
            if (signal_value != 0 && live.events != nullptr) live.events->raise(signal_queue, signal_value);
        } else if (live.log != nullptr) {
            live.log->record_completion(seq);
            if (live.guard != nullptr && live.guard->counting()) live.guard->completed(text_of(done.label), seq);
        }
        if (held != nullptr) {
            {
                const std::lock_guard<std::mutex> lock(held->mutex);
                held->images.clear();
            }
            delete held;
        }
        if (awaited && live.log != nullptr) live.log->end_buffer();
    }];
}

struct MetalBuffer : NamedDesc<BufferDesc> { id<MTLBuffer> buffer = nil; std::uint32_t bindless = kInvalidBindless; std::uint64_t allocated_bytes = 0; };
// A view per kind and range that set_parameter_texture made, kept with the texture.
struct MetalView { BindingKind kind; TextureRange range; id<MTLTexture> view = nil; };
// mip_views: a storage texture's one-mip views of all layers, made at creation and read without a lock (sampled, then storage)
struct MetalTexture : NamedDesc<TextureDesc> {
    id<MTLTexture> texture = nil;
    std::uint32_t bindless = kInvalidBindless;
    bool external = false;
    std::uint64_t allocated_bytes = 0;
    std::vector<MetalView> views;
    std::vector<id<MTLTexture>> mip_views;
    std::weak_ptr<MetalExternalImage> external_image;
};

MetalExternalImage::~MetalExternalImage() {
    y_tex = nil;
    cbcr_tex = nil;
    if (y_ref != nullptr) { CFRelease(y_ref); y_ref = nullptr; }
    if (cbcr_ref != nullptr) { CFRelease(cbcr_ref); cbcr_ref = nullptr; }
    if (tracker == nullptr) return;
    std::lock_guard lock(tracker->mutex);
    if (tracker->held > 0) --tracker->held;
    ++tracker->released;
    if (tracker->alive && tracker->textures != nullptr && handle.valid()) {
        if (tracker->textures->retire(handle) != nullptr) tracker->textures->recycle(handle);
    }
    if (tracker->held == 0 && tracker->cache != nullptr) CVMetalTextureCacheFlush(tracker->cache, 0);
}
struct MetalSampler { id<MTLSamplerState> sampler = nil; std::uint32_t bindless = kInvalidBindless; };
struct MetalPipeline {
    id<MTLRenderPipelineState> render = nil;
    id<MTLComputePipelineState> compute = nil;
    id<MTLDepthStencilState> depth = nil;
    MTLPrimitiveType prim = MTLPrimitiveTypeTriangle;
    MTLCullMode cull = MTLCullModeNone;
    MTLWinding winding = MTLWindingCounterClockwise;
    MTLTriangleFillMode fill = MTLTriangleFillModeFill;
    float bias = 0, slope = 0;
    bool is_compute = false;
    bool listed = false;  // no driver object yet: make_listed makes it
    MTLSize threadgroup = MTLSizeMake(1, 1, 1);
    StageSlots vs, fs, cs;
    std::uint64_t key = 0;
    std::string name;
    std::vector<DeclaredParameterBuffer> declared_buffers;
    std::vector<DeclaredParameterTexture> declared_textures;
};
// Measured on Apple M5 Pro: Metal caps live MTLCounterSampleBuffer objects at 32 per device and each buffer at 4096 samples (32 KiB).
constexpr std::uint32_t kTimestampSlabSamples = 4096;
constexpr std::uint32_t kNoTimestampSlab = ~std::uint32_t{0};

struct MetalTimestampFreeRange {
    std::uint32_t offset = 0;
    std::uint32_t count = 0;
    MTLTimestamp min_gpu_ts = 0;
};

struct MetalTimestampSlab {
    id<MTLCounterSampleBuffer> buffer = nil;
    std::uint32_t capacity = 0;
    std::vector<MetalTimestampFreeRange> free;
};

struct MetalQueryPool {
    id<MTLCounterSampleBuffer> buffer = nil;
    std::uint32_t slab = kNoTimestampSlab;
    std::uint32_t offset = 0;
    std::uint32_t count = 0;
    std::uint32_t slab_count = 0;  // 2 * count when paired vertex-stage slots sit beside the primary range
    bool has_vertex_slots = false;
    MTLTimestamp min_gpu_ts = 0;
    std::unique_ptr<std::atomic<std::uint64_t>[]> written;
    std::unique_ptr<std::atomic<std::uint64_t>[]> vertex_written;
    std::unique_ptr<std::atomic<std::uint32_t>[]> render_pair;  // begin index -> paired end index for TBDR wait-free timing
    std::uint32_t written_words = 0;

    void mark_written(std::uint32_t index) const noexcept {
        if (index >= count || !written) return;
        written[index >> 6].fetch_or(std::uint64_t{1} << (index & 63u), std::memory_order_release);
    }
    [[nodiscard]] bool was_written(std::uint32_t index) const noexcept {
        if (index >= count || !written) return false;
        return (written[index >> 6].load(std::memory_order_acquire) & (std::uint64_t{1} << (index & 63u))) != 0;
    }
    void mark_vertex_written(std::uint32_t index) const noexcept {
        if (index >= count || !vertex_written) return;
        vertex_written[index >> 6].fetch_or(std::uint64_t{1} << (index & 63u), std::memory_order_release);
    }
    [[nodiscard]] bool was_vertex_written(std::uint32_t index) const noexcept {
        if (index >= count || !vertex_written) return false;
        return (vertex_written[index >> 6].load(std::memory_order_acquire) & (std::uint64_t{1} << (index & 63u))) != 0;
    }
    void set_render_pair(std::uint32_t begin, std::uint32_t end) const noexcept {
        if (begin < count && render_pair) render_pair[begin].store(end, std::memory_order_release);
    }
};
// A frame sink's presents the GPU has not finished; detached once its swapchain gave up on them, so a late one never reaches the sink.
struct MetalSinkFlight {
    std::mutex mutex;
    std::uint32_t in_flight = 0;
    std::uint64_t finished = 0;
    bool detached = false;
};
struct MetalSwapchain {
    CAMetalLayer* layer = nil;
    id<CAMetalDrawable> drawable = nil;
    TextureHandle image;
    SwapchainDesc desc;
    std::int64_t traced = -1;
    // a frame sink's: its pixel buffer in hand wrapped as a texture, the next present's time, the presents the GPU has not finished
    platform::FrameSink* sink = nullptr;
    CVMetalTextureCacheRef sink_cache = nullptr;
    void* sink_image = nullptr;
    CVMetalTextureRef sink_texture = nullptr;
    std::int64_t sink_time = -1;
    std::shared_ptr<MetalSinkFlight> sink_flight;
};

class MetalShader final : public ShaderObject {
public:
    MetalShader(ShaderStage s, std::uint64_t h, std::uint64_t content, id<MTLLibrary> lib, id<MTLFunction> fn, std::span<const ShaderBinding> bindings, MTLSize tg)
        : stage_(s), hash_(h), content_(content), library_(lib), function_(fn), slots_(slots_from(bindings)), threadgroup_(tg), bindings_(bindings.begin(), bindings.end()) {
        for (const ShaderBinding& b : bindings) names_.emplace_back(b.name);
        for (std::size_t i = 0; i < bindings_.size(); ++i) bindings_[i].name = names_[i];
    }
    ShaderStage stage() const noexcept override { return stage_; }
    std::uint64_t code_hash() const noexcept override { return hash_; }
    std::uint64_t content_hash() const noexcept override { return content_; }
    // nil when Metal refuses the text of a shader made with on_first_use: `refused` says why
    NS_RETURNS_RETAINED id<MTLFunction> function(std::string* refused = nullptr) const {
        if (compile_ != nullptr) std::call_once(compiled_, [this] { function_ = compile_(library_, refused_); });
        if (function_ == nil && refused != nullptr) *refused = refused_;
        return function_;
    }
    using Compile = std::function<id<MTLFunction>(id<MTLLibrary> __strong& library, std::string& refused)>;
    void compile_on_first_use(Compile compile) { compile_ = std::move(compile); }
    void keep_source(NSString* source, MTLCompileOptions* options) { source_ = source; options_ = options; }
    // The function from a library Metal does not know: it refuses the one the compiler service died on for the rest of the process.
    NS_RETURNS_RETAINED id<MTLFunction> function_again() const {
        if (source_ == nil) return function_;
        NSError* err = nil;
        id<MTLLibrary> lib = [library_.device newLibraryWithSource:[source_ stringByAppendingString:@"\n// again\n"] options:options_ error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:function_.name];
        if (fn == nil) return function_;
        fn.label = function_.label;
        return fn;
    }
    const StageSlots& slots() const { return slots_; }
    MTLSize threadgroup() const { return threadgroup_; }
    std::span<const ShaderBinding> bindings() const noexcept { return bindings_; }
private:
    ShaderStage stage_;
    std::uint64_t hash_, content_;
    mutable id<MTLLibrary> library_;  // keeps the function's library alive
    Compile compile_;
    mutable std::once_flag compiled_;
    mutable std::string refused_;
    NSString* source_ = nil;  // under GPU validation alone, for function_again
    MTLCompileOptions* options_ = nil;
    mutable id<MTLFunction> function_;
    StageSlots slots_;
    MTLSize threadgroup_;
    std::vector<ShaderBinding> bindings_;
    std::deque<std::string> names_;  // stable storage for the binding names
};

class MetalDevice;

class MetalCommandList final : public CommandList {
public:
    MetalCommandList(MetalDevice& d, QueueType q, std::string name) : device_(d), queue_(q), name_(std::move(name)) {}
    ~MetalCommandList() override { external_images_.clear(); }
    QueueType queue() const noexcept override { return queue_; }
    std::string_view name() const noexcept override { return name_; }
    void set_name(std::string_view name) override;
    void begin() override;
    void end() override;
    void push_marker(std::string_view name) override;
    void pop_marker() override;
    // Barriers become useResource calls on the pass's encoder: Metal does not track hazards of bindless resources.
    void barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) override;
    void use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle> buffers) override;
    void apply_uses_render();
    void apply_uses_compute();
    std::vector<std::pair<id<MTLResource>, MTLResourceUsage>> pending_uses_;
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
    bool convert_external_image(TextureHandle image, TextureHandle target) override { (void)image; (void)target; return false; }
    bool draw_external_image(TextureHandle image, std::span<const float, 8> uv) override;
    bool acquire_external_image(TextureHandle image) override;
    void release_external_image(TextureHandle image) override;

    // the recorded buffer, which the list lets go of on submit: a live buffer holds one of its queue's slots
    NS_RETURNS_RETAINED id<MTLCommandBuffer> take_command_buffer() { id<MTLCommandBuffer> cb = cb_; cb_ = nil; return cb; }
    std::vector<std::shared_ptr<MetalExternalImage>> take_external_images() {
        std::vector<std::shared_ptr<MetalExternalImage>> out;
        out.swap(external_images_);
        return out;
    }
    void clear_external_images() { external_images_.clear(); }
    std::uint32_t draws = 0, dispatches = 0;
    std::uint32_t render_encoders = 0, compute_encoders = 0, blit_encoders = 0;

private:
    NS_RETURNS_RETAINED id<MTLBlitCommandEncoder> blit();
    void close_blit();
    void bind_tables();
    bool check_declared_buffers(std::string_view call) const;
    MetalDevice& device_;
    std::uint32_t window_textures_ = 0, window_buffers_ = 0;
    QueueType queue_;
    std::string name_;
    id<MTLCommandBuffer> cb_ = nil;
    id<MTLRenderCommandEncoder> render_ = nil;
    id<MTLComputeCommandEncoder> compute_ = nil;
    id<MTLBlitCommandEncoder> blit_ = nil;
    const MetalPipeline* pipeline_ = nullptr;
    ParameterBufferTracker param_buffers_;
    ExternalPassLayout pass_layout_{};
    std::vector<std::shared_ptr<MetalExternalImage>> external_images_;
    id<MTLBuffer> index_buffer_ = nil;
    MTLIndexType index_type_ = MTLIndexTypeUInt32;
    std::uint64_t index_offset_ = 0;
    bool recording_ = false;
    int markers_ = 0;
};

class MetalDevice final : public DeviceBase {
public:
    explicit MetalDevice(const DeviceDesc& desc) : DeviceBase(desc) {}
    // store, then the archives before the pipelines and the device: an archive released with unserialised pipelines crashed in its dealloc on the M1
    ~MetalDevice() override {
        release_external_images();
        {
            std::lock_guard lock(lists_mutex_);
            for (const std::unique_ptr<MetalCommandList>& l : lists_) l->clear_external_images();
        }
        bool external_in_flight = false;
        {
            std::lock_guard lock(external_tracker_->mutex);
            external_in_flight = external_tracker_->held > 0;
        }
        if (external_in_flight && device_ != nil && events_[0] != nil) wait_idle();
        {
            std::lock_guard lock(external_tracker_->mutex);
            external_tracker_->alive = false;
            external_tracker_->textures = nullptr;
            if (external_tracker_->cache != nullptr) {
                CVMetalTextureCacheFlush(external_tracker_->cache, 0);
                CFRelease(external_tracker_->cache);
                external_tracker_->cache = nullptr;
            }
        }
        memory_source_.reset();
        drop_ahead();
        { std::lock_guard lock(timestamp_slab_mutex_); timestamp_slabs_.clear(); }
        flush_pipeline_cache(false);
        std::lock_guard lock(cache_mutex_);
        listed_.clear();
        own_.reset();
        unstored_.clear();
        if (!archive_folders_.empty()) {
            const metal_cache::GpuArchiverWindow window(bundle_cache_dir_);
            if (window.locked()) metal_cache::remove_gpuarchiver_folders(window.dir(), archive_folders_);
        }
        for (int q = 0; q < 3; ++q) held_waits_->ended(q, ~std::uint64_t{0});
        watched_devices().remove(watch_id_);
        if (std::string failed = failure_log_->summary(); !failed.empty()) {
            if (const std::string stood = pauses_text(guard_->pauses(platform::monotonic_ns())); !stood.empty()) failed += "; " + stood;
            core::emit(core::Severity::Error, "rhi", failed);
        }
    }
    bool init();
    const Capabilities& capabilities() const noexcept override { return caps_; }
    Capabilities* class_capabilities() noexcept override { return &caps_; }
    // BC, ASTC and ETC2/EAC sample only, BC where the GPU decodes it, ASTC and ETC2/EAC on Apple GPUs; sRGB, RG11B10Float and RGB10A2Unorm are never storage; read-write storage takes the read-write tier's formats.
    bool supports_format_backend(Format format, std::uint32_t usage) const noexcept override {
        if (pixel_format(format) == MTLPixelFormatInvalid) return false;
        if ((usage & TextureUsage::SampledLinear) != 0 && !linear_filter_format(format)) return false;
        if (format_is_compressed(format)) return format_is_astc(format) ? astc_ : format_is_etc2(format) ? etc2_ : device_.supportsBCTextureCompression;
        if ((usage & TextureUsage::Storage) != 0 && (format == Format::RG11B10Float || format == Format::RGB10A2Unorm)) return false;
        if ((usage & TextureUsage::StorageRead) != 0) return read_write_format(format);
        return true;
    }
    // Linear filtering per Metal's device capabilities: families (Apple/Mac), 32-bit float filtering, BC, ASTC and ETC2/EAC support.
    bool linear_filter_format(Format format) const noexcept {
        if (format_is_integer(format)) return false;
        if (format_is_compressed(format)) return format_is_astc(format) ? astc_ : format_is_etc2(format) ? etc2_ : device_.supportsBCTextureCompression;
        switch (format) {
            case Format::R16Unorm: case Format::RG16Unorm: case Format::RGBA16Unorm:
                return [device_ supportsFamily:MTLGPUFamilyApple1] || [device_ supportsFamily:MTLGPUFamilyMac2];
            case Format::R32Float: case Format::RG32Float: case Format::RGBA32Float:
                return device_.supports32BitFloatFiltering;
            case Format::D16Unorm:
                return [device_ supportsFamily:MTLGPUFamilyApple3] || [device_ supportsFamily:MTLGPUFamilyMac2];
            case Format::D32Float: case Format::D32FloatS8:
                return [device_ supportsFamily:MTLGPUFamilyMac2] || device_.supports32BitFloatFiltering;
            case Format::Unknown: case Format::Count:
                return false;
            default:
                return true;
        }
    }
    // MTLReadWriteTextureTier: tier 1 the 32-bit single-channel formats, tier 2 adds the four-channel and 8- and 16-bit single-channel ones Apple lists.
    bool read_write_format(Format format) const noexcept {
        const MTLReadWriteTextureTier tier = device_.readWriteTextureSupport;
        if (format == Format::R32Float || format == Format::R32Uint) return tier != MTLReadWriteTextureTierNone;
        if (tier != MTLReadWriteTextureTier2) return false;
        switch (format) {
            case Format::RGBA32Float: case Format::RGBA32Uint: case Format::RGBA16Float: case Format::RGBA8Unorm: case Format::RGBA8Uint:
            case Format::R16Float: case Format::R16Uint: case Format::R8Unorm: return true;
            default: return false;
        }
    }
    // A view of `t` for a parameter slot, made once per kind and range; nil when Metal refuses it.
    NS_RETURNS_RETAINED id<MTLTexture> parameter_view(MetalTexture& t, BindingKind kind, const TextureRange& r);
    NS_RETURNS_RETAINED static id<MTLTexture> make_view(const MetalTexture& t, BindingKind kind, const TextureRange& r);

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
        id<MTLRenderPipelineState> state = nil;
        unmake_listed_in(pipelines_, h, [&](MetalPipeline& p) { state = p.render; p.render = nil; return state != nil; });
    }
    PipelineHandle make_graphics_pipeline(const GraphicsPipelineDesc& desc);
    PipelineHandle make_compute_pipeline(const ComputePipelineDesc& desc);
    bool fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) override {
        const MetalBuffer* b = buffers_.get(h);
        if (!check_fill(b != nullptr ? &b->desc : nullptr, offset, bytes.size())) return false;
        std::memcpy(static_cast<std::uint8_t*>([b->buffer contents]) + offset, bytes.data(), bytes.size());  // unified memory: shared for every kind
        uploads_.fills.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    bool clear_at_creation(TextureHandle texture, ResourceState after) override;
    QueryPoolHandle create_query_pool(std::uint32_t timestamps) override;
    void destroy(BufferHandle h) override {
        if (const MetalBuffer* b = buffers_.retire(h)) { if (b->buffer != nil) account_buffer_deferred(b->allocated_bytes); defer(Deferred{Deferred::Buffer, h}); }
        else (void)check(false, "destroy: buffer handle is not alive");
    }
    void destroy(TextureHandle h) override {
        if (const MetalTexture* t = textures_.retire(h)) { if (!t->external && t->texture != nil) account_texture_deferred(t->allocated_bytes); defer(Deferred{Deferred::Texture, h}); }
        else (void)check(false, "destroy: texture handle is not alive");
    }
    void destroy(SamplerHandle h) override { if (samplers_.retire(h) != nullptr) defer(Deferred{Deferred::Sampler, h}); else (void)check(false, "destroy: sampler handle is not alive"); }
    void destroy(PipelineHandle h) override { if (pipelines_.retire(h) != nullptr) defer(Deferred{Deferred::Pipeline, h}); else (void)check(false, "destroy: pipeline handle is not alive"); }
    void destroy(QueryPoolHandle h) override { if (pools_.retire(h) != nullptr) defer(Deferred{Deferred::QueryPool, h}); else (void)check(false, "destroy: query pool handle is not alive"); }
    bool alive(BufferHandle h) const noexcept override { return buffers_.alive(h); }
    bool alive(TextureHandle h) const noexcept override { return textures_.alive(h); }
    bool alive(SamplerHandle h) const noexcept override { return samplers_.alive(h); }
    bool alive(PipelineHandle h) const noexcept override { return pipelines_.alive(h); }
    std::uint32_t bindless_index(BufferHandle h) const noexcept override { const MetalBuffer* b = buffers_.get(h); return b != nullptr ? b->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(TextureHandle h) const noexcept override { const MetalTexture* t = textures_.get(h); return t != nullptr ? t->bindless : kInvalidBindless; }
    std::uint32_t bindless_index(SamplerHandle h) const noexcept override { const MetalSampler* s = samplers_.get(h); return s != nullptr ? s->bindless : kInvalidBindless; }
    std::uint32_t bindless_alias(std::uint32_t index, std::uint32_t window) override { return textures_idx_.alias(index, window); }
    std::uint32_t bindless_free(std::uint32_t window) const noexcept override { return textures_idx_.free_in(window); }
    bool rebind_bindless(std::uint32_t index, TextureHandle to) override { return textures_idx_.rebind(index, bindless_index(to)); }
    std::uint32_t bindless_share(TextureHandle h, BindlessResidency residency) override { return textures_idx_.share(bindless_index(h), residency); }
    void bindless_unshare(std::uint32_t index) override { textures_idx_.release(index); }
    TextureDesc texture_desc(TextureHandle h) const noexcept override { const MetalTexture* t = textures_.get(h); return t != nullptr ? t->desc : TextureDesc{}; }
    std::uint64_t buffer_size(BufferHandle h) const noexcept override { const MetalBuffer* b = buffers_.get(h); return b != nullptr ? b->desc.size : 0; }
    void* map(BufferHandle h) override {
        MetalBuffer* b = buffers_.get(h);
        if (!check(b != nullptr, "map: buffer handle is not alive")) return nullptr;
        if (!check(b->desc.memory != MemoryKind::Device, "map: device-local buffers are not mappable")) return nullptr;
        return [b->buffer contents];
    }
    void unmap(BufferHandle) override {}
    CommandList* create_command_list(QueueType queue, std::string_view name) override {
        auto l = std::make_unique<MetalCommandList>(*this, queue, std::string(name));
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
    std::uint64_t submit(QueueType queue, std::span<CommandList* const> lists) override { std::uint64_t value = 0; (void)try_submit(queue, lists, value); return value; }
    bool try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& value) override;
    SubmitState submit_state(QueueType queue, std::uint64_t value) const noexcept override {
        const bool reached = completed_value(queue) >= value;  // read first: a failure is noted before its value is raised
        if (queue_events_->has_failed(static_cast<int>(queue), value)) return SubmitState::Failed;
        return reached ? SubmitState::Done : lost_reason().empty() ? SubmitState::Pending : SubmitState::Failed;
    }
    std::uint64_t completed_value(QueueType queue) const noexcept override { return events_[static_cast<int>(queue)].signaledValue; }
    std::uint64_t submitted_value(QueueType queue) const noexcept override {
        if (static_cast<int>(queue) >= 3) return 0;
        std::lock_guard lock(submit_mutex_);
        return submitted_[static_cast<int>(queue)];
    }
    bool hold_next_submit() noexcept override { metal_faults::hold_next_graphics_submit(); return true; }
    void release_held_submit() noexcept override { metal_faults::release_held_queue(); }
    std::uint64_t gpu_errors() const noexcept override { return failure_log_->failures(); }
    std::uint64_t gpu_recovery_errors() const noexcept override { return failure_log_->recovery_failures(); }
    std::uint64_t refused_submits() const noexcept override { return refused_submits_.load(std::memory_order_acquire); }
    std::string lost_reason() const override { return lost_->get(); }
    GpuPauses gpu_pauses() const override { return guard_->pauses(platform::monotonic_ns()); }
    bool takes_work() override { return gpu_answers(); }
    void each_memory_resource(MemoryVisitFn visit, void* ctx) const override {
        textures_.each_held([&](const MetalTexture& t, bool alive) {
            if (!t.external && t.texture != nil) visit(ctx, MemoryResourceEntry{t.name, t.allocated_bytes, 0, MemoryUse::Kind::Texture, !alive});
        });
        buffers_.each_held([&](const MetalBuffer& b, bool alive) {
            if (b.buffer != nil) visit(ctx, MemoryResourceEntry{b.name, b.allocated_bytes, 0, MemoryUse::Kind::Buffer, !alive});
        });
    }
    std::uint64_t allocated_bytes() const noexcept override { return device_ != nil ? static_cast<std::uint64_t>(device_.currentAllocatedSize) : 0; }
    std::optional<std::uint64_t> free_upload_memory() const noexcept override {
        const std::uint64_t most = device_ != nil ? static_cast<std::uint64_t>(device_.recommendedMaxWorkingSetSize) : 0;
        if (most == 0) return {};
        return most - std::min(most, allocated_bytes());
    }
    TimelineObjects timeline_objects() const override {
        TimelineObjects o;
        for (int q = 0; q < 3; ++q) o.shared_events += events_[q] != nil ? 1u : 0u;
        o.drawables = live_drawables_->load(std::memory_order_acquire);
        o.system_shared_events = system_shared_events();
        return o;
    }
    // `timed` false: the buffer's run stays out of the frame's GPU span (an event wait, whose run is the time it was held)
    void watch(id<MTLCommandBuffer> cb, bool awaited = true, bool timed = true, int signal_queue = -1, std::uint64_t signal_value = 0,
               metal_faults::ListFailure injected = metal_faults::ListFailure::None,
               std::vector<std::shared_ptr<MetalExternalImage>> held_images = {}) {
        const std::uint64_t frame = frame_index();
        const bool span_timed = timed && frame_gpu_span_active();
        if (span_timed) frame_runs_->begin(frame);
        watch_command_buffer(cb, *failure_log_, watch_id_, frame, awaited, span_timed, signal_queue, signal_value, injected, std::move(held_images));
    }
    bool frame_gpu_span(std::uint64_t frame, std::uint64_t& ns) const override { return frame_runs_->time(frame, ns); }
    bool earlier_gpu_runs(std::uint64_t frame, std::vector<GpuRun>& merged) const override { return frame_runs_->earlier(frame, merged); }
    UploadStats upload_stats() const noexcept override {
        UploadStats u = DeviceBase::upload_stats();
        u.dropped_bytes += failed_batches_->bytes.load(std::memory_order_relaxed);  // a failed batch's copies are lost as a dropped one's
        return u;
    }
    std::shared_ptr<FrameRuns> frame_runs_ = std::make_shared<FrameRuns>();
    // A queue that stopped after a counted failure never reaches the value: the wait says so once, marks lost on non-recovery failures and returns.
    void wait(QueueType queue, std::uint64_t value) override {
        JAGE_PROFILE_ZONE("wait", "rhi");
        id<MTLSharedEvent> e = events_[static_cast<int>(queue)];
        if (e.signaledValue >= value) return;
        if (!lost_->get().empty() && failure_log_->in_flight() == 0) return;
        count_gpu_wait();
        const std::uint64_t failed = failure_log_->failures();
        const std::uint64_t non_recovery = failure_log_->non_recovery_failures();
        while (e.signaledValue < value) {
            const std::uint64_t before = e.signaledValue;
            bool reached = false;
            @autoreleasepool { reached = [e waitUntilSignaledValue:value timeoutMS:1000]; }
            if (reached) break;
            const std::uint64_t now_failed = failure_log_->failures();
            const std::uint64_t now_non_recovery = failure_log_->non_recovery_failures();
            if (e.signaledValue == before && (now_failed != failed || (now_failed != 0 && failure_log_->in_flight() == 0))) {
                const bool has_non_recovery = now_failed != failed ? now_non_recovery != non_recovery : failure_log_->has_non_recovery_since_clean();
                const std::string msg = "wait on queue " + std::to_string(static_cast<int>(queue)) + " for value " + std::to_string(value) + " abandoned: the queue stopped at " + std::to_string(before) + " after " + std::to_string(now_failed != failed ? now_failed - failed : now_failed) + " command buffers failed";
                core::emit(core::Severity::Error, "rhi", msg);
                if (has_non_recovery) lost_->set("the Metal device stopped advancing: " + msg);
                return;
            }
        }
    }
    void queue_wait(QueueType waiting, QueueType signaling, std::uint64_t value) override {
        std::lock_guard lock(submit_mutex_);
        pending_wait_[static_cast<int>(waiting)][static_cast<int>(signaling)] = std::max(pending_wait_[static_cast<int>(waiting)][static_cast<int>(signaling)], value);
    }
    // Returns when every queue reached its last submit and the completion handlers of the watched buffers ran, so gpu_errors() counts every failure up to here.
    void wait_idle() override {
        flush_uploads();
        std::uint64_t values[3] = {};
        submitted_values(values);
        for (int q = 0; q < 3; ++q) wait(static_cast<QueueType>(q), values[q]);
        const std::uint64_t failed = failure_log_->failures();
        const std::uint64_t non_recovery = failure_log_->non_recovery_failures();
        std::uint64_t running = failure_log_->in_flight();
        constexpr std::int64_t kPollUs = 50;
        platform::StallClock idle(platform::awake_ns(), kPollUs * 1000);
        while (running != 0) {
            const std::uint64_t now = failure_log_->in_flight();
            const auto still_ns = idle.sample(platform::awake_ns(), now < running);
            running = now;
            const std::uint64_t now_failed = failure_log_->failures();
            const std::uint64_t now_non_recovery = failure_log_->non_recovery_failures();
            if (running != 0 && now_failed != failed && still_ns > 1'000'000'000) {
                const std::string msg = "wait_idle abandoned: " + std::to_string(running) + " command buffers did not end after " + std::to_string(now_failed - failed) + " failed";
                core::emit(core::Severity::Error, "rhi", msg);
                if (now_non_recovery != non_recovery) lost_->set("the Metal device stopped advancing: " + msg);
                return;
            }
            if (running != 0) std::this_thread::sleep_for(std::chrono::microseconds(kPollUs));
        }
        while (guard_->closed() && lost_->get().empty() && !gpu_answers()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        reclaim_uploads();
    }
    // False while the GPU stands after a hang: the caller's work stays away from it. Asks it with an empty buffer when that is due.
    bool gpu_answers() {
        if (!guard_->closed()) return true;
        switch (guard_->next(platform::monotonic_ns())) {
            case GpuHangGuard::Step::Go: return true;
            case GpuHangGuard::Step::Refuse: return false;
            case GpuHangGuard::Step::Lost: lost_->set(guard_->lost()); return false;
            case GpuHangGuard::Step::Ask: break;
        }
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queues_[0] commandBuffer];
            cb.label = @"jage probe";
            const std::uint64_t watch_id = watch_id_;
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                const Watched live = watched_devices().find(watch_id);
                if (live.guard == nullptr) return;
                const std::string text = live.guard->answered(done.status != MTLCommandBufferStatusError, live.log->next_seq(), platform::monotonic_ns(), platform::wall_ns());
                if (!text.empty()) core::emit(core::Severity::Warning, "rhi", text);
            }];
            [cb commit];
        }
        return false;
    }
    bool resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) override;
    SwapchainHandle create_swapchain(const SwapchainDesc& desc) override;
    SwapchainOutput swapchain_output(SwapchainHandle h) const override;
    void resize_swapchain(SwapchainHandle sc, std::uint32_t width, std::uint32_t height) override;
    void set_vsync_count(SwapchainHandle sc, std::uint32_t count) override;
    std::uint32_t vsync_count(SwapchainHandle sc) const noexcept override;
    void destroy_swapchain(SwapchainHandle sc) override;
    TextureHandle acquire_image(SwapchainHandle sc) override;
    void present(SwapchainHandle sc) override;
#if JAGE_OS_MACOS
    void present_timed(SwapchainHandle sc, DisplayTime stamp, std::int64_t) override;
#endif
    bool set_present_time(SwapchainHandle sc, std::int64_t ns) override;
    SwapchainHandle create_sink_swapchain(const SwapchainDesc& desc);
    TextureHandle acquire_sink_image(MetalSwapchain& sc);
    void present_sink(MetalSwapchain& sc);
    void drop_sink_image(MetalSwapchain& sc);
    bool supports_external_images() const noexcept override { return has_external_cache_; }
    TextureHandle import_external_image(void* buffer, ExternalImageInfo& info) override;
    void release_external_images() override;
    ExternalImageStats external_image_stats() const noexcept override;
    void prepare_external_image_draw(Format color, std::uint32_t samples) override;
    void pipeline_cache_flush() override;
    void begin_frame() override {
        DeviceBase::begin_frame();
        [device_ sampleTimestamps:&cpu0_ gpuTimestamp:&gpu0_];
    }
    void reclaim_deferred() override {
        DeviceBase::reclaim_deferred();
        residency_commit();
    }

    // used by command lists
    id<MTLDevice> device_ = nil;
    id<MTLCommandQueue> queues_[3] = {nil, nil, nil};
    id<MTLSharedEvent> events_[3] = {nil, nil, nil};
    std::shared_ptr<std::atomic<std::uint32_t>> live_drawables_ = std::make_shared<std::atomic<std::uint32_t>>(0);
    std::shared_ptr<GpuFailureLog> failure_log_ = std::make_shared<GpuFailureLog>();
    std::shared_ptr<FailedBatches> failed_batches_ = std::make_shared<FailedBatches>();
    std::shared_ptr<QueueEvents> queue_events_ = std::make_shared<QueueEvents>();
    std::shared_ptr<LostState> lost_ = std::make_shared<LostState>();
    std::shared_ptr<HeldWaits> held_waits_ = std::make_shared<HeldWaits>(&platform::monotonic_ns);
    std::shared_ptr<GpuHangGuard> guard_ = std::make_shared<GpuHangGuard>();
    std::uint64_t watch_id_ = watched_devices().add({failure_log_, frame_runs_, failed_batches_, queue_events_, lost_, held_waits_, guard_});
    // every list's command buffer reports which encoder failed
    MTLCommandBufferDescriptor* command_buffer_descriptor_ = []() {
        MTLCommandBufferDescriptor* d = [MTLCommandBufferDescriptor new];
        d.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
        return d;
    }();
    id<MTLBuffer> table_textures_ = nil, table_samplers_ = nil, table_buffers_ = nil, scratch_ = nil;
    id<MTLBuffer> freed_buffer_ = nil;  // zeros: what a released bindless buffer index reads
    Pool<MetalBuffer> buffers_;
    Pool<MetalTexture> textures_;
    Pool<MetalSampler> samplers_;
    Pool<MetalPipeline> pipelines_;
    Pool<MetalQueryPool> pools_;
    Pool<MetalSwapchain> swapchains_;
    core::MemoryDeviceSource memory_source_;
    bool chk(bool ok, std::string_view what) const { return check(ok, what); }
    void count_draw() { ++stats_.draws; }
    void count_dispatch() { ++stats_.dispatches; }

protected:
    std::uint64_t made_key(PipelineHandle h) const noexcept override { const MetalPipeline* p = pipelines_.get(h); return p != nullptr ? p->key : 0; }
    void release_deferred(const Deferred& d) override;
    void release_native(const Deferred& d);
    void flush_uploads() override;
    void reclaim_uploads() override { std::lock_guard lock(upload_mutex_); reclaim_locked(); }
    void submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) override {
        std::lock_guard lock(submit_mutex_);
        for (int q = 0; q < 3; ++q) out[q] = submitted_[q];
    }

private:
    void write_table(id<MTLBuffer> table, std::uint32_t index, const void* entry8) {
        std::memcpy(static_cast<std::uint8_t*>([table contents]) + static_cast<std::size_t>(index) * 8, entry8, 8);
    }
    void residency_add(id<MTLAllocation> a) { std::lock_guard lock(residency_mutex_); [residency_ addAllocation:a]; residency_dirty_ = true; }
    void residency_remove(id<MTLAllocation> a) { std::lock_guard lock(residency_mutex_); [residency_ removeAllocation:a]; residency_dirty_ = true; }
    void residency_commit() { std::lock_guard lock(residency_mutex_); if (residency_dirty_) { [residency_ commit]; residency_dirty_ = false; } }
    // Creates with data (manual 08, "Creates with data"): lock order submit_mutex_, then upload_mutex_.
    struct UploadCopy { id<MTLBuffer> staging = nil; id<MTLTexture> texture = nil; std::uint32_t row = 0, rows = 0, w = 0, h = 0, depth = 0; };  // no staging: a clear at creation
    struct UploadBatch { std::vector<id<MTLBuffer>> staging; std::uint64_t bytes = 0, value = 0; };
    void flush_locked(bool open);  // under submit_mutex_: the pending copies as one batch on the graphics queue
    void reclaim_locked();         // under upload_mutex_: batches the graphics queue completed give back their staging
    void make_room(bool flush);    // a create over a cap: waits for the oldest batches, then submits the pending one when `flush`
    void drop_uploads(std::uint64_t bytes, std::string_view where);
    std::mutex upload_mutex_;
    std::vector<UploadCopy> pending_copies_;  // under upload_mutex_
    std::uint64_t pending_bytes_ = 0;         // under upload_mutex_
    std::deque<UploadBatch> in_flight_;       // under upload_mutex_, oldest first
    std::uint64_t in_flight_bytes_ = 0;       // under upload_mutex_
    std::uint64_t newest_batch_ = 0;          // under submit_mutex_
    std::uint64_t batch_waited_[3] = {};      // under submit_mutex_: what each queue's submits waited for of it
    std::atomic<bool> uploads_closed_{false};
    void no_command_buffer(int q, std::string_view consequence);
    static void drop_lists(std::span<CommandList* const> lists);  // what a refused submit does with its lists
    NS_RETURNS_RETAINED id<MTLDepthStencilState> depth_state(const DepthState& d);

    Capabilities caps_;
    bool astc_ = false;  // Apple GPUs (MTLGPUFamilyApple2 and up) sample ASTC LDR; an Intel or AMD Mac does not
    bool etc2_ = false;  // Apple GPUs (MTLGPUFamilyApple1 and up) sample ETC2 and EAC; an Intel or AMD Mac does not
    BindlessTable textures_idx_, buffers_idx_;
    IndexAllocator samplers_idx_;
    id<MTLResidencySet> residency_ = nil;
    bool residency_dirty_ = false;
    std::mutex residency_mutex_, lists_mutex_, cache_mutex_, views_mutex_;
    mutable std::mutex submit_mutex_;
    std::uint64_t pending_wait_[3][3] = {};
    std::vector<std::unique_ptr<MetalCommandList>> lists_;
    // The pipeline cache: one archive per writer in the shared directory (pipeline_cache_flush).
    // This device's own: only the pipelines it missed, looked up for them alone.
    struct OwnArchive {
        id<MTLBinaryArchive> archive = nil;
        std::string name;                        // "pipelines-<pid>-<n>", the file's stem
        std::unordered_set<std::uint64_t> keys;  // in it
        std::uint32_t makes = 0;                 // under cache_mutex_: the creates that name it and that Metal has not answered yet
    };
    std::shared_ptr<OwnArchive> own_;                      // takes the misses; null: none are stored
    std::vector<std::shared_ptr<OwnArchive>> unstored_;    // out of use, their write failed: the next flush tries again
    std::condition_variable makes_answered_;
    std::mutex flush_mutex_;                               // one pipeline_cache_flush at a time; it writes outside cache_mutex_
    // A miss on its way into the own archive.
    struct ArchiveAdd {
        std::uint64_t key = 0;
        MTLRenderPipelineDescriptor* render = nil;
        MTLComputePipelineDescriptor* compute = nil;
    };
    bool storing_ = false;           // under cache_mutex_: a flush writes and holds Metal's archiver window, so adds wait in adds_
    std::deque<ArchiveAdd> adds_;
    // The directory's archives whose key lists count for this device, most recently used first; each is loaded at the first pipeline its list names.
    struct ListedArchive {
        PipelineArchiveEntry file;
        id<MTLBinaryArchive> archive = nil;
        std::uint32_t loaded_index = 0;  // add_loaded_archive's
        enum State : std::uint8_t { Listed, Loaded, Refused } state = Listed;
        bool own = false;  // stored and rotated out by this device: its pipelines were this device's misses, never hits
    };
    std::vector<ListedArchive> listed_;
    std::unordered_map<std::uint64_t, std::size_t> loaded_keys_;  // a key, the entry of listed_ whose stamped key list names it
    std::unordered_set<std::uint64_t> missed_keys_;   // missed once by this device
    std::unordered_set<std::uint64_t> unarchived_keys_;  // created without archives after the compiler service died; looked up in none
    std::uint64_t identity_ = 0;                       // this GPU and system build: archives of another are never loaded
    bool gpu_validation_ = false;
    MetalSetLibraries engine_libraries_;  // the engine's own shaders as compiled libraries (manual 28, "Metal libraries"); shader validation needs the text
    void load_pipeline_archives();
    void flush_pipeline_cache(bool rotate);
    [[nodiscard]] std::shared_ptr<OwnArchive> new_own_archive();
    [[nodiscard]] bool store_archive(OwnArchive& done);
    void add_pipeline(const ArchiveAdd& add);
    void archive_pipeline(ArchiveAdd add) {
        const std::lock_guard lock(cache_mutex_);
        if (storing_) adds_.push_back(std::move(add));
        else add_pipeline(add);
    }
    // What one create looks up: the own archive it names is written only once Metal has answered the create.
    struct ArchiveLookup {
        ArchiveLookup(MetalDevice& device, std::uint64_t key) : of(device) {
            const std::lock_guard lock(of.cache_mutex_);
            miss = of.take_pipeline_key(key);
            archives = of.lookup_for(key);
            of.count_archive_lookups(static_cast<std::uint32_t>(archives.count));
            options = of.archive_options(key);
            if (of.own_ != nullptr && archives.count != 0 && archives[0] == of.own_->archive) {
                named = of.own_;
                ++named->makes;
            }
        }
        ~ArchiveLookup() { answered(); }
        ArchiveLookup(const ArchiveLookup&) = delete;
        ArchiveLookup& operator=(const ArchiveLookup&) = delete;
        void answered() {
            if (named == nullptr) return;
            {
                const std::lock_guard lock(of.cache_mutex_);
                --named->makes;
            }
            named.reset();
            of.makes_answered_.notify_all();
        }
        MetalDevice& of;
        bool miss = false;
        NSArray<id<MTLBinaryArchive>>* archives = nil;
        MTLPipelineOption options = MTLPipelineOptionNone;
        std::shared_ptr<OwnArchive> named;
    };
    bool load_listed_archive(std::size_t index);
    void skip_archives(std::uint64_t key) { std::lock_guard lock(cache_mutex_); unarchived_keys_.insert(key); }
    // under cache_mutex_: whether the key is a miss to add (counted once), and the one archive to look it up in, the own for a miss
    bool take_pipeline_key(std::uint64_t key) {
        if (const auto it = loaded_keys_.find(key); it != loaded_keys_.end()) {
            const std::size_t index = it->second;  // an archive that does not load takes its keys out of loaded_keys_
            if (load_listed_archive(index)) {
                if (!listed_[index].own) count_pipeline_hit(key, listed_[index].loaded_index);
                return false;
            }
        }
        if (own_ == nullptr || !missed_keys_.insert(key).second) return false;
        count_pipeline_miss();
        return true;
    }
    // after take_pipeline_key: a key loaded_keys_ still names has its archive loaded
    NSArray<id<MTLBinaryArchive>>* lookup_for(std::uint64_t key) {
        if (unarchived_keys_.contains(key)) return nil;
        const auto it = loaded_keys_.find(key);
        id<MTLBinaryArchive> a = it != loaded_keys_.end() ? listed_[it->second].archive : own_ != nullptr ? own_->archive : nil;
        return a != nil ? @[a] : nil;
    }
    // whether a loaded archive's key list names the key: with fail_on_archive_miss its pipeline must come from that archive
    MTLPipelineOption archive_options(std::uint64_t key) const {
        return desc_.fail_on_archive_miss && loaded_keys_.contains(key) ? MTLPipelineOptionFailOnBinaryArchiveMiss : MTLPipelineOptionNone;
    }
    id<MTLCounterSet> timestamp_set_ = nil;
    MTLTimestamp cpu0_ = 0, gpu0_ = 0;
    std::mutex timestamp_slab_mutex_;
    std::uint32_t timestamp_slab_cap_ = kTimestampSlabSamples;
    std::vector<MetalTimestampSlab> timestamp_slabs_;
    void release_timestamp_slice(std::uint32_t slab, std::uint32_t offset, std::uint32_t count);
    std::atomic<std::uint64_t> refused_submits_{0};
    bool has_external_cache_ = false;
    std::shared_ptr<MetalExternalTracker> external_tracker_ = std::make_shared<MetalExternalTracker>();
    std::shared_ptr<MetalExternalImage> current_external_;
    std::atomic<std::uint64_t> external_converted_{0};
    mutable std::mutex external_converter_mutex_;
    MetalExternalConverter converter_;
    bool ensure_external_converter();
    NS_RETURNS_RETAINED id<MTLRenderPipelineState> external_pipeline(const ExternalPassLayout& layout, ExternalStageSlots& out_slots);
    std::string bundle_cache_dir_;  // empty outside a JAGE-owned bundle on macOS and Mac Catalyst
    std::unordered_set<std::string> archive_folders_;  // the gpuarchiver-* folders Metal made for the own archive; the flush's while storing_
    // Metal may make the archive's gpuarchiver-* folder in an add as well as in serializeToURL
    template <class Add>
    bool add_to_archive(Add&& add) {
        if (archive_folders_.empty() && !bundle_cache_dir_.empty()) {
            const metal_cache::GpuArchiverWindow window(bundle_cache_dir_);
            const bool added = add();
            window.take_made(archive_folders_);
            return added;
        }
        return add();
    }
    friend class MetalCommandList;
};

#if JAGE_OS_IOS
// iOS's background (manual 08, "The background"): a submission waits for the GPU hold to end, a refused one reaches no GPU
struct SubmitGate {
    bool open = !metal_faults::take(metal_faults::g_refused_submits) && platform::begin_gpu_submit();
    SubmitGate() = default;
    SubmitGate(const SubmitGate&) = delete;
    SubmitGate& operator=(const SubmitGate&) = delete;
    ~SubmitGate() { if (open) platform::end_gpu_submit(); }
};
#else
struct SubmitGate {
    bool open = !metal_faults::take(metal_faults::g_refused_submits);
};
#endif

bool MetalDevice::init() {
    if (std::string at; platform::get_fault_switch("JAGE_METAL_HANG_AT_SUBMIT", at)) metal_faults::hang_at_submits(at);
    bundle_cache_dir_ = jage_owned_bundle_cache_dir();
    acquire_process_live_lock(bundle_cache_dir_);
    device_ = MTLCreateSystemDefaultDevice();
    note_native_device_failure({});
    constexpr bool mac = core::platform_descriptor::kName == "macos";
    if (device_ == nil) {
        core::emit(core::Severity::Warning, "rhi", "no Metal device");
        note_native_device_failure("the system gives no Metal device", metal_refusal({}, mac));
        return false;
    }
    // the floor (manual 08, "The Metal floor"): every feature the device lacks named in one error
    std::string missing;
    const auto lacks = [&](std::string_view feature) { missing += (missing.empty() ? "" : ", ") + std::string(feature); };
    if (![device_ supportsFamily:MTLGPUFamilyMetal3]) lacks("Metal 3 (MTLGPUFamilyMetal3)");
    if (device_.argumentBuffersSupport != MTLArgumentBuffersTier2) lacks("argument buffers tier 2");
    MTLResidencySetDescriptor* rd = [MTLResidencySetDescriptor new];
    rd.label = @"jage bindless";
    rd.initialCapacity = 1024;
    NSError* err = nil;
    residency_ = [device_ newResidencySetWithDescriptor:rd error:&err];
    if (residency_ == nil) lacks("residency sets");
    if (!missing.empty()) {
        const std::string card = [device_.name UTF8String];
        core::emit(core::Severity::Error, "rhi", "the Metal device " + card + " is below the engine's floor (Metal 3, argument buffers tier 2, residency sets; manual 08, \"The Metal floor\"): it lacks " + missing);
        note_native_device_failure(card + " lacks " + missing, metal_refusal(card, mac));
        return false;
    }
    caps_.async_copy = true;
    caps_.backend = Backend::Metal;
    caps_.shader_code = ShaderCode::Metal;
    caps_.device_name = [device_.name UTF8String];
    char os_build[64] = {};
    std::size_t os_build_len = sizeof os_build - 1;
    if (sysctlbyname("kern.osversion", os_build, &os_build_len, nullptr, 0) == 0 && os_build[0] != '\0') caps_.driver_version = os_build;
    caps_.device_memory = device_.recommendedMaxWorkingSetSize;
    caps_.unified_memory = device_.hasUnifiedMemory;
    caps_.mesh_shaders = [device_ supportsFamily:MTLGPUFamilyApple7] || [device_ supportsFamily:MTLGPUFamilyMac2];  // Metal's mesh shaders: Apple7 (A14, M1) and Mac2
    caps_.raytracing = device_.supportsRaytracing;
    caps_.shader_barycentrics = device_.supportsShaderBarycentricCoordinates;
    shaders::set_metal_barycentrics(caps_.shader_barycentrics);
    astc_ = [device_ supportsFamily:MTLGPUFamilyApple2];
    etc2_ = [device_ supportsFamily:MTLGPUFamilyApple1];
    caps_.sampler_lod_bias = false;
    if (@available(macOS 26.0, iOS 26.0, *)) caps_.sampler_lod_bias = [device_ supportsFamily:MTLGPUFamilyApple10];
    caps_.max_texture_size = 16384;
    caps_.max_texture_layers = 2048;
    caps_.sample_counts = 0;
    for (NSUInteger n = 1; n <= 8; n *= 2) if ([device_ supportsTextureSampleCount:n]) caps_.sample_counts |= static_cast<std::uint32_t>(n);
    caps_.sample_counts = target_sample_counts(desc_.target_limits, caps_.sample_counts);
    caps_.storage_textures = caps_.fragment_storage_textures = true;  // Metal 3: every shader stage writes textures
    caps_.max_compute_invocations = static_cast<std::uint32_t>(device_.maxThreadsPerThreadgroup.width);
    caps_.max_compute_shared_bytes = static_cast<std::uint32_t>(device_.maxThreadgroupMemoryLength);
    caps_.max_compute_storage_blocks = 31;
    caps_.max_compute_image_uniforms = 31;
    caps_.timestamp_period_ns = 1.0;
    caps_.frame_gpu_span = true;
    caps_.transient_attachments = false;  // a memoryless attachment fails the pass whose geometry outgrows the parameter buffer
    for (id<MTLCounterSet> set in device_.counterSets) if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) timestamp_set_ = set;
    caps_.timestamps = timestamp_set_ != nil && [device_ supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary];
    caps_.draw_count = true;
    caps_.wireframe_fill = true;
    caps_.depth_resolve_farthest = [device_ supportsFamily:MTLGPUFamilyApple3] || [device_ supportsFamily:MTLGPUFamilyMac2];
    for (int q = 0; q < 3; ++q) {
        // a frame records every pass of a batch before its submit: room for that many live buffers (the default is 64)
        queues_[q] = [device_ newCommandQueueWithMaxCommandBufferCount:kMaxLiveCommandBuffers];
        if (queues_[q] == nil) { core::emit(core::Severity::Error, "rhi", "the Metal device gave no command queue"); return false; }
        queues_[q].label = q == 0 ? @"jage graphics" : q == 1 ? @"jage compute" : @"jage copy";
        events_[q] = metal_faults::take(metal_faults::g_no_shared_events) ? nil : [device_ newSharedEvent];
        if (events_[q] == nil) { core::emit(core::Severity::Error, "rhi", no_shared_event_text()); return false; }
        watched_devices().set_queue_event(watch_id_, q, events_[q]);
    }
    samplers_idx_.reset(desc_.bindless_samplers);
    // whole constant-buffer windows: a shader on the constant-buffer path reads 64 KiB at the bound offset
    table_textures_ = [device_ newBufferWithLength:static_cast<NSUInteger>(table_bytes(kBindlessTableTextures)) options:MTLResourceStorageModeShared];
    table_samplers_ = [device_ newBufferWithLength:static_cast<NSUInteger>(table_bytes(kBindlessTableSamplers)) options:MTLResourceStorageModeShared];
    table_buffers_ = [device_ newBufferWithLength:static_cast<NSUInteger>(table_bytes(kBindlessTableBuffers)) options:MTLResourceStorageModeShared];
    if (table_textures_ == nil || table_samplers_ == nil || table_buffers_ == nil) { core::emit(core::Severity::Error, "rhi", "the Metal device gave no bindless table buffer"); return false; }
    std::memset([table_textures_ contents], 0, [table_textures_ length]);
    std::memset([table_samplers_ contents], 0, [table_samplers_ length]);
    std::memset([table_buffers_ contents], 0, [table_buffers_ length]);
    scratch_ = [device_ newBufferWithLength:256 options:MTLResourceStorageModeShared];
    freed_buffer_ = [device_ newBufferWithLength:kFreedBufferBytes options:MTLResourceStorageModeShared];
    if (freed_buffer_ == nil) { core::emit(core::Severity::Error, "rhi", "the Metal device gave no buffer for released bindless indices"); return false; }
    std::memset([freed_buffer_ contents], 0, [freed_buffer_ length]);
    freed_buffer_.label = @"jage bindless released";
    textures_idx_.reset(desc_.bindless_textures, desc_.bindless_global, [table_textures_ contents]);
    texture_table_ = &textures_idx_;
    buffers_idx_.reset(desc_.bindless_buffers, desc_.bindless_global, [table_buffers_ contents]);
    // a released index names no texture, and a buffer of zeros
    const std::uint64_t no_texture = 0, zeros = freed_buffer_.gpuAddress;
    textures_idx_.freed_entry(&no_texture);
    buffers_idx_.freed_entry(&zeros);
    caps_.bindless_textures = textures_idx_.capacity();
    caps_.bindless_global = textures_idx_.global();
    table_textures_.label = @"jage bindless textures";
    table_samplers_.label = @"jage bindless samplers";
    table_buffers_.label = @"jage bindless buffers";
    [residency_ addAllocation:table_textures_];
    [residency_ addAllocation:table_samplers_];
    [residency_ addAllocation:table_buffers_];
    [residency_ addAllocation:freed_buffer_];
    [residency_ commit];
    for (int q = 0; q < 3; ++q) [queues_[q] addResidencySet:residency_];
    const std::string base = pipeline_cache_folder("metal");
    // remove the legacy single shared archive
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, base, platform::EngineFolderOnly{});
    (void)platform::remove_file(platform::join(base, "pipelines.metallib"));
    (void)platform::remove_file(platform::join(base, "keys.txt"));
    std::string env;
    // Shader validation skips MTLBinaryArchive (MTLGPUDebug recompiles every add from scratch; Metal's own cache serves it).
    gpu_validation_ = platform::get_env("MTL_SHADER_VALIDATION", env) && env == "1";
    cache_dir_ = platform::join(base, gpu_validation_ ? "shader-validation" : "no-shader-validation");
    if (!gpu_validation_ && kUsesBinaryArchives) {
        (void)platform::create_directories(cache_dir_);
        load_pipeline_archives();
    }
    if (validation_ && !(platform::get_env("MTL_DEBUG_LAYER", env) && env == "1"))
        core::emit(core::Severity::Warning, "rhi", "validation requested but the Metal validation layer is off; start the process with MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1");
    [device_ sampleTimestamps:&cpu0_ gpuTimestamp:&gpu0_];
    const core::DeviceMemoryModel mem_model = caps_.software ? core::DeviceMemoryModel::SoftwareHostMemory
                                            : (caps_.unified_memory ? core::DeviceMemoryModel::UnifiedFootprint : core::DeviceMemoryModel::SeparateDeviceMemory);
    memory_source_ = make_memory_device_source(this, "MTLDevice.currentAllocatedSize", mem_model, static_cast<std::uint64_t>([device_ registryID]));
    CVMetalTextureCacheRef cache = nullptr;
    if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device_, nullptr, &cache) == kCVReturnSuccess && cache != nullptr) {
        std::lock_guard lock(external_tracker_->mutex);
        external_tracker_->cache = cache;
        external_tracker_->textures = &textures_;
        external_tracker_->alive = true;
        has_external_cache_ = true;
    }
    return true;
}

BufferHandle MetalDevice::create_buffer(const BufferDesc& desc, std::span<const std::uint8_t> initial) {
    if (!initial.empty() && uploads_closed_.load(std::memory_order_acquire)) return {};
    if (!check(desc.size > 0, "create_buffer: size is zero")) return {};
    if (!check(initial.empty() || initial.size() <= desc.size, "create_buffer: initial data larger than the buffer")) return {};
    MetalBuffer b;
    b.desc = desc;
    b.name = std::string(desc.name);
    b.desc.name = b.name;
    b.buffer = [device_ newBufferWithLength:desc.size options:MTLResourceStorageModeShared];  // unified memory: shared for every kind
    if (b.buffer == nil) { (void)fail("create_buffer: allocation failed"); return {}; }
    b.allocated_bytes = static_cast<std::uint64_t>([b.buffer allocatedSize]);
    if (!b.name.empty()) @autoreleasepool { b.buffer.label = ns(b.name); }
    if (!initial.empty()) std::memcpy([b.buffer contents], initial.data(), initial.size());
    if (!initial.empty() && desc.memory == MemoryKind::Device) count_create_with_data(desc.name);
    if (desc.usage & BufferUsage::Bindless) {
        b.bindless = buffers_idx_.allocate(BindlessResidency::Global);
        if (b.bindless != kInvalidBindless) {
            const std::uint64_t addr = b.buffer.gpuAddress;
            buffers_idx_.write(b.bindless, &addr);
            residency_add(b.buffer);
        }
    }
    count_buffer_created();
    const std::uint64_t bytes = b.allocated_bytes;
    const BufferHandle h{buffers_.allocate(std::move(b))};
    account_buffer_created(bytes);
    return h;
}

void MetalDevice::reclaim_locked() {
    const std::uint64_t done = events_[0].signaledValue;
    while (!in_flight_.empty() && in_flight_.front().value <= done) {
        in_flight_bytes_ -= in_flight_.front().bytes;
        uploads_.reclaimed.fetch_add(in_flight_.front().bytes, std::memory_order_relaxed);
        in_flight_.pop_front();
    }
    uploads_.set_in_flight(in_flight_bytes_);
}

void MetalDevice::drop_uploads(std::uint64_t bytes, std::string_view where) {
    uploads_.dropped.fetch_add(bytes, std::memory_order_relaxed);
    if (!uploads_closed_.exchange(true, std::memory_order_acq_rel))
        core::emit(core::Severity::Error, "rhi", "the copies of creates with data and the clears at creation pending at " + std::string(where) + " were dropped (" + std::to_string(bytes) + " bytes); a create with data after it makes nothing");
}

void MetalDevice::flush_locked(bool open) {
    std::vector<UploadCopy> copies;
    std::uint64_t bytes = 0;
    {
        std::lock_guard lock(upload_mutex_);
        copies.swap(pending_copies_);
        bytes = std::exchange(pending_bytes_, 0);
        uploads_.pending.store(0, std::memory_order_relaxed);
    }
    if (copies.empty()) return;
    if (!open) { drop_uploads(bytes, "a refused submit"); return; }
    @autoreleasepool {  // the autoreleased command buffer and encoder are freed here, not by a run loop the caller may not have
        id<MTLCommandBuffer> cb = metal_faults::take(metal_faults::g_no_submit_buffers) ? nil : [queues_[0] commandBuffer];
        if (cb == nil) {
            no_command_buffer(0, "the textures created with data or cleared at creation since the last submit keep no contents");
            uploads_.dropped.fetch_add(bytes, std::memory_order_relaxed);
            return;
        }
        cb.label = @"jage uploads";
        UploadBatch batch;
        batch.staging.reserve(copies.size());
        id<MTLBlitCommandEncoder> blit = nil;
        std::uint64_t clears = 0;
        for (const UploadCopy& c : copies) {
            if (c.staging == nil) { ++clears; continue; }
            if (blit == nil) blit = [cb blitCommandEncoder];
            [blit copyFromBuffer:c.staging sourceOffset:0 sourceBytesPerRow:c.row sourceBytesPerImage:static_cast<NSUInteger>(c.row) * c.rows sourceSize:MTLSizeMake(c.w, c.h, c.depth) toTexture:c.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            batch.staging.push_back(c.staging);
        }
        if (blit != nil) [blit endEncoding];
        for (const UploadCopy& c : copies) {
            if (c.staging != nil) continue;
            MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = c.texture;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
            [[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
        }
        uploads_.clears.fetch_add(clears, std::memory_order_relaxed);
        const std::uint64_t value = ++submitted_[0];
        const bool injected = metal_faults::take(metal_faults::g_failed_batches);
        if (!injected) [cb encodeSignalEvent:events_[0] value:value];
        // a failed batch may never signal: its value is raised here, so the queues' waits for it go on
        const std::uint64_t batch_bytes = bytes, watch_id = watch_id_;
        [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            if (done.status != MTLCommandBufferStatusError && !injected) return;
            const Watched live = watched_devices().find(watch_id);
            if (live.failed == nullptr) return;  // the device is gone, and its queues with it
            if (live.events != nullptr) live.events->raise(0, value);
            live.failed->bytes.fetch_add(batch_bytes, std::memory_order_relaxed);
            if (!live.failed->reported.exchange(true, std::memory_order_acq_rel))
                core::emit(core::Severity::Error, "rhi", "an upload batch failed on the GPU (" + std::to_string(batch_bytes) + " bytes): the textures and buffers it was to fill keep undefined contents, the queues go on");
        }];
        watch(cb);
        release_waits_with(cb, watch_id_, 0, value);
        [cb commit];
        newest_batch_ = value;
        batch.bytes = bytes;
        batch.value = value;
        std::lock_guard lock(upload_mutex_);
        in_flight_bytes_ += bytes;
        in_flight_.push_back(std::move(batch));
        uploads_.batches.fetch_add(1, std::memory_order_relaxed);
        reclaim_locked();
    }
}

void MetalDevice::flush_uploads() {
    {
        std::lock_guard lock(upload_mutex_);
        if (pending_copies_.empty()) return;
    }
    if (!gpu_answers()) return;  // the copies stay pending
    const SubmitGate gate;
    std::lock_guard lock(submit_mutex_);
    flush_locked(gate.open);
}

void MetalDevice::make_room(bool flush) {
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
        if (events_[0].signaledValue < oldest) break;  // the queue stopped after a failure: the wait said so
    }
    if (!flush || !gpu_answers()) return;
    const SubmitGate gate;
    std::lock_guard lock(submit_mutex_);
    flush_locked(gate.open);
}

bool MetalDevice::clear_at_creation(TextureHandle texture, ResourceState after) {
    const MetalTexture* t = textures_.get(texture);
    if (!check_clear_at_creation(t != nullptr ? &t->desc : nullptr, after)) return false;
    UploadCopy c;
    c.texture = t->texture;
    std::lock_guard lock(upload_mutex_);
    reclaim_locked();
    pending_copies_.push_back(c);
    return true;
}

TextureHandle MetalDevice::create_texture(const TextureDesc& desc, std::span<const std::uint8_t> initial) {
    if (!check(desc.width > 0 && desc.height > 0 && desc.mips > 0 && desc.layers > 0, "create_texture: empty extent")) return {};
    const MTLPixelFormat pf = pixel_format(desc.format);
    if (!check(pf != MTLPixelFormatInvalid, "create_texture: unknown format")) return {};
    if ((desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead)) != 0 && !supports_format(desc.format, desc.usage & (TextureUsage::Storage | TextureUsage::StorageRead))) {
        (void)fail("create_texture: the Metal device cannot write " + std::string(format_name(desc.format)) + ((desc.usage & TextureUsage::StorageRead) != 0 ? " read-write" : "") + " in shaders");
        return {};
    }
    if (!check(transient_creation_valid(desc.usage, !initial.empty()), "create_texture: a Transient texture is a RenderTarget or DepthStencil attachment without initial bytes")) return {};
    if (!check_upload_state(desc)) return {};
    if (!initial.empty() && uploads_closed_.load(std::memory_order_acquire)) return {};
    MTLTextureDescriptor* td = [MTLTextureDescriptor new];
    td.pixelFormat = pf;
    td.width = desc.width;
    td.height = desc.height;
    td.depth = desc.type == TextureType::Texture3D ? desc.depth : 1;
    td.mipmapLevelCount = desc.mips;
    td.sampleCount = desc.samples;
    td.arrayLength = desc.type == TextureType::Texture2DArray || desc.type == TextureType::TextureCube ? desc.layers : 1;
    td.textureType = desc.type == TextureType::Texture3D ? MTLTextureType3D : desc.type == TextureType::TextureCube ? (desc.layers > 1 ? MTLTextureTypeCubeArray : MTLTextureTypeCube) : desc.type == TextureType::Texture2DArray ? MTLTextureType2DArray : desc.samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D;
    td.storageMode = MTLStorageModePrivate;
    MTLTextureUsage usage = 0;
    if (desc.usage & TextureUsage::Sampled) usage |= MTLTextureUsageShaderRead;
    if (desc.usage & TextureUsage::Storage) usage |= MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    if (desc.usage & (TextureUsage::RenderTarget | TextureUsage::DepthStencil)) usage |= MTLTextureUsageRenderTarget;
    td.usage = usage;
    MetalTexture t;
    t.desc = desc;
    t.name = std::string(desc.name);
    t.desc.name = t.name;
    t.texture = [device_ newTextureWithDescriptor:td];
    if (t.texture == nil) { (void)fail("create_texture: allocation failed"); return {}; }
    t.allocated_bytes = static_cast<std::uint64_t>([t.texture allocatedSize]);
    if (!t.name.empty()) @autoreleasepool { t.texture.label = ns(t.name); }
    if (!initial.empty()) {
        std::uint32_t row;
        const std::uint64_t bytes = mip_bytes(desc, 0, row);
        if (!check(initial.size() >= bytes, "create_texture: initial data smaller than mip 0")) return {};
        UploadCopy c;
        c.staging = [device_ newBufferWithBytes:initial.data() length:bytes options:MTLResourceStorageModeShared];
        if (c.staging == nil) { (void)fail("create_texture: staging allocation failed"); return {}; }
        c.texture = t.texture;
        c.row = row;
        mip_extent(desc, 0, c.w, c.h, c.depth);
        c.rows = copy_rows(desc.format, c.h);
        bool over_pending = false, over_flight = false;
        {
            std::lock_guard lock(upload_mutex_);
            reclaim_locked();
            pending_copies_.push_back(c);
            pending_bytes_ += bytes;
            uploads_.pending.store(pending_bytes_, std::memory_order_relaxed);
            over_pending = pending_bytes_ > desc_.upload_pending_cap;
            over_flight = in_flight_bytes_ > desc_.upload_in_flight_cap;
        }
        count_create_with_data(desc.name);
        if (over_pending || over_flight) make_room(over_pending);
    }
    if ((desc.usage & TextureUsage::Storage) != 0 && desc.samples == 1) {
        t.mip_views.assign(std::size_t{desc.mips} * 2, nil);
        for (std::uint32_t m = 0; m < desc.mips; ++m) {
            const TextureRange r{m, 1, 0, texture_layers(desc)};
            if ((desc.usage & TextureUsage::Sampled) != 0) t.mip_views[m] = make_view(t, BindingKind::Texture, r);
            t.mip_views[desc.mips + m] = make_view(t, BindingKind::StorageTexture, r);
        }
    }
    if (desc.usage & TextureUsage::Bindless) {
        t.bindless = textures_idx_.allocate(desc.residency);
        if (t.bindless != kInvalidBindless) {
            const MTLResourceID id = t.texture.gpuResourceID;
            textures_idx_.write(t.bindless, &id);
            residency_add(t.texture);
        }
    }
    const std::uint64_t bytes = t.allocated_bytes;
    const TextureHandle h{textures_.allocate(std::move(t))};
    account_texture_created(bytes);
    return h;
}

SamplerHandle MetalDevice::create_sampler(const SamplerDesc& desc) {
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = desc.min == Filter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.magFilter = desc.mag == Filter::Linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    sd.mipFilter = desc.mip == Filter::Linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    sd.sAddressMode = address_mode(desc.u);
    sd.tAddressMode = address_mode(desc.v);
    sd.rAddressMode = address_mode(desc.w);
    sd.maxAnisotropy = static_cast<NSUInteger>(std::clamp(desc.max_anisotropy, 1.0f, 16.0f));
    sd.compareFunction = desc.compare ? compare_fn(desc.compare_op) : MTLCompareFunctionNever;
    sd.lodMinClamp = desc.lod_min;
    sd.lodMaxClamp = desc.lod_max;
    // LOD bias needs macOS 26 / iOS 26 on the Apple10 GPU family (caps_.sampler_lod_bias); elsewhere it is ignored.
    if (desc.mip_lod_bias != 0.0f && caps_.sampler_lod_bias) {
        if (@available(macOS 26.0, iOS 26.0, *)) sd.lodBias = std::clamp(desc.mip_lod_bias, -16.0f, 15.99f);
    }
    sd.supportArgumentBuffers = YES;
    if (!desc.name.empty()) @autoreleasepool { sd.label = ns(desc.name); }
    MetalSampler s;
    s.sampler = [device_ newSamplerStateWithDescriptor:sd];
    if (s.sampler == nil) { (void)fail("create_sampler: failed"); return {}; }
    s.bindless = samplers_idx_.allocate();
    if (s.bindless != kInvalidBindless) {
        const MTLResourceID id = s.sampler.gpuResourceID;
        write_table(table_samplers_, s.bindless, &id);
    }
    return SamplerHandle{samplers_.allocate(std::move(s))};
}

std::unique_ptr<ShaderObject> MetalDevice::create_shader(const ShaderDesc& desc) {
    JAGE_PROFILE_ZONE("create_shader", "rhi");
    CompiledObject counted(desc);
    if (std::unique_ptr<ShaderObject> kept = take_ahead(desc, counted)) return kept;
    if (!check(!desc.code.empty(), "create_shader: empty code")) return nullptr;
    NSError* err = nil;
    id<MTLLibrary> lib = nil;
    NSString* source = nil;
    MTLCompileOptions* opts = nil;
    std::uint64_t content = shader_content_hash(desc);
    char hash[17];
    std::snprintf(hash, sizeof hash, "%016llx", static_cast<unsigned long long>(desc.code_hash));
    const std::string which = "the shader " + std::string(desc.name.empty() ? std::string_view("(unnamed)") : desc.name) + " " + std::string(desc.entry) + " (key " + hash + ")";
    if (has_metal_library_magic(desc.code)) {
        // a library jage build compiled: loaded as it is, no compiler runs
        if (!is_metal_library(desc.code)) { (void)fail("create_shader: the Metal library of " + which + " is damaged: its header names another size than its " + std::to_string(desc.code.size()) + " bytes"); return nullptr; }
        dispatch_data_t data = dispatch_data_create(desc.code.data(), desc.code.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        lib = [device_ newLibraryWithData:data error:&err];
        if (lib == nil) {
            std::string msg = "create_shader: the Metal library of " + which + " does not load: ";
            msg += nserror_text(err);
            (void)fail(msg);
            return nullptr;
        }
    } else {
        // the options metal_compile_arguments gives the offline compile of jage build and of the engine's own set
        opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion3_2;
        opts.mathMode = MTLMathModeFast;
        opts.mathFloatingPointFunctions = MTLMathFloatingPointFunctionsFast;
        opts.preserveInvariance = YES;  // the [[position, invariant]] of every vertex stage: one vertex function, one position in every pipeline
        // the text and these options name the shader to the pipeline cache, whether its library was brought or is compiled here: another set is another shader
        content = core::hash_combine(content, static_cast<std::uint64_t>(opts.languageVersion) << 16 | static_cast<std::uint64_t>(opts.mathMode) << 8 | static_cast<std::uint64_t>(opts.mathFloatingPointFunctions) | std::uint64_t{1} << 32);
        std::vector<std::uint8_t> brought;
        if (!gpu_validation_ && engine_libraries_.find(desc.code, brought)) {
            dispatch_data_t data = dispatch_data_create(brought.data(), brought.size(), nullptr, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            lib = [device_ newLibraryWithData:data error:&err];
            if (lib == nil) core::emit(core::Severity::Warning, "rhi", "the engine's Metal library of " + which + " does not load, its text is compiled instead: " + nserror_text(err));
            err = nil;
        }
        if (lib == nil) {
            counted.from_source();
            source = [[NSString alloc] initWithBytes:desc.code.data() length:desc.code.size() encoding:NSUTF8StringEncoding];
            if (!check(source != nil, "create_shader: Metal code is not UTF-8 source (compile with target metal)")) return nullptr;
        }
    }
    const auto function_of = [which, entry = std::string(desc.entry), name = std::string(desc.name)](id<MTLLibrary> library, std::string& refused) {
        id<MTLFunction> f = [library newFunctionWithName:ns(entry)];
        if (f == nil) refused = "create_shader: the Metal library of " + which + " has no function " + entry;
        else if (!name.empty()) @autoreleasepool { f.label = ns(name); }
        return f;
    };
    MetalShader::Compile compile;
    if (source != nil) compile = [device = device_, source, opts, which, name = std::string(desc.name), function_of](id<MTLLibrary> __strong& library, std::string& refused) -> id<MTLFunction> {
        NSError* why = nil;
        library = [device newLibraryWithSource:source options:opts error:&why];
        if (library == nil && compile_retry(error_text(why), false) == CompileRetry::Same) {
            warn_retry("create_shader", name, error_text(why), CompileRetry::Same);
            why = nil;
            library = [device newLibraryWithSource:source options:opts error:&why];
        }
        if (library != nil) return function_of(library, refused);
        refused = "create_shader: Metal compile of " + which + " failed: ";
        refused += nserror_text(why);
        return nil;
    };
    const bool later = compile != nullptr && desc.on_first_use;
    std::string refused;
    id<MTLFunction> fn = later ? nil : compile != nullptr ? compile(lib, refused) : function_of(lib, refused);
    if (fn == nil && !later) { (void)fail(refused); return nullptr; }
    if (!check_parameter_buffers(desc.bindings, {}, call_on("create_shader", desc.name))) return nullptr;
    auto shader = std::make_unique<MetalShader>(desc.stage, desc.code_hash, content, lib, fn, desc.bindings, MTLSizeMake(desc.threadgroup[0], desc.threadgroup[1], desc.threadgroup[2]));
    if (later) shader->compile_on_first_use(std::move(compile));
    if (gpu_validation_) shader->keep_source(source, opts);
    return shader;
}

id<MTLDepthStencilState> MetalDevice::depth_state(const DepthState& d) {
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = d.test ? compare_fn(d.compare) : MTLCompareFunctionAlways;
    dd.depthWriteEnabled = d.write;
    if (d.stencil.enabled) {
        MTLStencilDescriptor* sd = [MTLStencilDescriptor new];
        sd.stencilCompareFunction = compare_fn(d.stencil.compare);
        sd.stencilFailureOperation = stencil_op(d.stencil.fail);
        sd.depthFailureOperation = stencil_op(d.stencil.depth_fail);
        sd.depthStencilPassOperation = stencil_op(d.stencil.pass);
        sd.readMask = d.stencil.read_mask;
        sd.writeMask = d.stencil.write_mask;
        dd.frontFaceStencil = sd;
        dd.backFaceStencil = sd;
    }
    return [device_ newDepthStencilStateWithDescriptor:dd];
}

PipelineHandle MetalDevice::make_graphics_pipeline(const GraphicsPipelineDesc& desc) {
    CompiledObject counted(desc);
    if (!check(desc.vertex != nullptr && desc.vertex->stage() == ShaderStage::Vertex, "create_graphics_pipeline: vertex shader missing or wrong stage")) return {};
    if (!check(desc.fragment == nullptr || desc.fragment->stage() == ShaderStage::Fragment, "create_graphics_pipeline: fragment shader has the wrong stage")) return {};
    if (!check(desc.color_count <= kMaxColorTargets, "create_graphics_pipeline: too many color targets")) return {};
    if (!caps_.independent_blend)
        for (std::uint32_t i = 1; i < desc.color_count; ++i)
            if (!check(desc.blend[i] == desc.blend[0], call_on("create_graphics_pipeline", desc.name) + ": colour target " + std::to_string(i) + " blends or masks differently from target 0 and the device has no independent blend")) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    const auto* vs = static_cast<const MetalShader*>(desc.vertex);
    const auto* fs = static_cast<const MetalShader*>(desc.fragment);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}));
    if (!check_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{}, call_on("create_graphics_pipeline", desc.name))) return {};
    MetalPipeline p;
    const auto finish = [&] {
        p.depth = depth_state(desc.depth);
        p.prim = primitive(desc.topology);
        p.cull = desc.raster.cull == CullMode::None ? MTLCullModeNone : desc.raster.cull == CullMode::Front ? MTLCullModeFront : MTLCullModeBack;
        p.winding = desc.raster.front == FrontFace::CounterClockwise ? MTLWindingCounterClockwise : MTLWindingClockwise;
        p.fill = desc.raster.wireframe ? MTLTriangleFillModeLines : MTLTriangleFillModeFill;
        p.bias = desc.raster.depth_bias;
        p.slope = desc.raster.slope_bias;
        p.vs = vs->slots();
        if (fs != nullptr) p.fs = fs->slots();
        p.key = listed;
        p.name = std::string(desc.name);
        p.declared_buffers = declared_parameter_buffers(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{});
        p.declared_textures = declared_parameter_textures(vs->bindings(), fs != nullptr ? fs->bindings() : std::span<const ShaderBinding>{});
        return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
    };
    if (without_driver(desc, counted, p.listed)) return finish();
    MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
    std::string refused;
    pd.vertexFunction = vs->function(&refused);
    pd.fragmentFunction = fs != nullptr ? fs->function(&refused) : nil;
    if (!refused.empty()) { (void)fail(refused); return {}; }
    if (metal_faults::g_refuse_pipeline.exchange(false, std::memory_order_acq_rel)) pd.fragmentFunction = refused_fragment(device_);
    if (!desc.name.empty()) @autoreleasepool { pd.label = ns(desc.name); }
    if (!desc.attributes.empty()) {
        MTLVertexDescriptor* vd = [MTLVertexDescriptor new];
        for (const VertexAttribute& a : desc.attributes) {
            vd.attributes[a.location].format = vertex_format(a.format);
            vd.attributes[a.location].offset = a.offset;
            vd.attributes[a.location].bufferIndex = kVertexBufferBase + a.buffer;
        }
        for (std::size_t i = 0; i < desc.vertex_buffers.size(); ++i) {
            bool used = false;
            for (const VertexAttribute& a : desc.attributes) if (a.buffer == i) { used = true; break; }
            if (!used) continue;
            vd.layouts[kVertexBufferBase + i].stride = desc.vertex_buffers[i].stride;
            vd.layouts[kVertexBufferBase + i].stepFunction = desc.vertex_buffers[i].constant ? MTLVertexStepFunctionConstant : desc.vertex_buffers[i].per_instance ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            if (desc.vertex_buffers[i].constant) vd.layouts[kVertexBufferBase + i].stepRate = 0;
        }
        pd.vertexDescriptor = vd;
    }
    for (std::uint32_t i = 0; i < desc.color_count; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor* ca = pd.colorAttachments[i];
        ca.pixelFormat = pixel_format(desc.color_formats[i]);
        const BlendState& b = desc.blend[i];
        ca.blendingEnabled = b.enabled;
        ca.sourceRGBBlendFactor = blend_factor(b.src_color);
        ca.destinationRGBBlendFactor = blend_factor(b.dst_color);
        ca.rgbBlendOperation = blend_op(b.color_op);
        ca.sourceAlphaBlendFactor = blend_factor(b.src_alpha);
        ca.destinationAlphaBlendFactor = blend_factor(b.dst_alpha);
        ca.alphaBlendOperation = blend_op(b.alpha_op);
        ca.writeMask = ((b.write_mask & 1) ? MTLColorWriteMaskRed : 0) | ((b.write_mask & 2) ? MTLColorWriteMaskGreen : 0) | ((b.write_mask & 4) ? MTLColorWriteMaskBlue : 0) | ((b.write_mask & 8) ? MTLColorWriteMaskAlpha : 0);
    }
    if (desc.depth_format != Format::Unknown) {
        pd.depthAttachmentPixelFormat = pixel_format(desc.depth_format);
        if (desc.depth_format == Format::D32FloatS8) pd.stencilAttachmentPixelFormat = pd.depthAttachmentPixelFormat;
    }
    pd.rasterSampleCount = desc.samples;
    pd.alphaToCoverageEnabled = alpha_coverage_applies(desc);
    pd.inputPrimitiveTopology = desc.topology == PrimitiveTopology::PointList ? MTLPrimitiveTopologyClassPoint : desc.topology == PrimitiveTopology::LineList ? MTLPrimitiveTopologyClassLine : MTLPrimitiveTopologyClassTriangle;
    ArchiveLookup lookup(*this, key);
    pd.binaryArchives = lookup.archives;
    NSError* err = nil;
    pipeline_make_point();
    p.render = [device_ newRenderPipelineStateWithDescriptor:pd options:lookup.options reflection:nil error:&err];
    lookup.answered();
    bool retried = false;
    if (p.render == nil) {
        const CompileRetry retry = desc_.fail_on_archive_miss ? CompileRetry::None : compile_retry(error_text(err), true, gpu_validation_);
        if (retry != CompileRetry::None) {
            warn_retry("create_graphics_pipeline", desc.name, error_text(err), retry);
            pd.binaryArchives = nil;
            if (retry == CompileRetry::WithoutValidation) {
                pd.vertexFunction = vs->function_again();
                pd.fragmentFunction = fs != nullptr ? fs->function_again() : nil;
                pd.shaderValidation = MTLShaderValidationDisabled;
            }
            err = nil;
            p.render = [device_ newRenderPipelineStateWithDescriptor:pd options:MTLPipelineOptionNone reflection:nil error:&err];
            retried = true;
            if (p.render != nil) skip_archives(key);
        }
    }
    if (p.render == nil) {
        std::string msg = call_on("create_graphics_pipeline", desc.name) + ": newRenderPipelineState failed: ";
        msg += nserror_text(err);
        (void)fail(msg);
        return {};
    }
    if (!retried && lookup.miss) archive_pipeline({key, pd, nil});
    return finish();
}

PipelineHandle MetalDevice::make_compute_pipeline(const ComputePipelineDesc& desc) {
    CompiledObject counted(desc);
    if (!check(desc.compute != nullptr && desc.compute->stage() == ShaderStage::Compute, "create_compute_pipeline: compute shader missing or wrong stage")) return {};
    const std::uint64_t key = pipeline_key(desc), listed = listed_pipeline_key(desc);
    const auto* cs = static_cast<const MetalShader*>(desc.compute);
    if (const PipelineHandle ahead = take_ahead(listed, counted); ahead.valid()) return counted.made(complete_ahead(pipelines_, ahead, desc.name, cs->bindings()));
    MTLComputePipelineDescriptor* cd = [MTLComputePipelineDescriptor new];
    std::string refused;
    cd.computeFunction = cs->function(&refused);
    if (!refused.empty()) { (void)fail(refused); return {}; }
    if (!desc.name.empty()) @autoreleasepool { cd.label = ns(desc.name); }
    ArchiveLookup lookup(*this, key);
    cd.binaryArchives = lookup.archives;
    NSError* err = nil;
    MetalPipeline p;
    pipeline_make_point();
    p.compute = [device_ newComputePipelineStateWithDescriptor:cd options:lookup.options reflection:nil error:&err];
    lookup.answered();
    bool retried = false;
    if (p.compute == nil) {
        const CompileRetry retry = desc_.fail_on_archive_miss ? CompileRetry::None : compile_retry(error_text(err), true, gpu_validation_);
        if (retry != CompileRetry::None) {
            warn_retry("create_compute_pipeline", desc.name, error_text(err), retry);
            cd.binaryArchives = nil;
            if (retry == CompileRetry::WithoutValidation) {
                cd.computeFunction = cs->function_again();
                cd.shaderValidation = MTLShaderValidationDisabled;
            }
            err = nil;
            p.compute = [device_ newComputePipelineStateWithDescriptor:cd options:MTLPipelineOptionNone reflection:nil error:&err];
            retried = true;
            if (p.compute != nil) skip_archives(key);
        }
    }
    if (p.compute == nil) {
        std::string msg = call_on("create_compute_pipeline", desc.name) + ": newComputePipelineState failed: ";
        msg += nserror_text(err);
        (void)fail(msg);
        return {};
    }
    if (!retried && lookup.miss) archive_pipeline({key, nil, cd});
    p.is_compute = true;
    p.threadgroup = cs->threadgroup();
    p.cs = cs->slots();
    p.key = listed;
    p.name = std::string(desc.name);
    p.declared_buffers = declared_parameter_buffers(cs->bindings());
    p.declared_textures = declared_parameter_textures(cs->bindings());
    return counted.made(PipelineHandle{pipelines_.allocate(std::move(p))});
}

QueryPoolHandle MetalDevice::create_query_pool(std::uint32_t timestamps) {
    if (!check(timestamps > 0, "create_query_pool: zero timestamps")) return {};
    MetalQueryPool p;
    p.count = timestamps;
    p.written_words = (timestamps + 63u) / 64u;
    p.written = std::make_unique<std::atomic<std::uint64_t>[]>(p.written_words);
    p.vertex_written = std::make_unique<std::atomic<std::uint64_t>[]>(p.written_words);
    p.render_pair = std::make_unique<std::atomic<std::uint32_t>[]>(timestamps);
    for (std::uint32_t i = 0; i < p.written_words; ++i) {
        p.written[i].store(0, std::memory_order_relaxed);
        p.vertex_written[i].store(0, std::memory_order_relaxed);
    }
    for (std::uint32_t i = 0; i < timestamps; ++i) p.render_pair[i].store(kNoTimestamp, std::memory_order_relaxed);
    if (timestamp_set_ != nil) {
        std::unique_lock lock(timestamp_slab_mutex_);
        const bool pair_vertex = timestamps <= timestamp_slab_cap_ / 2u;
        const std::uint32_t alloc = pair_vertex ? timestamps * 2u : timestamps;
        p.slab_count = alloc;
        p.has_vertex_slots = pair_vertex;
        if (alloc <= timestamp_slab_cap_) {
            auto take_from = [&](std::uint32_t si) -> bool {
                MetalTimestampSlab& s = timestamp_slabs_[si];
                if (s.buffer == nil) return false;
                for (auto it = s.free.begin(); it != s.free.end(); ++it) {
                    if (it->count < alloc) continue;
                    p.buffer = s.buffer;
                    p.slab = si;
                    p.offset = it->offset;
                    p.min_gpu_ts = it->min_gpu_ts;
                    if (it->count == alloc) s.free.erase(it);
                    else { it->offset += alloc; it->count -= alloc; }
                    return true;
                }
                return false;
            };
            bool allocated = false;
            for (std::uint32_t si = 0; si < timestamp_slabs_.size() && !allocated; ++si) allocated = take_from(si);
            if (!allocated) {
                MTLCounterSampleBufferDescriptor* d = [MTLCounterSampleBufferDescriptor new];
                d.counterSet = timestamp_set_;
                d.storageMode = MTLStorageModeShared;
                d.label = @"jage timestamps";
                NSError* err = nil;
                id<MTLCounterSampleBuffer> buf = nil;
                std::uint32_t try_cap = timestamp_slab_cap_;
                while (buf == nil && try_cap >= alloc) {
                    err = nil;
                    d.sampleCount = try_cap;
                    buf = [device_ newCounterSampleBufferWithDescriptor:d error:&err];
                    if (buf != nil || try_cap == alloc) break;
                    try_cap = std::max(alloc, try_cap / 2u);
                }
                if (buf == nil) {
                    (void)fail("create_query_pool: newCounterSampleBufferWithDescriptor failed: " + nserror_text(err));
                } else {
                    const std::uint32_t cap = static_cast<std::uint32_t>(buf.sampleCount);
                    if (cap < timestamp_slab_cap_) timestamp_slab_cap_ = cap;
                    std::uint32_t si = kNoTimestampSlab;
                    for (std::uint32_t i = 0; i < timestamp_slabs_.size(); ++i) {
                        if (timestamp_slabs_[i].buffer == nil) { si = i; break; }
                    }
                    if (si == kNoTimestampSlab) {
                        si = static_cast<std::uint32_t>(timestamp_slabs_.size());
                        timestamp_slabs_.emplace_back();
                    }
                    MetalTimestampSlab& s = timestamp_slabs_[si];
                    s.buffer = buf;
                    s.capacity = cap;
                    s.free.clear();
                    if (cap > alloc) s.free.push_back(MetalTimestampFreeRange{alloc, cap - alloc, 0});
                    p.buffer = buf;
                    p.slab = si;
                    p.offset = 0;
                    p.min_gpu_ts = 0;
                }
            }
        } else {
            lock.unlock();
            p.has_vertex_slots = false;
            p.slab_count = timestamps;
            MTLCounterSampleBufferDescriptor* d = [MTLCounterSampleBufferDescriptor new];
            d.counterSet = timestamp_set_;
            d.sampleCount = timestamps;
            d.storageMode = MTLStorageModeShared;
            d.label = @"jage timestamps";
            NSError* err = nil;
            p.buffer = [device_ newCounterSampleBufferWithDescriptor:d error:&err];
            if (p.buffer == nil) (void)fail("create_query_pool: newCounterSampleBufferWithDescriptor failed: " + nserror_text(err));
        }
    }
    return QueryPoolHandle{pools_.allocate(std::move(p))};
}

void MetalDevice::release_timestamp_slice(std::uint32_t slab, std::uint32_t offset, std::uint32_t count) {
    if (slab == kNoTimestampSlab || count == 0) return;
    MTLTimestamp cpu_now = 0, gpu_now = 0;
    if (device_ != nil) [device_ sampleTimestamps:&cpu_now gpuTimestamp:&gpu_now];
    std::lock_guard lock(timestamp_slab_mutex_);
    if (slab >= timestamp_slabs_.size() || timestamp_slabs_[slab].buffer == nil) return;
    MetalTimestampSlab& s = timestamp_slabs_[slab];
    auto it = std::lower_bound(s.free.begin(), s.free.end(), offset, [](const MetalTimestampFreeRange& r, std::uint32_t off) { return r.offset < off; });
    it = s.free.insert(it, MetalTimestampFreeRange{offset, count, gpu_now});
    if (it + 1 != s.free.end() && it->offset + it->count == (it + 1)->offset) {
        it->count += (it + 1)->count;
        it->min_gpu_ts = std::max(it->min_gpu_ts, (it + 1)->min_gpu_ts);
        s.free.erase(it + 1);
    }
    if (it != s.free.begin() && (it - 1)->offset + (it - 1)->count == it->offset) {
        (it - 1)->count += it->count;
        (it - 1)->min_gpu_ts = std::max((it - 1)->min_gpu_ts, it->min_gpu_ts);
        s.free.erase(it);
    }
    if (s.free.size() == 1 && s.free[0].offset == 0 && s.free[0].count == s.capacity) {
        std::size_t live = 0;
        for (const MetalTimestampSlab& other : timestamp_slabs_) if (other.buffer != nil) ++live;
        if (live > 1) { s.buffer = nil; s.capacity = 0; s.free.clear(); }
    }
}

bool MetalDevice::resolve_timestamps(QueryPoolHandle pool, std::span<std::uint64_t> out_ns) {
    const MetalQueryPool* p = pools_.get(pool);
    if (!check(p != nullptr, "resolve_timestamps: pool is not alive")) return false;
    for (auto& v : out_ns) v = 0;
    if (p->buffer == nil) return false;
    const std::uint32_t n = static_cast<std::uint32_t>(std::min<std::size_t>(out_ns.size(), p->count));
    const std::uint32_t read_count = p->has_vertex_slots ? p->count + n : n;
    @autoreleasepool {  // the resolved samples are autoreleased
        NSData* data = [p->buffer resolveCounterRange:NSMakeRange(p->offset, read_count)];
        if (data == nil) return false;
        MTLTimestamp cpu1 = 0, gpu1 = 0;
        [device_ sampleTimestamps:&cpu1 gpuTimestamp:&gpu1];
        const double scale = gpu1 > gpu0_ ? static_cast<double>(cpu1 - cpu0_) / static_cast<double>(gpu1 - gpu0_) : 1.0;
        const auto* samples = static_cast<const MTLCounterResultTimestamp*>(data.bytes);
        const std::size_t have = data.length / sizeof(MTLCounterResultTimestamp);
        const auto decode = [&](std::size_t slot) noexcept -> std::uint64_t {
            if (slot >= have) return 0;
            const std::uint64_t ts = samples[slot].timestamp;
            if (ts == MTLCounterErrorValue || ts == 0 || (p->min_gpu_ts != 0 && ts <= p->min_gpu_ts)) return 0;
            const double ns_value = static_cast<double>(cpu0_) + (static_cast<double>(ts) - static_cast<double>(gpu0_)) * scale;
            return ns_value > 0 ? static_cast<std::uint64_t>(ns_value) : 0;
        };
        for (std::size_t i = 0; i < n && i < have; ++i) {
            out_ns[i] = p->was_written(static_cast<std::uint32_t>(i)) ? decode(i) : 0;
        }
        if (p->has_vertex_slots && p->render_pair) {
            for (std::uint32_t b = 0; b < n; ++b) {
                const std::uint32_t e = p->render_pair[b].load(std::memory_order_acquire);
                if (e == kNoTimestamp || e >= n || e == b) continue;
                const std::uint64_t fs0 = out_ns[b], fs1 = out_ns[e];
                const std::uint64_t vs0 = p->was_vertex_written(b) ? decode(static_cast<std::size_t>(p->count) + b) : 0;
                const std::uint64_t vs1 = p->was_vertex_written(e) ? decode(static_cast<std::size_t>(p->count) + e) : 0;
                const bool frag_ok = fs0 != 0 && fs1 >= fs0;
                const bool vert_ok = vs0 != 0 && vs1 >= vs0;
                if (frag_ok && vert_ok) {
                    const std::uint64_t own_ns = (vs1 <= fs0 || fs1 <= vs0) ? ((vs1 - vs0) + (fs1 - fs0)) : (std::max(vs1, fs1) - std::min(vs0, fs0));
                    out_ns[e] = std::max(vs1, fs1);  // up to the pass's end, so the run lies inside its command buffer's
                    out_ns[b] = out_ns[e] - own_ns;
                } else if (!frag_ok && vert_ok) {
                    out_ns[b] = vs0;
                    out_ns[e] = vs1;
                }
            }
        }
        return true;
    }
}

// Metal gave no command buffer: a counted GPU failure with its consequence, never a message to nil that throws.
void MetalDevice::no_command_buffer(int q, std::string_view consequence) {
    CommandBufferFailure failure;
    failure.label = "submit";
    failure.wall_ns = platform::wall_ns();
    failure.description = std::string("Metal returned no command buffer on the ") + kQueues[q] + " queue: " + std::string(consequence);
    const std::string text = failure_log_->record(failure);
    if (!text.empty()) core::emit(core::Severity::Error, "rhi", text);
}

void MetalDevice::drop_lists(std::span<CommandList* const> lists) {
    for (CommandList* l : lists) {
        auto* ml = static_cast<MetalCommandList*>(l);
        (void)ml->take_command_buffer();
        ml->clear_external_images();
    }
}

bool MetalDevice::try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& out) {
    JAGE_PROFILE_ZONE("submit", "rhi");
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        const int q = static_cast<int>(queue);
        if (!gpu_answers()) {
            // the copies of creates stay pending; the value is one that earlier work signals, so a wait on it returns
            std::lock_guard lock(submit_mutex_);
            refused_submits_.fetch_add(1, std::memory_order_acq_rel);
            for (int s = 0; s < 3; ++s) pending_wait_[q][s] = 0;
            drop_lists(lists);
            out = submitted_[q];
            return false;
        }
        const SubmitGate gate;
        std::lock_guard lock(submit_mutex_);
        flush_locked(gate.open);
        if (!gate.open) {
            // refused: the lists' buffers are dropped and the queue's value is signalled here, so every wait on it returns
            refused_submits_.fetch_add(1, std::memory_order_acq_rel);
            for (int s = 0; s < 3; ++s) pending_wait_[q][s] = 0;
            drop_lists(lists);
            out = ++submitted_[q];
            events_[q].signaledValue = out;
            return false;
        }
        if (metal_faults::take(metal_faults::g_drop_unsignalled)) {
            for (int s = 0; s < 3; ++s) pending_wait_[q][s] = 0;
            drop_lists(lists);
            CommandBufferFailure failure;
            failure.label = "submit";
            failure.wall_ns = platform::wall_ns();
            failure.description = metal_faults::g_drop_unsignalled_recovery.load(std::memory_order_acquire)
                                      ? "Caused GPU Hang Error (00000005:kIOGPUCommandBufferCallbackErrorInnocentVictim)"
                                      : "injected stopped queue: command buffer dropped without signalling";
            const std::string text = failure_log_->record(failure);
            if (!text.empty()) core::emit(core::Severity::Error, "rhi", text);
            out = ++submitted_[q];
            held_waits_->ended(q, out);  // no buffer will signal it: a wait for it runs into Metal's own limit
            return false;
        }
        // the graphics queue too: shaders read the batch's textures through the bindless tables, which Metal tracks no hazards for
        const bool batch_wait = newest_batch_ > batch_waited_[q];
        if (batch_wait) pending_wait_[q][0] = std::max(pending_wait_[q][0], newest_batch_);
        residency_commit();
        if (q == 0 && metal_faults::g_hold_next.exchange(false, std::memory_order_acq_rel)) {
            id<MTLSharedEvent> hold = [device_ newSharedEvent];
            id<MTLCommandBuffer> hold_cb = hold != nil ? [queues_[0] commandBuffer] : nil;
            if (hold_cb != nil) {
                hold_cb.label = @"jage test hold";
                [hold_cb encodeWaitForEvent:hold value:1];
                watch(hold_cb, true, false);
                [hold_cb commit];
                std::lock_guard held(metal_faults::g_hold_mutex);
                metal_faults::g_held.push_back(hold);
            }
        }
        for (int s = 0; s < 3; ++s) {
            if (pending_wait_[q][s] != 0) {
                id<MTLCommandBuffer> wait_cb = metal_faults::take(metal_faults::g_no_submit_buffers) ? nil : [queues_[q] commandBuffer];
                if (wait_cb != nil) {
                    wait_cb.label = [NSString stringWithFormat:@"jage wait %s for %s %llu", kQueues[q], kQueues[s], static_cast<unsigned long long>(pending_wait_[q][s])];
                    [wait_cb encodeWaitForEvent:events_[s] value:pending_wait_[q][s]];
                    watch(wait_cb, true, false);
                    // a wait on the GPU has five seconds, and Metal may take longer to schedule the buffer it waits for
                    if (pending_wait_[q][s] <= submitted_[s] && events_[s].signaledValue < pending_wait_[q][s]) {
                        [wait_cb enqueue];  // keeps its place in its queue
                        held_waits_->hold(s, pending_wait_[q][s], [wait_cb] { [wait_cb commit]; });
                    } else {
                        [wait_cb commit];
                    }
                    if (s == 0) batch_waited_[q] = std::max(batch_waited_[q], pending_wait_[q][0]);
                    if (s == 0 && batch_wait) metal_faults::g_batch_waits.fetch_add(1, std::memory_order_relaxed);
                } else {
                    no_command_buffer(q, "its lists run without the wait for another queue");
                }
                pending_wait_[q][s] = 0;
            }
        }
        id<MTLCommandBuffer> last = nil;
        std::vector<std::shared_ptr<MetalExternalImage>> last_images;
        for (CommandList* l : lists) {
            auto* ml = static_cast<MetalCommandList*>(l);
            if (!check(ml->queue() == queue, "submit: a list recorded for another queue")) {
                ml->clear_external_images();
                continue;
            }
            id<MTLCommandBuffer> cb = ml->take_command_buffer();
            std::vector<std::shared_ptr<MetalExternalImage>> imgs = ml->take_external_images();
            if (!check(cb != nil, "submit: list was not recorded")) continue;
            if (last != nil) {
                watch(last, true, true, -1, 0, metal_faults::ListFailure::None, std::move(last_images));
                [last commit];
            }
            last = cb;
            last_images = std::move(imgs);
            stats_.draws += ml->draws;
            stats_.dispatches += ml->dispatches;
            stats_.render_encoders += ml->render_encoders;
            stats_.compute_encoders += ml->compute_encoders;
            stats_.blit_encoders += ml->blit_encoders;
            ++stats_.command_lists;
        }
        if (last == nil) {
            last = metal_faults::take(metal_faults::g_no_submit_buffers) ? nil : [queues_[q] commandBuffer];
            if (last == nil) {
                // the value before this submit is the newest one a buffer signals: a wait on it returns
                no_command_buffer(q, "nothing was submitted");
                out = submitted_[q];
                return false;
            }
            last.label = @"jage signal";
        }
        const std::uint64_t value = ++submitted_[q];
        const metal_faults::ListFailure injected = metal_faults::take_list_failure(guard_->over());
        if (injected == metal_faults::ListFailure::None) [last encodeSignalEvent:events_[q] value:value];
        watch(last, true, true, q, value, injected, std::move(last_images));
        release_waits_with(last, watch_id_, q, value);
        [last commit];
        out = value;
        return true;
    }
}

// A resource's dealloc autoreleases its device on the calling thread, which may drain no pool.
void MetalDevice::release_deferred(const Deferred& d) {
    @autoreleasepool { release_native(d); }
}

void MetalDevice::release_native(const Deferred& d) {
    switch (d.kind) {
        case Deferred::Buffer: {
            // the slot is retired; the item still holds the native object until recycle
            std::uint32_t idx = kInvalidBindless;
            id<MTLBuffer> buf = nil;
            buffers_.recycle_with(d.handle, [&](MetalBuffer& b) {
                if (b.buffer != nil) account_buffer_retired(b.allocated_bytes);
                idx = b.bindless;
                buf = b.buffer;
            });
            if (idx != kInvalidBindless) { buffers_idx_.release(idx); if (buf != nil) residency_remove(buf); }
            break;
        }
        case Deferred::Texture: {
            std::uint32_t idx = kInvalidBindless;
            id<MTLTexture> tex = nil;
            textures_.recycle_with(d.handle, [&](MetalTexture& t) {
                if (!t.external && t.texture != nil) account_texture_retired(t.allocated_bytes);
                idx = t.bindless;
                tex = t.external ? nil : t.texture;
            });
            if (idx != kInvalidBindless) { textures_idx_.release(idx); if (tex != nil) residency_remove(tex); }
            break;
        }
        case Deferred::Sampler: {
            std::uint32_t idx = kInvalidBindless;
            samplers_.recycle_with(d.handle, [&](MetalSampler& s) { idx = s.bindless; });
            samplers_idx_.release(idx);
            break;
        }
        case Deferred::Pipeline: pipelines_.recycle(d.handle); break;
        case Deferred::QueryPool: {
            std::uint32_t slab = kNoTimestampSlab, offset = 0, count = 0;
            pools_.recycle_with(d.handle, [&](MetalQueryPool& p) { slab = p.slab; offset = p.offset; count = p.slab_count != 0 ? p.slab_count : p.count; });
            release_timestamp_slice(slab, offset, count);
            break;
        }
        case Deferred::Backend: break;
    }
}

static DisplayCaps metal_display(CAMetalLayer* layer) {
    DisplayCaps caps;
#if JAGE_OS_MACOS
    id delegate = layer.delegate;
    NSScreen* screen = [delegate isKindOfClass:NSView.class] ? static_cast<NSView*>(delegate).window.screen : nil;
    if (screen != nil && screen.maximumPotentialExtendedDynamicRangeColorComponentValue > 1.0) {
        caps.scrgb = true;
        caps.headroom = static_cast<float>(screen.maximumExtendedDynamicRangeColorComponentValue);
    }
#else
    (void)layer;
#endif
    return caps;
}

SwapchainOutput MetalDevice::swapchain_output(SwapchainHandle h) const {
    const MetalSwapchain* sc = swapchains_.get(h);
    if (sc == nullptr || sc->layer == nil) return {};
    return {metal_display(sc->layer), sc->desc.output};
}

SwapchainHandle MetalDevice::create_swapchain(const SwapchainDesc& desc) {
    if (desc.surface.sink != nullptr) return create_sink_swapchain(desc);
    auto* layer = (__bridge CAMetalLayer*)desc.surface.layer_or_hwnd;
    if (!check(layer != nil, "create_swapchain: the surface is not a CAMetalLayer")) return {};
    layer.device = device_;
    SwapchainDesc actual = desc;
    actual.output = metal_display(layer).choose(desc.output);
#if JAGE_OS_MACOS
    if (actual.output == OutputMode::ScRGB) {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
        if (space != nullptr) {
            actual.format = Format::RGBA16Float;
            layer.colorspace = space;
            CGColorSpaceRelease(space);
            layer.wantsExtendedDynamicRangeContent = YES;
        } else actual.output = OutputMode::SDR;
    }
    if (actual.output == OutputMode::SDR && layer.wantsExtendedDynamicRangeContent) {
        layer.wantsExtendedDynamicRangeContent = NO;
        layer.colorspace = nullptr;
    }
#endif
    layer.pixelFormat = pixel_format(actual.format);
    layer.framebufferOnly = NO;
#if JAGE_OS_MACOS
    layer.displaySyncEnabled = desc.vsync_count > 0;
#endif
    layer.maximumDrawableCount = std::clamp<NSUInteger>(desc.images, 2, 3);
    if (desc.width > 0 && desc.height > 0) layer.drawableSize = CGSizeMake(desc.width, desc.height);
    MetalSwapchain sc;
    sc.layer = layer;
    sc.desc = actual;
    MetalTexture t;
    t.desc.width = std::max(1u, desc.width);
    t.desc.height = std::max(1u, desc.height);
    t.desc.format = actual.format;
    t.desc.usage = TextureUsage::RenderTarget | TextureUsage::CopySource;
    t.name = "swapchain";
    t.desc.name = t.name;
    t.external = true;
    sc.image = TextureHandle{textures_.allocate(std::move(t))};
    return SwapchainHandle{swapchains_.allocate(std::move(sc))};
}
void MetalDevice::resize_swapchain(SwapchainHandle h, std::uint32_t width, std::uint32_t height) {
    MetalSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "resize_swapchain: not alive")) return;
    sc->desc.width = width;
    sc->desc.height = height;
    sc->layer.drawableSize = CGSizeMake(width, height);
    if (MetalTexture* t = textures_.get(sc->image)) { t->desc.width = std::max(1u, width); t->desc.height = std::max(1u, height); }
}
void MetalDevice::set_vsync_count(SwapchainHandle h, std::uint32_t count) {
    MetalSwapchain* sc = swapchains_.get(h);
    if (!check(sc != nullptr, "set_vsync_count: not alive")) return;
    sc->desc.vsync_count = std::min(count, 4u);
#if JAGE_OS_MACOS
    sc->layer.displaySyncEnabled = sc->desc.vsync_count > 0;
#endif
}
std::uint32_t MetalDevice::vsync_count(SwapchainHandle h) const noexcept {
    const MetalSwapchain* sc = swapchains_.get(h);
    return sc != nullptr ? sc->desc.vsync_count : 1;
}
void MetalDevice::destroy_swapchain(SwapchainHandle h) {
    MetalSwapchain* sc = swapchains_.retire(h);
    if (!check(sc != nullptr, "destroy_swapchain: not alive")) return;
    if (sc->sink != nullptr) {
        drop_sink_image(*sc);
        // every frame the GPU still draws reaches the sink first; the wait gives up only after 3 s without one finishing
        MetalSinkFlight& f = *sc->sink_flight;
        std::uint64_t seen = 0;
        constexpr std::int64_t kPollMs = 1;
        platform::StallClock idle(platform::awake_ns(), kPollMs * 1'000'000);
        for (;;) {
            {
                std::lock_guard lock(f.mutex);
                if (f.in_flight == 0) break;
                const auto still_ns = idle.sample(platform::awake_ns(), f.finished != seen);
                seen = f.finished;
                if (still_ns > 3'000'000'000) {
                    f.detached = true;  // the late handlers release their buffers without the sink
                    core::emit(core::Severity::Error, "rhi", "destroy_swapchain: " + std::to_string(f.in_flight) + " frame sink presents made no progress in 3 s; they are dropped");
                    static_cast<void>(new std::shared_ptr<MetalSinkFlight>(sc->sink_flight));  // kept for those handlers
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
        }
        CVMetalTextureCacheFlush(sc->sink_cache, 0);
        CFRelease(sc->sink_cache);
        sc->sink_cache = nullptr;
        sc->sink = nullptr;
    }
    if (textures_.retire(sc->image) != nullptr) defer(Deferred{Deferred::Texture, sc->image});
    swapchains_.recycle(h);
}
TextureHandle MetalDevice::acquire_image(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("acquire_image", "rhi");
    @autoreleasepool {  // the drawable is autoreleased: one a caller's thread kept held a kernel shared event for every frame of a window
        MetalSwapchain* sc = swapchains_.get(h);
        if (!check(sc != nullptr, "acquire_image: swapchain is not alive")) return {};
        if (sc->sink != nullptr) return acquire_sink_image(*sc);
#if JAGE_OS_IOS
        const std::int64_t traced = platform::ios::trace_next_drawable((__bridge const void*)sc->layer, static_cast<int>(live_drawables_->load(std::memory_order_acquire)));
#endif
        sc->drawable = [sc->layer nextDrawable];
#if JAGE_OS_IOS
        if (traced >= 0) platform::ios::trace_got_drawable(traced);
        sc->traced = sc->drawable != nil ? traced : -1;
#endif
        if (sc->drawable == nil) return {};
        objc_setAssociatedObject(sc->drawable, &kDrawableCountKey, [[JageDrawableCount alloc] initWithCount:live_drawables_], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        // the simulator SDK's MTLDrawable has no presented handler, so its drawables report nothing (manual 04, "Pacing trace")
#if JAGE_OS_IOS && !TARGET_OS_SIMULATOR
        // the window's frame pacing starts no frame while the one two back still waits for the screen (manual 04)
        if (const bool paced = platform::ios::note_drawable_taken((__bridge const void*)sc->layer); paced || traced >= 0)
            [sc->drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                const auto at = static_cast<double>(shown.presentedTime);
                if (paced) platform::ios::note_drawable_presented(at);
                if (traced >= 0) platform::ios::trace_presented(traced, at);
            }];
#endif
        if (MetalTexture* t = textures_.get(sc->image)) {
            t->texture = sc->drawable.texture;
            t->desc.width = static_cast<std::uint32_t>(t->texture.width);
            t->desc.height = static_cast<std::uint32_t>(t->texture.height);
        }
        return sc->image;
    }
}
#if JAGE_OS_MACOS
void MetalDevice::present_timed(SwapchainHandle h, DisplayTime stamp, std::int64_t) {
    @autoreleasepool {
        if (MetalSwapchain* sc = swapchains_.get(h); stamp && sc != nullptr && sc->drawable != nil) {
            [sc->drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                const double at = shown.presentedTime;
                if (at > 0) {
                    const double age = CACurrentMediaTime() - at;
                    stamp->store(platform::monotonic_ns() - static_cast<std::int64_t>(age * 1e9), std::memory_order_relaxed);
                }
            }];
        }
    }
    present(h);
}
#endif
void MetalDevice::present(SwapchainHandle h) {
    JAGE_PROFILE_ZONE("present", "rhi");
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        MetalSwapchain* sc = swapchains_.get(h);
        if (sc != nullptr && sc->sink != nullptr) {
            present_sink(*sc);
            return;
        }
        if (!check(sc != nullptr && sc->drawable != nil, "present: nothing acquired")) return;
        const SubmitGate gate;
        if (!gate.open || !gpu_answers()) {
            sc->drawable = nil;
            if (MetalTexture* t = textures_.get(sc->image)) t->texture = nil;
            return;
        }
        id<MTLCommandBuffer> cb = [queues_[0] commandBuffer];
        cb.label = @"jage present";
        // the simulator's Metal has no presentDrawable:afterMinimumDuration:, so it presents every frame
#if !TARGET_OS_SIMULATOR
        if (sc->desc.vsync_count > 1) {
            // Metal has no sync interval: a drawable waits for the multiple of the refresh period instead
#if JAGE_OS_MACOS
            id delegate = sc->layer.delegate;
            NSScreen* screen = [delegate isKindOfClass:NSView.class] ? static_cast<NSView*>(delegate).window.screen : nil;
            if (screen == nil) screen = NSScreen.mainScreen;
            const double hz = screen != nil && screen.maximumFramesPerSecond > 0 ? static_cast<double>(screen.maximumFramesPerSecond) : 60.0;
#else
            // UIKit belongs to the main thread: its screen's rate as the platform layer read it there
            const double hz = platform::ios::display_max_hz();
#endif
            [cb presentDrawable:sc->drawable afterMinimumDuration:static_cast<double>(sc->desc.vsync_count) / hz];
        } else
#endif
        {
            [cb presentDrawable:sc->drawable];
        }
        watch(cb, false);  // it ends with the display: wait_idle does not wait for it
        [cb commit];
#if JAGE_OS_IOS
        if (sc->traced >= 0) platform::ios::trace_commit(std::exchange(sc->traced, -1));
#endif
        sc->drawable = nil;
        if (MetalTexture* t = textures_.get(sc->image)) t->texture = nil;
    }
}

// A frame sink's swapchain: the sink's pixel buffers as render targets, handed back once the GPU drew them (manual 08, "Frame sinks").
SwapchainHandle MetalDevice::create_sink_swapchain(const SwapchainDesc& desc) {
    if (!check(desc.width > 0 && desc.height > 0, "create_swapchain: a frame sink's swapchain needs its size")) return {};
    CVMetalTextureCacheRef cache = nullptr;
    @autoreleasepool {
        NSDictionary* attributes = @{(__bridge NSString*)kCVMetalTextureUsage: @(MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead)};
        if (CVMetalTextureCacheCreate(kCFAllocatorDefault, (__bridge CFDictionaryRef)attributes, device_, nullptr, &cache) != kCVReturnSuccess) cache = nullptr;
    }
    if (!check(cache != nullptr, "create_swapchain: no CVMetalTextureCache for the frame sink")) return {};
    MetalSwapchain sc;
    sc.desc = desc;
    sc.desc.format = Format::BGRA8Unorm;
    sc.sink = desc.surface.sink;
    sc.sink_cache = cache;
    sc.sink_flight = std::make_shared<MetalSinkFlight>();
    MetalTexture t;
    t.desc.width = desc.width;
    t.desc.height = desc.height;
    t.desc.format = Format::BGRA8Unorm;
    t.desc.usage = TextureUsage::RenderTarget;
    t.name = "frame-sink";
    t.desc.name = t.name;
    t.external = true;
    sc.image = TextureHandle{textures_.allocate(std::move(t))};
    return SwapchainHandle{swapchains_.allocate(std::move(sc))};
}
TextureHandle MetalDevice::acquire_sink_image(MetalSwapchain& sc) {
    drop_sink_image(sc);  // acquired and never presented
    CVMetalTextureCacheFlush(sc.sink_cache, 0);
    void* image = sc.sink->acquire();
    if (image == nullptr) return {};
    auto pb = static_cast<CVPixelBufferRef>(image);
    const std::size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
    CVMetalTextureRef ref = nullptr;
    if (CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA ||
        CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, sc.sink_cache, pb, nullptr, MTLPixelFormatBGRA8Unorm, w, h, 0, &ref) != kCVReturnSuccess || ref == nullptr) {
        sc.sink->discard(image);
        (void)fail("acquire_image: the frame sink's image is no IOSurface-backed 32BGRA pixel buffer");
        return {};
    }
    sc.sink_image = image;
    sc.sink_texture = ref;
    sc.sink_time = -1;
    if (MetalTexture* t = textures_.get(sc.image)) {
        t->texture = CVMetalTextureGetTexture(ref);
        t->desc.width = static_cast<std::uint32_t>(w);
        t->desc.height = static_cast<std::uint32_t>(h);
    }
    return sc.image;
}
void MetalDevice::drop_sink_image(MetalSwapchain& sc) {
    if (sc.sink_image == nullptr) return;
    if (MetalTexture* t = textures_.get(sc.image)) t->texture = nil;
    CFRelease(std::exchange(sc.sink_texture, nullptr));
    sc.sink->discard(std::exchange(sc.sink_image, nullptr));
}
void MetalDevice::present_sink(MetalSwapchain& sc) {
    if (!check(sc.sink_image != nullptr, "present: nothing acquired")) return;
    void* image = std::exchange(sc.sink_image, nullptr);
    CVMetalTextureRef ref = std::exchange(sc.sink_texture, nullptr);
    if (MetalTexture* t = textures_.get(sc.image)) t->texture = nil;
    platform::FrameSink* sink = sc.sink;
    const SubmitGate gate;
    if (!gate.open || !gpu_answers()) {
        CFRelease(ref);
        sink->discard(image);
        return;
    }
    // the queue runs its command buffers in order: this one ends after the frame's drawing into the image
    id<MTLCommandBuffer> cb = [queues_[0] commandBuffer];
    if (cb == nil) {
        CFRelease(ref);
        sink->discard(image);
        (void)fail("present: the queue gave no command buffer for the frame sink");
        return;
    }
    cb.label = @"jage present sink";
    MetalSinkFlight* flight = sc.sink_flight.get();
    const std::int64_t time = sc.sink_time;
    {
        std::lock_guard lock(flight->mutex);
        ++flight->in_flight;
    }
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        CFRelease(ref);
        std::lock_guard lock(flight->mutex);
        if (flight->detached) CFRelease(image);
        else if (done.status == MTLCommandBufferStatusCompleted) sink->present(image, time);
        else sink->discard(image);
        --flight->in_flight;
        ++flight->finished;
    }];
    watch(cb, true, false);
    [cb commit];
}
bool MetalDevice::set_present_time(SwapchainHandle h, std::int64_t ns) {
    MetalSwapchain* sc = swapchains_.get(h);
    if (sc == nullptr || sc->sink == nullptr || sc->sink_image == nullptr) return false;
    sc->sink_time = ns;
    return true;
}

// The device's own archive, and the key lists of the directory's: no archive is read here, so a start pays for the archives it uses.
void MetalDevice::load_pipeline_archives() {
    own_ = new_own_archive();
    char build[64] = {};
    std::size_t length = sizeof build - 1;
    if (sysctlbyname("kern.osversion", build, &length, nullptr, 0) != 0) build[0] = '\0';
    identity_ = pipeline_device_identity("metal", caps_.device_name, std::string("system ") + build);
    std::uint32_t ignored = 0;
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    for (PipelineArchiveEntry& f : list_pipeline_archives(cache_dir_, ".metallib", identity_, ignored)) {
        for (const std::uint64_t k : f.keys) loaded_keys_.emplace(k, listed_.size());
        listed_.push_back(ListedArchive{std::move(f)});
    }
    cache_stats_.ignored.store(ignored, std::memory_order_relaxed);
}

// Metal never repacks a loaded archive; one that does not load is reported and removed. A pipeline is looked up in the one archive
// whose key list names it, a miss in the own: with every archive in the list a validated process aborted on two loaded ones (manual 08).
bool MetalDevice::load_listed_archive(std::size_t index) {
    static std::atomic<std::uint64_t> g_load_seq{0};
    ListedArchive& listed = listed_[index];
    if (listed.state != ListedArchive::Listed) return listed.state == ListedArchive::Loaded;
    const PipelineArchiveEntry& f = listed.file;
    // its pipelines compile again and the own archive takes them
    const auto refuse = [&](bool counted) {
        listed.state = ListedArchive::Refused;
        for (const std::uint64_t k : f.keys)
            if (const auto it = loaded_keys_.find(k); it != loaded_keys_.end() && it->second == index) loaded_keys_.erase(it);
        if (counted) cache_stats_.ignored.fetch_add(1, std::memory_order_relaxed);
        return false;
    };
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    const std::string path = platform::join(cache_dir_, f.name);
    const std::uint64_t seq = g_load_seq.fetch_add(1, std::memory_order_relaxed);
    const std::string priv = platform::join(cache_dir_, ".tmp-load-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(seq) + "-" + f.stem + ".metallib");
    const std::uint8_t fault = metal_faults::g_unlink_archive_on_load.exchange(0, std::memory_order_acq_rel);
    if (fault == 1u) (void)platform::remove_file(path);
    std::vector<std::uint8_t> bytes;
    bool have_priv = false;
    // Clone recent archives into a private inode so unlinking the shared path cannot race Metal's URL lookup.
    if (platform::wall_ns() - f.modified_ns <= kStalePipelineTempNs / 2) {
        if (::clonefile(path.c_str(), priv.c_str(), CLONE_NOFOLLOW) == 0) {
            (void)::utimensat(AT_FDCWD, priv.c_str(), nullptr, 0);
            have_priv = true;
        } else if (errno == ENOENT) {
            return refuse(false);  // pruned by another process in between
        }
    }
    if (!have_priv) {
        if (!platform::read_file(path, bytes)) return refuse(false);  // pruned by another process in between
        if (!platform::write_file(priv, bytes)) {
            core::emit(core::Severity::Warning, "rhi", "pipeline cache: could not stage private copy for " + f.name + "; skipped");
            return refuse(true);
        }
    }
    struct UnlinkPrivate {
        std::string file;
        void release() {
            if (!file.empty()) {
                (void)platform::remove_file(file);
                file.clear();
            }
        }
        ~UnlinkPrivate() { release(); }
    } unlink_priv{priv};
    if (fault == 2u) (void)platform::remove_file(path);
    if (bytes.empty() && !platform::read_file(priv, bytes)) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: could not read staged private archive for " + f.name + "; skipped");
        return refuse(true);
    }
    // replaced since its key list was read: the next start takes it
    if (!pipeline_archive_matches(f, bytes)) return refuse(true);
    MTLBinaryArchiveDescriptor* ad = [MTLBinaryArchiveDescriptor new];
    ad.url = [NSURL fileURLWithPath:ns(priv)];
    NSError* err = nil;
    id<MTLBinaryArchive> a = [device_ newBinaryArchiveWithDescriptor:ad error:&err];
    unlink_priv.release();
    if (a == nil) {
        if (!platform::exists(path)) return refuse(false);  // pruned by another process after it was staged
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + f.name + " could not be loaded: " + nserror_text(err) + "; removed, its pipelines compile again");
        (void)platform::remove_file(path);
        return refuse(true);
    }
    listed.archive = a;
    listed.loaded_index = add_loaded_archive(f.name, f.keys.size());
    listed.state = ListedArchive::Loaded;
    return true;
}

void MetalDevice::pipeline_cache_flush() { flush_pipeline_cache(true); }

std::shared_ptr<MetalDevice::OwnArchive> MetalDevice::new_own_archive() {
    NSError* err = nil;
    id<MTLBinaryArchive> archive = [device_ newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    if (archive == nil) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: newBinaryArchive failed: " + nserror_text(err) + "; this device stores no pipelines");
        return nullptr;
    }
    auto own = std::make_shared<OwnArchive>();
    own->archive = archive;
    own->name = new_pipeline_archive_name(cache_dir_, ".metallib");
    return own;
}

// Under cache_mutex_.
void MetalDevice::add_pipeline(const ArchiveAdd& add) {
    if (own_ == nullptr) return;
    NSError* err = nil;
    bool added = false;
    if (add.render != nil) {
        add.render.binaryArchives = @[own_->archive];
        added = add_to_archive([&] { return [own_->archive addRenderPipelineFunctionsWithDescriptor:add.render error:&err] == YES; });
    } else {
        add.compute.binaryArchives = @[own_->archive];
        added = add_to_archive([&] { return [own_->archive addComputePipelineFunctionsWithDescriptor:add.compute error:&err] == YES; });
    }
    if (added) own_->keys.insert(add.key);
    else core::emit(core::Severity::Warning, "rhi", std::string("pipeline cache: ") + (add.render != nil ? "addRenderPipelineFunctions" : "addComputePipelineFunctions") + " failed: " + nserror_text(err) + "; the pipeline compiles again in the next process");
}

// Writes an archive nothing uses any more, then looks its pipelines up in it; false: its write failed.
bool MetalDevice::store_archive(OwnArchive& done) {
    const platform::EngineRootAccess own_folder(platform::EngineRoot::Pipelines, cache_dir_, platform::EngineFolderOnly{});
    const std::string path = platform::join(cache_dir_, done.name + ".metallib");
    const std::string tmp = platform::temp_sibling(path) + ".metallib";
    NSError* err = nil;
    bool serialized = false;
    {
        const metal_cache::GpuArchiverWindow window(bundle_cache_dir_);
        pipeline_store_point();
        serialized = [done.archive serializeToURL:[NSURL fileURLWithPath:ns(tmp)] error:&err];
        if (window.locked()) {
            window.take_made(archive_folders_);
            metal_cache::remove_gpuarchiver_folders(window.dir(), archive_folders_);
        }
    }
    std::vector<std::uint8_t> bytes;
    if (!serialized || !platform::read_file(tmp, bytes)) {
        (void)platform::remove_file(tmp);
        core::emit(core::Severity::Warning, "rhi", std::string("pipeline cache: the binary archive could not be written: ") + (err != nil ? nserror_text(err) : std::string("the written file does not read back")));
        return false;
    }
    // the archive first, then its stamped key list, so a reader never sees keys without their archive
    if (!platform::replace_file(tmp, path) || !platform::write_text(platform::join(cache_dir_, done.name + ".keys"), stamped_pipeline_keys(bytes, done.keys, identity_))) {
        core::emit(core::Severity::Warning, "rhi", "pipeline cache: " + done.name + " could not be stored");
        return false;
    }
    cache_stats_.stored.fetch_add(static_cast<std::uint32_t>(done.keys.size()), std::memory_order_relaxed);
    cache_stats_.evicted.fetch_add(prune_pipeline_archives(cache_dir_, done.name, ".metallib"), std::memory_order_relaxed);
    ListedArchive stored;
    stored.file.name = done.name + ".metallib";
    stored.file.stem = done.name;
    stored.file.size = bytes.size();
    stored.file.keys = std::move(done.keys);
    stored.archive = done.archive;
    stored.state = ListedArchive::Loaded;
    stored.own = true;
    const std::lock_guard lock(cache_mutex_);
    for (const std::uint64_t k : stored.file.keys) loaded_keys_.emplace(k, listed_.size());
    listed_.push_back(std::move(stored));
    return true;
}

// Apple does not document an archive as usable while it is written: a flush takes it out of use first and a new one takes the misses.
void MetalDevice::flush_pipeline_cache(bool rotate) {
    const std::lock_guard flushing(flush_mutex_);
    touch_used_archives();
    std::vector<std::shared_ptr<OwnArchive>> done;
    {
        std::unique_lock lock(cache_mutex_);
        done.swap(unstored_);
        if (own_ != nullptr && !own_->keys.empty()) {
            done.push_back(std::move(own_));
            own_ = rotate ? new_own_archive() : nullptr;
        }
        if (done.empty()) return;
        storing_ = true;
        makes_answered_.wait(lock, [&] { return std::ranges::all_of(done, [](const std::shared_ptr<OwnArchive>& a) { return a->makes == 0; }); });
    }
    std::vector<std::shared_ptr<OwnArchive>> failed;
    for (std::shared_ptr<OwnArchive>& a : done)
        if (!store_archive(*a)) failed.push_back(std::move(a));
    // the misses of the time it wrote, one at a time so that a create gets in between
    for (bool more = true; more;) {
        const std::lock_guard lock(cache_mutex_);
        more = !adds_.empty();
        if (more) {
            add_pipeline(adds_.front());
            adds_.pop_front();
        } else {
            storing_ = false;
            unstored_ = std::move(failed);
        }
    }
}

// ---- Command list ----

void MetalCommandList::set_name(std::string_view name) {
    if (name_ == name) return;
    name_.assign(name.data(), name.size());
    if (recording_ && cb_ != nil) {
        @autoreleasepool { cb_.label = name_.empty() ? nil : ns(name_); }
    }
}
void MetalCommandList::begin() {
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        cb_ = [device_.queues_[static_cast<int>(queue_)] commandBufferWithDescriptor:device_.command_buffer_descriptor_];
        if (!name_.empty()) cb_.label = ns(name_);
        recording_ = true;
        draws = dispatches = 0;
        render_encoders = compute_encoders = blit_encoders = 0;
        markers_ = 0;
        pipeline_ = nullptr;
        param_buffers_.reset();
        pass_layout_ = {};
        external_images_.clear();
        window_textures_ = window_buffers_ = 0;
        render_ = nil; compute_ = nil; blit_ = nil;
    }
}
void MetalCommandList::end() {
    (void)device_.chk(recording_, "end: list is not recording");
    (void)device_.chk(render_ == nil && compute_ == nil, "end: a pass is still open");
    (void)device_.chk(markers_ == 0, "end: unbalanced markers");
    close_blit();
    pending_uses_.clear();  // a use no pass took holds its resource until the list records again
    recording_ = false;
}
void MetalCommandList::push_marker(std::string_view name) {
    ++markers_;
    @autoreleasepool {
        NSString* s = ns(name);
        if (render_ != nil) [render_ pushDebugGroup:s];
        else if (compute_ != nil) [compute_ pushDebugGroup:s];
        else if (blit_ != nil) [blit_ pushDebugGroup:s];
        else [cb_ pushDebugGroup:s];
    }
}
void MetalCommandList::pop_marker() {
    if (!device_.chk(markers_ > 0, "pop_marker without push")) return;
    --markers_;
    if (render_ != nil) [render_ popDebugGroup];
    else if (compute_ != nil) [compute_ popDebugGroup];
    else if (blit_ != nil) [blit_ popDebugGroup];
    else [cb_ popDebugGroup];
}
id<MTLBlitCommandEncoder> MetalCommandList::blit() {
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        if (blit_ == nil) { blit_ = [cb_ blitCommandEncoder]; ++blit_encoders; }
        return blit_;
    }
}
void MetalCommandList::close_blit() {
    if (blit_ != nil) @autoreleasepool { [blit_ endEncoding]; blit_ = nil; }
}
void MetalCommandList::begin_render_pass(const RenderPassDesc& desc) {
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        if (!device_.chk(recording_ && render_ == nil && compute_ == nil, "begin_render_pass: not recording or a pass is open")) return;
        if (!device_.chk(desc.color_count <= kMaxColorTargets, "begin_render_pass: too many color targets")) return;
        close_blit();
        MTLRenderPassDescriptor* rp = [MTLRenderPassDescriptor renderPassDescriptor];
        ExternalPassLayout layout;
        layout.color_count = desc.color_count;
        std::uint32_t w = 0, h = 0;
        for (std::uint32_t i = 0; i < desc.color_count; ++i) {
            const MetalTexture* t = device_.textures_.get(desc.colors[i].texture);
            if (!device_.chk(t != nullptr && t->texture != nil, "begin_render_pass: color attachment is not alive")) return;
            if (!device_.chk(transient_attachment_valid(t->desc.usage, desc.colors[i].load, desc.colors[i].store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
            layout.colors[i] = t->desc.format;
            if (i == 0) layout.samples = std::max(1u, t->desc.samples);
            rp.colorAttachments[i].texture = t->texture;
            rp.colorAttachments[i].level = desc.colors[i].mip;
            rp.colorAttachments[i].slice = desc.colors[i].layer;
            rp.colorAttachments[i].loadAction = load_action(desc.colors[i].load);
            rp.colorAttachments[i].storeAction = store_action(desc.colors[i].store);
            if (desc.colors[i].resolve.valid()) {
                const MetalTexture* r = device_.textures_.get(desc.colors[i].resolve);
                if (!device_.chk(r != nullptr && r->texture != nil, "begin_render_pass: resolve attachment is not alive")) return;
                rp.colorAttachments[i].resolveTexture = r->texture;
                rp.colorAttachments[i].storeAction = desc.colors[i].store == StoreOp::Store ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
            }
            const float* c = desc.colors[i].clear;
            rp.colorAttachments[i].clearColor = MTLClearColorMake(static_cast<double>(c[0]), static_cast<double>(c[1]), static_cast<double>(c[2]), static_cast<double>(c[3]));
            w = static_cast<std::uint32_t>(t->texture.width >> desc.colors[i].mip);
            h = static_cast<std::uint32_t>(t->texture.height >> desc.colors[i].mip);
        }
        if (desc.depth.texture.valid()) {
            const MetalTexture* t = device_.textures_.get(desc.depth.texture);
            if (!device_.chk(t != nullptr, "begin_render_pass: depth attachment is not alive")) return;
            if (!device_.chk(transient_attachment_valid(t->desc.usage, desc.depth.load, desc.depth.store), "begin_render_pass: a Transient attachment is neither loaded nor stored")) return;
            layout.depth = t->desc.format;
            if (desc.color_count == 0) layout.samples = std::max(1u, t->desc.samples);
            rp.depthAttachment.texture = t->texture;
            rp.depthAttachment.loadAction = load_action(desc.depth.load);
            rp.depthAttachment.storeAction = store_action(desc.depth.store);
            rp.depthAttachment.clearDepth = static_cast<double>(desc.depth.clear_depth);
            if (desc.depth.resolve.valid()) {
                const MetalTexture* r = device_.textures_.get(desc.depth.resolve);
                if (!device_.chk(device_.caps_.depth_resolve_farthest && r != nullptr && r->texture != nil && t->desc.samples > 1 && r->desc.samples == 1 && r->desc.format == t->desc.format, "begin_render_pass: the depth resolve needs the capability, a multisampled depth attachment and a live single-sample target of its format")) return;
                rp.depthAttachment.resolveTexture = r->texture;
                rp.depthAttachment.depthResolveFilter = MTLMultisampleDepthResolveFilterMax;
                rp.depthAttachment.storeAction = desc.depth.store == StoreOp::Store ? MTLStoreActionStoreAndMultisampleResolve : MTLStoreActionMultisampleResolve;
            }
            if (t->desc.format == Format::D32FloatS8) {
                layout.stencil = t->desc.format;
                rp.stencilAttachment.texture = t->texture;
                rp.stencilAttachment.loadAction = load_action(desc.depth.load);
                rp.stencilAttachment.storeAction = store_action(desc.depth.store);
                rp.stencilAttachment.clearStencil = desc.depth.clear_stencil;
            }
            w = static_cast<std::uint32_t>(t->texture.width);
            h = static_cast<std::uint32_t>(t->texture.height);
        }
        if (desc.color_count == 0 && !desc.depth.texture.valid()) {
            if (!device_.chk(false, "begin_render_pass: no attachments")) return;
        }
        if (desc.timestamps.valid()) {
            const MetalQueryPool* p = device_.pools_.get(desc.timestamps);
            if (p != nullptr && p->buffer != nil) {
                const bool begin_ok = device_.chk(desc.timestamp_begin == kNoTimestamp || desc.timestamp_begin < p->count, "begin_render_pass: timestamp_begin out of range");
                const bool end_ok = device_.chk(desc.timestamp_end == kNoTimestamp || desc.timestamp_end < p->count, "begin_render_pass: timestamp_end out of range");
                const bool vbegin_ok = device_.chk(desc.vertex_timestamp_begin == kNoTimestamp || desc.vertex_timestamp_begin < p->count, "begin_render_pass: vertex_timestamp_begin out of range");
                const bool vend_ok = device_.chk(desc.vertex_timestamp_end == kNoTimestamp || desc.vertex_timestamp_end < p->count, "begin_render_pass: vertex_timestamp_end out of range");
                const bool has_begin = begin_ok && desc.timestamp_begin != kNoTimestamp;
                const bool has_end = end_ok && desc.timestamp_end != kNoTimestamp;
                const bool has_vbegin = vbegin_ok && desc.vertex_timestamp_begin != kNoTimestamp;
                const bool has_vend = vend_ok && desc.vertex_timestamp_end != kNoTimestamp;
                if (has_begin) p->mark_written(desc.timestamp_begin);
                if (has_end) p->mark_written(desc.timestamp_end);
                if (has_vbegin) p->mark_written(desc.vertex_timestamp_begin);
                if (has_vend) p->mark_written(desc.vertex_timestamp_end);
                rp.sampleBufferAttachments[0].sampleBuffer = p->buffer;
                // Sample vertex and fragment stages separately so TBDR inter-stage wait is excluded from pass duration.
                if (has_vbegin || has_vend) {
                    if (has_begin) p->set_render_pair(desc.timestamp_begin, kNoTimestamp);
                    rp.sampleBufferAttachments[0].startOfVertexSampleIndex = has_vbegin ? (p->offset + desc.vertex_timestamp_begin) : MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].endOfVertexSampleIndex = has_vend ? (p->offset + desc.vertex_timestamp_end) : MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].startOfFragmentSampleIndex = has_begin ? (p->offset + desc.timestamp_begin) : MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].endOfFragmentSampleIndex = has_end ? (p->offset + desc.timestamp_end) : MTLCounterDontSample;
                } else if (has_begin && has_end && p->has_vertex_slots) {
                    p->mark_vertex_written(desc.timestamp_begin);
                    p->mark_vertex_written(desc.timestamp_end);
                    p->set_render_pair(desc.timestamp_begin, desc.timestamp_end);
                    rp.sampleBufferAttachments[0].startOfVertexSampleIndex = p->offset + p->count + desc.timestamp_begin;
                    rp.sampleBufferAttachments[0].endOfVertexSampleIndex = p->offset + p->count + desc.timestamp_end;
                    rp.sampleBufferAttachments[0].startOfFragmentSampleIndex = p->offset + desc.timestamp_begin;
                    rp.sampleBufferAttachments[0].endOfFragmentSampleIndex = p->offset + desc.timestamp_end;
                } else {
                    if (has_begin) p->set_render_pair(desc.timestamp_begin, kNoTimestamp);
                    rp.sampleBufferAttachments[0].startOfVertexSampleIndex = MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].endOfVertexSampleIndex = MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].startOfFragmentSampleIndex = has_begin ? (p->offset + desc.timestamp_begin) : MTLCounterDontSample;
                    rp.sampleBufferAttachments[0].endOfFragmentSampleIndex = has_end ? (p->offset + desc.timestamp_end) : MTLCounterDontSample;
                }
            }
        }
        render_ = [cb_ renderCommandEncoderWithDescriptor:rp];
        ++render_encoders;
        pipeline_ = nullptr;
        param_buffers_.reset();
        pass_layout_ = layout;
        apply_uses_render();
        if (!desc.name.empty()) render_.label = ns(desc.name);
        [render_ setViewport:MTLViewport{0, 0, static_cast<double>(w), static_cast<double>(h), 0, 1}];
        [render_ setStencilReferenceValue:0];
        pipeline_ = nullptr;
    }
}
void MetalCommandList::end_render_pass() {
    if (!device_.chk(render_ != nil, "end_render_pass without begin")) return;
    @autoreleasepool {
        [render_ endEncoding];
        render_ = nil;
    }
    pipeline_ = nullptr;
    param_buffers_.reset();
    pass_layout_ = {};
}
void MetalCommandList::set_pipeline(PipelineHandle h) {
    const MetalPipeline* p = device_.pipelines_.get(h);
    if (!device_.chk(p != nullptr, "set_pipeline: pipeline is not alive")) return;
    if (!device_.chk(p->is_compute ? compute_ != nil : render_ != nil, "set_pipeline: pipeline kind does not match the open pass")) return;
    pipeline_ = p;
    param_buffers_.reset();
    if (p->is_compute) {
        [compute_ setComputePipelineState:p->compute];
        bind_tables();
        return;
    }
    if (p->render != nil) [render_ setRenderPipelineState:p->render];
    [render_ setDepthStencilState:p->depth];
    [render_ setCullMode:p->cull];
    [render_ setFrontFacingWinding:p->winding];
    [render_ setTriangleFillMode:p->fill];
    if (p->bias != 0 || p->slope != 0) [render_ setDepthBias:p->bias slopeScale:p->slope clamp:0];
    bind_tables();
}
// Bindless tables by reflected slot: the whole table or the selected 64 KiB window; samplers window 0.
void MetalCommandList::bind_tables() {
    const MetalPipeline* p = pipeline_;
    if (p == nullptr) return;
    auto bind = [&](const StageSlots& s, auto&& set) {
        const NSUInteger textures = s.windowed ? static_cast<NSUInteger>(window_textures_) * kBindlessWindowBytes : 0;
        const NSUInteger buffers = s.windowed ? static_cast<NSUInteger>(window_buffers_) * kBindlessWindowBytes : 0;
        if (s.textures >= 0) set(device_.table_textures_, textures, s.textures);
        if (s.texture_cubes >= 0) set(device_.table_textures_, textures, s.texture_cubes);
        if (s.texture_arrays >= 0) set(device_.table_textures_, textures, s.texture_arrays);
        if (s.texture_volumes >= 0) set(device_.table_textures_, textures, s.texture_volumes);
        if (s.texture_samples >= 0) set(device_.table_textures_, textures, s.texture_samples);
        if (s.samplers >= 0) set(device_.table_samplers_, NSUInteger{0}, s.samplers);
        if (s.buffers >= 0) set(device_.table_buffers_, buffers, s.buffers);
    };
    if (p->is_compute) {
        bind(p->cs, [&](id<MTLBuffer> table, NSUInteger offset, int slot) { [compute_ setBuffer:table offset:offset atIndex:static_cast<NSUInteger>(slot)]; });
        return;
    }
    bind(p->vs, [&](id<MTLBuffer> table, NSUInteger offset, int slot) { [render_ setVertexBuffer:table offset:offset atIndex:static_cast<NSUInteger>(slot)]; });
    bind(p->fs, [&](id<MTLBuffer> table, NSUInteger offset, int slot) { [render_ setFragmentBuffer:table offset:offset atIndex:static_cast<NSUInteger>(slot)]; });
}
void MetalCommandList::set_bindless_window(std::uint32_t textures, std::uint32_t buffers) {
    if (!device_.chk(recording_, "set_bindless_window: list is not recording")) return;
    if (!device_.chk(textures < std::max(1u, device_.textures_idx_.windows()) && buffers < std::max(1u, device_.buffers_idx_.windows()), "set_bindless_window: window beyond the bindless table")) return;
    window_textures_ = textures;
    window_buffers_ = buffers;
    if (pipeline_ != nullptr && (render_ != nil || compute_ != nil)) bind_tables();
}
void MetalCommandList::set_viewport(const Viewport& vp) {
    if (!device_.chk(render_ != nil, "set_viewport outside a render pass")) return;
    [render_ setViewport:MTLViewport{static_cast<double>(vp.x), static_cast<double>(vp.y), static_cast<double>(vp.width), static_cast<double>(vp.height), static_cast<double>(vp.min_depth), static_cast<double>(vp.max_depth)}];
}
void MetalCommandList::set_scissor(const Rect& r) {
    if (!device_.chk(render_ != nil, "set_scissor outside a render pass")) return;
    [render_ setScissorRect:MTLScissorRect{static_cast<NSUInteger>(std::max(0, r.x)), static_cast<NSUInteger>(std::max(0, r.y)), r.width, r.height}];
}
void MetalCommandList::set_stencil_reference(std::uint8_t ref) {
    if (!device_.chk(render_ != nil, "set_stencil_reference outside a render pass")) return;
    [render_ setStencilReferenceValue:ref];
}
void MetalCommandList::set_vertex_buffer(std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    const MetalBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(render_ != nil && b != nullptr, "set_vertex_buffer: no render pass or buffer not alive")) return;
    [render_ setVertexBuffer:b->buffer offset:offset atIndex:kVertexBufferBase + slot];
}
void MetalCommandList::set_index_buffer(BufferHandle buffer, IndexType type, std::uint64_t offset) {
    const MetalBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(b != nullptr, "set_index_buffer: buffer not alive")) return;
    index_buffer_ = b->buffer;
    index_type_ = type == IndexType::UInt16 ? MTLIndexTypeUInt16 : MTLIndexTypeUInt32;
    index_offset_ = offset;
}
namespace {
bool usage_for(ResourceState after, MTLResourceUsage& usage) {
    switch (after) {
        case ResourceState::ShaderRead: case ResourceState::DepthRead: case ResourceState::IndirectArgument: case ResourceState::CopySource: usage = MTLResourceUsageRead; return true;
        case ResourceState::ShaderWrite: usage = MTLResourceUsageRead | MTLResourceUsageWrite; return true;
        default: return false;  // attachments and copy targets are bound directly and tracked by Metal
    }
}
}  // namespace

void MetalCommandList::barrier(std::span<const TextureBarrier> textures, std::span<const BufferBarrier> buffers) {
    for (const TextureBarrier& b : textures) {
        const MetalTexture* t = device_.textures_.get(b.texture);
        // inside a compute pass a write before the barrier is ordered before the dispatches after it (a mip chain in one pass)
        if (compute_ != nil && t != nullptr && t->texture != nil && b.before == ResourceState::ShaderWrite) {
            id<MTLResource> res = t->texture;
            [compute_ memoryBarrierWithResources:&res count:1];
        }
        MTLResourceUsage usage;
        if (!usage_for(b.after, usage)) continue;
        if (t != nullptr && t->texture != nil) pending_uses_.emplace_back(t->texture, usage);
    }
    for (const BufferBarrier& b : buffers) {
        const MetalBuffer* bf = device_.buffers_.get(b.buffer);
        if (compute_ != nil && bf != nullptr && bf->buffer != nil && b.before == ResourceState::ShaderWrite) {
            id<MTLResource> res = bf->buffer;
            [compute_ memoryBarrierWithResources:&res count:1];
        }
        MTLResourceUsage usage;
        if (!usage_for(b.after, usage)) continue;
        if (bf != nullptr && bf->buffer != nil) pending_uses_.emplace_back(bf->buffer, usage);
    }
    if (compute_ != nil) apply_uses_compute();
}
void MetalCommandList::use_resources(std::span<const TextureHandle> textures, std::span<const BufferHandle> buffers) {
    for (const TextureHandle& h : textures) { const MetalTexture* t = device_.textures_.get(h); if (t != nullptr && t->texture != nil) pending_uses_.emplace_back(t->texture, MTLResourceUsageRead); }
    for (const BufferHandle& h : buffers) { const MetalBuffer* b = device_.buffers_.get(h); if (b != nullptr && b->buffer != nil) pending_uses_.emplace_back(b->buffer, MTLResourceUsageRead); }
    // inside a pass the reads are declared at once, ahead of the draws or dispatches recorded after them
    if (render_ != nil) apply_uses_render();
    else if (compute_ != nil) apply_uses_compute();
}
void MetalCommandList::apply_uses_render() {
    for (const auto& [res, usage] : pending_uses_) [render_ useResource:res usage:usage stages:MTLRenderStageVertex | MTLRenderStageFragment];
    pending_uses_.clear();
}
void MetalCommandList::apply_uses_compute() {
    for (const auto& [res, usage] : pending_uses_) [compute_ useResource:res usage:usage];
    pending_uses_.clear();
}

void MetalCommandList::push_constants(std::span<const std::uint8_t> data) {
    if (!device_.chk(pipeline_ != nullptr, "push_constants: no pipeline set")) return;
    if (!device_.chk(data.size() <= kMaxPushConstantBytes, "push_constants: more than kMaxPushConstantBytes")) return;
    const std::uint32_t block = pipeline_->is_compute ? pipeline_->cs.push_size : std::max(pipeline_->vs.push_size, pipeline_->fs.push_size);
    if (data.size() < block) { (void)device_.chk(false, short_push_message(data.size(), block)); return; }
    if (pipeline_->is_compute) {
        if (pipeline_->cs.push >= 0) [compute_ setBytes:data.data() length:data.size() atIndex:static_cast<NSUInteger>(pipeline_->cs.push)];
        return;
    }
    if (pipeline_->vs.push >= 0) [render_ setVertexBytes:data.data() length:data.size() atIndex:static_cast<NSUInteger>(pipeline_->vs.push)];
    if (pipeline_->fs.push >= 0) [render_ setFragmentBytes:data.data() length:data.size() atIndex:static_cast<NSUInteger>(pipeline_->fs.push)];
}
void MetalCommandList::set_parameter_buffer(BindingKind kind, std::uint32_t slot, BufferHandle buffer, std::uint64_t offset) {
    if (slot == kNoParameterSlot) return;
    const MetalBuffer* b = device_.buffers_.get(buffer);
    if (!device_.chk(slot < kParameterSlotLimit && b != nullptr, "set_parameter_buffer: slot out of range or buffer not alive")) return;
    if (device_.validation() && !device_.chk(pipeline_ != nullptr && declares(pipeline_->declared_buffers, kind, slot), "set_parameter_buffer: the pipeline has no buffer parameter at this kind and slot")) return;
    if (compute_ != nil) { [compute_ setBuffer:b->buffer offset:offset atIndex:slot]; param_buffers_.set(kind, slot); return; }
    if (!device_.chk(render_ != nil, "set_parameter_buffer outside a pass")) return;
    [render_ setVertexBuffer:b->buffer offset:offset atIndex:slot];
    [render_ setFragmentBuffer:b->buffer offset:offset atIndex:slot];
    param_buffers_.set(kind, slot);
}
bool MetalCommandList::check_declared_buffers(std::string_view call) const {
    if (param_buffers_.refused()) return false;
    if (pipeline_ != nullptr && !pipeline_->is_compute && pipeline_->render == nil) return false;  // a proven pipeline draws nothing
    if (!device_.validation() || pipeline_ == nullptr) return true;
    const std::string err = param_buffers_.unset_error(call, pipeline_->name, pipeline_->declared_buffers);
    return err.empty() || device_.chk(false, err);
}
id<MTLTexture> MetalDevice::make_view(const MetalTexture& t, BindingKind kind, const TextureRange& r) {
    MTLTextureType type = t.texture.textureType;
    const bool whole_layers = r.layer == 0 && r.layers == texture_layers(t.desc);
    if ((type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray) && (!whole_layers || kind == BindingKind::StorageTexture)) type = MTLTextureType2DArray;
    return [t.texture newTextureViewWithPixelFormat:t.texture.pixelFormat textureType:type levels:NSMakeRange(r.mip, r.mips) slices:NSMakeRange(t.desc.type == TextureType::Texture3D ? 0 : r.layer, t.desc.type == TextureType::Texture3D ? 1 : r.layers)];
}
id<MTLTexture> MetalDevice::parameter_view(MetalTexture& t, BindingKind kind, const TextureRange& r) {
    if (!t.mip_views.empty() && r.mips == 1 && r.layer == 0 && r.layers == texture_layers(t.desc)) return t.mip_views[(kind == BindingKind::StorageTexture ? t.desc.mips : 0) + r.mip];
    std::lock_guard lock(views_mutex_);
    for (const MetalView& v : t.views) if (v.kind == kind && v.range == r) return v.view;
    id<MTLTexture> view = make_view(t, kind, r);
    if (view == nil) return nil;
    t.views.push_back(MetalView{kind, r, view});
    return view;
}
void MetalCommandList::set_parameter_texture(BindingKind kind, std::uint32_t slot, TextureHandle texture, const TextureRange& range) {
    if (slot == kNoParameterSlot) return;
    MetalTexture* t = device_.textures_.get(texture);
    if (!device_.chk(slot < kParameterTextureSlotLimit && t != nullptr && t->texture != nil, "set_parameter_texture: slot out of range or texture not alive")) return;
    TextureRange r;
    if (!resolve_range(t->desc, range, r)) { (void)device_.chk(false, "set_parameter_texture: the range leaves the texture " + t->name); return; }
    if (pipeline_ != nullptr && !param_buffers_.texture(kind, slot, device_.check_texture_kind(pipeline_->name, pipeline_->declared_textures, kind, slot, t->desc, r))) return;
    if (device_.validation()) {
        if (const std::string error = parameter_texture_error(t->desc, kind, r); !error.empty()) { (void)device_.chk(false, error); return; }
    }
    id<MTLTexture> view = whole_range(t->desc, r) && kind == BindingKind::Texture ? t->texture : device_.parameter_view(*t, kind, r);
    if (!device_.chk(view != nil, "set_parameter_texture: Metal made no view of " + t->name)) return;
    if (compute_ != nil) { [compute_ setTexture:view atIndex:slot]; return; }
    if (!device_.chk(render_ != nil, "set_parameter_texture outside a pass")) return;
    [render_ setVertexTexture:view atIndex:slot];
    [render_ setFragmentTexture:view atIndex:slot];
}
void MetalCommandList::draw(std::uint32_t vertices, std::uint32_t instances, std::uint32_t first_vertex, std::uint32_t first_instance) {
    if (!device_.chk(render_ != nil && pipeline_ != nullptr, "draw: no render pass or pipeline")) return;
    if (!check_declared_buffers("draw")) return;
    [render_ drawPrimitives:pipeline_->prim vertexStart:first_vertex vertexCount:vertices instanceCount:instances baseInstance:first_instance];
    ++draws;
}
void MetalCommandList::draw_indexed(std::uint32_t indices, std::uint32_t instances, std::uint32_t first_index, std::int32_t vertex_offset, std::uint32_t first_instance) {
    if (!device_.chk(render_ != nil && pipeline_ != nullptr && index_buffer_ != nil, "draw_indexed: no render pass, pipeline or index buffer")) return;
    if (!check_declared_buffers("draw_indexed")) return;
    const NSUInteger index_size = index_type_ == MTLIndexTypeUInt16 ? 2 : 4;
    [render_ drawIndexedPrimitives:pipeline_->prim indexCount:indices indexType:index_type_ indexBuffer:index_buffer_ indexBufferOffset:index_offset_ + first_index * index_size instanceCount:instances baseVertex:vertex_offset baseInstance:first_instance];
    ++draws;
}
void MetalCommandList::draw_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const MetalBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(render_ != nil && pipeline_ != nullptr && b != nullptr, "draw_indirect: no render pass, pipeline or args")) return;
    if (!check_declared_buffers("draw_indirect")) return;
    for (std::uint32_t i = 0; i < count; ++i) [render_ drawPrimitives:pipeline_->prim indirectBuffer:b->buffer indirectBufferOffset:offset + static_cast<std::uint64_t>(i) * stride];
    draws += count;
}
void MetalCommandList::draw_indexed_indirect(BufferHandle args, std::uint64_t offset, std::uint32_t count, std::uint32_t stride) {
    const MetalBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(render_ != nil && pipeline_ != nullptr && b != nullptr && index_buffer_ != nil, "draw_indexed_indirect: no render pass, pipeline, args or index buffer")) return;
    if (!check_declared_buffers("draw_indexed_indirect")) return;
    for (std::uint32_t i = 0; i < count; ++i) [render_ drawIndexedPrimitives:pipeline_->prim indexType:index_type_ indexBuffer:index_buffer_ indexBufferOffset:index_offset_ indirectBuffer:b->buffer indirectBufferOffset:offset + static_cast<std::uint64_t>(i) * stride];
    draws += count;
}
// One indirect draw per record: the GPU zeroes the records past its count, so an empty key draws nothing
void MetalCommandList::draw_indexed_indirect_count(BufferHandle records, std::uint32_t first, BufferHandle ranges, std::uint64_t range_offset, std::uint32_t max_draws) {
    (void)ranges;
    (void)range_offset;
    draw_indexed_indirect(records, static_cast<std::uint64_t>(first) * sizeof(DrawCountRecord) + offsetof(DrawCountRecord, indices), max_draws, sizeof(DrawCountRecord));
}
void MetalCommandList::begin_compute_pass(const ComputePassDesc& desc) {
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        if (!device_.chk(recording_ && render_ == nil && compute_ == nil, "begin_compute_pass: not recording or a pass is open")) return;
        close_blit();
        MTLComputePassDescriptor* cp = [MTLComputePassDescriptor computePassDescriptor];
        cp.dispatchType = MTLDispatchTypeSerial;
        if (desc.timestamps.valid()) {
            const MetalQueryPool* p = device_.pools_.get(desc.timestamps);
            if (p != nullptr && p->buffer != nil) {
                const bool begin_ok = device_.chk(desc.timestamp_begin == kNoTimestamp || desc.timestamp_begin < p->count, "begin_compute_pass: timestamp_begin out of range");
                const bool end_ok = device_.chk(desc.timestamp_end == kNoTimestamp || desc.timestamp_end < p->count, "begin_compute_pass: timestamp_end out of range");
                const bool has_begin = begin_ok && desc.timestamp_begin != kNoTimestamp;
                const bool has_end = end_ok && desc.timestamp_end != kNoTimestamp;
                if (has_begin) { p->mark_written(desc.timestamp_begin); p->set_render_pair(desc.timestamp_begin, kNoTimestamp); }
                if (has_end) p->mark_written(desc.timestamp_end);
                cp.sampleBufferAttachments[0].sampleBuffer = p->buffer;
                cp.sampleBufferAttachments[0].startOfEncoderSampleIndex = has_begin ? (p->offset + desc.timestamp_begin) : MTLCounterDontSample;
                cp.sampleBufferAttachments[0].endOfEncoderSampleIndex = has_end ? (p->offset + desc.timestamp_end) : MTLCounterDontSample;
            }
        }
        compute_ = [cb_ computeCommandEncoderWithDescriptor:cp];
        ++compute_encoders;
        apply_uses_compute();
        if (!desc.name.empty()) compute_.label = ns(desc.name);
        pipeline_ = nullptr;
        param_buffers_.reset();
    }
}
void MetalCommandList::end_compute_pass() {
    if (!device_.chk(compute_ != nil, "end_compute_pass without begin")) return;
    @autoreleasepool {
        [compute_ endEncoding];
        compute_ = nil;
    }
    pipeline_ = nullptr;
    param_buffers_.reset();
}
void MetalCommandList::dispatch(std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    if (!device_.chk(compute_ != nil && pipeline_ != nullptr, "dispatch: no compute pass or pipeline")) return;
    if (!check_declared_buffers("dispatch")) return;
    [compute_ dispatchThreadgroups:MTLSizeMake(x, y, z) threadsPerThreadgroup:pipeline_->threadgroup];
    ++dispatches;
}
void MetalCommandList::dispatch_indirect(BufferHandle args, std::uint64_t offset) {
    const MetalBuffer* b = device_.buffers_.get(args);
    if (!device_.chk(compute_ != nil && pipeline_ != nullptr && b != nullptr, "dispatch_indirect: no compute pass, pipeline or args")) return;
    if (!check_declared_buffers("dispatch_indirect")) return;
    [compute_ dispatchThreadgroupsWithIndirectBuffer:b->buffer indirectBufferOffset:offset threadsPerThreadgroup:pipeline_->threadgroup];
    ++dispatches;
}
void MetalCommandList::copy_buffer(BufferHandle src, std::uint64_t so, BufferHandle dst, std::uint64_t doff, std::uint64_t size) {
    const MetalBuffer* s = device_.buffers_.get(src);
    const MetalBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(render_ == nil && compute_ == nil && s != nullptr && d != nullptr, "copy_buffer: inside a pass or a buffer is not alive")) return;
    [blit() copyFromBuffer:s->buffer sourceOffset:so toBuffer:d->buffer destinationOffset:doff size:size];
}
void MetalCommandList::copy_buffer_to_texture(BufferHandle src, std::uint64_t so, std::uint32_t pitch, TextureHandle dst, const TextureRegion& r) {
    const MetalBuffer* s = device_.buffers_.get(src);
    const MetalTexture* t = device_.textures_.get(dst);
    if (!device_.chk(render_ == nil && compute_ == nil && s != nullptr && t != nullptr, "copy_buffer_to_texture: inside a pass or a resource is not alive")) return;
    std::uint32_t w, h, depth;
    mip_extent(t->desc, r.mip, w, h, depth);
    const std::uint32_t rw = r.width == 0 ? w : r.width, rh = r.height == 0 ? h : r.height, rd = r.depth == 0 ? 1 : r.depth;
    // a block-compressed image has a row of blocks per pitch: its rows are the block rows
    const std::uint32_t rows = copy_rows(t->desc.format, rh);
    [blit() copyFromBuffer:s->buffer sourceOffset:so sourceBytesPerRow:pitch sourceBytesPerImage:static_cast<NSUInteger>(pitch) * rows sourceSize:MTLSizeMake(rw, rh, rd) toTexture:t->texture destinationSlice:r.layer destinationLevel:r.mip destinationOrigin:MTLOriginMake(r.x, r.y, r.z)];
}
void MetalCommandList::copy_texture_to_buffer(TextureHandle src, const TextureRegion& r, BufferHandle dst, std::uint64_t doff, std::uint32_t pitch) {
    const MetalTexture* t = device_.textures_.get(src);
    const MetalBuffer* d = device_.buffers_.get(dst);
    if (!device_.chk(render_ == nil && compute_ == nil && t != nullptr && d != nullptr, "copy_texture_to_buffer: inside a pass or a resource is not alive")) return;
    std::uint32_t w, h, depth;
    mip_extent(t->desc, r.mip, w, h, depth);
    const std::uint32_t rw = r.width == 0 ? w : r.width, rh = r.height == 0 ? h : r.height, rd = r.depth == 0 ? 1 : r.depth;
    [blit() copyFromTexture:t->texture sourceSlice:r.layer sourceLevel:r.mip sourceOrigin:MTLOriginMake(r.x, r.y, r.z) sourceSize:MTLSizeMake(rw, rh, rd) toBuffer:d->buffer destinationOffset:doff destinationBytesPerRow:pitch destinationBytesPerImage:static_cast<NSUInteger>(pitch) * copy_rows(t->desc.format, rh)];
}
void MetalCommandList::copy_texture(TextureHandle src, const TextureRegion& sr, TextureHandle dst, const TextureRegion& dr) {
    const MetalTexture* s = device_.textures_.get(src);
    const MetalTexture* d = device_.textures_.get(dst);
    if (!device_.chk(render_ == nil && compute_ == nil && s != nullptr && d != nullptr, "copy_texture: inside a pass or a resource is not alive")) return;
    std::uint32_t w, h, depth;
    mip_extent(s->desc, sr.mip, w, h, depth);
    const std::uint32_t rw = sr.width == 0 ? w : sr.width, rh = sr.height == 0 ? h : sr.height, rd = sr.depth == 0 ? 1 : sr.depth;
    [blit() copyFromTexture:s->texture sourceSlice:sr.layer sourceLevel:sr.mip sourceOrigin:MTLOriginMake(sr.x, sr.y, sr.z) sourceSize:MTLSizeMake(rw, rh, rd) toTexture:d->texture destinationSlice:dr.layer destinationLevel:dr.mip destinationOrigin:MTLOriginMake(dr.x, dr.y, dr.z)];
}
void MetalCommandList::write_timestamp(QueryPoolHandle pool, std::uint32_t index) {
    @autoreleasepool {  // the autoreleased command buffers, encoders and descriptors are freed here, not by a run loop the caller may not have
        const MetalQueryPool* p = device_.pools_.get(pool);
        if (!device_.chk(render_ == nil && compute_ == nil && p != nullptr && index < p->count, "write_timestamp: inside a pass, pool not alive or index out of range")) return;
        if (p->buffer == nil) return;
        p->mark_written(index);
        p->set_render_pair(index, kNoTimestamp);
        close_blit();
        MTLBlitPassDescriptor* bp = [MTLBlitPassDescriptor blitPassDescriptor];
        bp.sampleBufferAttachments[0].sampleBuffer = p->buffer;
        bp.sampleBufferAttachments[0].startOfEncoderSampleIndex = p->offset + index;
        bp.sampleBufferAttachments[0].endOfEncoderSampleIndex = MTLCounterDontSample;
        id<MTLBlitCommandEncoder> b = [cb_ blitCommandEncoderWithDescriptor:bp];
        ++blit_encoders;
        [b fillBuffer:device_.scratch_ range:NSMakeRange(0, 4) value:0];
        [b endEncoding];
    }
}

bool MetalDevice::ensure_external_converter() {
    if (converter_.initialized)
        return converter_.vs != nullptr && converter_.fs_linear != nullptr && converter_.fs_encoded != nullptr && converter_.linear_sampler != nil && converter_.no_depth != nil;
    auto compile_stage = [&](std::string_view entry, ShaderStage stage) -> std::unique_ptr<ShaderObject> {
        const shaders::UncheckedAnswers for_a_frame;
        const shaders::CompileResult r = shaders::compile(external_image_request(entry, shaders::Target::Metal));
        if (!r.ok || r.code.empty()) {
            (void)fail("external_image_ycbcr.slang " + std::string(entry) + ": " + r.diagnostics);
            return nullptr;
        }
        std::vector<ShaderBinding> bindings;
        bindings.reserve(r.bindings.size());
        for (const shaders::Binding& b : r.bindings) {
            ShaderBinding sb;
            sb.name = b.name;
            sb.kind = to_rhi_binding_kind(b.kind);
            sb.slot = b.slot;
            sb.size = b.size;
            bindings.push_back(sb);
        }
        ShaderDesc sd;
        sd.stage = stage;
        sd.code = r.code;
        sd.entry = entry;
        sd.bindings = bindings;
        sd.code_hash = r.key;
        sd.name = "external_image_ycbcr";
        return create_shader(sd);
    };
    std::unique_ptr<ShaderObject> vs = compile_stage("vsConvertYCbCr", ShaderStage::Vertex);
    std::unique_ptr<ShaderObject> fs_lin = compile_stage("fsBackgroundYCbCr", ShaderStage::Fragment);
    std::unique_ptr<ShaderObject> fs_enc = compile_stage("fsBackgroundYCbCrEncoded", ShaderStage::Fragment);
    if (vs == nullptr || fs_lin == nullptr || fs_enc == nullptr) return false;
    const ExternalStageSlots lin_slots = external_slots_from(static_cast<const MetalShader*>(fs_lin.get())->bindings());
    const ExternalStageSlots enc_slots = external_slots_from(static_cast<const MetalShader*>(fs_enc.get())->bindings());
    if (lin_slots.luma < 0 || lin_slots.chroma < 0 || lin_slots.sampler < 0 || lin_slots.push < 0 ||
        enc_slots.luma < 0 || enc_slots.chroma < 0 || enc_slots.sampler < 0 || enc_slots.push < 0) {
        (void)fail("external_image_ycbcr.slang: missing reflected gLuma, gChroma, gLinear or gPush binding");
        return false;
    }
    MTLSamplerDescriptor* sd = [MTLSamplerDescriptor new];
    sd.minFilter = MTLSamplerMinMagFilterLinear;
    sd.magFilter = MTLSamplerMinMagFilterLinear;
    sd.mipFilter = MTLSamplerMipFilterNotMipmapped;
    sd.sAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.tAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.rAddressMode = MTLSamplerAddressModeClampToEdge;
    sd.label = @"jage-external-image-linear";
    id<MTLSamplerState> sampler = [device_ newSamplerStateWithDescriptor:sd];
    if (sampler == nil) {
        (void)fail("external image: newSamplerStateWithDescriptor failed");
        return false;
    }
    MTLDepthStencilDescriptor* dd = [MTLDepthStencilDescriptor new];
    dd.depthCompareFunction = MTLCompareFunctionAlways;
    dd.depthWriteEnabled = NO;
    id<MTLDepthStencilState> no_depth = [device_ newDepthStencilStateWithDescriptor:dd];
    if (no_depth == nil) {
        (void)fail("external image: newDepthStencilStateWithDescriptor failed");
        return false;
    }
    converter_.vs = std::move(vs);
    converter_.fs_linear = std::move(fs_lin);
    converter_.fs_encoded = std::move(fs_enc);
    converter_.linear_slots = lin_slots;
    converter_.encoded_slots = enc_slots;
    converter_.linear_sampler = sampler;
    converter_.no_depth = no_depth;
    converter_.initialized = true;
    return true;
}

id<MTLRenderPipelineState> MetalDevice::external_pipeline(const ExternalPassLayout& layout, ExternalStageSlots& out_slots) {
    if (!ensure_external_converter()) return nil;
    const bool encoded = layout.color_count > 0 && (layout.colors[0] == Format::RGBA8Unorm || layout.colors[0] == Format::BGRA8Unorm);
    out_slots = encoded ? converter_.encoded_slots : converter_.linear_slots;
    for (const MetalExternalConverter::CachedPipeline& c : converter_.pipelines) {
        if (c.layout == layout) return c.state;
    }
    @autoreleasepool {
        MTLRenderPipelineDescriptor* pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = static_cast<const MetalShader*>(converter_.vs.get())->function();
        pd.fragmentFunction = static_cast<const MetalShader*>(encoded ? converter_.fs_encoded.get() : converter_.fs_linear.get())->function();
        pd.label = encoded ? @"jage-external-image-ycbcr-encoded" : @"jage-external-image-ycbcr";
        for (std::uint32_t i = 0; i < layout.color_count; ++i) {
            const MTLPixelFormat pf = pixel_format(layout.colors[i]);
            if (pf == MTLPixelFormatInvalid) {
                (void)fail("external image: unsupported colour attachment format");
                return nil;
            }
            pd.colorAttachments[i].pixelFormat = pf;
            pd.colorAttachments[i].blendingEnabled = NO;
            pd.colorAttachments[i].writeMask = (i == 0) ? MTLColorWriteMaskAll : MTLColorWriteMaskNone;
        }
        if (layout.depth != Format::Unknown) pd.depthAttachmentPixelFormat = pixel_format(layout.depth);
        if (layout.stencil != Format::Unknown) pd.stencilAttachmentPixelFormat = pixel_format(layout.stencil);
        pd.rasterSampleCount = std::max(1u, layout.samples);
        pd.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle;
        NSError* err = nil;
        id<MTLRenderPipelineState> state = [device_ newRenderPipelineStateWithDescriptor:pd error:&err];
        if (state == nil) {
            (void)fail("external image: newRenderPipelineState failed: " + nserror_text(err));
            return nil;
        }
        converter_.pipelines.push_back(MetalExternalConverter::CachedPipeline{layout, state});
        return state;
    }
}

TextureHandle MetalDevice::import_external_image(void* buffer, ExternalImageInfo& info) {
    JAGE_PROFILE_ZONE("rhi.metal.external_import", "rhi");
    info = {};
    if (!check(has_external_cache_, "import_external_image: the Metal device has no CVMetalTextureCache")) return {};
    if (!check(buffer != nullptr, "import_external_image: no pixel buffer")) return {};
    auto fill_info = [](ExternalImageInfo& out, std::uint32_t w, std::uint32_t h, OSType pf) {
        out.width = w;
        out.height = h;
        out.format = static_cast<std::uint32_t>(pf);
        out.external_format = static_cast<std::uint64_t>(pf);
        out.linear_chroma = true;
    };
    CVPixelBufferRef pb = static_cast<CVPixelBufferRef>(buffer);
    {
        std::lock_guard lock(external_tracker_->mutex);
        if (current_external_ != nullptr && current_external_->pb == pb && current_external_->handle.valid() && textures_.alive(current_external_->handle)) {
            fill_info(info, current_external_->width, current_external_->height, current_external_->pixel_format);
            return current_external_->handle;
        }
    }
    const OSType pf = CVPixelBufferGetPixelFormatType(pb);
    if (!check(pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange && CVPixelBufferIsPlanar(pb) && CVPixelBufferGetPlaneCount(pb) >= 2,
               "import_external_image: pixel buffer must be kCVPixelFormatType_420YpCbCr8BiPlanarFullRange")) return {};
    const std::size_t w0 = CVPixelBufferGetWidthOfPlane(pb, 0);
    const std::size_t h0 = CVPixelBufferGetHeightOfPlane(pb, 0);
    const std::size_t w1 = CVPixelBufferGetWidthOfPlane(pb, 1);
    const std::size_t h1 = CVPixelBufferGetHeightOfPlane(pb, 1);
    if (!check(w0 > 0 && h0 > 0 && w1 > 0 && h1 > 0, "import_external_image: pixel buffer has empty plane extent")) return {};
    CVMetalTextureRef y_ref = nullptr;
    CVMetalTextureRef cbcr_ref = nullptr;
    CVReturn y_rc = kCVReturnError;
    CVReturn cbcr_rc = kCVReturnError;
    {
        std::lock_guard lock(external_tracker_->mutex);
        if (external_tracker_->cache == nullptr) {
            (void)fail("import_external_image: CVMetalTextureCache is closed");
            return {};
        }
        y_rc = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, external_tracker_->cache, pb, nullptr, MTLPixelFormatR8Unorm, w0, h0, 0, &y_ref);
        if (y_rc == kCVReturnSuccess && y_ref != nullptr)
            cbcr_rc = CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, external_tracker_->cache, pb, nullptr, MTLPixelFormatRG8Unorm, w1, h1, 1, &cbcr_ref);
    }
    if (y_rc != kCVReturnSuccess || y_ref == nullptr || cbcr_rc != kCVReturnSuccess || cbcr_ref == nullptr) {
        if (y_ref != nullptr) CFRelease(y_ref);
        if (cbcr_ref != nullptr) CFRelease(cbcr_ref);
        (void)fail("import_external_image: CVMetalTextureCacheCreateTextureFromImage failed (" + std::to_string(static_cast<int>(y_rc != kCVReturnSuccess ? y_rc : cbcr_rc)) + ")");
        return {};
    }
    id<MTLTexture> y_tex = CVMetalTextureGetTexture(y_ref);
    id<MTLTexture> cbcr_tex = CVMetalTextureGetTexture(cbcr_ref);
    if (y_tex == nil || cbcr_tex == nil) {
        CFRelease(y_ref);
        CFRelease(cbcr_ref);
        (void)fail("import_external_image: CVMetalTextureGetTexture returned nil");
        return {};
    }
    auto img = std::make_shared<MetalExternalImage>();
    img->pb = pb;
    img->y_ref = y_ref;
    img->cbcr_ref = cbcr_ref;
    img->y_tex = y_tex;
    img->cbcr_tex = cbcr_tex;
    img->width = static_cast<std::uint32_t>(w0);
    img->height = static_cast<std::uint32_t>(h0);
    img->pixel_format = pf;
    MetalTexture t;
    t.desc.width = img->width;
    t.desc.height = img->height;
    t.desc.format = Format::RGBA8Srgb;
    t.desc.usage = TextureUsage::Sampled;
    t.name = "external-image";
    t.desc.name = t.name;
    t.external = true;
    t.external_image = img;
    img->handle = TextureHandle{textures_.allocate(std::move(t))};
    std::shared_ptr<MetalExternalImage> old;
    {
        std::lock_guard lock(external_tracker_->mutex);
        img->tracker = external_tracker_;
        old = std::move(current_external_);
        current_external_ = img;
        ++external_tracker_->held;
        ++external_tracker_->imported;
    }
    fill_info(info, img->width, img->height, img->pixel_format);
    return img->handle;
}

void MetalDevice::release_external_images() {
    std::shared_ptr<MetalExternalImage> old;
    {
        std::lock_guard lock(external_tracker_->mutex);
        old = std::move(current_external_);
        if (old == nullptr && external_tracker_->held == 0 && external_tracker_->cache != nullptr)
            CVMetalTextureCacheFlush(external_tracker_->cache, 0);
    }
}

ExternalImageStats MetalDevice::external_image_stats() const noexcept {
    ExternalImageStats st;
    {
        std::lock_guard lock(external_tracker_->mutex);
        st.held = external_tracker_->held;
        st.imported = external_tracker_->imported;
        st.released = external_tracker_->released;
    }
    st.converted = external_converted_.load(std::memory_order_relaxed);
    {
        std::lock_guard lock(external_converter_mutex_);
        st.conversions = converter_.initialized ? 1u : 0u;
    }
    return st;
}

void MetalDevice::prepare_external_image_draw(Format color, std::uint32_t samples) {
    if (!has_external_cache_) return;
    ExternalPassLayout layout;
    layout.color_count = 1;
    layout.colors[0] = color;
    layout.samples = std::max(1u, samples);
    ExternalStageSlots slots;
    std::lock_guard lock(external_converter_mutex_);
    (void)external_pipeline(layout, slots);
}

bool MetalCommandList::acquire_external_image(TextureHandle image) {
    if (!device_.chk(recording_ && render_ == nil && compute_ == nil && queue_ == QueueType::Graphics, "acquire_external_image: not recording on the graphics queue or inside a pass")) return false;
    const MetalTexture* t = device_.textures_.get(image);
    return t != nullptr && !t->external_image.expired();
}

void MetalCommandList::release_external_image(TextureHandle image) {
    (void)image;
}

bool MetalCommandList::draw_external_image(TextureHandle image, std::span<const float, 8> uv) {
    JAGE_PROFILE_ZONE("rhi.metal.external_draw", "rhi");
    if (!device_.chk(recording_ && render_ != nil && pass_layout_.color_count > 0, "draw_external_image: no render pass with a colour target is open")) return false;
    std::shared_ptr<MetalExternalImage> img;
    if (const MetalTexture* t = device_.textures_.get(image)) img = t->external_image.lock();
    if (!device_.chk(img != nullptr && img->y_tex != nil && img->cbcr_tex != nil, "draw_external_image: the image is no imported external frame image")) return false;
    ExternalStageSlots slots;
    id<MTLRenderPipelineState> state = nil;
    id<MTLDepthStencilState> no_depth = nil;
    id<MTLSamplerState> sampler = nil;
    {
        std::lock_guard lock(device_.external_converter_mutex_);
        state = device_.external_pipeline(pass_layout_, slots);
        no_depth = device_.converter_.no_depth;
        sampler = device_.converter_.linear_sampler;
    }
    if (state == nil || no_depth == nil || sampler == nil) return false;
    external_images_.push_back(img);
    [render_ setRenderPipelineState:state];
    [render_ setDepthStencilState:no_depth];
    [render_ setCullMode:MTLCullModeNone];
    [render_ setTriangleFillMode:MTLTriangleFillModeFill];
    [render_ setDepthBias:0 slopeScale:0 clamp:0];
    [render_ useResource:img->y_tex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [render_ useResource:img->cbcr_tex usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
    [render_ setFragmentTexture:img->y_tex atIndex:static_cast<NSUInteger>(slots.luma)];
    [render_ setFragmentTexture:img->cbcr_tex atIndex:static_cast<NSUInteger>(slots.chroma)];
    [render_ setFragmentSamplerState:sampler atIndex:static_cast<NSUInteger>(slots.sampler)];
    [render_ setFragmentBytes:uv.data() length:uv.size_bytes() atIndex:static_cast<NSUInteger>(slots.push)];
    [render_ drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    ++draws;
    pipeline_ = nullptr;
    device_.external_converted_.fetch_add(1, std::memory_order_relaxed);
    return true;
}

}  // namespace

std::unique_ptr<Device> create_metal_device(const DeviceDesc& desc) {
    @autoreleasepool {
        auto d = std::make_unique<MetalDevice>(desc);
        if (!d->init()) return nullptr;
        return d;
    }
}

}  // namespace jage::rhi
