// One impostor for a whole tree by one switch: the import setting, a prefab, an entity, their undo, model.place and the preview (manual 15).
#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"

namespace {
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace a = jage::assets;
namespace p = jage::platform;
namespace j = jage::core::json;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}
j::Value parsed(const std::string& text) {
    j::Value v;
    j::ParseError at;
    JAGE_CHECK(j::parse(text, v, at));
    return v;
}

// A project with the test model and prefabs made from its cube: "Tree" with three levels of four parts, "Shed" without a LOD group.
struct ModelProject {
    p::ScopedTempDir dir;
    ed::Session s;
    std::string mesh;
    bool ok = false;

    explicit ModelProject(const char* tag) : dir(tag) {
        s.autosave_enabled = false;
        std::string error;
        if (!sc::Project::create(dir.path(), "whole-impostor", error) || !p::create_directories(p::join(dir.path(), "assets/models"))) return;
        for (const char* f : {"scene.gltf", "scene.bin", "crate_albedo.png"}) {
            std::vector<std::uint8_t> bytes;
            if (!p::read_file(std::string(JAGE_REPO_ROOT) + "/engine/assets/tests/fixtures/model/" + f, bytes) || !p::write_file(p::join(dir.path(), std::string("assets/models/") + f), bytes)) return;
        }
        {
            a::Database db(dir.path());
            if (!db.open()) return;
            db.scan();
            for (const a::AssetRecord& r : db.records()) for (const a::SubAsset& sub : r.subassets) if (sub.name == "mesh:Cube") mesh = sub.id.str();
            if (!db.save()) return;
        }
        ok = !mesh.empty() && s.open_project(dir.path(), error) && s.open_scene("main", error) != nullptr && prefab("Tree", true) && prefab("Shed", false) && s.run("scene.save-all").ok;
        if (!error.empty()) std::printf("    %s\n", error.c_str());
    }
    std::string create(const char* name, const std::string& parent) {
        const ed::CommandResult r = s.run("entity.create", parent.empty() ? obj({{"name", j::Value(name)}}) : obj({{"name", j::Value(name)}, {"parent", j::Value(parent)}}));
        const j::Value* id = r.ok ? (r.value.find("created") != nullptr ? r.value.find("created") : r.value.find("id")) : nullptr;
        return id != nullptr ? id->as_string() : std::string();
    }
    [[nodiscard]] bool add(const std::string& id, const char* type, const std::string& value) { return s.run("component.add", obj({{"id", j::Value(id)}, {"type", j::Value(type)}, {"value", parsed(value)}})).ok; }
    std::string tree(const char* name, bool levels) {
        const std::string root = create(name, {});
        bool made = !root.empty();
        if (levels) made = made && add(root, "LodGroup", R"({ "size": 3, "reference_point": [0, 1, 0], "cross_fade": true, "levels": [{ "screen_height": 0.6 }, { "screen_height": 0.3 }, { "screen_height": 0.01 }] })");
        for (int level = 0; level < (levels ? 3 : 1); ++level) for (int part = 0; part < 4; ++part) {
            const std::string id = create(("Part " + std::to_string(level) + std::to_string(part)).c_str(), root);
            made = made && add(id, "Transform", "{ \"position\": [" + std::to_string(part) + ", 0.5, 0] }") && add(id, "MeshRenderer", "{ \"mesh\": \"" + mesh + "\" }");
            if (levels) made = made && add(id, "LodMember", "{ \"group\": \"" + root + "\", \"level\": " + std::to_string(level) + " }");
        }
        return made ? root : std::string();
    }
    [[nodiscard]] bool prefab(const char* name, bool levels) {
        const std::string root = tree(name, levels);
        if (root.empty()) return false;
        s.select({sc::LocalId::parse(root)}, sc::LocalId::parse(root));
        return s.run("prefab.create", obj({{"name", j::Value(name)}})).ok;
    }
    // Every file of a prefab, one text: what undo and the switch's way back have to give.
    std::string files_of(const char* name) {
        std::string all;
        const std::string folder = p::join(dir.path(), std::string("prefabs/") + name);
        sc::Document doc;
        std::vector<sc::Issue> issues;
        if (!doc.load(folder, issues)) return "does not load";
        for (const sc::LocalId id : doc.roots()) all += j::write(doc.entity_json(id));
        return all;
    }
    [[nodiscard]] bool has_impostor(const char* name) { return files_of(name).find("\"Impostor\"") != std::string::npos; }
    std::string setting() {
        const ed::CommandResult r = s.run("asset.settings", obj({{"path", j::Value("models/scene.gltf")}}));
        const j::Value* own = r.ok ? r.value.find("settings") : nullptr;
        const j::Value* v = own != nullptr ? own->find("impostor") : nullptr;
        return v != nullptr ? v->as_string() : std::string("none");
    }
    // The impostors the scene asks for, its prefabs expanded.
    std::vector<jage::renderer::ImpostorRequest> asked() {
        sc::PrefabCache cache;
        sc::Document expanded;
        std::vector<sc::Issue> issues;
        std::vector<jage::renderer::ImpostorRequest> out;
        std::string error;
        if (sc::expand_prefabs(*s.active()->doc, s.prefab_loader(cache), expanded, issues, cache)) JAGE_CHECK(jage::renderer::impostor_requests(expanded, jage::renderer::RenderSettings{}, out, error));
        if (!error.empty()) std::printf("    %s\n", error.c_str());
        return out;
    }
    // The trees among them: two of the same parts are one request that names the second as its repeat.
    std::size_t trees_asked() {
        std::size_t n = 0;
        for (const jage::renderer::ImpostorRequest& r : asked()) n += 1 + r.repeats.size();
        return n;
    }
};
}  // namespace

