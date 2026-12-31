// A build without a desktop (manual 04, "Desktop"): the server profile, an external platform, iOS, Android.
#include "jage/platform/desktop.hpp"

namespace jage::platform {
namespace backend {
bool native_trash(std::string_view, std::string*, std::string& error) { error = "this system has no trash"; return false; }
bool native_reveal(std::string_view, std::string& error) { error = "this system has no file manager"; return false; }
bool native_open_text(std::string_view, bool, std::string&) { return false; }
#if !JAGE_DESKTOP_WINDOW_HOOKS
bool native_drag_files_out(WindowId, const std::vector<std::string>&, std::string& error) { error = "this system has no other program to drag files into"; return false; }
#endif
}  // namespace backend
std::string_view file_manager_name() noexcept { return "File Manager"; }
#if !JAGE_DESKTOP_WINDOW_HOOKS
void set_file_drops(WindowId, FileDrops) {}
bool window_to_screen(WindowId, float&, float&) { return false; }
bool screen_to_window(WindowId, float&, float&) { return false; }
#endif
}  // namespace jage::platform
