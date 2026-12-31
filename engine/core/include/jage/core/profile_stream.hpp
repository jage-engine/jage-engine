#pragma once

#include <cstdint>
#include <string_view>

#include "jage/core/profiler.hpp"

namespace jage::core {

enum class TraceKind : std::uint8_t { Zone, Counter, Frame, Gap, Step, Heartbeat, Log, Gpu, Memory, End };

struct TracePacket {
    TraceKind kind{};
    std::uint32_t thread{}, depth{}, worker = kNoWorker;
    Nanoseconds start{}, end{};
    std::uint64_t frame{}, id{}, signal{}, dependency{};
    std::int64_t value{};
    char name[160]{}, area[40]{};
};

// One consumer. Producers never allocate, spin or borrow a label from the call site.
[[nodiscard]] bool start_profile_stream() noexcept;
void mute_profile_writer() noexcept;
void seal_profile_stream() noexcept;
void stop_profile_stream() noexcept;
[[nodiscard]] bool profile_stream_active() noexcept;
[[nodiscard]] bool read_profile_packet(TracePacket& packet) noexcept;
void profile_point(TraceKind kind, std::string_view name, std::string_view area, std::int64_t value = 0,
                   Nanoseconds start = -1, Nanoseconds end = -1) noexcept;

class ProfileStep {
public:
    ProfileStep(std::string_view name, std::string_view area) noexcept
        : name_(name), area_(area), start_(profile_stream_active() ? now() : -1) {}
    ProfileStep(const ProfileStep&) = delete;
    ProfileStep& operator=(const ProfileStep&) = delete;
    ~ProfileStep() { finish(); }
    void finish(std::int64_t count = 0) noexcept {
        if (start_ >= 0) profile_point(TraceKind::Step, name_, area_, count, start_);
        start_ = -1;
    }
private:
    std::string_view name_, area_;
    Nanoseconds start_;
};

}  // namespace jage::core
