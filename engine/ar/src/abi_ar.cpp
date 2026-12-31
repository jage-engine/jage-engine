// The script ABI of phone AR (manual 40, "C#"): the frame, the projection, hits, anchors, planes, points, the CPU image and captures.
#include <algorithm>
#include <cmath>
#include <cstring>

#include "jage/ar/ar.hpp"
#include "jage/ar/markers.hpp"
#include "jage/ar/track.hpp"
#include "jage/core/saturate.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::ar {
namespace {

Session* session(JageWorld* w) { return w != nullptr ? session_of(scripting::world_of(w)) : nullptr; }

void put_pose(const Pose& p, float* out) {
    const float v[7] = {p.position.x, p.position.y, p.position.z, p.rotation.x, p.rotation.y, p.rotation.z, p.rotation.w};
    std::memcpy(out, v, sizeof v);
}

std::int32_t ar_frame(JageWorld* world, std::int64_t* stamps, float* out) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    const Frame& f = s->frame();
    if (stamps != nullptr) {
        stamps[0] = static_cast<std::int64_t>(f.index);
        stamps[1] = f.timestamp_ns;
        stamps[2] = static_cast<std::int64_t>(f.background.buffer);
        stamps[3] = static_cast<std::int64_t>(f.background.format);
    }
    if (out != nullptr) {
        put_pose(f.camera, out);
        const float rest[23] = {f.lens.scale_x, f.lens.scale_y, f.lens.offset_x, f.lens.offset_y, f.intrinsics.fx, f.intrinsics.fy, f.intrinsics.cx, f.intrinsics.cy,
                                static_cast<float>(f.intrinsics.width), static_cast<float>(f.intrinsics.height), f.light.valid ? 1.0f : 0.0f, f.light.intensity,
                                f.light.correction.x, f.light.correction.y, f.light.correction.z, static_cast<float>(f.thermal.status), f.thermal.headroom,
                                static_cast<float>(f.tracking), static_cast<float>(f.failure), static_cast<float>(f.view_width), static_cast<float>(f.view_height),
                                static_cast<float>(s->state()), f.new_image ? 1.0f : 0.0f};
        std::memcpy(out + 7, rest, sizeof rest);
        const Background& b = f.background;
        const float background[11] = {b.valid ? 1.0f : 0.0f, static_cast<float>(b.width), static_cast<float>(b.height), b.uv[0].x, b.uv[0].y, b.uv[1].x, b.uv[1].y,
                                      b.uv[2].x, b.uv[2].y, b.uv[3].x, b.uv[3].y};
        std::memcpy(out + 30, background, sizeof background);
    }
    return 1;
}

std::int32_t ar_projection(JageWorld* world, float near_plane, float far_plane, float* out) {
    const Session* s = session(world);
    if (s == nullptr || out == nullptr) return 0;
    const Mat4 m = s->projection(near_plane, far_plane);
    std::memcpy(out, m.m, sizeof m.m);
    return 1;
}

std::uint32_t ar_hit_test(JageWorld* world, float x, float y, float* out, std::uint64_t* ids, std::uint32_t capacity) {
    Session* s = session(world);
    if (s == nullptr) return 0;
    std::vector<Hit> hits;
    if (s->hit_test({x, y}, hits) != Status::Ok) return 0;
    for (std::size_t i = 0; i < hits.size() && i < capacity; ++i) {
        if (out != nullptr) {
            put_pose(hits[i].pose, out + i * 8);
            out[i * 8 + 7] = hits[i].distance;
        }
        if (ids != nullptr) {
            ids[i * 2] = static_cast<std::uint64_t>(hits[i].kind);
            ids[i * 2 + 1] = hits[i].trackable;
        }
    }
    return static_cast<std::uint32_t>(hits.size());
}

std::uint64_t ar_anchor_entity(JageWorld* world, std::uint64_t entity, const float* pose, std::uint64_t trackable) {
    if (world == nullptr || pose == nullptr) return 0;
    ecs::World& w = scripting::world_of(world);
    const ecs::Entity e = ecs::Entity::from_id(entity);
    const Pose p{{pose[0], pose[1], pose[2]}, {pose[3], pose[4], pose[5], pose[6]}};
    if (anchor_entity(w, e, p, trackable) != Status::Ok) return 0;
    return w.get_read<ArAnchor>(e)->anchor;
}

std::int32_t ar_anchor_release(JageWorld* world, std::uint64_t entity) {
    if (world == nullptr) return 0;
    return release_anchor(scripting::world_of(world), ecs::Entity::from_id(entity)) == Status::Ok ? 1 : 0;
}

