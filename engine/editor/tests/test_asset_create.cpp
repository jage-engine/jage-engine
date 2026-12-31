#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "asset_text.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/sha256.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/asset_create.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "jage/ui/document.hpp"

namespace {
namespace ed = jage::editor;
namespace sc = jage::scene;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace ui = jage::ui;

j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) {
    j::Object o;
    for (const auto& [k, v] : fields) o.emplace_back(k, v);
    return j::Value(std::move(o));
}

j::Value vec3(double x, double y, double z) {
    return j::Value(j::Array{j::Value(x), j::Value(y), j::Value(z)});
}

std::string sha256_hex(std::string_view data) {
    return jage::core::sha256(data).hex();
}

const j::Value* find_comp(const sc::Entity& e, std::string_view name) {
    const auto it = e.components.find(std::string(name));
    return it == e.components.end() ? nullptr : &it->second;
}

// Computes a deterministic SHA-256 hash over every file and directory below root (ignoring transient cache/).
std::string project_hash(const std::string& root) {
    std::vector<std::string> entries;
    const std::function<void(const std::string&, const std::string&)> walk = [&](const std::string& abs, const std::string& rel) {
        std::vector<p::FileInfo> list;
        if (!p::list_directory(abs, list)) return;
        std::sort(list.begin(), list.end(), [](const p::FileInfo& a, const p::FileInfo& b) { return a.name < b.name; });
        for (const p::FileInfo& fi : list) {
            const std::string r = rel.empty() ? fi.name : rel + "/" + fi.name;
            if (r == "cache" || r.starts_with("cache/")) continue;
            const std::string full = p::join(abs, fi.name);
            if (fi.directory) {
                entries.push_back("D:" + r);
                walk(full, r);
            } else {
                std::string bytes;
                (void)p::read_text(full, bytes);
                entries.push_back("F:" + r + ":" + sha256_hex(bytes));
            }
        }
    };
    walk(root, "");
    std::sort(entries.begin(), entries.end());
    std::string combined;
    for (const std::string& e : entries) { combined += e; combined.push_back('\n'); }
    return sha256_hex(combined);
}

struct CreateFixture {
    jage::test::TempDir dir;
    ed::Session s;

    explicit CreateFixture(std::string_view tag) : dir(tag) {
        std::string err;
        JAGE_CHECK(sc::Project::create(dir.path(), "create-test", err));
        JAGE_CHECK(s.open_project(dir.path(), err));
        if (s.active() == nullptr) JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        if (s.assets() != nullptr) {
            const auto hold = s.asset_lock();
            s.assets()->scan();
            (void)s.assets()->save();
        }
        JAGE_CHECK(s.active() != nullptr);
    }
};

struct RenameFixture : CreateFixture {
    explicit RenameFixture(std::string_view tag) : CreateFixture(tag) {}
    ~RenameFixture() { s.frame_loop = s.watch_in_background = false; }
    [[nodiscard]] std::string at(std::string_view path) const { return p::join(dir.path(), path); }
    void write(std::string_view path, std::string_view text) const { JAGE_CHECK(p::create_directories(p::parent_path(at(path))) && p::write_text(at(path), text)); }
    // JSON as the engine writes it, so an undo gives the same bytes
    void write_json(std::string_view path, std::string_view text) const {
        j::Value v;
        j::ParseError e;
        JAGE_CHECK(j::parse(text, v, e));
        write(path, j::write(v) + "\n");
    }
    [[nodiscard]] std::string text(std::string_view path) const { std::string t; return p::read_text(at(path), t) ? t : std::string("(none)"); }
    ed::CommandResult rename(const char* path, const char* name, bool force = false) {
        ed::CommandResult r = s.run("asset.document.rename", obj({{"path", j::Value(path)}, {"name", j::Value(name)}, {"force", j::Value(force)}}));
        if (!r.ok) std::printf("    %s\n", r.error.substr(0, 300).c_str());
        return r;
    }
    // the frames of a window while a step runs beside them
    bool pump(const std::function<bool()>& over) {
        for (const jage::test::HangDeadline wait(60); !over() && wait.open();) { s.tick(0.016f); p::sleep_ns(1'000'000); }
        return over();
    }
    bool settled() { return pump([&] { return s.files_running().empty(); }); }
};
// Holds a file step at one of its stages, on the thread of the files, until the test lets it go.
struct HoldAt {
    std::atomic<bool> held{false}, go{false};
    explicit HoldAt(const char* stage) {
        ed::set_file_fault([this, stage = std::string(stage)](std::string_view at) {
            if (at != stage) return ed::FileFault::None;
            held = true;
            for (const jage::test::HangDeadline wait(60); !go && wait.open();) p::sleep_ns(1'000'000);
            return ed::FileFault::None;
        });
    }
    ~HoldAt() { ed::set_file_fault({}); }
    HoldAt(const HoldAt&) = delete;
    HoldAt& operator=(const HoldAt&) = delete;
};

struct UiHarness {
    jage::test::TempDir dir;
    ed::Session s;
    ed::EditorApp app;

    explicit UiHarness(std::string_view tag) : dir(tag), app(s, true) {
        std::string err;
        JAGE_CHECK(sc::Project::create(dir.path(), "create-ui", err));
        JAGE_CHECK(app.init(err));
        app.set_dpi(2.0f);
        app.set_size(1440, 900);
        JAGE_CHECK(app.open_project(dir.path(), err));
        if (s.active() == nullptr) JAGE_CHECK(s.run("scene.open", obj({{"name", j::Value("main")}})).ok);
        if (s.assets() != nullptr) {
            const auto hold = s.asset_lock();
            s.assets()->scan();
            (void)s.assets()->save();
        }
        frames(3);
    }

    ui::Document& doc() { return *app.main_window().doc; }
    void frames(int n) { for (int i = 0; i < n; ++i) JAGE_CHECK(app.frame(0.016f)); }
    // The frames until a step's files, which a window changes beside them, are in place.
    void settle() { for (const jage::test::HangDeadline wait(60); !s.files_running().empty() && wait.open();) { frames(1); p::sleep_ns(1'000'000); } }
    bool undo() { const bool ok = s.undo().ok; settle(); return ok; }
    ui::Element* find(std::string_view name) { return doc().root().find(name); }
    ui::Element* by_attr(std::string_view attr, std::string_view val) {
        ui::Element* out = nullptr;
        doc().root().visit([&](ui::Element& e) {
            if (e.attributes().contains(attr) && e.attribute(attr) == val && e.box().world.width > 0) out = &e;
        });
        return out;
    }
    ui::Element* entity_row(std::string_view name) {
        const sc::Entity* e = s.active() != nullptr ? s.active()->doc->find_name(std::string(name)) : nullptr;
        return e != nullptr ? find("row-" + e->id.str()) : nullptr;
    }
    static ui::PointerEvent center(const ui::Element& e, ui::PointerButton btn = ui::PointerButton::Left) {
        ui::PointerEvent ev;
        ev.x = e.box().world.x + std::min(e.box().world.width * 0.5f, 60.0f);
        ev.y = e.box().world.y + e.box().world.height * 0.5f;
        ev.button = btn;
        return ev;
    }
    void click_el(ui::Element* e) {
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const ui::PointerEvent ev = center(*e, ui::PointerButton::Left);
        doc().pointer_move(ev);
        doc().pointer_down(ev);
        doc().pointer_up(ev);
        frames(2);
    }
    void click_id(std::string_view id) { click_el(find(id)); }
    void right_click(ui::Element* e) {
        JAGE_CHECK(e != nullptr);
        if (e == nullptr) return;
        const ui::PointerEvent ev = center(*e, ui::PointerButton::Right);
        doc().pointer_move(ev);
        doc().pointer_down(ev);
        doc().pointer_up(ev);
        frames(2);
    }
    void open_submenu(std::string_view name) {
        JAGE_CHECK(doc().menu().open_item(name));
        frames(2);
    }
    void confirm_rename(const std::string& next) {
        ui::Element* ren = find("assets-rename");
        JAGE_CHECK(ren != nullptr);
        if (ren == nullptr) return;
        ren->set_text(next);
        if (ren->on_text_changed) ren->on_text_changed(*ren);
        if (ren->on_confirm) ren->on_confirm(*ren);
        frames(3);
    }
    void setup_lit_scene() {
        (void)s.run("csg.combine.create", obj({{"name", j::Value("Ground")}}));
        const sc::LocalId gnd = s.primary();
        (void)s.run("csg.brush.create", obj({{"parent", j::Value(gnd.str())}, {"shape", j::Value("Box")}, {"size", vec3(10.0, 0.2, 10.0)}}));
        (void)s.run("csg.combine.create", obj({{"name", j::Value("Pedestal")}}));
        const sc::LocalId ped = s.primary();
        (void)s.run("property.set", obj({{"id", j::Value(ped.str())}, {"type", j::Value("Transform")}, {"field", j::Value("position")}, {"value", vec3(0.0, 0.8, 0.0)}}));
        (void)s.run("csg.brush.create", obj({{"parent", j::Value(ped.str())}, {"shape", j::Value("Cylinder")}, {"size", vec3(1.2, 1.6, 1.2)}}));
        (void)s.run("entity.create", obj({{"name", j::Value("Sun")}}));
        const sc::LocalId sun = s.primary();
        (void)s.run("component.add", obj({{"id", j::Value(sun.str())}, {"type", j::Value("Transform")},
            {"value", obj({{"position", vec3(0.0, 8.0, 0.0)}, {"rotation", j::Value(j::Array{j::Value(-0.35), j::Value(0.35), j::Value(0.15), j::Value(0.85)})}, {"scale", vec3(1.0, 1.0, 1.0)}})}}));
        (void)s.run("component.add", obj({{"id", j::Value(sun.str())}, {"type", j::Value("Light")},
            {"value", obj({{"$v", j::Value(static_cast<std::int64_t>(2))}, {"kind", j::Value("Directional")}, {"intensity", j::Value(100000.0)}, {"shadows", j::Value(true)}, {"color", j::Value(j::Array{j::Value(1.0), j::Value(0.95), j::Value(0.88), j::Value(1.0)})}})}}));
        s.camera.x = 0.0f; s.camera.y = 2.6f; s.camera.z = 5.0f; s.camera.yaw = 0.0f; s.camera.pitch = -0.35f;
        frames(3);
    }
};

}  // namespace

