// source: own, manual 05 "Loading side by side"
#include "jage/jobs/load_width.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace jage::jobs {

void Climb::step(double least, double most) noexcept {
    before_ = at_;
    if (at_ <= least) up_ = true;
    else if (at_ >= most) up_ = false;
    at_ = std::clamp(up_ ? at_ * kStep : at_ / kStep, least, most);
}

bool Climb::judge(double before, double after) noexcept {
    constexpr double kSame = 1.05;  // two windows of one speed differ by as much
    if (up_ ? after > before * kSame : after * kSame >= before) return true;
    at_ = before_;
    up_ = !up_;
    return false;
}

std::uint32_t LoadWidth::lanes() const noexcept { return std::clamp(static_cast<std::uint32_t>(lanes_.at() + 0.5), 1u, threads_); }

std::uint64_t LoadWidth::ahead_bytes() const noexcept { return ahead_.at() == 0 ? std::numeric_limits<std::uint64_t>::max() : static_cast<std::uint64_t>(ahead_.at()); }

std::uint64_t LoadWidth::ahead_files() const noexcept { return threads_ + (bytes_ != 0 ? static_cast<std::uint64_t>(ahead_.at() * static_cast<double>(files_) / static_cast<double>(bytes_)) : 0); }

void LoadWidth::open(std::int64_t now_ns) noexcept {
    sum_ = {};
    parts_ = 0;
    since_ns_ = now_ns;
    idle_ = false;
}

void LoadWidth::ended(const Part& part, std::int64_t now_ns) noexcept {
    if (since_ns_ == 0) { open(now_ns); return; }
    sum_.wall_ns += part.wall_ns;
    sum_.cpu_ns += part.cpu_ns;
    sum_.bytes += part.bytes;
    sum_.files += part.files;
    bytes_ += part.bytes;
    files_ += part.files;
    // a few of every loader, so one large part does not speak for all
    if (++parts_ < 4u * lanes() || now_ns <= since_ns_) return;
    if (ahead_.at() == 0 && sum_.bytes != 0) ahead_ = Climb(static_cast<double>(sum_.bytes), true);
    if (idle_) { open(now_ns); return; }
    if (2 * sum_.cpu_ns >= sum_.wall_ns) {
        lanes_ = Climb(std::min<double>(threads_, 2 * lanes_.at()), false);
        stepped_ = false;
        rest_ = missed_ = 0;
    } else if (sum_.bytes != 0) {
        // small files cost the disk its way, large ones their bytes: the mean of both compares parts of any kind
        const double output = std::sqrt(static_cast<double>(sum_.bytes) * static_cast<double>(sum_.files)) / static_cast<double>(now_ns - since_ns_);
        if (std::exchange(stepped_, false)) {
            const bool kept = (ahead_turn_ ? ahead_ : lanes_).judge(output_, output);
            rest_ = missed_ = kept ? 0 : missed_ + 1;
            if (kept) output_ = output;
            ahead_turn_ = !ahead_turn_;
        } else {
            const bool other = output > output_ * Climb::kStep || output * Climb::kStep < output_;  // another disk's word than the last steps had
            if (other) rest_ = missed_ = 0;
            else if (rest_ != 0) --rest_;
            output_ = output;
        }
        if (rest_ == 0) {
            // a file for each loader is worth asking for whatever it gives
            if (ahead_turn_) ahead_.step(static_cast<double>(bytes_) / static_cast<double>(files_) * threads_, 9e18);
            else lanes_.step(1, threads_);
            stepped_ = true;
        }
    }
    open(now_ns);
}

}  // namespace jage::jobs
