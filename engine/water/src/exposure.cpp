#include "exposure.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "dry_project.hpp"
#include "surf.hpp"

namespace jage::water {
namespace {
constexpr double kEdge = 4;                       // texels over which the map runs to 1 at its rectangle's edge
constexpr std::size_t kMaxFile = std::size_t{512} << 20;

struct Read {
    std::weak_ptr<detail::ExposureAsset> asset;
    std::shared_ptr<std::atomic_bool> done;
};
struct Registry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::shared_ptr<detail::ExposureAsset>> bound;
    std::map<std::pair<std::string, std::uint64_t>, Read> read;  // by the project's root and the asset
};
// never destroyed: a read in the background can outlive the statics of this file
Registry& registry() {
    static Registry* r = new Registry;
    return *r;
}
std::atomic<std::uint64_t> g_version{1};

double mix(double a, double b, double t) { return a + (b - a) * t; }

bool sized(const ExposureTexels& t, std::string& error) {
    if (t.width == 0 || t.height == 0 || t.width > kExposureSide || t.height > kExposureSide)
        error = "a map of " + std::to_string(t.width) + " x " + std::to_string(t.height) + " texels; a side has 1 to " + std::to_string(kExposureSide);
    else if (t.values.size() != std::size_t{t.width} * t.height)
        error = std::to_string(t.values.size()) + " texels for " + std::to_string(t.width) + " x " + std::to_string(t.height);
    else return true;
    return false;
}

// the texture's own file: a build ships it as the project holds it
bool read_texels(const platform::ResolvedRoot& root, std::uint64_t id, ExposureTexels& out, std::string& error) {
    JAGE_PROFILE_ZONE("water.exposure-read", "water");
    const assets::AssetId asset{id};
    assets::Manifest manifest;
    std::string path;
    std::vector<std::uint8_t> bytes;
    const auto refuse = [&](const std::string& what) { error = "surf_exposure " + what + (error.empty() ? "" : ": " + error) + "; the body keeps its whole surf (manual 37, \"Quiet water behind an island\")"; return false; };
    if (!assets::manifest_file(root, path, error) || !manifest.load(path)) return refuse(asset.str() + ": the asset manifest does not read");
    const auto* entry = manifest.find(manifest.resolve(asset));
    if (entry == nullptr || entry->missing) return refuse(asset.str() + " is no asset of this project");
    assets::Image image;
    if (!assets::project_file(root, entry->path, path, error) || !platform::read_file_bounded(path, kMaxFile, bytes) || !assets::decode_image(bytes, image, error))
        return refuse(entry->path + " is no texture that reads");
    out.width = image.width;
    out.height = image.height;
    out.values = detail::red_channel(image);
    std::string why;
    if (!sized(out, why)) { error.clear(); return refuse(entry->path + " is " + why); }
    return true;
}

// the maps a scene's seas and lakes name are read with the scene
scene::SceneBinding prepare(const scene::Project& project, const scene::Document& doc, bool immediate, scene::SceneReads* reads) {
    std::map<std::uint64_t, std::pair<std::shared_ptr<const detail::ExposureAsset>, std::shared_ptr<const std::atomic_bool>>> maps;
    bool water = false;
    const auto root = project.resolved_root();
    const auto look = [&](const core::json::Value& body) {
        water = true;
        const auto* ref = body.find("surf_exposure");
        const std::uint64_t id = ref != nullptr && ref->type() == core::json::Type::String ? assets::AssetId::parse(ref->as_string()).value : 0;
        if (id == 0 || maps.contains(id)) return;
        std::shared_ptr<std::atomic_bool> done;
        auto asset = detail::exposure_asset(root, id, immediate, &done);
        if (reads != nullptr && done) reads->push_back(done);
        maps[id] = {std::move(asset), std::move(done)};
    };
    for (const scene::LocalId id : doc.all())
        for (const char* type : {"Ocean", "Water"})
            if (const auto it = doc.find(id)->components.find(type); it != doc.find(id)->components.end()) look(it->second);
    for (const char* type : {"Ocean", "Water"})
        if (const auto it = doc.singletons().find(type); it != doc.singletons().end()) look(it->second);
    if (!water) return {};
    return [root, maps = std::move(maps)](ecs::World& world, std::span<const ecs::Entity> rows) {
        detail::set_surf_project(world, root);
        for (const ecs::Entity row : rows) {
            const Ocean* sea = world.get_read<Ocean>(row);
            const Water* body = sea == nullptr ? world.get_read<Water>(row) : nullptr;
            const auto it = maps.find(sea != nullptr ? sea->surf_exposure.id : body != nullptr ? body->surf_exposure.id : 0);
            if (it != maps.end() && it->second.first) detail::adopt_exposure(world, row, it->second.first, it->second.second);
        }
    };
}
// a build ships the texture itself
bool bake(const scene::Project&, const scene::Document&, std::vector<std::uint8_t>& bytes, std::string&, const std::atomic<bool>*) { bytes.clear(); return true; }
}  // namespace

