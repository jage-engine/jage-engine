// EGL 1.4 for the GL device: libEGL and the GLES library opened at run time, so nothing is linked and no header is needed.
#include <dlfcn.h>

#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <vector>

#include "gl_context.hpp"
#include "jage/platform/process.hpp"

namespace jage::rhi::gles {
namespace {

using EGLBoolean = unsigned int;
using EGLenum = unsigned int;
using EGLint = std::int32_t;
using EGLDisplay = void*;
using EGLConfig = void*;
using EGLContext = void*;
using EGLSurface = void*;

constexpr EGLint EGL_CONTEXT_LOST = 0x300E, EGL_NONE = 0x3038;
constexpr EGLint EGL_EXTENSIONS = 0x3055, EGL_VENDOR = 0x3053;
constexpr EGLint EGL_RENDERABLE_TYPE = 0x3040, EGL_OPENGL_ES3_BIT = 0x0040, EGL_SURFACE_TYPE = 0x3033, EGL_PBUFFER_BIT = 0x0001;
constexpr EGLint EGL_RED_SIZE = 0x3024, EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022, EGL_ALPHA_SIZE = 0x3021, EGL_DEPTH_SIZE = 0x3025, EGL_STENCIL_SIZE = 0x3026;
constexpr EGLenum EGL_OPENGL_ES_API = 0x30A0;
constexpr EGLint EGL_CONTEXT_MAJOR_VERSION = 0x3098, EGL_CONTEXT_MINOR_VERSION = 0x30FB, EGL_CONTEXT_OPENGL_DEBUG = 0x31B0;
constexpr EGLint EGL_CONTEXT_FLAGS_KHR = 0x30FC, EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR = 0x0001;
constexpr EGLint EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056;
#if !defined(__ANDROID__)
constexpr EGLenum EGL_PLATFORM_SURFACELESS_MESA = 0x31DD;
#endif

struct Egl {
    void* (*eglGetProcAddress)(const char*) = nullptr;
    EGLDisplay (*eglGetDisplay)(void*) = nullptr;
    EGLBoolean (*eglInitialize)(EGLDisplay, EGLint*, EGLint*) = nullptr;
    EGLBoolean (*eglTerminate)(EGLDisplay) = nullptr;
    const char* (*eglQueryString)(EGLDisplay, EGLint) = nullptr;
    EGLBoolean (*eglChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    EGLBoolean (*eglBindAPI)(EGLenum) = nullptr;
    EGLContext (*eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLBoolean (*eglDestroyContext)(EGLDisplay, EGLContext) = nullptr;
    EGLSurface (*eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint*) = nullptr;
    EGLSurface (*eglCreateWindowSurface)(EGLDisplay, EGLConfig, void*, const EGLint*) = nullptr;
    EGLBoolean (*eglDestroySurface)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    EGLBoolean (*eglSwapBuffers)(EGLDisplay, EGLSurface) = nullptr;
    EGLBoolean (*eglSwapInterval)(EGLDisplay, EGLint) = nullptr;
    EGLint (*eglGetError)() = nullptr;
    EGLBoolean (*eglQuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint*) = nullptr;
    EGLBoolean (*eglReleaseThread)() = nullptr;
    EGLDisplay (*eglGetPlatformDisplayEXT)(EGLenum, void*, const EGLint*) = nullptr;
    EGLBoolean (*eglPresentationTimeANDROID)(EGLDisplay, EGLSurface, std::int64_t) = nullptr;
};

template <typename F>
bool sym(void* lib, const char* name, F& out) {
    out = reinterpret_cast<F>(dlsym(lib, name));
    return out != nullptr;
}

bool listed(const char* list, std::string_view name) noexcept {
    if (list == nullptr) return false;
    std::string_view rest(list);
    while (!rest.empty()) {
        const std::size_t space = rest.find(' ');
        if (rest.substr(0, space) == name) return true;
        if (space == std::string_view::npos) break;
        rest.remove_prefix(space + 1);
    }
    return false;
}

std::string egl_error_text(EGLint code) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "EGL error 0x%04X", static_cast<unsigned>(code));
    return buf;
}

// A context of the device's share group, current on one worker thread: no surface with EGL_KHR_surfaceless_context, else its own 1x1 pbuffer.
class EglWorker final : public GlWorkerContext {
public:
    EglWorker(const Egl& egl, EGLDisplay display, EGLContext context, EGLSurface surface) : egl_(egl), display_(display), context_(context), surface_(surface) {}
    ~EglWorker() override {
        if (surface_ != nullptr) egl_.eglDestroySurface(display_, surface_);
        egl_.eglDestroyContext(display_, context_);
    }
    EglWorker(const EglWorker&) = delete;
    EglWorker& operator=(const EglWorker&) = delete;
    bool make_current(std::string& error) override {
        // the bound API is per thread
        if (egl_.eglBindAPI(EGL_OPENGL_ES_API) == 0) { error = "eglBindAPI(OpenGL ES) failed: " + egl_error_text(note(egl_.eglGetError())); return false; }
        if (egl_.eglMakeCurrent(display_, surface_, surface_, context_) != 0) return true;
        error = "eglMakeCurrent of a link worker's context failed: " + egl_error_text(note(egl_.eglGetError()));
        return false;
    }
    void release() override {
        egl_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
        egl_.eglReleaseThread();
    }
    bool lost() const noexcept override { return lost_; }

private:
    EGLint note(EGLint code) noexcept {
        if (code == EGL_CONTEXT_LOST) lost_ = true;
        return code;
    }
    const Egl& egl_;
    EGLDisplay display_;
    EGLContext context_;
    EGLSurface surface_;
    bool lost_ = false;
};

struct GlLibraries {
    void* egl = nullptr;
    void* gles = nullptr;
};

// opened once and never closed: a GL driver keeps state past eglTerminate that unloading it would leak
const GlLibraries& gl_libraries() {
    static const GlLibraries libs = [] {
        GlLibraries l;
#if defined(__ANDROID__)
        l.egl = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
        l.gles = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL);
        if (l.gles == nullptr) l.gles = dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
#else
        l.egl = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
        l.gles = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_LOCAL);
#endif
        return l;
    }();
    return libs;
}