// The import setting alone gives the prefabs made from the model one impostor for all their parts; one undo, and off, give their files back.
JAGE_TEST(prefabs, the_import_setting_gives_a_models_prefabs_one_impostor) {
    ModelProject t("pf-impostor-setting");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::string tree = t.files_of("Tree"), shed = t.files_of("Shed");
    JAGE_CHECK(t.asked().empty() && t.setting() == "none" && !t.has_impostor("Tree"));
    const auto set = [&](const char* value) { return t.s.run("asset.settings.set", obj({{"path", j::Value("models/scene.gltf")}, {"field", j::Value("impostor")}, {"value", j::Value(value)}})); };
    JAGE_CHECK(!set("yes").ok && t.setting() == "none");
    const ed::CommandResult on = set("whole");
    JAGE_CHECK(on.ok);
    if (!on.ok) { std::printf("    %s\n", on.error.c_str()); return; }
    std::printf("    %s\n", j::write_line(on.value).c_str());
    JAGE_CHECK(on.value.find("prefabs")->as_array().size() == 2 && on.value.find("skipped")->as_array().empty());
    JAGE_CHECK(t.setting() == "whole" && t.has_impostor("Tree") && t.has_impostor("Shed"));
    const std::vector<jage::renderer::ImpostorRequest> asked = t.asked();
    JAGE_CHECK(asked.size() == 1 && t.trees_asked() == 2);  // tree and shed stand on the same four parts
    for (const jage::renderer::ImpostorRequest& r : asked) JAGE_CHECK(r.parts.size() == 4 && r.key != 0);
    const std::string tree_on = t.files_of("Tree");
    JAGE_CHECK(t.s.run("edit.undo").ok && t.files_of("Tree") == tree && t.files_of("Shed") == shed && t.setting() == "none" && t.asked().empty());
    JAGE_CHECK(t.s.run("edit.redo").ok && t.files_of("Tree") == tree_on && t.setting() == "whole" && t.trees_asked() == 2);
    JAGE_CHECK(set("off").ok && t.files_of("Tree") == tree && t.files_of("Shed") == shed && t.setting() == "none" && t.asked().empty());
    // asked for what stands already, it changes nothing and leaves no undo step
    const ed::CommandResult same = set("off");
    JAGE_CHECK(same.ok && !same.value.find("changed")->as_bool());
    JAGE_CHECK(t.s.run("edit.undo").ok && t.setting() == "whole");
}

// One prefab, one entity and a folder of models by the command, with the height of one's choice, and by an MCP client.
JAGE_TEST(prefabs, the_impostor_switch_takes_a_prefab_an_entity_and_a_folder) {
    ModelProject t("pf-impostor-command");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::string tree = t.files_of("Tree"), shed = t.files_of("Shed");
    ed::CommandResult r = t.s.run("impostor.switch", obj({{"path", j::Value("prefabs/Tree")}, {"screen_fraction", j::Value(0.2)}}));
    JAGE_CHECK(r.ok && t.has_impostor("Tree") && t.files_of("Tree").find("\"screen_fraction\": 0.2") != std::string::npos && t.files_of("Shed") == shed && t.setting() == "none");
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(t.s.run("edit.undo").ok && t.files_of("Tree") == tree && t.s.run("edit.redo").ok && t.has_impostor("Tree"));
    JAGE_CHECK(t.s.run("impostor.switch", obj({{"path", j::Value("prefabs/Tree")}, {"on", j::Value(false)}})).ok && !t.has_impostor("Tree"));

    // an entity of the scene: its components in one undo step
    const std::string id = t.tree("Hut", false);
    const std::string before = j::write(t.s.active()->doc->entity_json(sc::LocalId::parse(id)));
    r = t.s.run("impostor.switch", obj({{"id", j::Value(id)}}));
    JAGE_CHECK(r.ok && t.asked().size() == 1);
    if (!r.ok) std::printf("    %s\n", r.error.c_str());
    JAGE_CHECK(t.s.run("edit.undo").ok && j::write(t.s.active()->doc->entity_json(sc::LocalId::parse(id))) == before);
    JAGE_CHECK(!t.s.run("impostor.switch", obj({{"id", j::Value(id)}, {"path", j::Value("prefabs/Tree")}})).ok);
    JAGE_CHECK(!t.s.run("impostor.switch", obj({{"path", j::Value("models/none.gltf")}})).ok);
    JAGE_CHECK(!t.s.run("impostor.switch", obj({{"id", j::Value(id)}, {"screen_fraction", j::Value(2)}})).ok);

    // a folder of models through the MCP server
    ed::McpServer server(t.s);
    const std::string answer = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"impostor.switch","arguments":{"path":"assets/models/"}}})");
    JAGE_CHECK(answer.find("models/scene.gltf") != std::string::npos && t.setting() == "whole" && t.has_impostor("Tree") && t.has_impostor("Shed"));
    JAGE_CHECK(t.s.run("edit.undo").ok && t.setting() == "none" && t.files_of("Tree") == tree && t.files_of("Shed") == shed);
}

