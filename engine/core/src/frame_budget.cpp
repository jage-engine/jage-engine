#include "jage/core/frame_budget.hpp"

#include <algorithm>
#include <chrono>

JAGE_FP_STRICT_BEGIN

namespace jage::core {
namespace {
constexpr std::int64_t kMostFramesOver = 8;
std::int64_t now_ns() noexcept { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

FrameBudget::FrameBudget(double ms) noexcept : frame_ns_(static_cast<std::int64_t>(ms * 1e6)) {}
void FrameBudget::begin_frame() noexcept { used_ns_ = std::clamp<std::int64_t>(used_ns_ - frame_ns_, 0, frame_ns_ * kMostFramesOver); }
bool FrameBudget::spent() const noexcept { return used_ns_ >= frame_ns_; }
double FrameBudget::left_ms() const noexcept { return static_cast<double>(std::max<std::int64_t>(0, frame_ns_ - used_ns_)) / 1e6; }
FrameBudget::Use::Use(FrameBudget& budget) noexcept : budget_(budget), began_(now_ns()) {}
FrameBudget::Use::~Use() { budget_.used_ns_ += now_ns() - began_; }

}  // namespace jage::core

JAGE_FP_STRICT_END
