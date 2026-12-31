#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::core {

// Long work a person waits for (manual 02, "Long work"): whoever does it says so from any thread, the program's shell shows it.
// It runs from the construction to the destruction, and is moved to the thread that does it.
class Work {
public:
    explicit Work(std::string_view title, bool cancellable = false);
    ~Work();
    Work(Work&&) noexcept = default;
    Work& operator=(Work&& other) noexcept;
    Work(const Work&) = delete;
    Work& operator=(const Work&) = delete;
    // What it does now, and how far it is: `total` 0 stands for a length nobody knows, and then only the step is shown.
    void step(std::string_view name, std::uint64_t done = 0, std::uint64_t total = 0);
    void advance(std::uint64_t done) noexcept;  // of the step's total; an atomic store, for a loop's every turn
    // A person pressed Cancel: the work stops at its next safe point and leaves nothing half done.
    [[nodiscard]] bool cancelled() const noexcept;
    void cancel() noexcept;  // the same asked by the one who began it, for any work
    struct Shared;

private:
    std::shared_ptr<Shared> shared_;
};

struct WorkState {
    std::uint64_t id = 0;
    std::string title, step;
    std::uint64_t done = 0, total = 0;  // total 0: no known length
    bool cancellable = false, cancel_asked = false;
    double seconds = 0;
};
[[nodiscard]] std::vector<WorkState> running_work();  // the newest first
bool cancel_work(std::uint64_t id) noexcept;          // false when it has ended or cannot be cancelled
// Moves when work begins, ends, takes a step or a Cancel, and with each whole percent of a step: what a shell compares before it paints.
[[nodiscard]] std::uint64_t work_revision() noexcept;
// Runs on the reporting thread after each move of the revision, so that a waiting shell wakes; null removes it. It only wakes and returns.
void set_work_listener(void (*listener)() noexcept) noexcept;

}  // namespace jage::core

JAGE_FP_STRICT_END
