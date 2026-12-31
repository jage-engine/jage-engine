#pragma once
// The JavaScript host of a wasm32 build (manual 04, "Web"): a page, a Web Worker or Node; every native build reports Native.
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/platform/thread.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform::web {

enum class Host : std::uint8_t { Native, Page, Worker, Node };

struct HostInfo {
    Host host = Host::Native;
    bool shared_memory = false;          // SharedArrayBuffer exists, so pthreads run on Web Workers
    bool cross_origin_isolated = false;  // the page was served with COOP same-origin and COEP; always false under Node
    std::uint32_t logical_cores = 0;     // navigator.hardwareConcurrency, the native core count elsewhere
};

[[nodiscard]] HostInfo host_info() noexcept;
[[nodiscard]] constexpr const char* host_name(Host host) noexcept {
    switch (host) {
        case Host::Native: return "native";
        case Host::Page: return "page";
        case Host::Worker: return "worker";
        case Host::Node: return "node";
    }
    return "native";
}

// The CSS selector of the player's canvas in the engine's page; emdawnwebgpu's surface and the WebGL context take it.
[[nodiscard]] const char* canvas_selector() noexcept;

// Called once a display frame on the thread that owns the canvas; false ends the frames.
using PresenterFrame = bool (*)(double time_ms, void* user);
// Hands the calling thread to its event loop and calls `frame` once a display frame (requestAnimationFrame, a 60 Hz timer where a host
// has none); the thread ends after the frame that returns false. Never returns on wasm32; false at once on a native build.
bool run_presenter(PresenterFrame frame, void* user) noexcept;
// A thread that owns the canvas (transferred from the thread that holds it, the module's main by default): the presenter's thread.
[[nodiscard]] bool start_canvas_thread(void (*fn)(void*), void* arg, ThreadHandle& out) noexcept;

// A file of the page's origin fetched into memory (packs, the project's data); false with the reason when the fetch failed.
[[nodiscard]] bool fetch_bytes(std::string_view url, std::vector<std::byte>& out, std::string& error);
// The same, written to `path` in the module's in-memory file system, where the engine's file calls read it.
[[nodiscard]] bool fetch_to_file(std::string_view url, std::string_view path, std::string& error);
// One HTTP request of a page through the browser: its trust store, its cookies' rules, its redirects, and a server of another origin answers
// only where it allows the page's (CORS). `headers` holds "name: value\r\n" lines. False without an answer, `timed_out` when timeout_ms ran out.
struct WebAnswer {
    int status = 0;
    std::string headers;  // the answer's lines, "name: value\r\n"
    std::vector<std::uint8_t> body;
    bool timed_out = false;
};
[[nodiscard]] bool request(std::string_view method, std::string_view url, std::string_view headers, std::span<const std::uint8_t> body, int timeout_ms, WebAnswer& out);

// A page module's persistent data lives under this folder of the in-memory file system, loaded from the origin private file system
// before main() and written back when the tab is hidden, when the page goes and on flush_persistent(); empty on other hosts.
[[nodiscard]] const char* persistent_root() noexcept;
// Writes the persistent folder to the origin private file system now and waits up to `timeout_seconds`; false when it failed, timed
// out or the host keeps no such data (Node, native builds, a page without the origin private file system).
[[nodiscard]] bool flush_persistent(double timeout_seconds) noexcept;

// The page's requests on behalf of the game, run on the page's main thread inside the user's next gesture where the browser asks one.
void request_fullscreen(bool on) noexcept;
void request_pointer_lock(bool on) noexcept;

}  // namespace jage::platform::web

JAGE_FP_STRICT_END