JAGE_TEST(asset_create, folder_material_scene_prefab_variant_script_undo_restores_exact_project_hash) {
    CreateFixture f("jage-asset-create-undo");

    // 1. Folder creation, free numbering, and exact-hash undo.
    const std::string h0 = project_hash(f.dir.path());
    const ed::CommandResult f1 = f.s.run("asset.folder.new", obj({}));
    JAGE_CHECK(f1.ok && f1.value.find("folder")->as_string() == "New Folder");
    JAGE_CHECK(p::is_directory(p::join(f.dir.path(), "assets/New Folder")));
    const ed::CommandResult f2 = f.s.run("asset.folder.new", obj({}));
    JAGE_CHECK(f2.ok && f2.value.find("folder")->as_string() == "New Folder 2");
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "assets/New Folder")));
    JAGE_CHECK(project_hash(f.dir.path()) == h0);

    // A material keeps its id across undo and redo.
    const std::string hm = project_hash(f.dir.path());
    const ed::CommandResult m1 = f.s.run("material.new", obj({}));
    JAGE_CHECK(m1.ok && m1.value.find("path")->as_string() == "materials/Material.material.json");
    const std::string mat_id = m1.value.find("id")->as_string();
    JAGE_CHECK(!mat_id.empty());
    const ed::CommandResult m2 = f.s.run("material.new", obj({}));
    JAGE_CHECK(m2.ok && m2.value.find("path")->as_string() == "materials/Material2.material.json");
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "assets/materials/Material.material.json")));
    JAGE_CHECK(project_hash(f.dir.path()) == hm);
    JAGE_CHECK(f.s.redo().ok);
    const auto rec = f.s.assets()->find_path("materials/Material.material.json");
    JAGE_CHECK(rec != nullptr && rec->id.str() == mat_id);
    JAGE_CHECK(f.s.undo().ok);
    JAGE_CHECK(project_hash(f.dir.path()) == hm);

    // 3. Scene creation without switching the active scene, free numbering, exact-hash undo.
    const std::string active_before = f.s.active()->name;
    const std::string hs = project_hash(f.dir.path());
    const ed::CommandResult sc1 = f.s.run("asset.scene.new", obj({}));
    JAGE_CHECK(sc1.ok && sc1.value.find("name")->as_string() == "New Scene");
    JAGE_CHECK(f.s.active()->name == active_before);
    JAGE_CHECK(f.s.project()->document("New Scene") != nullptr);
    JAGE_CHECK(p::exists(p::join(f.dir.path(), "scenes/New Scene/scene.json")));
    const ed::CommandResult sc2 = f.s.run("asset.scene.new", obj({}));
    JAGE_CHECK(sc2.ok && sc2.value.find("name")->as_string() == "New Scene 2");
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(f.s.project()->document("New Scene") == nullptr);
    JAGE_CHECK(project_hash(f.dir.path()) == hs);

    // 4. Prefab and Prefab Variant creation, exact-hash undo.
    const std::string hp = project_hash(f.dir.path());
    const ed::CommandResult pf1 = f.s.run("prefab.new", obj({{"name", j::Value("PropBase")}}));
    JAGE_CHECK(pf1.ok && pf1.value.find("path")->as_string() == "prefabs/PropBase");
    JAGE_CHECK(f.s.project()->document_by_path("prefabs/PropBase") != nullptr);
    const ed::CommandResult pv1 = f.s.run("prefab.variant.new", obj({{"variant_of", j::Value("prefabs/PropBase")}}));
    JAGE_CHECK(pv1.ok && pv1.value.find("path")->as_string() == "prefabs/PropBase Variant");
    JAGE_CHECK(pv1.value.find("variant_of")->as_string() == "prefabs/PropBase");
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(f.s.project()->document_by_path("prefabs/PropBase") == nullptr);
    JAGE_CHECK(project_hash(f.dir.path()) == hp);

    // 5. C# Script creation as one undo step each, free numbering, a folder below source/, exact-hash undo.
    const std::string hc = project_hash(f.dir.path());
    const ed::CommandResult cs1 = f.s.run("script.new", obj({{"kind", j::Value("cs")}}));
    JAGE_CHECK(cs1.ok && p::exists(p::join(f.dir.path(), "source/NewScript.cs")));
    std::string source;
    JAGE_CHECK(p::read_text(p::join(f.dir.path(), "source/NewScript.cs"), source));
    JAGE_CHECK(source.find("using Jage;") != std::string::npos && source.find("global::Jage.GameSystem") != std::string::npos);
    const ed::CommandResult cs2 = f.s.run("script.new", obj({{"kind", j::Value("cs")}}));
    JAGE_CHECK(cs2.ok && p::exists(p::join(f.dir.path(), "source/NewScript2.cs")));
    JAGE_CHECK(!f.s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Guard")}, {"folder", j::Value("source/../assets")}})).ok);
    JAGE_CHECK(f.s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Guard")}, {"folder", j::Value("source/ai")}})).ok && p::exists(p::join(f.dir.path(), "source/ai/Guard.cs")));
    const std::string ai = p::join(f.dir.path(), "source/ai");
    JAGE_CHECK(f.s.undo().ok && !p::exists(ai));
    // an empty folder that stood there before the step stays
    JAGE_CHECK(p::create_directories(ai) && f.s.run("script.new", obj({{"kind", j::Value("cs")}, {"name", j::Value("Guard")}, {"folder", j::Value("source/ai")}})).ok && p::exists(p::join(ai, "Guard.cs")));
    JAGE_CHECK(f.s.undo().ok && p::is_directory(ai) && p::remove_empty_directory(ai));
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "source/NewScript.cs")));
    JAGE_CHECK(project_hash(f.dir.path()) == hc);
}

