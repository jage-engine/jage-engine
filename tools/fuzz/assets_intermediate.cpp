// The import packs a cache server hands back: unpack_index on the dependency list under a base key, and unpack_intermediate on a pack, which writes files below the intermediate folder.
#include <string>

#include "fuzz.hpp"
#include "intermediate.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace {

using jage::fuzz::Bytes;

// The first byte picks the reader; a pack names files below an empty assets folder, so a dependency whose hash cannot match ends the unpack.
int run(std::span<const std::uint8_t> input) {
    if (input.empty()) return 0;
    const std::span<const std::uint8_t> body = input.subspan(1);
    if (input[0] % 2 == 0) {
        std::vector<std::string> deps;
        if (jage::assets::unpack_index(body, deps)) {
            for (const std::string& d : deps) {
                JAGE_FUZZ_REQUIRE(jage::assets::safe_relative(d));
            }
        }
        return 0;
    }
    const std::string root = jage::fuzz::scratch_directory("assets_intermediate");
    const std::string assets = jage::platform::join(root, "assets");
    const std::string intermediate = jage::platform::join(root, "intermediate");
    (void)jage::platform::remove_directory(intermediate);
    (void)jage::platform::create_directories(assets);
    (void)jage::platform::create_directories(intermediate);
    const jage::platform::ResolvedRoot project(root);
    jage::assets::ImportOutput out;
    if (!jage::assets::unpack_intermediate(body, project, intermediate, out)) return 0;
    for (const std::string& name : out.files) {
        JAGE_FUZZ_REQUIRE(jage::assets::safe_relative(name));
        JAGE_FUZZ_REQUIRE(jage::platform::exists(jage::platform::join(intermediate, name)));
    }
    return 0;
}

std::vector<Bytes> seeds() {
    std::vector<Bytes> out;
    Bytes index = {0};
    const Bytes packed = jage::assets::pack_index({"Models/a.fbx", "Textures/b.png"});
    index.insert(index.end(), packed.begin(), packed.end());
    out.push_back(std::move(index));
    const std::string root = jage::fuzz::scratch_directory("assets_intermediate");
    const std::string assets = jage::platform::join(root, "assets");
    const std::string intermediate = jage::platform::join(root, "seed-intermediate");
    (void)jage::platform::create_directories(assets);
    (void)jage::platform::create_directories(intermediate);
    const std::string text = "pixels";
    if (jage::platform::write_file(jage::platform::join(intermediate, "image.bin"), std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()))) {
        jage::assets::ImportOutput made;
        made.kind = jage::assets::Kind::Texture;
        made.files = {"image.bin"};
        made.subassets = {"main"};
        made.metadata = jage::core::json::Value(jage::core::json::Object{});
        Bytes pack = {1};
        Bytes blob;
        const jage::platform::ResolvedRoot project(root);
        if (jage::assets::pack_intermediate(project, intermediate, made, blob)) {
            pack.insert(pack.end(), blob.begin(), blob.end());
            out.push_back(std::move(pack));
        }
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(assets_intermediate, run, seeds);
