// Another process's window brought to the front: A launcher's one editor per project (manual 04, "Other processes' windows").
#pragma once

#include <cstdint>
#include <string>

namespace jage::platform {

// Brings the front window of process `pid` before every other application's where the system lets the caller, waiting up to 1.5 s for
// it; false with the reason in `why`. Main thread (AppKit), whose run loop turns while it waits.
[[nodiscard]] bool raise_process_window(std::uint32_t pid, std::string& why);
// The process whose window is in front of every other application's window; 0 where the system does not tell or no window is open.
[[nodiscard]] std::uint32_t foreground_process_id();

}  // namespace jage::platform
