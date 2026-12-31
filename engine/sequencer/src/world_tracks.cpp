#include "world_tracks.hpp"
#include "jage/assets/assets.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/origin.hpp"

namespace jage::sequencer::detail {

const Json& get(const Json& item, std::string_view key) {
    static const Json empty;
    const auto* value = item.find(key);
    return value ? *value : empty;
}
std::string_view text(const Json& item, std::string_view key) { return get(item, key).as_string(); }
std::uint64_t asset(const Json& item, std::string_view key) { return assets::AssetId::parse(text(item, key)).value; }
Time clip_offset(const Json& clip, Time entered) {
    const auto own = get(clip, "offset_ns").as_int();
    return own > INT64_MAX - entered ? INT64_MAX : own + entered;
}
Entity find(std::span<const Binding> bindings, std::string_view name) {
    for (const auto& entry : bindings) if (entry.name == name) return entry.entity;
    return {};
}

bool bind_transform(const World& world, const Json& item, Track& track, std::span<const Binding> bindings) {
    using schema::Kind;
    if (!world.has<scene::Transform>(track.target)) return false;
    if (item.find("position") && !read_keys(get(item, "position"), Kind::Vec3, track.keys)) return false;
    if (item.find("rotation") && !read_keys(get(item, "rotation"), Kind::Quat, track.rotation)) return false;
    if (item.find("scale") && !read_keys(get(item, "scale"), Kind::Vec3, track.scale)) return false;
    if (item.find("path")) {
        auto path = std::make_unique<Path>();
        path->entity = find(bindings, text(item, "path"));
        const auto* spline = world.get_read<spline::Spline>(path->entity);
        if (!spline || !read_keys(get(item, "distance"), Kind::F64, path->distance)) return false;
        path->curve = spline::Curve::from(*spline);
        if (path->curve.empty()) return false;
        path->frames = spline::build_frame_table(path->curve);
        const auto orient = text(item, "orient");
        if (orient == "tangent") path->orient = Path::Orient::Tangent;
        else if (orient == "frame") path->orient = Path::Orient::Frame;
        else if (!orient.empty() && orient != "none") return false;
        track.path = std::move(path);
    }
    return true;
}

static schema::Vec3 vector(tween::Value v) {
    return {static_cast<float>(v.v[0]), static_cast<float>(v.v[1]), static_cast<float>(v.v[2])};
}

void transform_at(Track& track, const ecs::World& world, const scene::Transform& base, Time t) {
    auto& transform = track.transform;
    transform = base;
    if (!track.keys.keys().empty()) transform.position = vector(tween::sample(track.keys, t));
    if (!track.rotation.keys().empty()) {
        const auto v = tween::sample(track.rotation, t);
        transform.rotation = {static_cast<float>(v.v[0]), static_cast<float>(v.v[1]),
                              static_cast<float>(v.v[2]), static_cast<float>(v.v[3])};
    }
    if (!track.scale.keys().empty()) transform.scale = vector(tween::sample(track.scale, t));
    if (const auto& path = track.path) {
        const auto distance = tween::sample(path->distance, t).v[0];
        const auto frame = spline::frame_at(path->curve, path->frames, distance);
        transform.position = {static_cast<float>(frame.position.x), static_cast<float>(frame.position.y), static_cast<float>(frame.position.z)};
        if (path->orient == Path::Orient::Tangent) transform.rotation = spline::tangent_quat(frame.tangent);
        if (path->orient == Path::Orient::Frame) transform.rotation = spline::frame_quat(frame);
    }
    // the keys of a root are in the authored frame, what no key set is where the origin has it now
    if (world.has<ecs::Parent>(track.target)) return;
    const bool placed = !track.keys.keys().empty() || track.path;
    const bool turned = !track.rotation.keys().empty() || (track.path && track.path->orient != Path::Orient::None);
    const auto& p = transform.position;
    schema::Vec3 position = p;
    schema::Quat rotation = transform.rotation;
    if (!scene::from_authored(world, {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)}, position, rotation)) return;
    if (placed) transform.position = position;
    if (turned) transform.rotation = rotation;
}

}  // namespace jage::sequencer::detail
