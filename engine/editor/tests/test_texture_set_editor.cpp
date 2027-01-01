// Texture sets on objects (manual 14): what the files of a painting program become when they land in a project. Every picture is made here.
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/assets/model.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/texture_sets.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/element.hpp"
#if defined(JAGE_TEST_SEND_QUIT)
#include "pasteboard_apple.hpp"
#endif

namespace {
namespace a = jage::assets;
namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;

using Texel = std::array<std::uint8_t, 4>;
constexpr std::uint32_t kSide = 16;
std::uint8_t occlusion(std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(90 + 5 * x + 3 * y); }
std::uint8_t roughness(std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(200 - 7 * x - y); }
std::uint8_t metallic(std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>((x / 4 + y / 4) % 2 == 0 ? 240 : 10); }
std::uint8_t height(std::uint32_t x, std::uint32_t y) { return static_cast<std::uint8_t>(128 + 60 * std::sin(x * 0.7) * std::cos(y * 0.5)); }
a::Image picture(const std::function<Texel(std::uint32_t, std::uint32_t)>& at) {
    a::Image img;
    img.width = img.height = kSide;
    for (std::uint32_t y = 0; y < kSide; ++y) for (std::uint32_t x = 0; x < kSide; ++x) for (const std::uint8_t c : at(x, y)) img.pixels.push_back(c);
    return img;
}
a::Image grey(std::uint8_t (*value)(std::uint32_t, std::uint32_t)) { return picture([value](std::uint32_t x, std::uint32_t y) { const std::uint8_t v = value(x, y); return Texel{v, v, v, 255}; }); }
a::Image colour() { return picture([](std::uint32_t x, std::uint32_t y) { return Texel{static_cast<std::uint8_t>(40 + 9 * x), static_cast<std::uint8_t>(60 + 8 * y), 90, 255}; }); }
a::Image normal(bool up) { return picture([up](std::uint32_t x, std::uint32_t y) { const auto g = static_cast<std::uint8_t>(100 + 6 * y); return Texel{static_cast<std::uint8_t>(150 - 4 * x), up ? g : static_cast<std::uint8_t>(255 - g), 230, 255}; }); }
j::Value list(const std::vector<std::string>& paths) { j::Array out; for (const std::string& x : paths) out.emplace_back(x); return j::Value(std::move(out)); }

// A mesh of square parts, each `width` by `height` metres with its texture coordinates in one tile.
struct Part { int material; float u; };
std::vector<std::uint8_t> model(const std::vector<std::string>& materials, const std::vector<Part>& parts, float width = 1, float tall = 1) {
    a::Model m;
    for (const std::string& name : materials) m.materials.emplace_back().name = name;
    a::MeshData mesh;
    mesh.name = "body";
    for (const Part& part : parts) {
        a::MeshPrimitive prim;
        const float z = static_cast<float>(mesh.primitives.size());
        prim.positions = {{0, 0, z}, {width, 0, z}, {width, tall, z}, {0, tall, z}};
        prim.normals.assign(4, a::Vec3{0, 0, 1});
        prim.uv0 = {{part.u, 1}, {part.u + 1, 1}, {part.u + 1, 0}, {part.u, 0}};
        prim.indices = {0, 1, 2, 0, 2, 3};
        prim.material = part.material;
        prim.bounds_min = {0, 0, z};
        prim.bounds_max = {width, tall, z};
        a::generate_tangents(prim);
        mesh.primitives.push_back(std::move(prim));
    }
    m.meshes.push_back(std::move(mesh));
    m.nodes.push_back(a::NodeData{"body", -1, {}, {}, {0, 0, 0, 1}, {1, 1, 1}, 0, -1});
    m.roots = {0};
    return a::save_glb(m);
}

struct Game {
    jage::test::TempDir dir, outside{"texture-set-outside"}, bin{"texture-set-bin"};
    ed::Session s;
    explicit Game(const char* tag) : dir(tag) {
        std::string error;
        s.autosave_enabled = false;
        p::set_trash_folder(bin.path());
        const bool made = sc::Project::create(root(), "Game", error) && s.open_project(root(), error) && s.open_scene("main", error) != nullptr;
        if (!made) std::printf("    %s\n", error.c_str());
        JAGE_CHECK(made);
    }
    ~Game() { p::set_trash_folder({}); }
    Game(const Game&) = delete;
    Game& operator=(const Game&) = delete;
    [[nodiscard]] std::string root() const { return dir.child("game"); }
    [[nodiscard]] bool has(const std::string& path) const { return p::exists(p::join(root(), "assets/" + path)); }
    std::string paint(const std::string& file, const a::Image& img) const { JAGE_CHECK(p::write_file(outside.child(file), a::encode_png(img))); return outside.child(file); }
    void put(const std::string& path, const std::vector<std::uint8_t>& bytes) const {
        const std::string full = p::join(root(), "assets/" + path);
        JAGE_CHECK(p::create_directories(p::parent_path(full)) && p::write_file(full, bytes));
    }
    ed::CommandResult run(const char* command, j::Object args) { const ed::CommandResult r = s.run(command, j::Value(std::move(args))); if (!r.ok) std::printf("    %s: %s\n", command, r.error.c_str()); return r; }
    // an object that wears the mesh of a model file
    std::string object(const std::vector<std::uint8_t>& glb, float scale = 1) {
        put("body.glb", glb);
        JAGE_CHECK(run("asset.scan", {}).ok && run("entity.create", {{"name", j::Value("Body")}}).ok);
        const sc::LocalId id = s.primary();
        const auto record = s.assets()->find_path("body.glb");
        JAGE_CHECK(id.valid() && record != nullptr && record->imported);
        if (record == nullptr) return {};
        JAGE_CHECK(s.apply(sc::cmd_set_component(id, "MeshRenderer", j::Value(j::Object{{"mesh", j::Value(a::AssetId::sub(record->id, "mesh:body").str())}}))).ok);
        if (scale != 1) JAGE_CHECK(s.apply(sc::cmd_set_component(id, "Transform", j::Value(j::Object{{"scale", j::Value(j::Array{j::Value(static_cast<double>(scale)), j::Value(static_cast<double>(scale)), j::Value(static_cast<double>(scale))})}}))).ok);
        return id.str();
    }
    // the materials the object's parts wear, by path
    std::vector<std::string> wears(const std::string& id) {
        std::vector<std::string> out;
        const j::Value& renderer = s.active()->doc->find(sc::LocalId::parse(id))->components.at("MeshRenderer");
        const auto named = [&](const j::Value& v) { const auto r = s.assets()->find(a::AssetId::parse(v.as_string())); out.push_back(r != nullptr ? r->path : std::string()); };
        if (const j::Value* all = renderer.find("materials"); all != nullptr && !all->as_array().empty()) for (const j::Value& v : all->as_array()) named(v);
        else if (const j::Value* one = renderer.find("material"); one != nullptr && !one->as_string().empty()) named(*one);
        return out;
    }
    jage::renderer::MaterialAsset material(const std::string& path) const {
        jage::renderer::MaterialAsset m;
        std::string text, error;
        j::Value v;
        j::ParseError perr;
        JAGE_CHECK(p::read_text(p::join(root(), "assets/" + path), text) && j::parse(text, v, perr) && m.from_json(v, error));
        return m;
    }
    // what the renderer reads of a material's slot
    std::vector<std::uint8_t> seen(const std::string& path, const char* slot) {
        const auto m = material(path);
        const auto at = m.textures.find(slot);
        const auto r = at != m.textures.end() ? s.assets()->find(a::AssetId::parse(at->second)) : nullptr;
        a::Image img;
        std::string error;
        JAGE_CHECK(r != nullptr && a::read_texture_pixels(*s.assets(), r->path, img, error));
        return img.pixels;
    }
    [[nodiscard]] j::Value setting(const std::string& path, const char* key) {
        const auto manifest = s.assets()->manifest_snapshot();
        const a::ManifestEntry* e = manifest->find_path(path);
        const j::Value* v = e != nullptr ? e->settings.find(key) : nullptr;
        return v != nullptr ? *v : j::Value();
    }
};
const j::Value& set_of(const ed::CommandResult& r, std::size_t i) { return r.value.find("sets")->as_array().at(i); }
bool notes(const j::Value& set, std::string_view text) { return std::ranges::any_of(set.find("notes")->as_array(), [&](const j::Value& n) { return n.as_string().find(text) != std::string::npos; }); }
}  // namespace

