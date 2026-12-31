#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"

namespace jage::player {

struct FatalError {
    int code = 0;
    std::string id, text, reason;
};

[[nodiscard]] FatalError describe_fatal(std::string_view kind);
[[nodiscard]] bool request_fatal(std::string_view kind);
[[nodiscard]] FatalError pending_fatal();
void reset_fatal();
void halt_on_mobile();
void explain(const FatalError& error, bool native);
[[nodiscard]] bool fatal_was_explained();
[[nodiscard]] std::string previous_notice();
void dismiss_previous();
// `ended`: the run before this one had no orderly end. `reports`: the crash reports the text names, renamed once a person has seen it.
void set_previous_notice(std::string text, bool ended, std::vector<std::string> reports);
void previous_notice_seen();
// A verified server's previous native crash record as JSON (Application.PreviousCrash); empty without one.
[[nodiscard]] std::string previous_crash();
void set_previous_crash(std::string json);

// Only a player linked with the optional service installs these hooks.
struct PrivacyHooks {
    void (*start)(std::string_view project) = nullptr;
    void (*finish)() = nullptr;
    void (*record)(const core::Diagnostic&) = nullptr;
    void (*pause)(bool) = nullptr;
    std::string (*command)(std::string_view, std::string_view) = nullptr;
};
PrivacyHooks& privacy_hooks();

}  // namespace jage::player
