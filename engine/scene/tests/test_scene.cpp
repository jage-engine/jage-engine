#include <algorithm>
#include <cstdio>
#include <limits>
#include <string>

#include "jage/core/json.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace p = jage::platform;
namespace j = jage::core::json;

// test components registered through the schema
struct Pose { float x = 0, y = 0, z = 0; float scale = 1; };
JAGE_COMPONENT(Pose, 1) { JAGE_FIELD(x); JAGE_FIELD(y); JAGE_FIELD(z); JAGE_FIELD(scale); }
struct Light { float intensity = 1; bool shadows = true; };
JAGE_COMPONENT(Light, 1) { JAGE_FIELD(intensity); JAGE_FIELD(shadows); }
// version 1 held the level in another unit, one of the new to eight
struct Gauge { float level = 3; float limit = 10; };
JAGE_COMPONENT(Gauge, 2) { JAGE_FIELD(level); JAGE_FIELD(limit); }
JAGE_MIGRATION(Gauge, 1)(j::Value& v) {
    const j::Value* old = v.find("level");
    v.set("level", j::Value((old != nullptr ? old->as_double() : 1.0) * 8));
}
struct Rung { float height = 0; };
JAGE_STRUCT(Rung, 1) { JAGE_FIELD(height); }
struct Ladder { jage::schema::Buffer<Rung> rungs; Rung top; };
JAGE_COMPONENT(Ladder, 1) { JAGE_FIELD(rungs); JAGE_FIELD(top); }

namespace {
jage::test::TempDir temp_dir(const char* tag) { return jage::test::TempDir(std::string("scene-") + tag, false); }
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
std::string read(const std::string& file) { std::string t; (void)p::read_text(file, t); return t; }
}  // namespace

JAGE_TEST(document, directory_format_is_byte_identical_and_robust) {
    const jage::test::TempDir dir_tmp = temp_dir("doc");
    const std::string& dir = dir_tmp.path();
    sc::Document d;
    d.set_name("level");
    sc::Entity& root = d.create("Root", {});
    root.components["Pose"] = obj({{"x", j::Value(1.0)}, {"y", j::Value(2.0)}, {"z", j::Value(3.0)}, {"scale", j::Value(1.0)}});
    sc::Entity& child = d.create("Lamp", root.id);
    child.components["Light"] = obj({{"intensity", j::Value(5.0)}, {"shadows", j::Value(false)}});
    child.components["Pose"] = obj({{"x", j::Value(0.0)}, {"y", j::Value(1.0)}, {"z", j::Value(0.0)}, {"scale", j::Value(1.0)}});
    sc::Entity& other = d.create("Other", {});
    (void)other;
    d.singletons()["Environment"] = obj({{"sun", j::Value(0.5)}});
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(dir, issues) && issues.empty());
    JAGE_CHECK(p::exists(p::join(dir, "scene.json")) && p::exists(p::join(dir, "objects/" + root.id.str() + ".json")) && p::exists(p::join(dir, "objects/" + other.id.str() + ".json")));
    const std::string scene_text = read(p::join(dir, "scene.json")), root_text = read(p::join(dir, "objects/" + root.id.str() + ".json"));
    JAGE_CHECK(scene_text.back() == '\n' && root_text.find("\"components\": {\n      \"Light\"") == std::string::npos);  // children carry their own components
    JAGE_CHECK(root_text.find("\"Pose\"") != std::string::npos && root_text.find("\"Lamp\"") != std::string::npos);
    // keys are schema ordered: x before scale, components alphabetical (Light before Transform in the child)
    JAGE_CHECK(root_text.find("\"x\"") < root_text.find("\"scale\"") && root_text.find("\"Light\"") < root_text.rfind("\"Pose\""));
    // load and re-save: byte identical
    sc::Document loaded;
    JAGE_CHECK(loaded.load(dir, issues) && issues.empty() && loaded.entity_count() == 3 && loaded.name() == "level");
    JAGE_CHECK(loaded.find_name("Lamp") != nullptr && loaded.find_name("Lamp")->parent == root.id && loaded.find(root.id)->stable == root.stable);
    JAGE_CHECK(loaded.content_hash() == d.content_hash());
    // Bug: objects a broken-off listing did not name were not loaded, and the next save removed their files
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/objects"); });
    sc::Document cut;
    const bool read_cut = cut.load(dir, issues);
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(!read_cut && issues.size() == 1 && issues.back().text().find("objects") != std::string::npos && issues.back().text().find("cannot be read to its end") != std::string::npos);
    issues.clear();
    const jage::test::TempDir dir2_tmp = temp_dir("doc2");
    const std::string& dir2 = dir2_tmp.path();
    JAGE_CHECK(loaded.save(dir2, issues) && read(p::join(dir2, "scene.json")) == scene_text && read(p::join(dir2, "objects/" + root.id.str() + ".json")) == root_text);
    // a corrupted object file yields one actionable issue and the scene still opens; a wrong field type names entity, component and field
    JAGE_CHECK(p::write_text(p::join(dir, "objects/" + other.id.str() + ".json"), "{ this is not json"));
    std::string lamp_file = p::join(dir, "objects/" + root.id.str() + ".json");
    std::string lamp = read(lamp_file);
    const std::size_t at = lamp.find("\"intensity\": ");
    JAGE_CHECK(at != std::string::npos);
    const std::size_t value_end = lamp.find_first_of(",\n", at);
    lamp.replace(at, value_end - at, "\"intensity\": \"loud\"");
    JAGE_CHECK(p::write_text(lamp_file, lamp));
    sc::Document damaged;
    issues.clear();
    JAGE_CHECK(damaged.load(dir, issues) && damaged.entity_count() == 2);
    bool malformed = false, typed = false;
    for (const sc::Issue& i : issues) { if (i.message.find("malformed") != std::string::npos && i.entity == other.id.str()) malformed = true; if (i.entity == "Lamp" && i.component == "Light" && i.field == "intensity") typed = true; }
    JAGE_CHECK(malformed && typed);
    const sc::Entity* lamp_entity = damaged.find_name("Lamp");
    JAGE_CHECK(lamp_entity != nullptr && lamp_entity->components.at("Light").find("intensity")->as_string() == "loud");  // stays in the document as the file has it
    (void)p::remove_directory(dir);
    (void)p::remove_directory(dir2);
}

// Bug: an index read every file of a changed chunk twice, once for its digest and once for its document.
JAGE_TEST(document, a_load_takes_the_texts_its_folders_digest_read) {
    const jage::test::TempDir dir = temp_dir("digest-texts");
    std::string error, folder;
    std::vector<sc::Issue> issues;
    sc::Project project;
    sc::Document d, taken, reread;
    JAGE_CHECK(sc::Project::create(dir.path(), "texts", error) && project.open(dir.path(), error) && project.add_document("level", "scene", false, false, &error));
    const std::string id = d.create("Root", {}).id.str();
    JAGE_CHECK(project.save_document("level", d, issues, error) && project.scene_path("level", "", folder, error) && p::write_text(p::join(folder, "terrain.heights"), "0123"));
    sc::FolderTexts texts;
    const jage::core::Sha256 digest = sc::directory_digest(folder, project.resolved_root().get(), &texts);
    JAGE_CHECK(digest == sc::directory_digest(folder, project.resolved_root().get()) && texts.files.size() == 2);
    const std::string file = p::join(folder, "objects/" + id + ".json");
    std::string text = read(file);
    JAGE_CHECK(text.find("\"Root\"") != std::string::npos);
    text.replace(text.find("\"Root\""), 6, "\"Tree\"");
    JAGE_CHECK(p::write_text(file, text) && project.load_folder(folder, taken, issues, error, &texts) && project.load_folder(folder, reread, issues, error) && issues.empty());
    JAGE_CHECK(taken.find(sc::LocalId::parse(id))->name == "Root" && reread.find(sc::LocalId::parse(id))->name == "Tree");
}

// Bug: a load looked for each listed file among all names, so a scene of eight times the files took 64 times as long to list.
JAGE_TEST(document, the_names_of_a_folders_objects_cost_the_same_each_in_a_large_one) {
    const auto name = [](std::uint32_t i) { return sc::LocalId{i + 1}.str(); };
    const auto cost = [&](std::uint32_t count) {
        std::vector<std::string> order;
        std::vector<p::FileInfo> files(count);
        for (std::uint32_t i = 0; i < count; ++i) files[i].name = name(i) + ".json";
        for (std::uint32_t i = 0; i < count; i += 2) order.push_back(name(count - 1 - i));
        std::int64_t best = 0;
        for (int round = 0; round < 3; ++round) {
            std::vector<std::string> given = order;
            const std::int64_t t0 = p::thread_cpu_ns();
            const std::vector<std::string> names = sc::object_names(std::move(given), files);
            const std::int64_t ns = p::thread_cpu_ns() - t0;
            if (round == 0 || ns < best) best = ns;
            JAGE_CHECK(names.size() == count && std::equal(order.begin(), order.end(), names.begin()) && names[count / 2] == name(0) && names.back() == name(count - 2));
        }
        return static_cast<double>(best) / count;
    };
    const double small = cost(8000), large = cost(64000);
    std::printf("    a name costs %.0f ns among 8000 and %.0f ns among 64000\n", small, large);
    JAGE_CHECK(large < 4 * small);
}

