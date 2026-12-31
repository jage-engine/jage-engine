// The dry volumes of a project read by the world that shows it, with no editor and no scripting services: the dedicated server's case.
#include <array>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/water/dry.hpp"
#include "jage/water/water.hpp"
#include "phase.hpp"

namespace jage::water {
namespace {
// a mask dry over its half towards +x
bool write_mask(const std::string& path) {
    assets::Image image;
    image.width = image.height = 16;
    image.pixels.assign(16 * 16 * 4, 255);
    for (std::size_t i = 0; i < 16 * 16; ++i)
        if (i % 16 < 8) std::memset(&image.pixels[i * 4], 0, 3);
    return platform::write_file(path, assets::encode_png(image));
}

// a closed box of 20 x 10 x 8 m around the mesh's origin
bool write_room(const std::string& folder) {
    std::array<float, 24> at{};
    for (std::size_t v = 0; v < 8; ++v) {
        at[v * 3] = (v & 1) != 0 ? 10.0f : -10.0f;
        at[v * 3 + 1] = (v & 2) != 0 ? 5.0f : -5.0f;
        at[v * 3 + 2] = (v & 4) != 0 ? 4.0f : -4.0f;
    }
    static constexpr std::array<std::uint16_t, 36> kFaces{0, 4, 6, 0, 6, 2, 1, 3, 7, 1, 7, 5, 0, 1, 5, 0, 5, 4, 2, 6, 7, 2, 7, 3, 0, 2, 3, 0, 3, 1, 4, 5, 7, 4, 7, 6};
    std::vector<std::uint8_t> bin(sizeof at + sizeof kFaces);
    std::memcpy(bin.data(), at.data(), sizeof at);
    std::memcpy(bin.data() + sizeof at, kFaces.data(), sizeof kFaces);
    return platform::write_file(platform::join(folder, "room.bin"), bin) &&
           platform::write_text(platform::join(folder, "room.gltf"),
                                R"({"asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}], "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
  "accessors": [{"bufferView": 0, "componentType": 5126, "count": 8, "type": "VEC3", "min": [-10, -5, -4], "max": [10, 5, 4]}, {"bufferView": 1, "componentType": 5123, "count": 36, "type": "SCALAR"}],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 96}, {"buffer": 0, "byteOffset": 96, "byteLength": 72}], "buffers": [{"uri": "room.bin", "byteLength": 168}]})");
}

bool wet(ecs::World& world, schema::Vec3 at) {
    SurfaceSample s;
    return sample_water(world, at, 600, 60, s);
}

bool dry_project() {
    const auto fail = [](const std::string& why) { core::emit(core::Severity::Error, "water", "the dry volumes of a world's own project: " + why); return false; };
    const platform::ScopedTempDir temp("probe-dry-project");
    const std::string folder = platform::join(temp.path(), "project"), water = platform::join(folder, "assets/water");
    std::string error;
    if (!scene::Project::create(folder, "Dry", error)) return fail(error);
    if (!platform::create_directories(water) || !write_mask(platform::join(water, "half_mask.png")) || !write_room(water)) return fail("its files are not written");
    std::uint64_t mask = 0, mesh = 0;
    {
        assets::Database db(folder);
        if (!db.open()) return fail("its asset database does not open");
        db.scan();
        const auto a = db.find_path("water/half_mask.png"), b = db.find_path("water/room.gltf");
        if (a == nullptr || b == nullptr || !db.save_manifest()) return fail("the scan finds no mask and mesh");
        mask = a->id.value;
        mesh = b->id.value;
    }
    scene::Project project;
    if (!project.open(folder, error)) return fail(error);
    link_water_components();
    ecs::World world;
    const scene::SceneManager scenes(world, project);
    const ecs::Entity sea = world.create<scene::Transform, Ocean>();
    world.get<Ocean>(sea)->preset = OceanPreset::Calm;
    world.get<Ocean>(sea)->weather = WeatherLink::Manual;
    const ecs::Entity basin = world.create<scene::Transform, WaterExcluder>(), room = world.create<scene::Transform, WaterExcluder>();
    WaterExcluder& m = *world.get<WaterExcluder>(basin);
    m.shape = ExcluderShape::Mask;
    m.size = {40, 20, 40};
    m.mask.id = mask;
    world.get<scene::Transform>(room)->position = {200, 0, 0};
    WaterExcluder& r = *world.get<WaterExcluder>(room);
    r.shape = ExcluderShape::Mesh;
    r.mesh.id = mesh;
    if (wet(world, {10, -2, 0})) return fail("the ocean stands in the dry half of the mask");
    if (!wet(world, {-10, -2, 0})) return fail("the wet half of the mask holds no ocean");
    if (wet(world, {205, -2, 2})) return fail("the ocean stands in the closed mesh");
    if (!wet(world, {205, -2, 6})) return fail("no ocean beside the closed mesh");
    release_dry_volumes(world);
    return true;
}

// without the readers an editor or an earlier probe's game left, as a dedicated server has none
bool probe_dry_project() {
    DryBinder editor = set_dry_binder({}), services = set_dry_services({});
    const bool ok = dry_project();
    (void)set_dry_services(std::move(services));
    (void)set_dry_binder(std::move(editor));
    return ok;
}
}  // namespace
}  // namespace jage::water

JAGE_TEST_SCENE_PROBE("dry_project", "water", &jage::water::probe_dry_project);