JAGE_TEST(asset_create, umlauts_spaces_folders_and_entity_prefab_create_into_custom_folder_with_children) {
    CreateFixture f("jage-asset-create-umlauts");

    const ed::CommandResult dir_r = f.s.run("asset.folder.new", obj({{"name", j::Value("Übung Ordner")}}));
    JAGE_CHECK(dir_r.ok && p::is_directory(p::join(f.dir.path(), "assets/Übung Ordner")));

    const std::string h_sub = project_hash(f.dir.path());
    const ed::CommandResult mat_r = f.s.run("material.new", obj({{"folder", j::Value("Übung Ordner")}}));
    JAGE_CHECK(mat_r.ok && p::exists(p::join(f.dir.path(), "assets/Übung Ordner/Material.material.json")));
    const ed::CommandResult scn_r = f.s.run("asset.scene.new", obj({{"folder", j::Value("assets/Übung Ordner")}, {"name", j::Value("Szene Eins")}}));
    JAGE_CHECK(scn_r.ok && p::exists(p::join(f.dir.path(), "assets/Übung Ordner/Szene Eins/scene.json")));
    const ed::CommandResult pfn_r = f.s.run("prefab.new", obj({{"folder", j::Value("assets/Übung Ordner")}, {"name", j::Value("Kiste")}}));
    JAGE_CHECK(pfn_r.ok && p::exists(p::join(f.dir.path(), "assets/Übung Ordner/Kiste/scene.json")));
    JAGE_CHECK(f.s.undo().ok && f.s.undo().ok && f.s.undo().ok);
    JAGE_CHECK(project_hash(f.dir.path()) == h_sub);

    // Entity with child turned into a prefab in assets/Übung Ordner and undone in one step.
    const ed::CommandResult root_r = f.s.run("entity.create", obj({{"name", j::Value("LampPost")}}));
    JAGE_CHECK(root_r.ok);
    const std::string root_id = root_r.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(root_id)}, {"type", j::Value("Transform")}, {"value", obj({{"position", vec3(1.0, 2.0, 3.0)}})}})).ok);
    const ed::CommandResult child_r = f.s.run("entity.create", obj({{"name", j::Value("Bulb")}, {"parent", j::Value(root_id)}}));
    JAGE_CHECK(child_r.ok);
    const std::string child_id = child_r.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("component.add", obj({{"id", j::Value(child_id)}, {"type", j::Value("Transform")}, {"value", obj({{"position", vec3(0.0, 4.5, 0.0)}})}})).ok);

    const std::string h_before_pf = project_hash(f.dir.path());
    const ed::CommandResult pf_r = f.s.run("prefab.create", obj({
        {"ids", j::Value(j::Array{j::Value(root_id)})},
        {"folder", j::Value("assets/Übung Ordner")},
    }));
    JAGE_CHECK(pf_r.ok);
    JAGE_CHECK(pf_r.value.find("path")->as_string() == "assets/Übung Ordner/LampPost");
    JAGE_CHECK(p::exists(p::join(f.dir.path(), "assets/Übung Ordner/LampPost/scene.json")));
    const sc::Entity* inst = f.s.active()->doc->find_name("LampPost");
    JAGE_CHECK(inst != nullptr && inst->prefab != nullptr && inst->prefab->path == "assets/Übung Ordner/LampPost");
    {
        sc::PrefabCache cache;
        sc::Document expanded;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), expanded, issues, cache));
        const sc::Entity* exp_root = expanded.find_name("LampPost");
        JAGE_CHECK(exp_root != nullptr && exp_root->children.size() == 1);
        const sc::Entity* exp_child = exp_root != nullptr && !exp_root->children.empty() ? expanded.find(exp_root->children.front()) : nullptr;
        JAGE_CHECK(exp_child != nullptr && exp_child->name == "Bulb");
        const j::Value* tr = exp_child != nullptr ? find_comp(*exp_child, "Transform") : nullptr;
        JAGE_CHECK(tr != nullptr && tr->find("position")->as_array()[1].as_double() == 4.5);
    }

    JAGE_CHECK(f.s.undo().ok);
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "assets/Übung Ordner/LampPost")));
    const sc::Entity* restored = f.s.active()->doc->find_name("LampPost");
    JAGE_CHECK(restored != nullptr && restored->prefab == nullptr && restored->children.size() == 1);
    JAGE_CHECK(project_hash(f.dir.path()) == h_before_pf);
}

JAGE_TEST(asset_create, document_rename_rewrites_closed_scene_and_nested_prefab_refs_and_undoes) {
    CreateFixture f("jage-asset-create-doc-rename");

    JAGE_CHECK(f.s.run("asset.folder.new", obj({{"name", j::Value("Props")}})).ok);
    const ed::CommandResult pf = f.s.run("prefab.new", obj({{"folder", j::Value("assets/Props")}, {"name", j::Value("Crate")}}));
    JAGE_CHECK(pf.ok && pf.value.find("path")->as_string() == "assets/Props/Crate");

    // Close a scene with root and nested instances.
    JAGE_CHECK(f.s.run("scene.new", obj({{"name", j::Value("Warehouse")}})).ok);
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"path", j::Value("assets/Props/Crate")}, {"name", j::Value("RootCrate")}})).ok);
    const ed::CommandResult holder = f.s.run("entity.create", obj({{"name", j::Value("Rack")}}));
    JAGE_CHECK(holder.ok);
    const std::string holder_id = holder.value.find("created")->as_string();
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({
        {"path", j::Value("assets/Props/Crate")},
        {"name", j::Value("NestedCrate")},
        {"parent", j::Value(holder_id)},
    })).ok);
    JAGE_CHECK(f.s.run("scene.save").ok);
    JAGE_CHECK(f.s.run("scene.close", obj({{"name", j::Value("Warehouse")}})).ok);
    JAGE_CHECK(f.s.document("Warehouse") == nullptr);

    // Rename the prefab while Warehouse is closed on disk.
    const std::string h_before = project_hash(f.dir.path());
    const ed::CommandResult ren = f.s.run("asset.document.rename", obj({
        {"path", j::Value("assets/Props/Crate")},
        {"name", j::Value("BigCrate")},
    }));
    JAGE_CHECK(ren.ok);
    JAGE_CHECK(ren.value.find("path")->as_string() == "assets/Props/BigCrate");
    JAGE_CHECK(ren.value.find("rewritten") != nullptr && !ren.value.find("rewritten")->as_array().empty());
    JAGE_CHECK(p::exists(p::join(f.dir.path(), "assets/Props/BigCrate/scene.json")));
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "assets/Props/Crate")));

    // Reopen the previously closed scene and verify both root and nested prefab instances resolve cleanly.
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("Warehouse")}})).ok);
    const sc::Entity* root_crate = f.s.active()->doc->find_name("RootCrate");
    const sc::Entity* nested_crate = f.s.active()->doc->find_name("NestedCrate");
    JAGE_CHECK(root_crate != nullptr && root_crate->prefab != nullptr && root_crate->prefab->path == "assets/Props/BigCrate");
    JAGE_CHECK(nested_crate != nullptr && nested_crate->prefab != nullptr && nested_crate->prefab->path == "assets/Props/BigCrate");
    {
        sc::PrefabCache cache;
        sc::Document expanded;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::expand_prefabs(*f.s.active()->doc, f.s.prefab_loader(cache), expanded, issues, cache));
        JAGE_CHECK(issues.empty());
    }

    // Undo restores the prefab folder, project.json and closed scene files back to the exact hash.
    JAGE_CHECK(f.s.run("scene.close", obj({{"name", j::Value("Warehouse")}})).ok);
    JAGE_CHECK(f.s.undo().ok);
    JAGE_CHECK(project_hash(f.dir.path()) == h_before);
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("Warehouse")}})).ok);
    const sc::Entity* back_crate = f.s.active()->doc->find_name("RootCrate");
    JAGE_CHECK(back_crate != nullptr && back_crate->prefab != nullptr && back_crate->prefab->path == "assets/Props/Crate");
    JAGE_CHECK(f.s.run("scene.close", obj({{"name", j::Value("Warehouse")}})).ok);
    f.s.close_project();

    // CLI twin (jage edit asset.document.rename) renames cleanly outside the session.
    const std::string_view cli_args[] = {
        "edit", "asset.document.rename", "--project", f.dir.path(),
        "path=assets/Props/Crate", "name=SteelCrate",
    };
    p::ProcessResult pres;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, pres, 0));
    JAGE_CHECK(p::exists(p::join(f.dir.path(), "assets/Props/SteelCrate/scene.json")));
    JAGE_CHECK(!p::exists(p::join(f.dir.path(), "assets/Props/Crate")));
}

JAGE_TEST(asset_create, scene_rename_keeps_the_build_choice_and_registry_order) {
    CreateFixture f("jage-rename-build");
    const std::size_t row = f.s.project()->documents().size();
    JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value("Sandbox")}})).ok);
    JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value("Other")}})).ok);
    JAGE_CHECK(f.s.run("build.scenes", obj({{"ship", j::Value("main,Other")}})).ok);
    auto kept = [&](std::string_view name) {
        sc::Project reopened;
        std::string error;
        if (!reopened.open(f.dir.path(), error)) return false;
        const auto matches = [&](const sc::Project& project) {
            const auto& docs = project.documents();
            return docs.size() == row + 2 && docs[row].name == name && !docs[row].ship && docs[row + 1].name == "Other";
        };
        return matches(reopened) && matches(*f.s.project());
    };
    JAGE_CHECK(kept("Sandbox"));
    const std::string before = project_hash(f.dir.path());
    JAGE_CHECK(f.s.run("asset.document.rename", obj({{"path", j::Value("Sandbox")}, {"name", j::Value("Preview")}})).ok);
    JAGE_CHECK(kept("Preview"));
    JAGE_CHECK(f.s.undo().ok && kept("Sandbox") && project_hash(f.dir.path()) == before);
    JAGE_CHECK(f.s.redo().ok && kept("Preview"));
    // before a window the look and the files run beside its frames: the command answers at once and the frames bring the rename
    f.s.frame_loop = true;
    JAGE_CHECK(f.s.run("asset.document.rename", obj({{"path", j::Value("Preview")}, {"name", j::Value("Stage")}})).ok);
    for (const jage::test::HangDeadline wait(60); f.s.project()->document("Stage") == nullptr && wait.open();) { f.s.tick(0.016f); p::sleep_ns(2'000'000); }
    f.s.frame_loop = false;
    JAGE_CHECK(kept("Stage"));
}

