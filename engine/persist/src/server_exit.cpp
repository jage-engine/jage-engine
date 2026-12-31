// The exit request and the termination signal of a server's process (manual 33).
#include "jage/persist/server_exit.hpp"

#include <atomic>
#include <cstdint>

#include "jage/platform/termination.hpp"

namespace jage::persist {
namespace {

std::atomic<bool> g_exit{false};
std::atomic<int> g_exit_code{0};
std::atomic<std::uint32_t> g_terminate_seen{0};  // the termination count answered
std::atomic<int> g_servers{0};

// termination requests the hosted servers have not answered
bool termination_pending() noexcept { return g_terminate_seen.load() != platform::termination_count(); }

}  // namespace

bool take_termination() noexcept { const std::uint32_t now = platform::termination_count(); return g_terminate_seen.exchange(now) != now; }

void request_exit(int code) noexcept {
    g_exit_code.store(code);
    g_exit.store(true);
}

void server_attached() noexcept { g_servers.fetch_add(1); }
void server_gone() noexcept { g_servers.fetch_sub(1); }

bool exit_requested(int& code) noexcept {
    if (g_exit.load()) {
        code = g_exit_code.load();
        return true;
    }
    // a termination with no server to drain ends the process at once
    if (g_servers.load() == 0 && termination_pending()) {
        code = 0;
        return true;
    }
    return false;
}

void clear_exit_request() noexcept {
    g_exit.store(false);
    g_terminate_seen.store(platform::termination_count());
}

TerminationDrain::TerminationDrain() { platform::install_termination_handler(); }
TerminationDrain::~TerminationDrain() { platform::restore_termination_handler(); }

}  // namespace jage::persist
