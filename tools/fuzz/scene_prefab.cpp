// Prefab expansion: a scene whose entities name a prefab and carry overrides, expanded against a prefab document, both read from disk (the input is two documents divided by a 0xFF byte).
#include <algorithm>
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "scene_support.hpp"
#include "jage/scene/prefab.hpp"

namespace {

namespace ss = jage::fuzz::scene_support;

int run(std::span<const std::uint8_t> input) {
    const auto cut = std::find(input.begin(), input.end(), std::uint8_t{0xFF});
    const std::size_t split = static_cast<std::size_t>(cut - input.begin());
    const std::string root = jage::fuzz::scratch_directory("scene_prefab");
    ss::write_document(input.first(split), jage::platform::join(root, "scene"));
    ss::write_document(split < input.size() ? input.subspan(split + 1) : std::span<const std::uint8_t>(), jage::platform::join(root, "prefab"));
    jage::scene::Document scene, prefab;
    std::vector<jage::scene::Issue> issues;
    if (!scene.load(jage::platform::join(root, "scene"), issues) || !prefab.load(jage::platform::join(root, "prefab"), issues)) return 0;
    jage::scene::Document expanded;
    (void)jage::scene::expand_prefabs(scene, [&](std::string_view) { return &prefab; }, expanded, issues);
    ss::require_consistent(expanded);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    const std::string root = jage::fuzz::scratch_directory("scene_prefab");
    jage::scene::Document prefab;
    prefab.set_name("crate");
    prefab.set_prefab(true);
    const jage::scene::LocalId top = prefab.create("Crate", {}).id;
    (void)prefab.create("Lid", top);
    jage::scene::Document scene;
    scene.set_name("level");
    jage::scene::Entity& instance = scene.create("Crate 1", {});
    instance.prefab = std::make_unique<jage::scene::PrefabInstance>();
    instance.prefab->path = "prefabs/crate";
    std::vector<jage::scene::Issue> issues;
    if (!prefab.save(jage::platform::join(root, "seed-prefab"), issues, false) || !scene.save(jage::platform::join(root, "seed-scene"), issues, false)) return {};
    jage::fuzz::Bytes seed = ss::read_document(jage::platform::join(root, "seed-scene"));
    seed.push_back(0xFF);
    const jage::fuzz::Bytes second = ss::read_document(jage::platform::join(root, "seed-prefab"));
    seed.insert(seed.end(), second.begin(), second.end());
    return {seed};
}

}  // namespace

JAGE_FUZZ_HARNESS(scene_prefab, run, seeds);