class EglContext final : public GlContext {
public:
    ~EglContext() override {
        if (display_ != nullptr) {
            egl_.eglMakeCurrent(display_, nullptr, nullptr, nullptr);
            if (base_ != nullptr) egl_.eglDestroySurface(display_, base_);
            if (context_ != nullptr) egl_.eglDestroyContext(display_, context_);
            egl_.eglTerminate(display_);
            egl_.eglReleaseThread();
        }
    }

    bool open(const GlContextDesc& desc, std::string& error) {
        lib_ = gl_libraries().egl;
        gles_ = gl_libraries().gles;
        if (lib_ == nullptr) { error = "no EGL library (libEGL) on this machine"; return false; }
        const bool ok = sym(lib_, "eglGetProcAddress", egl_.eglGetProcAddress) && sym(lib_, "eglGetDisplay", egl_.eglGetDisplay) &&
                        sym(lib_, "eglInitialize", egl_.eglInitialize) && sym(lib_, "eglTerminate", egl_.eglTerminate) && sym(lib_, "eglQueryString", egl_.eglQueryString) &&
                        sym(lib_, "eglChooseConfig", egl_.eglChooseConfig) && sym(lib_, "eglBindAPI", egl_.eglBindAPI) && sym(lib_, "eglCreateContext", egl_.eglCreateContext) &&
                        sym(lib_, "eglDestroyContext", egl_.eglDestroyContext) && sym(lib_, "eglCreatePbufferSurface", egl_.eglCreatePbufferSurface) &&
                        sym(lib_, "eglCreateWindowSurface", egl_.eglCreateWindowSurface) && sym(lib_, "eglDestroySurface", egl_.eglDestroySurface) &&
                        sym(lib_, "eglMakeCurrent", egl_.eglMakeCurrent) && sym(lib_, "eglSwapBuffers", egl_.eglSwapBuffers) && sym(lib_, "eglSwapInterval", egl_.eglSwapInterval) &&
                        sym(lib_, "eglGetError", egl_.eglGetError) && sym(lib_, "eglQuerySurface", egl_.eglQuerySurface) && sym(lib_, "eglReleaseThread", egl_.eglReleaseThread);
        if (!ok) { error = "the EGL library lacks an EGL 1.4 entry"; return false; }
#if !defined(__ANDROID__)
        // Linux runs the device for tests without a window system: Mesa's surfaceless platform
        if (listed(egl_.eglQueryString(nullptr, EGL_EXTENSIONS), "EGL_MESA_platform_surfaceless"))
            egl_.eglGetPlatformDisplayEXT = reinterpret_cast<decltype(egl_.eglGetPlatformDisplayEXT)>(egl_.eglGetProcAddress("eglGetPlatformDisplayEXT"));
        if (egl_.eglGetPlatformDisplayEXT != nullptr) display_ = egl_.eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, nullptr, nullptr);
#endif
        if (display_ == nullptr) display_ = egl_.eglGetDisplay(nullptr);
        EGLint major = 0, minor = 0;
        if (display_ == nullptr || egl_.eglInitialize(display_, &major, &minor) == 0) { error = "eglInitialize failed: " + egl_error_text(egl_.eglGetError()); display_ = nullptr; return false; }
        if (major < 1 || (major == 1 && minor < 4)) { error = "EGL " + std::to_string(major) + "." + std::to_string(minor) + " is below 1.4"; return false; }
        extensions_ = egl_.eglQueryString(display_, EGL_EXTENSIONS) != nullptr ? egl_.eglQueryString(display_, EGL_EXTENSIONS) : "";
        const char* vendor = egl_.eglQueryString(display_, EGL_VENDOR);
        description_ = "EGL " + std::to_string(major) + "." + std::to_string(minor) + (vendor != nullptr ? std::string(" ") + vendor : std::string());
#if defined(__ANDROID__)
        constexpr EGLint EGL_WINDOW_BIT = 0x0004;
        const EGLint surface_types = EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
#else
        const EGLint surface_types = EGL_PBUFFER_BIT;
#endif
        const EGLint config_attribs[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, surface_types, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                         EGL_DEPTH_SIZE, 0, EGL_STENCIL_SIZE, 0, EGL_NONE};
        EGLint count = 0;
        if (egl_.eglChooseConfig(display_, config_attribs, &config_, 1, &count) == 0 || count == 0) { error = "no EGL config with OpenGL ES 3 and RGBA8"; return false; }
        if (egl_.eglBindAPI(EGL_OPENGL_ES_API) == 0) { error = "eglBindAPI(OpenGL ES) failed"; return false; }
        const bool create_context = major > 1 || minor >= 5 || has_extension("EGL_KHR_create_context");
        const bool egl15 = major > 1 || minor >= 5;
        const bool want_debug = desc.debug && create_context;
        for (int attempt = want_debug ? 0 : 1; attempt < 2; ++attempt) {
            const bool debug = attempt == 0;
            static constexpr EGLint kMinors[] = {2, 1, 0};
            for (const EGLint asked_minor : std::span<const EGLint>(kMinors).subspan(desc.es30_only ? 2 : 0)) {
                // EGL 1.4 without EGL_KHR_create_context knows only the client version (the same attribute as the major version)
                std::vector<EGLint> attribs = {EGL_CONTEXT_MAJOR_VERSION, 3};
                if (create_context) { attribs.push_back(EGL_CONTEXT_MINOR_VERSION); attribs.push_back(asked_minor); }
                // EGL 1.5 names the debug context itself, EGL 1.4 with EGL_KHR_create_context takes it as a context flag
                if (debug) { attribs.push_back(egl15 ? EGL_CONTEXT_OPENGL_DEBUG : EGL_CONTEXT_FLAGS_KHR); attribs.push_back(egl15 ? 1 : EGL_CONTEXT_OPENGL_DEBUG_BIT_KHR); }
                attribs.push_back(EGL_NONE);
                context_ = egl_.eglCreateContext(display_, config_, nullptr, attribs.data());
                if (context_ != nullptr) { attribs_ = std::move(attribs); break; }
            }
            if (context_ != nullptr) break;
        }
        if (context_ == nullptr) { error = "eglCreateContext for OpenGL ES 3 failed: " + egl_error_text(egl_.eglGetError()); return false; }
        if (!has_extension("EGL_KHR_surfaceless_context")) {
            const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
            base_ = egl_.eglCreatePbufferSurface(display_, config_, pb);
            if (base_ == nullptr) { error = "the context's 1x1 pbuffer failed: " + egl_error_text(egl_.eglGetError()); return false; }
        }
        if (!make_current(nullptr)) { error = "eglMakeCurrent failed: " + egl_error_text(egl_.eglGetError()); return false; }
        if (has_extension("EGL_ANDROID_presentation_time"))
            egl_.eglPresentationTimeANDROID = reinterpret_cast<decltype(egl_.eglPresentationTimeANDROID)>(egl_.eglGetProcAddress("eglPresentationTimeANDROID"));
        return true;
    }

    void* proc(const char* name) const noexcept override {
        if (gles_ != nullptr)
            if (void* p = dlsym(gles_, name)) return p;
        return egl_.eglGetProcAddress(name);
    }
    bool has_extension(std::string_view name) const noexcept override { return listed(extensions_.c_str(), name); }
    std::string description() const override { return description_; }

    GlSurface create_pbuffer(std::uint32_t width, std::uint32_t height, std::string& error) override {
        const EGLint pb[] = {EGL_WIDTH, static_cast<EGLint>(width), EGL_HEIGHT, static_cast<EGLint>(height), EGL_NONE};
        EGLSurface s = egl_.eglCreatePbufferSurface(display_, config_, pb);
        if (s == nullptr) error = "eglCreatePbufferSurface failed: " + egl_error_text(note(egl_.eglGetError()));
        return s;
    }
    GlSurface create_window_surface(void* native_window, std::string& error) override {
        EGLSurface s = egl_.eglCreateWindowSurface(display_, config_, native_window, nullptr);
        if (s == nullptr) error = "eglCreateWindowSurface failed: " + egl_error_text(note(egl_.eglGetError()));
        return s;
    }
    void destroy_surface(GlSurface surface) override {
        if (surface == nullptr) return;
        if (current_ == surface) (void)make_current(nullptr);
        egl_.eglDestroySurface(display_, surface);
    }
    bool make_current(GlSurface surface) override {
        EGLSurface s = surface != nullptr ? surface : base_;
        if (egl_.eglMakeCurrent(display_, s, s, context_) == 0) { (void)note(egl_.eglGetError()); return false; }
        current_ = surface;
        return true;
    }
    bool swap(GlSurface surface, std::string& error) override {
        if (egl_.eglSwapBuffers(display_, surface) != 0) return true;
        error = "eglSwapBuffers failed: " + egl_error_text(note(egl_.eglGetError()));
        return false;
    }
    void swap_interval(std::uint32_t count) override { egl_.eglSwapInterval(display_, static_cast<EGLint>(count)); }
    bool surface_size(GlSurface surface, std::uint32_t& width, std::uint32_t& height) const override {
        EGLint w = 0, h = 0;
        if (egl_.eglQuerySurface(display_, surface, EGL_WIDTH, &w) == 0 || egl_.eglQuerySurface(display_, surface, EGL_HEIGHT, &h) == 0) return false;
        width = static_cast<std::uint32_t>(w);
        height = static_cast<std::uint32_t>(h);
        return true;
    }
    bool has_presentation_time() const noexcept override { return egl_.eglPresentationTimeANDROID != nullptr; }
    bool set_presentation_time(GlSurface surface, std::int64_t ns, std::string& error) override {
        if (egl_.eglPresentationTimeANDROID == nullptr) { error = "no EGL_ANDROID_presentation_time"; return false; }
        if (egl_.eglPresentationTimeANDROID(display_, surface, ns) != 0) return true;
        error = "eglPresentationTimeANDROID failed: " + egl_error_text(note(egl_.eglGetError()));
        return false;
    }
    bool lost() const noexcept override { return lost_; }
    std::unique_ptr<GlWorkerContext> create_worker(std::string& error) override {
        std::string forced;
        if (platform::get_fault_switch("JAGE_GLES_SHARED_CONTEXT_FAILS", forced) && forced == "1") { error = "the display refuses a shared context (JAGE_GLES_SHARED_CONTEXT_FAILS=1)"; return nullptr; }
        // the device context's attributes, so version and debug flag match
        EGLContext context = egl_.eglCreateContext(display_, config_, context_, attribs_.data());
        if (context == nullptr) { error = "eglCreateContext with the device's context shared failed: " + egl_error_text(egl_.eglGetError()); return nullptr; }
        EGLSurface surface = nullptr;
        if (!has_extension("EGL_KHR_surfaceless_context")) {
            const EGLint pb[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
            surface = egl_.eglCreatePbufferSurface(display_, config_, pb);
            if (surface == nullptr) {
                error = "a link worker's 1x1 pbuffer failed: " + egl_error_text(egl_.eglGetError());
                egl_.eglDestroyContext(display_, context);
                return nullptr;
            }
        }
        return std::make_unique<EglWorker>(egl_, display_, context, surface);
    }

private:
    EGLint note(EGLint code) noexcept {
        if (code == EGL_CONTEXT_LOST) lost_ = true;
        return code;
    }
    Egl egl_;
    void* lib_ = nullptr;
    void* gles_ = nullptr;
    EGLDisplay display_ = nullptr;
    EGLConfig config_ = nullptr;
    EGLContext context_ = nullptr;
    EGLSurface base_ = nullptr;
    GlSurface current_ = nullptr;
    std::vector<EGLint> attribs_;  // the device context's attribute list, for the worker contexts
    std::string extensions_, description_;
    bool lost_ = false;
};

}  // namespace

std::unique_ptr<GlContext> GlContext::create(const GlContextDesc& desc, std::string& error) {
    auto ctx = std::make_unique<EglContext>();
    if (!ctx->open(desc, error)) return nullptr;
    return ctx;
}

}  // namespace jage::rhi::gles
