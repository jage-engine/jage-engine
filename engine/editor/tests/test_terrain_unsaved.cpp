// Strokes as unsaved work: what Discard, Save and a crash leave of the terrain files (manual 42, "Unsaved terrain").
#include <algorithm>
#include <atomic>
#include <thread>
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/timing.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/streaming/builder.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/terrain/files_behind.hpp"
#include <array>
#include <cstdio>
#include <functional>
#include <memory>

#include "../src/terrain_unsaved.hpp"
#include "edit_fixture.hpp"
#include "held_flush.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/platform/confine.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/process.hpp"
#include "jage/terrain/region.hpp"

namespace ed = jage::editor;
namespace j = jage::core::json;
namespace p = jage::platform;
namespace sc = jage::scene;
namespace tr = jage::terrain;

namespace {
tr::StrokeEdit prepared(const terrain_test::World& w, tr::Brush brush, double x, double z, float radius, float strength = 1) {
    tr::Stroke s;
    s.brush = brush; s.x = x; s.z = z; s.radius = radius; s.strength = strength; s.falloff = tr::Falloff::Constant; s.layer = 0;
    tr::StrokeEdit edit;
    std::string error;
    JAGE_CHECK(tr::prepare_stroke(w.directory, w.terrain, w.grid, s, edit, error, w.project.resolved_root().get()) && !edit.tiles.empty());
    return edit;
}
void write(const terrain_test::World&, ed::TerrainUnsaved& kept, const tr::StrokeEdit& edit, bool after = true) {
    std::string error;
    const bool ok = kept.write("world", edit, after, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(ok);
}
ed::FileTransactionHost host(const terrain_test::World& w) {
    ed::FileTransactionHost h;
    std::string error;
    h.root = w.project.resolved_root();
    JAGE_CHECK(w.project.cache_file(ed::KeptStore::kFolder, h.kept, error));
    return h;
}
std::size_t kept_folders(const terrain_test::World& w) {
    std::string folder, error;
    std::vector<p::FileInfo> list;
    JAGE_CHECK(w.project.cache_file("recovery/terrain", folder, error));
    if (p::exists(folder)) JAGE_CHECK(p::list_directory(folder, list));
    return list.size();
}
}  // namespace

JAGE_TEST(terrain_unsaved, discard_puts_every_file_back_and_save_keeps_the_strokes) {
    terrain_test::World w("terrain-unsaved");
    JAGE_CHECK(p::remove_file(p::join(w.tile(1, 1), sc::kHolesFile)));
    const auto before = w.hash();
    ed::TerrainUnsaved kept(w.project);
    std::string error;
    JAGE_CHECK(kept.count() == 0 && kept.recoverable().empty() && kept_folders(w) == 0);
    write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
    JAGE_CHECK(kept.count() == 4 && kept.describe() == "terrain of 4 chunks in world");
    write(w, kept, prepared(w, tr::Brush::Paint, 12, 12, 16));
    write(w, kept, prepared(w, tr::Brush::Hole, 12, 12, 16));
    sc::Document doc;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.project.load_document("world", doc, issues, error));
    tr::PaletteEdit palette;
    palette.name = "sand";
    tr::StrokeEdit add;
    JAGE_CHECK(tr::prepare_palette(doc, palette, add, error, w.project.resolved_root().get()));
    write(w, kept, add);
    JAGE_CHECK(kept.describe() == "terrain of 4 chunks in world and the terrain layers" && w.hash() != before);
    JAGE_CHECK(kept.discard({}, host(w), false, error) && w.hash() == before && kept.count() == 0 && kept_folders(w) == 0);
    // an undo back to the last save is nothing unsaved
    const tr::StrokeEdit raise = prepared(w, tr::Brush::Raise, 8, 8, 16, 2);
    write(w, kept, raise);
    write(w, kept, raise, false);
    JAGE_CHECK(kept.count() == 0 && kept.describe().empty() && w.hash() == before);
    write(w, kept, raise);
    const auto saved = w.hash();
    JAGE_CHECK(kept.save({}, error) && kept.count() == 0 && kept_folders(w) == 0 && w.hash() == saved);
    // an undo past the save is unsaved work against the saved files
    write(w, kept, raise, false);
    JAGE_CHECK(kept.count() == 4 && w.hash() == before);
    JAGE_CHECK(kept.discard({}, host(w), false, error) && w.hash() == saved);
}

JAGE_TEST(terrain_unsaved, what_a_crash_leaves_is_offered_once_and_kept_or_put_back) {
    terrain_test::World w("terrain-unsaved-crash");
    const auto before = w.hash();
    std::string error;
    for (const bool keep : {false, true}) {
        jage::core::Sha256 stroked;
        {
            ed::TerrainUnsaved kept(w.project);
            write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
            write(w, kept, prepared(w, tr::Brush::Hole, 4, 4, 16));
            stroked = w.hash();
            // a session that runs holds its work: another editor is not offered it
            const ed::TerrainUnsaved other(w.project);
            JAGE_CHECK(other.recoverable().empty());
        }
        ed::TerrainUnsaved next(w.project);
        const auto left = next.recoverable();
        JAGE_CHECK(left.size() == 1 && left[0].edits == 2 && left[0].wall_ns > 0 && left[0].what == "terrain of 4 chunks in world" && w.hash() == stroked);
        JAGE_CHECK(next.recover(keep, host(w), false, error) && next.recoverable().empty());
        if (!keep) { JAGE_CHECK(w.hash() == before && next.count() == 0 && kept_folders(w) == 0); continue; }
        // kept, it is unsaved as before the crash
        JAGE_CHECK(w.hash() == stroked && next.count() > 0 && kept_folders(w) == 1);
        JAGE_CHECK(next.discard({}, host(w), false, error) && w.hash() == before);
    }
}

JAGE_TEST(terrain_unsaved, a_stroke_the_crash_cut_off_between_two_files_is_taken_back_whole) {
    terrain_test::World w("terrain-unsaved-cut");
    const auto before = w.hash();
    std::string error;
    for (const bool keep : {true, false}) {
        jage::core::Sha256 first;
        {
            ed::TerrainUnsaved kept(w.project);
            write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
            first = w.hash();
            const tr::StrokeEdit second = prepared(w, tr::Brush::Raise, 8, 8, 16, 1);
            kept.before_files = [&](std::string& why) {
                tr::StrokeEdit part = second;
                part.tiles.resize(2);
                JAGE_CHECK(tr::write_edit(part, true, why));
                why = "cut off";
                return false;
            };
            JAGE_CHECK(second.tiles.size() == 4 && !kept.write("world", second, true, error) && w.hash() != first);
        }
        ed::TerrainUnsaved next(w.project);
        JAGE_CHECK(next.recoverable().size() == 1 && next.changed_outside().empty() && next.recover(keep, host(w), false, error));
        JAGE_CHECK(w.hash() == (keep ? first : before));
        tr::ValidateReport report;
        JAGE_CHECK(tr::validate_world(w.project, "world", 1, report, error) && report.ok());
        JAGE_CHECK(next.discard({}, host(w), false, error) && w.hash() == before);
    }
}

JAGE_TEST(terrain_unsaved, a_file_another_program_changed_is_named_and_never_overwritten_unasked) {
    terrain_test::World w("terrain-unsaved-outside");
    const auto before = w.hash();
    ed::TerrainUnsaved kept(w.project);
    std::string error;
    write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
    tr::Sculpt other;
    other.samples = 9;
    other.set(3, 3, 1.5f);
    JAGE_CHECK(p::write_file(p::join(w.tile(1, 0), tr::kSculptFile), tr::sculpt_bytes(other)));
    const auto changed = w.hash();
    const auto files = kept.changed_outside();
    JAGE_CHECK(files.size() == 1 && files[0].ends_with("001_000/terrain.sculpt"));
    JAGE_CHECK(!kept.discard({}, host(w), false, error) && error.find("another program changed") != std::string::npos && error.find("001_000/terrain.sculpt") != std::string::npos && w.hash() == changed && kept.count() == 4);
    // a stroke on top does not hide it
    write(w, kept, prepared(w, tr::Brush::Raise, 12, 4, 8, 1));
    JAGE_CHECK(kept.changed_outside().size() == 1 && !kept.discard({}, host(w), false, error));
    JAGE_CHECK(kept.discard({}, host(w), true, error) && w.hash() == before && kept_folders(w) == 0);
}

namespace {
j::Value json(const char* text) {
    j::Value v;
    j::ParseError e;
    JAGE_CHECK(j::parse(text, v, e));
    return v;
}
constexpr const char* kRaise = R"({"x":8,"z":8,"radius":16,"strength":2,"falloff":"constant"})";
void open(ed::Session& s, const terrain_test::World& w) {
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("world", error) != nullptr);
}
}  // namespace

JAGE_TEST(terrain_unsaved, the_session_asks_for_strokes_as_for_documents_and_discard_gives_the_files_back) {
    terrain_test::World w("terrain-unsaved-session");
    const auto before = w.hash();
    for (const bool streamed : {false, true}) {
        ed::Session s;
        open(s, w);
        if (streamed) (void)s.begin_world_editing("world");
        JAGE_CHECK(!s.has_unsaved_changes() && s.run("terrain.raise", json(kRaise)).ok && s.has_unsaved_changes() && w.hash() != before);
        const char* close = streamed ? "world.close" : "project.close";
        const ed::CommandResult refused = s.run(close);
        JAGE_CHECK(!refused.ok && refused.error.find("terrain of 4 chunks in world") != std::string::npos && w.hash() != before);
        JAGE_CHECK(s.run(close, json(R"({"discard":true})")).ok && w.hash() == before && kept_folders(w) == 0);
    }
    ed::Session s;
    open(s, w);
    std::string error;
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok && s.save_all(error) && !s.has_unsaved_changes() && kept_folders(w) == 0);
    const auto saved = w.hash();
    JAGE_CHECK(s.run("project.close").ok && w.hash() == saved && saved != before);
    // a command line run saves at its end, so it leaves nothing to ask about
    p::ProcessResult r;
    const std::array<std::string_view, 10> args{"edit", "terrain.lower", "--project", w.folder, "--scene", "world", "x=8", "z=8", "radius=16", "strength=1"};
    JAGE_CHECK(jage::test::run_process(JAGE_CLI_BINARY, args, r) && w.hash() != saved && kept_folders(w) == 0);
}

