#include "jage/core/content_hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

struct SceneContentIdentity {
    jage::core::ContentHash asset;
    jage::core::ContentHash state;
};
JAGE_COMPONENT(SceneContentIdentity, 1) { JAGE_FIELD(asset); JAGE_FIELD(state); }

JAGE_TEST(content_hash, a_scene_document_preserves_both_halves_of_nested_hashes) {
    namespace sc = jage::scene;
    namespace s = jage::schema;
    namespace p = jage::platform;
    const SceneContentIdentity original{{UINT64_MAX, 0x8000000000000001ULL}, jage::core::content_hash("abc")};
    const s::Type* type = s::find_type("SceneContentIdentity");
    JAGE_CHECK(type != nullptr);
    sc::Document document;
    auto& entity = document.create("Identity", {});
    const sc::LocalId id = entity.id;
    entity.components["SceneContentIdentity"] = s::to_json(*type, &original);
    const jage::test::TempDir directory_tmp_1("scene-content-hash", false);
    const std::string& directory = directory_tmp_1.path();
    std::vector<sc::Issue> issues;
    JAGE_CHECK(document.save(directory, issues) && issues.empty());
    sc::Document loaded;
    JAGE_CHECK(loaded.load(directory, issues) && issues.empty());
    const sc::Entity* back = loaded.find(id);
    JAGE_CHECK(back != nullptr);
    SceneContentIdentity restored;
    std::vector<s::Issue> schema_issues;
    JAGE_CHECK(s::from_json(*type, back->components.at("SceneContentIdentity"), &restored, schema_issues));
    JAGE_CHECK(schema_issues.empty());
    JAGE_CHECK(restored.asset == original.asset && restored.state == original.state);
    JAGE_CHECK(loaded.content_hash() == document.content_hash());
    (void)p::remove_directory(directory);
}