// Bug: an open document was closed at the end of its rename and what had been edited since the start was gone, with its undo steps and its camera.
JAGE_TEST(asset_create, a_document_edited_while_it_is_renamed_keeps_the_edit_its_undo_and_its_view) {
    RenameFixture f("jage-rename-while-edited");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok && f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Box")}})).ok);
    f.s.camera.x = 3.5f;
    f.s.camera.yaw = 1.25f;
    const sc::Document* const same = f.s.active()->doc.get();
    f.s.frame_loop = f.s.watch_in_background = true;
    {
        HoldAt files("beside 0");
        const ed::CommandResult r = f.rename("prefabs/Box", "Chest");
        JAGE_CHECK(r.ok && r.value.find("running") != nullptr && f.pump([&] { return files.held.load(); }));
        JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("Handle")}})).ok && f.s.active()->dirty);
        files.go = true;
        JAGE_CHECK(f.settled());
    }
    f.s.frame_loop = f.s.watch_in_background = false;
    const auto stands = [&](const char* name, bool handle) {
        const ed::OpenDocument* d = f.s.active();
        return d != nullptr && d->doc.get() == same && d->name == name && f.s.project()->document(name) != nullptr && p::exists(f.at(std::string("prefabs/") + name + "/scene.json")) &&
               (d->doc->find_name("Handle") != nullptr) == handle && f.s.camera.x == 3.5f && f.s.camera.yaw == 1.25f;
    };
    JAGE_CHECK(stands("Chest", true) && f.s.active()->dirty && f.text("prefabs/Chest/scene.json").find("Chest") != std::string::npos);
    JAGE_CHECK(!p::exists(f.at("prefabs/Box")) && f.s.document("Box") == nullptr);
    JAGE_CHECK(f.s.undo().ok && stands("Box", true));
    JAGE_CHECK(f.s.undo().ok && stands("Box", false));
    JAGE_CHECK(f.s.redo().ok && f.s.redo().ok && stands("Chest", true));
    // the step's own writes are no other program's: the save asks nobody
    JAGE_CHECK(f.s.run("scene.save").ok && !f.s.active()->dirty);
}

JAGE_TEST(asset_create, a_document_with_unsaved_edits_is_renamed_and_keeps_them_unsaved) {
    RenameFixture f("jage-rename-dirty");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok && f.s.run("prefab.open", obj({{"path", j::Value("prefabs/Box")}})).ok);
    JAGE_CHECK(f.s.run("entity.create", obj({{"name", j::Value("UnsavedHandle")}})).ok && f.s.active()->dirty);
    JAGE_CHECK(f.rename("prefabs/Box", "Chest").ok);
    JAGE_CHECK(f.s.active() != nullptr && f.s.active()->name == "Chest" && f.s.active()->dirty && f.s.active()->doc->find_name("UnsavedHandle") != nullptr);
    const std::string handle = f.s.active()->doc->find_name("UnsavedHandle")->id.str();
    JAGE_CHECK(p::exists(f.at("prefabs/Chest/scene.json")) && !p::exists(f.at("prefabs/Box")) && !p::exists(f.at("prefabs/Chest/objects/" + handle + ".json")));
    JAGE_CHECK(f.s.run("scene.save").ok && p::exists(f.at("prefabs/Chest/objects/" + handle + ".json")));
}

// Bug: only the path of an instance was followed. Prefab assets, data assets and settings that name the document failed at run time, code failed there without a word.
JAGE_TEST(asset_create, document_rename_rewrites_data_and_names_the_code_that_reads_the_old_name) {
    RenameFixture f("jage-rename-readers");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok && f.s.run("asset.scene.new", obj({{"name", j::Value("Arena")}})).ok);
    f.write_json("assets/Lamp.prefab", R"({"prefab": "Box"})");
    f.write_json("assets/waves.data.json", R"({"spawns": [{"prefab": "prefabs/Box", "at": 3}, "prefabs/Box"], "next": {"scene": "Arena"}, "title": "Boxes", "name": "Box"})");
    f.write("source/Spawner.cs", "class Spawner { void Go() { Entity.Prefab(\"prefabs/Box\"); } } // \"Box\" in a comment\n");
    f.write("source/Start.cs", "class Start { void Go(World w) { Scenes.Load(w, \"Arena\"); } }\n");
    JAGE_CHECK(f.s.run("asset.scan").ok);  // the two new assets are in the manifest before the rename looks at the folder
    const std::string before = project_hash(f.dir.path());

    const ed::CommandResult no = f.rename("prefabs/Box", "Chest");
    JAGE_CHECK(!no.ok && no.error.find("source/Spawner.cs names prefabs/Box") != std::string::npos && no.error.find("force=true") != std::string::npos && no.error.find("Start.cs") == std::string::npos);
    JAGE_CHECK(no.value.find("readers") != nullptr && no.value.find("readers")->as_array().size() == 1 && project_hash(f.dir.path()) == before);
    const ed::CommandResult yes = f.rename("prefabs/Box", "Chest", true);
    JAGE_CHECK(yes.ok && f.text("assets/Lamp.prefab").find("\"Chest\"") != std::string::npos && f.text("source/Spawner.cs").find("prefabs/Box") != std::string::npos);
    const std::string waves = f.text("assets/waves.data.json");
    JAGE_CHECK(waves.find("prefabs/Box") == std::string::npos && waves.find("\"prefabs/Chest\"") != std::string::npos && waves.rfind("\"prefabs/Chest\"") != waves.find("\"prefabs/Chest\""));
    JAGE_CHECK(waves.find("\"Boxes\"") != std::string::npos && waves.find("\"Box\"") != std::string::npos);  // a title and an own name are no reference
    JAGE_CHECK(f.s.undo().ok && project_hash(f.dir.path()) == before);

    const ed::CommandResult scene = f.rename("scenes/Arena", "Stage");
    JAGE_CHECK(!scene.ok && scene.error.find("source/Start.cs names Arena") != std::string::npos && project_hash(f.dir.path()) == before);
    JAGE_CHECK(f.rename("scenes/Arena", "Stage", true).ok && f.text("assets/waves.data.json").find("\"scene\": \"Stage\"") != std::string::npos);
    JAGE_CHECK(f.s.undo().ok && project_hash(f.dir.path()) == before);
}

// A name in a setting of project.json follows on the disk and in memory, so the next save of the project does not bring the old one back.
JAGE_TEST(asset_create, a_setting_that_names_a_scene_follows_its_rename) {
    RenameFixture f("jage-rename-setting");
    std::string error;
    JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value("Arena")}})).ok);
    f.s.project()->settings().set("lobby", obj({{"scene", j::Value("Arena")}}));
    JAGE_CHECK(f.s.project()->save(error));
    const std::string before = f.text("project.json");
    const auto lobby = [&] { const j::Value* v = f.s.project()->settings().find("lobby"); return v != nullptr ? v->find("scene")->as_string() : std::string(); };
    JAGE_CHECK(f.rename("scenes/Arena", "Stage").ok && lobby() == "Stage");
    const std::string now = f.text("project.json");
    JAGE_CHECK(now.find("Arena") == std::string::npos && f.s.project()->save(error) && f.text("project.json") == now);
    JAGE_CHECK(f.s.undo().ok && lobby() == "Arena" && f.text("project.json") == before);
}