JAGE_TEST(texture_set_editor, six_files_and_their_packed_form_give_the_material_packed_by_hand) {
    Game g("texture-set-six");
    const std::string on = g.object(model({"crate"}, {{0, 0}}));
    const std::vector<std::uint8_t> mask = picture([](std::uint32_t x, std::uint32_t y) { return Texel{metallic(x, y), occlusion(x, y), height(x, y), static_cast<std::uint8_t>(255 - roughness(x, y))}; }).pixels;
    const std::vector<std::string> single = {g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(true)), g.paint("crate_Metallic.png", grey(&metallic)),
                                             g.paint("crate_Roughness.png", grey(&roughness)), g.paint("crate_AmbientOcclusion.png", grey(&occlusion)), g.paint("crate_Height.png", grey(&height))};
    const std::vector<std::string> packed = {g.paint("box_BaseColor.png", colour()), g.paint("box_Normal_DirectX.png", normal(false)), g.paint("box_Height.png", grey(&height)),
                                             g.paint("box_OcclusionRoughnessMetallic.png", picture([](std::uint32_t x, std::uint32_t y) { return Texel{occlusion(x, y), roughness(x, y), metallic(x, y), 255}; }))};
    for (const auto& [files, name] : {std::pair{&single, std::string("crate")}, {&packed, std::string("box")}}) {
        const ed::CommandResult r = g.run("textureset.import", {{"files", list(*files)}, {"on", j::Value(on)}});
        JAGE_CHECK(r.ok && r.value.find("sets")->as_array().size() == 1 && set_of(r, 0).find("questions")->as_array().empty());
        const std::string path = name + ".material.json";
        JAGE_CHECK(g.wears(on) == std::vector<std::string>{path});
        JAGE_CHECK(g.seen(path, "_BaseMap") == colour().pixels && g.seen(path, "_BumpMap") == normal(true).pixels);
        JAGE_CHECK(g.seen(path, "_MetallicGlossMap") == mask && g.seen(path, "_OcclusionMap") == mask);
        const auto m = g.material(path);
        JAGE_CHECK(m.surface.height_from_mask && m.surface.smoothness == 1 && !m.surface.alpha_clip && m.textures.size() == 4);
    }
}

