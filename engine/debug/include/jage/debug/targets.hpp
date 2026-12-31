#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/debug/channel.hpp"
#include "jage/platform/net.hpp"

// The client side of the debug channel (manual 44, "Targets"): discovery files read, the target made to prove the token, the live targets listed.
namespace jage::debug {

inline constexpr int kAttachTimeoutMs = 2000;          // the connect, and each of the handshake's two answers: a target stopped in a debugger holds no one longer
inline constexpr std::uint64_t kMaxDiscoveryBytes = 65536;
inline constexpr std::size_t kMaxReplyLine = 65536;    // a handshake answer

// A discovery file as read: checked owner-only on the descriptor it is read from (platform::read_owner_only_bounded).
struct Discovery {
    std::string file;
    std::uint32_t pid = 0;
    TargetKind kind = TargetKind::Editor;
    std::string protocol, address, token, project, started_utc;
    std::string program;  // the path of the running executable; empty from an engine that did not write it
    std::uint16_t port = 0;
};
[[nodiscard]] bool read_discovery(std::string_view file, Discovery& out, std::string& error);

// An authenticated connection: the target proved the token before the client did, and its hello names the file's pid.
struct Attached {
    platform::TcpStream stream;
    Hello hello;
    std::string rest;  // bytes the target sent after its hello
    bool unanswered = false;  // connected, and an answer did not come in time: the target is busy with a frame or stopped
};
[[nodiscard]] bool attach_to(const Discovery& d, Attached& out, std::string& error, int timeout_ms = kAttachTimeoutMs);

struct Target {
    std::uint32_t pid = 0;  // from the file's name
    std::string file;
    Discovery discovery;    // empty fields when the file was not read
    bool answered = false;  // the target proved the token and sent its hello
    Hello hello;
    bool unanswered = false;  // as Attached's: the target took the connection and is busy
    std::string problem;    // empty for a live target that answered; such a target is never attached to
};
// Every <pid>.json of `directory` in pid order; a discovery file of a gone pid is listed and removed; false for a directory others reach.
// This process's own channel is answered from its file unless `connect_own_process`: its pump runs on the thread that lists.
[[nodiscard]] bool list_targets(std::string_view directory, std::vector<Target>& out, std::string& error, bool connect_own_process = false);
// `spec`: a pid, a file (a path or a name ending in .json), or a name that exactly one target without a problem carries as its kind or its project folder's name.
[[nodiscard]] bool resolve_target(std::string_view spec, std::string_view directory, Discovery& out, std::string& error);
[[nodiscard]] core::json::Value targets_json(std::span<const Target> targets);
[[nodiscard]] std::string targets_text(std::span<const Target> targets);

}  // namespace jage::debug