// Bug: a part of the project nobody could read was skipped in silence, and what changed during the look was not noticed.
JAGE_TEST(asset_create, document_rename_says_what_it_could_not_read_and_sees_a_file_changed_meanwhile) {
    RenameFixture f("jage-rename-unread");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok);
    std::string deep = "source";
    for (int i = 0; i < 34; ++i) deep += "/d";
    JAGE_CHECK(p::create_directories(f.at(deep)));
    const ed::CommandResult no = f.rename("prefabs/Box", "Chest");
    JAGE_CHECK(!no.ok && no.error.find("lies too deep to be searched") != std::string::npos && p::exists(f.at("prefabs/Box/scene.json")));
    JAGE_CHECK(p::remove_directory(f.at("source/d")));
    f.write("assets/broken.json", "{\"prefab\": \"prefabs/Box\",");
    const ed::CommandResult broken = f.rename("prefabs/Box", "Chest");
    JAGE_CHECK(!broken.ok && broken.error.find("assets/broken.json is no JSON and may name it") != std::string::npos && p::exists(f.at("prefabs/Box/scene.json")));
    JAGE_CHECK(p::remove_file(f.at("assets/broken.json")));
    f.write("source/Late.cs", "class Late {}\n");
    ed::text_refs::set_text_search_mid_hook(f.s, [&, once = false](std::size_t, std::size_t) mutable {
        if (!std::exchange(once, true)) f.write("source/Late.cs", "class Late { string s = \"prefabs/Box\"; }\n");
    });
    const ed::CommandResult late = f.rename("prefabs/Box", "Chest");
    ed::text_refs::set_text_search_mid_hook(f.s, {});
    JAGE_CHECK(!late.ok && late.error.find("source/Late.cs names prefabs/Box") != std::string::npos && p::exists(f.at("prefabs/Box/scene.json")));
}

JAGE_TEST(asset_create, document_rename_leaves_a_project_another_editor_has_open) {
    RenameFixture f("jage-rename-second");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok);
    ed::Session second;
    std::string error;
    JAGE_CHECK(second.open_project(f.dir.path(), error));
    const ed::CommandResult no = second.run("asset.document.rename", obj({{"path", j::Value("prefabs/Box")}, {"name", j::Value("Chest")}}));
    JAGE_CHECK(!no.ok && no.error.find("another editor has this project open") != std::string::npos && p::exists(f.at("prefabs/Box/scene.json")));
    JAGE_CHECK(f.rename("prefabs/Box", "Chest").ok);
}

// Bug: a client's rename searched the project and wrote its files on the thread of the window.
JAGE_TEST(asset_create, a_clients_rename_in_a_window_runs_beside_the_frames_and_answers_at_its_end) {
    const jage::jobs::ScopedStart pool;
    RenameFixture f("jage-rename-client");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Box")}})).ok);
    f.s.frame_loop = f.s.watch_in_background = true;
    const auto ask = [&](const char* name) { const ed::Session::Unattended nobody(f.s); const jage::core::McpCallScope call; return f.rename("prefabs/Box", name); };
    const ed::CommandResult r = ask("Chest");
    JAGE_CHECK(r.ok && r.later != nullptr && p::exists(f.at("prefabs/Box/scene.json")) && f.s.project()->document("Box") != nullptr);
    ed::CommandResult answer;
    JAGE_CHECK(r.later != nullptr && f.pump([&] { return r.later(f.s, answer); }));
    JAGE_CHECK(answer.ok && answer.value.find("path") != nullptr && answer.value.find("path")->as_string() == "prefabs/Chest" && f.s.project()->document("Chest") != nullptr);
    // one that cannot be made answers at once
    const ed::CommandResult no = ask("Lid");
    JAGE_CHECK(!no.ok && no.error.find("not found") != std::string::npos);
}

namespace {
// The system's trash is a folder of the test's own.
struct DeleteFixture : RenameFixture {
    jage::test::TempDir bin{"jage-delete-bin"};
    explicit DeleteFixture(std::string_view tag) : RenameFixture(tag) { p::set_trash_folder(bin.path()); }
    ~DeleteFixture() { p::set_trash_folder({}); }
    ed::CommandResult remove(std::initializer_list<const char*> paths, bool force = false) {
        j::Array list;
        for (const char* x : paths) list.emplace_back(x);
        ed::CommandResult r = s.run("asset.document.delete", obj({{"paths", j::Value(std::move(list))}, {"force", j::Value(force)}}));
        if (!r.ok) std::printf("    %s\n", r.error.substr(0, 300).c_str());
        return r;
    }
    [[nodiscard]] std::string rows() const {
        std::string out;
        for (const sc::DocumentEntry& d : s.project()->documents()) out += d.name + (d.ship ? "+ " : "- ");
        return out;
    }
};
bool says(const ed::CommandResult& r, std::string_view what) { return !r.ok && r.error.find(what) != std::string::npos; }
}  // namespace

JAGE_TEST(asset_create, deleted_scenes_come_back_with_their_place_and_build_choice) {
    DeleteFixture f("jage-delete-scenes");
    for (const char* name : {"One", "Two", "Three", "Four"}) JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value(name)}})).ok);
    JAGE_CHECK(f.s.run("build.scenes", obj({{"ship", j::Value(j::Array{j::Value("Two"), j::Value("Four")})}})).ok);
    const std::string rows = f.rows(), files = project_hash(f.dir.path());
    // several go in one step, the open one is closed
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("Three")}})).ok);
    JAGE_CHECK(f.remove({"One", "scenes/Three"}).ok);
    JAGE_CHECK(f.rows() == "main+ Two+ Four+ " && f.s.document("Three") == nullptr && !p::exists(f.at("scenes/One")) && !p::exists(f.at("scenes/Three")));
    std::vector<p::FileInfo> trash;
    JAGE_CHECK(p::list_directory(f.bin.path(), trash) && trash.size() == 2);
    std::string error;
    sc::Project read;
    JAGE_CHECK(read.open(f.dir.path(), error) && read.document("One") == nullptr && read.document("Two") != nullptr);
    JAGE_CHECK(f.s.undo().ok && f.rows() == rows && project_hash(f.dir.path()) == files);
    JAGE_CHECK(f.s.redo().ok && f.rows() == "main+ Two+ Four+ " && !p::exists(f.at("scenes/One")));
    JAGE_CHECK(f.s.undo().ok && f.rows() == rows && project_hash(f.dir.path()) == files);
    // opened since: the redo does not take it from under its person
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("One")}})).ok);
    f.s.set_active("main");
    JAGE_CHECK(!f.s.redo().ok && f.s.document("One") != nullptr && f.rows() == rows && project_hash(f.dir.path()) == files);
}

JAGE_TEST(asset_create, a_delete_names_the_users_and_leaves_the_boot_scene_and_unsaved_edits) {
    DeleteFixture f("jage-delete-users");
    JAGE_CHECK(f.s.run("prefab.new", obj({{"name", j::Value("Crate")}})).ok && f.s.run("asset.scene.new", obj({{"name", j::Value("Yard")}})).ok);
    JAGE_CHECK(f.s.run("prefab.instantiate", obj({{"path", j::Value("prefabs/Crate")}, {"name", j::Value("Box")}})).ok);
    const std::string files = project_hash(f.dir.path());
    // the instance is not saved yet, and names it all the same
    ed::CommandResult r = f.remove({"prefabs/Crate"});
    JAGE_CHECK(says(r, "main") && says(r, "prefabs/Crate") && r.value.find("users") != nullptr);
    JAGE_CHECK(f.s.run("scene.save").ok && says(f.remove({"prefabs/Crate"}), "scenes/main"));
    f.write("source/Door.cs", "class Door { string next = \"Yard\"; }\n");
    JAGE_CHECK(says(f.remove({"Yard"}), "source/Door.cs names Yard"));
    JAGE_CHECK(says(f.remove({"main"}, true), "build.scenes") && says(f.remove({"Attic"}, true), "not found") && says(f.s.run("asset.document.delete"), "path"));
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("Yard")}})).ok && f.s.run("entity.create", obj({{"name", j::Value("Gate")}})).ok);
    JAGE_CHECK(says(f.remove({"Yard"}, true), "unsaved edits") && f.s.document("Yard") != nullptr && f.s.undo().ok && f.s.run("scene.save").ok);
    JAGE_CHECK(f.s.project()->document("Crate") != nullptr && p::exists(f.at("prefabs/Crate/scene.json")) && project_hash(f.dir.path()) != files);
    JAGE_CHECK(f.remove({"Crate", "Yard"}, true).ok && f.rows() == "main+ " && !p::exists(f.at("prefabs/Crate")));
    f.s.close_project();
    // the CLI twin
    const std::string_view cli_args[] = {"edit", "asset.document.delete", "--project", f.dir.path(), "path=Attic"};
    p::ProcessResult made;
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, cli_args, made, 1));
}

