// source: own, manual 15 "The GPU record and render states"
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "jage/assets/assets.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::renderer::detail {

class MaterialSteps {
public:
    void next(std::string_view phase, std::string_view path) {
        if (!watched_) return;
        ++count_;
        const auto now = platform::monotonic_ns();
        if (phase == phase_ && now < due_) return;
        phase_ = phase;
        due_ = now + 250'000'000;
        platform::progress_step("material bind " + std::to_string(count_) + " " + std::string(phase) + " " + std::string(path));
    }
    void finish() const {
        if (watched_) platform::progress_step("material bind complete " + std::to_string(count_));
    }

private:
    bool watched_ = platform::progress_steps_on();
    std::uint64_t count_ = 0;
    std::int64_t due_ = 0;
    std::string_view phase_;
};

template<class Records, class Visit>
void visit_material_json(const Records& records, MaterialSteps& steps, Visit visit) {
    for (const assets::AssetRecord& rec : records) {
        if (!rec.path.ends_with(".json")) continue;
        steps.next("json", rec.path);
        visit(rec);
    }
}

}  // namespace jage::renderer::detail