// Bug: a save removed the object files its load could not read, and with them what a person had made
JAGE_TEST(document, a_save_keeps_an_object_file_that_is_no_json_and_no_object_takes_its_id) {
    const jage::test::TempDir tmp = temp_dir("unread");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId whole, torn, gone;
    {
        sc::Document d;
        whole = d.create("Whole", {}).id;
        gone = d.create("Gone", {}).id;
        torn = d.create("Torn", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    const auto file = [&](sc::LocalId id) { return p::join(dir, "objects/" + id.str() + ".json"); };
    const std::string good = read(file(torn)), conflict = "<<<<<<< HEAD\n" + good;
    JAGE_CHECK(p::write_text(file(torn), conflict));
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && d.unread().size() == 1 && d.unread_object(torn, false) && !d.unread_object(whole, true));
    // a fresh id, a given one and a recreated subtree: none is the file's
    JAGE_CHECK(d.create("Fresh", {}).id != torn && d.create("Given", {}, torn).id != torn);
    JAGE_CHECK(d.entity_from_json(obj({{"id", j::Value(torn.str())}, {"name", j::Value("Recreated")}}), {}, "test", issues) && d.find(torn) == nullptr);
    sc::Command replayed;
    replayed.type = sc::CommandType::CreateEntity;
    replayed.target = torn;
    const sc::Result refused = sc::apply(d, replayed);
    JAGE_CHECK(!refused.ok && refused.reason.find(torn.str()) != std::string::npos);
    // a file that broke after the load, of an object that is deleted
    d.find(whole)->name = "Edited";
    JAGE_CHECK(d.destroy(gone) && p::write_text(file(gone), "{ \"id\": "));
    // the editor's save, which writes the differences: none of the two is among them
    std::vector<sc::FileChange> changes;
    issues.clear();
    JAGE_CHECK(d.changed_files(dir, d.files(), d.older_forms(), changes, issues) && issues.empty() && !changes.empty());
    for (const sc::FileChange& c : changes) JAGE_CHECK(c.name != "objects/" + torn.str() + ".json" && c.name != "objects/" + gone.str() + ".json");
    for (int i = 0; i < 2; ++i) {
        sc::FileHashes written = d.files();
        issues.clear();
        JAGE_CHECK(d.save(dir, issues, true, &written) && issues.empty());
        JAGE_CHECK(read(file(torn)) == conflict && read(file(gone)) == "{ \"id\": " && read(file(whole)).find("Edited") != std::string::npos);
        JAGE_CHECK(written.contains("objects/" + torn.str() + ".json"));
    }
    // repaired and loaded again, the object is back; a copy that still has its id stays a file; a file of a deleted object goes
    JAGE_CHECK(p::write_text(file(torn), good) && p::write_text(file(gone), good));
    sc::Document repaired;
    issues.clear();
    JAGE_CHECK(repaired.load(dir, issues) && repaired.unread().size() == 1 && repaired.unread_object(gone, false) && repaired.lost().empty() && repaired.find(torn) != nullptr && repaired.find(torn)->name == "Torn" && repaired.find_name("Recreated") != nullptr);
    // the copy listed first changes nothing: the object is the one its file is named after, and the copy stays a file
    j::Value listing;
    j::ParseError e;
    const std::string scene_text = read(p::join(dir, "scene.json"));
    JAGE_CHECK(j::parse(scene_text, listing, e));
    j::Array& order = listing.find("objects")->as_array();
    order.insert(order.begin(), j::Value(gone.str()));
    JAGE_CHECK(p::write_text(p::join(dir, "scene.json"), j::write(listing) + "\n"));
    sc::Document swapped;
    JAGE_CHECK(swapped.load(dir, issues) && swapped.find(torn) != nullptr && !swapped.unread_object(torn, true) && swapped.unread_object(gone, false));
    JAGE_CHECK(p::write_text(p::join(dir, "scene.json"), scene_text));
    JAGE_CHECK(repaired.destroy(torn) && repaired.save(dir, issues) && !p::exists(file(torn)) && read(file(gone)) == good);
}

// Bug: an object the scene holds could not come back from an undo or a refused command when a file of its id had been left out at the load
JAGE_TEST(document, an_undo_and_a_refused_command_give_an_object_back_whose_own_file_was_left_out) {
    // the child's own file is there and stale, as a merge leaves it, or scene.json lists it and it is missing
    for (const bool stale : {true, false}) {
        const jage::test::TempDir tmp = temp_dir(stale ? "stale-child" : "missing-child");
        const std::string& dir = tmp.path();
        std::vector<sc::Issue> issues;
        sc::LocalId root, child, other;
        std::string old;
        const auto file = [&](sc::LocalId id) { return p::join(dir, "objects/" + id.str() + ".json"); };
        {
            sc::Document d;
            root = d.create("Root", {}).id;
            child = d.create("Child", {}).id;
            other = d.create("Other", {}).id;
            JAGE_CHECK(d.save(dir, issues));
            old = read(file(child));
            JAGE_CHECK(d.reparent(child, root, 0) && d.save(dir, issues) && !p::exists(file(child)));
        }
        if (stale) JAGE_CHECK(p::write_text(file(child), old));
        j::Value scene;
        j::ParseError e;
        JAGE_CHECK(j::parse(read(p::join(dir, "scene.json")), scene, e));
        scene.find("objects")->as_array().push_back(j::Value(child.str()));
        JAGE_CHECK(p::write_text(p::join(dir, "scene.json"), j::write(scene) + "\n"));

        sc::Document d;
        issues.clear();
        JAGE_CHECK(d.load(dir, issues) && d.unread().size() == 1 && d.lost().empty() && d.find(child) != nullptr && d.find(child)->parent == root);
        const std::uint64_t whole = d.content_hash();
        sc::UndoStack undo(d);
        for (const sc::LocalId gone : {child, root}) {
            JAGE_CHECK(undo.apply(sc::cmd_destroy(gone)).ok && d.find(child) == nullptr && undo.undo().ok);
            JAGE_CHECK(d.content_hash() == whole && d.find(child) != nullptr && d.find(child)->parent == root);
            JAGE_CHECK(undo.redo().ok && undo.undo().ok && d.content_hash() == whole);
        }
        // a command that puts another object in its place and fails after it, as Replace with prefab does
        const sc::Result refused = undo.apply(sc::cmd_batch({sc::cmd_destroy(child), sc::cmd_create("Instance", root, 0, child), sc::cmd_destroy(sc::LocalId{9999})}));
        JAGE_CHECK(!refused.ok && !refused.partial && d.content_hash() == whole && undo.undo_count() == 0);
        JAGE_CHECK(undo.apply(sc::cmd_batch({sc::cmd_destroy(child), sc::cmd_create("Instance", root, 0, child)})).ok && d.find(child)->name == "Instance" && undo.undo().ok && d.content_hash() == whole);
        // to the top, where the file would be its own
        const sc::Result up = undo.apply(sc::cmd_reparent(child, {}, 0));
        JAGE_CHECK(up.ok == !stale && (up.ok || (up.reason.find("objects/" + child.str() + ".json") != std::string::npos && d.content_hash() == whole)));
        for (const char* name : {"Once", "Twice"}) {
            d.find(child)->name = name;
            JAGE_CHECK(d.save(dir, issues));
            JAGE_CHECK(read(file(stale ? root : child)).find(name) != std::string::npos && (!stale || read(file(child)) == old));
        }
        if (!stale) {  // the file is the object's own by now, and goes with it
            JAGE_CHECK(d.destroy(child) && d.save(dir, issues) && !p::exists(file(child)));
            continue;
        }
        // the way out the refusal names
        JAGE_CHECK(p::remove_file(file(child)));
        sc::Document again;
        JAGE_CHECK(again.load(dir, issues) && again.find(child)->name == "Twice" && sc::apply(again, sc::cmd_reparent(child, {}, 0)).ok && again.save(dir, issues) && read(file(child)).find("Twice") != std::string::npos);
    }
}

// A save beside the frames writes from a copy: the copy knows the files the load left out, and neither replaces nor removes one
JAGE_TEST(document, a_copy_leaves_the_files_alone_that_its_document_left_out) {
    const jage::test::TempDir tmp = temp_dir("copy-left-out");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::Document made;
    const sc::LocalId root = made.create("Root", {}).id, child = made.create("Child", {}).id;
    const std::string root_name = "objects/" + root.str() + ".json", child_name = "objects/" + child.str() + ".json", file = p::join(dir, child_name);
    JAGE_CHECK(made.save(dir, issues));
    const std::string old = read(file);
    JAGE_CHECK(made.reparent(child, root, 0) && made.save(dir, issues) && p::write_text(file, old));

    sc::Document d;
    issues.clear();
    JAGE_CHECK(d.load(dir, issues) && d.unread().size() == 1 && d.reparent(child, {}, 0));
    d.find(child)->name = "Moved";  // as it was the file would hold the object already
    const sc::FileHashes disk{{"scene.json", sc::file_hash(read(p::join(dir, "scene.json")))}, {root_name, sc::file_hash(read(p::join(dir, root_name)))}, {child_name, sc::file_hash(old)}};
    const sc::OlderForms older;
    std::vector<sc::FileChange> files;
    issues.clear();
    JAGE_CHECK(!d.copy().changed_files(dir, disk, older, files, issues) && files.empty() && !issues.empty() && issues.back().text().find(child.str()) != std::string::npos);
    // the object gone, its file is still another's
    issues.clear();
    JAGE_CHECK(d.destroy(child) && d.copy().changed_files(dir, disk, older, files, issues) && !files.empty());
    for (const sc::FileChange& f : files) JAGE_CHECK(f.name != child_name);
}

// Bug: the file of a deleted object that a broken-off listing did not name stayed after a save that succeeded, and the object was back at the next load.
JAGE_TEST(document, a_save_that_cannot_list_the_object_files_names_the_folder_and_changes_nothing) {
    const jage::test::TempDir tmp = temp_dir("save-listing");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues, beside;
    sc::Document d;
    const sc::LocalId first = d.create("First", {}).id, second = d.create("Second", {}).id;
    JAGE_CHECK(d.save(dir, issues) && issues.empty() && d.destroy(first) && d.destroy(second));
    const std::string scene = read(p::join(dir, "scene.json"));
    std::vector<sc::FileChange> changes;
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/objects"); });
    const bool saved = d.save(dir, issues), told = d.changed_files(dir, d.files(), d.older_forms(), changes, beside);
    p::detail::set_listing_fault(nullptr);
    for (const std::vector<sc::Issue>* said : {&issues, &beside})
        JAGE_CHECK(said->size() == 1 && said->back().text().find("objects") != std::string::npos && said->back().text().find("cannot be read to its end") != std::string::npos);
    JAGE_CHECK(!saved && !told && changes.empty() && read(p::join(dir, "scene.json")) == scene);
    for (const sc::LocalId id : {first, second}) JAGE_CHECK(p::exists(p::join(dir, "objects/" + id.str() + ".json")));
    issues.clear();
    JAGE_CHECK(d.save(dir, issues) && issues.empty());
    for (const sc::LocalId id : {first, second}) JAGE_CHECK(!p::exists(p::join(dir, "objects/" + id.str() + ".json")));
}

// Bug: a save beside the frame writes a copy, and the copy gave a deleted object's id to the next new one
JAGE_TEST(document, a_copy_keeps_the_ids_its_document_never_gives_again) {
    const jage::test::TempDir tmp = temp_dir("copy-next-id");
    std::vector<sc::Issue> issues;
    sc::Document made;
    (void)made.create("Stays", {});
    const sc::LocalId last = made.create("Goes", {}).id;
    JAGE_CHECK(made.save(tmp.path(), issues));
    sc::Document d, again;
    JAGE_CHECK(d.load(tmp.path(), issues) && d.destroy(last));
    const sc::Document copy = d.copy();
    JAGE_CHECK(j::write(copy.scene_json()) == j::write(d.scene_json()));
    JAGE_CHECK(copy.save(tmp.path(), issues) && again.load(tmp.path(), issues) && again.create("New", {}).id != last);
}

// Bug: a copy lost the scene's space. A new header field stands in header_fields, so it is missing here until a document below sets it
JAGE_TEST(document, a_copy_writes_every_header_field_of_its_document) {
    sc::Document world, chunk;
    for (sc::Document* const d : {&world, &chunk}) {
        d->set_name("harbour");
        d->singletons()["Environment"] = obj({{"sun", j::Value(0.5)}});
        (void)d->create("Quay", {});
    }
    world.set_kind(sc::DocumentKind::World);
    world.set_space(sc::WorldSpace::Geodetic);
    world.set_grid({-128, 64, 64, 4, 2, "g1"});
    world.set_layers({"base", "props"});
    world.set_terrain({true, 129, -20, 0.01, {"grass", "rock"}, {0x5f1c2a7e90b3d461, 0}, {true, 25832, 500000, 5600000, 1, 0.25, "Survey credit"}});
    world.set_vegetation_table("vegetation/cover.json");
    chunk.set_kind(sc::DocumentKind::Chunk);
    chunk.set_space(sc::WorldSpace::Local);  // named in the file, unlike a space nobody set
    chunk.set_layer("props");
    chunk.set_bounds({true, {0, -1, 0}, {64, 20, 64}});
    chunk.set_always_loaded(true);
    sc::ChunkPortal gate;
    gate.to = "cellar";
    gate.kind = sc::PortalKind::Teleporter;
    gate.aperture = {{-1, 0}, {1, 0}, {0, 2}};
    gate.destination[1] = -8;
    chunk.set_portals({gate});
    const auto written = [](const sc::Document& d, std::string_view field) { const j::Value all = d.scene_json(); const j::Value* const v = all.find(field); return v != nullptr ? j::write(*v) : std::string(); };
    const auto set_in = [&](const sc::Document& d, std::string_view field) {
        sc::Document plain;
        if (field != "kind") plain.set_kind(d.kind());
        return !written(d, field).empty() && written(d, field) != written(plain, field);
    };
    const sc::Document copies[] = {world.copy(), chunk.copy()};
    for (const std::string_view field : sc::Document::header_fields()) {
        const std::string name(field);
        const bool of_the_format = field == "format" || field == "version";  // the same in every file
        if (!of_the_format && !set_in(world, field) && !set_in(chunk, field)) std::printf("    no document of this test sets %s\n", name.c_str());
        JAGE_CHECK(of_the_format || set_in(world, field) || set_in(chunk, field));
        if (written(copies[0], field) != written(world, field) || written(copies[1], field) != written(chunk, field)) std::printf("    a copy loses %s\n", name.c_str());
    }
    JAGE_CHECK(j::write(copies[0].scene_json()) == j::write(world.scene_json()) && copies[0].space() == sc::WorldSpace::Geodetic);
    JAGE_CHECK(j::write(copies[1].scene_json()) == j::write(chunk.scene_json()));
}

// Bug: a refused undo lost its step, and a batch whose roll-back failed said nothing of it
JAGE_TEST(document, a_refused_undo_keeps_its_step_and_a_batch_that_does_not_go_back_leaves_the_rest_to_undo) {
    const jage::test::TempDir tmp = temp_dir("refused-undo");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId torn, other;
    {
        sc::Document d;
        torn = d.create("Torn", {}).id;
        other = d.create("Other", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    JAGE_CHECK(p::write_text(p::join(dir, "objects/" + torn.str() + ".json"), "<<<<<<< HEAD\n"));
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && d.lost().size() == 1);
    sc::UndoStack undo(d);
    JAGE_CHECK(undo.apply(sc::cmd_rename(other, "Renamed")).ok);
    const sc::LocalId top = d.create("Top", {}).id;
    JAGE_CHECK(undo.apply(sc::cmd_destroy(top)).ok);
    // code past the commands takes the object's place, so its undo is refused: once it is free the same step goes back
    (void)d.create("Squatter", {}, top);
    const sc::Result refused = undo.undo();
    JAGE_CHECK(!refused.ok && refused.kept && undo.undo_count() == 2 && d.destroy(top) && undo.undo().ok && d.find(top)->name == "Top");
    // an object code past the commands put where the file is: the roll-back of its removal is refused, and what is left stays to undo
    const std::string stale = p::join(dir, "objects/" + other.str() + ".json"), old = read(stale);
    JAGE_CHECK(p::write_text(p::join(dir, "objects/" + torn.str() + ".json"), "{ \"id\": \"" + torn.str() + "\", \"name\": \"Root\", \"children\": [" + old + "] }\n"));
    sc::Document half;
    issues.clear();
    JAGE_CHECK(half.load(dir, issues) && half.entity_count() == 2);
    const sc::LocalId held = half.find(torn) != nullptr && !half.find(torn)->children.empty() ? half.find(torn)->children[0] : other;
    std::printf("    %s under %s, %zu left out\n", held.str().c_str(), torn.str().c_str(), half.unread().size());
    JAGE_CHECK(half.unread().size() == 1 && half.reparent(held, {}, 0));
    sc::UndoStack steps(half);
    const sc::Result back = steps.apply(sc::cmd_batch({sc::cmd_rename(torn, "Half"), sc::cmd_destroy(held), sc::cmd_destroy(sc::LocalId{9999})}));
    std::printf("    %s\n", back.reason.c_str());
    JAGE_CHECK(!back.ok && back.partial && back.reason.find("did not go back") != std::string::npos && steps.undo_count() == 1 && half.find(torn)->name == "Half");
    JAGE_CHECK(!steps.undo().ok && steps.undo_count() == 1);
}

// Bug: an undo that was refused half way kept only the way back of that half, so the step itself could not be undone any more
JAGE_TEST(document, a_step_whose_undo_was_refused_half_way_is_undone_whole_by_the_next_undo) {
    const jage::test::TempDir tmp = temp_dir("half-undo");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId root, child, other;
    std::string stale;
    {
        sc::Document d;
        root = d.create("Root", {}).id;
        child = d.create("Child", {}).id;
        other = d.create("Other", {}).id;
        JAGE_CHECK(d.save(dir, issues));
        stale = read(p::join(dir, "objects/" + child.str() + ".json"));
        JAGE_CHECK(d.reparent(child, root, 0) && d.save(dir, issues) && p::write_text(p::join(dir, "objects/" + child.str() + ".json"), stale));
    }
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && d.unread_object(child, true));
    sc::UndoStack undo(d);
    // the undo of the step moves the child first and renames after it
    JAGE_CHECK(undo.apply(sc::cmd_batch({sc::cmd_rename(other, "Renamed"), sc::cmd_reparent(child, root, 0)})).ok);
    // code past the commands: the child is at the top, where its undo's roll-back may not put it, and the renamed one is gone
    JAGE_CHECK(d.reparent(child, {}, 0) && d.destroy(other));
    const sc::Result half = undo.undo();
    std::printf("    %s\n", half.reason.c_str());
    JAGE_CHECK(!half.ok && half.partial && half.kept && undo.undo_count() == 1 && d.find(child)->parent == root);
    // the obstacles away, the same step goes back whole
    JAGE_CHECK(d.create("Renamed", {}, other).id == other && d.reparent(child, {}, 0));
    d.own_root_files();
    JAGE_CHECK(undo.undo().ok && d.find(other)->name == "Other" && undo.undo_count() == 0);
}

// Bug: a child that got a new id at the load was still named by its old one in its root's file, so the reference led to the other object
JAGE_TEST(document, a_reference_to_a_child_that_gets_a_new_id_follows_it_and_one_to_an_object_of_the_same_root_stays) {
    const jage::test::TempDir tmp = temp_dir("child-refs");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId holder, root, child, far;
    {
        sc::Document d;
        holder = d.create("Holder", {}).id;
        root = d.create("Root", {}).id;
        child = d.create("Child", root).id;
        far = d.create("Far", {}).id;
        d.find(root)->components["Follow"] = obj({{"target", j::Value(child.str())}});
        d.find(far)->components["Follow"] = obj({{"target", j::Value(holder.str())}});
        JAGE_CHECK(d.save(dir, issues));
    }
    // the merge: the child has the id of an object of another file
    const std::string file = p::join(dir, "objects/" + root.str() + ".json");
    std::string text = read(file);
    for (std::size_t at = 0; (at = text.find(child.str(), at)) != std::string::npos;) text.replace(at, child.str().size(), holder.str());
    JAGE_CHECK(p::write_text(file, text));
    sc::Document d;
    issues.clear();
    JAGE_CHECK(d.load(dir, issues) && d.find(root)->children.size() == 1);
    const sc::LocalId now = d.find(root)->children[0];
    const auto names = [&](sc::LocalId id) { return j::write(d.find(id)->components.at("Follow")); };
    std::printf("    %s: %s, %s\n", now.str().c_str(), names(root).c_str(), names(far).c_str());
    JAGE_CHECK(now != holder && names(root).find(now.str()) != std::string::npos && names(root).find(holder.str()) == std::string::npos && names(far).find(holder.str()) != std::string::npos);
}

// Bug: a scene command that destroyed an object whose file had broken said applied, and the next load had the object again
JAGE_TEST(document, the_files_a_save_left_are_named_with_a_link_and_without_a_missing_one) {
    const jage::test::TempDir tmp = temp_dir("kept-files");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::Document d;
    const sc::LocalId whole = d.create("Whole", {}).id, gone = d.create("Gone", {}).id;
    JAGE_CHECK(d.save(dir, issues) && d.load(dir, issues) && d.save(issues) && d.kept_files().empty() && d.kept_text().empty());
    const std::string broken = p::join(dir, "objects/" + gone.str() + ".json");
    JAGE_CHECK(d.destroy(gone) && p::write_text(broken, "{ \"id\": ") && d.save(issues) && p::exists(broken));
    JAGE_CHECK(d.kept_files() == std::vector<std::string>{"objects/" + gone.str() + ".json"} && d.kept_text().find("objects/" + gone.str() + ".json: ") == 0);
    JAGE_CHECK(p::remove_file(broken) && d.save(issues) && d.kept_files().empty() && d.find(whole) != nullptr);

    const jage::test::TempDir link_tmp = temp_dir("kept-link");
    const std::string proj_dir = p::join(link_tmp.path(), "game"), outside = p::join(link_tmp.path(), "outside.json");
    std::string error;
    JAGE_CHECK(sc::Project::create(proj_dir, "demo", error) && p::write_text(outside, "{ \"id\": \"0000000000000099\", \"name\": \"Out\" }\n"));
    sc::Project proj;
    JAGE_CHECK(proj.open(proj_dir, error));
    const std::string objects = p::join(proj_dir, "scenes/main/objects");
    JAGE_CHECK(p::create_directories(objects));
    const std::string link = p::join(objects, "link.json");
    if (!p::create_symlink(outside, link)) { std::printf("    the link's part is skipped: this system makes no file link without a privilege\n"); return; }
    sc::Document ld;
    issues.clear();
    JAGE_CHECK(proj.load_document("main", ld, issues, error) && ld.save(issues) && p::is_link(link));
    JAGE_CHECK(ld.kept_files() == std::vector<std::string>{"objects/link.json"} && ld.kept_text().find("objects/link.json: ") == 0);
    JAGE_CHECK(p::remove_link(link) && ld.save(issues) && ld.kept_files().empty());
}

// Bug: of two files with one id the one read first was the object, and a save removed the other
JAGE_TEST(document, of_two_files_of_one_id_the_one_named_after_it_is_the_object_and_a_save_keeps_both) {
    const jage::test::TempDir tmp = temp_dir("one-id");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId twice, other;
    {
        sc::Document d;
        twice = d.create("Original", {}).id;
        other = d.create("Other", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    const std::string original = p::join(dir, "objects/" + twice.str() + ".json"), copy = p::join(dir, "objects/a.json"), scene_file = p::join(dir, "scene.json");
    const std::string original_text = read(original);
    std::string copy_text = original_text;
    copy_text.replace(copy_text.find("Original"), 8, "Changed");
    j::Value scene;
    j::ParseError e;
    JAGE_CHECK(p::write_text(copy, copy_text) && j::parse(read(scene_file), scene, e));
    j::Array& order = scene.find("objects")->as_array();
    order.insert(order.begin(), j::Value("a"));
    JAGE_CHECK(p::write_text(scene_file, j::write(scene) + "\n"));
    // the second time the original is a conflict: neither is the object, and both stay
    for (const std::string& text : {original_text, "<<<<<<< HEAD\n" + original_text}) {
        JAGE_CHECK(p::write_text(original, text) && p::write_text(scene_file, j::write(scene) + "\n"));
        const bool whole = text == original_text;
        sc::Document d;
        issues.clear();
        JAGE_CHECK(d.load(dir, issues) && d.unread().size() == (whole ? 1u : 2u) && (d.find(twice) != nullptr) == whole && (!whole || d.find(twice)->name == "Original"));
        d.find(other)->name = whole ? "Edited" : "Again";
        JAGE_CHECK(d.save(dir, issues) && read(original) == text && read(copy) == copy_text && read(p::join(dir, "objects/" + other.str() + ".json")).find(whole ? "Edited" : "Again") != std::string::npos);
    }
}

// Bug: a save refused at its second object had already written the first
JAGE_TEST(document, a_refused_save_leaves_every_file_as_it_was) {
    const jage::test::TempDir tmp = temp_dir("refused-save");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId first, copy, last;
    {
        sc::Document d;
        first = d.create("First", {}).id;
        copy = d.create("Copy", {}).id;
        last = d.create("Last", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    const auto file = [&](sc::LocalId id) { return p::join(dir, "objects/" + id.str() + ".json"); };
    // the copy still has the id of the last object, whose own file is away while the document loads and comes back with other content
    JAGE_CHECK(p::write_text(file(copy), read(file(last))));
    const std::string own = read(file(last));
    JAGE_CHECK(own.find("\"Last\"") != std::string::npos && p::write_text(file(last), std::string(own).replace(own.find("\"Last\""), 6, "\"Theirs\"")));
    const std::string scene = p::join(dir, "scene.json"), before[] = {read(file(first)), read(file(copy)), read(file(last)), read(scene)};
    JAGE_CHECK(p::remove_file(file(last)));
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && p::write_text(file(last), before[2]) && d.find(last) != nullptr && d.find(first) != nullptr);
    if (d.find(last) == nullptr || d.find(first) == nullptr) return;
    d.find(first)->name = "Edited";
    (void)d.create("New", {});
    issues.clear();
    JAGE_CHECK(!d.save(dir, issues) && !issues.empty() && issues.back().file == file(last));
    JAGE_CHECK(read(file(first)) == before[0] && read(file(copy)) == before[1] && read(file(last)) == before[2] && read(scene) == before[3]);
    std::vector<p::FileInfo> objects;
    JAGE_CHECK(p::list_directory(p::join(dir, "objects"), objects) && objects.size() == 3);
}

// Bug: a child without an id, or with one that another object has, was left out, and the save wrote its root's file without it
JAGE_TEST(document, a_child_without_an_id_of_its_own_gets_one_and_stays_in_its_place) {
    const jage::test::TempDir tmp = temp_dir("child-ids");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId root;
    {
        sc::Document d;
        root = d.create("Root", {}).id;
        for (const char* name : {"First", "Second", "Third"}) (void)d.create(name, root);
        const sc::LocalId second = d.find(root)->children[1];
        (void)d.create("Below", second);
        d.find(second)->components["Pose"] = obj({{"x", j::Value(3.0)}});
        (void)d.create("Last", {});
        JAGE_CHECK(d.save(dir, issues));
    }
    const std::string file = p::join(dir, "objects/" + root.str() + ".json");
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(read(file), v, e));
    j::Array& children = v.find("children")->as_array();
    children[1].set("id", *children[0].find("id"));
    children[2].erase("id");
    JAGE_CHECK(p::write_text(file, j::write(v) + "\n"));
    for (int round = 0; round < 2; ++round) {
        sc::Document d;
        issues.clear();
        JAGE_CHECK(d.load(dir, issues) && d.entity_count() == 6 && d.unread().empty() && issues.empty() == (round == 1));
        std::vector<std::string> names;
        for (const sc::LocalId id : d.find(root)->children) names.push_back(d.find(id)->name);
        JAGE_CHECK(names == std::vector<std::string>({"First", "Second", "Third"}));
        const sc::Entity* second = d.find_name("Second");
        JAGE_CHECK(second != nullptr && second->components.contains("Pose") && second->children.size() == 1 && d.find(second->children[0])->name == "Below");
        JAGE_CHECK(d.save(dir, issues));
    }
}

// Bug: a value of the wrong type became the type's default at the load, and the next save wrote the default over it
JAGE_TEST(document, a_save_keeps_a_value_its_type_does_not_read_and_undo_puts_it_back) {
    const jage::test::TempDir dir_tmp = temp_dir("raw-value");
    const std::string& dir = dir_tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId lamp, other;
    {
        sc::Document d;
        sc::Entity& e = d.create("Lamp", {});
        lamp = e.id;
        e.components["Light"] = obj({{"intensity", j::Value(std::string("loud"))}, {"shadows", j::Value(false)}});
        other = d.create("Other", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    const std::string file = p::join(dir, "objects/" + lamp.str() + ".json"), text = read(file);
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && issues.size() == 1 && issues[0].component == "Light" && issues[0].field == "intensity" && d.unread().empty());
    d.find(other)->name = "Edited";
    issues.clear();
    JAGE_CHECK(d.save(dir, issues) && read(file) == text);
    // another field of the component: the broken one stays
    const auto light = [&] { return j::write(d.find(lamp)->components.at("Light")); };
    const std::string broken = light();
    const auto intensity = [&] { return *d.find(lamp)->components.at("Light").find("intensity"); };
    const sc::Result shadows = sc::apply(d, sc::cmd_set_property(lamp, "Light", "shadows", j::Value(true)));
    JAGE_CHECK(shadows.ok && intensity().as_string() == "loud" && d.find(lamp)->components.at("Light").find("shadows")->as_bool());
    JAGE_CHECK(sc::apply(d, shadows.inverse).ok && light() == broken);
    // no new wrong value; a right one repairs the component, and undo and redo go both ways
    JAGE_CHECK(!sc::apply(d, sc::cmd_set_property(lamp, "Light", "intensity", j::Value(std::string("quiet")))).ok && !sc::apply(d, sc::cmd_set_property(lamp, "Light", "shadows", j::Value(std::string("no")))).ok && light() == broken);
    const sc::Result repaired = sc::apply(d, sc::cmd_set_property(lamp, "Light", "intensity", j::Value(4.0)));
    JAGE_CHECK(repaired.ok && intensity().as_double() == 4);
    const std::string whole = light();
    // as the undo journal keeps it
    sc::Command undo;
    std::string error;
    JAGE_CHECK(sc::Command::from_json(repaired.inverse.to_json(), undo, error));
    const sc::Result undone = sc::apply(d, undo);
    JAGE_CHECK(undone.ok && light() == broken);
    JAGE_CHECK(sc::apply(d, undone.inverse).ok && light() == whole && sc::apply(d, undo).ok);
    const sc::Result removed = sc::apply(d, sc::cmd_remove_component(lamp, "Light"));
    JAGE_CHECK(removed.ok && !d.find(lamp)->components.contains("Light") && sc::apply(d, removed.inverse).ok && light() == broken);
    d.find(other)->name = "Other";
    JAGE_CHECK(d.save(dir, issues) && read(file) == text);
}

// Bug: a field no loaded code declares was gone with the first save of its object, and nothing said so
JAGE_TEST(document, a_save_keeps_a_field_no_loaded_code_declares) {
    const jage::test::TempDir dir_tmp = temp_dir("unknown-field");
    const std::string& dir = dir_tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId lamp, other;
    {
        sc::Document d;
        sc::Entity& e = d.create("Lamp", {});
        lamp = e.id;
        e.components["Light"] = obj({{"intensity", j::Value(5.0)}, {"flicker", obj({{"rate", j::Value(2.5)}, {"seeds", j::Value(j::Array{j::Value(1), j::Value(2)})}})}, {"shadows", j::Value(false)}});
        other = d.create("Other", {}).id;
        JAGE_CHECK(d.save(dir, issues));
    }
    const std::string file = p::join(dir, "objects/" + lamp.str() + ".json"), text = read(file);
    sc::Document d;
    JAGE_CHECK(d.load(dir, issues) && issues.size() == 1 && issues[0].unknown_field && issues[0].file.ends_with("objects/" + lamp.str() + ".json") && issues[0].entity == "Lamp" && issues[0].component == "Light" && issues[0].field == "flicker");
    d.find(other)->name = "Edited";
    JAGE_CHECK(d.save(dir, issues) && read(file) == text);
    // the object itself: its name, a value of the component, the whole component
    d.find(lamp)->name = "Lantern";
    JAGE_CHECK(d.save(dir, issues));
    std::string renamed = text;
    renamed.replace(renamed.find("\"Lamp\""), 6, "\"Lantern\"");
    JAGE_CHECK(read(file) == renamed);
    const auto light = [&] { return j::write(d.find(lamp)->components.at("Light")); };
    const auto flicker = [&] { const j::Value* f = d.find(lamp)->components.at("Light").find("flicker"); return f != nullptr ? j::write_line(*f) : std::string(); };
    const std::string before = light(), kept = flicker();
    JAGE_CHECK(!kept.empty());
    for (const sc::Command& c : {sc::cmd_set_property(lamp, "Light", "intensity", j::Value(4.0)), sc::cmd_set_component(lamp, "Light", obj({{"intensity", j::Value(3.0)}}))}) {
        const sc::Result set = sc::apply(d, c);
        JAGE_CHECK(set.ok && light() != before && flicker() == kept);
        const std::string after = light();
        const sc::Result undone = sc::apply(d, set.inverse);
        JAGE_CHECK(undone.ok && light() == before && sc::apply(d, undone.inverse).ok && light() == after && sc::apply(d, set.inverse).ok);
    }
    issues.clear();
    d.validate(issues);
    JAGE_CHECK(issues.size() == 1 && issues[0].unknown_field && issues[0].field == "flicker");
    // another component without the field gets none, and one that is taken away takes it along
    JAGE_CHECK(sc::apply(d, sc::cmd_set_component(other, "Light", obj({{"intensity", j::Value(1.0)}}))).ok && d.find(other)->components.at("Light").find("flicker") == nullptr);
    JAGE_CHECK(sc::apply(d, sc::cmd_remove_component(lamp, "Light")).ok && sc::apply(d, sc::cmd_set_component(lamp, "Light", obj({}))).ok && flicker().empty());
}

JAGE_TEST(document, a_singleton_an_override_and_an_unpack_keep_a_field_no_loaded_code_declares) {
    const auto parse = [](std::string_view text) { j::Value v; j::ParseError e; JAGE_CHECK(j::parse(text, v, e)); return v; };
    const jage::test::TempDir dir = temp_dir("unknown-places");
    std::vector<sc::Issue> issues;
    sc::Document prefab;
    prefab.set_prefab(true);
    sc::Entity& base = prefab.create("Base", {});
    base.components["Ladder"] = parse(R"({"rungs": [{"height": 1}]})");
    base.components["Light"] = parse(R"({"intensity": 1})");
    const sc::PrefabLoader load = [&](std::string_view) { return &prefab; };
    sc::LocalId id;
    {
        sc::Document d;
        d.singletons()["Ladder"] = parse(R"({"top": {"height": 1, "grip": 2}, "colour": "red"})");
        sc::Entity& e = d.create("One", {});
        id = e.id;
        e.prefab = std::make_unique<sc::PrefabInstance>();
        e.prefab->path = "prefabs/base";
        e.prefab->overrides = {{"Ladder/rungs", parse(R"([{"height": 1, "grip": 5}, {"height": 2, "grip": 6}])")}, {"Light/glow", j::Value(0.5)}};
        JAGE_CHECK(d.save(dir.path(), issues));
    }
    sc::Document d;
    JAGE_CHECK(d.load(dir.path(), issues) && issues.size() == 2);
    for (const sc::Issue& i : issues) JAGE_CHECK(i.unknown_field && i.component == "Ladder" && i.file.ends_with("scene.json") && (i.field == "colour" || i.field == "top.grip"));
    const sc::Result set = sc::apply(d, sc::cmd_set_singleton("Ladder", parse(R"({"top": {"height": 3}})")));
    const j::Value& one = d.singletons().at("Ladder");
    JAGE_CHECK(set.ok && one.find("colour") != nullptr && one.find("top")->find("grip") != nullptr && one.find("top")->find("height")->as_int() == 3);
    // the first rung goes and the second one keeps its own
    JAGE_CHECK(sc::apply(d, sc::cmd_set_override(id, "Ladder/rungs", parse(R"([{"height": 2}])"))).ok);
    const auto rungs = [&] { return j::write_line(d.find(id)->prefab->overrides.front().value); };
    JAGE_CHECK(rungs().find("6") != std::string::npos && rungs().find("5") == std::string::npos);
    issues.clear();
    sc::Document expanded;
    JAGE_CHECK(sc::expand_prefabs(d, load, expanded, issues) && issues.size() == 1 && issues[0].unknown_field && issues[0].component == "Light" && issues[0].field == "glow" && issues[0].file.ends_with("objects/" + id.str() + ".json"));
    for (const bool complete : {false, true}) {
        issues.clear();
        sc::Document out;
        JAGE_CHECK(sc::unpack_prefab_instance(d, id, load, complete, out, issues) && out.find(id) != nullptr);
        if (out.find(id) == nullptr) return;
        const auto& parts = out.find(id)->components;
        JAGE_CHECK(parts.at("Light").find("glow") != nullptr && parts.at("Light").find("glow")->as_double() == 0.5 && parts.at("Ladder").find("rungs")->as_array()[0].find("grip")->as_int() == 6);
    }
    // an override into a struct that no code declares and the prefab's file does not hold makes that struct
    d.find(id)->prefab->overrides.push_back({"Ladder/gear.size", j::Value(4)});
    issues.clear();
    sc::Document geared;
    JAGE_CHECK(sc::expand_prefabs(d, load, geared, issues) && std::ranges::all_of(issues, &sc::Issue::unknown_field) && std::ranges::any_of(issues, [](const sc::Issue& i) { return i.field == "gear.size"; }));
    bool made = false;
    for (const sc::LocalId at : geared.all())
        if (const auto c = geared.find(at)->components.find("Ladder"); c != geared.find(at)->components.end())
            if (const j::Value* gear = c->second.find("gear")) made = made || (gear->find("size") != nullptr && gear->find("size")->as_int() == 4);
    JAGE_CHECK(made);
    // a number in such a path names a place in a list: no object is made where a list belongs
    for (const char* const place : {"Ladder/pair.1", "Ladder/pair.1.size", "Ladder/gear.0"}) {
        d.find(id)->prefab->overrides.push_back({place, j::Value(7)});
        issues.clear();
        sc::Document listed;
        (void)sc::expand_prefabs(d, load, listed, issues);
        JAGE_CHECK(std::ranges::any_of(issues, [](const sc::Issue& i) { return !i.unknown_field && i.message.find("does not resolve") != std::string::npos; }));
        for (const sc::LocalId at : listed.all())
            if (const auto c = listed.find(at)->components.find("Ladder"); c != listed.find(at)->components.end())
                JAGE_CHECK(c->second.find("pair") == nullptr && (c->second.find("gear") == nullptr || c->second.find("gear")->find("0") == nullptr));
        d.find(id)->prefab->overrides.pop_back();
    }
    // a component with a value of the wrong type keeps its text, and a struct set as a whole keeps what its type does not declare
    const sc::LocalId half = d.create("Half", {}).id;
    d.find(half)->components["Ladder"] = parse(R"({"rungs": "none", "top": {"height": 1, "grip": 2}})");
    const sc::Result top = sc::apply(d, sc::cmd_set_property(half, "Ladder", "top", parse(R"({"height": 3})")));
    const j::Value* const held = d.find(half)->components.at("Ladder").find("top");
    JAGE_CHECK(top.ok && held != nullptr && held->find("grip") != nullptr && held->find("height") != nullptr && held->find("height")->as_int() == 3);
    JAGE_CHECK(sc::apply(d, top.inverse).ok && j::write_line(d.find(half)->components.at("Ladder")) == j::write_line(parse(R"({"rungs": "none", "top": {"height": 1, "grip": 2}})")));
    // a component the prefab does not have stays an error
    d.find(id)->prefab->overrides.push_back({"Pose/lean", j::Value(1)});
    issues.clear();
    sc::Document out;
    JAGE_CHECK(!sc::unpack_prefab_instance(d, id, load, false, out, issues) && std::ranges::any_of(issues, [](const sc::Issue& i) { return !i.unknown_field && i.message.find("does not resolve") != std::string::npos; }));
}

JAGE_TEST(document, thousands_of_unknown_fields_are_one_issue_a_field_and_a_line_for_the_rest) {
    std::vector<sc::Issue> issues;
    const auto add = [&](std::uint64_t stable, const std::string& field, bool unknown) {
        sc::Issue i = sc::object_issue(stable, sc::Issue{"objects/" + std::to_string(stable) + ".json", "Rock " + std::to_string(stable), "Light", field, "", "text"});
        i.unknown_field = unknown;
        issues.push_back(std::move(i));
    };
    add(1, "intensity", false);
    for (std::uint64_t n = 1; n <= 10'000; ++n) for (int place = 0; place < 2; ++place) add(n, "rays[" + std::to_string(place) + "].tint", true);
    for (int n = 0; n < 30; ++n) add(7, "field" + std::to_string(n), true);
    const std::vector<sc::Issue> out = sc::take_unknown_fields(issues);
    JAGE_CHECK(issues.size() == 1 && issues[0].field == "intensity" && out.size() == 21);
    if (out.size() != 21) return;
    JAGE_CHECK(out[0].entity == "Rock 1" && out[0].field == "rays[0].tint" && out[0].message == "text; on this and 9999 more objects" && out[1].message == "text" && out[20].message.ends_with("and 10 more such fields"));
}

JAGE_TEST(commands, typed_commands_have_inverses_batches_are_atomic_and_undo_is_refused_when_stale) {
    sc::Document d;
    sc::UndoStack undo(d);
    sc::Result r = undo.apply(sc::cmd_create("Root", {}));
    JAGE_CHECK(r.ok && r.created.valid());
    const sc::LocalId root = r.created;
    r = undo.apply(sc::cmd_create("Child", root));
    const sc::LocalId child = r.created;
    JAGE_CHECK(undo.apply(sc::cmd_set_component(child, "Pose", obj({{"x", j::Value(4.0)}}))).ok);
    JAGE_CHECK(d.find(child)->components.at("Pose").find("scale")->as_double() == 1.0);  // defaults filled through the schema
    JAGE_CHECK(!undo.apply(sc::cmd_set_component(child, "Nope", j::Value())).ok);
    JAGE_CHECK(!undo.apply(sc::cmd_set_property(child, "Pose", "x", j::Value("text"))).ok);  // type checked
    JAGE_CHECK(undo.apply(sc::cmd_set_property(child, "Pose", "x", j::Value(5.0))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_set_property(child, "Pose", "x", j::Value(6.0)), true).ok);  // merged drag
    JAGE_CHECK(undo.undo_count() == 4);
    JAGE_CHECK(undo.undo().ok && d.find(child)->components.at("Pose").find("x")->as_double() == 4.0);  // one undo for both drag steps
    JAGE_CHECK(undo.redo().ok && d.find(child)->components.at("Pose").find("x")->as_double() == 6.0);
    JAGE_CHECK(undo.apply(sc::cmd_rename(child, "Kid")).ok && d.find(child)->name == "Kid");
    // destroy a subtree and undo recreates it with the same ids and stable ids
    const std::uint64_t stable = d.find(child)->stable;
    JAGE_CHECK(undo.apply(sc::cmd_destroy(root)).ok && d.entity_count() == 0);
    JAGE_CHECK(undo.undo().ok && d.entity_count() == 2 && d.find(child) != nullptr && d.find(child)->stable == stable && d.find(child)->name == "Kid" && d.find(child)->parent == root);
    // reparent with position and cycle refusal
    r = undo.apply(sc::cmd_create("Second", {}));
    const sc::LocalId second = r.created;
    JAGE_CHECK(undo.apply(sc::cmd_reparent(child, second, 0)).ok && d.find(second)->children.size() == 1 && d.find(root)->children.empty());
    JAGE_CHECK(!undo.apply(sc::cmd_reparent(second, child, 0)).ok);
    JAGE_CHECK(undo.undo().ok && d.find(root)->children.size() == 1);
    // a batch is atomic: the second member fails, the first is rolled back
    const std::size_t before = d.entity_count();
    r = undo.apply(sc::cmd_batch({sc::cmd_create("A", {}), sc::cmd_rename(sc::LocalId{999}, "nope")}));
    JAGE_CHECK(!r.ok && r.reason.find("member 1") != std::string::npos && d.entity_count() == before);
    r = undo.apply(sc::cmd_batch({sc::cmd_create("A", {}), sc::cmd_set_singleton("Environment", obj({{"sun", j::Value(1.0)}}))}));
    JAGE_CHECK(r.ok && d.singletons().contains("Environment") && d.entity_count() == before + 1);
    JAGE_CHECK(undo.undo().ok && !d.singletons().contains("Environment") && d.entity_count() == before);
    // stale undo: the inverse no longer applies after a later edit removed its target
    JAGE_CHECK(undo.apply(sc::cmd_set_component(root, "Light", obj({{"intensity", j::Value(2.0)}}))).ok);
    JAGE_CHECK(sc::apply(d, sc::cmd_destroy(root)).ok);  // an edit outside the stack (another user)
    r = undo.undo();
    JAGE_CHECK(!r.ok && r.reason.find("refused") != std::string::npos);
    // commands round-trip through JSON
    const sc::Command c = sc::cmd_set_property(child, "Pose", "y", j::Value(7.5));
    sc::Command back;
    std::string error;
    JAGE_CHECK(sc::Command::from_json(c.to_json(), back, error) && back.type == c.type && back.target == c.target && back.name == c.name && back.payload.as_double() == 7.5);
}

// Bug: a nested or mid-step batch rollback that is refused half way must keep its remaining inverses in order.
JAGE_TEST(commands, a_batch_whose_rollback_fails_half_way_keeps_its_remaining_inverse_in_order) {
    const jage::test::TempDir tmp = temp_dir("batch-half-rollback");
    const std::string& dir = tmp.path();
    std::vector<sc::Issue> issues;
    sc::LocalId root, child, first, second;
    std::string stale;
    {
        sc::Document d;
        root = d.create("Root", {}).id;
        child = d.create("Child", {}).id;
        first = d.create("First", {}).id;
        second = d.create("Second", {}).id;
        JAGE_CHECK(d.save(dir, issues));
        stale = read(p::join(dir, "objects/" + child.str() + ".json"));
        JAGE_CHECK(d.reparent(child, root, 0) && d.save(dir, issues) && p::write_text(p::join(dir, "objects/" + child.str() + ".json"), stale));
    }
    // nested batch: the inner member fails half way and the outer keeps both the inner and its own earlier inverses
    {
        sc::Document d;
        issues.clear();
        JAGE_CHECK(d.load(dir, issues) && d.unread_object(child, true) && d.reparent(child, {}, 0));
        sc::UndoStack undo(d);
        const sc::Command nested = sc::cmd_batch({sc::cmd_rename(first, "First2"), sc::cmd_batch({sc::cmd_reparent(child, root, 0), sc::cmd_destroy(sc::LocalId{9999})})});
        const sc::Result r = undo.apply(nested);
        JAGE_CHECK(!r.ok && r.partial && undo.undo_count() == 1 && d.find(first)->name == "First2" && d.find(child)->parent == root);
        JAGE_CHECK(d.reparent(child, {}, 0));
        d.own_root_files();
        JAGE_CHECK(d.reparent(child, root, 0));
        JAGE_CHECK(undo.undo().ok && d.find(first)->name == "First" && !d.find(child)->parent.valid() && undo.undo_count() == 0);
    }
    // flat batch: a later member rolls back, an earlier rollback is refused, and the rest before it stays to undo
    {
        sc::Document d;
        issues.clear();
        JAGE_CHECK(d.load(dir, issues) && d.unread_object(child, true) && d.reparent(child, {}, 0));
        sc::UndoStack undo(d);
        const sc::Command flat = sc::cmd_batch({sc::cmd_rename(first, "First2"), sc::cmd_reparent(child, root, 0), sc::cmd_rename(second, "Second2"), sc::cmd_destroy(sc::LocalId{9999})});
        const sc::Result r = undo.apply(flat);
        JAGE_CHECK(!r.ok && r.partial && undo.undo_count() == 1 && d.find(second)->name == "Second" && d.find(first)->name == "First2" && d.find(child)->parent == root);
        JAGE_CHECK(d.reparent(child, {}, 0));
        d.own_root_files();
        JAGE_CHECK(d.reparent(child, root, 0));
        JAGE_CHECK(undo.undo().ok && d.find(first)->name == "First" && d.find(second)->name == "Second" && !d.find(child)->parent.valid() && undo.undo_count() == 0);
    }
}


// Bug: a component value a command gave without "$v" was read as the first version's and migrated; a document's and an old journal's still is.
JAGE_TEST(commands, a_given_value_without_a_version_is_current_and_a_held_one_is_the_first) {
    const jage::test::TempDir dir("scene-given-version");
    const std::string journal = dir.child("journal.log"), old_journal = dir.child("old.log");
    sc::Document d;
    d.set_name("given");
    sc::UndoStack undo(d);
    undo.set_journal(journal);
    const sc::LocalId id = undo.apply(sc::cmd_create("A", {})).created;
    const auto level_of = [&](const sc::Document& of) { return of.find(id)->components.at("Gauge").find("level")->as_double(); };
    const auto level = [&] { return level_of(d); };
    JAGE_CHECK(undo.apply(sc::cmd_set_component(id, "Gauge", j::Value())).ok && level() == 3);
    const sc::Result given = undo.apply(sc::cmd_set_component(id, "Gauge", obj({{"level", j::Value(60.0)}})));
    JAGE_CHECK(given.ok && level() == 60 && given.resolved.payload.find("$v") != nullptr && given.resolved.payload.find("$v")->as_int() == 2);
    JAGE_CHECK(undo.undo().ok && level() == 3 && undo.redo().ok && level() == 60);
    sc::Document again;
    again.set_name("given");
    std::size_t applied = 0;
    std::string error;
    JAGE_CHECK(sc::replay_journal(again, journal, applied, error) && level_of(again) == 60 && again.content_hash() == d.content_hash());
    // a value that names its version climbs the ladder
    JAGE_CHECK(undo.apply(sc::cmd_set_component(id, "Gauge", obj({{"$v", j::Value(1)}, {"level", j::Value(2.0)}}))).ok && level() == 16);
    // a value the document holds without one is of the first version: an undo puts back its text, a command that hands it on migrates it
    const j::Value held = obj({{"level", j::Value(4.0)}});
    d.find(id)->components["Gauge"] = held;
    JAGE_CHECK(undo.apply(sc::cmd_set_component(id, "Gauge", obj({{"level", j::Value(5.0)}}))).ok && level() == 5 && undo.undo().ok && j::write(d.find(id)->components.at("Gauge")) == j::write(held));
    JAGE_CHECK(undo.apply(sc::cmd_put_component(id, "Gauge", held)).ok && level() == 32);
    // one that does not read is brought to the current version before a field of it is set
    d.find(id)->components["Gauge"] = obj({{"level", j::Value(4.0)}, {"limit", j::Value("loud")}});
    JAGE_CHECK(undo.apply(sc::cmd_set_property(id, "Gauge", "level", j::Value(7.0))).ok && level() == 7);
    JAGE_CHECK(undo.apply(sc::cmd_set_property(id, "Gauge", "limit", j::Value(9.0))).ok && level() == 7);
    d.singletons()["Gauge"] = held;
    JAGE_CHECK(undo.apply(sc::cmd_set_singleton("Gauge", obj({{"level", j::Value(5.0)}}))).ok && d.singletons().at("Gauge").find("$v")->as_int() == 2);
    JAGE_CHECK(undo.undo().ok && j::write(d.singletons().at("Gauge")) == j::write(held));
    // a journal from before the type changed
    const std::string entries = j::write(sc::cmd_create("A", {}, 0xFFFFFFFFu, id).to_json()) + "\n---\n" + j::write(sc::cmd_set_component(id, "Gauge", held).to_json()) + "\n---\n";
    JAGE_CHECK(p::write_text(old_journal, entries));
    sc::Document old;
    JAGE_CHECK(sc::replay_journal(old, old_journal, applied, error) && applied == 2 && level_of(old) == 32);
}

// Bug: a script build raised a type's version under the undo history, and an undo then read the old values as ones of the new version.
JAGE_TEST(commands, an_undo_and_a_redo_across_a_types_new_version_give_back_what_the_document_held) {
    namespace s = jage::schema;
    const auto build = [](std::uint32_t version) { s::Type t = *s::find_type("Gauge"); t.version = version; return s::register_type(std::move(t)); };
    struct Back { decltype(build)& again; ~Back() { (void)again(2); } } back{build};
    const jage::test::TempDir dir("scene-type-version");
    const std::string journal = dir.child("journal.log");
    sc::Document d;
    d.set_name("given");
    sc::UndoStack undo(d);
    undo.set_journal(journal);
    const auto level_of = [](const j::Value& held) {
        Gauge g;
        std::vector<s::Issue> issues;
        JAGE_CHECK(s::from_json(*s::find_type("Gauge"), held, &g, issues));
        return g.level;
    };
    JAGE_CHECK(build(1) && s::find_type("Gauge")->version == 1);
    const sc::LocalId id = undo.apply(sc::cmd_create("A", {})).created;
    const auto level = [&] { return level_of(d.find(id)->components.at("Gauge")); };
    std::vector<std::uint64_t> was{d.content_hash()};
    const auto step = [&](const sc::Command& c) { JAGE_CHECK(undo.apply(c).ok); was.push_back(d.content_hash()); };
    step(sc::cmd_set_component(id, "Gauge", obj({{"level", j::Value(3.0)}})));
    step(sc::cmd_set_property(id, "Gauge", "level", j::Value(4.0)));
    step(sc::cmd_set_property(id, "Gauge", "level", j::Value(5.0)));
    step(sc::cmd_set_singleton("Gauge", obj({{"level", j::Value(6.0)}})));
    step(sc::cmd_set_singleton("Gauge", obj({{"level", j::Value(7.0)}})));
    step(sc::cmd_remove_component(id, "Gauge"));
    step(sc::cmd_destroy(id));
    JAGE_CHECK(build(2) && s::find_type("Gauge")->version == 2);
    const std::size_t steps = was.size() - 1;
    for (std::size_t i = steps; i-- > 0;) {
        JAGE_CHECK(undo.undo().ok && d.content_hash() == was[i]);
        if (i == 5) JAGE_CHECK(level() == 40 && level_of(d.singletons().at("Gauge")) == 56);
        if (i == 4) JAGE_CHECK(level_of(d.singletons().at("Gauge")) == 48);
        if (i == 2) JAGE_CHECK(level() == 32);
    }
    for (std::size_t i = 1; i <= steps; ++i) JAGE_CHECK(undo.redo().ok && d.content_hash() == was[i]);
    // an edit of today goes on top and leaves the older steps as they were
    for (std::size_t i = steps; i-- > 3;) JAGE_CHECK(undo.undo().ok);
    JAGE_CHECK(level() == 40 && undo.apply(sc::cmd_set_property(id, "Gauge", "limit", j::Value(9.0))).ok && level() == 40);
    JAGE_CHECK(undo.undo().ok && d.content_hash() == was[3] && undo.undo().ok && d.content_hash() == was[2] && level() == 32);
    // what a command recorded means the same when it is applied again, and so does the journal
    sc::Document again;
    again.set_name("given");
    std::size_t applied = 0;
    std::string error;
    JAGE_CHECK(build(1));
    sc::Document old;
    sc::UndoStack first(old);
    first.set_journal(dir.child("old.log"));
    const sc::LocalId a = first.apply(sc::cmd_create("A", {})).created;
    const sc::Command given = first.apply(sc::cmd_set_component(a, "Gauge", obj({{"level", j::Value(3.0)}}))).resolved;
    JAGE_CHECK(first.apply(sc::cmd_set_property(a, "Gauge", "level", j::Value(5.0)), true).ok);
    JAGE_CHECK(build(2));
    JAGE_CHECK(sc::replay_journal(again, dir.child("old.log"), applied, error) && applied == 3 && level_of(again.find(a)->components.at("Gauge")) == 40);
    // a drag that goes on over the build is one step still, and its undo gives the value from before it
    JAGE_CHECK(first.apply(sc::cmd_set_property(a, "Gauge", "level", j::Value(100.0)), true).ok && first.undo_count() == 3);
    JAGE_CHECK(level_of(old.find(a)->components.at("Gauge")) == 100 && first.undo().ok && level_of(old.find(a)->components.at("Gauge")) == 24);
    JAGE_CHECK(sc::apply(old, given).ok && level_of(old.find(a)->components.at("Gauge")) == 24);
}

// A gizmo drag over several entities: batches of SetProperty on the same targets and fields fold into one step; another shape starts a new one.
JAGE_TEST(commands, merged_batches_of_the_same_fields_are_one_undo_step) {
    sc::Document d;
    sc::UndoStack undo(d);
    const sc::LocalId a = undo.apply(sc::cmd_create("A", {})).created, b = undo.apply(sc::cmd_create("B", {})).created;
    JAGE_CHECK(undo.apply(sc::cmd_set_component(a, "Pose", obj({{"x", j::Value(1.0)}}))).ok && undo.apply(sc::cmd_set_component(b, "Pose", obj({{"x", j::Value(2.0)}}))).ok);
    const auto both = [&](double x) { std::vector<sc::Command> c; c.push_back(sc::cmd_set_property(a, "Pose", "x", j::Value(x))); c.push_back(sc::cmd_set_property(b, "Pose", "x", j::Value(x + 1))); return sc::cmd_batch(std::move(c)); };
    const std::size_t steps = undo.undo_count();
    JAGE_CHECK(undo.apply(both(3), true).ok && undo.apply(both(4), true).ok && undo.apply(both(5), true).ok);
    JAGE_CHECK(undo.undo_count() == steps + 1);
    JAGE_CHECK(undo.apply(sc::cmd_batch({sc::cmd_set_property(a, "Pose", "x", j::Value(9.0))}), true).ok && undo.undo_count() == steps + 2);  // another shape
    JAGE_CHECK(undo.undo().ok && undo.undo().ok && d.find(a)->components.at("Pose").find("x")->as_double() == 1.0 && d.find(b)->components.at("Pose").find("x")->as_double() == 2.0);
    // a part that sets a component whole folds with one that does so again, not with one that sets a field of it
    const auto whole = [&](double x) { return sc::cmd_batch({sc::cmd_set_property(a, "Pose", "x", j::Value(x)), sc::cmd_set_component(b, "Pose", obj({{"x", j::Value(x)}, {"y", j::Value(x)}}))}); };
    JAGE_CHECK(!undo.newest_sets_whole(b, "Pose") && undo.apply(whole(6), true).ok && undo.apply(whole(7), true).ok && undo.undo_count() == steps + 1);
    JAGE_CHECK(undo.newest_sets_whole(b, "Pose") && !undo.newest_sets_whole(a, "Pose"));
    JAGE_CHECK(undo.apply(both(8), true).ok && undo.undo_count() == steps + 2 && undo.undo().ok);
    JAGE_CHECK(undo.undo().ok && d.find(a)->components.at("Pose").find("x")->as_double() == 1.0 && d.find(b)->components.at("Pose").find("x")->as_double() == 2.0 && d.find(b)->components.at("Pose").find("y")->as_double() == 0.0);
}
namespace {
struct Heavy final : sc::UndoEffect {
    bool undo(std::string&) override { return true; }
    bool redo(std::string&) override { return true; }
    std::size_t bytes() const noexcept override { return std::size_t{20} << 20; }
};
}  // namespace

namespace {
// A leading effect that writes down each turn and can take the one after it into itself.
struct Lead final : sc::UndoEffect {
    std::string name;
    std::vector<std::string>* turns;
    Lead(std::string n, std::vector<std::string>* log) : name(std::move(n)), turns(log) {}
    bool undo(std::string&) override { turns->push_back("undo " + name); return true; }
    bool redo(std::string&) override { turns->push_back("redo " + name); return true; }
    bool leads() const noexcept override { return true; }
    std::size_t bytes() const noexcept override { return 1000; }
};
}  // namespace

// Before a join an older leading effect may take a newer one into itself: the joined step then has one effect, and the history counts one.
JAGE_TEST(commands, a_join_leaves_one_effect_where_an_older_one_took_the_newer_into_itself) {
    sc::Document d;
    sc::UndoStack undo(d);
    std::vector<std::string> turns;
    const sc::LocalId a = undo.apply(sc::cmd_create("A", {})).created;
    const auto step = [&](const char* name) { return undo.apply(sc::cmd_rename(a, name), false, std::make_shared<Lead>(name, &turns)).ok; };
    JAGE_CHECK(step("one") && step("two") && undo.apply(sc::cmd_rename(a, "between")).ok && step("three") && step("other"));
    const std::shared_ptr<sc::UndoEffect> first = undo.next_lead(false, 4);
    const std::size_t bytes = undo.undo_bytes();
    const std::uint64_t changed = undo.step_changed(false, 4);
    std::vector<std::string> asked;
    undo.absorb_leads(5, [&](sc::UndoEffect& older, sc::UndoEffect& newer) {
        asked.push_back(static_cast<Lead&>(older).name + "<" + static_cast<Lead&>(newer).name);
        return static_cast<Lead&>(newer).name != "other";
    });
    // each newer one is offered to the last that stayed, in the order they were made
    JAGE_CHECK((asked == std::vector<std::string>{"one<two", "one<three", "one<other"}) && undo.undo_count() == 6 && undo.undo_bytes() == bytes - 2000 && undo.step_changed(false, 4) > changed);
    JAGE_CHECK(undo.next_lead(false, 4) == first && undo.next_lead(false, 3) == nullptr && undo.next_lead(false, 1) == nullptr && undo.next_lead(false, 0) != nullptr);
    undo.absorb_leads(2, [&](sc::UndoEffect&, sc::UndoEffect&) { asked.emplace_back("again"); return true; });  // one lead among them: nobody to ask
    undo.absorb_leads(9, [&](sc::UndoEffect&, sc::UndoEffect&) { asked.emplace_back("again"); return true; });  // more steps than there are
    JAGE_CHECK(asked.size() == 3);
    // all four absorbed into one: the join has that effect itself, no group around it
    undo.absorb_leads(5, [](sc::UndoEffect&, sc::UndoEffect&) { return true; });
    undo.join(5);
    JAGE_CHECK(undo.undo_count() == 2 && undo.next_lead(false) == first && undo.undo().ok && d.find(a)->name == "A" && (turns == std::vector<std::string>{"undo one"}));
    JAGE_CHECK(undo.redo().ok && d.find(a)->name == "other" && turns.back() == "redo one" && turns.size() == 2);
}

// A step counts the JSON of its command and inverse and what its effect reports; the stack drops none by itself, its owner takes the oldest.
JAGE_TEST(commands, steps_count_their_bytes_and_the_owner_takes_the_oldest) {
    sc::Document d;
    sc::UndoStack undo(d);
    const sc::LocalId a = undo.apply(sc::cmd_create("A", {})).created;
    const std::size_t small = undo.undo_bytes();
    JAGE_CHECK(small > 0 && small < 4096 && undo.redo_bytes() == 0);
    const std::size_t mib = std::size_t{1} << 20;
    const auto name = [&](int i) { return std::string(mib, static_cast<char>('a' + i % 26)); };
    // each rename keeps the new name in its command and the old one in its inverse: 2 MiB a step from the second on
    for (int i = 0; i < 40; ++i) JAGE_CHECK(undo.apply(sc::cmd_rename(a, name(i))).ok);
    JAGE_CHECK(undo.undo_count() == 41 && undo.undo_bytes() >= 79 * mib && undo.undo_bytes() <= 80 * mib);
    for (int i = 0; i < 21; ++i) undo.drop_oldest();
    JAGE_CHECK(undo.undo_count() == 20 && undo.dropped() == 21 && undo.steps_made() == 41 && undo.undo_bytes() >= 40 * mib && undo.undo_bytes() <= 41 * mib);
    // an undo moves its bytes to the redo list, a new step ends that list
    const std::size_t before = undo.undo_bytes();
    JAGE_CHECK(undo.undo().ok && undo.undo().ok && undo.redo_bytes() >= 4 * mib && undo.undo_bytes() + undo.redo_bytes() <= before + 4096);
    JAGE_CHECK(undo.redo().ok && undo.redo_bytes() >= 2 * mib && undo.redo_bytes() < 3 * mib);
    JAGE_CHECK(undo.apply(sc::cmd_rename(a, "B")).ok && undo.redo_bytes() == 0 && undo.redo_count() == 0);
    // a step that keeps a file counts it
    const std::size_t plain = undo.undo_bytes();
    JAGE_CHECK(undo.apply(sc::cmd_batch({}), false, std::make_shared<Heavy>()).ok && undo.undo_bytes() >= plain + 20 * mib && undo.undo().ok && undo.undo_bytes() == plain);
    // what is left goes back to where the oldest kept step began
    while (undo.undo_count() != 0) JAGE_CHECK(undo.undo().ok);
    JAGE_CHECK(d.find(a)->name == name(19) && undo.undo_bytes() == 0);
    undo.drop_oldest();
    JAGE_CHECK(undo.dropped() == 21);
    undo.clear();
    JAGE_CHECK(undo.undo_bytes() == 0 && undo.redo_bytes() == 0);
}

namespace {
struct FilesAhead final : sc::UndoEffect {
    FilesAhead(std::string_view n, std::string& l) : name(n), log(l) {}
    void say(std::string_view what) { log += name + std::string(what) + " "; }
    bool undo(std::string&) override { say("-undo"); return true; }
    bool redo(std::string&) override { say("-redo"); return true; }
    bool leads() const noexcept override { return true; }
    Ahead ahead() const noexcept override { return can; }
    void start_ahead(bool, std::function<void(bool)> ready) override { say("-ahead"); ready(!fails); }
    void end_ahead(bool) override { say("-end"); }
    std::string name;
    std::string& log;
    Ahead can = Ahead::Able;
    bool fails = false;
};
}  // namespace

// The files of joined steps go ahead one after another in the order the step turns; one that fails puts the ones before it back.
JAGE_TEST(commands, the_files_of_a_joined_step_go_ahead_in_its_order_or_not_at_all) {
    sc::Document d;
    sc::UndoStack undo(d);
    std::string log;
    const auto a = std::make_shared<FilesAhead>("a", log), b = std::make_shared<FilesAhead>("b", log);
    const sc::LocalId id = undo.apply(sc::cmd_create("A", {})).created;
    JAGE_CHECK(undo.apply(sc::cmd_rename(id, "B"), false, a).ok && undo.apply(sc::cmd_rename(id, "C"), false, b).ok);
    undo.join(2);
    bool turned = false;
    const auto begin = [&](bool redo) {
        log.clear();
        turned = false;
        return undo.next_lead(redo)->begin(redo, [&, redo] { turned = (redo ? undo.redo() : undo.undo()).ok; });
    };
    JAGE_CHECK(!begin(false) && log.empty());  // none of them is long enough for it
    a->can = sc::UndoEffect::Ahead::Wanted;
    JAGE_CHECK(begin(false) && turned && log == "b-ahead a-ahead b-undo a-undo a-end b-end " && d.find(id)->name == "A");
    JAGE_CHECK(begin(true) && turned && log == "a-ahead b-ahead a-redo b-redo b-end a-end " && d.find(id)->name == "C");
    a->fails = true;
    JAGE_CHECK(begin(false) && !turned && log == "b-ahead a-ahead b-end " && d.find(id)->name == "C" && undo.undo_count() == 2);
    b->can = sc::UndoEffect::Ahead::Never;
    JAGE_CHECK(!begin(false) && log.empty());
}

// A save of a copy: edits made while it is written stay in the journal, on top of the saved files; after a failed one every edit does.
JAGE_TEST(journal, a_save_of_a_copy_keeps_the_edits_made_meanwhile) {
    const jage::test::TempDir dir("scene-journal-copy");
    const std::string journal = dir.child("journal.log"), saved = dir.child("saved");
    sc::Document d;
    d.set_name("copy");
    sc::UndoStack undo(d);
    undo.set_journal(journal);
    std::vector<sc::Issue> issues;
    std::string error;
    std::size_t applied = 0;
    JAGE_CHECK(undo.apply(sc::cmd_create("Before", {})).ok);
    undo.begin_save();
    JAGE_CHECK(undo.apply(sc::cmd_create("Lost save", {})).ok);
    undo.end_save(false);
    sc::Document all;
    all.set_name("copy");
    JAGE_CHECK(sc::replay_journal(all, journal, applied, error) && applied == 2 && all.content_hash() == d.content_hash());
    undo.begin_save();
    JAGE_CHECK(d.save(saved, issues) && undo.apply(sc::cmd_create("Meanwhile", {})).ok);
    undo.end_save(true);
    JAGE_CHECK(undo.apply(sc::cmd_create("After", {})).ok);
    sc::Document rest;
    JAGE_CHECK(rest.load(saved, issues) && sc::replay_journal(rest, journal, applied, error) && applied == 2 && rest.content_hash() == d.content_hash());
    // a journal that is full takes nothing more; the edits during the save that empties it are in the next one
    const sc::LocalId big = undo.apply(sc::cmd_create("Big", {})).created;
    sc::Command note = sc::cmd_set_component(big, "Note", obj({{"text", j::Value(std::string(65u << 20, 'x'))}}));
    note.as_is = true;  // no type of this program reads it
    JAGE_CHECK(undo.apply(note).ok);
    sc::Document next = d.copy();
    undo.begin_save();
    JAGE_CHECK(undo.apply(sc::cmd_create("During", {})).ok);
    undo.end_save(true);
    JAGE_CHECK(sc::replay_journal(next, journal, applied, error) && applied == 1 && next.find_name("During") != nullptr);
}

JAGE_TEST(commands, reorder_components_round_trips_prunes_on_remove_and_diffs) {
    sc::Document d;
    sc::UndoStack undo(d);
    const sc::LocalId id = undo.apply(sc::cmd_create("Ordered", {})).created;
    JAGE_CHECK(undo.apply(sc::cmd_set_component(id, "Pose", obj({{"x", j::Value(1.0)}}))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_set_component(id, "Light", obj({{"intensity", j::Value(2.0)}}))).ok);
    // omitted from entity JSON when empty
    JAGE_CHECK(d.entity_json(id).find("component_order") == nullptr);
    // invalid payloads refused
    sc::Command bad_type;
    bad_type.type = sc::CommandType::ReorderComponents;
    bad_type.target = id;
    bad_type.payload = j::Value("Light");
    JAGE_CHECK(!sc::apply(d, bad_type).ok);
    sc::Command bad_elem;
    bad_elem.type = sc::CommandType::ReorderComponents;
    bad_elem.target = id;
    bad_elem.payload = j::Value(j::Array{j::Value(42)});
    JAGE_CHECK(!sc::apply(d, bad_elem).ok);
    // apply, JSON round-trip, diff, and inverse
    const sc::Command reord = sc::cmd_reorder_components(id, {"Pose", "Light"});
    sc::Command roundtrip;
    std::string err;
    JAGE_CHECK(sc::Command::from_json(reord.to_json(), roundtrip, err) && roundtrip.type == sc::CommandType::ReorderComponents);
    const sc::Document before_copy = [&] {
        const jage::test::TempDir td = temp_dir("reord-copy");
        std::vector<sc::Issue> issues;
        JAGE_CHECK(d.save(td.path(), issues));
        sc::Document out;
        JAGE_CHECK(out.load(td.path(), issues));
        return out;
    }();
    JAGE_CHECK(undo.apply(reord).ok);
    JAGE_CHECK(d.find(id)->component_order == std::vector<std::string>({"Pose", "Light"}));
    JAGE_CHECK(d.entity_json(id).find("component_order") != nullptr);
    JAGE_CHECK(d.copy().find(id)->component_order == d.find(id)->component_order);
    const std::vector<sc::Change> changes = sc::diff(before_copy, d);
    JAGE_CHECK(changes.size() == 1 && changes.front().kind == sc::Change::ComponentReordered);
    JAGE_CHECK(sc::format_diff(changes).find("component order changed") != std::string::npos);
    // RemoveComponent prunes the removed component from component_order and undo restores both
    JAGE_CHECK(undo.apply(sc::cmd_remove_component(id, "Pose")).ok);
    JAGE_CHECK(d.find(id)->component_order == std::vector<std::string>({"Light"}));
    JAGE_CHECK(undo.undo().ok);
    JAGE_CHECK(d.find(id)->components.contains("Pose") && d.find(id)->component_order == std::vector<std::string>({"Pose", "Light"}));
    // undo reorder returns to empty order (omitted in JSON)
    JAGE_CHECK(undo.undo().ok);
    JAGE_CHECK(d.find(id)->component_order.empty() && d.entity_json(id).find("component_order") == nullptr);
}

JAGE_TEST(journal, replaying_a_recorded_session_reproduces_the_files_byte_for_byte) {
    const jage::test::TempDir dir_tmp = temp_dir("journal"), replayed_tmp = temp_dir("replayed"), journal_dir("scene-journal");
    const std::string& dir = dir_tmp.path();
    const std::string& replayed = replayed_tmp.path();
    const std::string journal = journal_dir.child("journal.log");
    sc::Document d;
    d.set_name("session");
    sc::UndoStack undo(d);
    undo.set_journal(journal);
    const sc::LocalId a = undo.apply(sc::cmd_create("A", {})).created;
    const sc::LocalId b = undo.apply(sc::cmd_create("B", a)).created;
    JAGE_CHECK(undo.apply(sc::cmd_set_component(b, "Pose", obj({{"x", j::Value(1.5)}}))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_set_property(b, "Pose", "z", j::Value(-2.0))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_set_singleton("Environment", obj({{"sun", j::Value(0.25)}}))).ok);
    JAGE_CHECK(undo.apply(sc::cmd_create("C", {})).ok && undo.undo().ok);  // the undo is journaled as a command too
    JAGE_CHECK(undo.apply(sc::cmd_reparent(b, {}, 0)).ok);
    std::vector<sc::Issue> issues;
    JAGE_CHECK(d.save(dir, issues));
    // a fresh document replays the journal: the stable ids come from the journal entries, so the files match byte for byte
    sc::Document fresh;
    fresh.set_name("session");
    std::size_t applied = 0;
    std::string error;
    const bool ok = sc::replay_journal(fresh, journal, applied, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok && applied == 8);
    JAGE_CHECK(fresh.save(replayed, issues));
    JAGE_CHECK(fresh.content_hash() == d.content_hash());
    for (const sc::LocalId r : d.roots()) JAGE_CHECK(read(p::join(replayed, "objects/" + r.str() + ".json")) == read(p::join(dir, "objects/" + r.str() + ".json")));
    JAGE_CHECK(read(p::join(replayed, "scene.json")) == read(p::join(dir, "scene.json")));
    // once the files hold the edits the journal begins again with the next one
    undo.restart_journal();
    JAGE_CHECK(!p::exists(journal) && undo.apply(sc::cmd_create("After", {})).ok);
    applied = 0;
    JAGE_CHECK(sc::replay_journal(fresh, journal, applied, error) && applied == 1 && fresh.content_hash() == d.content_hash());
    (void)p::remove_file(journal);
    (void)p::remove_directory(dir);
    (void)p::remove_directory(replayed);
}

// A chunk document's bounds change by a command as any value of it does: undone, redone, written and read, and refused where they are none.
JAGE_TEST(commands, a_chunks_bounds_are_set_undone_and_redone_and_only_whole_ones_are_taken) {
    sc::Document d;
    d.set_kind(sc::DocumentKind::Chunk);
    d.set_name("w/hall");
    const sc::ChunkBounds was{true, {0, 0, 0}, {10, 5, 10}}, grown{true, {0, -4, 0}, {10, 5, 12}};
    d.set_bounds(was);
    sc::UndoStack undo(d);
    sc::Command read;
    std::string error;
    JAGE_CHECK(sc::Command::from_json(sc::cmd_set_bounds(grown).to_json(), read, error) && read.type == sc::CommandType::SetBounds);
    JAGE_CHECK(undo.apply(read).ok && d.bounds() == grown);
    JAGE_CHECK(undo.undo().ok && d.bounds() == was && undo.redo().ok && d.bounds() == grown);
    JAGE_CHECK(undo.apply(sc::cmd_set_bounds({})).ok && !d.bounds().set && undo.undo().ok && d.bounds() == grown);
    JAGE_CHECK(!undo.apply(sc::cmd_set_bounds({true, {0, 0, 0}, {10, 0, 10}})).ok && !undo.apply(sc::cmd_set_bounds({true, {0, 0, 0}, {10, std::numeric_limits<double>::infinity(), 10}})).ok);
    JAGE_CHECK(d.bounds() == grown);
    sc::Document scene;
    sc::UndoStack other(scene);
    JAGE_CHECK(!other.apply(sc::cmd_set_bounds(grown)).ok);
}