JAGE_TEST(asset_create, a_delete_takes_only_a_documents_own_folder) {
    DeleteFixture f("jage-delete-folder");
    f.write_json("assets/Loose/kept.json", R"({"a": 1})");
    for (const char* name : {"Yard", "Gone"}) JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value(name)}})).ok);
    JAGE_CHECK(f.s.run("asset.folder.new", obj({{"name", j::Value("Levels")}})).ok);
    JAGE_CHECK(f.s.run("asset.scene.new", obj({{"folder", j::Value("assets/Levels")}, {"name", j::Value("Cellar")}})).ok);
    // rows as a hand edit leaves them
    std::vector<sc::DocumentEntry>& rows = f.s.project()->documents();
    const auto with = [&](const char* name, const char* path, const char* asked, std::string_view what) {
        sc::DocumentEntry e;
        e.name = name;
        e.kind = "scene";
        e.path = path;
        rows.push_back(e);
        const std::string files = project_hash(f.dir.path());
        JAGE_CHECK(says(f.remove({asked}, true), what) && project_hash(f.dir.path()) == files);
        rows.pop_back();
    };
    with("All", "assets", "All", "no folder below");
    with("Up", "scenes/../assets", "Up", "no folder below");
    with("Levels", "assets/Levels", "Levels", "lies inside a folder");
    with("Loose", "assets/Loose", "Loose", "has no scene.json");
    with("Inner", "scenes/Yard/inner", "Yard", "lies inside a folder");
    if (p::exists(f.at("scenes/YARD"))) with("YARD", "scenes/YARD", "Yard", "on the drive");
    // another asset in the folder that something else uses
    f.write_json("assets/Levels/Cellar/wall.json", R"({"b": 2})");
    f.write_json("assets/looks.json", R"({"wall": "assets/Levels/Cellar/wall.json"})");
    JAGE_CHECK(f.s.run("asset.scan").ok && says(f.remove({"Cellar"}), "assets/looks.json uses assets/Levels/Cellar/wall.json"));
    // a folder somebody took away: its row goes, and comes back with an undo
    JAGE_CHECK(p::remove_directory(f.at("scenes/Gone")) && f.remove({"Gone"}).ok && f.s.project()->document("Gone") == nullptr);
    JAGE_CHECK(f.s.undo().ok && f.s.project()->document("Gone") != nullptr && !p::exists(f.at("scenes/Gone")));
}

JAGE_TEST(asset_create, a_window_asks_before_a_delete_and_a_client_hears_of_its_end) {
    const jage::jobs::ScopedStart pool;
    DeleteFixture f("jage-delete-window");
    for (const char* name : {"One", "Two"}) JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value(name)}})).ok);
    f.s.frame_loop = f.s.watch_in_background = true;
    std::string asked;
    bool yes = false;
    f.s.ask_delete_documents = [&](const std::string& text) { asked = text; return yes; };
    const auto over = [&] { return f.pump([&] { return f.s.files_running().empty() && !asked.empty(); }) && f.settled(); };
    ed::ask_and_delete_documents(f.s, {"scenes/One"}, {});
    JAGE_CHECK(over() && asked.find("scenes/One") != std::string::npos && f.s.project()->document("One") != nullptr);
    yes = true;
    asked.clear();
    bool gone = false;
    ed::ask_and_delete_documents(f.s, {"scenes/One"}, [&](ed::Session&) { gone = true; });
    JAGE_CHECK(over() && f.pump([&] { return gone; }) && f.s.project()->document("One") == nullptr && !p::exists(f.at("scenes/One")));
    // the menu runs the command, which asks as well
    asked.clear();
    yes = false;
    JAGE_CHECK(f.s.run("asset.document.delete", obj({{"path", j::Value("Two")}})).ok && over() && asked.find("scenes/Two") != std::string::npos && f.s.project()->document("Two") != nullptr);
    asked.clear();
    const auto call = [&] { const ed::Session::Unattended nobody(f.s); const jage::core::McpCallScope scope; return f.remove({"Two"}); };
    const ed::CommandResult r = call();
    ed::CommandResult answer;
    JAGE_CHECK(r.ok && r.later != nullptr && f.pump([&] { return r.later(f.s, answer); }));
    JAGE_CHECK(answer.ok && asked.empty() && f.s.project()->document("Two") == nullptr);
    f.s.ask_delete_documents = nullptr;
}

JAGE_TEST(asset_create, asset_file_steps_refuse_folder_containing_registered_document) {
    CreateFixture f("jage-asset-create-doc-guard");
    JAGE_CHECK(f.s.run("asset.folder.new", obj({{"name", j::Value("Levels")}})).ok);
    JAGE_CHECK(f.s.run("asset.folder.new", obj({{"name", j::Value("Archive")}})).ok);
    const ed::CommandResult scn = f.s.run("asset.scene.new", obj({
        {"folder", j::Value("assets/Levels")},
        {"name", j::Value("Level1")},
    }));
    JAGE_CHECK(scn.ok && scn.value.find("path")->as_string() == "assets/Levels/Level1");

    const ed::CommandResult r_ren = f.s.run("asset.rename", obj({{"path", j::Value("Levels")}, {"name", j::Value("Maps")}}));
    JAGE_CHECK(!r_ren.ok && r_ren.error.find("registered") != std::string::npos);

    const ed::CommandResult r_mov = f.s.run("asset.move", obj({
        {"paths", j::Value(j::Array{j::Value("Levels")})},
        {"to", j::Value("Archive")},
    }));
    JAGE_CHECK(!r_mov.ok && r_mov.error.find("registered") != std::string::npos);

    const ed::CommandResult r_dup = f.s.run("asset.duplicate", obj({
        {"paths", j::Value(j::Array{j::Value("Levels")})},
    }));
    JAGE_CHECK(!r_dup.ok && r_dup.error.find("registered") != std::string::npos);

    const ed::CommandResult r_del = f.s.run("asset.delete", obj({
        {"paths", j::Value(j::Array{j::Value("Levels")})},
        {"force", j::Value(true)},
    }));
    JAGE_CHECK(!r_del.ok && r_del.error.find("registered") != std::string::npos);

    // Document remains intact and opens cleanly.
    JAGE_CHECK(f.s.project()->document_by_path("assets/Levels/Level1") != nullptr);
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("Level1")}})).ok);
}

JAGE_TEST(asset_create, validation_no_scene_undo_and_project_reopen_assets_scene) {
    CreateFixture f("jage-asset-create-validation");

    // Creation with no active scene still uses the project undo stack.
    JAGE_CHECK(f.s.run("scene.close", obj({{"name", j::Value("main")}})).ok);
    JAGE_CHECK(f.s.active() == nullptr);
    const std::string h0 = project_hash(f.dir.path());
    const ed::CommandResult sc_no_active = f.s.run("asset.scene.new", obj({{"name", j::Value("NoActive")}}));
    JAGE_CHECK(sc_no_active.ok && sc_no_active.value.find("undo")->as_bool());
    JAGE_CHECK(f.s.undo().ok);
    JAGE_CHECK(project_hash(f.dir.path()) == h0);
    JAGE_CHECK(f.s.run("scene.open", obj({{"name", j::Value("main")}})).ok);

    // Windows reserved names refused across commands.
    for (const char* bad : {"CON", "nul", "COM1"}) {
        JAGE_CHECK(!f.s.run("asset.scene.new", obj({{"name", j::Value(bad)}})).ok);
        JAGE_CHECK(!f.s.run("prefab.new", obj({{"name", j::Value(bad)}})).ok);
    }

    // prefab.create refuses path escape and missing folders, and sanitizes entity names with trailing dot/space.
    const ed::CommandResult dirty_ent = f.s.run("entity.create", obj({{"name", j::Value(" Lamp. ")}}));
    JAGE_CHECK(dirty_ent.ok);
    const std::string eid = dirty_ent.value.find("created")->as_string();
    JAGE_CHECK(!f.s.run("prefab.create", obj({{"ids", j::Value(j::Array{j::Value(eid)})}, {"folder", j::Value("prefabs/../cache")}})).ok);
    JAGE_CHECK(!f.s.run("prefab.create", obj({{"ids", j::Value(j::Array{j::Value(eid)})}, {"folder", j::Value("assets/DoesNotExist")}})).ok);
    const ed::CommandResult pf_san = f.s.run("prefab.create", obj({{"ids", j::Value(j::Array{j::Value(eid)})}}));
    JAGE_CHECK(pf_san.ok && pf_san.value.find("path")->as_string() == "prefabs/Lamp");

    // Duplicate scene names in different folders number consistently without '/'.
    JAGE_CHECK(f.s.run("asset.folder.new", obj({{"name", j::Value("Levels")}})).ok);
    JAGE_CHECK(f.s.run("asset.scene.new", obj({{"name", j::Value("Arena")}})).ok);
    const ed::CommandResult arena2 = f.s.run("asset.scene.new", obj({{"folder", j::Value("assets/Levels")}, {"name", j::Value("Arena")}}));
    JAGE_CHECK(arena2.ok);
    const std::string arena2_name = arena2.value.find("name")->as_string();
    JAGE_CHECK(arena2_name == "Arena 2" && arena2_name.find('/') == std::string::npos);

    // Reopening the project from disk loads a scene stored under assets/.
    f.s.close_project();
    ed::Session s2;
    std::string err;
    JAGE_CHECK(s2.open_project(f.dir.path(), err));
    JAGE_CHECK(s2.project()->document("Arena 2") != nullptr);
    JAGE_CHECK(s2.project()->document("Arena 2")->path == "assets/Levels/Arena");
    JAGE_CHECK(s2.run("scene.open", obj({{"name", j::Value("Arena 2")}})).ok);
    JAGE_CHECK(s2.active() != nullptr && s2.active()->doc->find_name("Camera") != nullptr);
}