std::uint32_t ar_planes(JageWorld* world, float* out, std::uint64_t* ids, std::uint32_t capacity) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    const std::span<const Plane> planes = s->planes();
    for (std::size_t i = 0; i < planes.size() && i < capacity; ++i) {
        const Plane& p = planes[i];
        if (out != nullptr) {
            float* o = out + i * 12;
            o[0] = static_cast<float>(p.type);
            o[1] = static_cast<float>(p.tracking);
            put_pose(p.center, o + 2);
            o[9] = p.extent_x;
            o[10] = p.extent_z;
            o[11] = static_cast<float>(p.polygon.size());
        }
        if (ids != nullptr) {
            ids[i * 2] = p.id;
            ids[i * 2 + 1] = p.subsumed_by;
        }
    }
    return static_cast<std::uint32_t>(planes.size());
}

std::uint32_t ar_plane_polygon(JageWorld* world, std::uint64_t plane, float* out, std::uint32_t capacity) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    for (const Plane& p : s->planes()) {
        if (p.id != plane) continue;
        for (std::size_t i = 0; out != nullptr && i < p.polygon.size() && i < capacity; ++i) {
            out[i * 2] = p.polygon[i].x;
            out[i * 2 + 1] = p.polygon[i].y;
        }
        return static_cast<std::uint32_t>(p.polygon.size());
    }
    return 0;
}

std::uint32_t ar_points(JageWorld* world, float* out, std::uint32_t* ids, std::uint32_t capacity) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    const std::span<const FeaturePoint> points = s->points();
    for (std::size_t i = 0; i < points.size() && i < capacity; ++i) {
        if (out != nullptr) {
            const float v[4] = {points[i].position.x, points[i].position.y, points[i].position.z, points[i].confidence};
            std::memcpy(out + i * 4, v, sizeof v);
        }
        if (ids != nullptr) ids[i] = points[i].id;
    }
    return static_cast<std::uint32_t>(points.size());
}

std::uint32_t ar_camera_image(JageWorld* world, std::uint8_t* out, std::uint32_t capacity, std::uint32_t* size) {
    const Session* s = session(world);
    ImageView info;
    const Status st = s == nullptr ? Status::NotOpen : s->copy_camera_image(out != nullptr ? std::span<std::uint8_t>(out, capacity) : std::span<std::uint8_t>(), info);
    if (st != Status::Ok && st != Status::InvalidArgument) return 0;
    if (size != nullptr) {
        size[0] = info.width;
        size[1] = info.height;
    }
    return static_cast<std::uint32_t>(static_cast<std::size_t>(info.width) * info.height);
}

// stride 7 is the first row's layout, 8 adds the stabilisation flag
std::uint32_t camera_configs(JageWorld* world, std::uint32_t* out, std::uint32_t capacity, std::size_t stride) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    const std::vector<CameraConfig> configs = s->camera_configs();
    for (std::size_t i = 0; out != nullptr && i < configs.size() && i < capacity; ++i) {
        const CameraConfig& c = configs[i];
        const std::uint32_t v[8] = {c.image_width, c.image_height, c.texture_width, c.texture_height, c.min_fps, c.max_fps, static_cast<std::uint32_t>(c.facing), c.stabilization ? 1u : 0u};
        std::memcpy(out + i * stride, v, stride * sizeof(std::uint32_t));
    }
    return static_cast<std::uint32_t>(configs.size());
}
std::uint32_t ar_camera_configs(JageWorld* world, std::uint32_t* out, std::uint32_t capacity) { return camera_configs(world, out, capacity, 7); }
std::uint32_t ar_camera_configs_stabilization(JageWorld* world, std::uint32_t* out, std::uint32_t capacity) { return camera_configs(world, out, capacity, 8); }

std::int32_t ar_capture(JageWorld* world, const char* path, std::uint32_t length, std::uint32_t flags) {
    Session* s = session(world);
    if (s == nullptr) return 0;
    if (path == nullptr || length == 0) return s->stop_capture() == Status::Ok ? 1 : 0;
    // bits 0 and 1 the image mode (0 none, 1 full, 2 half), bit 2 the mapping capture, bits 8 to 31 every k-th frame's image (0 as 1)
    const std::uint32_t mode = flags & 3u;
    if (mode > 2) return 0;
    CaptureOptions o;
    o.images = static_cast<CaptureImages>(mode);
    o.mapping = (flags & 4u) != 0;
    o.every = std::max(1u, flags >> 8);
    return s->start_capture(std::string_view(path, length), o) == Status::Ok ? 1 : 0;
}

