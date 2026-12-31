#include "jage/core/mcp_caller.hpp"

#include <cstdlib>

namespace jage::core {
namespace {
constinit thread_local int t_mcp_calls = 0;

bool started_for_mcp() noexcept {
    static const bool marked = [] {
        const char* v = std::getenv(kMcpCallerVariable.data());
        return v != nullptr && std::string_view(v) == "1";
    }();
    return marked;
}
}  // namespace

McpCallScope::McpCallScope() noexcept { ++t_mcp_calls; }
McpCallScope::~McpCallScope() { --t_mcp_calls; }
bool mcp_call() noexcept { return t_mcp_calls != 0 || started_for_mcp(); }
int thread_mcp_calls() noexcept { return t_mcp_calls; }
void set_thread_mcp_calls(int scopes) noexcept { t_mcp_calls = scopes; }

}  // namespace jage::core