JAGE_TEST(asset_create, read_only_project_refuses_every_creation_with_clear_sentence) {
    CreateFixture f("jage-asset-create-ro");
    const ed::CommandResult pf = f.s.run("prefab.new", obj({{"name", j::Value("Base")}}));
    JAGE_CHECK(pf.ok);
#if !defined(_WIN32)
    auto set_mode = [&](const char* mode) {
        const std::vector<std::string> dirs = {
            f.dir.path(), p::join(f.dir.path(), "assets"), p::join(f.dir.path(), "scenes"),
            p::join(f.dir.path(), "prefabs"), p::join(f.dir.path(), "source")};
        for (const std::string& d : dirs) {
            if (!p::exists(d)) continue;
            p::ProcessResult pr;
            const std::array<std::string_view, 2> args{mode, d};
            (void)p::run_process(p::ProgramClass::Toolchain, "/bin/chmod", args, pr);
        }
    };
    set_mode("0555");
    struct Restore { std::function<void()> fn; ~Restore() { fn(); } } guard{[&] { set_mode("0755"); }};
    if (p::writable(f.dir.path())) return;  // superuser writes read-only folders

    for (const auto& [cmd, args] : std::vector<std::pair<const char*, j::Value>>{
             {"asset.folder.new", obj({})},
             {"material.new", obj({})},
             {"asset.scene.new", obj({})},
             {"prefab.new", obj({})},
             {"prefab.variant.new", obj({{"variant_of", j::Value("prefabs/Base")}})},
             {"script.new", obj({{"kind", j::Value("cs")}})},
             {"asset.document.rename", obj({{"path", j::Value("prefabs/Base")}, {"name", j::Value("BaseRenamed")}})},
         }) {
        const ed::CommandResult r = f.s.run(cmd, args);
        JAGE_CHECK(!r.ok && !r.error.empty());
    }
#endif
}