std::uint32_t ar_observations(JageWorld* world, float* out, std::int64_t* stamps, std::uint32_t capacity) {
    MarkerTracker* t = world != nullptr ? marker_tracker_of(scripting::world_of(world)) : nullptr;
    if (t == nullptr) return 0;
    const std::span<const Observation> all = t->observations();
    for (std::size_t i = 0; i < all.size() && i < capacity && out != nullptr && stamps != nullptr; ++i) {
        const Observation& o = all[i];
        for (int c = 0; c < 4; ++c) out[i * 10 + static_cast<std::size_t>(2 * c)] = o.detection.corners[c].x, out[i * 10 + static_cast<std::size_t>(2 * c) + 1] = o.detection.corners[c].y;
        out[i * 10 + 8] = o.detection.margin;
        out[i * 10 + 9] = static_cast<float>(o.detection.hamming);
        stamps[i * 3] = o.detection.frame_timestamp_ns;
        stamps[i * 3 + 1] = static_cast<std::int64_t>(o.frame);
        stamps[i * 3 + 2] = static_cast<std::int64_t>(o.detection.id) | (o.region ? std::int64_t{1} << 32 : 0);
    }
    return static_cast<std::uint32_t>(all.size());
}

std::int32_t ar_route_progress(JageWorld* world, double* out) {
    const RouteProgress* p = world != nullptr ? route_progress_of(scripting::world_of(world)) : nullptr;
    if (p == nullptr) return 0;
    if (out != nullptr) {
        out[0] = p->progress(), out[1] = p->length(), out[2] = static_cast<double>(p->offset()), out[3] = static_cast<double>(p->lap());
        out[4] = p->on_track() ? 1 : 0;
    }
    return 1;
}

std::uint32_t ar_route_events(JageWorld* world, double* progress, std::uint64_t* words, std::uint32_t capacity) {
    if (world == nullptr) return 0;
    std::vector<StationEvent> taken;
    ecs::World& w = scripting::world_of(world);
    if (take_station_events(w, taken) == 0) return 0;
    if (progress == nullptr || words == nullptr) {
        const std::uint32_t n = static_cast<std::uint32_t>(taken.size());
        put_back_station_events(w, taken);
        return n;
    }
    const std::size_t n = std::min<std::size_t>(capacity, taken.size());
    for (std::size_t i = 0; i < n; ++i) {
        const StationEvent& e = taken[i];
        progress[i] = e.progress;
        words[i * 3] = e.key;
        words[i * 3 + 1] = static_cast<std::uint64_t>(e.kind) | (e.late ? 256u : 0u) | (static_cast<std::uint64_t>(e.lap) << 32);
        words[i * 3 + 2] = static_cast<std::uint64_t>(e.timestamp_ns);
    }
    taken.erase(taken.begin(), taken.begin() + static_cast<std::ptrdiff_t>(n));
    put_back_station_events(w, taken);
    return static_cast<std::uint32_t>(n);
}

std::int32_t ar_set_max_exposure_ms(JageWorld* world, float max_exposure_ms) {
    if (world == nullptr) return 0;
    return set_max_exposure_ms(scripting::world_of(world), max_exposure_ms) == Status::Ok ? 1 : 0;
}

std::int32_t ar_camera_exposure(JageWorld* world, std::int64_t* ns, float* out) {
    const Session* s = session(world);
    if (s == nullptr) return 0;
    const CameraExposure e = s->camera_exposure();
    if (ns != nullptr) {
        ns[0] = e.requested_max_ns;
        ns[1] = e.applied_max_ns;
        ns[2] = e.min_ns;
        ns[3] = e.max_ns;
        ns[4] = e.last_exposure_ns;
    }
    if (out != nullptr) {
        out[0] = e.cap_supported ? 1.0f : 0.0f;
        out[1] = e.iso;
        out[2] = e.max_iso;
        out[3] = e.exposure_offset;
    }
    return 1;
}

void fill(JageApi& t) {
    t.ar_frame = &ar_frame;
    t.ar_projection = &ar_projection;
    t.ar_hit_test = &ar_hit_test;
    t.ar_anchor_entity = &ar_anchor_entity;
    t.ar_anchor_release = &ar_anchor_release;
    t.ar_planes = &ar_planes;
    t.ar_plane_polygon = &ar_plane_polygon;
    t.ar_points = &ar_points;
    t.ar_camera_image = &ar_camera_image;
    t.ar_camera_configs = &ar_camera_configs;
    t.ar_capture = &ar_capture;
    t.ar_observations = &ar_observations;
    t.ar_camera_configs_stabilization = &ar_camera_configs_stabilization;
    t.ar_route_progress = &ar_route_progress;
    t.ar_route_events = &ar_route_events;
    t.ar_set_max_exposure_ms = &ar_set_max_exposure_ms;
    t.ar_camera_exposure = &ar_camera_exposure;
}

const schema::Registration g_abi{[] { scripting::provide(&fill); }};

}  // namespace
}  // namespace jage::ar
