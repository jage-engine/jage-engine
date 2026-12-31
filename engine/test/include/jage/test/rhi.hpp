#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <source_location>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/rhi/device_class.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/gpu.hpp"
#include "jage/test/reference.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace jage::test {

// True when a non-null backend matching `backend` (or any non-null backend when `backend == Backend::Null`) is listed by the RHI, or for
// `Backend::Gles` when an OpenGL ES 3 driver answers.
[[nodiscard]] inline bool has_native_backend(rhi::Backend backend = rhi::Backend::Null) {
    if (backend == rhi::Backend::Gles) {
        if (rhi::native_devices_hidden()) return false;
        static const bool driver = [] { rhi::DeviceFacts facts; return rhi::gles_device_facts(facts, rhi::FactsProbe::Minimal); }();  // never listed: asked once
        return driver;
    }
    for (const rhi::Backend b : rhi::available_backends()) {
        if (b == rhi::Backend::Null) continue;
        if (backend == rhi::Backend::Null || backend == b) return true;
    }
    return false;
}

// Like `has_native_backend`, consulting `graphics_device_declared()`: declared and absent fails the test;
// not declared prints "no graphics device: <what> is not checked" and returns false.
[[nodiscard]] inline bool require_native_backend(std::string_view what = "this test",
                                                 rhi::Backend backend = rhi::Backend::Null,
                                                 std::source_location where = std::source_location::current()) {
    return require_graphics_device(has_native_backend(backend), what, where);
}

// Fails the test it is declared in when, while it lives, a validation layer reported a message or a pipeline failed to build.
struct QuietDevices {
    std::uint64_t messages = rhi::validation_count_in_process().messages, failures = rhi::pipeline_failures_in_process();
    std::source_location where;
    explicit QuietDevices(std::source_location at = std::source_location::current()) : where(at) {}
    QuietDevices(const QuietDevices&) = delete;
    QuietDevices& operator=(const QuietDevices&) = delete;
    ~QuietDevices() {
        const std::uint64_t m = rhi::validation_count_in_process().messages - messages, f = rhi::pipeline_failures_in_process() - failures;
        if (m != 0 || f != 0) std::printf("    %llu validation messages, %llu failed pipeline builds\n", static_cast<unsigned long long>(m), static_cast<unsigned long long>(f));
        check(m == 0 && f == 0, "no validation message and no failed pipeline build", where);
    }
};

// The texts of the rhi subsystem's Error diagnostics while it lives (the process has one listener).
class RhiErrors {
public:
    RhiErrors() { core::set_diagnostic_listener(&RhiErrors::on, this, nullptr); }
    ~RhiErrors() { core::set_diagnostic_listener(nullptr, nullptr, nullptr); }
    RhiErrors(const RhiErrors&) = delete;
    RhiErrors& operator=(const RhiErrors&) = delete;
    [[nodiscard]] std::string text() const { const std::scoped_lock hold(lock_); return text_; }
private:
    static void on(const core::Diagnostic& d, void* user, void*) {
        if (d.severity < core::Severity::Error || d.subsystem != "rhi") return;
        auto* self = static_cast<RhiErrors*>(user);
        const std::scoped_lock hold(self->lock_);
        self->text_.append("    rhi: ").append(d.message).append("\n");
    }
    mutable std::mutex lock_;
    std::string text_;
};