double surf_exposure_at(const SurfExposure& map, double x, double z) noexcept {
    if (!map.texels || !(x > map.min_x && x < map.max_x && z > map.min_z && z < map.max_z)) return 1;
    const ExposureTexels& t = *map.texels;
    const double u = (x - map.min_x) / (map.max_x - map.min_x) * static_cast<double>(t.width), v = (z - map.min_z) / (map.max_z - map.min_z) * static_cast<double>(t.height);
    const double qu = std::clamp(u - 0.5, 0.0, static_cast<double>(t.width - 1)), qv = std::clamp(v - 0.5, 0.0, static_cast<double>(t.height - 1));
    const std::uint32_t i = std::min(static_cast<std::uint32_t>(qu), t.width - 1), k = std::min(static_cast<std::uint32_t>(qv), t.height - 1);
    const std::uint32_t i1 = std::min(i + 1, t.width - 1), k1 = std::min(k + 1, t.height - 1);
    const double tu = qu - static_cast<double>(i), tv = qv - static_cast<double>(k);
    const auto at = [&](std::uint32_t col, std::uint32_t row) { return static_cast<double>(t.values[std::size_t{row} * t.width + col]) / 255.0; };
    const double held = mix(mix(at(i, k), at(i1, k), tu), mix(at(i, k1), at(i1, k1), tu), tv);
    const double inside = std::min(std::min(u, static_cast<double>(t.width) - u), std::min(v, static_cast<double>(t.height) - v));
    return inside >= kEdge ? held : mix(1.0, held, std::clamp(inside / kEdge, 0.0, 1.0));
}

