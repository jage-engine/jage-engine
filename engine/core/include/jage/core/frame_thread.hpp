#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Loading never blocks a thread that runs frames (manual 05, "Frame threads and loading").
namespace jage::core {

// While one lives, this thread runs the event loop, the frame or the frame's submission. `name` outlives it.
class FrameThread {
public:
    explicit FrameThread(std::string_view name) noexcept;
    ~FrameThread();
    FrameThread(const FrameThread&) = delete;
    FrameThread& operator=(const FrameThread&) = delete;

private:
    std::string_view outer_;
};

// Loading may block here although the thread runs frames; the reasons are these and no others.
class BlockingLoad {
public:
    enum class Why : std::uint8_t {
        FixedClockRun,   // pictures compared by frame number (--fixed-hz, the shader census); never the editor's host, reported in a built game
        HeadlessCommand, // a command without a window that asked for the finished world, or a run that ends with a picture
        Teardown,        // the program or its device ends
    };
    explicit BlockingLoad(Why why, bool on = true) noexcept;
    ~BlockingLoad();
    BlockingLoad(const BlockingLoad&) = delete;
    BlockingLoad& operator=(const BlockingLoad&) = delete;

private:
    bool on_;
};

[[nodiscard]] bool on_frame_thread() noexcept;  // inside a FrameThread and no BlockingLoad

// The Warning of a wait starts with this: a host keeps it in its log, and the editor out of the status bar.
inline constexpr std::string_view kLoadWaitPrefix = "loading held ";
// Around a wait for loading work, or the work itself: on a frame thread it is counted and named in one Warning a cause.
class LoadWait {
public:
    explicit LoadWait(std::string_view what, std::string_view which = {});  // `which` names the one file, shader or asset
    ~LoadWait();
    LoadWait(const LoadWait&) = delete;
    LoadWait& operator=(const LoadWait&) = delete;

private:
    std::string what_, which_;
    std::int64_t began_ = 0;
    bool counts_ = false;
};

struct FrameLoadWaits {
    std::uint64_t count = 0;
    std::int64_t total_ns = 0, longest_ns = 0;
    std::string longest;  // what the longest waited for
    std::vector<std::string> causes;  // each once, the first 64
};
[[nodiscard]] FrameLoadWaits frame_load_waits();  // of the process
void reset_frame_load_waits();                    // tests: counts from here, every cause warns again

}  // namespace jage::core

JAGE_FP_STRICT_END
