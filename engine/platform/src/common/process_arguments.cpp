// process_arguments: the command line an entry set when the system started the process without one, else the OS backend's (manual 04).
#include <atomic>
#include <cstdio>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/mcp_caller.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"

namespace jage::platform {
namespace {
struct Given {
    std::mutex mutex;
    std::vector<std::string> args;
};
Given& given() {
    static Given g;
    return g;
}
std::atomic<bool> g_development_app{false};
std::atomic<bool> g_fault_switches{true};
}  // namespace

bool fault_switches() noexcept { return g_fault_switches.load(std::memory_order_acquire); }

void set_fault_switches(bool on) noexcept { g_fault_switches.store(on, std::memory_order_release); }

bool get_fault_switch(std::string_view name, std::string& out) {
    out.clear();
    return fault_switches() && get_env(name, out);
}

bool graphics_device_declared() {
    std::string v;
    if (get_fault_switch("JAGE_RHI_NO_NATIVE_DEVICE", v) && v == "1") return false;
#if defined(__APPLE__) || defined(_WIN32)
    return true;
#else
    return get_env("JAGE_REQUIRE_VULKAN", v) && !v.empty() && v != "0";
#endif
}

bool development_app() noexcept { return g_development_app.load(std::memory_order_acquire); }

void set_development_app(bool development) noexcept { g_development_app.store(development, std::memory_order_release); }

void set_process_arguments(std::vector<std::string> args) {
    Given& g = given();
    const std::lock_guard lock(g.mutex);
    g.args = std::move(args);
}

std::vector<std::string> process_arguments() {
    Given& g = given();
    {
        const std::lock_guard lock(g.mutex);
        if (!g.args.empty()) return g.args;
    }
    return detail::system_process_arguments();
}

void detail::note_started(std::string_view program) {
    std::string dir;
    if (!get_env("JAGE_TEST_STARTS_DIR", dir) || dir.empty()) return;
    std::string line;
    for (const std::string& a : process_arguments()) {
        if (!line.empty()) line += '\x1f';
        line += a;
    }
    line += '\t';
    line += program;
    line += '\n';
    const std::string file = dir + "/" + std::to_string(current_process_id()) + ".txt";
    std::FILE* f = std::fopen(file.c_str(), "ab");
    if (f == nullptr) return;
    (void)std::fwrite(line.data(), 1, line.size(), f);
    (void)std::fclose(f);
}

std::span<const std::pair<std::string, std::string>> detail::mcp_marked(std::string_view program, std::span<const std::pair<std::string, std::string>> environment,
                                                                   std::vector<std::pair<std::string, std::string>>& storage) {
    if (!core::mcp_call() || !child_takes_secrets(program)) return environment;
    storage.assign(environment.begin(), environment.end());
    bool listed = false;
    for (auto& [name, value] : storage)
        if (name == core::kMcpCallerVariable) { value = "1"; listed = true; }
    if (!listed) storage.emplace_back(std::string(core::kMcpCallerVariable), "1");
    return storage;
}

}  // namespace jage::platform
