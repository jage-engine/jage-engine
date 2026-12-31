#include "jage/editor/crash_notice.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>

#include "jage/editor/panels.hpp"
#include "jage/platform/crash.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {
// "24 December, 08:31" on this machine's clock
std::string moment(std::uint64_t seconds) {
    static constexpr const char* kMonths[] = {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    char at[20];
    platform::format_local(static_cast<std::int64_t>(seconds) * 1'000'000'000, at);
    const auto two = [&](int i) { return (at[i] - '0') * 10 + (at[i + 1] - '0'); };
    char out[48];
    std::snprintf(out, sizeof out, "%d %s, %.5s", two(8), kMonths[std::clamp(two(5), 1, 12) - 1], at + 11);
    return out;
}
}  // namespace

void CrashNotice::look(std::string_view folder) {
    *this = {};
    std::vector<std::string> own;
    for (std::string& path : platform::crash_reports(folder)) {
        if (!path.ends_with(platform::kCrashReportNew)) continue;
        if (platform::file_name(path).find("Z-editor-") != std::string_view::npos) own.push_back(path);
        fresh_.push_back(std::move(path));
    }
    // the editor's own end comes first, a command's only where there is none
    const std::vector<std::string>& named = own.empty() ? fresh_ : own;
    platform::CrashReport report;
    std::size_t count = named.size();
    for (const std::string& path : named) {
        if (platform::read_crash_report(path, report)) {
            newest_ = path;
            break;
        }
        --count;
    }
    if (newest_.empty()) return;
    const std::string when = moment(report.time);
    if (own.empty()) text_ = "jage " + report.command + " ended unexpectedly on " + when + ". A record of it is on this computer.";
    else if (count == 1) text_ = "JAGE closed unexpectedly on " + when + ". A record of it is on this computer.";
    else text_ = "JAGE closed unexpectedly " + std::to_string(count) + " times, the last on " + when + ". A record of each is on this computer.";
}

void CrashNotice::build(ui::Element& root, std::function<void()> show, std::function<void()> dismiss) const {
    ui::Element& bar = add_child(root, "VisualElement", "crash-notice", "jage-notice");
    add_child(bar, "Label", "crash-notice-text", "jage-notice__text", text_).set_attribute("tooltip", text_);
    add_child(bar, "Button", "crash-notice-show", "jage-notice__button", "Show in " + std::string(platform::file_manager_name())).on_click = [show = std::move(show)](ui::Element&) { show(); };
    add_child(bar, "Button", "crash-notice-dismiss", "jage-notice__button", "Dismiss").on_click = [dismiss = std::move(dismiss)](ui::Element&) { dismiss(); };
}

bool CrashNotice::drawn() {
    if (fresh_.empty()) return true;
    bool first = false;
    for (const std::string& path : std::exchange(fresh_, {})) {
        const std::string seen = path.substr(0, path.size() - platform::kCrashReportNew.size()) + std::string(platform::kCrashReportSeen);
        const bool renamed = platform::rename(path, seen);
        if (renamed && path == newest_) newest_ = seen;
        // still there under its name: the folder takes no change, and no other window was first
        first = first || renamed || platform::exists(path);
    }
    if (!first) text_.clear();
    return first;
}

}  // namespace jage::editor