// Bug: the end of a save forgot what the editor itself wrote meanwhile: the next save blamed another program, and Reload took the edits
JAGE_TEST(terrain_unsaved, a_layer_added_during_a_save_is_no_other_programs_change) {
    for (const std::string stage : {"contents", "end", "end, over another program's text"}) {
        terrain_test::World w("terrain-unsaved-beside");
        ed::Session s;
        open(s, w);
        s.frame_loop = s.watch_in_background = true;
        int asked = 0;
        s.ask_reload = [&](const std::string&, bool) { ++asked; return ed::ReloadAnswer::Later; };
        ed::OpenDocument& d = *s.document("world");
        d.doc->set_layers({"ground"});
        s.mark_unsaved(d);
        const bool theirs = stage.size() > 8;
        const std::string file = p::join(w.directory, d.doc->file_name());
        ed::SaveResult r;
        std::string error, text;
        {
            const ed::test::HeldSave save(theirs ? "end" : stage);
            s.save_beside({.all = true}, [&](ed::Session&, const ed::SaveResult& ended) { r = ended; });
            JAGE_CHECK(ed::test::comes(ed::test::HeldSave::there) && p::read_text(file, text));
            if (theirs) JAGE_CHECK(p::write_text(file, text + "\n"));
            JAGE_CHECK(s.run("terrain.layer.add", json(R"({"name":"sand"})")).ok);
            ed::test::HeldSave::go = true;
            s.finish_save();
        }
        const bool again = s.save_all(error);
        std::printf("    %s: save %s, the next %s, %d asked%s%s\n", stage.c_str(), r.ok ? "ok" : r.error.c_str(), again ? "ok" : "refused", asked, again ? "" : ": ", again ? "" : error.c_str());
        JAGE_CHECK(r.ok && again == !theirs && (asked != 0) == theirs && s.has_unsaved_changes() == theirs);
        sc::Document disk;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(w.project.load_document("world", disk, issues, error) && disk.layers() == d.doc->layers() && disk.layers().size() == 1);
        JAGE_CHECK(disk.terrain().layers == d.doc->terrain().layers && disk.terrain().layers.size() == 3 && disk.terrain().layers.back() == "sand");
        s.frame_loop = s.watch_in_background = false;
    }
}

JAGE_TEST(terrain_unsaved, strokes_of_a_killed_editor_are_recovered_both_ways) {
    terrain_test::World w("terrain-unsaved-kill");
    const auto before = w.hash();
    for (const char* choice : {"restore", "keep"}) {
        p::Process editor;
        const std::string_view args[] = {"mcp", "--project", w.folder};
        JAGE_CHECK(editor.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
        std::string out;
        const auto call = [&](int id, const std::string& tool, const std::string& arguments) {
            out.clear();
            return editor.write("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool + "\",\"arguments\":" + arguments + "}}\n") &&
                   editor.read_until(out, "\"id\":" + std::to_string(id), 60000) && out.find("\"isError\":false") != std::string::npos;
        };
        JAGE_CHECK(call(1, "scene.open", R"({"name":"world"})") && call(2, "terrain.raise", kRaise));
        editor.kill();
        (void)editor.wait(30000);
        const auto stroked = w.hash();
        JAGE_CHECK(stroked != before);
        ed::Session s;
        open(s, w);
        const auto found = s.recoverable();
        JAGE_CHECK(std::count_if(found.begin(), found.end(), [](const ed::FoundWork& f) { return f.kind == "terrain" && f.item.what == "terrain of 4 chunks in world" && f.item.edits == 1; }) == 1);
        JAGE_CHECK(s.run("project.recover", json((std::string(R"({"choice":")") + choice + R"(","kind":"terrain"})").c_str())).ok);
        const bool keep = std::string_view(choice) == "keep";
        JAGE_CHECK(w.hash() == (keep ? stroked : before) && s.has_unsaved_changes() == keep);
        JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok && w.hash() == before && kept_folders(w) == 0);
    }
}

// The session of `jage mcp` and `jage edit` lives until the process ends, after the steps that kept files.
JAGE_TEST(terrain_unsaved, headless_sessions_end_well_after_discard_and_recover) {
    terrain_test::World w("terrain-unsaved-exit");
    const auto before = w.hash();
    for (const bool discard : {true, false}) {
        p::Process server;
        const std::string_view args[] = {"mcp", "--project", w.folder};
        JAGE_CHECK(server.start(p::ProgramClass::Engine, JAGE_CLI_BINARY, args));
        std::string out;
        const auto call = [&](int id, const std::string& tool, const std::string& arguments) {
            return server.write("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) + ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + tool + "\",\"arguments\":" + arguments + "}}\n") &&
                   server.read_until(out, "\"id\":" + std::to_string(id), 60000);
        };
        JAGE_CHECK(call(1, "scene.open", R"({"name":"world"})") && call(2, "terrain.raise", kRaise) && w.hash() != before);
        if (!discard) { server.kill(); (void)server.wait(30000); continue; }
        JAGE_CHECK(call(3, "project.close", R"({"discard":true})") && w.hash() == before);
        server.close_stdin();
        JAGE_CHECK(server.wait(30000) == 0);
    }
    p::ProcessResult r;
    const std::array<std::string_view, 6> args{"edit", "project.recover", "--project", w.folder, "choice=restore", "kind=terrain"};
    JAGE_CHECK(w.hash() != before && jage::test::run_process(JAGE_CLI_BINARY, args, r) && w.hash() == before);
}

namespace {
// the kept file steps of the project, the newest first
std::vector<ed::KeptEntry> dropped(const terrain_test::World& w) { return ed::KeptStore(host(w).kept).list(); }
void second_world(terrain_test::World& w) {
    std::string error, other;
    std::vector<sc::Issue> issues;
    JAGE_CHECK(w.project.add_document("other", "world") && w.project.save(error) && w.project.scene_path("other", "", other, error));
    std::function<void(const std::string&, const std::string&)> copy = [&](const std::string& from, const std::string& to) {
        std::vector<p::FileInfo> all;
        JAGE_CHECK(p::create_directories(to) && p::list_directory(from, all));
        for (const p::FileInfo& f : all) {
            std::vector<std::uint8_t> bytes;
            if (f.directory) copy(p::join(from, f.name), p::join(to, f.name));
            else JAGE_CHECK(p::read_file(p::join(from, f.name), bytes) && p::write_file(p::join(to, f.name), bytes));
        }
    };
    copy(w.directory, other);
}
std::string sculpt_of(const terrain_test::World& w, const char* world) {
    std::string folder, error, text;
    JAGE_CHECK(w.project.scene_path(world, "", folder, error));
    for (const char* c : {"000_000", "001_000", "000_001", "001_001"}) { std::string one; (void)p::read_text(p::join(folder, std::string("chunks/") + c + "/" + std::string(tr::kSculptFile)), one); text += one + "|"; }
    return text;
}
struct Fault {
    explicit Fault(ed::FileFault what, int at) { ed::set_file_fault([this, what, at](std::string_view step) { return step.find("terrain.") != std::string_view::npos && !step.starts_with("keep") && ++seen == at ? what : ed::FileFault::None; }); }
    ~Fault() { ed::set_file_fault({}); }
    int seen = 0;
};
}  // namespace

// Both questions promise a copy in recovery/kept, and the strokes were gone
JAGE_TEST(terrain_unsaved, m1_strokes_given_up_are_kept_and_come_back) {
    for (const bool crashed : {false, true}) {
        terrain_test::World w("terrain-unsaved-kept");
        const auto before = w.hash();
        ed::Session s;
        auto stroked = before;
        if (crashed) {
            {
                ed::TerrainUnsaved gone(w.project);
                write(w, gone, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
                stroked = w.hash();
            }
            open(s, w);
            JAGE_CHECK(s.run("project.recover", json(R"({"choice":"restore","kind":"terrain"})")).ok && s.run("project.close").ok);
        } else {
            open(s, w);
            JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok);
            stroked = w.hash();
            JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok);
        }
        JAGE_CHECK(w.hash() == before && stroked != before);
        std::vector<ed::KeptEntry> kept = dropped(w);
        std::erase_if(kept, [](const ed::KeptEntry& k) { return k.what.find("terrain of 4 chunks in world") == std::string::npos; });
        JAGE_CHECK(kept.size() == 1);
        if (kept.empty()) return;
        // after a restart, and never over a later stroke
        ed::Session again;
        open(again, w);
        const j::Value from = json(("{\"from\":\"" + kept.front().id + "\"}").c_str());
        JAGE_CHECK(again.run("terrain.raise", json(R"({"x":8,"z":8,"radius":8,"strength":1})")).ok);
        const ed::CommandResult refused = again.run("project.recover", from);
        JAGE_CHECK(!refused.ok && refused.error.find("terrain.sculpt") != std::string::npos && w.hash() != before && w.hash() != stroked);
        const ed::CommandResult back = again.run("edit.undo").ok ? again.run("project.recover", from) : refused;
        if (!back.ok) std::printf("    %s\n", back.error.c_str());
        JAGE_CHECK(back.ok && w.hash() == stroked && again.run("project.close", json(R"({"discard":true})")).ok && w.hash() == stroked);
    }
}