JAGE_TEST(texture_set_editor, two_sets_and_three_tiles_make_five_materials_on_their_slots) {
    Game g("texture-set-five");
    const std::string on = g.object(model({"Wood", "Iron", "body"}, {{0, 0}, {1, 0}, {2, 0}, {2, 1}, {2, 2}}));
    std::vector<std::string> files = {g.paint("chest_Iron_BaseColor.png", colour()), g.paint("chest_Iron_Metallic.png", grey(&metallic)), g.paint("chest_Iron_AmbientOcclusion.png", grey(&occlusion)),
                                      g.paint("chest_Wood_BaseColor.png", colour()), g.paint("chest_Wood_Roughness.png", grey(&roughness)), g.paint("chest_Wood_Opacity.png", grey(&metallic)), g.paint("chest_Wood_Emissive.png", colour())};
    for (const char* tile : {"1003", "1001", "1002"}) for (const char* map : {"BaseColor", "Roughness"}) files.push_back(g.paint(std::string("body_") + map + "." + tile + ".png", colour()));
    const ed::CommandResult r = g.run("textureset.import", {{"files", list(files)}, {"on", j::Value(on)}});
    JAGE_CHECK(r.ok && r.value.find("sets")->as_array().size() == 5);
    JAGE_CHECK(g.wears(on) == (std::vector<std::string>{"chest_Wood.material.json", "chest_Iron.material.json", "body_1001.material.json", "body_1002.material.json", "body_1003.material.json"}));
    JAGE_CHECK(!notes(set_of(r, 0), "no occlusion map") && notes(set_of(r, 1), "no occlusion map: it is lit as if it were white"));
    const auto wood = g.material("chest_Wood.material.json");
    JAGE_CHECK(wood.surface.alpha_clip && wood.surface.emission_color.r == 1 && wood.textures.contains("_EmissionMap") && !wood.textures.contains("_OcclusionMap"));
    JAGE_CHECK(g.seen("chest_Wood.material.json", "_BaseMap")[3] == metallic(0, 0));
    // files, entries and slots are one step
    JAGE_CHECK(g.run("edit.undo", {}).ok && g.wears(on).empty() && !g.has("chest_Wood.material.json") && !g.has("chest_Wood_BaseColor.png") && !g.has("body_1001.textureset.json"));
}

