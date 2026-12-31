#include <thread>

#include "jage/platform/web.hpp"

// every build that is not wasm32: no JavaScript host
namespace jage::platform::web {

HostInfo host_info() noexcept {
    HostInfo h;
    h.logical_cores = std::thread::hardware_concurrency();
    return h;
}

const char* canvas_selector() noexcept { return "#canvas"; }
bool run_presenter(PresenterFrame, void*) noexcept { return false; }
bool start_canvas_thread(void (*fn)(void*), void* arg, ThreadHandle& out) noexcept { return start_thread_with_stack(ThreadKind::Work, std::size_t{1} << 20, fn, arg, out); }

bool fetch_bytes(std::string_view, std::vector<std::byte>&, std::string& error) {
    error = "no page to fetch from: a native build reads its files";
    return false;
}

bool request(std::string_view, std::string_view, std::string_view, std::span<const std::uint8_t>, int, WebAnswer&) { return false; }

bool fetch_to_file(std::string_view, std::string_view, std::string& error) {
    error = "no page to fetch from: a native build reads its files";
    return false;
}

const char* persistent_root() noexcept { return ""; }
bool flush_persistent(double) noexcept { return false; }
void request_fullscreen(bool) noexcept {}
void request_pointer_lock(bool) noexcept {}

}  // namespace jage::platform::web