// Cmd+S said ok, and Don't Save took the saved strokes out again
JAGE_TEST(terrain_unsaved, m2_a_world_opened_as_a_scene_saves_and_closes_with_its_strokes) {
    terrain_test::World w("terrain-unsaved-scene");
    const auto before = w.hash();
    ed::Session s;
    open(s, w);
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok);
    const ed::CommandResult refused = s.run("scene.close");
    JAGE_CHECK(!refused.ok && refused.error.find("terrain of 4 chunks in world") != std::string::npos);
    JAGE_CHECK(s.run("scene.close", json(R"({"discard":true})")).ok && w.hash() == before && !s.has_unsaved_changes());
    std::string error;
    JAGE_CHECK(s.open_scene("world", error) != nullptr && s.run("terrain.raise", json(kRaise)).ok && s.run("scene.save").ok && !s.has_unsaved_changes() && kept_folders(w) == 0);
    const auto saved = w.hash();
    JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok && w.hash() == saved);
}

// world.close of one world took the strokes of another back, and its save made them final
JAGE_TEST(terrain_unsaved, m3_a_world_saves_and_closes_with_its_own_strokes_alone) {
    terrain_test::World w("terrain-unsaved-two");
    second_world(w);
    const std::string flat = sculpt_of(w, "other");
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("other", error) != nullptr && s.run("terrain.raise", json(kRaise)).ok);
    const std::string stroked = sculpt_of(w, "other");
    JAGE_CHECK(stroked != flat && s.open_scene("world", error) != nullptr);
    s.set_active("world");
    (void)s.begin_world_editing("world");
    JAGE_CHECK(s.run("world.close").ok && sculpt_of(w, "other") == stroked && s.has_unsaved_changes());
    JAGE_CHECK(s.open_scene("world", error) != nullptr);
    s.set_active("world");
    (void)s.begin_world_editing("world");
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok);
    const ed::CommandResult refused = s.run("world.close");
    JAGE_CHECK(!refused.ok && refused.error.find("in world") != std::string::npos && refused.error.find("other") == std::string::npos);
    JAGE_CHECK(s.run("world.close", json(R"({"discard":true})")).ok && sculpt_of(w, "world") == flat && sculpt_of(w, "other") == stroked);
    JAGE_CHECK(s.open_scene("world", error) != nullptr);
    s.set_active("world");
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok && s.run("scene.save").ok);
    const ed::CommandResult left = s.run("project.close");
    JAGE_CHECK(!left.ok && left.error.find("terrain of 4 chunks in other") != std::string::npos && left.error.find("in world") == std::string::npos);
    JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok && sculpt_of(w, "other") == flat && sculpt_of(w, "world") == stroked);
}

// A stroke before the recovery was answered took the place of the last saved terrain
JAGE_TEST(terrain_unsaved, m4_a_stroke_before_the_answer_leaves_the_earlier_sessions_copies_alone) {
    terrain_test::World w("terrain-unsaved-later");
    const auto before = w.hash();
    std::string error;
    for (const char* choice : {"keep", "restore", "save"}) {
        std::printf("    %s\n", choice);
        { ed::TerrainUnsaved gone(w.project); write(w, gone, prepared(w, tr::Brush::Raise, 4, 4, 8, 2)); write(w, gone, prepared(w, tr::Brush::Raise, 12, 12, 8, 2)); }
        const auto first = w.hash();
        ed::TerrainUnsaved kept(w.project);
        JAGE_CHECK(kept.recoverable().size() == 1);
        write(w, kept, prepared(w, tr::Brush::Raise, 4, 4, 8, 1));
        const auto second = w.hash();
        JAGE_CHECK(kept.changed_outside().empty() && kept.left_changed_outside().empty() && kept.recoverable().size() == 1);
        const std::string_view c = choice;
        if (c == "keep") {
            JAGE_CHECK(kept.recover(true, host(w), false, error) && w.hash() == second && kept.recoverable().empty() && kept.changed_outside().empty());
            JAGE_CHECK(kept.discard({}, host(w), false, error) && w.hash() == before);
        } else if (c == "restore") {
            JAGE_CHECK(!kept.recover(false, host(w), false, error) && error.find("this session changed") != std::string::npos && w.hash() == second);
            JAGE_CHECK(kept.discard({}, host(w), false, error) && w.hash() == first && kept.recoverable().size() == 1);
            JAGE_CHECK(kept.recover(false, host(w), false, error) && w.hash() == before);
        } else {
            // the saved stroke lies on the unanswered ones: going back over it asks
            JAGE_CHECK(kept.save({}, error) && kept.recoverable().size() == 1 && !kept.recover(false, host(w), false, error) && w.hash() == second);
            JAGE_CHECK(kept.recover(false, host(w), true, error) && w.hash() == before);
        }
        JAGE_CHECK(kept.count() == 0 && kept.recoverable().empty() && kept_folders(w) == 0);
    }
    // two sessions left work on one chunk
    for (const bool keep : {true, false}) {
        { ed::TerrainUnsaved one(w.project); write(w, one, prepared(w, tr::Brush::Raise, 4, 4, 8, 2)); }
        { ed::TerrainUnsaved two(w.project); write(w, two, prepared(w, tr::Brush::Raise, 4, 4, 8, 2)); }
        ed::TerrainUnsaved kept(w.project);
        JAGE_CHECK(kept.recoverable().size() == 2 && kept.left_changed_outside().empty() && kept.recover(keep, host(w), false, error));
        JAGE_CHECK((w.hash() == before) == !keep && (!keep || kept.discard({}, host(w), false, error)) && w.hash() == before && kept_folders(w) == 0);
    }
}

// A discard that stopped half way left chunks of both states, which a save or Keep made final
JAGE_TEST(terrain_unsaved, m5_a_discard_that_stops_half_way_changes_nothing) {
    terrain_test::World w("terrain-unsaved-half");
    const auto before = w.hash();
    std::string error;
    {
        ed::TerrainUnsaved kept(w.project);
        write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
        write(w, kept, prepared(w, tr::Brush::Paint, 12, 12, 16));
        const auto stroked = w.hash();
        const std::size_t files = kept.count();
        for (int at = 1; at <= 4; ++at) {
            const Fault fault(ed::FileFault::Fail, at);
            const bool ok = kept.discard({}, host(w), false, error);
            JAGE_CHECK(!ok && fault.seen >= at && w.hash() == stroked && kept.count() == files);
        }
        {
            const Fault fault(ed::FileFault::Crash, 3);
            JAGE_CHECK(!kept.discard({}, host(w), false, error) && w.hash() != stroked && w.hash() != before);
        }
    }
    // the next start takes the half discard back before it offers the strokes
    ed::Session s;
    open(s, w);
    JAGE_CHECK(s.recoverable().size() == 1 && s.run("project.recover", json(R"({"choice":"keep"})")).ok && s.has_unsaved_changes());
    JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok && w.hash() == before);
}

// Strokes all undone stayed the saved state, and a later discard put it over another program's file
JAGE_TEST(terrain_unsaved, undone_strokes_leave_no_saved_state_behind) {
    terrain_test::World w("terrain-unsaved-undone");
    std::string error;
    const std::string file = p::join(w.tile(1, 0), tr::kSculptFile);
    {
        ed::TerrainUnsaved kept(w.project);
        const tr::StrokeEdit raise = prepared(w, tr::Brush::Raise, 8, 8, 16, 2);
        write(w, kept, raise);
        write(w, kept, raise, false);
        tr::Sculpt other;
        other.samples = 9;
        other.set(3, 3, 1.5f);
        JAGE_CHECK(p::write_file(file, tr::sculpt_bytes(other)));
        const auto pulled = w.hash();
        write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
        JAGE_CHECK(kept.changed_outside().empty() && kept.discard({}, host(w), false, error) && w.hash() == pulled);
        write(w, kept, prepared(w, tr::Brush::Raise, 8, 8, 16, 2));
        JAGE_CHECK(kept.save({}, error) && kept_folders(w) == 0);
        const tr::StrokeEdit more = prepared(w, tr::Brush::Raise, 8, 8, 16, 1);
        write(w, kept, more);
        write(w, kept, more, false);
    }
    JAGE_CHECK(kept_folders(w) == 0);
}

JAGE_TEST(terrain_unsaved, a_region_import_over_a_whole_world_goes_back_in_one_step) {
    terrain_test::World w("terrain-unsaved-import", 9, 8);
    const auto before = w.hash();
    const std::size_t entries = dropped(w).size();
    ed::Session s;
    open(s, w);
    std::string error;
    tr::Heightmap map;
    const std::string file = p::join(w.folder, "region.r16");
    JAGE_CHECK(s.run("terrain.region.export", json(R"({"path":"region.r16","format":"raw","x":0,"z":0,"width":65,"depth":65})")).ok && tr::read_heightmap(file, tr::TileFormat::Raw, map, error));
    for (std::size_t i = 0; i < map.codes.size(); ++i) map.codes[i] = static_cast<std::uint16_t>(map.codes[i] + 40 + i % 7);
    JAGE_CHECK(tr::write_heightmap(file, tr::TileFormat::Raw, map, error));
    const ed::CommandResult in = s.run("terrain.region.import", json(R"({"path":"region.r16","format":"raw","width":65,"depth":65})"));
    if (!in.ok) std::printf("    %s\n", in.error.c_str());
    const auto imported = w.hash();
    JAGE_CHECK(in.ok && imported != before);
    const ed::CommandResult refused = s.run("project.close");
    JAGE_CHECK(!refused.ok && refused.error.find("terrain of 64 chunks in world") != std::string::npos && w.hash() == imported);
    JAGE_CHECK(s.run("project.close", json(R"({"discard":true})")).ok && w.hash() == before && kept_folders(w) == 0 && dropped(w).size() > entries);
}