JAGE_TEST(texture_set_editor, two_files_of_one_map_wait_for_an_answer_that_names_them) {
    Game g("texture-set-rivals");
    const std::string on = g.object(model({"crate"}, {{0, 0}}));
    const std::vector<std::string> files = {g.paint("crate_BaseColor.png", colour()), g.paint("crate_Roughness.png", grey(&roughness)), g.paint("crate_rough.png", grey(&height))};
    const ed::CommandResult r = g.run("textureset.import", {{"files", list(files)}, {"on", j::Value(on)}});
    JAGE_CHECK(r.ok && set_of(r, 0).find("material")->as_string().empty() && g.wears(on).empty() && !g.has("crate.material.json"));
    const std::string asked = set_of(r, 0).find("questions")->as_array().at(0).find("text")->as_string();
    JAGE_CHECK(asked.find("crate_Roughness.png") != std::string::npos && asked.find("crate_rough.png") != std::string::npos);
    JAGE_CHECK(g.run("textureset.import", {{"files", list({"assets/crate.textureset.json"})}, {"on", j::Value(on)}, {"take", list({"crate_rough.png"})}}).ok);
    JAGE_CHECK(g.wears(on) == std::vector<std::string>{"crate.material.json"} && g.seen("crate.material.json", "_MetallicGlossMap")[3] == 255 - height(0, 0));
    JAGE_CHECK(g.run("edit.undo", {}).ok && g.run("edit.undo", {}).ok && !g.has("crate.textureset.json"));
    // the window asks in a box, and its answer belongs to the drop's step
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::Yes});
    ed::bring_in_on(g.s, files, sc::LocalId::parse(on), 0);
    JAGE_CHECK(p::dialog_answers_pending() == 0 && g.wears(on) == std::vector<std::string>{"crate.material.json"});
    JAGE_CHECK(g.run("edit.undo", {}).ok && g.wears(on).empty() && !g.has("crate.textureset.json") && !g.has("crate_BaseColor.png"));
}

JAGE_TEST(texture_set_editor, the_direction_of_green_is_asked_once_for_a_program) {
    Game g("texture-set-green");
    for (const char* name : {"crate", "lid"}) { (void)g.paint(std::string(name) + "_BaseColor.png", colour()); (void)g.paint(std::string(name) + "_Normal.png", normal(false)); }
    p::queue_dialog_answer(p::DialogAnswer{true, {}, p::MessageResult::No});
    ed::bring_in_on(g.s, {g.outside.child("crate_BaseColor.png"), g.outside.child("crate_Normal.png")}, {}, 0);
    JAGE_CHECK(p::dialog_answers_pending() == 0 && g.seen("crate.material.json", "_BumpMap") == normal(true).pixels);
    const ed::CommandResult r = g.run("asset.import", {{"files", list({g.outside.child("lid_BaseColor.png"), g.outside.child("lid_Normal.png")})}});
    JAGE_CHECK(r.ok && set_of(r, 0).find("questions")->as_array().empty() && g.seen("lid.material.json", "_BumpMap") == normal(true).pixels);
}

