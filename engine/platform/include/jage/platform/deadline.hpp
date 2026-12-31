#pragma once
#include <cstdint>
#include <memory>

namespace jage::platform {

// A time limit held on a thread of its own: `expired` runs there when an armed limit passes before it is disarmed.
// For work whose thread cannot be unwound: the callback checks under its owner's lock whether the token is still current, and ends the process if so.
class Deadline {
public:
    using Expired = void (*)(std::uint64_t token, std::int64_t elapsed_ns, void* user);
    Deadline(Expired expired, void* user) noexcept;  // starts no thread
    ~Deadline();                                     // disarms, stops and joins the thread
    Deadline(const Deadline&) = delete;
    Deadline& operator=(const Deadline&) = delete;

    // Arms the limit from now and returns its token (never 0, never reused by this object); 0: the system refused the thread, nothing is armed.
    // The thread starts with the first arm; arming again replaces what was armed; a limit below 1 ns is 1 ns; no two calls of arm or disarm run at the same time (one owner thread, or callers under one lock of the owner).
    [[nodiscard]] std::uint64_t arm(std::int64_t limit_ns) noexcept;
    // Disarms if `token` is the armed one; a token already expired or replaced is ignored.
    void disarm(std::uint64_t token) noexcept;
    // Threads of this class in the process that were started and have not returned: 0 once every owner destroyed its object.
    [[nodiscard]] static int live_threads() noexcept;

private:
    struct State;
    static void watch(void* state) noexcept;
    std::unique_ptr<State> state_;
};

}  // namespace jage::platform
