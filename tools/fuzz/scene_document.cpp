// The scene document reader: Document::load on scene.json and its object files (asset-library packs deliver them from a URL), then the validation, the hash and the JSON writers over what loaded.
#include <string>
#include <vector>

#include "fuzz.hpp"
#include "scene_support.hpp"

namespace {

namespace ss = jage::fuzz::scene_support;

int run(std::span<const std::uint8_t> input) {
    const std::string root = jage::fuzz::scratch_directory("scene_document");
    const std::string folder = jage::platform::join(root, "document");
    ss::write_document(input, folder);
    jage::scene::Document doc;
    std::vector<jage::scene::Issue> issues;
    if (!doc.load(folder, issues)) return 0;
    ss::require_consistent(doc);
    doc.validate(issues);
    (void)doc.content_hash();
    (void)doc.scene_json();
    for (const jage::scene::LocalId r : doc.roots()) (void)doc.entity_json(r);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::scene::Document doc;
    doc.set_name("seed");
    const jage::scene::LocalId root = doc.create("Root", {}).id;
    const jage::scene::LocalId child = doc.create("Child", root).id;
    (void)doc.create("Other", child);
    const std::string folder = jage::platform::join(jage::fuzz::scratch_directory("scene_document"), "seed");
    std::vector<jage::scene::Issue> issues;
    if (!doc.save(folder, issues, false)) return {};
    return {ss::read_document(folder)};
}

}  // namespace

JAGE_FUZZ_HARNESS(scene_document, run, seeds);