JAGE_TEST(texture_set_editor, a_set_file_in_the_project_repeats_by_its_tile_in_metres) {
    Game g("texture-set-tile");
    const std::string on = g.object(model({"Trunk"}, {{0, 0}}, 2, 1), 2);  // 4 x 2 metres in the scene for one unit of u and v
    for (const char* name : {"bark", "label"}) {
        g.put(std::string("maps/") + name + "_color.png", a::encode_png(colour()));
        g.put(std::string("maps/") + name + "_mask.png", a::encode_png(grey(&height)));
    }
    const auto write = [&](const std::string& name, const std::string& more) {
        const std::string text = R"({"format": "jage-textureset", "version": 1, "name": ")" + name + R"(", "tool": "jage-texturegraph", "maps": [{"file": ")" + name + R"(_color.png", "map": "color"},
            {"file": ")" + name + R"(_mask.png", "map": "packed", "channels": ["metallic", "occlusion", "height", "smoothness"]}])" + more + "}";
        g.put("maps/" + name + ".textureset.json", std::vector<std::uint8_t>(text.begin(), text.end()));
    };
    write("bark", R"(, "tile": {"width": 0.5, "height": 1.0}, "depth": {"range": 0.01, "surface": 0.75})");
    write("label", "");
    JAGE_CHECK(g.run("asset.scan", {}).ok);
    JAGE_CHECK(g.run("textureset.import", {{"files", list({"assets/maps/bark.textureset.json"})}, {"on", j::Value(on)}}).ok && g.wears(on) == std::vector<std::string>{"maps/bark.material.json"});
    const auto bark = g.material("maps/bark.material.json");
    JAGE_CHECK(bark.surface.base_map_st.x == 8 && bark.surface.base_map_st.y == 2 && std::fabs(bark.surface.parallax - 0.02f) < 1e-6f);
    JAGE_CHECK(bark.surface.parallax_surface == 0.75f && bark.surface.parallax_ratio == 0.5f);
    JAGE_CHECK(g.seen("maps/bark.material.json", "_MetallicGlossMap") == grey(&height).pixels);  // the file in JAGE's order itself
    // the depth of the set reaches its material, but not a value somebody changed there
    auto own = bark;
    own.surface.parallax_surface = 0.25f;
    JAGE_CHECK(p::write_text(p::join(g.root(), "assets/maps/bark.material.json"), j::write(own.to_json()) + "\n"));
    JAGE_CHECK(g.run("textureset.set", {{"path", j::Value("maps/bark.textureset.json")}, {"field", j::Value("depth")}, {"value", j::Value(j::Array{j::Value(0.02), j::Value(0.5)})}}).ok);
    JAGE_CHECK(g.material("maps/bark.material.json").surface.parallax_surface == 0.25f && std::fabs(g.material("maps/bark.material.json").surface.parallax - 0.04f) < 1e-6f);
    // the same set on a surface of another size leaves the first object's material as it is
    JAGE_CHECK(g.s.apply(sc::cmd_set_component(sc::LocalId::parse(on), "Transform", j::Value(j::Object{{"scale", j::Value(j::Array{j::Value(1.0), j::Value(1.0), j::Value(1.0)})}}))).ok);
    JAGE_CHECK(g.s.apply(sc::cmd_set_property(sc::LocalId::parse(on), "MeshRenderer", "material", j::Value(""))).ok);
    JAGE_CHECK(g.run("textureset.import", {{"files", list({"assets/maps/bark.textureset.json"})}, {"on", j::Value(on)}}).ok && g.wears(on) == std::vector<std::string>{"maps/bark 2.material.json"});
    JAGE_CHECK(g.material("maps/bark 2.material.json").surface.base_map_st.x == 4 && g.material("maps/bark.material.json").surface.base_map_st.x == 8);
    JAGE_CHECK(g.run("textureset.import", {{"files", list({"assets/maps/label.textureset.json"})}, {"on", j::Value(on)}}).ok);
    JAGE_CHECK(g.material("maps/label.material.json").surface.base_map_st.x == 1 && g.material("maps/label.material.json").surface.base_map_st.y == 1);
}

JAGE_TEST(texture_set_editor, a_changed_field_reaches_the_pictures_and_the_material) {
    Game g("texture-set-field");
    JAGE_CHECK(g.run("asset.import", {{"files", list({g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(false)), g.paint("crate_AmbientOcclusion.png", grey(&occlusion))})}}).ok);
    const auto set = [&](const char* file, const char* field, j::Value value) { return g.run("textureset.set", {{"path", j::Value("crate.textureset.json")}, {"file", j::Value(file)}, {"field", j::Value(field)}, {"value", std::move(value)}}); };
    JAGE_CHECK(set("crate_Normal_OpenGL.png", "green", j::Value("down")).ok && g.seen("crate.material.json", "_BumpMap") == normal(true).pixels);
    JAGE_CHECK(set("", "filter", j::Value("point")).ok && g.setting("crate_BaseColor.png", "filter_mode").as_string() == "point" && g.setting("crate.textureset.json", "filter_mode").as_string() == "point");
    JAGE_CHECK(set("crate_AmbientOcclusion.png", "map", j::Value("none")).ok && !g.material("crate.material.json").textures.contains("_OcclusionMap"));
    JAGE_CHECK(g.run("edit.undo", {}).ok && g.material("crate.material.json").textures.contains("_OcclusionMap"));
    JAGE_CHECK(!set("", "gloss", j::Value(1)).ok);
    const ed::CommandResult shown = g.run("textureset.show", {{"path", j::Value("crate.textureset.json")}});
    JAGE_CHECK(shown.ok && shown.value.find("mask")->as_array().at(1).find("file")->as_string() == "crate_AmbientOcclusion.png" && shown.value.find("materials")->as_array().size() == 1);
}

