#pragma once

// How a server's process ends: a server's own exit request, or a termination signal (manual 33).
namespace jage::persist {

// A server that is done asks its process to end; hosts poll this between frames.
[[nodiscard]] bool exit_requested(int& code) noexcept;
void clear_exit_request() noexcept;
// A server ends the process with this exit code.
void request_exit(int code) noexcept;
// A hosted server came or went: with none attached a termination ends the process at once.
void server_attached() noexcept;
void server_gone() noexcept;
// Whether a termination came since the last answer; answers it.
[[nodiscard]] bool take_termination() noexcept;
// SIGTERM and SIGINT drain every hosted server instead of ending the process for the life of the object (a dedicated server holds one); the previous handlers return with it.
class TerminationDrain {
public:
    TerminationDrain();
    ~TerminationDrain();
    TerminationDrain(const TerminationDrain&) = delete;
    TerminationDrain& operator=(const TerminationDrain&) = delete;
};

}  // namespace jage::persist