// Holds every thread that makes pipelines and passes off the frame: what `dev` asks for meanwhile is not made before `release` or the end.
class MakersHeld {
public:
    explicit MakersHeld(const rhi::Device& dev, std::source_location where = std::source_location::current()) : builds_(rhi::lazy_threads()) {
        for (rhi::OffFrameBuild& b : builds_)
            (void)b.ready(dev, [this] {
                entered_.fetch_add(1);
                while (!go_.load()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            });
        for (const HangDeadline deadline(120); entered_.load() < builds_.size() && deadline.open();) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        check(entered_.load() == builds_.size(), "every thread that makes passes is held", where);
    }
    ~MakersHeld() { release(); }
    MakersHeld(const MakersHeld&) = delete;
    MakersHeld& operator=(const MakersHeld&) = delete;
    void release() noexcept { go_.store(true); }
private:
    std::atomic<bool> go_{false};
    std::atomic<std::size_t> entered_{0};
    std::vector<rhi::OffFrameBuild> builds_;  // last: destroyed first, it waits for its builds
};

// The reference rule of a device's frames: the D3D12 files are WARP's, so a hardware D3D12 adapter compares by the hardware rule.
[[nodiscard]] inline ReferenceAdapter reference_adapter(const rhi::Capabilities& caps) noexcept {
    return caps.backend == rhi::Backend::D3D12 && !caps.software ? ReferenceAdapter::Hardware : ReferenceAdapter::Writer;
}

// Quietly attempts to create a native (non-null) graphics device matching `desc`; returns nullptr when none exists
// or creation fell back to Null. Shared fixtures pass `dev != nullptr` to `require_graphics_device` per test.
[[nodiscard]] inline std::unique_ptr<rhi::Device> try_create_native_device(const rhi::DeviceDesc& desc = {}) {
    if (!has_native_backend(desc.backend)) {
        if (desc.backend == rhi::Backend::Null || desc.backend == rhi::native_backend()) core::note_not_drawn(rhi::device_absence());
        return nullptr;
    }
    std::unique_ptr<rhi::Device> dev = rhi::create_device(desc);
    if (dev != nullptr && dev->capabilities().backend == rhi::Backend::Null) dev.reset();
    return dev;
}

[[nodiscard]] inline std::unique_ptr<rhi::Device> try_create_native_device(std::string_view name, bool validation = false) {
    rhi::DeviceDesc dd;
    dd.name = name;
    dd.validation = validation;
    return try_create_native_device(dd);
}

// Creates a native (non-null) graphics device with `desc`, consulting `graphics_device_declared()`: on failure,
// fails on a declared machine or prints "no graphics device: <what> is not checked" and returns nullptr.
[[nodiscard]] inline std::unique_ptr<rhi::Device> create_native_device(
    const rhi::DeviceDesc& desc = {}, std::string_view what = "this test",
    std::source_location where = std::source_location::current()) {
    std::unique_ptr<rhi::Device> dev = try_create_native_device(desc);
    (void)require_graphics_device(dev != nullptr, what, where);
    return dev;
}

[[nodiscard]] inline std::unique_ptr<rhi::Device> create_native_device(
    std::string_view name, bool validation = false, std::string_view what = "this test",
    std::source_location where = std::source_location::current()) {
    rhi::DeviceDesc dd;
    dd.name = name;
    dd.validation = validation;
    return create_native_device(dd, what, where);
}

// The GL class this process forces on every device (JAGE_RHI_DEVICE_CLASS; manual 08, "Forcing a class"), else None: a suite run under it tests the OpenGL ES device.
[[nodiscard]] inline rhi::DeviceClass forced_gles_class() {
    std::string error;
    const rhi::DeviceClass cls = rhi::forced_device_class(rhi::DeviceDesc{}, error);
    return rhi::is_gl_class(cls) ? cls : rhi::DeviceClass::None;
}

// True after one line when a GL class is forced: `what` is not checked under it, for `reason` (which names where it is checked instead).
[[nodiscard]] inline bool not_under_forced_gles(std::string_view what, std::string_view reason) {
    const rhi::DeviceClass cls = forced_gles_class();
    if (cls == rhi::DeviceClass::None) return false;
    const std::string_view name = rhi::device_class_name(cls);
    std::printf("    under the forced class %.*s: %.*s is not checked, %.*s\n", static_cast<int>(name.size()), name.data(), static_cast<int>(what.size()), what.data(),
                static_cast<int>(reason.size()), reason.data());
    return true;
}

// True after one line when the engine's driver list caps this machine's OpenGL ES driver below `cls` (manual 08, "Driver list"): `what` is
// not checked on `cls` here, which is no failure under JAGE_REQUIRE_GLES. `facts` are the driver's, read from a device of no class when null.
[[nodiscard]] inline bool gles_class_capped(rhi::DeviceClass cls, std::string_view what, const rhi::DeviceFacts* facts = nullptr) {
    rhi::DeviceFacts read;
    if (facts == nullptr && !rhi::gles_device_facts(read)) return false;
    std::string row;
    const rhi::DeviceClass cap = rhi::gles_class_cap(facts != nullptr ? *facts : read, &row);
    if (cap == rhi::DeviceClass::None || static_cast<int>(cls) >= static_cast<int>(cap)) return false;
    const std::string_view name = rhi::device_class_name(cls), capped = rhi::device_class_name(cap);
    std::printf("    %.*s is capped at %.*s on this driver (%s): %.*s is not checked on %.*s\n", static_cast<int>(name.size()), name.data(), static_cast<int>(capped.size()), capped.data(),
                row.c_str(), static_cast<int>(what.size()), what.data(), static_cast<int>(name.size()), name.data());
    return true;
}

// An OpenGL ES device of class `cls` with validation (manual 08, "OpenGL ES device"): nullptr where the driver list caps the driver below `cls`
// (gles_class_capped), or where there is no GL ES 3 driver, which fails under JAGE_REQUIRE_GLES and prints that `what` is not checked otherwise.
[[nodiscard]] inline std::unique_ptr<rhi::Device> create_gles_device(rhi::DeviceDesc dd, rhi::DeviceClass cls, std::string_view what = "this test", std::source_location where = std::source_location::current()) {
    dd.backend = rhi::Backend::Gles;
    dd.prefer_native = false;
    dd.validation = true;
    dd.device_class = cls;
    std::unique_ptr<rhi::Device> dev = rhi::create_device(dd);
    if (dev != nullptr && dev->capabilities().backend != rhi::Backend::Gles) dev.reset();
    if (dev == nullptr && cls != rhi::DeviceClass::None && gles_class_capped(cls, what)) return dev;
    if (dev == nullptr) {
        const char* req = std::getenv("JAGE_REQUIRE_GLES");
        const bool required = req != nullptr && std::string_view(req) != "0" && !std::string_view(req).empty();
        std::printf("    no OpenGL ES 3 driver here: %.*s is not checked on GL%s\n", static_cast<int>(what.size()), what.data(), required ? ", and JAGE_REQUIRE_GLES is set" : "");
        check(!required, "an OpenGL ES 3 device where JAGE_REQUIRE_GLES is set", where);
    }
    return dev;
}

[[nodiscard]] inline std::unique_ptr<rhi::Device> create_gles_device(rhi::DeviceClass cls, std::string_view what = "this test", std::source_location where = std::source_location::current()) {
    return create_gles_device(rhi::DeviceDesc{}, cls, what, where);
}

// Runs `render(attempt)` on `dev` (attempt 0, then 1) until it ends with no failed command buffer: a run whose every failure names the GPU's
// recovery (another process's hang discarded its frames) renders once more, so a discarded frame is never compared (judge_gpu). False when it failed.
inline bool render_without_recovery_loss(rhi::Device& dev, const std::function<void(int attempt)>& render, std::source_location where = std::source_location::current()) {
    int attempt = 0;
    const GpuVerdict v = judge_gpu(
        [&] {
            const GpuRun before{dev.gpu_errors(), dev.gpu_recovery_errors()};
            render(attempt++);
            dev.wait_idle();
            return GpuRun{dev.gpu_errors() - before.errors, dev.gpu_recovery_errors() - before.recovery};
        },
        [](std::string_view line) { std::printf("    %.*s\n", static_cast<int>(line.size()), line.data()); });
    check(!v.failed, "the GPU failed command buffers of the rendered frames", where);
    return !v.failed;
}

}  // namespace jage::test
