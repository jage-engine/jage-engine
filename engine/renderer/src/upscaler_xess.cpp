// source: own, manual 15 "XeSS"

// XeSS 3.0.2 records D3D12 commands through the RHI.
#if defined(JAGE_XESS)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <xess/xess.h>
#include <xess/xess_d3d12.h>
#undef near  // windows.h defines near and far as empty macros
#undef far
#endif

#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/library.hpp"
#include "upscaler_internal.hpp"

namespace jage::renderer {

#if defined(JAGE_XESS)

namespace {

// The entry points this backend calls, taken once from the DLL beside the executable; never unloaded.
struct XessLibrary {
    platform::Library module;
    decltype(&xessD3D12CreateContext) create = nullptr;
    decltype(&xessD3D12Init) init = nullptr;
    decltype(&xessD3D12Execute) execute = nullptr;
    decltype(&xessGetOptimalInputResolution) optimal = nullptr;
    decltype(&xessSetVelocityScale) velocity_scale = nullptr;
    decltype(&xessSetLoggingCallback) logging = nullptr;
    decltype(&xessDestroyContext) destroy = nullptr;
    std::string refusal;
};

template <typename Fn>
bool take(const platform::Library& module, const char* name, Fn& out, std::string& refusal) {
    out = reinterpret_cast<Fn>(module.symbol(name));
    if (out == nullptr && refusal.empty()) refusal = std::string("libxess.dll has no ") + name + ", which XeSS 3.0.2 exports";
    return out != nullptr;
}

XessLibrary* load_library() {
    auto* lib = new XessLibrary;
    const std::string path = platform::join(platform::executable_directory(), "libxess.dll");
    std::string error;
    if (!lib->module.open(path, error)) {
        lib->refusal = "XeSS needs libxess.dll beside the executable: " + error;
        if (platform::exists(path)) lib->refusal += "; the DLL needs Microsoft's Visual C++ redistributable (MSVCP140.dll, VCRUNTIME140.dll, VCRUNTIME140_1.dll)";
        return lib;
    }
    (void)(take(lib->module, "xessD3D12CreateContext", lib->create, lib->refusal) && take(lib->module, "xessD3D12Init", lib->init, lib->refusal) &&
           take(lib->module, "xessD3D12Execute", lib->execute, lib->refusal) && take(lib->module, "xessGetOptimalInputResolution", lib->optimal, lib->refusal) &&
           take(lib->module, "xessSetVelocityScale", lib->velocity_scale, lib->refusal) && take(lib->module, "xessSetLoggingCallback", lib->logging, lib->refusal) &&
           take(lib->module, "xessDestroyContext", lib->destroy, lib->refusal));
    return lib;
}

const XessLibrary& library() {
    static const XessLibrary* const lib = load_library();
    return *lib;
}

std::string result_name(xess_result_t r) {
    switch (r) {
        case XESS_RESULT_WARNING_NONEXISTING_FOLDER: return "a folder that does not exist";
        case XESS_RESULT_WARNING_OLD_DRIVER: return "an old driver";
        case XESS_RESULT_SUCCESS: return "success";
        case XESS_RESULT_ERROR_UNSUPPORTED_DEVICE: return "an unsupported device";
        case XESS_RESULT_ERROR_UNSUPPORTED_DRIVER: return "an unsupported driver";
        case XESS_RESULT_ERROR_UNINITIALIZED: return "an uninitialised context";
        case XESS_RESULT_ERROR_INVALID_ARGUMENT: return "an invalid argument";
        case XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY: return "device memory exhausted";
        case XESS_RESULT_ERROR_DEVICE: return "a device error";
        case XESS_RESULT_ERROR_NOT_IMPLEMENTED: return "not implemented";
        case XESS_RESULT_ERROR_INVALID_CONTEXT: return "an invalid context";
        case XESS_RESULT_ERROR_OPERATION_IN_PROGRESS: return "an operation in progress";
        case XESS_RESULT_ERROR_UNSUPPORTED: return "unsupported";
        case XESS_RESULT_ERROR_CANT_LOAD_LIBRARY: return "a library it cannot load";
        case XESS_RESULT_ERROR_WRONG_CALL_ORDER: return "a wrong call order";
        case XESS_RESULT_ERROR_UNKNOWN: break;
    }
    return "an unknown error (" + std::to_string(static_cast<int>(r)) + ")";
}

bool failed(xess_result_t r) noexcept { return static_cast<int>(r) < 0; }

xess_quality_settings_t quality(UpscalerMode mode) noexcept {
    switch (mode) {
        case UpscalerMode::NativeAa: return XESS_QUALITY_SETTING_AA;
        case UpscalerMode::Quality: return XESS_QUALITY_SETTING_QUALITY;
        case UpscalerMode::Balanced: return XESS_QUALITY_SETTING_BALANCED;
        case UpscalerMode::Performance: return XESS_QUALITY_SETTING_PERFORMANCE;
        case UpscalerMode::UltraPerformance: return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
    }
    return XESS_QUALITY_SETTING_QUALITY;
}

void log_xess(const char* message, xess_logging_level_t level) {
    core::emit(level == XESS_LOGGING_LEVEL_ERROR ? core::Severity::Error : core::Severity::Warning, "renderer", std::string("XeSS: ") + (message != nullptr ? message : ""));
}

std::string size_text(std::uint32_t w, std::uint32_t h) { return std::to_string(w) + " x " + std::to_string(h); }

struct ExecuteCall {
    const XessContext* context = nullptr;
    const XessFrame* frame = nullptr;
    xess_result_t result = XESS_RESULT_SUCCESS;
};

}  // namespace

struct XessContext {
    std::mutex calls;  // XeSS is not thread safe: one call at a time, whichever thread records the pass
    xess_context_handle_t handle = nullptr;
    rhi::Device* device = nullptr;
    std::uint32_t display_width = 0, display_height = 0;
    UpscalerMode mode = UpscalerMode::Quality;
    bool initialised = false;
    xess_2d_t min{}, max{};
    float velocity_scale[2] = {0, 0};
    bool velocity_set = false;
    std::thread::id creator;
    std::uint32_t calls_elsewhere = 0;  // executes recorded on a thread other than the creator's
};

namespace {

bool record_execute(const rhi::NativeCommandContext& native, void* user) {
    ExecuteCall& call = *static_cast<ExecuteCall*>(user);
    const XessFrame& f = *call.frame;
    xess_d3d12_execute_params_t p{};
    p.pColorTexture = static_cast<ID3D12Resource*>(native.textures[0]);
    p.pDepthTexture = static_cast<ID3D12Resource*>(native.textures[1]);
    p.pVelocityTexture = static_cast<ID3D12Resource*>(native.textures[2]);
    p.pResponsivePixelMaskTexture = static_cast<ID3D12Resource*>(native.textures[3]);
    p.pOutputTexture = static_cast<ID3D12Resource*>(native.textures[4]);
    p.jitterOffsetX = f.jitter[0];
    p.jitterOffsetY = f.jitter[1];
    p.exposureScale = 1.0f;
    p.resetHistory = f.reset ? 1u : 0u;
    p.inputWidth = f.render_width;
    p.inputHeight = f.render_height;
    call.result = library().execute(call.context->handle, static_cast<ID3D12GraphicsCommandList*>(native.command_list), &p);
    return !failed(call.result);
}

}  // namespace

std::string xess_library_refusal() { return library().refusal; }

bool xess_prepare(XessContext*& context, rhi::Device& device, std::uint32_t display_width, std::uint32_t display_height, std::uint32_t render_width,
                  std::uint32_t render_height, UpscalerMode mode, std::string& error) {
    if (device.capabilities().backend != rhi::Backend::D3D12) { error = "XeSS runs on D3D12 only, not on " + std::string(rhi::backend_name(device.capabilities().backend)); return false; }
    const XessLibrary& lib = library();
    if (!lib.refusal.empty()) { error = lib.refusal; return false; }
    if (context != nullptr && context->device != &device) {
        xess_destroy(context);
        context = nullptr;
    }
    if (context == nullptr) {
        void* native = device.native_device();
        if (native == nullptr) { error = "the D3D12 device hands out no native device for XeSS"; return false; }
        xess_context_handle_t handle = nullptr;
        if (const xess_result_t r = lib.create(static_cast<ID3D12Device*>(native), &handle); failed(r) || handle == nullptr) {
            error = "XeSS refuses the device: xessD3D12CreateContext answered " + result_name(r);
            return false;
        }
        context = new XessContext;
        context->handle = handle;
        context->device = &device;
        context->creator = std::this_thread::get_id();
        (void)lib.logging(handle, XESS_LOGGING_LEVEL_WARNING, log_xess);
    }
    const std::lock_guard lock(context->calls);
    if (!context->initialised || context->display_width != display_width || context->display_height != display_height || context->mode != mode) {
        const xess_2d_t out{display_width, display_height};
        xess_2d_t optimal{}, min{}, max{};
        if (const xess_result_t r = lib.optimal(context->handle, &out, quality(mode), &optimal, &min, &max); failed(r)) {
            error = "XeSS has no input size for " + size_text(display_width, display_height) + " in " + std::string(upscaler_mode_name(mode)) + ": " + result_name(r);
            return false;
        }
        if (context->initialised) device.wait_idle();  // the guide: lists recorded with the context complete before it is initialised again
        context->initialised = false;
        xess_d3d12_init_params_t init{};
        init.outputResolution = out;
        init.qualitySetting = quality(mode);
        init.initFlags = XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
        init.creationNodeMask = 1;
        init.visibleNodeMask = 1;
        if (const xess_result_t r = lib.init(context->handle, &init); failed(r)) {
            error = "XeSS cannot initialise for " + size_text(display_width, display_height) + " in " + std::string(upscaler_mode_name(mode)) + ": " + result_name(r);
            return false;
        }
        context->display_width = display_width;
        context->display_height = display_height;
        context->mode = mode;
        context->min = min;
        context->max = max;
        context->initialised = true;
        context->velocity_set = false;
    }
    if (render_width < context->min.x || render_height < context->min.y || render_width > context->max.x || render_height > context->max.y) {
        error = "XeSS " + std::string(upscaler_mode_name(mode)) + " at " + size_text(display_width, display_height) + " takes a render size from " + size_text(context->min.x, context->min.y) +
                " to " + size_text(context->max.x, context->max.y) + ", not " + size_text(render_width, render_height);
        return false;
    }
    return true;
}

bool xess_execute(XessContext& context, rhi::CommandList& list, const XessFrame& frame, std::string& error) {
    const std::lock_guard lock(context.calls);
    if (!context.initialised) { error = "XeSS runs before its context was prepared"; return false; }
    if (std::this_thread::get_id() != context.creator) ++context.calls_elsewhere;
    const XessLibrary& lib = library();
    if (!context.velocity_set || context.velocity_scale[0] != frame.velocity_scale[0] || context.velocity_scale[1] != frame.velocity_scale[1]) {
        if (const xess_result_t r = lib.velocity_scale(context.handle, frame.velocity_scale[0], frame.velocity_scale[1]); failed(r)) {
            error = "XeSS refuses the velocity scale: " + result_name(r);
            return false;
        }
        context.velocity_scale[0] = frame.velocity_scale[0];
        context.velocity_scale[1] = frame.velocity_scale[1];
        context.velocity_set = true;
    }
    const rhi::NativeTexture textures[] = {{frame.color, rhi::ResourceState::ShaderRead}, {frame.depth, rhi::ResourceState::ShaderRead}, {frame.motion, rhi::ResourceState::ShaderRead},
                                           {frame.mask, rhi::ResourceState::ShaderRead}, {frame.output, rhi::ResourceState::ShaderWrite}};
    ExecuteCall call;
    call.context = &context;
    call.frame = &frame;
    if (list.run_native(textures, record_execute, &call)) return true;
    error = failed(call.result) ? "XeSS refuses the frame: xessD3D12Execute answered " + result_name(call.result) : std::string("the command list hands XeSS no D3D12 list");
    return false;
}

std::uint32_t xess_calls_elsewhere(XessContext* context) noexcept {
    if (context == nullptr) return 0;
    const std::lock_guard lock(context->calls);
    return context->calls_elsewhere;
}

void xess_destroy(XessContext* context, bool in_flight) noexcept {
    if (context == nullptr) return;
    if (context->handle != nullptr) {
        if (in_flight && context->device != nullptr) context->device->wait_idle();
        const std::lock_guard lock(context->calls);
        (void)library().destroy(context->handle);
    }
    delete context;
}

#else

struct XessContext {};

std::string xess_library_refusal() {
#if defined(_WIN32)
    return "this Windows build was configured without XeSS (cmake/JageXess.cmake)";
#else
    return "XeSS needs libxess.dll, which exists for Windows only";
#endif
}

bool xess_prepare(XessContext*& context, rhi::Device& device, std::uint32_t display_width, std::uint32_t display_height, std::uint32_t render_width,
                  std::uint32_t render_height, UpscalerMode mode, std::string& error) {
    (void)context;
    (void)device;
    (void)display_width;
    (void)display_height;
    (void)render_width;
    (void)render_height;
    (void)mode;
    error = xess_library_refusal();
    return false;
}

bool xess_execute(XessContext& context, rhi::CommandList& list, const XessFrame& frame, std::string& error) {
    (void)context;
    (void)list;
    (void)frame;
    error = xess_library_refusal();
    return false;
}

std::uint32_t xess_calls_elsewhere(XessContext* context) noexcept {
    (void)context;
    return 0;
}

void xess_destroy(XessContext* context, bool) noexcept { delete context; }

#endif

}  // namespace jage::renderer
