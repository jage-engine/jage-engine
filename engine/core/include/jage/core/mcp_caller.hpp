#pragma once
#include <string_view>

namespace jage::core {

// Set to 1 on an engine child started inside an MCP call: that process serves the MCP client too (manual 14, "Programs a command starts").
inline constexpr std::string_view kMcpCallerVariable = "JAGE_MCP_CALLER";

// While one lives on a thread, the commands that thread runs serve an MCP client; nested commands and an in-process jage command inherit it.
class McpCallScope {
public:
    McpCallScope() noexcept;
    ~McpCallScope();
    McpCallScope(const McpCallScope&) = delete;
    McpCallScope& operator=(const McpCallScope&) = delete;
};
// Inside an McpCallScope on this thread, or in a process started with JAGE_MCP_CALLER=1.
[[nodiscard]] bool mcp_call() noexcept;
// The scopes on this thread alone, for platform::CallMarks, which sets them again where the call's work runs.
[[nodiscard]] int thread_mcp_calls() noexcept;
void set_thread_mcp_calls(int scopes) noexcept;

}  // namespace jage::core
