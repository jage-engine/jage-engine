#pragma once

#include <algorithm>
#include <span>
#include <vector>

#include "jage/ecs/ecs.hpp"
#include "jage/schema/schema.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN
// Boxes that drive a third-person character's stance and climbing (manual 35, "Crouch and climb volumes").
namespace jage::character {

enum class CharacterVolumeMode : std::uint8_t { Crouch, Climb };

struct CharacterVolume {
    CharacterVolumeMode mode = CharacterVolumeMode::Crouch;
    schema::Vec3 size{2, 2, 2};
    schema::Vec3 center{};
    std::int32_t priority = 0;
    float speed = 0;
    bool exit_top = true, exit_bottom = true, exit_sides = false, exit_jump = true, exit_drop = true;
};

// An enabled volume where it stands this step: its middle, unit axes and half extents in metres along them.
struct VolumeBox {
    CharacterVolume rule{};
    ecs::Entity body{};  // the moving body it rides on
    schema::Vec3 origin{}, side{1, 0, 0}, up{0, 1, 0}, ahead{0, 0, 1};
    schema::Vec3 half{};
};
// A place in a volume's frame, metres from its middle.
[[nodiscard]] schema::Vec3 inside(const VolumeBox& box, schema::Vec3 at) noexcept;
// Whether `a` rules before `b` for a character at `at`: priority, then the nearer face, then where it is and how it is set, never an id.
[[nodiscard]] bool rules_before(const VolumeBox& a, const VolumeBox& b, schema::Vec3 at) noexcept;
// A step's volumes, sorted along x so that a character looks at those around it alone.
class VolumeSet {
public:
    // Reads the query's volumes, one whose transform is no box left out.
    void read(ecs::World& world, ecs::Query& query);
    void assign(std::span<const VolumeBox> boxes);
    [[nodiscard]] std::size_t size() const noexcept { return boxes_.size(); }
    // Calls `each` with every volume whose upright bounds, grown by `reach` metres, hold `at`; in no order a rule may lean on.
    template <typename Each>
    void around(schema::Vec3 at, float reach, Each&& each) const {
        const auto from = std::lower_bound(bounds_.begin(), bounds_.end(), at.x - reach - widest_, [](const Bounds& b, float x) { return b.low.x < x; });
        for (auto b = from; b != bounds_.end() && b->low.x <= at.x + reach; ++b)
            if (b->high.x >= at.x - reach && b->low.y <= at.y + reach && b->high.y >= at.y - reach && b->low.z <= at.z + reach && b->high.z >= at.z - reach) each(boxes_[b->box]);
    }

private:
    struct Bounds { schema::Vec3 low{}, high{}; std::uint32_t box = 0; };
    void sort();
    std::vector<VolumeBox> boxes_;
    std::vector<Bounds> bounds_;  // by low.x
    float widest_ = 0;            // the longest of them along x
};

}  // namespace jage::character

JAGE_SCHEMA_TRAITS_NAMED(jage::character::CharacterVolume, "CharacterVolume");

JAGE_FP_STRICT_END