JAGE_TEST(terrain_unsaved, writes_behind_keeps_per_chunk_order_and_isolates_failures) {
    const jage::jobs::ScopedStart jobs(2);
    ed::WritesBehind queue("A test write is");
    std::vector<int> done;
    std::mutex done_mutex;
    std::atomic<bool> fail_a{true};
    std::string error;

    // 20 steps on one chunk keep strict order.
    for (int i = 0; i < 20; ++i) {
        ed::WritesBehind::Step s;
        s.world = "world";
        s.paths = {"scenes/world/chunks/000_000/terrain.sculpt"};
        s.chunks = {"scenes/world/chunks/000_000"};
        s.run = [&done, &done_mutex, i](std::string&, bool&, std::vector<std::string>&) {
            const std::lock_guard lock(done_mutex);
            done.push_back(i);
            return true;
        };
        (void)queue.add(std::move(s));
    }
    JAGE_CHECK(queue.settle({}, error) && queue.idle() && done.size() == 20 && std::is_sorted(done.begin(), done.end()));

    // A failure on chunk A holds back chunk A alone while chunks B and C still drain.
    std::atomic<int> other_done{0};
    ed::WritesBehind::Step sa;
    sa.world = "world";
    sa.paths = {"scenes/world/chunks/000_000/terrain.sculpt"};
    sa.chunks = {"scenes/world/chunks/000_000"};
    sa.run = [&](std::string& why, bool&, std::vector<std::string>&) { why = "disk full"; return !fail_a.load(); };
    const std::uint64_t id_a = queue.add(std::move(sa));

    for (const char* chunk : {"scenes/world/chunks/001_000", "scenes/world/chunks/001_001"}) {
        ed::WritesBehind::Step sb;
        sb.world = "world";
        sb.paths = {std::string(chunk) + "/terrain.sculpt"};
        sb.chunks = {chunk};
        sb.run = [&](std::string&, bool&, std::vector<std::string>&) { other_done.fetch_add(1); return true; };
        (void)queue.add(std::move(sb));
    }
    JAGE_CHECK(!queue.settle({}, error) && error == "disk full" && other_done.load() == 2 && queue.holds("scenes/world/chunks/000_000/terrain.sculpt"));
    JAGE_CHECK(queue.failed_chunk("scenes/world/chunks/000_000", error) && error == "disk full");

    // Cancelling the failed step clears the queue; retry heals when disk recovers.
    std::function<void()> cancel_cb;
    JAGE_CHECK(queue.cancel_step(id_a, cancel_cb) == ed::WritesBehind::CancelResult::Cancelled && queue.idle());
    ed::WritesBehind::Step sa2;
    sa2.world = "world";
    sa2.paths = {"scenes/world/chunks/000_000/terrain.sculpt"};
    sa2.chunks = {"scenes/world/chunks/000_000"};
    sa2.run = [&](std::string& why, bool&, std::vector<std::string>&) { why = "disk full"; return !fail_a.load(); };
    (void)queue.add(std::move(sa2));
    ed::WritesBehind::Step sw2;
    sw2.world = "other";
    sw2.paths = {"scenes/other/chunks/000_000/terrain.sculpt"};
    sw2.chunks = {"scenes/other/chunks/000_000"};
    sw2.run = [](std::string& why, bool&, std::vector<std::string>&) { why = "other stuck"; return false; };
    (void)queue.add(std::move(sw2));
    JAGE_CHECK(!queue.settle("world", error) && !queue.settle("other", error));
    std::vector<std::function<void()>> cancels;
    (void)queue.give_up_scope("other", cancels);
    JAGE_CHECK(queue.idle("other") && !queue.idle("world"));
    fail_a = false;
    JAGE_CHECK(queue.settle("world", error) && queue.idle());
}

JAGE_TEST(terrain_unsaved, second_stroke_on_same_chunk_and_neighbour_border_read_pending_bytes_and_match_direct_sha256) {
    terrain_test::World w("terrain-unsaved-behind"), twin("terrain-unsaved-behind-twin");
    const auto before = w.hash();
    const jage::jobs::ScopedStart jobs(2);
    ed::TerrainUnsaved kept(w.project), direct(twin.project);
    std::atomic<bool> held{true};
    kept.before_files = [&](std::string&) { while (held.load()) p::sleep_ns(200000); return true; };
    std::string error;

    const auto height_at = [&](const terrain_test::World& of, std::uint32_t cx, std::uint32_t cz, std::uint32_t lx, std::uint32_t lz) {
        tr::EditTile tile;
        JAGE_CHECK(tr::read_edit_tile(of.tile(cx, cz), of.terrain, of.grid, cx, cz, tile, error, of.project.resolved_root().get()));
        return tile.heights[lz * 9 + lx];
    };

    // Two strokes on the same chunk and a third across the shared neighbour border while all writes stay held.
    for (const auto& [x, z, r, str] : std::array<std::array<float, 4>, 3>{{{6.0f, 6.0f, 8.0f, 2.0f}, {6.0f, 6.0f, 8.0f, 1.0f}, {9.0f, 6.0f, 6.0f, 1.5f}}}) {
        write(twin, direct, prepared(twin, tr::Brush::Raise, static_cast<double>(x), static_cast<double>(z), r, str));
        JAGE_CHECK(kept.write("world", prepared(w, tr::Brush::Raise, static_cast<double>(x), static_cast<double>(z), r, str), true, error, true));
    }
    JAGE_CHECK(w.hash() == before && kept.count() > 0 && kept.changed_outside().empty());
    JAGE_CHECK(height_at(w, 0, 0, 8, 6) == height_at(twin, 0, 0, 8, 6));
    JAGE_CHECK(height_at(w, 1, 0, 0, 6) == height_at(twin, 1, 0, 0, 6));
    // Validator and apron heights read the exact pending state too.
    tr::ValidateReport rep_held, rep_twin;
    JAGE_CHECK(tr::validate_world(w.project, "world", 1, rep_held, error) && rep_held.ok());
    JAGE_CHECK(tr::validate_world(twin.project, "world", 1, rep_twin, error) && rep_twin.ok());
    JAGE_CHECK(rep_held.aprons == rep_twin.aprons);

    held = false;
    JAGE_CHECK(kept.save({}, error) && w.hash() == twin.hash() && w.hash() != before && kept.count() == 0);
}

JAGE_TEST(terrain_unsaved, paint_and_holes_through_client_bake_and_pack_then_undo_then_pack_match_fresh_bake) {
    terrain_test::World w("terrain-unsaved-pack"), twin("terrain-unsaved-pack-twin"), clean("terrain-unsaved-pack-clean");
    const auto before = w.hash();
    const jage::jobs::ScopedStart jobs(2);
    ed::TerrainUnsaved kept(w.project), direct(twin.project);
    std::atomic<bool> held{true};
    kept.before_files = [&](std::string&) { while (held.load()) p::sleep_ns(200000); return true; };
    std::string error;

    const auto bake_chunk = [&](const terrain_test::World& of, jage::streaming::ClientStaticsCache* cache) {
        sc::Document doc;
        std::vector<sc::Issue> issues;
        JAGE_CHECK(of.project.load_document("world/000_000", doc, issues, error));
        jage::streaming::ChunkSlot slot;
        slot.x = 0; slot.z = 0; slot.grid = &of.grid; slot.terrain = &of.terrain;
        std::vector<std::uint8_t> bytes;
        jage::streaming::ClientStats stats;
        JAGE_CHECK(jage::streaming::bake_client_document(of.project, doc, of.tile(0, 0), slot, bytes, stats, issues, cache));
        return bytes;
    };

    const tr::StrokeEdit paint_w = prepared(w, tr::Brush::Paint, 4, 4, 12);
    const tr::StrokeEdit paint_t = prepared(twin, tr::Brush::Paint, 4, 4, 12);
    std::uint64_t id_paint = 0, id_hole = 0;
    write(twin, direct, paint_t);
    const std::vector<std::uint8_t> twin_painted = bake_chunk(twin, nullptr);
    JAGE_CHECK(kept.write("world", paint_w, true, error, true, &id_paint));

    const tr::StrokeEdit hole_w = prepared(w, tr::Brush::Hole, 2, 2, 12);
    const tr::StrokeEdit hole_t = prepared(twin, tr::Brush::Hole, 2, 2, 12);
    write(twin, direct, hole_t);
    const std::vector<std::uint8_t> twin_holed = bake_chunk(twin, nullptr);
    JAGE_CHECK(kept.write("world", hole_w, true, error, true, &id_hole));

    // While held: client bake with cache sees pending paint + holes; pack_world refuses to pack.
    JAGE_CHECK(w.hash() == before);
    jage::streaming::ClientStaticsCache cache;
    const std::vector<std::uint8_t> baked_holed = bake_chunk(w, &cache);
    JAGE_CHECK(jage::core::sha256(baked_holed) == jage::core::sha256(twin_holed));

    jage::streaming::PackResult pr_refused;
    JAGE_CHECK(!jage::streaming::pack_world(w.project, "world", jage::streaming::PackageTarget::Client, 1, pr_refused, error));
    JAGE_CHECK(error.find("pending") != std::string::npos);

    // Undo the held hole straight out of the queue: reused cache immediately drops the hole (no stale hole).
    JAGE_CHECK(kept.undo_pending(id_hole, error) == ed::TerrainUnsaved::UndoPending::Cancelled);
    const std::vector<std::uint8_t> baked_unholed = bake_chunk(w, &cache);
    JAGE_CHECK(jage::core::sha256(baked_unholed) == jage::core::sha256(twin_painted));

    // Settle paint, pack, undo paint, pack again: both packages match fresh bakes byte for byte.
    held = false;
    JAGE_CHECK(kept.settle({}, error));
    jage::streaming::PackResult pr1, pr2, pr_clean;
    JAGE_CHECK(jage::streaming::pack_world(w.project, "world", jage::streaming::PackageTarget::Client, 1, pr1, error));
    std::vector<std::uint8_t> pkg_painted, pkg_clean, pkg_after_undo;
    JAGE_CHECK(p::read_file(jage::streaming::packed_package_path(w.project, "world", jage::streaming::PackageTarget::Client, "000_000"), pkg_painted));
    JAGE_CHECK(jage::core::sha256(pkg_painted) == jage::core::sha256(twin_painted));

    JAGE_CHECK(kept.write("world", paint_w, false, error, false));
    JAGE_CHECK(w.hash() == before);
    JAGE_CHECK(jage::streaming::pack_world(w.project, "world", jage::streaming::PackageTarget::Client, 1, pr2, error));
    JAGE_CHECK(jage::streaming::pack_world(clean.project, "world", jage::streaming::PackageTarget::Client, 1, pr_clean, error));
    JAGE_CHECK(p::read_file(jage::streaming::packed_package_path(w.project, "world", jage::streaming::PackageTarget::Client, "000_000"), pkg_after_undo));
    JAGE_CHECK(p::read_file(jage::streaming::packed_package_path(clean.project, "world", jage::streaming::PackageTarget::Client, "000_000"), pkg_clean));
    JAGE_CHECK(jage::core::sha256(pkg_after_undo) == jage::core::sha256(pkg_clean));
}