// Bug: maps that came again took back what somebody had changed in the material.
JAGE_TEST(texture_set_editor, maps_that_come_again_leave_what_was_changed_by_hand_in_the_material) {
    Game g("texture-set-hand");
    const auto files = [&](bool up) { return list({g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(up)), g.paint("crate_Height.png", grey(&height)), g.paint("crate_Opacity.png", grey(&metallic))}); };
    const auto set = [&](const char* field, double a, double b) { return g.run("textureset.set", {{"path", j::Value("crate.textureset.json")}, {"field", j::Value(field)}, {"value", j::Value(j::Array{j::Value(a), j::Value(b)})}}).ok; };
    JAGE_CHECK(g.run("textureset.import", {{"files", files(true)}}).ok && g.run("asset.import", {{"files", list({g.paint("other.png", grey(&occlusion))})}}).ok);
    JAGE_CHECK(set("tile", 0.5, 0.5) && set("depth", 0.01, 0.5));
    auto m = g.material("crate.material.json");
    JAGE_CHECK(m.surface.alpha_clip && m.surface.height_from_mask && std::fabs(m.surface.parallax - 0.02f) < 1e-6f);
    const std::string other = g.s.assets()->find_path("other.png")->id.str();
    m.textures["_BaseMap"] = other;
    m.surface.alpha_clip = m.surface.height_from_mask = false;
    m.surface.parallax = 0.03f;
    JAGE_CHECK(p::write_text(p::join(g.root(), "assets/crate.material.json"), j::write(m.to_json()) + "\n") && g.run("asset.scan", {}).ok);
    const auto kept = [&] {
        const auto now = g.material("crate.material.json");
        return now.textures.at("_BaseMap") == other && !now.surface.alpha_clip && !now.surface.height_from_mask && std::fabs(now.surface.parallax - 0.03f) < 1e-6f;
    };
    JAGE_CHECK(g.run("textureset.import", {{"files", files(false)}, {"overwrite", j::Value(true)}}).ok && kept() && g.seen("crate.material.json", "_BumpMap") == normal(false).pixels);
    JAGE_CHECK(set("depth", 0.02, 0.5) && kept());
    // a map that is new brings its value along
    JAGE_CHECK(m.surface.smoothness != 1 && g.run("textureset.import", {{"files", list({g.paint("crate_Roughness.png", grey(&roughness))})}}).ok && kept() && g.material("crate.material.json").surface.smoothness == 1);
}

// Bug: of several meshes with a part of the set's name only the first got the material.
JAGE_TEST(texture_set_editor, every_mesh_of_a_placed_model_takes_the_set_with_the_repeats_it_needs) {
    Game g("texture-set-meshes");
    const std::string first = g.object(model({"Wood"}, {{0, 0}}));
    const j::Value mesh = *g.s.active()->doc->find(sc::LocalId::parse(first))->components.at("MeshRenderer").find("mesh");
    JAGE_CHECK(g.run("entity.create", {{"name", j::Value("Placed")}}).ok);
    const std::string root = g.s.primary().str();
    std::vector<std::string> meshes;
    for (const double scale : {1.0, 1.0, 2.0}) {
        JAGE_CHECK(g.run("entity.create", {{"name", j::Value("Part")}, {"parent", j::Value(root)}}).ok);
        const sc::LocalId id = g.s.primary();
        JAGE_CHECK(g.s.apply(sc::cmd_set_component(id, "MeshRenderer", j::Value(j::Object{{"mesh", mesh}}))).ok);
        JAGE_CHECK(g.s.apply(sc::cmd_set_component(id, "Transform", j::Value(j::Object{{"scale", j::Value(j::Array{j::Value(scale), j::Value(scale), j::Value(scale)})}}))).ok);
        meshes.push_back(id.str());
    }
    g.put("Wood_BaseColor.png", a::encode_png(colour()));
    const std::string text = R"({"format": "jage-textureset", "version": 1, "name": "Wood", "maps": [{"file": "Wood_BaseColor.png", "map": "color"}], "tile": {"width": 0.5, "height": 0.5}})";
    g.put("Wood.textureset.json", std::vector<std::uint8_t>(text.begin(), text.end()));
    const ed::CommandResult r = g.run("textureset.import", {{"files", list({"assets/Wood.textureset.json"})}, {"on", j::Value(root)}});
    JAGE_CHECK(r.ok && set_of(r, 0).find("others") != nullptr && set_of(r, 0).find("others")->as_array().size() == 2);
    const std::vector<std::string> small = g.wears(meshes[0]), large = g.wears(meshes[2]);
    JAGE_CHECK(small.size() == 1 && large.size() == 1 && g.wears(meshes[1]) == small && g.has("Wood.material.json") && g.has("Wood 2.material.json"));
    if (small.size() == 1 && large.size() == 1) JAGE_CHECK(g.material(small[0]).surface.base_map_st.x == 2 && g.material(large[0]).surface.base_map_st.x == 4);
}