JAGE_TEST(asset_create, ui_project_window_create_menu_context_menu_inline_rename_and_undo) {
    UiHarness h("jage-asset-create-ui");
    h.setup_lit_scene();

    // Create a subfolder with umlauts and spaces and open it in the Project tree.
    JAGE_CHECK(h.s.run("asset.folder.new", obj({{"name", j::Value("Übung Ordner")}})).ok);
    h.frames(3);
    h.click_el(h.by_attr("data-folder", "Übung Ordner"));
    h.frames(2);

    // 1. Right-click inside the open folder -> Create submenu lists Folder, Material, Scene, Prefab, Prefab Variant.
    h.right_click(h.find("assets-list"));
    h.open_submenu("create");
    JAGE_CHECK(h.find("menu-item-new-folder") != nullptr && h.find("menu-item-new-folder")->enabled());
    JAGE_CHECK(h.find("menu-item-new-material") != nullptr && h.find("menu-item-new-material")->enabled());
    JAGE_CHECK(h.find("menu-item-new-scene") != nullptr && h.find("menu-item-new-scene")->enabled());
    JAGE_CHECK(h.find("menu-item-new-prefab") != nullptr && h.find("menu-item-new-prefab")->enabled());
    const ui::Element* ctx_var = h.find("menu-item-new-prefab-variant");
    JAGE_CHECK(ctx_var != nullptr && !ctx_var->enabled());

    // Create a material from the context menu and undo the prompt result.
    const std::string h_mat = project_hash(h.dir.path());
    h.click_id("menu-item-new-material");
    h.frames(2);
    ui::Element* mat_name = h.find("asset-name");
    JAGE_CHECK(h.find("asset-prompt") != nullptr && mat_name != nullptr);
    if (mat_name != nullptr) {
        mat_name->set_text("Copper");
        if (mat_name->on_text_changed) mat_name->on_text_changed(*mat_name);
        h.frames(1);
    }
    h.click_id("asset-create");
    h.frames(2);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Copper.material.json")));
    JAGE_CHECK(h.undo());
    h.frames(2);
    JAGE_CHECK(!p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Copper.material.json")));
    JAGE_CHECK(project_hash(h.dir.path()) == h_mat);

    // 3. Create Folder from + button -> inline rename open -> undo restores exact hash.
    const std::string h_fld = project_hash(h.dir.path());
    h.click_id("assets-create");
    JAGE_CHECK(h.find("assets-create-menu") != nullptr);
    h.click_id("assets-new-folder");
    h.frames(2);
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    JAGE_CHECK(p::is_directory(p::join(h.dir.path(), "assets/Übung Ordner/New Folder")));
    JAGE_CHECK(h.undo());
    h.frames(2);
    JAGE_CHECK(project_hash(h.dir.path()) == h_fld);

    // 4. Create Scene from + button -> inline rename open -> rename -> undo both restores exact hash.
    const std::string h_scn = project_hash(h.dir.path());
    h.click_id("assets-create");
    h.click_id("assets-new-scene");
    h.frames(2);
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/New Scene/scene.json")));
    h.confirm_rename("Intro");
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Intro/scene.json")));
    JAGE_CHECK(h.undo() && h.undo());
    h.frames(2);
    JAGE_CHECK(project_hash(h.dir.path()) == h_scn);

    // Undo a variant after an inline rename.
    const std::string h_pf = project_hash(h.dir.path());
    h.click_id("assets-create");
    h.click_id("assets-new-prefab");
    h.frames(2);
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    h.confirm_rename("Crate");
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Crate/scene.json")));
    h.click_id("assets-create");
    const ui::Element* var_btn = h.find("assets-new-prefab-variant");
    JAGE_CHECK(var_btn != nullptr && var_btn->enabled());
    h.click_id("assets-new-prefab-variant");
    h.frames(2);
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Crate Variant/scene.json")));
    JAGE_CHECK(h.undo() && h.undo() && h.undo());
    h.frames(2);
    JAGE_CHECK(project_hash(h.dir.path()) == h_pf);
}

// Bug: beside the frames a rename answers that it runs, without a path, and the window kept a name selected that was gone.
JAGE_TEST(asset_create, ui_a_document_renamed_beside_the_frames_is_selected_under_its_new_name) {
    UiHarness h("jage-asset-create-ui-beside");
    JAGE_CHECK(h.s.run("asset.folder.new", obj({{"name", j::Value("Levels")}})).ok);
    h.frames(3);
    h.click_el(h.by_attr("data-folder", "Levels"));
    h.click_id("assets-create");
    h.click_id("assets-new-scene");
    h.frames(2);
    h.s.frame_loop = h.s.watch_in_background = true;
    h.confirm_rename("Intro");
    for (const jage::test::HangDeadline wait(60); (h.s.project()->document("Intro") == nullptr || !h.s.files_running().empty()) && wait.open();) { h.frames(1); p::sleep_ns(1'000'000); }
    h.frames(3);
    h.s.frame_loop = h.s.watch_in_background = false;
    const auto selected = [&](std::string_view key) {
        const ui::Element* e = h.by_attr("data-asset", key);
        return e != nullptr && (e->has_class("jage-row--selected") || e->has_class("jage-cell--selected"));
    };
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Levels/Intro/scene.json")) && selected("Levels/Intro/") && h.by_attr("data-asset", "Levels/New Scene/") == nullptr);
}

JAGE_TEST(asset_create, ui_hierarchy_entity_drag_into_project_folder_creates_prefab_with_children_and_undoes) {
    UiHarness h("jage-asset-create-drag");
    h.setup_lit_scene();

    // Subfolder for the drop target.
    JAGE_CHECK(h.s.run("asset.folder.new", obj({{"name", j::Value("Übung Ordner")}})).ok);
    h.frames(2);
    h.click_el(h.by_attr("data-folder", "Übung Ordner"));
    h.frames(2);

    // Parent entity Lantern with child Flame holding specific component values.
    const ed::CommandResult lr = h.s.run("entity.create", obj({{"name", j::Value("Lantern")}}));
    JAGE_CHECK(lr.ok);
    const std::string lid = lr.value.find("created")->as_string();
    JAGE_CHECK(h.s.run("component.add", obj({{"id", j::Value(lid)}, {"type", j::Value("Transform")}, {"value", obj({{"position", vec3(1.5, 0.5, -1.0)}})}})).ok);
    const ed::CommandResult fr = h.s.run("entity.create", obj({{"name", j::Value("Flame")}, {"parent", j::Value(lid)}}));
    JAGE_CHECK(fr.ok);
    const std::string fid = fr.value.find("created")->as_string();
    JAGE_CHECK(h.s.run("component.add", obj({{"id", j::Value(fid)}, {"type", j::Value("Transform")}, {"value", obj({{"position", vec3(0.0, 1.25, 0.0)}})}})).ok);
    JAGE_CHECK(h.s.run("component.add", obj({{"id", j::Value(fid)}, {"type", j::Value("Light")},
        {"value", obj({{"$v", j::Value(static_cast<std::int64_t>(2))}, {"kind", j::Value("Point")}, {"intensity", j::Value(42.0)}, {"range", j::Value(6.5)}})}})).ok);
    h.frames(3);

    const std::string hash_before_drag = project_hash(h.dir.path());
    ui::Element* from = h.entity_row("Lantern");
    ui::Element* to = h.find("assets-list");
    JAGE_CHECK(from != nullptr && to != nullptr);

    // Drag Lantern from Hierarchy over Project list in Übung Ordner.
    const ui::PointerEvent a = UiHarness::center(*from);
    const ui::PointerEvent b = UiHarness::center(*to);
    h.doc().pointer_move(a);
    h.doc().pointer_down(a);
    for (int i = 1; i <= 4; ++i) {
        ui::PointerEvent m = a;
        m.x += (b.x - a.x) * static_cast<float>(i) / 4.0f;
        m.y += (b.y - a.y) * static_cast<float>(i) / 4.0f;
        h.doc().pointer_move(m);
        h.frames(1);
    }
    JAGE_CHECK(h.doc().drag().carries());
    JAGE_CHECK(h.doc().drag().accepted());
    JAGE_CHECK(h.doc().drag().data() != nullptr && h.doc().drag().data()->type == "entities");

    // Release drop -> prefab created in Übung Ordner, Lantern becomes instance keeping child Flame values, rename opens.
    h.doc().pointer_up(b);
    h.frames(3);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Lantern/scene.json")));
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    const sc::Entity* inst = h.s.active()->doc->find_name("Lantern");
    JAGE_CHECK(inst != nullptr && inst->prefab != nullptr && inst->prefab->path == "assets/Übung Ordner/Lantern");
    {
        sc::PrefabCache cache;
        sc::Document expanded;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(sc::expand_prefabs(*h.s.active()->doc, h.s.prefab_loader(cache), expanded, issues, cache));
        const sc::Entity* exp_root = expanded.find_name("Lantern");
        JAGE_CHECK(exp_root != nullptr && exp_root->children.size() == 1);
        const sc::Entity* flame = exp_root != nullptr && !exp_root->children.empty() ? expanded.find(exp_root->children.front()) : nullptr;
        JAGE_CHECK(flame != nullptr && flame->name == "Flame");
        if (flame != nullptr) {
            const j::Value* tr = find_comp(*flame, "Transform");
            const j::Value* lt = find_comp(*flame, "Light");
            JAGE_CHECK(tr != nullptr && tr->find("position")->as_array()[1].as_double() == 1.25);
            JAGE_CHECK(lt != nullptr && lt->find("intensity")->as_double() == 42.0);
        }
    }

    // Inline rename updates disk, project.json and the active scene instance's prefab.path via asset.document.rename.
    const auto log = p::join(h.dir.path(), "cache/rename.log");
    h.s.set_command_log(log);
    h.confirm_rename("StreetLamp");
    h.s.set_command_log("");
    std::string recorded;
    JAGE_CHECK(p::read_text(log, recorded));
    const auto rename_at = recorded.find("asset.document.rename");
    JAGE_CHECK(rename_at != std::string::npos && recorded.find("asset.document.rename", rename_at + 1) == std::string::npos);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "assets/Übung Ordner/StreetLamp/scene.json")));
    JAGE_CHECK(!p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Lantern")));
    const sc::Entity* inst_renamed = h.s.active()->doc->find_name("Lantern");
    JAGE_CHECK(inst_renamed != nullptr && inst_renamed->prefab != nullptr && inst_renamed->prefab->path == "assets/Übung Ordner/StreetLamp");

    // Undo rename, then one undo step reverts BOTH the prefab file and the scene instance back to exact hash.
    JAGE_CHECK(h.undo());
    h.frames(2);
    const sc::Entity* inst_back = h.s.active()->doc->find_name("Lantern");
    JAGE_CHECK(inst_back != nullptr && inst_back->prefab != nullptr && inst_back->prefab->path == "assets/Übung Ordner/Lantern");
    JAGE_CHECK(h.undo());
    h.frames(2);
    const sc::Entity* plain = h.s.active()->doc->find_name("Lantern");
    JAGE_CHECK(plain != nullptr && plain->prefab == nullptr && plain->children.size() == 1);
    const sc::Entity* plain_flame = plain != nullptr && !plain->children.empty() ? h.s.active()->doc->find(plain->children.front()) : nullptr;
    const j::Value* pf_lt = plain_flame != nullptr ? find_comp(*plain_flame, "Light") : nullptr;
    JAGE_CHECK(pf_lt != nullptr && pf_lt->find("intensity")->as_double() == 42.0);
    JAGE_CHECK(!p::exists(p::join(h.dir.path(), "assets/Übung Ordner/Lantern")));
    JAGE_CHECK(project_hash(h.dir.path()) == hash_before_drag);

    // Drag onto the Prefabs tree row also creates a prefab in prefabs/ and undoes cleanly.
    const std::string hash_before_prefabs = project_hash(h.dir.path());
    ui::Element* from2 = h.entity_row("Lantern");
    ui::Element* pf_tree = h.by_attr("data-folder", "#prefabs");
    JAGE_CHECK(from2 != nullptr && pf_tree != nullptr);
    const ui::PointerEvent a2 = UiHarness::center(*from2);
    const ui::PointerEvent b2 = UiHarness::center(*pf_tree);
    h.doc().pointer_move(a2);
    h.doc().pointer_down(a2);
    for (int i = 1; i <= 4; ++i) {
        ui::PointerEvent m = a2;
        m.x += (b2.x - a2.x) * static_cast<float>(i) / 4.0f;
        m.y += (b2.y - a2.y) * static_cast<float>(i) / 4.0f;
        h.doc().pointer_move(m);
        h.frames(1);
    }
    JAGE_CHECK(h.doc().drag().accepted());
    h.doc().pointer_up(b2);
    h.frames(3);
    JAGE_CHECK(p::exists(p::join(h.dir.path(), "prefabs/Lantern/scene.json")));
    JAGE_CHECK(h.find("assets-rename") != nullptr);
    JAGE_CHECK(h.undo());
    h.frames(2);
    JAGE_CHECK(!p::exists(p::join(h.dir.path(), "prefabs/Lantern")));
    JAGE_CHECK(project_hash(h.dir.path()) == hash_before_prefabs);
}

JAGE_TEST(asset_create, mcp_tools_menus_and_palette_register_all_create_commands) {
    CreateFixture f("jage-asset-create-menus");
    ed::McpServer server(f.s);
    const std::string reply = server.handle(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
    for (const char* cmd : {"asset.folder.new", "material.new", "volume.new", "audio.group.new", "asset.scene.new", "prefab.new", "prefab.variant.new", "asset.document.rename", "script.new", "prefab.create"}) {
        const ed::EditorCommand* c = ed::find_editor_command(cmd);
        JAGE_CHECK(c != nullptr && !c->title.empty() && !c->doc.empty());
        JAGE_CHECK(ed::channel_class(cmd) == (std::string_view(cmd) == "script.new" ? ed::ChannelClass::Full : ed::ChannelClass::Checked));
        JAGE_CHECK(reply.find(std::string("\"") + cmd + "\"") != std::string::npos);
    }
    const auto rows = ed::menu_rows();
    auto has_menu_cmd = [&](std::string_view menu, std::string_view cmd) {
        return std::any_of(rows.begin(), rows.end(), [&](const ed::MenuRow& r) { return r.menu == menu && r.command == cmd; });
    };
    JAGE_CHECK(has_menu_cmd("File/New Asset", "asset.folder.new"));
    JAGE_CHECK(has_menu_cmd("File/New Asset", "material.new"));
    JAGE_CHECK(has_menu_cmd("File/New Asset", "asset.scene.new"));
    JAGE_CHECK(has_menu_cmd("File/New Asset", "prefab.new"));
    JAGE_CHECK(has_menu_cmd("File/New Asset", "prefab.variant.new"));
    JAGE_CHECK(has_menu_cmd("Entity/Prefab", "prefab.new"));
    JAGE_CHECK(has_menu_cmd("Entity/Prefab", "prefab.variant.new"));
}