// A model whose setting is whole is placed with its impostor, and a prefab made of it carries it.
JAGE_TEST(prefabs, a_model_placed_with_the_setting_has_its_impostor) {
    ModelProject t("pf-impostor-place");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const auto place = [&] { return t.s.run("model.place", obj({{"path", j::Value("models/scene.gltf")}})); };
    const auto newest = [&] { return j::write(t.s.active()->doc->entity_json(t.s.active()->doc->roots().back())); };
    JAGE_CHECK(place().ok && newest().find("\"Impostor\"") == std::string::npos);
    JAGE_CHECK(t.s.run("impostor.switch", obj({{"path", j::Value("models/scene.gltf")}})).ok);
    const ed::CommandResult placed = place();
    JAGE_CHECK(placed.ok);
    const std::string text = newest();
    JAGE_CHECK(text.find("\"Impostor\"") != std::string::npos && text.find("\"LodGroup\"") != std::string::npos && text.find("\"LodMember\"") != std::string::npos);
    const std::vector<jage::renderer::ImpostorRequest> asked = t.asked();
    JAGE_CHECK(std::ranges::any_of(asked, [](const jage::renderer::ImpostorRequest& x) { return !x.parts.empty() && x.document == "main"; }));
}

// A prefab with the tree inside sets it on its own instance alone, and takes it back there.
JAGE_TEST(prefabs, a_nested_tree_takes_its_impostor_as_overrides) {
    ModelProject t("pf-impostor-nested");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::string grove = t.create("Grove", {});
    JAGE_CHECK(t.s.run("prefab.instantiate", obj({{"name", j::Value("Tree")}, {"path", j::Value("prefabs/Tree")}, {"parent", j::Value(grove)}})).ok);
    t.s.select({sc::LocalId::parse(grove)}, sc::LocalId::parse(grove));
    JAGE_CHECK(t.s.run("prefab.create", obj({{"name", j::Value("Grove")}})).ok && t.s.run("scene.save-all").ok);
    const std::string tree = t.files_of("Tree"), before = t.files_of("Grove");
    const std::size_t asked = t.asked().size();
    const ed::CommandResult on = t.s.run("impostor.switch", obj({{"path", j::Value("prefabs/Grove")}}));
    JAGE_CHECK(on.ok && t.files_of("Tree") == tree && t.files_of("Grove") != before && t.asked().size() == asked + 1);
    if (!on.ok) std::printf("    %s\n", on.error.c_str());
    JAGE_CHECK(t.s.run("impostor.switch", obj({{"path", j::Value("prefabs/Grove")}, {"on", j::Value(false)}})).ok && t.files_of("Grove") == before);
}

// The preview of a prefab draws without touching it, and the inspector's picture source has it.
JAGE_TEST(prefabs, the_impostor_preview_draws_a_prefab_and_leaves_it_alone) {
    const std::unique_ptr<jage::rhi::Device> device = jage::test::try_create_native_device("impostor-preview-test", true);
    if (!jage::test::require_graphics_device(device, "the impostor preview")) return;
    ModelProject t("pf-impostor-preview");
    JAGE_CHECK(t.ok);
    if (!t.ok) return;
    const std::string before = t.files_of("Tree");
    const ed::CommandResult r = t.s.run("impostor.preview", obj({{"path", j::Value("prefabs/Tree")}, {"screen_fraction", j::Value(0.2)}}));
    JAGE_CHECK(r.ok);
    if (!r.ok) { std::printf("    %s\n", r.error.c_str()); return; }
    JAGE_CHECK(r.value.find("parts")->as_double() == 4 && r.value.find("distance_m")->as_double() > 1 && p::exists(r.value.find("picture")->as_string()));
    const ed::ImageSource* source = ed::image_source_registry.find("impostor");
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> pixels;
    JAGE_CHECK(source != nullptr && source->render(t.s, "impostor:prefabs/Tree", width, height, pixels) && width == 2 * height && pixels.size() == std::size_t{width} * height * 4);
    JAGE_CHECK(t.files_of("Tree") == before && t.setting() == "none");
}
