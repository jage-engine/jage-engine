#pragma once
#include <cstdint>
#include <string>
#include <vector>

// Sends the quit Apple event to another process, as the Dock and a logout do (send_quit_apple.mm). `reason`: empty for a user's quit, or a
// four-character kAEQuitReason. With `wait_reply_s` the sender's answer comes back: the reply's error number, 0 without one, -1 when it timed out.
int jage_test_send_quit(std::uint32_t pid, const std::string& reason, int wait_reply_s = 0);
// Whether the process itself answers an Apple event (a reopen) within ten seconds. Before it has registered, an event can go without an error
// to an ended application that had its process id.
bool jage_test_hears_apple_events(std::uint32_t pid);
// The Quit item of the application menu in this process: terminate: from the run loop.
void jage_test_menu_quit();
// Sends a kAEOpenDocuments Apple event with file URL descriptors for `paths` to `pid`; returns reply error (0 on success, -1 on timeout).
int jage_test_send_open_documents(std::uint32_t pid, const std::vector<std::string>& paths, int wait_reply_s = 5);
// Delivers an in-process kAEOpenDocuments descriptor (single or list) and application:openURLs: to JageAppDelegate without a window server.
void jage_test_deliver_open_documents_offscreen(const std::vector<std::string>& raw_urls, bool as_list, bool via_delegate);
