#pragma once
// The file choosers of a Linux desktop (manual 04, "Linux desktop"): its portal, then zenity and kdialog, each beside the event loop and polled from it.
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/dialog.hpp"

namespace jage::platform::linux_desktop {

// A question with strings of its own: it outlives the call that asked.
struct FileQuestion {
    struct Filter {
        std::string label;
        std::vector<std::string> extensions;
    };
    FileDialogKind kind = FileDialogKind::Open;
    std::string title, folder, name;  // folder: absolute, without a trailing slash
    std::vector<Filter> filters;
    bool multiple = false;
    unsigned long parent = 0;  // the X window it belongs to
};

// A chooser that is gone sooner showed no window: nobody cancelled.
inline constexpr std::int64_t kSeenNs = 300'000'000;

class Chooser {
public:
    enum class State : std::uint8_t { Open, Answered, Cancelled, Failed };  // Failed: the next chooser asks
    Chooser() = default;
    virtual ~Chooser() = default;  // closes what is open
    Chooser(const Chooser&) = delete;
    Chooser& operator=(const Chooser&) = delete;
    [[nodiscard]] virtual State poll(std::vector<std::string>& out) = 0;  // never waits
    [[nodiscard]] virtual std::uint32_t pid() const noexcept { return 0; }  // the program whose window asks
    std::string why;  // of Failed
};

// The question through the desktop portal on a thread of its own.
[[nodiscard]] std::unique_ptr<Chooser> ask_portal(const FileQuestion& q, const std::string& address);
// The version of the portal's file chooser, 0 with the reason in `why`; waits at most `wait_ms`.
[[nodiscard]] std::uint32_t portal_version(const std::string& address, int wait_ms, std::string& why);

[[nodiscard]] std::vector<std::string> zenity_arguments(const FileQuestion& q);
[[nodiscard]] std::vector<std::string> kdialog_arguments(const FileQuestion& q);
// The paths each prints, whose names may hold spaces and line breaks.
[[nodiscard]] std::vector<std::string> zenity_paths(std::string_view printed, bool multiple);
[[nodiscard]] std::vector<std::string> kdialog_paths(std::string_view printed, bool multiple);

// The paths of a text/uri-list (RFC 2483): comments, other schemes and other machines' files are left out.
[[nodiscard]] std::vector<std::string> files_of_uri_list(std::string_view list);
[[nodiscard]] bool path_of_file_uri(std::string_view uri, std::string& path);
// "*.[pP][nN][gG]": both cases of an extension as one glob pattern.
[[nodiscard]] std::string any_case_pattern(std::string_view extension);

// The one question of this process, the event thread's: the choosers in their order until one answers.
[[nodiscard]] FileDialogState begin_chooser(FileDialogKind kind, const FileDialogDesc& desc, unsigned long parent);
[[nodiscard]] FileDialogState poll_chooser(std::vector<std::string>& out);
void end_chooser() noexcept;
[[nodiscard]] std::uint32_t chooser_pid() noexcept;

}  // namespace jage::platform::linux_desktop
