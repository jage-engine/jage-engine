#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/player/player.hpp"

namespace jage::player {

inline bool unexpected_exit(int code, bool game_quit) noexcept {
    return !game_quit && code != 0 && code != kUncleanExitCode;
}

// The run's diagnostics from Warning up: 64 distinct lines in fixed storage, every emission counted; any thread may record (manual 26, "Issues and the exit code").
class IssueCollector {
public:
    static constexpr std::size_t kLines = 64, kLineBytes = 480;
    // counts every emission from Warning up; one with `listed` false (a fault's own Error, whose line is the fault's) gets no line
    void record(const core::Diagnostic& d, bool listed = true) noexcept;
    // after the run: one line per distinct diagnostic in the order of first emission, then the summary past 64
    void append_to(std::vector<std::string>& issues) const;
    [[nodiscard]] std::uint64_t warnings() const noexcept;
    [[nodiscard]] std::uint64_t errors() const noexcept;
    [[nodiscard]] bool reaches(FailOn level) const noexcept;

private:
    struct Line {
        std::uint64_t key, count;
        core::Severity severity;
        std::uint16_t size;  // bytes of text: "<severity> <subsystem>: <first line of the message>", cut at kLineBytes
        char text[kLineBytes];
    };
    static_assert(std::is_trivially_copyable_v<Line>, "a line owns no heap memory");
    mutable std::mutex lock_;
    std::array<Line, kLines> lines_;
    std::size_t used_ = 0;
    std::uint64_t warnings_ = 0, errors_ = 0, beyond_warnings_ = 0, beyond_errors_ = 0;
};

}  // namespace jage::player
