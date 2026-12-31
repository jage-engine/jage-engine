#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/frame_budget.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"

// The debug channel (manual 44): a loopback listener whose clients prove a token from an owner-only discovery file, then exchange lines with a handler.
namespace jage::debug {

enum class TargetKind : std::uint8_t { Editor, Play, Serve };
[[nodiscard]] std::string_view kind_name(TargetKind kind) noexcept;

inline constexpr int kProtocolMajor = 1, kProtocolMinor = 0;          // a client of another major is refused; any minor of this one is served
inline constexpr std::size_t kTokenBytes = 32;                        // 256 bits, written as 64 hex digits
inline constexpr std::size_t kMaxFirstLine = 4096;                    // bytes a client may send before its token is checked
inline constexpr std::size_t kMaxLine = std::size_t{16} << 20;        // an authenticated client's unfinished line
inline constexpr std::size_t kMaxUnauthenticated = 4;                 // clients that have not shown a token yet
inline constexpr std::size_t kMaxClients = 16;
inline constexpr int kFirstLineDeadlineMs = 5000;                     // after accept, and once more after the challenge, then the client is closed
inline constexpr int kSendTimeoutMs = 1000;                           // a client that stops reading costs the pumping thread at most this
inline constexpr int kLogLinesPerSecond = 10;                         // per kind of line (connections, token decisions); more are counted and summarised

inline constexpr std::size_t kNonceBytes = 32;                        // each side's challenge, 64 hex digits

// What a target says about itself once a client has proved the token (manual 44, "Hello and versions").
struct Hello {
    int major = 0, minor = 0;
    std::string engine, commit, build, profile, schema;  // build: the built game's id from its manifest, empty in the editor
    std::uint32_t pid = 0;
    TargetKind kind = TargetKind::Editor;
    std::string project, scene;
};
[[nodiscard]] Hello local_hello(TargetKind kind, std::string_view project, std::string_view scene);
[[nodiscard]] core::json::Value hello_json(const Hello& hello);
[[nodiscard]] bool parse_hello(const core::json::Value& v, Hello& out);
// The schema registry's types by name, each with its layout_fingerprint, folded in SHA-256 (hex).
[[nodiscard]] std::string schema_hash();
[[nodiscard]] std::string protocol_text(int major, int minor);
[[nodiscard]] bool parse_kind(std::string_view name, TargetKind& out) noexcept;
// The challenge: the target answers HMAC-SHA256(token, "jage-debug target" nonces), the client then HMAC-SHA256(token, "jage-debug client" nonces).
[[nodiscard]] std::string target_proof(std::string_view token, std::string_view client_nonce, std::string_view target_nonce);
[[nodiscard]] std::string client_proof(std::string_view token, std::string_view client_nonce, std::string_view target_nonce);
[[nodiscard]] bool is_nonce(std::string_view text) noexcept;  // 64 lower-case hex digits
[[nodiscard]] bool make_nonce(std::string& out);               // false without a secure random source

// One per authenticated client, called on the pumping thread.
class Handler {
public:
    virtual ~Handler() = default;
    [[nodiscard]] virtual std::string handle(std::string_view line) = 0;  // a request line in, the response line out (empty: none)
    virtual void held_back(std::int64_t ns) { (void)ns; }                 // the next line waited this long for the frame's budget
    [[nodiscard]] virtual bool initialized() const = 0;                   // broadcast lines go to it
    [[nodiscard]] virtual std::vector<std::string> poll() { return {}; }  // response lines of earlier requests that became ready since
};

struct ChannelOptions {
    TargetKind kind = TargetKind::Editor;
    std::string project;
    std::string directory;   // empty: discovery_directory()
    std::string extra_file;  // written and removed like <directory>/<pid>.json: the editor's --attach-file
    std::function<std::unique_ptr<Handler>()> make_handler;
    std::function<std::string()> scene;  // read on the pumping thread for each hello; empty: no scene
    int first_line_deadline_ms = kFirstLineDeadlineMs;
};

struct ChannelStats {
    std::uint64_t accepted = 0;
    std::uint64_t authenticated = 0;
    std::uint64_t refused = 0;              // a first line without the token
    std::uint64_t dropped_unauthenticated = 0;  // a first line too long or too late
    std::uint64_t refused_at_capacity = 0;
    std::uint64_t token_checks = 0;         // compares through token_matches
    std::uint64_t challenges = 0;           // first lines that asked the target to prove the token
    std::uint64_t refused_protocol = 0;     // a client of another protocol major
    std::uint64_t lines_queued_unauthenticated = 0;
    std::uint64_t tool_calls = 0;
    std::uint64_t reader_joins = 0;         // the pump joins only readers that have finished
    std::uint64_t log_lines_suppressed = 0;
};

class Channel {
public:
    explicit Channel(ChannelOptions options);
    ~Channel();  // closes the clients, joins the threads, removes the discovery files that still carry this channel's token
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    // Listens on 127.0.0.1 at an ephemeral port and writes the discovery files; refuses a directory others can reach.
    [[nodiscard]] bool start(std::string& error);
    // `budget`: requests run while it is not spent, the clients in turn and each one's in their order; the others wait for the next pump.
    void pump(core::FrameBudget* budget = nullptr);  // checks first lines, runs requests through the handlers, closes refused and finished clients
    void broadcast(std::string_view line);  // to every authenticated client whose handler is initialised
    [[nodiscard]] std::uint16_t port() const noexcept;
    [[nodiscard]] std::size_t clients() const;  // authenticated and open
    [[nodiscard]] ChannelStats stats() const;
    [[nodiscard]] const std::string& discovery_file() const noexcept JAGE_LIFETIMEBOUND { return file_; }
    struct Shared;
    struct Client;

private:
    void decide(Client& c, std::string_view line);
    void admit(Client& c);
    void refuse(Client& c, std::string_view error, std::string_view logged);
    ChannelOptions options_;
    std::string file_, key_, token_;
    bool started_ = false;
    std::unique_ptr<Shared> shared_;
};

// A budget of log lines per second: within a second up to `per_second` lines pass, the rest are counted; the count is
// reported with the first line after that second, or by flush.
class LineBudget {
public:
    explicit LineBudget(int per_second) noexcept : per_second_(per_second) {}
    [[nodiscard]] bool admit(std::int64_t now_ns, std::uint64_t& report) noexcept;  // `report`: lines left out of the second that ended, else 0
    [[nodiscard]] std::uint64_t flush(std::int64_t now_ns) noexcept;                // lines left out of a second that has ended
    [[nodiscard]] std::uint64_t suppressed_total() const noexcept { return total_; }
private:
    int per_second_;
    std::int64_t window_start_ = 0;
    int lines_ = 0;
    std::uint64_t suppressed_ = 0, total_ = 0;
};

// <local user data>/JAGE/debug (Windows LocalAppData: the token never roams), or JAGE_DEBUG_DIR when set.
[[nodiscard]] std::string discovery_directory();
inline constexpr std::string_view kToolCall = "tool call ";
// What an info line of the channel says without the client's address and number, for a list that counts equal lines; empty for a refusal, a drop or a summary, which stay whole.
[[nodiscard]] std::string joined_line(std::string_view line);
// Whether a channel of this process wrote `file`, by any name of its folder, and still has it open.
[[nodiscard]] bool written_here(std::string_view file);
// Constant time over the common length (core::constant_time_equal); a length mismatch is false.
[[nodiscard]] bool token_matches(std::string_view presented, std::string_view expected) noexcept;
// The owner-only directory the channel uses: created owner-only, or refused with the reason when it exists and others can reach it or it is a link.
[[nodiscard]] bool prepare_directory(std::string_view directory, std::string& error);
// The bytes owner-only from the first byte: a new temp sibling, renamed over `path` (a link there is replaced, never followed).
[[nodiscard]] bool write_private_file(std::string_view path, std::string_view text, std::string& error);

}  // namespace jage::debug