ExposureWindow exposure_window(const SurfExposure& map, double x, double z, double cell, std::uint32_t size) {
    ExposureWindow w;
    if (!map.texels || size == 0) return w;
    const ExposureTexels& t = *map.texels;
    const double per_x = static_cast<double>(t.width) / (map.max_x - map.min_x), per_z = static_cast<double>(t.height) / (map.max_z - map.min_z);
    const double u0 = (x + 0.5 * cell - map.min_x) * per_x, v0 = (z + 0.5 * cell - map.min_z) * per_z;
    const double span = static_cast<double>(size - 1) * cell, u1 = u0 + span * per_x, v1 = v0 + span * per_z;
    if (u1 <= 0 || v1 <= 0 || u0 >= static_cast<double>(t.width) || v0 >= static_cast<double>(t.height)) return w;
    const auto texel = [](double at, std::uint32_t side) { return core::saturate_cast<std::uint32_t>(std::clamp(std::floor(at), 0.0, static_cast<double>(side - 1))); };
    const std::uint32_t c0 = texel(u0 - 0.5, t.width), c1 = texel(u1 + 0.5, t.width), r0 = texel(v0 - 0.5, t.height), r1 = texel(v1 + 0.5, t.height);
    const std::uint32_t across = c1 - c0 + 1, down = r1 - r0 + 1, stride = (across + 3u) / 4u * 4u;
    std::vector<std::uint8_t> kept(std::size_t{stride} * down, 255);
    bool lee = false;
    for (std::uint32_t k = 0; k < down; ++k) {
        const std::uint8_t* row = t.values.data() + std::size_t{r0 + k} * t.width + c0;
        std::copy_n(row, across, kept.data() + std::size_t{k} * stride);
        lee = lee || std::any_of(row, row + across, [](std::uint8_t v) { return v != 255; });
    }
    if (!lee) return w;
    w.at[0] = static_cast<float>(u0 - static_cast<double>(c0)); w.at[1] = static_cast<float>(v0 - static_cast<double>(r0));
    w.at[2] = static_cast<float>(cell * per_x); w.at[3] = static_cast<float>(cell * per_z);
    w.map[0] = -static_cast<float>(c0); w.map[1] = -static_cast<float>(r0);
    w.map[2] = static_cast<float>(t.width); w.map[3] = static_cast<float>(t.height);
    w.across = across;
    w.down = down;
    w.stride = stride;
    w.values = std::move(kept);
    return w;
}

bool bind_surf_exposure(std::uint64_t asset, ExposureTexels texels) {
    std::string error;
    if (asset == 0 || !sized(texels, error)) {
        core::emit(core::Severity::Error, "water", "surf exposure: " + (error.empty() ? "no asset id" : error));
        return false;
    }
    auto made = std::make_shared<detail::ExposureAsset>(asset);
    made->publish(std::make_shared<const ExposureTexels>(std::move(texels)));
    Registry& r = registry();
    const std::lock_guard<std::mutex> lock(r.mutex);
    r.bound[asset] = std::move(made);
    g_version.fetch_add(1, std::memory_order_release);
    return true;
}

void forget_surf_exposure(std::uint64_t asset) {
    Registry& r = registry();
    const std::lock_guard<std::mutex> lock(r.mutex);
    if (std::erase_if(r.read, [&](const auto& e) { return asset == 0 || e.first.second == asset; }) == 0) return;
    g_version.fetch_add(1, std::memory_order_release);
}

std::uint64_t detail::exposure_version() noexcept { return g_version.load(std::memory_order_acquire); }

std::shared_ptr<const detail::ExposureAsset> detail::exposure_asset(const std::shared_ptr<const platform::ResolvedRoot>& root, std::uint64_t id, bool immediate, std::shared_ptr<std::atomic_bool>* done) {
    std::shared_ptr<ExposureAsset> asset;
    const auto ended = std::make_shared<std::atomic_bool>(false);
    {
        Registry& r = registry();
        const std::lock_guard<std::mutex> lock(r.mutex);
        if (const auto it = r.bound.find(id); it != r.bound.end()) return it->second;
        if (id == 0 || !root) return nullptr;
        std::erase_if(r.read, [](const auto& e) { return e.second.asset.expired(); });
        Read& kept = r.read[{root->as_given(), id}];
        // a caller that needs the map now does not wait for a read under way
        if (auto have = kept.asset.lock(); have && (!immediate || kept.done->load(std::memory_order_acquire))) {
            if (done != nullptr) *done = kept.done;
            return have;
        }
        asset = std::make_shared<ExposureAsset>(id);
        kept = {asset, ended};
    }
    if (done != nullptr) *done = ended;
    prepare_water_asset(immediate, [asset, root](std::string& error) {
        auto texels = std::make_shared<ExposureTexels>();
        if (!read_texels(*root, asset->id(), *texels, error)) return false;
        asset->publish(std::move(texels));
        return true;
    }, ended);
    return asset;
}

void detail::register_exposures() { scene::add_scene_file({"water-exposure", ".none", &bake, &prepare}); }

}  // namespace jage::water
