#pragma once
// How much loading may hold in memory: as much as the system and the device say is free, asked while it loads (manual 05, "Loading side by side").
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::jobs {

// Bytes read or decoded that no store has yet, and staging. Loading takes more while at least as much as it holds stays free. Any thread.
class LoadRoom {
public:
    LoadRoom();  // the system's word: what stays in the computer's memory
    using Free = std::function<std::optional<std::uint64_t>()>;  // none: nobody can say, nothing bounds
    explicit LoadRoom(Free free) : free_now_(std::move(free)) {}
    LoadRoom(const LoadRoom&) = delete;
    LoadRoom& operator=(const LoadRoom&) = delete;

    void add(std::uint64_t bytes) noexcept { held_.fetch_add(bytes, std::memory_order_relaxed); }
    void sub(std::uint64_t bytes) noexcept;
    [[nodiscard]] std::uint64_t held() const noexcept { return held_.load(std::memory_order_relaxed); }

    // Ask: loading would hold more than the last answer spoke of. Full: it was asked, and is again once something came back.
    enum class Answer : std::uint8_t { Fits, Full, Ask };
    [[nodiscard]] Answer look(std::uint64_t bytes) const noexcept;  // by the last answer; asks nobody, so under any lock
    [[nodiscard]] bool fits(std::uint64_t bytes);                   // asks the system and the device where it has to; never under a lock a frame takes
    void ask(std::uint64_t bytes);
    [[nodiscard]] std::optional<std::uint64_t> free() const;

    // Tests: what every room is told instead, none for the machine's own word.
    static void set_free_for_test(std::optional<std::uint64_t> bytes) noexcept;

private:
    const Free free_now_;
    std::atomic<std::uint64_t> held_{0};
    std::atomic<std::uint64_t> until_{0};  // may be held without another question: the last answer, twice what was held then at most
    std::atomic<bool> full_{false};
};

// Pieces of work side by side on the job system, each worker the next one as soon as the memory is there for it.
struct RoomedWork {
    std::string_view name = "side-by-side", subsystem = "jobs";
    std::size_t count = 0;
    std::function<std::uint64_t(std::size_t)> bytes;  // what a piece holds at most
    std::function<bool(std::size_t)> go_on = {};      // asked before each piece, one at a time on any thread; false ends the work
    std::function<void(std::size_t)> one;
};
// Outside every job. One piece alone always goes, whatever is free. Returns the most bytes that were held at once.
std::uint64_t run_in_room(LoadRoom& room, const RoomedWork& work);

// Pieces made side by side and taken one after the other by the thread that asked, which makes pieces itself while the next one is not there.
struct OrderedWork {
    std::string_view name = "in-order", subsystem = "jobs";
    std::size_t count = 0;
    std::function<std::uint64_t(std::size_t)> bytes;  // what a piece holds while it is made
    std::function<std::uint64_t(std::size_t)> make;   // any thread; gives what the piece holds until it is taken
    std::function<bool(std::size_t)> take;            // the caller's thread, in order; false ends the work
    std::function<void(std::size_t, std::vector<std::string>&)> files = {};  // adds what a piece reads: asked of the disk ahead of it
};
struct OrderedRun {
    std::uint64_t peak_bytes = 0;
    std::uint32_t threads = 0;   // the most that made pieces at once
    std::int64_t made_ns = 0;    // of the caller's wall time: making pieces and waiting for them
};
// Any thread, inside a job too. The pieces come out the same on any number of threads; how many work follows from the cores, the disk and the room.
// Without a pool the run has threads of its own, as many as a pool would have.
OrderedRun run_in_order(LoadRoom& room, const OrderedWork& work);

}  // namespace jage::jobs
