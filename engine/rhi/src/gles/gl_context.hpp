#pragma once
// The GL device's context: EGL with an OpenGL ES 3 context current on the device's own thread, and its link workers' contexts (manual 08, "OpenGL ES device").
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "gl_api.hpp"

namespace jage::rhi::gles {

using GlSurface = void*;  // an EGLSurface; null: the context's own surface (none with EGL_KHR_surfaceless_context, else a 1x1 pbuffer)

struct GlContextDesc {
    bool debug = false;      // a debug context, so KHR_debug reports
    bool es30_only = false;  // the gl30 class: an OpenGL ES 3.0 context is asked first
};

// A context of the same share group for one other thread: shader and program objects only.
class GlWorkerContext {
public:
    virtual ~GlWorkerContext() = default;                             // on the thread that owns the GlContext, after release()
    [[nodiscard]] virtual bool make_current(std::string& error) = 0;  // on the worker thread; false with EGL's error text
    virtual void release() = 0;                                       // on the worker thread: no context current, eglReleaseThread
    [[nodiscard]] virtual bool lost() const noexcept = 0;             // make_current answered EGL_CONTEXT_LOST
};

class GlContext {
public:
    virtual ~GlContext() = default;
    // Opens the library, the display and the context and makes it current on the calling thread; null with `error` set when any step fails.
    [[nodiscard]] static std::unique_ptr<GlContext> create(const GlContextDesc& desc, std::string& error);
    // The GL entry by name: the GLES library's symbol, else eglGetProcAddress.
    [[nodiscard]] virtual void* proc(const char* name) const noexcept = 0;
    [[nodiscard]] virtual bool has_extension(std::string_view name) const noexcept = 0;  // an EGL display extension
    [[nodiscard]] virtual std::string description() const = 0;                          // EGL vendor and version, for rhi-info

    [[nodiscard]] virtual GlSurface create_pbuffer(std::uint32_t width, std::uint32_t height, std::string& error) = 0;
    // An Android ANativeWindow*; elsewhere a native window the display's platform takes.
    [[nodiscard]] virtual GlSurface create_window_surface(void* native_window, std::string& error) = 0;
    virtual void destroy_surface(GlSurface surface) = 0;
    [[nodiscard]] virtual bool make_current(GlSurface surface) = 0;
    [[nodiscard]] virtual bool swap(GlSurface surface, std::string& error) = 0;
    virtual void swap_interval(std::uint32_t count) = 0;  // of the current surface
    [[nodiscard]] virtual bool surface_size(GlSurface surface, std::uint32_t& width, std::uint32_t& height) const = 0;
    [[nodiscard]] virtual bool has_presentation_time() const noexcept = 0;  // EGL_ANDROID_presentation_time
    // The time eglPresentationTimeANDROID gives the surface's next swap; false with `error` naming EGL's error.
    [[nodiscard]] virtual bool set_presentation_time(GlSurface surface, std::int64_t ns, std::string& error) = 0;
    [[nodiscard]] virtual bool lost() const noexcept = 0;  // an EGL call answered EGL_CONTEXT_LOST
    // A context of this one's share group; null with `error` naming EGL's error when the display refuses a shared context or its surface.
    [[nodiscard]] virtual std::unique_ptr<GlWorkerContext> create_worker(std::string& error) = 0;
};

}  // namespace jage::rhi::gles