JAGE_TEST(terrain_unsaved, one_unwritable_chunk_holds_back_only_itself_allows_other_chunks_undo_retry_and_save_copies) {
    terrain_test::World w("terrain-unsaved-one-chunk");
    const auto before = w.hash();
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    open(s, w);
    std::string error;
    // Also create an unrelated regular scene to verify N4.
    JAGE_CHECK(s.create_scene("unrelated", false, error, false) != nullptr && s.open_scene("world", error) != nullptr);
    s.set_active("world");

    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;

    std::atomic<bool> fail_write{true};
    kept->before_files_paths = [&](std::span<const std::string> paths, std::string& why) {
        if (fail_write.load() && std::any_of(paths.begin(), paths.end(), [](const std::string& f) { return f.find("/000_000/") != std::string::npos; })) {
            why = "disk full";
            return false;
        }
        return true;
    };

    // Stroke 1 on chunk 000_000 fails on disk.
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1 && !p::exists(p::join(w.tile(0, 0), tr::kSculptFile)));

    // Two more strokes on other chunks still reach disk while 000_000 stays unwritable.
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":14,"z":2,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":14,"z":14,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && (!p::exists(p::join(w.tile(1, 0), tr::kSculptFile)) || !p::exists(p::join(w.tile(1, 1), tr::kSculptFile)));) p::sleep_ns(1000000);
    JAGE_CHECK(p::exists(p::join(w.tile(1, 0), tr::kSculptFile)) && p::exists(p::join(w.tile(1, 1), tr::kSculptFile)) && !p::exists(p::join(w.tile(0, 0), tr::kSculptFile)));

    // Saving an unrelated scene succeeds without terrain errors.
    s.set_active("unrelated");
    JAGE_CHECK(s.run("scene.save").ok);
    s.set_active("world");

    // A new stroke on the failed chunk is refused with the reason.
    const ed::CommandResult refused = s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":1,"falloff":"constant"})"));
    JAGE_CHECK(!refused.ok && refused.error.find("disk full") != std::string::npos);

    // Save pending strokes as copies (both into KeptStore and into an explicit folder).
    const ed::CommandResult copies_kept = s.run("terrain.writes.save_copies");
    JAGE_CHECK(copies_kept.ok && copies_kept.value.find("id") != nullptr && copies_kept.value.find("count")->as_int() == 1);
    const std::string copy_dir = p::join(w.folder, "rescued-copies");
    const ed::CommandResult copies_dir = s.run("terrain.writes.save_copies", json(R"({"folder":"rescued-copies"})"));
    JAGE_CHECK(copies_dir.ok && p::exists(p::join(copy_dir, "scenes/world/chunks/000_000/terrain.sculpt")) && p::exists(p::join(copy_dir, "manifest.json")));

    // Undo back past the two good strokes and take the failed stroke straight out of the queue, then save.
    JAGE_CHECK(s.run("edit.undo").ok && s.run("edit.undo").ok && s.run("edit.undo").ok);
    JAGE_CHECK(kept->failures("world").empty() && s.run("scene.save").ok && w.hash() == before && kept_folders(w) == 0);

    // Fail 000_000 again, then retry once disk is writable.
    fail_write = true;
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1);
    fail_write = false;
    JAGE_CHECK(s.run("terrain.writes.retry").ok && kept->failures("world").empty() && p::exists(p::join(w.tile(0, 0), tr::kSculptFile)));
    JAGE_CHECK(s.run("scene.save").ok && !s.has_unsaved_changes());
}

JAGE_TEST(terrain_unsaved, foreign_change_while_pending_is_refused_asked_kept_and_recoverable) {
    terrain_test::World w("terrain-unsaved-foreign");
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    open(s, w);
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;

    std::atomic<bool> held{true};
    kept->before_files = [&](std::string&) { while (held.load()) p::sleep_ns(200000); return true; };
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    kept->behind = false;

    // Another program writes 000_000/terrain.sculpt while the stroke is waiting.
    tr::Sculpt foreign;
    foreign.samples = 9;
    foreign.set(4, 4, 3.25f);
    const std::string sculpt_path = p::join(w.tile(0, 0), tr::kSculptFile);
    JAGE_CHECK(p::write_file(sculpt_path, tr::sculpt_bytes(foreign)));
    const auto foreign_hash = w.hash();
    held = false;

    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1 && kept->failures("world")[0].outside && w.hash() == foreign_hash);
    JAGE_CHECK(!kept->pending_outside("world").empty() && !kept->changed_outside("world").empty());

    // Plain save refuses without overwriting the foreign file.
    const ed::CommandResult refused = s.run("scene.save");
    JAGE_CHECK(!refused.ok && refused.error.find("000_000/terrain.sculpt") != std::string::npos && w.hash() == foreign_hash);

    // User cancelling ask_overwrite keeps the foreign file untouched.
    int asked = 0;
    s.ask_overwrite = [&](std::string_view) { ++asked; return false; };
    JAGE_CHECK(!s.run("terrain.writes.retry").ok && asked == 1 && w.hash() == foreign_hash);

    // Confirmed overwrite keeps the foreign version in KeptStore and writes our stroke over it.
    s.ask_overwrite = [&](std::string_view) { ++asked; return true; };
    const ed::CommandResult retried = s.run("terrain.writes.retry");
    JAGE_CHECK(retried.ok && asked == 2 && w.hash() != foreign_hash && retried.value.find("kept") != nullptr);
    const std::string kept_id = retried.value.find("kept")->as_string();
    JAGE_CHECK(s.run("scene.save").ok && !s.has_unsaved_changes());

    // project.recover from=<kept_id> puts the foreign file back byte for byte.
    JAGE_CHECK(s.run("project.recover", json((std::string(R"({"from":")") + kept_id + R"(","overwrite":true})").c_str())).ok && w.hash() == foreign_hash);

    // Undo of a foreign-changed pending stroke drops it cleanly and leaves the foreign file untouched.
    held = true;
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":1,"falloff":"constant"})")).ok);
    kept->behind = false;
    foreign.set(5, 5, 4.5f);
    JAGE_CHECK(p::write_file(sculpt_path, tr::sculpt_bytes(foreign)));
    const auto foreign2 = w.hash();
    held = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1 && kept->failures("world")[0].outside);
    JAGE_CHECK(s.run("edit.undo").ok && kept->failures("world").empty() && w.hash() == foreign2);
}

JAGE_TEST(terrain_unsaved, two_worlds_scoped_discard_keeps_other_world_and_drops_unwritten_kept_copy) {
    terrain_test::World w("terrain-unsaved-two-behind");
    second_world(w);
    const std::string flat_other = sculpt_of(w, "other");
    const std::string flat_world = sculpt_of(w, "world");
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    s.autosave_enabled = false;
    std::string error;
    JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("other", error) != nullptr && s.run("terrain.raise", json(kRaise)).ok);
    const std::string stroked_other = sculpt_of(w, "other");
    JAGE_CHECK(stroked_other != flat_other);

    // Open world streamed and fail its Kept::put so its kept copy is never written.
    JAGE_CHECK(s.open_scene("world", error) != nullptr);
    s.set_active("world");
    (void)s.begin_world_editing("world");
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;
    std::atomic<bool> fail_kept{true};
    kept->before_kept = [&](std::string& why) { if (fail_kept.load()) { why = "cache full"; return false; } return true; };
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1 && sculpt_of(w, "world") == flat_world);

    // Discarding "other" restores "other" and leaves "world"'s pending stroke intact.
    s.set_active("other");
    JAGE_CHECK(s.run("scene.close", json(R"({"discard":true})")).ok);
    JAGE_CHECK(sculpt_of(w, "other") == flat_other && kept->failures("world").size() == 1 && s.has_unsaved_changes("world"));

    // Discarding "world" drops its unwritten entry cleanly; a later stroke + discard works with no missing-copy error.
    s.set_active("world");
    JAGE_CHECK(s.run("world.close", json(R"({"discard":true})")).ok && kept->failures("world").empty() && sculpt_of(w, "world") == flat_world);
    fail_kept = false;
    JAGE_CHECK(s.open_scene("world", error) != nullptr);
    s.set_active("world");
    (void)s.begin_world_editing("world");
    JAGE_CHECK(s.run("terrain.raise", json(kRaise)).ok && sculpt_of(w, "world") != flat_world);
    JAGE_CHECK(s.run("world.close", json(R"({"discard":true})")).ok && sculpt_of(w, "world") == flat_world && kept_folders(w) == 0);
}