// Bug: "crate_Normal 2.png" says to nobody what it holds.
JAGE_TEST(texture_set_editor, a_set_that_is_kept_beside_another_one_gets_one_number_for_all_its_files) {
    Game g("texture-set-both");
    const std::string on = g.object(model({"crate"}, {{0, 0}}));
    JAGE_CHECK(g.run("textureset.import", {{"files", list({g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(true))})}, {"on", j::Value(on)}}).ok);
    const ed::CommandResult r = g.run("textureset.import", {{"files", list({g.paint("crate_BaseColor.png", grey(&height)), g.paint("crate_Normal_OpenGL.png", normal(false)), g.paint("crate_Roughness.png", grey(&roughness))})},
                                                            {"on", j::Value(on)}, {"rename", j::Value(true)}});
    JAGE_CHECK(r.ok && r.value.find("sets")->as_array().size() == 1 && set_of(r, 0).find("name")->as_string() == "crate" && g.has("crate 2_BaseColor.png") && g.has("crate 2_Roughness.png"));
    JAGE_CHECK(g.wears(on) == std::vector<std::string>{"crate 2.material.json"} && g.seen("crate 2.material.json", "_BumpMap") == normal(false).pixels && g.seen("crate.material.json", "_BumpMap") == normal(true).pixels);
    // a set file goes along, and names the files as they are called now
    const std::string text = R"({"format": "jage-textureset", "version": 1, "name": "crate", "maps": [{"file": "crate_BaseColor.png", "map": "color"}]})";
    JAGE_CHECK(p::write_text(g.outside.child("crate.textureset.json"), text));
    JAGE_CHECK(g.run("textureset.import", {{"files", list({g.outside.child("crate.textureset.json"), g.paint("crate_BaseColor.png", grey(&metallic))})}, {"rename", j::Value(true)}}).ok);
    JAGE_CHECK(g.seen("crate 3.material.json", "_BaseMap") == grey(&metallic).pixels);
}

// Bug: the mask of a set file that came with the point filter stayed smooth beside its sharp maps.
JAGE_TEST(texture_set_editor, a_set_file_that_comes_with_the_point_filter_gives_it_to_its_mask) {
    Game g("texture-set-point");
    const std::string text = R"({"format": "jage-textureset", "version": 1, "name": "crate", "maps": [{"file": "crate_BaseColor.png", "map": "color"}, {"file": "crate_Roughness.png", "map": "roughness"}], "sampler": {"filter": "point"}})";
    JAGE_CHECK(p::write_text(g.outside.child("crate.textureset.json"), text));
    JAGE_CHECK(g.run("textureset.import", {{"files", list({g.outside.child("crate.textureset.json"), g.paint("crate_BaseColor.png", colour()), g.paint("crate_Roughness.png", grey(&roughness))})}}).ok);
    for (const char* path : {"crate.textureset.json", "crate_BaseColor.png", "crate_Roughness.png"}) JAGE_CHECK(g.setting(path, "filter_mode").type() == j::Type::String && g.setting(path, "filter_mode").as_string() == "point");
}

// Bug: one set file nobody can read kept every other file out.
JAGE_TEST(texture_set_editor, a_set_file_of_a_newer_version_is_left_out_and_the_others_come) {
    Game g("texture-set-newer");
    JAGE_CHECK(p::write_text(g.outside.child("lid.textureset.json"), R"({"format": "jage-textureset", "version": 99, "maps": []})"));
    const ed::CommandResult r = g.run("asset.import", {{"files", list({g.outside.child("lid.textureset.json"), g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(true)), g.paint("note.png", colour())})}});
    JAGE_CHECK(r.ok && g.has("lid.textureset.json") && g.has("note.png") && g.has("crate.material.json") && !g.has("lid.material.json"));
    JAGE_CHECK(r.ok && std::ranges::any_of(r.value.find("sets")->as_array(), [](const j::Value& s) { return s.find("path")->as_string() == "lid.textureset.json" && notes(s, "99"); }));
    JAGE_CHECK(!g.s.run("textureset.import", j::Value(j::Object{{"files", list({"assets/lid.textureset.json"})}})).ok);
}

