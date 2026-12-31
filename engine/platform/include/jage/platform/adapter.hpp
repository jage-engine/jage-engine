#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::platform {

// Every capability resolves to a backend name or a reason; branch on capabilities, never on platform names.
// External: the build's external platform (chapter 01, "Platform descriptor"), named by its descriptor.
enum class PlatformId : std::uint8_t { Unknown, MacOS, Windows, Linux, IOS, Android, External, Web = 9 };
[[nodiscard]] std::string_view platform_name(PlatformId p) noexcept;  // "macos", "windows", the external platform's name, ... as parse_scope reads them

enum class Capability : std::uint8_t {
    Windowing, Keyboard, Mouse, Touch, Gamepad, Haptics, MotionSensors, ScreenReader,
    Clipboard, OpenInDefaultApp, ProcessLaunch, FileDialogs,
    Store, Entitlements, UserAccounts, Achievements, Leaderboards, CloudSaves, Presence, VoiceChat,
    SystemErrorViewer, CaptureBlocking, WriteLimits,  // WriteLimits: the platform caps saves, see write_budget()
    TextToSpeech, Count  // TextToSpeech: the build's speech backend (speech.hpp); the live state is speech::availability()
};
[[nodiscard]] std::string_view capability_name(Capability c) noexcept;

struct CapabilityInfo {
    bool available = false;
    std::string_view backend;  // "steamworks", "cocoa", "null", ...
    std::string_view reason;   // when unavailable: why, in one line
};

struct AdapterInfo {
    PlatformId platform = PlatformId::Unknown;
    std::string_view name;           // "macOS", "Windows", ...
    std::string_view backend;        // the adapter build: "desktop", "steam", ...
    std::string_view store_name;     // "Steam", "", ...
    bool console = false;
    bool handheld_mode = false;      // a handheld device or mode (the Steam Deck): the adapter reports the live state
    float ui_scale_hint = 1.0f;      // the platform readability profile (consoles and the Deck raise it)
};

[[nodiscard]] const AdapterInfo& adapter() noexcept;
[[nodiscard]] CapabilityInfo capability(Capability c) noexcept;
[[nodiscard]] bool has(Capability c) noexcept;
void set_store_capabilities(std::string_view storefront, std::uint32_t flags) noexcept;

// Static per-entity platform gating as a bit set, resolved against the adapter once at load.
using PlatformMask = std::uint16_t;
[[nodiscard]] constexpr PlatformMask platform_bit(PlatformId p) noexcept { return static_cast<PlatformMask>(1u << static_cast<unsigned>(p)); }
constexpr PlatformMask kAllPlatforms = 0xFFFF;
[[nodiscard]] bool in_scope(PlatformMask scope) noexcept;  // scope includes the running platform
[[nodiscard]] PlatformMask parse_scope(std::string_view text);  // "windows,macos,android", "all" or "none"; "external" names a port in every build
[[nodiscard]] std::string scope_text(PlatformMask scope);  // "none" for a mask of no named platform

// What a platform lets a game write to storage, averaged over a window; -1 is no limit.
struct WriteBudget {
    std::int32_t max_writes_per_minute = -1;
    std::int64_t max_bytes_per_minute = -1;
    std::uint32_t window_seconds = 60;       // the averaging window
    std::uint32_t writes_per_commit = 1;     // write calls of a commit
    std::uint32_t writes_per_blob = 0;       // and per blob written or deleted in it
    float automatic_share = 0.75f;           // the share automatic saves may use; the rest is kept for the player
    [[nodiscard]] bool limited() const noexcept { return max_writes_per_minute >= 0 || max_bytes_per_minute >= 0; }
    [[nodiscard]] std::uint32_t estimate_writes(std::uint32_t blob_changes) const noexcept;  // at least 1
    friend bool operator==(const WriteBudget&, const WriteBudget&) = default;
};

// Counts the writes of the last window so a save can ask whether it fits; `now_ns` is any monotonic clock.
class WriteMeter {
public:
    explicit WriteMeter(const WriteBudget& budget) noexcept : budget_(budget) {}
    void record(std::uint32_t writes, std::uint64_t bytes, std::int64_t now_ns);
    [[nodiscard]] std::uint64_t writes_in_window(std::int64_t now_ns);
    [[nodiscard]] std::uint64_t bytes_in_window(std::int64_t now_ns);
    // Whether `writes` calls and `bytes` more stay inside `share` of the limit (1: the whole budget, `automatic_share`: automatic saves).
    [[nodiscard]] bool fits(std::uint32_t writes, std::uint64_t bytes, std::int64_t now_ns, float share = 1.0f);
private:
    struct Sample { std::int64_t at_ns; std::uint32_t writes; std::uint64_t bytes; };
    void expire(std::int64_t now_ns);
    WriteBudget budget_;
    std::vector<Sample> samples_;
    std::uint64_t writes_ = 0, bytes_ = 0;
};

// Adapters register at static initialisation, exactly one per build; the desktop adapter is the default.
struct Adapter {
    AdapterInfo info;
    CapabilityInfo (*query)(Capability c);
    WriteBudget write_budget{};
};
void register_adapter(const Adapter& a) noexcept;
[[nodiscard]] Adapter registered_adapter() noexcept;
[[nodiscard]] const WriteBudget& write_budget() noexcept;  // the adapter's: unlimited on the desktop
// What `jage platform` prints, one line each: the adapter, the display, the paths, the write budget, every capability.
[[nodiscard]] std::vector<std::string> platform_report();

}  // namespace jage::platform

JAGE_FP_STRICT_END