JAGE_TEST(terrain_unsaved, crash_between_release_and_write_and_quit_during_pending_write) {
    terrain_test::World w("terrain-unsaved-crash-behind");
    const auto before = w.hash();
    const jage::jobs::ScopedStart jobs(2);
    std::string error;

    // Part A: crash between release and write drops only the unwritten stroke and leaves earlier committed work recoverable.
    jage::core::Sha256 after1;
    {
        ed::TerrainUnsaved kept(w.project);
        write(w, kept, prepared(w, tr::Brush::Raise, 4, 4, 6, 2));
        after1 = w.hash();
        JAGE_CHECK(after1 != before);
        kept.before_files = [](std::string& why) { why = "process killed"; return false; };
        JAGE_CHECK(kept.write("world", prepared(w, tr::Brush::Raise, 12, 12, 6, 2), true, error, true));
        for (const jage::test::HangDeadline wait(10); wait.open() && kept.failures("world").empty();) p::sleep_ns(1000000);
        JAGE_CHECK(kept.failures("world").size() == 1 && w.hash() == after1);
    }
    {
        ed::TerrainUnsaved next(w.project);
        JAGE_CHECK(next.recoverable().size() == 1 && next.recover(true, host(w), false, error) && w.hash() == after1);
        JAGE_CHECK(next.discard({}, host(w), false, error) && w.hash() == before && kept_folders(w) == 0);
    }

    // Part B: normal quit during an in-flight write settles the pending stroke to disk before releasing the session lock.
    jage::core::Sha256 after_quit;
    {
        ed::TerrainUnsaved kept(w.project);
        std::atomic<bool> held{true};
        kept.before_files = [&](std::string&) { while (held.load()) p::sleep_ns(200000); return true; };
        JAGE_CHECK(kept.write("world", prepared(w, tr::Brush::Raise, 8, 8, 12, 2), true, error, true));
        std::thread releaser([&] { p::sleep_ns(30000000); held = false; });
        JAGE_CHECK(kept.settle({}, error));
        releaser.join();
        after_quit = w.hash();
        JAGE_CHECK(after_quit != before);
    }
    {
        ed::TerrainUnsaved next(w.project);
        JAGE_CHECK(next.recoverable().size() == 1 && next.recover(true, host(w), false, error) && w.hash() == after_quit);
        JAGE_CHECK(next.discard({}, host(w), false, error) && w.hash() == before && kept_folders(w) == 0);
    }
}