// Bug: the arrows of a menu became a material, with a question about the green of "arrow_n".
JAGE_TEST(texture_set_editor, pictures_that_only_look_like_maps_make_no_set) {
    Game g("texture-set-arrows");
    std::vector<std::string> files{g.paint("arrow.png", colour())};
    for (const char* name : {"arrow_n.png", "arrow_e.png", "arrow_s.png", "arrow_w.png", "door_n.png", "door_e.png"}) files.push_back(g.paint(name, colour()));
    const ed::CommandResult r = g.run("asset.import", {{"files", list(files)}});
    JAGE_CHECK(r.ok && r.value.find("sets") == nullptr && g.has("arrow_n.png") && !g.has("arrow.textureset.json") && !g.has("door.textureset.json"));
}

// Bug: with another scene shown when the files were read, its object of the same id was dressed, or none.
JAGE_TEST(texture_set_editor, a_standing_material_goes_on_the_object_of_the_scene_it_was_meant_for) {
    Game g("texture-set-scene");
    const std::string on = g.object(model({"crate"}, {{0, 0}}));
    std::string error;
    JAGE_CHECK(g.run("textureset.import", {{"files", list({g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(true))})}}).ok);
    JAGE_CHECK(g.run("scene.new", {{"name", j::Value("other")}}).ok && g.s.open_scene("main", error) != nullptr);
    g.s.frame_loop = g.s.watch_in_background = true;
    const ed::CommandResult r = g.run("textureset.import", {{"files", list({"assets/crate.textureset.json"})}, {"on", j::Value(on)}});
    JAGE_CHECK(r.ok && r.value.find("running") != nullptr && g.s.open_scene("other", error) != nullptr);
    const auto dressed = [&] {
        const sc::Entity* e = g.s.document("main") != nullptr ? g.s.document("main")->doc->find(sc::LocalId::parse(on)) : nullptr;
        const j::Value* worn = e != nullptr ? e->components.at("MeshRenderer").find("material") : nullptr;
        return worn != nullptr && worn->type() == j::Type::String && worn->as_string() == g.s.assets()->find_path("crate.material.json")->id.str();
    };
    for (const jage::test::HangDeadline wait(60); !dressed() && wait.open(); p::sleep_ns(2'000'000)) g.s.tick(0.016f);
    g.s.frame_loop = g.s.watch_in_background = false;
    JAGE_CHECK(dressed() && g.s.active()->name == "other");
}

JAGE_TEST(texture_set_editor, the_inspector_of_a_set_gives_the_export_script_of_its_program) {
    Game g("texture-set-script");
    JAGE_CHECK(p::create_directories(p::join(g.root(), "assets/maps")) && g.run("asset.scan", {}).ok);
    JAGE_CHECK(g.run("textureset.import", {{"files", list({g.paint("crate_BaseColor.png", colour()), g.paint("crate_Normal_OpenGL.png", normal(true))})}, {"folder", j::Value("maps")}, {"tool", j::Value("Substance 3D Painter")}}).ok);
    jage::ui::Element root("VisualElement");
    ed::build_texture_set_fields(g.s, root, "maps/crate.textureset.json", [] {});
    jage::ui::Element *copy = root.find("texture-set-script"), *show = root.find("texture-set-folder"), *program = root.find("texture-set-script-tool");
    JAGE_CHECK(copy != nullptr && copy->on_click && show != nullptr && show->on_click && program != nullptr && ed::texture_tools()[program->selected_index()].title == "Substance 3D Painter");
    const ed::CommandResult r = g.run("textureset.script", {{"tool", j::Value("substance-painter")}, {"folder", j::Value("maps")}});
    JAGE_CHECK(r.ok && r.value.find("script")->as_string().find("FOLDER = " + j::write(j::Value(r.value.find("folder")->as_string()))) != std::string::npos && p::is_directory(r.value.find("folder")->as_string()));
#if defined(JAGE_TEST_SEND_QUIT)
    if (copy != nullptr && copy->on_click) {
        const ed::tests::KeptPasteboard kept;
        std::string copied;
        copy->on_click(*copy);
        JAGE_CHECK(p::clipboard_text(copied) && copied == r.value.find("script")->as_string());
    }
#endif
    JAGE_CHECK(!g.s.run("textureset.script", j::Value(j::Object{{"tool", j::Value("substance-painter")}, {"folder", j::Value("nowhere")}})).ok);
}
