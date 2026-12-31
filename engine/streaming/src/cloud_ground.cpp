// The land under a streamed world's clouds (manual 38).
#include "jage/streaming/cloud_ground.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/pack.hpp"

namespace jage::streaming {

bool LandHeights::update(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const Code& code) {
    bool changed = false;
    for (std::uint32_t n = (z0 + kFarStride - 1) / kFarStride; n < depth && n * kFarStride <= z1; ++n)
        for (std::uint32_t m = (x0 + kFarStride - 1) / kFarStride; m < width && m * kFarStride <= x1; ++m) {
            std::uint16_t now = 0;
            std::uint16_t& c = codes[static_cast<std::size_t>(n) * width + m];
            if (!code(m * kFarStride, n * kFarStride, now) || now == c) continue;
            c = now;
            changed = true;
        }
    return changed;
}

LandHeights land_heights(const FarTerrain& far, const scene::WorldGrid& grid) {
    const FarTerrainHead& h = far.head;
    const std::uint32_t cells = h.samples - 1, quads = h.tile_samples - 1;
    LandHeights l;
    l.x = h.origin_x;
    l.z = h.origin_z;
    l.step = h.cell / cells;
    l.base = h.base;
    l.quantum = h.quantum;
    // the last far tiles reach over the world's edge
    l.width = std::min(grid.count_x * quads / kFarStride, h.count_x * cells) + 1;
    l.depth = std::min(grid.count_z * quads / kFarStride, h.count_z * cells) + 1;
    l.codes.resize(static_cast<std::size_t>(l.width) * l.depth);
    for (std::uint32_t z = 0; z < l.depth; ++z)
        for (std::uint32_t x = 0; x < l.width; ++x) {
            const std::uint32_t tx = std::min(x / cells, h.count_x - 1), tz = std::min(z / cells, h.count_z - 1);
            l.codes[static_cast<std::size_t>(z) * l.width + x] =
                far.codes[static_cast<std::size_t>(tz) * h.count_x + tx][static_cast<std::size_t>(z - tz * cells + 1) * (h.samples + 2) + (x - tx * cells + 1)];
        }
    return l;
}

std::shared_ptr<const weather::CloudGround> cloud_ground_of(const LandHeights& land) {
    weather::GroundHeights g;
    g.x = land.x;
    g.z = land.z;
    g.step = land.step;
    g.width = land.width;
    g.depth = land.depth;
    g.row = [&land](std::uint32_t z, std::span<float> out) {
        const std::uint16_t* const row = land.codes.data() + static_cast<std::size_t>(z) * land.width;
        for (std::size_t x = 0; x < out.size(); ++x) out[x] = static_cast<float>(land.base + land.quantum * row[x]);
    };
    const double place[5] = {land.x, land.z, land.step, land.base, land.quantum};
    g.key = core::xxh64(land.codes.data(), land.codes.size() * sizeof(std::uint16_t), core::xxh64(place, sizeof place, land.width));
    return weather::build_cloud_ground(g);
}

std::shared_ptr<const weather::CloudGround> read_cloud_ground(std::span<const std::uint8_t> far_bytes, const scene::WorldGrid& grid, std::string& error) {
    FarTerrain far;
    if (!read_far_terrain(far_bytes, far, error)) return nullptr;
    return cloud_ground_of(land_heights(far, grid));
}

std::shared_ptr<const weather::CloudGround> project_cloud_ground(const scene::Project& project, std::string_view world, std::string& error) {
    std::string path, index_path;
    std::vector<std::uint8_t> bytes, index_bytes;
    WorldIndex index;
    if (far_terrain_path(project, world, path, error) && packed_index_path(project, world, PackageTarget::Client, index_path, error) && platform::exists(path) &&
        platform::read_file(path, bytes) && platform::read_file(index_path, index_bytes) && WorldIndex::parse(index_bytes, index, error))
        return read_cloud_ground(bytes, index_grid(index), error);
    error.clear();
    BuildResult r;
    if (!build_world_index(project, world, BuildOptions{}, r, error) || !WorldIndex::parse(r.bytes, index, error)) return nullptr;
    if (!r.terrain.terrain) return nullptr;
    std::string chunks_dir;
    if (!project.scene_path(world, "chunks", chunks_dir, error)) return nullptr;
    const scene::WorldGrid grid = index_grid(index);
    if (!bake_far_terrain(chunks_dir, grid, r.terrain, 0, bytes, error, project.resolved_root().get())) return nullptr;
    return read_cloud_ground(bytes, grid, error);
}

struct LiveCloudGround::Build {
    LandHeights land;
    std::shared_ptr<const weather::CloudGround> made;
    jobs::Counter done;
};

void LiveCloudGround::start(LandHeights land) {
    land_ = std::move(land);
    due_ = false;
}

void LiveCloudGround::edit(std::uint32_t x0, std::uint32_t z0, std::uint32_t x1, std::uint32_t z1, const LandHeights::Code& code) {
    if (!land_.codes.empty() && land_.update(x0, z0, x1, z1, code)) due_ = true;
}

void LiveCloudGround::frame(ecs::World& world) {
    if (build_ != nullptr && build_->done.done()) weather::set_cloud_ground(world, std::exchange(build_, nullptr)->made);
    if (!due_ || build_ != nullptr) return;
    due_ = false;
    build_ = std::make_shared<Build>();
    build_->land = land_;
    jobs::run(jobs::JobDesc{.name = "weather.ground", .subsystem = "weather", .fn = [b = build_.get()] { b->made = cloud_ground_of(b->land); }, .signal = &build_->done, .background = true});
}

bool LiveCloudGround::closed() const { return build_ == nullptr || build_->done.done(); }

namespace {
// `jage weather land`: the world's own weather over its terrain at a moment
int weather_land(std::span<const std::string_view> args) {
    std::string_view world, project_dir;
    double at = 0;
    bool good = true;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--world" && i + 1 < args.size()) world = args[++i];
        else if (a == "--at" && i + 1 < args.size()) {
            const std::string text(args[++i]);
            char* end = nullptr;
            at = std::strtod(text.c_str(), &end);
            good = good && !text.empty() && *end == '\0' && at >= 0 && at <= 1e9;
        }
        else if (project_dir.empty() && !a.starts_with("--")) project_dir = a;
        else good = false;
    }
    if (!good || project_dir.empty() || world.empty()) { std::printf("usage: jage weather land <project> --world <name> [--at s]\n"); return 2; }
    scene::Project project;
    std::string error;
    scene::Document doc;
    std::vector<scene::Issue> issues;
    if (!project.open(project_dir, error)) { std::printf("%s\n", error.c_str()); return 1; }
    if (!project.load_document(std::string(world), doc, issues, error) || doc.kind() != scene::DocumentKind::World) {
        std::printf("%.*s is not a world of the project\n", static_cast<int>(world.size()), world.data());
        return 1;
    }
    const std::shared_ptr<const weather::CloudGround> land = project_cloud_ground(project, world, error);
    if (land == nullptr && !error.empty()) { std::printf("%s\n", error.c_str()); return 1; }
    ecs::World w;
    weather::link_weather_components();
    (void)scene::instantiate(doc, w);
    weather::set_cloud_ground(w, land);
    constexpr std::uint32_t kHz = 60;
    const weather::CloudMoment moment = weather::cloud_moment(w, core::saturate_cast<std::uint64_t>(at * kHz), kHz);
    const weather::CloudLandReport r = weather::cloud_land_report(moment.sky());
    using core::json::Value;
    const auto number = [](float v) { return Value(static_cast<double>(v)); };
    const Value answer(core::json::Object{{"weather", Value(moment.weather.present)}, {"terrain", Value(r.land)}, {"highest_ground", number(r.highest)}, {"highest_at", Value(core::json::Array{Value(r.x), Value(r.z)})},
                                          {"cloud_altitude", number(moment.weather.cloud_altitude)}, {"above_ground", Value(moment.weather.cloud_altitude_above == weather::CloudHeight::Ground)},
                                          {"base_low", number(r.base_low)}, {"base_high", number(r.base_high)}, {"summits", Value(static_cast<std::int64_t>(r.summits))}, {"reached", Value(static_cast<std::int64_t>(r.reached))},
                                          {"reaches", Value(r.reaches())}, {"line", Value(weather::cloud_land_line(r))}});
    std::printf("%s\n", core::json::write(answer).c_str());
    return 0;
}
[[maybe_unused]] const bool g_land_command = (weather::register_land_command(&weather_land), true);
}  // namespace

}  // namespace jage::streaming