JAGE_TEST(terrain_unsaved, build_and_world_index_refuse_failed_write_then_undo_and_build_matches_fresh_bake) {
    terrain_test::World w("terrain-unsaved-build-refuse"), clean("terrain-unsaved-build-clean");
    const jage::test::TempDir runtime_dir("terrain-unsaved-build-rt", false);
    const std::string runtime = runtime_dir.path();
    JAGE_CHECK(p::create_directories(runtime) &&
               p::write_text(p::join(runtime, "runtime.json"),
                             "{\"platform\": \"" + jage::build::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n") &&
               p::write_text(p::join(runtime, "jage-player"), "stand-in"));
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s;
    open(s, w);
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;

    std::atomic<bool> fail_write{true};
    kept->before_files = [&](std::string& why) {
        if (fail_write.load()) { why = "disk full"; return false; }
        return true;
    };
    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(R"({"x":2,"z":2,"radius":3,"strength":2,"falloff":"constant"})")).ok);
    kept->behind = false;
    for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept->failures("world").size() == 1);

    // Direct build_world_index must refuse while pending terrain bytes are active.
    jage::streaming::BuildResult idx_res;
    std::string error;
    JAGE_CHECK(!jage::streaming::build_world_index(w.project, "world", {}, idx_res, error));
    JAGE_CHECK(error.find("pending") != std::string::npos);

    // build.run must refuse and must not bake pending bytes into cache/derived under disk keys.
    const std::string out_bad = p::join(w.folder, "out-bad");
    const ed::CommandResult bad_build = s.run("build.run", json((std::string(R"({"platform":")") + jage::build::host_platform() + R"(","runtime":")" + runtime + R"(","out":")" + out_bad + R"("})").c_str()));
    JAGE_CHECK(!bad_build.ok && (bad_build.error.find("disk full") != std::string::npos || bad_build.error.find("pending") != std::string::npos));

    // Undo takes the failed stroke out; subsequent build and pack match a clean build byte for byte.
    JAGE_CHECK(s.run("edit.undo").ok && kept->failures("world").empty());
    fail_write = false;
    const std::string out_good = p::join(w.folder, "out-good");
    const ed::CommandResult good_build = s.run("build.run", json((std::string(R"({"platform":")") + jage::build::host_platform() + R"(","runtime":")" + runtime + R"(","out":")" + out_good + R"("})").c_str()));
    JAGE_CHECK(good_build.ok);

    ed::Session clean_s;
    open(clean_s, clean);
    const std::string out_clean = p::join(clean.folder, "out-clean");
    JAGE_CHECK(clean_s.run("build.run", json((std::string(R"({"platform":")") + jage::build::host_platform() + R"(","runtime":")" + runtime + R"(","out":")" + out_clean + R"("})").c_str())).ok);

    jage::streaming::PackResult pr_good, pr_clean;
    JAGE_CHECK(jage::streaming::pack_world(w.project, "world", jage::streaming::PackageTarget::Client, 1, pr_good, error));
    JAGE_CHECK(jage::streaming::pack_world(clean.project, "world", jage::streaming::PackageTarget::Client, 1, pr_clean, error));
    for (const char* chunk : {"000_000", "001_000", "000_001", "001_001"}) {
        std::vector<std::uint8_t> a, b;
        JAGE_CHECK(p::read_file(jage::streaming::packed_package_path(w.project, "world", jage::streaming::PackageTarget::Client, chunk), a));
        JAGE_CHECK(p::read_file(jage::streaming::packed_package_path(clean.project, "world", jage::streaming::PackageTarget::Client, chunk), b));
        JAGE_CHECK(jage::core::sha256(a) == jage::core::sha256(b));
    }
}

JAGE_TEST(terrain_unsaved, settle_chunks_runs_blocking_closure_and_refused_redo_keeps_stack_entry) {
    terrain_test::World w("terrain-unsaved-closure"), twin("terrain-unsaved-closure-twin");
    const jage::jobs::ScopedStart jobs(2);
    ed::Session s, ts;
    open(s, w);
    open(ts, twin);
    ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
    JAGE_CHECK(kept != nullptr);
    if (kept == nullptr) return;

    // Hold step C on chunk 000_000 in before_kept so C is running on the worker while A (001_000) and B (001_000+001_001) wait.
    std::atomic<bool> held_c{true}, c_entered{false};
    std::atomic<int> kept_calls{0};
    kept->before_kept = [&](std::string&) {
        if (kept_calls.fetch_add(1) == 0) {
            c_entered.store(true);
            while (held_c.load()) p::sleep_ns(200000);
        }
        return true;
    };

    const char* const kStrokeC = R"({"x":2,"z":2,"radius":2,"strength":1,"falloff":"constant"})";
    const char* const kStrokeA = R"({"x":14,"z":2,"radius":2,"strength":1,"falloff":"constant"})";
    const char* const kStrokeB = R"({"x":12,"z":8,"radius":6,"strength":1,"falloff":"constant"})";
    const char* const kStrokeR = R"({"x":14,"z":14,"radius":2,"strength":2,"falloff":"constant"})";

    JAGE_CHECK(ts.run("terrain.raise", json(kStrokeC)).ok);
    JAGE_CHECK(ts.run("terrain.raise", json(kStrokeA)).ok);
    JAGE_CHECK(ts.run("terrain.raise", json(kStrokeB)).ok);
    JAGE_CHECK(ts.run("terrain.raise", json(kStrokeR)).ok);

    kept->behind = true;
    JAGE_CHECK(s.run("terrain.raise", json(kStrokeC)).ok);
    for (const jage::test::HangDeadline wait(10); wait.open() && !c_entered.load();) p::sleep_ns(500000);
    JAGE_CHECK(c_entered.load());
    JAGE_CHECK(s.run("terrain.raise", json(kStrokeA)).ok);
    JAGE_CHECK(s.run("terrain.raise", json(kStrokeB)).ok);
    JAGE_CHECK(s.run("terrain.raise", json(kStrokeR)).ok);
    kept->behind = false;

    // Undo R (taken straight out of queue), then redo R (not late): settle_chunks for 001_001 must settle closure {A, B} while C stays held.
    JAGE_CHECK(s.undo().ok);
    const sc::Result redone = s.redo();
    JAGE_CHECK(redone.ok && redone.warning.empty());

    held_c = false;
    std::string error;
    JAGE_CHECK(kept->settle({}, error) && w.hash() == twin.hash());

    // A refused redo leaves the undo entry on the redo stack instead of moving it to undo.
    kept->before_kept = nullptr;
    JAGE_CHECK(s.undo().ok);
    const std::size_t undo_before = s.active()->undo->undo_count();
    const std::size_t redo_before = s.active()->undo->redo_count();
    JAGE_CHECK(redo_before == 1);
    const std::string sculpt_r = p::join(w.tile(1, 1), tr::kSculptFile);
    std::vector<std::uint8_t> saved_r;
    const bool had_r = p::exists(sculpt_r);
    if (had_r) JAGE_CHECK(p::read_file(sculpt_r, saved_r));
    tr::Sculpt foreign;
    foreign.samples = 9;
    foreign.set(5, 5, 7.25f);
    JAGE_CHECK(p::write_file(sculpt_r, tr::sculpt_bytes(foreign)));

    const sc::Result refused = s.redo();
    JAGE_CHECK(!refused.ok && refused.kept);
    JAGE_CHECK(s.active()->undo->undo_count() == undo_before && s.active()->undo->redo_count() == redo_before);

    // Restoring the file lets the kept redo entry succeed cleanly.
    if (had_r) JAGE_CHECK(p::write_file(sculpt_r, saved_r));
    else JAGE_CHECK(p::remove_file(sculpt_r));
    const sc::Result recovered = s.redo();
    JAGE_CHECK(recovered.ok && w.hash() == twin.hash());
}

JAGE_TEST(terrain_unsaved, record_rewrite_while_other_world_has_open_step_preserves_recovery) {
    terrain_test::World w("terrain-unsaved-rewrite-s1");
    second_world(w);
    const jage::jobs::ScopedStart jobs(2);
    std::string error;

    // Part A: world A has committed stroke 1 plus 2-chunk border stroke 2 failed after Kept::put; saving world B rewrites record.jsonl.
    std::string rec_copy_dir;
    std::vector<std::uint8_t> sculpt_000_after1;
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("world", error) != nullptr && s.open_scene("other", error) != nullptr);
        s.set_active("world");
        JAGE_CHECK(s.run("terrain.raise", json(R"({"x":4,"z":4,"radius":4,"strength":1,"falloff":"constant"})")).ok);
        JAGE_CHECK(p::read_file(p::join(w.tile(0, 0), tr::kSculptFile), sculpt_000_after1));
        s.set_active("other");
        JAGE_CHECK(s.run("terrain.raise", json(R"({"x":4,"z":4,"radius":4,"strength":1,"falloff":"constant"})")).ok);
        s.set_active("world");
        ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
        JAGE_CHECK(kept != nullptr);
        if (kept == nullptr) return;

        // Fail border stroke 2 on world after Kept::put, before files commit.
        kept->before_files = [](std::string& why) { why = "disk full"; return false; };
        kept->behind = true;
        JAGE_CHECK(s.run("terrain.raise", json(R"({"x":8,"z":4,"radius":4,"strength":2,"falloff":"constant"})")).ok);
        kept->behind = false;
        for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
        JAGE_CHECK(kept->failures("world").size() == 1);

        // Save "other": calls remove_entries -> write_record(own_) while world's border stroke is between Kept::put and commit.
        s.set_active("other");
        JAGE_CHECK(s.run("scene.save").ok);

        // Snapshot the recovery folder before closing to simulate a hard crash right after save("other").
        std::string rec_root;
        JAGE_CHECK(w.project.cache_file("recovery/terrain", rec_root, error));
        std::vector<p::FileInfo> list;
        JAGE_CHECK(p::list_directory(rec_root, list) && list.size() == 1);
        const std::string live_rec = p::join(rec_root, list[0].name);
        rec_copy_dir = p::join(w.folder, "snap-rec");
        JAGE_CHECK(p::create_directories(rec_copy_dir));
        std::vector<p::FileInfo> files;
        JAGE_CHECK(p::list_directory(live_rec, files));
        for (const p::FileInfo& fi : files) {
            if (fi.name == "lock" || fi.directory) continue;
            std::vector<std::uint8_t> bytes;
            JAGE_CHECK(p::read_file(p::join(live_rec, fi.name), bytes) && p::write_file(p::join(rec_copy_dir, fi.name), bytes));
        }

        s.set_active("world");
        JAGE_CHECK(s.run("edit.undo").ok);
        JAGE_CHECK(s.run("scene.close", json(R"({"discard":true})")).ok);
    }

    // Check the snapshotted record directly: world's open border stroke must keep last != next and latest == true.
    {
        std::string rec_text;
        JAGE_CHECK(p::read_text(p::join(rec_copy_dir, "record.jsonl"), rec_text));
        j::Value line;
        j::ParseError pe;
        const std::size_t nl = rec_text.find('\n');
        JAGE_CHECK(nl != std::string::npos && j::parse(std::string_view(rec_text).substr(0, nl), line, pe));
        const j::Value* files_arr = line.find("files");
        JAGE_CHECK(files_arr != nullptr && files_arr->type() == j::Type::Array && files_arr->as_array().size() == 2);
        std::size_t open_entries = 0;
        if (files_arr != nullptr && files_arr->type() == j::Type::Array) {
            for (const j::Value& f : files_arr->as_array()) {
                const j::Value* last_v = f.find("last");
                const j::Value* next_v = f.find("next");
                const j::Value* latest_v = f.find("latest");
                if (last_v != nullptr && next_v != nullptr && latest_v != nullptr &&
                    last_v->as_string() != next_v->as_string() && latest_v->as_bool()) {
                    ++open_entries;
                }
            }
        }
        JAGE_CHECK(open_entries == 2);
    }

    // Simulate real crash recovery: disk holds stroke 1 (000_000 present, 001_000 absent) and crashed recovery folder holds the snapshot.
    JAGE_CHECK(p::write_file(p::join(w.tile(0, 0), tr::kSculptFile), sculpt_000_after1));
    const auto disk_after1 = w.hash();
    std::string rec_root;
    JAGE_CHECK(w.project.cache_file("recovery/terrain", rec_root, error));
    const std::string crash_dir = p::join(rec_root, "crashed");
    JAGE_CHECK(p::create_directories(crash_dir));
    std::vector<p::FileInfo> snap_files;
    JAGE_CHECK(p::list_directory(rec_copy_dir, snap_files));
    for (const p::FileInfo& fi : snap_files) {
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(p::join(rec_copy_dir, fi.name), bytes) && p::write_file(p::join(crash_dir, fi.name), bytes));
    }
    {
        ed::TerrainUnsaved next(w.project);
        JAGE_CHECK(next.recoverable().size() == 1);
        JAGE_CHECK(next.left_changed_outside().empty());
        JAGE_CHECK(next.recover(true, host(w), false, error) && w.hash() == disk_after1);
        JAGE_CHECK(next.discard({}, host(w), false, error));
    }
    JAGE_CHECK(p::remove_directory(rec_copy_dir));

    // Part B: world A has a new file waiting BEFORE Kept::put (failed in before_kept); saving world B must not record it or orphan it later.
    {
        ed::Session s;
        s.autosave_enabled = false;
        JAGE_CHECK(s.open_project(w.folder, error) && s.open_scene("world", error) != nullptr && s.open_scene("other", error) != nullptr);
        s.set_active("other");
        JAGE_CHECK(s.run("terrain.raise", json(R"({"x":4,"z":4,"radius":4,"strength":1,"falloff":"constant"})")).ok);
        s.set_active("world");
        ed::TerrainUnsaved* kept = ed::terrain_unsaved(s);
        JAGE_CHECK(kept != nullptr);
        if (kept == nullptr) return;
        std::atomic<bool> fail_kept{true};
        kept->before_kept = [&](std::string& why) { if (fail_kept.load()) { why = "cache full"; return false; } return true; };
        kept->behind = true;
        JAGE_CHECK(s.run("terrain.raise", json(R"({"x":4,"z":4,"radius":4,"strength":1,"falloff":"constant"})")).ok);
        kept->behind = false;
        for (const jage::test::HangDeadline wait(10); wait.open() && kept->failures("world").empty();) p::sleep_ns(1000000);
        JAGE_CHECK(kept->failures("world").size() == 1);
        s.set_active("other");
        JAGE_CHECK(s.run("scene.save").ok);
        // Now allow Kept::put and retry world: its line must append cleanly and discard must put world back to flat.
        fail_kept = false;
        s.set_active("world");
        JAGE_CHECK(s.run("terrain.writes.retry").ok && kept->failures("world").empty());
        JAGE_CHECK(s.run("scene.close", json(R"({"discard":true})")).ok);
    }
}

JAGE_TEST(terrain_unsaved, two_steps_in_flight_never_interleave_record_line_and_file_commit) {
    terrain_test::World w("terrain-unsaved-interleave-s2");
    second_world(w);
    const jage::jobs::ScopedStart jobs(2);
    ed::TerrainUnsaved kept(w.project);
    std::string error;

    std::atomic<bool> a_in_files{false}, a_done{false}, overlapped{false};
    kept.before_files_paths = [&](std::span<const std::string> paths, std::string&) {
        const bool is_a = !paths.empty() && paths[0].find("scenes/world/") != std::string::npos;
        if (is_a) {
            a_in_files.store(true);
            p::sleep_ns(60000000);
            a_done.store(true);
        } else if (a_in_files.load() && !a_done.load()) {
            overlapped.store(true);
        }
        return true;
    };

    tr::Stroke s;
    s.brush = tr::Brush::Raise; s.x = 4; s.z = 4; s.radius = 4; s.strength = 1; s.falloff = tr::Falloff::Constant;
    tr::StrokeEdit edit_a, edit_b;
    JAGE_CHECK(tr::prepare_stroke(w.directory, w.terrain, w.grid, s, edit_a, error, w.project.resolved_root().get()));
    std::string other_dir;
    JAGE_CHECK(w.project.scene_path("other", "", other_dir, error));
    JAGE_CHECK(tr::prepare_stroke(other_dir, w.terrain, w.grid, s, edit_b, error, w.project.resolved_root().get()));

    JAGE_CHECK(kept.write("world", edit_a, true, error, true));
    for (const jage::test::HangDeadline wait(10); wait.open() && !a_in_files.load();) p::sleep_ns(500000);
    JAGE_CHECK(a_in_files.load());

    // While worker holds step A between Kept::put and commit, frame thread writes step B on "other".
    JAGE_CHECK(kept.write("other", edit_b, true, error, false));
    JAGE_CHECK(!overlapped.load() && a_done.load());
    JAGE_CHECK(kept.save({}, error));
}

