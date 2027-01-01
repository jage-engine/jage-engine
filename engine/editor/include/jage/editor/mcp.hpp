#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/frame_budget.hpp"
#include "jage/core/json.hpp"
#include "jage/debug/channel.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"

// The MCP server: JSON-RPC 2.0 over stdio, one message per line; every editor and CLI command is a tool.
namespace jage::editor {

// Full: every tool (`jage mcp`, an editor started with --attach). Channel: the tools the debug channel may carry (manual 44, "What the channel serves").
enum class ToolSurface : std::uint8_t { Full, Channel };

// A tool's class on the channel (manual 44): Open and Checked are served there (string arguments only below the project, Checked also
// refuses the arguments its entry names), Full only with --attach, None for a tool without a class, which is treated as Full.
enum class ChannelClass : std::uint8_t { None, Open, Checked, Full };
[[nodiscard]] ChannelClass channel_class(std::string_view tool) noexcept;
[[nodiscard]] std::vector<std::string_view> classified_tools();  // the tools the class table names
// Empty when the channel surface serves the call; else why only the full surface does (the tool, or an argument it was given).
[[nodiscard]] std::string full_surface_reason(std::string_view tool, const core::json::Value& args);
// The surface of the channel `jage editor` opens: Full only when its arguments hold --attach.
[[nodiscard]] ToolSurface attach_surface(std::span<const std::string_view> editor_args);

// What the starter of an MCP server lets its callers reach besides the open project and the start project (manual 14, "What an MCP caller reaches").
struct McpAllowance {
    std::vector<std::string> write;  // --allow: read and write
    std::vector<std::string> read;   // --allow-read
    bool no_code = false;            // --no-code: the tools that run project code are refused
};
class McpServer {
public:
    explicit McpServer(Session& session, ToolSurface surface = ToolSurface::Full, McpAllowance allowance = {})
        : session_(session), surface_(surface), allowance_(std::move(allowance)), start_(session.resolved_root()) {}
    // Handles one request line; returns the response line (empty for notifications).
    [[nodiscard]] std::string handle(std::string_view line);
    [[nodiscard]] core::json::Value tools() const;
    [[nodiscard]] core::json::Value resources() const;
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }
    // the responses of tool calls whose answer comes later (CommandResult::later), once each is ready; the open editor asks between frames
    [[nodiscard]] std::vector<std::string> poll();
    std::int64_t held_back_ns = 0;  // how long the next request waited for the frame's budget: its answer names it
    std::string docs_root;  // the repository or install root with docs/manual and docs/api
    // A client beside the person at the window: its calls run at a seat of its own, named after its clientInfo and `number` (manual 14, "Attach").
    void take_seat(std::uint32_t number);
    // The start project, which the callers may open again: the session's at construction unless the starter names another.
    void set_start_project(std::shared_ptr<const platform::ResolvedRoot> root) { start_ = std::move(root); roots_made_ = false; }
private:
    struct Waiting {
        core::json::Value id;
        LaterAnswer later;
        std::string held;           // a tool that runs only once the running save or an earlier edit of this client has ended, in the order it was called
        core::json::Value args;
        bool edits = false;         // an edit whose work still runs: this client's next edits wait for it
        bool shared = false;        // it moves everyone: the client's seat starts at the window again once it has answered
    };
    [[nodiscard]] core::json::Value call_tool(std::string_view name, const core::json::Value& args, bool& is_error, Waiting* waiting = nullptr);
    const McpRoots& roots();
    Session& session_;
    ToolSurface surface_;
    McpAllowance allowance_;
    std::shared_ptr<const platform::ResolvedRoot> start_;
    McpRoots roots_;
    bool roots_made_ = false;
    platform::Confinement game_;  // the one game folder this server has
    std::string game_name_, game_root_;
    bool game_made_ = false;
    [[nodiscard]] std::string game_folder_note(std::string_view name, const core::json::Value& args);
    bool initialized_ = false;
    std::uint64_t commands_revision_ = 0;
    std::uint32_t number_ = 0;  // 0: alone in its session, no seat
    Seat seat_;
    std::vector<Waiting> waiting_;
};

// Serves stdin until EOF and answers on `answers`, which the caller took before it opened a project; returns the exit code.
int serve_mcp_stdio(Session& session, platform::ProtocolOutput& answers, std::string_view docs_root, McpAllowance allowance = {});
[[nodiscard]] core::json::Value tool_input_schema(const EditorCommand& c);
// Parse the value of a jage edit key=value argument.
[[nodiscard]] core::json::Value typed_argument(std::string_view text);
// A console entry as an MCP logging notification (notifications/message), one line without the newline.
[[nodiscard]] std::string mcp_log_notification(core::Severity severity, std::string_view logger, std::string_view text);

// The open editor's MCP endpoint (manual 14, "Attach"): a debug channel handler (manual 44) running MCP lines on the main thread in pump() and
// streaming console entries; ToolSurface::Full for an editor started with --attach, else the channel surface.
class AttachServer {
public:
    AttachServer(Session& session, std::string docs_root, std::string discovery_file, ToolSurface surface = ToolSurface::Channel, McpAllowance allowance = {});
    ~AttachServer();  // closes the clients, stops the threads and removes the discovery file
    AttachServer(const AttachServer&) = delete;
    AttachServer& operator=(const AttachServer&) = delete;
    // Opens the debug channel and writes its discovery files (port, pid, token, project): `discovery_file` is the one `jage mcp --attach` reads.
    [[nodiscard]] bool start(std::string& error);
    void pump(core::FrameBudget* budget = nullptr);  // main thread: runs the requests that arrived, answers them and streams the console entries since the last pump
    void announce_restart(const std::string& state_file);  // tells the clients that this end is a restart: a bridge attaches again to the same discovery file
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::size_t clients() const;  // attached and authenticated

private:
    Session& session_;
    std::string docs_root_, file_;
    ToolSurface surface_;
    McpAllowance allowance_;
    std::shared_ptr<const platform::ResolvedRoot> start_;  // the project open when the server started
    std::uint64_t streamed_ = 0;  // the console sequence the clients have
    std::uint32_t seats_ = 0;     // the clients so far: each one's number
    std::unique_ptr<debug::Channel> channel_;
};
inline constexpr int kNotRun = -32001;  // the error of a request that an editor about to restart did not start: the next one takes it
[[nodiscard]] std::string default_attach_file();  // <local user data>/JAGE/editor-attach.json: the newest open editor
// `jage mcp --attach [<target>]`: bridges stdin and stdout to a target that proved the token (empty: default_attach_file) and to the one its restart brings.
int attach_mcp_stdio(std::string_view target);

}  // namespace jage::editor
