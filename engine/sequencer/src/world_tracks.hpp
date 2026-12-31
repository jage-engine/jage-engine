#pragma once
#include <memory>
#include "jage/scene/transform.hpp"
#include "jage/sequencer/player.hpp"
#include "jage/spline/spline.hpp"
#include "jage/tween/stage.hpp"

namespace jage::sequencer { class AudioTrack; }

JAGE_FP_STRICT_BEGIN
namespace jage::sequencer::detail {

using Time = std::int64_t;
using Json = core::json::Value;
using Entity = ecs::Entity;
using World = ecs::World;

enum class Mode { Transform, Property, Visible, Enabled, Spawn, Motion, Audio };
enum class After { Release, Restore, Hold };
struct Window {
    Time start, end;
    Entity prefab{}, instance{};
    Time offset = 0;
    std::shared_ptr<const void> keep{};
};
struct Path {
    enum class Orient { None, Tangent, Frame } orient = Orient::None;
    spline::Curve curve;
    spline::FrameTable frames;
    tween::KeyTrack distance;
    Entity entity{};
};

struct Track {
    std::uint64_t id = 0;
    Time begin = 0, end = 0, offset = 0;
    Entity target{};
    Mode mode = Mode::Transform;
    After after = After::Release;
    bool active = false, refused = false, written = false, captured = false;
    bool visible = false, gated = false, allowed = false;
    std::uint64_t gate = 0;
    const void* archetype = nullptr;
    std::string field_path;
    tween::FieldBinding field{};
    tween::Value original{};
    tween::KeyTrack keys, rotation, scale;
    std::unique_ptr<Path> path;
    std::shared_ptr<AudioTrack> sound;
    std::vector<Window> clips;
    scene::Transform transform{};
};

bool bind_transform(const World& world, const Json& item, Track& track, std::span<const Binding> bindings);
void transform_at(Track& track, const ecs::World& world, const scene::Transform& base, Time t);
const Json& get(const Json& item, std::string_view key);
std::string_view text(const Json& item, std::string_view key);
std::uint64_t asset(const Json& item, std::string_view key);
Entity find(std::span<const Binding> bindings, std::string_view name);
Time clip_offset(const Json& clip, Time entered);

}  // namespace jage::sequencer::detail
JAGE_FP_STRICT_END