// Discarding unsaved terrain checks the disk even while WritesBehind holds a queued or failed step for the tile.
JAGE_TEST(terrain_unsaved, discard_refuses_an_outside_change_while_a_stroke_is_queued_in_writes_behind) {
    terrain_test::World w("terrain-unsaved-queued-discard");
    const auto original = w.hash();
    const jage::jobs::ScopedStart jobs(2);
    ed::TerrainUnsaved kept(w.project);
    std::string error;

    // First stroke commits so the tile is tracked with an original copy.
    write(w, kept, prepared(w, tr::Brush::Raise, 4, 4, 4, 1.0f));
    JAGE_CHECK(w.hash() != original);

    // Second stroke fails on a non-outside error so WritesBehind holds the path without marking failed_outside.
    kept.before_files = [](std::string& why) { why = "disk busy"; return false; };
    JAGE_CHECK(kept.write("world", prepared(w, tr::Brush::Raise, 6, 6, 4, 1.0f), true, error, true));
    for (const jage::test::HangDeadline wait(10); wait.open() && kept.failures("world").empty();) p::sleep_ns(1000000);
    JAGE_CHECK(kept.failures("world").size() == 1 && !kept.failures("world")[0].outside);

    // Another program now writes different bytes to the tile on disk.
    tr::Sculpt foreign;
    foreign.samples = 9;
    foreign.set(4, 4, 7.5f);
    JAGE_CHECK(p::write_file(p::join(w.tile(0, 0), tr::kSculptFile), tr::sculpt_bytes(foreign)));
    const auto foreign_hash = w.hash();

    JAGE_CHECK(!kept.changed_outside("world").empty());
    JAGE_CHECK(!kept.check_discard("world", false, error) && error.find("another program changed") != std::string::npos);
    JAGE_CHECK(!kept.discard("world", host(w), false, error) && w.hash() == foreign_hash);

    // Explicit overwrite_outside restores the original tile and keeps the foreign content in KeptStore.
    JAGE_CHECK(kept.discard("world", host(w), true, error) && w.hash() == original);
    JAGE_CHECK(!kept.take_kept().empty() && !dropped(w).empty());
}

// Each queued step in WritesBehind runs under the caller that added it, regardless of who started the drain or called settle.
JAGE_TEST(terrain_unsaved, writes_behind_runs_each_step_with_the_caller_that_queued_it) {
    const jage::jobs::ScopedStart jobs(2);
    const jage::test::TempDir dir("wb-caller");
    const std::string dir_a = dir.child("a"), dir_b = dir.child("b"), outside = dir.child("outside");
    JAGE_CHECK(p::create_directories(dir_a) && p::create_directories(dir_b) && p::create_directories(outside));
    const std::string res_a = p::resolved_path(dir_a), res_b = p::resolved_path(dir_b);
    const auto held = [] {
        const p::Confinement* c = p::confinement();
        return std::string(jage::core::mcp_call() ? "call" : "person") + " " +
               (c == nullptr ? "free" : c->folders.empty() ? "nothing" : c->folders.front()) +
               (ed::mcp_roots() != nullptr ? " roots" : "");
    };
    const std::string person = "person free";
    const std::string call_a = "call " + res_a + " roots";
    const std::string call_b = "call " + res_b + " roots";
    const ed::McpRoots roots;
    ed::WritesBehind queue("A test write is");
    std::string error;

    // Case A: person starts the drain; an MCP caller adds step 2 while step 1 holds the drain job.
    {
        std::atomic<bool> in_first{false}, go{false};
        std::string seen1, seen2;
        ed::WritesBehind::Step s1;
        s1.world = "w";
        s1.paths = {"scenes/w/chunks/000_000/terrain.sculpt"};
        s1.chunks = {"scenes/w/chunks/000_000"};
        s1.run = [&](std::string&, bool&, std::vector<std::string>&) {
            seen1 = held();
            in_first.store(true, std::memory_order_release);
            const jage::test::HangDeadline wait(10.0);
            while (!go.load(std::memory_order_acquire) && wait.open()) p::sleep_ns(1'000'000);
            return true;
        };
        (void)queue.add(std::move(s1));
        const jage::test::HangDeadline wait(10.0);
        while (!in_first.load(std::memory_order_acquire) && wait.open()) p::sleep_ns(1'000'000);
        JAGE_CHECK(in_first.load(std::memory_order_acquire));
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            const p::ConfinementScope confine({{res_a}, {}});
            ed::WritesBehind::Step s2;
            s2.world = "w";
            s2.paths = {"scenes/w/chunks/000_000/terrain.sculpt"};
            s2.chunks = {"scenes/w/chunks/000_000"};
            s2.run = [&](std::string&, bool&, std::vector<std::string>&) { seen2 = held(); return true; };
            (void)queue.add(std::move(s2));
        }
        go.store(true, std::memory_order_release);
        JAGE_CHECK(queue.settle("w", error) && queue.idle("w"));
        if (seen1 != person || seen2 != call_a) std::printf("    Case A: seen1=[%s] seen2=[%s] want2=[%s]\n", seen1.c_str(), seen2.c_str(), call_a.c_str());
        JAGE_CHECK(seen1 == person && seen2 == call_a);
    }

    // Case B: MCP caller A starts the drain; a person and MCP caller B queue behind it.
    {
        std::atomic<bool> in_first{false}, go{false};
        std::string seen1, seen2, seen3;
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            const p::ConfinementScope confine({{res_a}, {}});
            ed::WritesBehind::Step s1;
            s1.world = "w";
            s1.paths = {"scenes/w/chunks/000_000/terrain.sculpt"};
            s1.chunks = {"scenes/w/chunks/000_000"};
            s1.run = [&](std::string&, bool&, std::vector<std::string>&) {
                seen1 = held();
                in_first.store(true, std::memory_order_release);
                const jage::test::HangDeadline wait(10.0);
                while (!go.load(std::memory_order_acquire) && wait.open()) p::sleep_ns(1'000'000);
                return true;
            };
            (void)queue.add(std::move(s1));
        }
        const jage::test::HangDeadline wait(10.0);
        while (!in_first.load(std::memory_order_acquire) && wait.open()) p::sleep_ns(1'000'000);
        JAGE_CHECK(in_first.load(std::memory_order_acquire));
        {
            ed::WritesBehind::Step s2;
            s2.world = "w";
            s2.paths = {"scenes/w/chunks/000_000/terrain.sculpt"};
            s2.chunks = {"scenes/w/chunks/000_000"};
            s2.run = [&](std::string&, bool&, std::vector<std::string>&) { seen2 = held(); return true; };
            (void)queue.add(std::move(s2));
        }
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            const p::ConfinementScope confine({{res_b}, {}});
            ed::WritesBehind::Step s3;
            s3.world = "w";
            s3.paths = {"scenes/w/chunks/000_000/terrain.sculpt"};
            s3.chunks = {"scenes/w/chunks/000_000"};
            s3.run = [&](std::string&, bool&, std::vector<std::string>&) { seen3 = held(); return true; };
            (void)queue.add(std::move(s3));
        }
        go.store(true, std::memory_order_release);
        JAGE_CHECK(queue.settle("w", error) && queue.idle("w"));
        if (seen1 != call_a || seen2 != person || seen3 != call_b) {
            std::printf("    Case B: seen1=[%s] seen2=[%s] seen3=[%s]\n", seen1.c_str(), seen2.c_str(), seen3.c_str());
        }
        JAGE_CHECK(seen1 == call_a && seen2 == person && seen3 == call_b);
    }

    // Case C: a confined step that failed stays confined when settled by a person.
    {
        const std::string target = p::join(outside, "blocked.bin");
        std::uint64_t step_id = 0;
        {
            const jage::core::McpCallScope as_call;
            const ed::McpRootsScope as_roots(&roots);
            const p::ConfinementScope confine({{res_a}, {}});
            ed::WritesBehind::Step s;
            s.world = "w";
            s.paths = {"scenes/w/chunks/001_000/terrain.sculpt"};
            s.chunks = {"scenes/w/chunks/001_000"};
            s.run = [target](std::string& why, bool&, std::vector<std::string>&) {
                if (!p::write_text(target, "nope")) { why = "confined"; return false; }
                return true;
            };
            step_id = queue.add(std::move(s));
        }
        error.clear();
        const bool settled = queue.settle("w", error, true);
        if (settled || p::exists(target)) std::printf("    Case C: settled=%d exists=%d err=%s\n", static_cast<int>(settled), static_cast<int>(p::exists(target)), error.c_str());
        JAGE_CHECK(!settled && !p::exists(target));
        std::function<void()> cancel_cb;
        JAGE_CHECK(queue.cancel_step(step_id, cancel_cb) == ed::WritesBehind::CancelResult::Cancelled && queue.idle("w"));
    }
}
