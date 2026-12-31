#pragma once
#include <atomic>
#include <cstdint>

namespace jage::platform {

// SIGTERM and SIGINT (on Windows the console's events too) only count; each reader polls the count with its own cursor.
// Installs nest: the first saves the handlers that were there, the last restore puts them back, and a second signal takes the saved handling.
void install_termination_handler();
void restore_termination_handler();
// False where the platform lacks C signals (manual 01, "External platforms"): an install takes none, a stop comes through request_termination.
[[nodiscard]] bool termination_signals_available() noexcept;
[[nodiscard]] std::uint32_t termination_count() noexcept;
// Counts one request as the handler does, from any thread.
void request_termination() noexcept;
// The host's end is complete (its game code unloaded, its threads stopped); a Windows console close holds the process until then.
void finish_termination() noexcept;
[[nodiscard]] bool termination_finished() noexcept;
// How long a Windows console close holds the process for the host (default 5000); a second Ctrl+C or Ctrl+Break always takes the previous handling.
void set_termination_wait_ms(int milliseconds) noexcept;
[[nodiscard]] int termination_wait_ms() noexcept;

// For a command's serve loop: installs the handler and sets `stop` at each request while it lives; its end marks the end finished and
// restores the handler, so a Windows console close waits for the destructors made before it.
class TerminationStop {
public:
    explicit TerminationStop(std::atomic<bool>& stop);
    ~TerminationStop();
    TerminationStop(const TerminationStop&) = delete;
    TerminationStop& operator=(const TerminationStop&) = delete;

private:
    std::atomic<bool>* previous_ = nullptr;
};

// While it lives the next signal takes the saved handling, as a second one does: for an end whose frames no longer read the count.
class NextTerminationEnds {
public:
    NextTerminationEnds() noexcept;
    ~NextTerminationEnds();
    NextTerminationEnds(const NextTerminationEnds&) = delete;
    NextTerminationEnds& operator=(const NextTerminationEnds&) = delete;

private:
    bool first_ = false;
};

// Default or ignored SIGUSR1 and SIGUSR2 with an inherited SA_SIGINFO go back to flags 0 (manual 04); returns the count reset.
int reset_inherited_signal_dispositions();

// A logoff, shutdown or restart (Windows WM_ENDSESSION, a macOS quit whose reason is one): `handler` runs where the window system calls, on the main thread,
// and returns when the game is through; without one a Quit event with session_end is queued. The game cannot refuse it.
using SessionEndHandler = void (*)(void* user);
void set_session_end_handler(SessionEndHandler handler, void* user) noexcept;
void announce_session_end();
// The macOS quit reasons (kAEQuitReason, a four-character code) that end the user's session.
[[nodiscard]] bool quit_reason_ends_session(std::uint32_t reason) noexcept;
// Answers the window system's pending quit request with "no" (macOS: the reply of NSTerminateLater); false when none is pending or the system has no such reply.
bool refuse_quit() noexcept;

}  // namespace jage::platform
