// The script ABI of splines (manual 36, "C#"): length, evaluation at a distance and the frames of an entity's Spline.
#include <algorithm>

#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/spline/spline.hpp"

namespace jage::spline {
namespace {

ecs::World* world_of(JageWorld* w) { return w != nullptr ? &scripting::world_of(w) : nullptr; }

void put_frame(const Frame& f, float* out) {
    const double v[12] = {f.position.x, f.position.y, f.position.z, f.tangent.x, f.tangent.y, f.tangent.z, f.normal.x, f.normal.y, f.normal.z, f.binormal.x, f.binormal.y, f.binormal.z};
    for (int i = 0; i < 12; ++i) out[i] = static_cast<float>(v[i]);
}

double spline_length(JageWorld* world, std::uint64_t entity) {
    ecs::World* w = world_of(world);
    const Curve* c = w != nullptr ? curve_of(*w, ecs::Entity::from_id(entity)) : nullptr;
    return c != nullptr ? c->length() : 0.0;
}

std::int32_t spline_evaluate(JageWorld* world, std::uint64_t entity, double distance, float* out) {
    ecs::World* w = world_of(world);
    if (w == nullptr || out == nullptr) return 0;
    const ecs::Entity e = ecs::Entity::from_id(entity);
    const Curve* c = curve_of(*w, e);
    const FrameTable* t = c != nullptr ? frames_of(*w, e) : nullptr;
    if (c == nullptr || t == nullptr) return 0;
    put_frame(frame_at(*c, *t, distance), out);
    return 1;
}

std::uint32_t spline_frames(JageWorld* world, std::uint64_t entity, float step, float* out, std::uint32_t capacity) {
    ecs::World* w = world_of(world);
    const Curve* c = w != nullptr ? curve_of(*w, ecs::Entity::from_id(entity)) : nullptr;
    if (c == nullptr) return 0;
    const std::vector<Frame> frames = build_frames(*c, static_cast<double>(step));
    for (std::size_t i = 0; out != nullptr && i < frames.size() && i < capacity; ++i) {
        out[i * 13] = static_cast<float>(frames[i].distance);
        put_frame(frames[i], out + i * 13 + 1);
    }
    return static_cast<std::uint32_t>(frames.size());
}

void fill(JageApi& t) {
    t.spline_length = &spline_length;
    t.spline_evaluate = &spline_evaluate;
    t.spline_frames = &spline_frames;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::spline
