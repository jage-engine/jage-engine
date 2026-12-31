#include <emscripten/em_asm.h>
#include <emscripten/em_js.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#include <emscripten/threading.h>
#include <pthread.h>
#include <sys/stat.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <utility>

#include "jage/platform/confine.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/web.hpp"

// 0 page, 1 worker, 2 Node; a pthread of a page is a worker
EM_JS(int, jage_web_host_kind, (), {
    if (typeof process === 'object' && process.versions && process.versions.node) return 2;
    if (typeof window === 'object' && typeof document === 'object') return 0;
    return 1;
});
EM_JS(int, jage_web_shared_memory, (), { return typeof SharedArrayBuffer === 'function' ? 1 : 0; });
EM_JS(int, jage_web_cross_origin_isolated, (), { return globalThis.crossOriginIsolated === true ? 1 : 0; });

extern "C" void jage_web_presenter(jage::platform::web::PresenterFrame frame, void* user);
extern "C" int jage_web_flush_persistent(std::int32_t* flag);
extern "C" std::byte* jage_web_fetch(const char* url, std::int32_t* size, std::int32_t* status);
extern "C" std::uint8_t* jage_web_request(const char* method, const char* url, const char* fields, const std::uint8_t* body, std::int32_t length, std::int32_t timeout_ms, std::int32_t* status,
                                          std::int32_t* size, char** answer);

namespace jage::platform::web {
namespace {

struct CanvasStart {
    void (*fn)(void*);
    void* arg;
    CallMarks marks;
};

void* canvas_entry(void* p) {
    CanvasStart s = std::move(*static_cast<CanvasStart*>(p));
    delete static_cast<CanvasStart*>(p);
    thread_local std::optional<CallMarksScope> as_started;  // of the thread: run_presenter leaves this frame without its destructors
    as_started.emplace(std::move(s.marks));
    s.fn(s.arg);
    return nullptr;
}

void fullscreen_on_main(int on) {
    if (on != 0) {
        EmscriptenFullscreenStrategy strategy{};
        strategy.scaleMode = EMSCRIPTEN_FULLSCREEN_SCALE_DEFAULT;
        strategy.canvasResolutionScaleMode = EMSCRIPTEN_FULLSCREEN_CANVAS_SCALE_NONE;
        strategy.filteringMode = EMSCRIPTEN_FULLSCREEN_FILTERING_DEFAULT;
        (void)emscripten_request_fullscreen_strategy(canvas_selector(), true, &strategy);
    } else {
        (void)emscripten_exit_fullscreen();
    }
}

void pointer_lock_on_main(int on) {
    if (on != 0) (void)emscripten_request_pointerlock(canvas_selector(), true);
    else (void)emscripten_exit_pointerlock();
}

}  // namespace

HostInfo host_info() noexcept {
    HostInfo h;
    const int kind = jage_web_host_kind();
    h.host = kind == 0 ? Host::Page : kind == 1 ? Host::Worker : Host::Node;
    h.shared_memory = jage_web_shared_memory() != 0;
    h.cross_origin_isolated = jage_web_cross_origin_isolated() != 0;
    const int cores = emscripten_num_logical_cores();
    h.logical_cores = cores > 0 ? static_cast<std::uint32_t>(cores) : 1u;
    return h;
}

const char* canvas_selector() noexcept { return "#canvas"; }

bool run_presenter(PresenterFrame frame, void* user) noexcept {
    if (frame == nullptr) return false;
    jage_web_presenter(frame, user);
    emscripten_unwind_to_js_event_loop();
}

bool start_canvas_thread(void (*fn)(void*), void* arg, ThreadHandle& out) noexcept {
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) return false;
    bool ok = ::pthread_attr_setstacksize(&attr, std::size_t{1} << 20) == 0;
    if (host_info().host != Host::Node) emscripten_pthread_attr_settransferredcanvases(&attr, canvas_selector());
    auto* start = new (std::nothrow) CanvasStart{fn, arg, CallMarks::current()};
    pthread_t t{};
    ok = ok && start != nullptr && ::pthread_create(&t, &attr, &canvas_entry, start) == 0;
    ::pthread_attr_destroy(&attr);
    if (!ok) { delete start; return false; }
    std::memcpy(&out.native, &t, sizeof t < sizeof out.native ? sizeof t : sizeof out.native);
    out.joinable = true;
    return true;
}

bool fetch_bytes(std::string_view url, std::vector<std::byte>& out, std::string& error) {
    const std::string u(url);
    std::int32_t size = 0, status = 0;
    std::byte* p = jage_web_fetch(u.c_str(), &size, &status);
    if (p == nullptr) {
        if (status == -1) error = "no XMLHttpRequest in this host (a page's worker fetches; Node reads files)";
        else if (status == -2) error = "the request for " + u + " failed in the browser";
        else error = "the page answered " + std::to_string(status) + " for " + u;
        return false;
    }
    out.assign(p, p + size);
    std::free(p);
    return true;
}

bool request(std::string_view method, std::string_view url, std::string_view headers, std::span<const std::uint8_t> body, int timeout_ms, WebAnswer& out) {
    out = WebAnswer{};
    std::int32_t size = 0, status = 0;
    char* fields = nullptr;
    std::uint8_t* p = jage_web_request(std::string(method).c_str(), std::string(url).c_str(), std::string(headers).c_str(), body.data(), static_cast<std::int32_t>(body.size()), timeout_ms, &status, &size, &fields);
    out.timed_out = status == -3;
    if (p == nullptr) return false;
    out.status = status;
    out.body.assign(p, p + size);
    out.headers = fields;
    std::free(p);
    std::free(fields);
    return true;
}

bool fetch_to_file(std::string_view url, std::string_view path, std::string& error) {
    std::vector<std::byte> bytes;
    if (!fetch_bytes(url, bytes, error)) return false;
    const std::string target(path);
    for (std::size_t slash = target.find('/', 1); slash != std::string::npos; slash = target.find('/', slash + 1))
        (void)::mkdir(target.substr(0, slash).c_str(), 0755);
    std::FILE* f = std::fopen(target.c_str(), "wb");
    if (f == nullptr) { error = "cannot write " + target; return false; }
    const bool ok = bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    const bool closed = std::fclose(f) == 0;
    if (!ok || !closed) { error = "cannot write " + target; return false; }
    return true;
}

const char* persistent_root() noexcept { return host_info().host == Host::Node ? "" : "/persistent"; }

bool flush_persistent(double timeout_seconds) noexcept {
    if (host_info().host == Host::Node) return false;
    // the page writes the outcome later than a timeout may end this call: the word stays alive until it came
    auto* done = new (std::nothrow) std::atomic<std::int32_t>{0};
    if (done == nullptr) return false;
    if (jage_web_flush_persistent(reinterpret_cast<std::int32_t*>(done)) == 0) { delete done; return false; }
    const std::int64_t end = monotonic_ns() + static_cast<std::int64_t>(timeout_seconds * 1e9);
    while (done->load(std::memory_order_acquire) == 0 && monotonic_ns() < end) sleep_ns(1'000'000);
    const std::int32_t outcome = done->load(std::memory_order_acquire);
    if (outcome != 0) delete done;
    return outcome == 1;
}

void request_fullscreen(bool on) noexcept { emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, &fullscreen_on_main, on ? 1 : 0); }
void request_pointer_lock(bool on) noexcept { emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VI, &pointer_lock_on_main, on ? 1 : 0); }

}  // namespace jage::platform::web
