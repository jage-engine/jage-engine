// File transactions (manual 14): refused as a whole, rolled back from any point, undone without touching a later edit.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#if defined(__APPLE__)
#include <fcntl.h>
#include <sys/param.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <linux/capability.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "jage/core/content_hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/file_transaction.hpp"
#include "jage/editor/kept_store.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/engine_pin.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/open_folder.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;
using Tree = std::map<std::string, std::string>;

struct Folder {
    jage::test::TempDir dir;
    ed::FileTransactionHost host;
    explicit Folder(const char* tag) : dir(tag) {
        (void)p::create_directories(dir.child("p"));
        host.root = std::make_shared<const p::ResolvedRoot>(dir.child("p"));
        host.kept = dir.child("kept");
    }
    [[nodiscard]] std::string at(std::string_view path) const { return p::join(dir.child("p"), path); }
    void write(std::string_view path, std::string_view text) const { JAGE_CHECK(p::create_directories(p::parent_path(at(path))) && p::write_text(at(path), text)); }
    [[nodiscard]] std::string text(std::string_view path) const { std::string t; return p::read_text(at(path), t) ? t : std::string("(none)"); }
    [[nodiscard]] jage::core::ContentHash hash(std::string_view path) const { return jage::core::content_hash(text(path)); }
    // every file with its bytes, every folder with a slash
    [[nodiscard]] Tree tree() const {
        Tree out;
        const std::function<void(const std::string&)> walk = [&](const std::string& rel) {
            std::vector<p::FileInfo> all;
            (void)p::list_directory(rel.empty() ? dir.child("p") : at(rel), all);
            for (const p::FileInfo& f : all) {
                const std::string path = rel.empty() ? f.name : rel + "/" + f.name;
                if (f.directory) { out[path + "/"]; walk(path); } else out[path] = text(path);
            }
        };
        walk({});
        return out;
    }
    // a move of a folder, a rewritten reference, a changed value, a new file in a new folder, a removed folder
    void fill() const {
        write("looks/base.png", "pixels");
        write("looks/deep/skin.material.json", "{\"map\": \"looks/base.png\",  \"gloss\": 0.5}\n");
        write("settings.json", "{\n  \"icon\": \"looks/base.png\", \"layers\": [\"a\", \"b\"]\n}\n");
        write("old/one.txt", "one");
        write("old/two/three.txt", "three");
    }
    [[nodiscard]] ed::FilePlan plan() const {
        ed::FilePlan plan("Move looks");
        plan.move("looks", "kept/looks");
        plan.write("kept/looks/deep/skin.material.json", "{\"map\": \"kept/looks/base.png\",  \"gloss\": 0.5}\n", hash("looks/deep/skin.material.json"));
        plan.change("settings.json", {{"/icon", j::Value("looks/base.png"), j::Value("kept/looks/base.png")}});
        plan.write("new/folder/made.txt", "made");
        plan.remove("old");
        return plan;
    }
};
void print(const ed::FileResult& r) { if (!r.ok) std::printf("    %s\n", r.text().c_str()); }
// Why a recovery did not bring `want` back: where the run had stopped, what it says, the files that differ and what stands in its entries.
void print_recovery(const Folder& f, const std::string& stopped, const std::vector<ed::FileTransaction::Recovered>& back, const Tree& want) {
    std::printf("    stopped at \"%s\", %zu taken back, %s\n", stopped.c_str(), back.size(), ed::FileTransaction::left_open(f.host) ? "a step is still open" : "no step is open");
    for (const ed::FileTransaction::Recovered& r : back) std::printf("    %s \"%s\": %s, %zu restored, %zu problems, %zu left\n    %s\n", r.id.c_str(), r.what.c_str(), r.result.ok ? "ok" : "not ok", r.restored, r.result.problems.size(), r.result.left.size(), ed::FileTransaction::text(r).c_str());
    const Tree now = f.tree();
    if (now == want) std::printf("    a second look finds every file as it should be\n");
    for (const auto& [path, text] : want) if (const auto it = now.find(path); it == now.end() || it->second != text) std::printf("    %s holds \"%s\" instead of \"%s\"\n", path.c_str(), it == now.end() ? "(not there)" : it->second.c_str(), text.c_str());
    for (const auto& [path, text] : now) if (!want.contains(path)) std::printf("    %s holds \"%s\" and should not be there\n", path.c_str(), text.c_str());
    std::vector<p::FileInfo> kept, files;
    const bool whole = p::list_directory(f.host.kept, kept);
    for (const p::FileInfo& entry : kept) {
        const std::string at = p::join(f.host.kept, entry.name);
        std::string line, journal;
        if (entry.directory && !p::list_directory(at, files)) line += " (not read to its end)";
        if (entry.directory) for (const p::FileInfo& file : files) line += " " + file.name;
        std::printf("    kept/%s:%s\n", entry.name.c_str(), line.c_str());
        if (p::read_text(p::join(at, "journal.json"), journal)) std::printf("    %s\n", journal.c_str());
    }
    if (!whole) std::printf("    kept/ is not read to its end\n");
}
bool names(const std::vector<ed::FileProblem>& all, std::string_view path, std::string_view reason) {
    for (const ed::FileProblem& f : all) if (f.path == path && f.reason.find(reason) != std::string::npos) return true;
    std::printf("    not refused: %.*s\n", static_cast<int>(path.size()), path.data());
    return false;
}
}  // namespace

// One plan with every kind of fault is refused with all of them, and nothing on disk changed.
JAGE_TEST(files, a_plan_is_refused_as_a_whole_with_every_reason) {
    const Folder f("files-plan");
    f.write("a/rock.png", "a");
    f.write("b/rock.png", "b");
    f.write("c/Taken.png", "c");
    f.write("c/data.json", "{\"x\": 1}");
    f.write("locked.txt", "locked");
    JAGE_CHECK(p::set_read_only(f.at("locked.txt")));
    const bool root = p::writable(f.at("locked.txt"));  // root writes it all the same
    const Tree before = f.tree();
    ed::FilePlan plan("Everything wrong");
    plan.move("a/rock.png", "c/rock.png");
    plan.move("b/rock.png", "c/ROCK.png");               // both end at one file
    plan.move("c/data.json", "c/Taken.png");             // taken
    plan.move("c", "c/inner");                           // into itself
    plan.write("a/new.txt", "x", f.hash("a/rock.png"));  // the file it was made from is no more
    plan.write("b/rock.png", "x");                       // exists, and nobody read it
    plan.write("locked.txt", "x", f.hash("locked.txt"));
    plan.remove("../outside");
    plan.remove("gone.txt");
    const std::vector<ed::FileProblem> all = ed::FileTransaction::check(f.host, plan);
    JAGE_CHECK(names(all, "c/ROCK.png", "two steps") && names(all, "c/Taken.png", "already exists") && names(all, "c", "into itself") && names(all, "a/new.txt", "edited in the meantime"));
    JAGE_CHECK(names(all, "b/rock.png", "already exists") && (root || names(all, "locked.txt", "read-only")) && names(all, "gone.txt", "does not exist"));
    JAGE_CHECK(std::any_of(all.begin(), all.end(), [](const ed::FileProblem& x) { return x.path == "../outside"; }));
    ed::FileResult r;
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr && !r.ok && r.problems.size() == all.size() && f.tree() == before);
    ed::FilePlan stale("Stale");
    stale.remove("b/rock.png", f.hash("locked.txt"));  // it was read with another content
    JAGE_CHECK(names(ed::FileTransaction::check(f.host, stale), "b/rock.png", "edited in the meantime"));
    // a name that only changes its case is no taken name, a second file of that name is
    ed::FilePlan letter("Case");
    letter.move("a/rock.png", "a/Rock.png");
    const auto renamed = ed::FileTransaction::apply(f.host, letter, r);
    print(r);
    JAGE_CHECK(renamed != nullptr && f.tree().contains("a/Rock.png") && !f.tree().contains("a/rock.png") && renamed->undo().ok && f.tree() == before);
}

// The whole plan, its undo and its redo; the files keep their layout and their mode.
JAGE_TEST(files, a_plan_is_applied_undone_and_done_again) {
    const Folder f("files-turn");
    f.fill();
    const std::uint32_t mode = p::file_mode(f.at("looks/deep/skin.material.json"));
    const Tree before = f.tree();
    ed::FileResult r;
    const auto step = ed::FileTransaction::apply(f.host, f.plan(), r);
    print(r);
    JAGE_CHECK(step != nullptr);
    if (step == nullptr) return;
    const Tree after = f.tree();
    JAGE_CHECK(f.text("settings.json") == "{\n  \"icon\": \"kept/looks/base.png\", \"layers\": [\"a\", \"b\"]\n}\n" && f.text("kept/looks/deep/skin.material.json") == "{\"map\": \"kept/looks/base.png\",  \"gloss\": 0.5}\n");
    JAGE_CHECK(f.text("new/folder/made.txt") == "made" && !after.contains("old/") && !after.contains("looks/") && p::file_mode(f.at("kept/looks/deep/skin.material.json")) == mode);
    for (int i = 0; i < 2; ++i) {
        r = step->undo();
        print(r);
        JAGE_CHECK(r.ok && f.tree() == before);
        r = step->redo();
        print(r);
        JAGE_CHECK(r.ok && f.tree() == after);
    }
    JAGE_CHECK(!step->redo().ok && step->applied());
    // one file moved and rewritten by the same plan
    ed::FilePlan both("Both");
    both.move("settings.json", "set.json");
    both.write("set.json", "{}", f.hash("settings.json"));
    const auto one = ed::FileTransaction::apply(f.host, both, r);
    print(r);
    JAGE_CHECK(one != nullptr && f.text("set.json") == "{}" && one->undo().ok && f.tree() == after);
}

// A failure at any step, forward and back, leaves the state before it; a process that ends there leaves a journal the next start rolls back.
JAGE_TEST(files, a_failure_or_a_crash_at_any_step_is_rolled_back) {
    for (const bool undoing : {false, true})
        for (const ed::FileFault kind : {ed::FileFault::Fail, ed::FileFault::Crash}) {
            std::size_t stops = 0, recovered = 0;
            for (std::size_t stop = 0;; ++stop) {
                const Folder f("files-fault");
                f.fill();
                const Tree before = f.tree();
                ed::FileResult r;
                std::shared_ptr<ed::FileTransaction> step;
                if (undoing) step = ed::FileTransaction::apply(f.host, f.plan(), r);
                const Tree start = f.tree();
                std::size_t at = 0;
                bool hit = false;
                std::string stopped;
                ed::set_file_fault([&](std::string_view place) { if (hit || at++ != stop) return ed::FileFault::None; hit = true; stopped = place; return kind; });
                if (undoing) r = step->undo(); else step = ed::FileTransaction::apply(f.host, f.plan(), r);
                ed::set_file_fault({});
                if (!hit) { JAGE_CHECK(r.ok); break; }
                ++stops;
                JAGE_CHECK(!r.ok && (undoing || step == nullptr));
                if (kind == ed::FileFault::Fail) {
                    JAGE_CHECK(f.tree() == start);
                    JAGE_CHECK(ed::FileTransaction::recover(f.host).empty());
                    if (undoing) JAGE_CHECK(step->undo().ok && f.tree() == before);
                    continue;
                }
                step.reset();
                const bool began = f.tree() != start;
                const std::vector<ed::FileTransaction::Recovered> back = ed::FileTransaction::recover(f.host);
                // before its journal stands a run has changed nothing
                const bool whole = back.empty() ? !began && f.tree() == start : back.size() == 1 && back.front().what == "Move looks" && back.front().result.ok && f.tree() == before;
                if (!whole) print_recovery(f, stopped, back, back.empty() && !began ? start : before);
                JAGE_CHECK(whole);
                recovered += back.size();
                JAGE_CHECK(ed::FileTransaction::recover(f.host).empty());
            }
            std::printf("    %s, %s: %zu places\n", undoing ? "undo" : "apply", kind == ed::FileFault::Fail ? "failure" : "crash", stops);
            JAGE_CHECK(stops >= 10 && (kind == ed::FileFault::Fail || recovered >= 6));
        }
}

// Files edited after the step: the undo names them and does nothing; asked to, it leaves them or takes them along, and the redo has them again.
JAGE_TEST(files, an_undo_never_overwrites_a_later_edit) {
    const Folder f("files-later");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    const auto step = ed::FileTransaction::apply(f.host, f.plan(), r);
    JAGE_CHECK(step != nullptr);
    if (step == nullptr) return;
    f.write("new/folder/made.txt", "painted over");
    f.write("new/folder/beside.txt", "beside");
    f.write("settings.json", "{\n  \"icon\": \"kept/looks/base.png\", \"layers\": [\"a\", \"b\", \"c\"]\n}\n");
    const Tree edited = f.tree();
    r = step->undo();
    JAGE_CHECK(!r.ok && r.changed_since() && r.problems.size() == 1 && r.problems.front().path == "new/folder/made.txt" && f.tree() == edited);
    // the file stays; of settings.json only the one value goes back
    r = step->undo(ed::OnChange::Leave);
    print(r);
    Tree want = before;
    want["settings.json"] = "{\n  \"icon\": \"looks/base.png\", \"layers\": [\"a\", \"b\", \"c\"]\n}\n";
    want["new/"]; want["new/folder/"];
    want["new/folder/made.txt"] = "painted over";
    want["new/folder/beside.txt"] = "beside";
    JAGE_CHECK(r.ok && f.tree() == want && std::count(r.left.begin(), r.left.end(), "new/folder/made.txt") == 1);
    r = step->redo(ed::OnChange::Leave);
    print(r);
    JAGE_CHECK(r.ok && f.tree() == edited);
    // taken along: gone with the undo, back with the redo
    r = step->undo(ed::OnChange::Replace);
    print(r);
    JAGE_CHECK(r.ok && f.text("new/folder/made.txt") == "(none)" && f.text("new/folder/beside.txt") == "beside");
    r = step->redo();
    print(r);
    JAGE_CHECK(r.ok && f.tree() == edited);
    // something new at the place a move or a removal has to go back to
    f.write("looks/base.png", "from a checkout");
    f.write("old/one.txt", "new");
    const Tree taken = f.tree();
    r = step->undo(ed::OnChange::Replace);
    JAGE_CHECK(!r.ok && !r.changed_since() && r.problems.size() == 2 && f.tree() == taken);
}

namespace {
struct Follows final : ed::FileParticipant {
    bool follows = true;
    explicit Follows(bool from_files) : follows(from_files) {}
    std::optional<ed::FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool, ed::OnChange, std::string&) override { return true; }
    bool follows_files() const noexcept override { return follows; }
};
}  // namespace

// A drag writes one value of one file many times: its steps become one from the first state to the last, and the entries in between are let go.
JAGE_TEST(files, steps_over_the_same_values_become_one_from_the_first_state_to_the_last) {
    const Folder f("files-absorb");
    f.write("paint.json", "{\"gloss\": 0.5, \"tint\": \"red\",  \"layers\": [1, 2]}\n");
    f.write("other.json", "{\"gloss\": 0.5}\n");
    const auto set = [&](const char* file, const char* pointer, j::Value from, j::Value to, std::shared_ptr<ed::FileParticipant> with = nullptr) {
        ed::FilePlan plan("Set");
        plan.change(file, {{pointer, std::move(from), std::move(to)}});
        if (with != nullptr) plan.with(std::move(with));
        ed::FileResult r;
        auto step = ed::FileTransaction::apply(f.host, plan, r);
        print(r);
        JAGE_CHECK(step != nullptr);
        return step;
    };
    const std::string first = f.text("paint.json");
    auto a = set("paint.json", "/gloss", j::Value(0.5), j::Value(0.6));
    auto b = set("paint.json", "/gloss", j::Value(0.6), j::Value(0.7));
    auto c = set("paint.json", "/tint", j::Value("red"), j::Value("blue"));
    if (a == nullptr || b == nullptr || c == nullptr) return;
    const std::string last = f.text("paint.json");
    const ed::KeptStore store(f.host.kept);
    const std::uint64_t held = store.held_bytes();
    const std::string between = p::join(store.path(b->kept_id()), "hold-" + store.owner());
    JAGE_CHECK(held > 0 && p::exists(between) && a->absorb(*b) && a->absorb(*c) && f.text("paint.json") == last);
    b.reset();
    c.reset();
    JAGE_CHECK(!p::exists(between) && store.held_bytes() > 0 && store.held_bytes() < held);
    // one undo gives the first state, one redo the last, as often as asked
    for (int i = 0; i < 2; ++i) {
        ed::FileResult r = a->undo();
        print(r);
        JAGE_CHECK(r.ok && f.text("paint.json") == first && !a->applied());
        r = a->redo();
        print(r);
        JAGE_CHECK(r.ok && f.text("paint.json") == last && a->applied());
    }
    // an edit since is compared with the last state: the value another program set stays, the rest goes back
    f.write("paint.json", "{\"gloss\": 0.9, \"tint\": \"blue\",  \"layers\": [1, 2, 3]}\n");
    ed::FileResult r = a->undo();
    print(r);
    JAGE_CHECK(r.ok && f.text("paint.json") == "{\"gloss\": 0.9, \"tint\": \"red\",  \"layers\": [1, 2, 3]}\n" && std::count(r.left.begin(), r.left.end(), "paint.json /gloss") == 1);
    // a step that is undone takes none, and none takes it
    auto d = set("paint.json", "/tint", j::Value("red"), j::Value("green"));
    JAGE_CHECK(d != nullptr && !a->absorb(*d) && d->undo().ok && d->redo().ok);
    // what came between ends it: another program's edit, another file, a whole content, a state of its own
    auto e = set("paint.json", "/tint", j::Value("green"), j::Value("grey"));
    f.write("paint.json", "{\"gloss\": 0.9, \"tint\": \"grey\",  \"layers\": []}\n");
    auto g = set("paint.json", "/tint", j::Value("grey"), j::Value("white"));
    auto h = set("other.json", "/gloss", j::Value(0.5), j::Value(0.6));
    JAGE_CHECK(d != nullptr && e != nullptr && g != nullptr && h != nullptr && d->absorb(*e) && !d->absorb(*g) && !g->absorb(*h) && !g->absorb(*g));
    ed::FilePlan whole("Whole");
    whole.write("paint.json", "{\"tint\": \"black\"}\n", f.hash("paint.json"));
    const auto w = ed::FileTransaction::apply(f.host, whole, r);
    auto k = set("paint.json", "/tint", j::Value("black"), j::Value("pink"));
    JAGE_CHECK(w != nullptr && k != nullptr && !g->absorb(*w) && !w->absorb(*k));
    auto own = set("paint.json", "/tint", j::Value("pink"), j::Value("teal"), std::make_shared<Follows>(false));
    auto from_files = set("paint.json", "/tint", j::Value("teal"), j::Value("navy"), std::make_shared<Follows>(true));
    auto more = set("paint.json", "/tint", j::Value("navy"), j::Value("gold"), std::make_shared<Follows>(true));
    JAGE_CHECK(own != nullptr && from_files != nullptr && more != nullptr && !k->absorb(*own) && !own->absorb(*from_files) && from_files->absorb(*more));
    // what took none is as it was: each goes back by itself
    more.reset();
    JAGE_CHECK(from_files->undo().ok && own->undo().ok && k->undo().ok && f.text("paint.json") == "{\"tint\": \"black\"}\n" && w->undo().ok && g->undo().ok && f.text("paint.json") == "{\"gloss\": 0.9, \"tint\": \"grey\",  \"layers\": []}\n");
}

// JAGE_FILES_MANY makes the step larger for a measurement; the times are printed, not judged.
JAGE_TEST(files, a_large_step_takes_its_content_from_files) {
    const Folder f("files-many");
    const char* many = std::getenv("JAGE_FILES_MANY");
    const int count = many != nullptr && *many != 0 ? std::atoi(many) : 40;
    const std::string body(many != nullptr ? 400'000 : 400, 'x');
    for (int i = 0; i < count; ++i) { f.write("terrain/t" + std::to_string(i), "now " + std::to_string(i) + body); JAGE_CHECK(p::create_directories(f.dir.child("copies")) && p::write_text(f.dir.child("copies/" + std::to_string(i)), "saved " + std::to_string(i) + body)); }
    const Tree before = f.tree();
    ed::FilePlan plan("Discard");
    for (int i = 0; i < count; ++i) if (i % 10 == 9) plan.remove("terrain/t" + std::to_string(i)); else plan.copy(f.dir.child("copies/" + std::to_string(i)), "terrain/t" + std::to_string(i), f.hash("terrain/t" + std::to_string(i)));
    ed::FileResult r;
    const std::int64_t start = p::monotonic_ns();
    auto step = ed::FileTransaction::apply(f.host, plan, r);
    const std::int64_t end = p::monotonic_ns();
    print(r);
    JAGE_CHECK(step != nullptr && f.text("terrain/t0").starts_with("saved 0") && f.text("terrain/t9") == "(none)");
    if (step == nullptr) return;
    const std::string kept = p::join(f.host.kept, step->kept_id());
    JAGE_CHECK(step->undo().ok && f.tree() == before);
    std::printf("    %d files of %zu bytes: step %.0f ms, undo and compare %.0f ms\n", count, body.size(), static_cast<double>(end - start) / 1e6, static_cast<double>(p::monotonic_ns() - end) / 1e6);
    // the entry outlives the step object, and the step can be opened from it again
    JAGE_CHECK(step->redo().ok);
    const Tree after = f.tree();
    const std::string id = step->kept_id();
    step.reset();
    std::string text;
    JAGE_CHECK(p::read_text(p::join(kept, "files/terrain/t9"), text) && text == before.at("terrain/t9"));
    const auto again = ed::FileTransaction::open(f.host, id, r);
    print(r);
    JAGE_CHECK(again != nullptr && again->applied() && again->undo().ok && f.tree() == before && again->redo().ok && f.tree() == after);
    JAGE_CHECK(ed::FileTransaction::open(f.host, "none", r) == nullptr && !r.ok);
}

// What the trash refuses stays, and so does the rest of the step.
JAGE_TEST(files, a_trash_that_refuses_refuses_the_step) {
    Folder f("files-trash");
    f.fill();
    const Tree before = f.tree();
    std::string seen;
    f.host.trash = [&](const std::string& full, std::string& error) { seen = full; error = "this drive has no trash"; return false; };
    ed::FileResult r;
    const auto plan = [&] { ed::FilePlan x = f.plan(); x.trash = true; return x; };
    const auto refusing = f.host.trash;
    f.host.trash = {};
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && f.tree() == before);
    f.host.trash = refusing;
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && r.text().find("this drive has no trash") != std::string::npos && seen.ends_with("old") && f.tree() == before);
    // one that says yes and leaves the file is no removal either
    f.host.trash = [](const std::string&, std::string&) { return true; };
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && f.tree() == before);
    const std::string bin = f.dir.child("bin");
    f.host.trash = [&](const std::string& full, std::string& error) { return p::create_directories(bin) && p::rename(full, p::join(bin, p::file_name(full)), &error); };
    const auto step = ed::FileTransaction::apply(f.host, plan(), r);
    print(r);
    JAGE_CHECK(step != nullptr && p::exists(p::join(bin, "old/two/three.txt")));
    // the undo needs nothing from the trash
    JAGE_CHECK(p::remove_directory(bin) && step != nullptr && step->undo().ok && f.tree() == before);
}

// A document in memory turns with the files: asked first, turned last, and back when the one after it fails.
JAGE_TEST(files, a_state_in_memory_goes_with_the_files) {
    struct Document final : ed::FileParticipant {
        int value = 0;
        bool edited = false, broken = false;
        std::optional<ed::FileProblem> refuse(bool) const override { return edited ? std::optional<ed::FileProblem>({"scene", "was edited since", true}) : std::nullopt; }
        bool turn(bool forward, ed::OnChange, std::string& error) override { if (broken) { error = "broken"; return false; } value += forward ? 1 : -1; return true; }
    };
    Folder f("files-state");
    f.fill();
    const Tree before = f.tree();
    const auto first = std::make_shared<Document>(), second = std::make_shared<Document>();
    const auto plan = [&] { ed::FilePlan x = f.plan(); x.with(first); x.with(second); return x; };
    ed::FileResult r;
    second->broken = true;
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && first->value == 0 && f.tree() == before);
    second->broken = false;
    std::string play = "play mode runs";
    f.host.refusal = [&] { return play; };
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && r.text().find("play mode runs") != std::string::npos && f.tree() == before);
    play.clear();
    const auto step = ed::FileTransaction::apply(f.host, plan(), r);
    print(r);
    JAGE_CHECK(step != nullptr && first->value == 1 && second->value == 1);
    if (step == nullptr) return;
    const Tree after = f.tree();
    second->edited = true;
    r = step->undo();
    JAGE_CHECK(!r.ok && r.changed_since() && f.tree() == after && first->value == 1);
    second->broken = true;
    JAGE_CHECK(!step->undo(ed::OnChange::Leave).ok && f.tree() == after && first->value == 1);
    second->broken = false;
    JAGE_CHECK(step->undo(ed::OnChange::Leave).ok && f.tree() == before && first->value == 0 && second->value == 0);
}

// Nothing of the project changes before the kept copies and the journal are on the medium.
JAGE_TEST(files, the_way_back_is_flushed_before_the_first_change) {
    const Folder f("files-order");
    f.fill();
    std::vector<std::string> stages;
    const Tree before = f.tree();
    ed::set_file_fault([&](std::string_view at) { stages.emplace_back(at); if (at == "flush" || at == "journal") JAGE_CHECK(stages.size() > 12 || f.tree() == before); return ed::FileFault::None; });
    ed::FileResult r;
    const auto step = ed::FileTransaction::apply(f.host, f.plan(), r);
    ed::set_file_fault({});
    JAGE_CHECK(step != nullptr);
    const auto first = [&](std::string_view name) { return std::find_if(stages.begin(), stages.end(), [&](const std::string& s) { return s.starts_with(name); }) - stages.begin(); };
    JAGE_CHECK(first("space") < first("keep") && first("keep old") < first("flush") && first("flush") + 1 == first("journal") && first("journal") + 1 == first("folder") && first("folder") < first("move"));
}

// Another process: its running step is waited for, then refused; its steps are not rolled back and what it holds is not cleaned.
JAGE_TEST(files, a_step_of_another_process_is_left_alone) {
    const Folder f("files-other");
    f.fill();
    ed::FileResult r;
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr);
    ed::set_file_fault({});
    const Tree half = f.tree();
    const ed::KeptStore store(f.host.kept);
    std::string theirs, error;
    JAGE_CHECK(store.make("main", "theirs", theirs, error) && p::write_text(p::join(store.path(theirs), "hold-1-1"), ""));
    {
        // the two locks another process has while it runs a step
        p::FileLock running, alive;
        JAGE_CHECK(running.acquire(p::join(f.host.kept, "running.lock")) && alive.acquire(p::join(f.host.kept, "owners/1-1.lock")));
        const auto busy = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(busy.size() == 1 && !busy.front().result.ok && busy.front().result.text().find("another editor") != std::string::npos && f.tree() == half);
        ed::FilePlan plan("Mine");
        plan.write("mine.txt", "mine");
        JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr && r.text().find("another editor") != std::string::npos);
        for (std::size_t i = 0; i < ed::KeptStore::kNewest; ++i) { std::string id; JAGE_CHECK(store.make("main", "more", id, error)); }
        JAGE_CHECK(p::exists(store.path(theirs)));
    }
    (void)p::remove_file(p::join(f.host.kept, "owners/1-1.lock"));
    store.clean();
    JAGE_CHECK(!p::exists(store.path(theirs)));
    const auto back = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(back.size() == 1 && back.front().result.ok && f.tree() != half);
}

// A volume without room refuses the plan before anything is copied; a copy on a volume that clones takes none.
JAGE_TEST(files, the_free_space_is_part_of_the_plan) {
    const Folder f("files-space");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    bool kept = false;
    ed::set_file_fault([&](std::string_view at) { kept = kept || at.starts_with("keep"); return at == "space" ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr && !kept && r.text().find("MB free") != std::string::npos && f.tree() == before);
    ed::set_file_fault({});
    bool cloned = false;
    JAGE_CHECK(p::copy_file(f.at("old/one.txt"), f.at("copy.txt"), &cloned) && f.text("copy.txt") == "one" && !p::copy_file(f.at("old/one.txt"), f.at("copy.txt")));
    std::printf("    the copy is %s\n", cloned ? "a clone" : "its own bytes");
    JAGE_CHECK(cloned || !p::clones_files(f.at("old")));
}

// What a crash left and somebody edited since is named with its kept copy; the rest comes back, and the entry stays.
JAGE_TEST(files, a_recovery_that_cannot_restore_a_file_says_so_and_keeps_its_copy) {
    const Folder f("files-stuck");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    ed::set_file_fault([](std::string_view at) { return at.starts_with("remove") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr);
    ed::set_file_fault({});
    f.write("kept/looks/deep/skin.material.json", "edited after the crash");
    const auto back = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(back.size() == 1 && !back.front().result.ok && back.front().result.problems.size() == 1);
    if (back.size() != 1 || back.front().result.problems.size() != 1) return;
    const ed::KeptStore store(f.host.kept);
    const ed::FileProblem& left = back.front().result.problems.front();
    std::printf("    %s: %s\n", left.path.c_str(), left.reason.c_str());
    Tree want = before;
    want["looks/deep/skin.material.json"] = "edited after the crash";
    JAGE_CHECK(left.path == "kept/looks/deep/skin.material.json" && left.reason.find(store.path(back.front().id)) != std::string::npos && f.tree() == want);
    std::string id, error, text;
    for (std::size_t i = 0; i <= ed::KeptStore::kNewest; ++i) JAGE_CHECK(store.make("main", "more", id, error));
    JAGE_CHECK(p::read_text(p::join(store.path(back.front().id), "files/looks/deep/skin.material.json"), text) && text == before.at("looks/deep/skin.material.json"));
    JAGE_CHECK(ed::FileTransaction::recover(f.host).empty());
}

// No process has the number 4199999: Linux and macOS count less far, and Windows stays far below it.
// Only the names of ended steps go: what an open step, a living process or another program wrote stays, as a file of a person does.
JAGE_TEST(files, a_clearing_takes_only_what_ended_steps_left) {
    const Folder f("files-leftovers");
    const std::string time = "1798059180487-", ended = ".tmp-" + time + "4199999-0000", open = time + "4199999-0001", mine = time + std::to_string(p::current_process_id()) + "-0000";
    const std::vector<std::string> go = {"a.json" + ended, "deep/down/b.tmp-x.json" + ended, "a.json" + ended + ".tmp-4TKxR8", "a.json" + ended + ".tmp-4199999-7"};
    const std::vector<std::string> waits = {"a.json.tmp-" + open, "a.json.tmp-" + mine};
    std::vector<std::string> stays = {"a.json", "a.json" + ended + ".bak", "a.json" + ended + ".tmp-old", "a.json.tmp-4TKxR8", "a.json.tmp-2026-12", "a.json.tmp-4199999-7",
                                      "a.json.tmp-1798059180487-4199999-12", "cache/c.json" + ended, "builds/c.json" + ended, ".git/c" + ended, ended};
    stays.insert(stays.end(), waits.begin(), waits.end());
    for (const std::string& path : go) f.write(path, path);
    for (const std::string& path : stays) f.write(path, path);
    const std::string outside = f.dir.child("outside");  // reached through a link, so no part of the project
    JAGE_CHECK(p::create_directories(outside) && p::write_text(p::join(outside, "a" + ended), "x") && p::create_directory_link(outside, f.at("linked")));
    const auto never = [] { return false; };
    const std::vector<std::string> found = ed::FileTransaction::leftovers(f.host, never);
    for (const std::string& path : found) std::printf("    %s\n", path.c_str());
    JAGE_CHECK(found.size() == go.size() + waits.size());
    JAGE_CHECK(ed::KeptStore(f.host.kept).mark(open, ed::KeptStore::Mark::Open));
    const Tree all = f.tree();
    {
        p::FileLock running;  // a step of another process
        JAGE_CHECK(running.acquire(p::join(f.host.kept, "running.lock")));
        JAGE_CHECK(ed::FileTransaction::clear_leftovers(f.host, found, never).removed == 0 && f.tree() == all);
    }
    JAGE_CHECK(ed::FileTransaction::clear_leftovers(f.host, found, [] { return true; }).removed == 0 && f.tree() == all);
    const ed::FileTransaction::Cleared cleared = ed::FileTransaction::clear_leftovers(f.host, found, never);
    JAGE_CHECK(cleared.removed == go.size() && cleared.refused == 0);
    Tree want = all;
    for (const std::string& path : go) want.erase(path);
    JAGE_CHECK(f.tree() == want);
}

// More files than one hold of the lock clears.
JAGE_TEST(files, a_clearing_lets_other_steps_in_between) {
    const Folder f("files-leftovers-many");
    for (int i = 0; i < 150; ++i) f.write(std::to_string(i) + ".json.tmp-1798059180487-4199999-0000", "x");
    const auto never = [] { return false; };
    JAGE_CHECK(ed::FileTransaction::clear_leftovers(f.host, ed::FileTransaction::leftovers(f.host, never), never).removed == 150 && f.tree().empty());
}

// A kill on the way back leaves an old content beside its file: the recovery takes it with the step, and nothing of a living process.
JAGE_TEST(files, a_kill_on_the_way_back_leaves_nothing_beside_the_files) {
    const Folder f("files-way-back");
    f.fill();
    ed::FileResult r;
    Tree want = f.tree();
    ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
    ed::FilePlan plan = f.plan();
    plan.passing = true;  // a step that is kept for its undo stands once its files do
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr);
    ed::set_file_fault({});
    f.write("settings.json.tmp-4199999-3", "half");
    for (const std::string& path : {"settings.json.tmp-" + std::to_string(p::current_process_id()) + "-3", std::string("notes.json.tmp-2026-12")}) { f.write(path, path); want[path] = path; }
    const auto back = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(back.size() == 1 && back.front().result.ok && f.tree() == want);
}

// A file another program holds for a moment is waited for; one that stays held is set aside after two seconds.
JAGE_TEST(files, a_recovery_waits_for_a_file_that_is_held_for_a_moment) {
    for (const bool lets_go : {true, false}) {
        const Folder f("files-held");
        f.write("held/a.json", "a1");
        f.write("b.json", "b1");
        const Tree before = f.tree();
        ed::FilePlan plan("Save main");
        plan.passing = true;
        plan.write("held/a.json", "a2", f.hash("held/a.json"));
        plan.write("b.json", "b2", f.hash("b.json"));
        ed::FileResult r;
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr);
        ed::set_file_fault({});
#if defined(_WIN32)
        std::FILE* open = std::fopen(f.at("held/a.json").c_str(), "rb");  // shares no deletion
        JAGE_CHECK(open != nullptr);
        const auto let_go = [&] { if (open != nullptr) std::fclose(open); };
#else
        const std::uint32_t mode = p::file_mode(f.at("held"));
        JAGE_CHECK(p::set_file_mode(f.at("held"), 0555));
        const auto let_go = [&] { (void)p::set_file_mode(f.at("held"), mode); };
        if (p::writable(f.at("held"))) {
            let_go();
            std::printf("    skipped: root writes into every folder\n");
            return;
        }
#endif
        const std::int64_t start = p::monotonic_ns();
        std::thread holder;
        if (lets_go) holder = std::thread([&] { p::sleep_ns(500'000'000); let_go(); });
        const auto back = ed::FileTransaction::recover(f.host);
        const double took = static_cast<double>(p::monotonic_ns() - start) / 1e9;
        if (lets_go) holder.join(); else let_go();
        std::printf("    %s after %.2f s\n", back.size() == 1 && back.front().result.ok ? "back" : "set aside", took);
        JAGE_CHECK(back.size() == 1 && back.front().result.ok == lets_go && took > (lets_go ? 0.4 : 1.9));
        Tree want = before;
        if (!lets_go) want["held/a.json"] = "a2";
        JAGE_CHECK(f.tree() == want && ed::FileTransaction::recover(f.host).empty() && f.tree() == want);
    }
}

// Keys and entries that come and go: a null is no absent key, an entry is found by its name wherever it stands.
JAGE_TEST(files, keys_and_list_entries_are_inserted_and_removed) {
    const Folder f("files-entries");
    const std::string project = "{\n  \"name\": \"Game\",\n  \"documents\": [\n    {\n      \"name\": \"main\"\n    }\n  ],\n  \"icon\": null\n}\n";
    f.write("project.json", project);
    const auto entry = [](const char* name) { return j::Value(j::Object{{"name", j::Value(name)}, {"path", j::Value(name)}}); };
    const auto add = [&](const char* name) {
        ed::FilePlan plan(std::string("Create ") + name);
        plan.make_new_folder(name);
        plan.write(std::string(name) + "/scene.json", "{}");
        plan.change("project.json", {{"/documents" + ed::entry_part("name", name), {}, entry(name)}});
        ed::FileResult r;
        auto step = ed::FileTransaction::apply(f.host, plan, r);
        print(r);
        return step;
    };
    const auto a = add("prefabs/A");
    const std::string with_a = f.text("project.json");
    JAGE_CHECK(with_a.find("    },\n    {\n      \"name\": \"prefabs/A\",\n      \"path\": \"prefabs/A\"\n    }\n  ],") != std::string::npos);
    const auto b = add("prefabs/B");
    JAGE_CHECK(a != nullptr && b != nullptr && add("prefabs/a") == nullptr);
    if (a == nullptr || b == nullptr) return;
    // A goes although B came after it, and comes back although B has gone
    JAGE_CHECK(a->undo().ok && f.text("project.json").find("prefabs/A") == std::string::npos && f.text("project.json").find("prefabs/B") != std::string::npos && !f.tree().contains("prefabs/A/") && f.tree().contains("prefabs/B/"));
    JAGE_CHECK(b->undo().ok && f.text("project.json") == project && !f.tree().contains("prefabs/B/"));
    JAGE_CHECK(a->redo().ok && f.text("project.json") == with_a);
    const std::vector<ed::ValueChange> changes{{"/icon", j::Value(), j::Value("ui/icon.png")}, {"/company", {}, j::Value("SilentFuture")}, {"/name", j::Value("Game"), {}}, {"/documents/[name=prefabs/A]/path", j::Value("prefabs/A"), j::Value("elsewhere")}};
    std::string text = with_a;
    j::Value doc;
    j::ParseError error;
    std::vector<std::string> left;
    JAGE_CHECK(j::parse(text, doc, error));
    const std::string was = j::write(doc);
    JAGE_CHECK(ed::apply_values(text, changes, true, &left) && left.empty());
    ed::apply_values(doc, changes, true, &left);
    j::Value same;
    JAGE_CHECK(left.empty() && j::parse(text, same, error) && j::write(same) == j::write(doc) && doc.find("name") == nullptr && doc.find("company") != nullptr && text.find("elsewhere") != std::string::npos);
    // a later sibling stays and blocks nothing; a later edit of the inserted key stays too
    doc.set("later", j::Value(1));
    doc.set("company", j::Value("Other"));
    ed::apply_values(doc, changes, false, &left);
    JAGE_CHECK(left == std::vector<std::string>{"/company"} && doc.find("later") != nullptr && doc.find("company")->as_string() == "Other" && doc.find("name") != nullptr && doc.find("icon")->is_null());
    JAGE_CHECK(ed::apply_values(text, changes, false) && j::parse(text, same, error) && same.find("company") == nullptr && same.find("name") != nullptr);
}

// Values in a text keep the layout around them, with escapes in keys and in values.
JAGE_TEST(files, values_change_in_place) {
    std::string text = "{ \"a/b\" : { \"q\\\"\" : [ 1, {\"p\": \"x\"} ] },\n\t\"n\": 1.50 }";
    const std::string was = text;
    const std::string pointer = ed::pointer_part("a/b") + ed::pointer_part("q\"") + "/1/p";
    const std::vector<ed::ValueChange> changes{{pointer, j::Value("x"), j::Value("3\" pipes")}, {"/n", j::Value(1.5), j::Value(2)}};
    std::vector<std::string> left;
    JAGE_CHECK(ed::apply_values(text, changes, true, &left) && left.empty() && text == "{ \"a/b\" : { \"q\\\"\" : [ 1, {\"p\": \"3\\\" pipes\"} ] },\n\t\"n\": 2 }");
    j::Value doc;
    j::ParseError error;
    JAGE_CHECK(j::parse(text, doc, error));
    doc.set("n", j::Value(7));  // edited since: it stays
    ed::apply_values(doc, changes, false, &left);
    JAGE_CHECK(left == std::vector<std::string>{"/n"} && j::write_line(doc).find("\"x\"") != std::string::npos);
    JAGE_CHECK(ed::apply_values(text, changes, false) && text.substr(0, was.find("1.50")) == was.substr(0, was.find("1.50")));
}

// One cleaning rule: the newest 200 stay, and what an undo step holds or a run left open stays with them.
JAGE_TEST(files, the_kept_folder_holds_the_newest_and_what_is_in_use) {
    const Folder f("files-kept");
    f.fill();
    ed::FileResult r;
    const auto step = ed::FileTransaction::apply(f.host, f.plan(), r);
    JAGE_CHECK(step != nullptr);
    if (step == nullptr) return;
    const ed::KeptStore store(f.host.kept);
    std::string first, open, id, error;
    JAGE_CHECK(store.make("main", "first", first, error) && store.make("files", "open", open, error) && store.mark(open, ed::KeptStore::Mark::Open));
    for (std::size_t i = 0; i < ed::KeptStore::kNewest; ++i) JAGE_CHECK(store.make("main", "more", id, error));
    const std::vector<ed::KeptEntry> all = store.list();
    JAGE_CHECK(all.size() == ed::KeptStore::kNewest + 2 && all.front().id == id && !p::exists(store.path(first)) && p::exists(store.path(open)) && p::exists(store.path(step->kept_id())) && step->undo().ok);
    // the size of all together counts as well, the newest entry stays at any size
    store.describe(all[3].id, "large", ed::KeptStore::kNewestBytes);
    store.clean();
    JAGE_CHECK(p::exists(store.path(all[2].id)) && !p::exists(store.path(all[3].id)) && !p::exists(store.path(all[9].id)));
    store.describe(id, "larger", ed::KeptStore::kNewestBytes * 2);
    store.clean();
    JAGE_CHECK(p::exists(store.path(id)) && !p::exists(store.path(all[1].id)));
}

// Bug: what a broken-off listing of the kept store did not name counted as a leftover of a crash, and the kept versions of an hour ago were removed.
JAGE_TEST(files, a_kept_store_that_is_not_read_whole_is_not_swept) {
    const Folder f("files-kept-listing");
    const ed::KeptStore store(f.host.kept);
    const auto hours_ago = [&](const std::string& id) { return p::set_modified_time(store.path(id), p::wall_ns() - std::int64_t{7'200'000'000'000}); };
    std::string first, second, leftover = "100-1-0001", error;
    JAGE_CHECK(store.make("main", "first", first, error) && store.make("main", "second", second, error) && p::create_directories(store.path(leftover)));
    for (const std::string& id : {first, second, leftover}) JAGE_CHECK(hours_ago(id));
    static int looks = 0;
    using Fault = bool (*)(std::string_view);
    for (const Fault fault : {Fault([](std::string_view folder) { return folder.ends_with("/kept") && ++looks == 1; }), Fault([](std::string_view folder) { return folder.ends_with("/kept") && ++looks > 1; }),
                              Fault([](std::string_view folder) { return folder.ends_with("/kept/open"); }), Fault([](std::string_view folder) { return folder.ends_with("/kept/stuck"); })}) {
        for (const char* marks : {"open", "stuck"})
            for (const char* mark : {"7-7-0007", "7-7-0008"}) JAGE_CHECK(p::create_directories(p::join(f.host.kept, marks)) && p::write_text(p::join(p::join(f.host.kept, marks), mark), ""));
        looks = 0;
        p::detail::set_listing_fault(fault);
        store.clean();
        p::detail::set_listing_fault(nullptr);
        JAGE_CHECK(p::exists(store.path(first)) && p::exists(store.path(second)) && p::exists(store.path(leftover)));
    }
    store.clean();
    JAGE_CHECK(p::exists(store.path(first)) && p::exists(store.path(second)) && !p::exists(store.path(leftover)) && store.list().size() == 2);
}

// Bug: a kept version whose state.json did not read while the store was listed and did a moment later was a crash's leftover, and it was removed after an hour.
JAGE_TEST(files, a_kept_version_that_has_a_state_file_is_no_leftover) {
    const Folder f("files-kept-state");
    const ed::KeptStore store(f.host.kept);
    std::string older, newer, error;
    JAGE_CHECK(store.make("main", "older", older, error) && store.make("main", "newer", newer, error));
    JAGE_CHECK(p::write_text(p::join(store.path(older), "state.json"), "{") && p::write_text(p::join(store.path(older), "files"), "work"));
    JAGE_CHECK(p::set_modified_time(store.path(older), p::wall_ns() - std::int64_t{7'200'000'000'000}));
    store.clean();
    JAGE_CHECK(store.list().size() == 1 && p::exists(p::join(store.path(older), "files")) && p::exists(store.path(newer)));
}

// Bug: open steps whose marks could not be read passed for none, so the next step ran on files that were half changed.
JAGE_TEST(files, a_step_waits_while_the_marks_of_open_steps_cannot_be_read) {
    const Folder f("files-marks-listing");
    f.fill();
    ed::FileResult r;
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr);
    ed::set_file_fault({});
    const Tree half = f.tree();
    ed::FilePlan plan("Next");
    plan.write("next.json", "{}");
    const std::string other = p::join(f.host.kept, "open/1-1-0001");
    JAGE_CHECK(p::write_text(other, ""));
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with("/kept/open"); });
    const bool left = ed::FileTransaction::left_open(f.host), applied = ed::FileTransaction::apply(f.host, plan, r) != nullptr;
    const auto back = ed::FileTransaction::recover(f.host);
    p::detail::set_listing_fault(nullptr);
    print(r);
    JAGE_CHECK(left && !applied && back.size() == 1 && !back.front().result.ok && back.front().result.text().find("cannot be read to its end") != std::string::npos && f.tree() == half);
    JAGE_CHECK(p::remove_file(other) && ed::FileTransaction::recover(f.host).size() == 1 && f.tree() != half && !ed::FileTransaction::left_open(f.host));
}

namespace {
// An undo that a crash cut short half way: the files before the step, the half changed ones and the step's entry.
struct CutUndo {
    Folder f;
    Tree before, half;
    std::string entry, journal;
    explicit CutUndo(const char* tag) : f(tag) {
        f.fill();
        before = f.tree();
        ed::FileResult r;
        std::shared_ptr<ed::FileTransaction> step = ed::FileTransaction::apply(f.host, f.plan(), r);
        JAGE_CHECK(step != nullptr);
        if (step == nullptr) return;
        entry = ed::KeptStore(f.host.kept).path(step->kept_id());
        journal = p::join(entry, "journal.json");
        const Tree after = f.tree();
        ed::set_file_fault([](std::string_view at) { return at.starts_with("undo move") ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(!step->undo().ok);
        ed::set_file_fault({});
        half = f.tree();
        JAGE_CHECK(half != before && half != after && ed::FileTransaction::left_open(f.host));
    }
    // the recovery while the journal is out of reach
    void waits() const {
        const auto back = ed::FileTransaction::recover(f.host);
        const std::string said = back.empty() ? std::string("(nothing)") : ed::FileTransaction::text(back.front());
        std::printf("    %s\n", said.c_str());
        JAGE_CHECK(ed::FileTransaction::left_open(f.host));
        JAGE_CHECK(back.size() == 1 && !back.front().result.ok && said.find(journal + " cannot be read now") != std::string::npos && said.find("not tried again") == std::string::npos);
        JAGE_CHECK(f.tree() == half);
    }
    // the recovery once it is back
    void goes_back() const {
        const auto back = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(back.size() == 1 && back.front().result.ok);
        JAGE_CHECK(f.tree() == before);
        JAGE_CHECK(!ed::FileTransaction::left_open(f.host));
    }
};
#if !defined(_WIN32)
// Root reads past the mode of a file. While this lives the calling thread does not.
struct KeepsToModes {
#if defined(__linux__)
    __user_cap_header_struct head{_LINUX_CAPABILITY_VERSION_3, 0};
    __user_cap_data_struct had[_LINUX_CAPABILITY_U32S_3]{};
    bool lowered = false;
    KeepsToModes() {
        if (::syscall(SYS_capget, &head, had) != 0) return;
        __user_cap_data_struct less[_LINUX_CAPABILITY_U32S_3]{had[0], had[1]};
        less[0].effective &= ~((1U << CAP_DAC_OVERRIDE) | (1U << CAP_DAC_READ_SEARCH));
        lowered = ::syscall(SYS_capset, &head, less) == 0;
    }
    ~KeepsToModes() { if (lowered) (void)::syscall(SYS_capset, &head, had); }
#else
    KeepsToModes() {}
    ~KeepsToModes() {}
#endif
    KeepsToModes(const KeepsToModes&) = delete;
    KeepsToModes& operator=(const KeepsToModes&) = delete;
};
#endif
}  // namespace

// Bug: a journal that could not be read for a moment was set aside as a broken one, and the files stayed half undone for good.
JAGE_TEST(files, a_step_whose_journal_cannot_be_read_now_goes_back_at_the_next_look) {
    const CutUndo cut("files-journal-unread");
    const std::string away = cut.f.dir.child("journal.json");
    JAGE_CHECK(p::rename(cut.journal, away) && p::create_directories(cut.journal));
    cut.waits();
    JAGE_CHECK(p::remove_empty_directory(cut.journal) && p::rename(away, cut.journal));
    cut.goes_back();
}

// Bug: a look at the journal that failed counted as no journal, and the step was given up without a word.
JAGE_TEST(files, a_step_whose_journal_cannot_be_looked_at_goes_back_at_the_next_look) {
#if defined(_WIN32)
    std::printf("    skipped: a folder of its owner cannot be shut by its mode here\n");
#else
    {
        const CutUndo cut("files-journal-shut");
        const std::uint32_t mode = p::file_mode(cut.entry);
        {
            const KeepsToModes user;
            JAGE_CHECK(p::set_file_mode(cut.entry, 0) && p::detail::entry_kind(cut.journal) == p::detail::EntryKind::Unknown);
            cut.waits();
        }
        JAGE_CHECK(p::set_file_mode(cut.entry, mode));
        cut.goes_back();
    }
    // the folder of the entry itself: a link in its place that leads to itself
    const CutUndo cut("files-journal-loop");
    const std::string away = cut.f.dir.child("entry");
    JAGE_CHECK(p::rename(cut.entry, away) && p::create_directory_link(cut.entry, cut.entry));
    cut.waits();
    JAGE_CHECK(p::remove_file(cut.entry) && p::rename(away, cut.entry));
    cut.goes_back();
#endif
}

// Bug: a path of the step that could not be looked at for a moment set the whole step aside, and the files stayed half undone for good.
JAGE_TEST(files, a_step_whose_paths_cannot_be_looked_at_goes_back_at_the_next_look) {
#if defined(_WIN32)
    std::printf("    skipped: the fault of a look at a path is for POSIX systems\n");
#else
    // from the first look of the recovery on, then from ever later ones until it ends before the fault
    static std::atomic<int> looks{0};
    int stops = 0;
    for (int good = 0;; good += 11, ++stops) {
        const CutUndo cut("files-path-unseen");
        looks = good;
        p::detail::set_resolve_fault([] { return looks.fetch_sub(1) <= 0; });
        const auto back = ed::FileTransaction::recover(cut.f.host);
        p::detail::set_resolve_fault(nullptr);
        if (looks.load() >= 0) { JAGE_CHECK(back.size() == 1 && back.front().result.ok && cut.f.tree() == cut.before); break; }
        const std::string said = back.empty() ? std::string("(nothing)") : ed::FileTransaction::text(back.front());
        const bool waits = back.size() == 1 && !back.front().result.ok && said.find("not tried again") == std::string::npos && ed::FileTransaction::left_open(cut.f.host);
        if (!waits || good == 0) std::printf("    after %d looks: %s\n", good, said.c_str());
        JAGE_CHECK(waits);
        cut.goes_back();
    }
    std::printf("    %d places\n", stops);
    JAGE_CHECK(stops >= 3);
    // a path that is never reached again: the step is given up on purpose, and only then
    const CutUndo cut("files-path-lost");
    const std::string id(p::file_name(cut.entry));
    JAGE_CHECK(!ed::FileTransaction::give_up(cut.f.host, id).ok);
    p::detail::set_resolve_fault([] { return true; });
    const ed::FileTransaction::GivenUp given = ed::FileTransaction::give_up(cut.f.host, id);
    p::detail::set_resolve_fault(nullptr);
    std::printf("    %s\n", ed::FileTransaction::text(given).c_str());
    JAGE_CHECK(given.ok && std::ranges::find(given.files, "settings.json") != given.files.end() && !ed::FileTransaction::left_open(cut.f.host) && cut.f.tree() == cut.half);
#endif
}

// A folder of the step that is never reached again: the project opens and says which step waits, saves wait, and giving the step up ends that.
JAGE_TEST(files, a_project_with_a_step_whose_paths_are_never_reached_opens_and_says_so) {
#if defined(_WIN32)
    std::printf("    skipped: a folder of its owner cannot be shut by its mode here\n");
#else
    const jage::test::TempDir dir("files-path-shut");
    const std::string game = dir.child("game"), data = p::join(game, "data"), one = p::join(data, "one.txt");
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error) && p::create_directories(data) && p::write_text(one, "old"));
    ed::FileTransactionHost host;
    host.root = std::make_shared<const p::ResolvedRoot>(game);
    host.kept = p::join(game, "cache/recovery/kept");
    ed::FilePlan plan("Rewrite data");
    plan.write("data/one.txt", "new", jage::core::content_hash(std::string_view("old")));
    plan.write("data/two.txt", "fresh");
    ed::FileResult r;
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write data/two") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(host, plan, r) == nullptr);
    ed::set_file_fault({});
    const ed::KeptStore store(host.kept);
    const std::vector<std::string> open = store.marked(ed::KeptStore::Mark::Open);
    JAGE_CHECK(open.size() == 1);
    if (open.size() != 1) return;
    const std::string id = open.front(), way_out = "project.recover give_up=" + id;
    const std::uint32_t mode = p::file_mode(data);
    std::string given_text;
    {
        const KeepsToModes user;
        JAGE_CHECK(p::set_file_mode(data, 0) && p::detail::entry_kind(one) == p::detail::EntryKind::Unknown);
        {
            ed::Session window;  // one that can ask does it once, and tells nothing beside the question
            window.autosave_enabled = false;
            int asked = 0, told = 0;
            window.tell_recovered = [&](const std::string&) { ++told; };
            window.ask_give_up = [&](const std::string& text) { asked += text.find("data/") != std::string::npos ? 1 : 100; return false; };
            JAGE_CHECK(window.open_project(game, error) && window.open_scene("main", error) != nullptr);
            std::printf("    asked %d times, told %d times\n", asked, told);
            JAGE_CHECK(asked == 1 && told == 0 && store.left_open());
            window.shutdown();
        }
        ed::Session s;
        s.autosave_enabled = false;
        std::string told;
        int times = 0;
        s.tell_recovered = [&](const std::string& text) { told += text; ++times; };
        JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr);
        std::printf("    %s\n", told.c_str());
        JAGE_CHECK(told.find("Rewrite data") != std::string::npos && told.find("data/") != std::string::npos && told.find(way_out) != std::string::npos && told.find("not tried again") == std::string::npos && times == 1);
        if (s.active() != nullptr) {
            error.clear();
            JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("Made")}})).ok && !s.save_scene(*s.active(), error) && error.find(way_out) != std::string::npos && store.left_open());
            const ed::CommandResult given = s.run("project.recover", j::Value(j::Object{{"give_up", j::Value(id)}}));
            given_text = given.ok ? j::write(given.value) : given.error;
            JAGE_CHECK(given.ok && !store.left_open() && s.save_scene(*s.active(), error));
        }
    }
    std::printf("    %s\n", given_text.c_str());
    JAGE_CHECK(p::set_file_mode(data, mode));
    std::string kept, now;
    JAGE_CHECK(given_text.find("data/one.txt") != std::string::npos && given_text.find("data/two.txt") != std::string::npos);
    JAGE_CHECK(p::read_text(one, now) && now == "new" && p::unfinished_file_step(game).empty() && ed::FileTransaction::recover(host).empty());
    JAGE_CHECK(p::read_text(p::join(store.path(id), "files/data/one.txt"), kept) && kept == "old");
#endif
}

// A journal that never reads again holds every save back until a person gives the step up: its files and its kept copies stay as they are.
JAGE_TEST(files, a_step_whose_journal_never_reads_again_is_given_up_on_purpose) {
    const jage::test::TempDir dir("files-give-up");
    const std::string game = dir.child("game"), one = p::join(game, "data/one.txt");
    const auto holds = [](const std::string& file) { std::string t; return p::read_text(file, t) ? t : std::string("(none)"); };
    const auto name = [](const char* is) { return j::Value(j::Object{{"name", j::Value(is)}}); };
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error) && p::create_directories(p::join(game, "data")) && p::write_text(one, "old"));
    ed::FileTransactionHost host;
    host.root = std::make_shared<const p::ResolvedRoot>(game);
    host.kept = p::join(game, "cache/recovery/kept");
    ed::FilePlan plan("Rewrite data");
    plan.write("data/one.txt", "new", jage::core::content_hash(std::string_view("old")));
    plan.write("data/two.txt", "fresh");
    ed::FileResult r;
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write data/two") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(host, plan, r) == nullptr && holds(one) == "new");
    ed::set_file_fault({});
    const ed::KeptStore store(host.kept);
    const std::vector<std::string> open = store.marked(ed::KeptStore::Mark::Open);
    JAGE_CHECK(open.size() == 1);
    if (open.size() != 1) return;
    const std::string id = open.front(), journal = p::join(store.path(id), "journal.json"), away = dir.child("journal.json");
    JAGE_CHECK(!ed::FileTransaction::give_up(host, id).ok && !ed::FileTransaction::give_up(host, "1-1-0001").ok && store.left_open());  // it can still go back, and that one never was
    JAGE_CHECK(p::rename(journal, away) && p::create_directories(journal));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    error.clear();
    JAGE_CHECK(s.run("entity.create", name("Made")).ok && !s.save_scene(*s.active(), error));
    std::printf("    %s\n", error.c_str());
    JAGE_CHECK(error.find(journal + " cannot be read now") != std::string::npos && error.find("project.recover give_up=" + id) != std::string::npos);
    const ed::CommandResult given = s.run("project.recover", j::Value(j::Object{{"give_up", j::Value(id)}}));
    const std::string answer_text = given.ok ? j::write(given.value) : given.error;
    std::printf("    %s\n", answer_text.c_str());
    JAGE_CHECK(given.ok && answer_text.find("data/one.txt") != std::string::npos);
    JAGE_CHECK(holds(one) == "new" && holds(p::join(store.path(id), "files/data/one.txt")) == "old");
    JAGE_CHECK(!store.left_open() && p::unfinished_file_step(game).empty() && s.save_scene(*s.active(), error));
    // it is over: a journal that comes back takes nothing back
    JAGE_CHECK(p::rename(away, journal) && ed::FileTransaction::recover(host).empty() && holds(one) == "new");
    // a window asks, and the save it was asked in goes on
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write data/two") ? ed::FileFault::Crash : ed::FileFault::None; });
    ed::FilePlan again("Rewrite data again");
    again.write("data/one.txt", "newer", jage::core::content_hash(std::string_view("new")));
    again.write("data/two.txt", "fresh");
    JAGE_CHECK(ed::FileTransaction::apply(host, again, r) == nullptr);
    ed::set_file_fault({});
    const std::vector<std::string> second = store.marked(ed::KeptStore::Mark::Open);
    JAGE_CHECK(second.size() == 1);
    if (second.size() != 1) return;
    const std::string next = p::join(store.path(second.front()), "journal.json");
    JAGE_CHECK(p::remove_file(next) && p::create_directories(next));
    std::vector<std::string> asked;
    bool answer = false;
    s.ask_give_up = [&](const std::string& what) { asked.push_back(what); return answer; };
    JAGE_CHECK(s.run("entity.create", name("More")).ok && !s.save_scene(*s.active(), error) && !asked.empty() && store.left_open());
    answer = true;
    JAGE_CHECK(s.save_scene(*s.active(), error) && asked.back().find(next) != std::string::npos && !store.left_open() && holds(one) == "newer");
}

// Held entries live outside the 200 cap so open steps never push older unheld recovery copies out.
JAGE_TEST(files, held_entries_do_not_count_against_the_kept_limit) {
    const Folder f("files-kept-held");
    f.fill();
    const ed::KeptStore store(f.host.kept);
    std::string older, error;
    JAGE_CHECK(store.make("main", "older", older, error));
    std::vector<std::string> held_ids;
    held_ids.reserve(ed::KeptStore::kNewest + 10);
    for (std::size_t i = 0; i < ed::KeptStore::kNewest + 10; ++i) {
        std::string hid;
        JAGE_CHECK(store.make("main", "held", hid, error));
        store.hold(hid);
        held_ids.push_back(std::move(hid));
    }
    store.clean();
    JAGE_CHECK(p::exists(store.path(older)));
    for (const std::string& hid : held_ids) store.release(hid);
    store.clean();
    JAGE_CHECK(!p::exists(store.path(older)));
}

namespace {
bool locked_file(const std::string& path) {
    p::FileLock probe;
    bool busy = false;
    return p::exists(path) && !probe.acquire(path, &busy) && busy;
}

void check_closed_files(const std::string& folder) {
    const std::string root = p::resolved_path(folder);
    JAGE_CHECK(!root.empty());
    const auto check = [&](const std::string& file) {
        if (file != root && !file.starts_with(root + "/")) return;
        std::printf("    still open: %s\n", file.c_str());
        JAGE_CHECK(false);
    };
#if defined(__APPLE__)
    char path[MAXPATHLEN];
    const int limit = ::getdtablesize();
    for (int fd = 0; fd < limit; ++fd) if (::fcntl(fd, F_GETPATH, path) == 0) check(path);
#elif defined(__linux__)
    std::vector<p::FileInfo> all;
    JAGE_CHECK(p::list_directory_all("/proc/self/fd", all));
    for (const p::FileInfo& e : all) {
        std::string file;
        if (p::read_directory_link("/proc/self/fd/" + e.name, file)) check(file);
    }
#else
    const std::function<void(const std::string&)> visit = [&](const std::string& at) {
        std::vector<p::FileInfo> all;
        JAGE_CHECK(p::list_directory(at, all));
        for (const p::FileInfo& e : all) {
            if (e.link) continue;
            const std::string path = p::join(at, e.name);
            if (e.directory) visit(path);
            else if ((e.name.ends_with(".lock") || e.name == "lock") && locked_file(path)) check(path);
        }
    };
    visit(root);
#endif
}
}  // namespace

JAGE_TEST(files, the_last_transaction_releases_its_owner_before_the_process_ends) {
    const Folder f("files-owner");
    f.fill();
    ed::FileResult r;
    auto step = ed::FileTransaction::apply(f.host, f.plan(), r);
    JAGE_CHECK(step != nullptr);
    const std::string name = ed::KeptStore(f.host.kept).owner();
    const std::string file = p::join(f.host.kept, "owners/" + name + ".lock");
    JAGE_CHECK(locked_file(file));
    step.reset();
    JAGE_CHECK(!locked_file(file));
    check_closed_files(f.host.kept);
}

JAGE_TEST(files, a_queued_journal_write_keeps_no_handle_from_the_previous_edit) {
    namespace jobs = jage::jobs;
    const jage::test::TempDir dir("files-journal-close");
    const std::string file = dir.child("journal.log");
    const jobs::ScopedStart pool(2);
    const jage::test::HangDeadline wait;
    std::atomic<bool> go{false};
    jobs::Counter held;
    std::string before, after;
    {
        p::OpenFolder folder(dir.path());
        sc::Document doc;
        sc::UndoStack undo(doc);
        undo.set_journal(file);
        JAGE_CHECK(undo.apply(sc::cmd_create("First", {})).ok);
        while (jobs::outstanding() != 0 && wait.open()) p::sleep_ns(1'000'000);
        JAGE_CHECK(p::read_text(file, before) && !before.empty());
        for (unsigned i = 0; i < jobs::worker_count(); ++i)
            jobs::run({.name = "held", .fn = [&] { while (!go && wait.open()) p::sleep_ns(1'000'000); }, .signal = &held, .top_level = true, .background = true});
        JAGE_CHECK(undo.apply(sc::cmd_create("Queued", {})).ok);
        folder.close();
    }
    check_closed_files(dir.path());
    JAGE_CHECK(!locked_file(file));
    go = true;
    jobs::wait(held);
    while (jobs::outstanding() != 0 && wait.open()) p::sleep_ns(1'000'000);
    JAGE_CHECK(wait.open() && p::read_text(file, after) && before == after);
}

JAGE_TEST(files, two_sessions_keep_each_others_undo_until_the_last_close_releases_the_folder) {
    const jage::test::TempDir dir("files-close");
    const std::string root = dir.child("project"), moved = dir.child("moved");
    std::string error, kept;
    JAGE_CHECK(sc::Project::create(root, "Project", error));
    ed::Session first, second;
    const auto edit = [&](ed::Session& s, const char* path) {
        s.autosave_enabled = false;
        ed::FilePlan plan("Write");
        plan.write(path, "made");
        ed::FileResult r;
        JAGE_CHECK(s.open_project(root, error) && s.open_scene("main", error) != nullptr && s.apply_files(plan, r).ok);
    };
    edit(first, "one.txt");
    edit(second, "two.txt");
    if (first.project() == nullptr || !first.project()->cache_file(ed::KeptStore::kFolder, kept, error)) { JAGE_CHECK(false); return; }
    const std::string name = ed::KeptStore(kept).owner(), file = p::join(kept, "owners/" + name + ".lock");
    JAGE_CHECK(locked_file(file));
    first.close_project();
    JAGE_CHECK(locked_file(file));
    const auto entries = ed::KeptStore(kept).list();
    JAGE_CHECK(std::ranges::count_if(entries, [&](const ed::KeptEntry& e) { return p::exists(p::join(kept, e.id + "/hold-" + name)); }) == 1);
    JAGE_CHECK(second.run("edit.undo").ok && p::exists(p::join(root, "one.txt")) && !p::exists(p::join(root, "two.txt")));
    second.close_project();
    JAGE_CHECK(!locked_file(file));
    check_closed_files(root);
    JAGE_CHECK(p::rename(root, moved) && p::remove_directory(moved) && !p::exists(moved));
}

// In a session a plan and a scene command are one undo step; an undo the files refuse changes neither and stays the next one.
JAGE_TEST(files, a_session_undoes_files_and_scene_together) {
    const jage::test::TempDir dir("files-session");
    const std::string game = dir.child("game"), made = p::join(game, "data/made.json");
    std::string error, text;
    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    const std::size_t before = s.active()->doc->entity_count();
    const auto run = [&](const char* command, const char* files) { return s.run(command, files != nullptr ? j::Value(j::Object{{"files", j::Value(files)}}) : j::Value(j::Object{})); };
    ed::FilePlan plan("Make");
    plan.write("data/made.json", "made");
    ed::FileResult r;
    const jage::scene::Command create = jage::scene::cmd_create("Made", {});
    const jage::scene::Result done = s.apply_files(plan, r, &create);
    print(r);
    JAGE_CHECK(done.ok && p::exists(made) && s.active()->doc->entity_count() == before + 1);
    JAGE_CHECK(run("edit.undo", nullptr).ok && !p::exists(made) && s.active()->doc->entity_count() == before && run("edit.redo", nullptr).ok && p::exists(made));
    JAGE_CHECK(p::write_text(made, "edited"));
    const ed::CommandResult refused = run("edit.undo", nullptr);
    std::printf("    %s\n", refused.error.c_str());
    JAGE_CHECK(!refused.ok && refused.error.find("data/made.json") != std::string::npos && refused.error.find("files=leave") != std::string::npos && s.active()->doc->entity_count() == before + 1 && p::read_text(made, text) && text == "edited");
    // the window asks, a cancel is no undo
    int asked = 0;
    s.ask_changed_files = [&](const std::string&, bool) -> std::optional<ed::FilesChoice> { ++asked; return std::nullopt; };
    JAGE_CHECK(!run("edit.undo", nullptr).ok && asked == 1 && s.active()->doc->entity_count() == before + 1);
    JAGE_CHECK(run("edit.undo", "replace").ok && asked == 1 && !p::exists(made) && s.active()->doc->entity_count() == before);
    JAGE_CHECK(run("edit.redo", nullptr).ok && p::read_text(made, text) && text == "edited" && !run("edit.undo", "maybe").ok);
    // files alone leave the scene clean
    JAGE_CHECK(s.save_scene(*s.active(), error));
    ed::FilePlan alone("Alone");
    alone.write("data/alone.json", "alone");
    JAGE_CHECK(s.apply_files(alone, r).ok && !s.active()->dirty);
    // what shows the files hears of their undo and redo, after they changed, although the scene did not
    std::vector<bool> heard;
    s.on_event = [&](std::string_view event, const j::Value&) { if (event == "files") heard.push_back(p::exists(p::join(game, "data/alone.json"))); };
    JAGE_CHECK(run("edit.undo", nullptr).ok && !s.active()->dirty && heard == std::vector<bool>{false} && run("edit.redo", nullptr).ok && heard == std::vector<bool>({false, true}));
    s.on_event = {};
    JAGE_CHECK(run("edit.undo", nullptr).ok && !s.active()->dirty && !p::exists(p::join(game, "data/alone.json")));
    // a step cut short is taken back when the project opens again, and the person hears of it
    ed::FilePlan moved("Move data");
    moved.move("data", "moved");
    moved.write("moved/more.json", "more");
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(!s.apply_files(moved, r).ok && p::exists(p::join(game, "moved/made.json")));
    ed::set_file_fault({});
    JAGE_CHECK(!p::unfinished_file_step(game).empty());  // no play and no build of a project half way
    ed::Session next;
    std::string told;
    next.autosave_enabled = false;
    next.tell_recovered = [&](const std::string& what) { told = what; };
    JAGE_CHECK(next.open_project(game, error) && p::exists(made) && !p::exists(p::join(game, "moved")));
    std::printf("    %s\n", told.c_str());
    JAGE_CHECK(told.find("Move data") != std::string::npos && told.find("back as before it") != std::string::npos && p::unfinished_file_step(game).empty());
}

// In a window a large step changes its files beside the frame: what would cross it waits, its undo goes the same way, a cancel takes all back.
JAGE_TEST(files, a_large_step_runs_beside_the_frame) {
    const jage::test::TempDir dir("files-beside");
    const std::string game = dir.child("game");
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    const auto plan = [] { ed::FilePlan x("Make 100 files"); for (int i = 0; i < 100; ++i) x.write("data/f" + std::to_string(i), "content " + std::to_string(i)); return x; };
    const std::string first = p::join(game, "data/f0"), last = p::join(game, "data/f99");
    // the files wait at the gate until the test has looked around
    std::atomic<bool> open{false};
    const auto gate = [&](std::string_view at) { while (at.starts_with("write data/f5") && !open.load()) p::sleep_ns(1'000'000); while (at.starts_with("undo write data/f5") && !open.load()) p::sleep_ns(1'000'000); return ed::FileFault::None; };
    ed::set_file_fault(gate);
    int ended = 0;
    sc::Result made;
    const std::size_t before = s.active()->doc->entity_count();
    s.run_files(plan(), sc::cmd_create("Made", {}), [&](ed::Session&, const sc::Result& r, const ed::FileResult&) { ++ended; made = r; });
    ed::FileResult r;
    ed::FilePlan other("Other");
    other.write("data/other", "x");
    JAGE_CHECK(ended == 0 && s.files_running() == "Make 100 files" && !s.apply_files(other, r).ok && r.text().find("Make 100 files still changes its files") != std::string::npos);
    JAGE_CHECK(!s.run("edit.undo").ok && !s.save_scene(*s.active(), error) && error.find("still changes its files") != std::string::npos);
    JAGE_CHECK(s.run("entity.create", j::Value(j::Object{{"name", j::Value("Beside")}})).ok && s.active()->doc->entity_count() == before + 1);
    open = true;
    s.finish_background();
    JAGE_CHECK(ended == 1 && made.ok && p::exists(last) && s.files_running().empty() && s.active()->doc->entity_count() == before + 2);
    // the undo: the document waits for the files, and no edit comes between them
    open = false;
    const ed::CommandResult undo = s.run("edit.undo");
    JAGE_CHECK(undo.ok && undo.value.find("running") != nullptr && s.active()->doc->entity_count() == before + 2 && !s.run("entity.create", j::Value(j::Object{{"name", j::Value("Between")}})).ok);
    open = true;
    s.finish_background();
    JAGE_CHECK(!p::exists(first) && !p::exists(last) && s.active()->doc->entity_count() == before + 1 && s.files_running().empty());
    // files alone beside the frame: their undo is told once they are gone
    int told = 0;
    s.run_files(plan(), std::nullopt, [&](ed::Session&, const sc::Result& x, const ed::FileResult&) { made = x; });
    s.finish_background();
    JAGE_CHECK(made.ok && p::exists(last) && s.run("edit.undo").ok);
    s.on_event = [&](std::string_view event, const j::Value&) { if (event == "files" && !p::exists(last)) ++told; };
    s.finish_background();
    s.on_event = {};
    JAGE_CHECK(told == 1 && !p::exists(last));
    // cancelled half way: every file is back, and there is no step
    open = false;
    ended = 0;
    s.run_files(plan(), std::nullopt, [&](ed::Session&, const sc::Result& x, const ed::FileResult&) { ++ended; made = x; });
    const std::vector<jage::core::WorkState> work = jage::core::running_work();
    JAGE_CHECK(work.size() == 1 && work.front().cancellable && jage::core::cancel_work(work.front().id));
    open = true;
    s.finish_background();
    ed::set_file_fault({});
    std::printf("    %s\n", made.reason.c_str());
    JAGE_CHECK(ended == 1 && !made.ok && made.reason.find("cancelled") != std::string::npos && !p::exists(p::join(game, "data")) && s.run("edit.undo").ok && s.active()->doc->entity_count() == before);
}

// Bug: a scene closed before the undo of its files had ended took the step along, and what followed the files wrote into it and undid a step of the next scene.
JAGE_TEST(files, a_scene_closes_after_the_undo_of_its_files_and_the_next_one_keeps_its_steps) {
    const jage::test::TempDir dir("files-close");
    const std::string game = dir.child("game"), last = p::join(game, "data/f99");
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error));
    ed::Session s;
    s.autosave_enabled = false;
    s.frame_loop = true;
    JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr && s.create_scene("second", false, error, false) != nullptr);
    const auto named = [](const char* name) { return j::Value(j::Object{{"name", j::Value(name)}}); };
    const auto holds = [&](const char* scene, const char* name) { const ed::OpenDocument* d = s.document(scene); return d != nullptr && d->doc->find_name(name) != nullptr; };
    JAGE_CHECK(s.run("entity.create", named("Kept")).ok);
    s.set_active("main");
    ed::FilePlan plan("Make 100 files");
    for (int i = 0; i < 100; ++i) plan.write("data/f" + std::to_string(i), "content " + std::to_string(i));
    s.run_files(std::move(plan), sc::cmd_create("Made", {}), [](ed::Session&, const sc::Result&, const ed::FileResult&) {});
    s.finish_background();
    JAGE_CHECK(p::exists(last) && holds("main", "Made") && s.document("main") != nullptr && s.save_scene(*s.document("main"), error));
    // an undo holds its last file until the gate opens, a close that waits for it 0.2 s
    std::atomic<bool> open{false};
    ed::set_file_fault([&](std::string_view at) { if (at.starts_with("undo write data/f0")) for (int i = 0; i < 200 && !open.load(); ++i) p::sleep_ns(1'000'000); return ed::FileFault::None; });
    // the step is main's, whichever scene is active when its files are back
    JAGE_CHECK(s.run("edit.undo").ok && s.files_running() == "Undo");
    const ed::CommandResult reload = s.run("scene.reload", named("main"));
    JAGE_CHECK(!reload.ok || reload.later);  // it waits for the undo or refuses
    s.set_active("second");
    open = true;
    s.finish_background();
    JAGE_CHECK(!p::exists(last) && !holds("main", "Made") && holds("second", "Kept") && s.active() != nullptr && s.active()->name == "second");
    s.set_active("main");
    JAGE_CHECK(s.run("edit.redo").ok);
    s.finish_background();
    JAGE_CHECK(p::exists(last) && holds("main", "Made") && s.document("main") != nullptr && s.save_scene(*s.document("main"), error));
    // the close waits for the undo, which leaves the scene unsaved: without an answer it stays open
    open = false;
    JAGE_CHECK(s.run("edit.undo").ok && !s.files_running().empty());
    const ed::CommandResult closed = s.run("scene.close", named("main"));
    std::printf("    %s\n", closed.error.c_str());
    JAGE_CHECK(!closed.ok || closed.later);  // as the reload: it waits for the undo or refuses
    s.finish_background();
    JAGE_CHECK(s.files_running().empty() && s.document("main") != nullptr && !holds("main", "Made") && !p::exists(last));
    JAGE_CHECK(s.run("scene.close", j::Value(j::Object{{"name", j::Value("main")}, {"discard", j::Value(true)}})).ok && s.document("main") == nullptr && holds("second", "Kept"));
    ed::set_file_fault({});
}

// M1 of its review: a run that failed and whose end cannot be written, on a full disk, is over all the same. What a repetition does stays.
JAGE_TEST(files, a_failed_run_is_never_taken_back_after_its_repetition) {
    const Folder f("files-repeat");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    int journals = 0;
    ed::set_file_fault([&](std::string_view at) { return at.starts_with("write settings") || (at == "journal" && ++journals > 1) ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr && journals == 2 && f.tree() == before);
    ed::set_file_fault({});
    auto again = ed::FileTransaction::apply(f.host, f.plan(), r);
    JAGE_CHECK(again != nullptr);
    const Tree after = f.tree();
    ed::KeptStore::forget_process();
    JAGE_CHECK(ed::FileTransaction::recover(f.host).empty() && f.tree() == after);
    again.reset();
    // a run that was really cut short goes back before the next one, which looks at the files again
    const Folder g("files-later-step");
    g.fill();
    ed::set_file_fault([](std::string_view at) { return at.starts_with("write new") ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(g.host, g.plan(), r) == nullptr);
    ed::set_file_fault({});
    ed::FilePlan later("Later");
    later.write("settings.json", "{\"mine\": 1}", g.hash("settings.json"));
    JAGE_CHECK(ed::FileTransaction::apply(g.host, later, r) == nullptr && g.tree() == before);
    ed::FilePlan replanned("Later");
    replanned.passing = true;
    replanned.write("settings.json", "{\"mine\": 1}", g.hash("settings.json"));
    JAGE_CHECK(ed::FileTransaction::apply(g.host, replanned, r) != nullptr);
    Tree want = before;
    want["settings.json"] = "{\"mine\": 1}";
    JAGE_CHECK(ed::FileTransaction::recover(g.host).empty() && g.tree() == want);
}

// A save names every file that cannot take its place, not the first alone; and a killed step whose description is torn goes back all the same.
JAGE_TEST(files, a_save_names_every_file_and_a_step_without_its_description_goes_back) {
    const Folder f("files-all-named");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    const auto plan = [&] {
        ed::FilePlan save("Save");
        save.passing = true;
        save.write("settings.json", "1", f.hash("settings.json"));
        save.write("old/one.txt", "2", f.hash("old/one.txt"));
        save.write("old/two/three.txt", "3", f.hash("old/two/three.txt"));
        return save;
    };
    ed::set_file_fault([](std::string_view at) { return at == "write settings.json" || at == "write old/two/three.txt" ? ed::FileFault::Fail : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && f.tree() == before);
    JAGE_CHECK(r.problems.size() == 2 && names(r.problems, "settings.json", "a test stopped it") && names(r.problems, "old/two/three.txt", "a test stopped it"));
    ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan(), r) == nullptr && f.tree() != before);
    ed::set_file_fault({});
    const std::vector<std::string> open = ed::KeptStore(f.host.kept).marked(ed::KeptStore::Mark::Open);
    JAGE_CHECK(open.size() == 1);
    for (const std::string& id : open) JAGE_CHECK(p::write_text(p::join(ed::KeptStore(f.host.kept).path(id), "state.json"), "{"));
    const auto back = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(back.size() == 1 && back.front().result.ok && f.tree() == before && !ed::FileTransaction::left_open(f.host));
}

// A journal takes a file back only while it is exactly as the step left it, and only once: edited, deleted or of an engine this one does not know, it is named and set aside.
JAGE_TEST(files, a_journal_meets_newer_files_once) {
    const Folder f("files-newer");
    ed::FileResult r;
    const ed::KeptStore store(f.host.kept);
    const auto save = [&](const char* a, const char* b, const char* c) {
        ed::FilePlan plan("Save main");
        plan.passing = true;
        for (const auto& [name, text] : {std::pair{"a.json", a}, std::pair{"b.json", b}, std::pair{"c.json", c}}) if (p::exists(f.at(name))) plan.write(name, text, f.hash(name)); else plan.write(name, text);
        return ed::FileTransaction::apply(f.host, plan, r) != nullptr;
    };
    const auto cut = [&](const char* a, const char* b, const char* c) {
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(!save(a, b, c));
        ed::set_file_fault({});
    };
    f.write("a.json", "a1");
    f.write("b.json", "b1");
    cut("a2", "b2", "c2");
    f.write("b.json", "pulled");
    const auto first = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(first.size() == 1 && first.front().result.problems.size() == 1 && first.front().result.problems.front().path == "b.json" && ed::FileTransaction::text(first.front()).find("b.json") != std::string::npos);
    JAGE_CHECK(f.tree() == (Tree{{"a.json", "a1"}, {"b.json", "pulled"}}));
    JAGE_CHECK(save("a2", "b2", "c2") && ed::FileTransaction::recover(f.host).empty() && f.tree() == (Tree{{"a.json", "a2"}, {"b.json", "b2"}, {"c.json", "c2"}}));
    // deleted since: it does not come back
    cut("a3", "b3", "c3");
    JAGE_CHECK(p::remove_file(f.at("a.json")));
    const auto second = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(second.size() == 1 && second.front().result.problems.size() == 1 && second.front().result.text().find("removed in the meantime") != std::string::npos);
    JAGE_CHECK(f.tree() == (Tree{{"b.json", "b2"}, {"c.json", "c2"}}) && ed::FileTransaction::recover(f.host).empty());
    // a stuck journal as an engine before this one left it, ready to be tried again
    cut("a4", "b4", "c4");
    const std::string id = store.marked(ed::KeptStore::Mark::Open).front();
    JAGE_CHECK(store.mark(id, ed::KeptStore::Mark::Stuck) && p::remove_file(p::join(f.host.kept, "open/" + id)));
    const Tree half = f.tree();
    JAGE_CHECK(ed::FileTransaction::recover(f.host).empty() && f.tree() == half && !p::exists(p::join(store.path(id), "journal.json")) && p::exists(p::join(store.path(id), "journal.stuck.json")));
    // of a newer engine: an open leaves it for that one, a step that goes on without it sets it aside
    cut("a5", "b5", "c5");
    const std::string newer = store.marked(ed::KeptStore::Mark::Open).front(), journal = p::join(store.path(newer), "journal.json");
    std::string text;
    JAGE_CHECK(p::read_text(journal, text) && p::write_text(journal, text.replace(text.find("\"version\": 1"), 12, "\"version\": 2")));
    JAGE_CHECK(ed::FileTransaction::recover(f.host).size() == 1 && ed::FileTransaction::left_open(f.host));
    JAGE_CHECK(save("a6", "b6", "c6") && !ed::FileTransaction::left_open(f.host) && !p::exists(journal) && f.tree() == (Tree{{"a.json", "a6"}, {"b.json", "b6"}, {"c.json", "c6"}}));
}

// A step that runs holds the project's lock and is not touched; cut short, it goes back though its process lives. A journal this engine cannot read changes nothing and is named.
JAGE_TEST(files, a_recovery_takes_only_what_it_understands) {
    const Folder f("files-foreign");
    f.fill();
    ed::FileResult r;
    const auto crash = [&] {
        ed::set_file_fault([](std::string_view at) { return at.starts_with("write") ? ed::FileFault::Crash : ed::FileFault::None; });
        JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr);
        ed::set_file_fault({});
    };
    const Tree before = f.tree();
    {
        const std::unique_ptr<ed::FileRun> run = ed::FileRun::begin(f.host, f.plan(), r);
        JAGE_CHECK(run != nullptr);
        if (run == nullptr) return;
        run->files();
        const Tree made = f.tree();
        const auto busy = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(busy.size() == 1 && busy.front().id.empty() && !busy.front().result.ok && made != before && f.tree() == made);
        const auto step = run->end(r);
        JAGE_CHECK(step != nullptr && f.tree() == made && step->undo().ok && f.tree() == before);
    }
    const ed::KeptStore store(f.host.kept);
    std::string text, journal;
    j::Value v;
    j::ParseError error;
    crash();
    for (const std::string& id : store.marked(ed::KeptStore::Mark::Open)) {
        journal = p::join(store.path(id), "journal.json");
        JAGE_CHECK(p::read_text(journal, text) && j::parse(text, v, error) && p::write_text(journal, text.replace(text.find(v.find("owner")->as_string()), v.find("owner")->as_string().size(), store.owner())));
    }
    const auto own = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(!journal.empty() && own.size() == 1 && own.front().result.ok && f.tree() == before);
    crash();
    const std::vector<std::string> open = store.marked(ed::KeptStore::Mark::Open);
    JAGE_CHECK(open.size() == 1);
    if (open.size() != 1) return;
    journal = p::join(store.path(open.front()), "journal.json");
    JAGE_CHECK(p::read_text(journal, text));
    const Tree half = f.tree();
    const auto with = [&](std::string_view from, const std::string& to) { std::string now = text; now.replace(now.find(from), from.size(), to); JAGE_CHECK(p::write_text(journal, now)); };
    with("\"version\": 1", "\"version\": 2");
    const auto foreign = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(foreign.size() == 1 && foreign.front().result.text().find("another version") != std::string::npos && f.tree() == half);
    JAGE_CHECK(p::write_text(journal, "torn"));
    const auto torn = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(torn.size() == 1 && torn.front().result.text().find("cannot be read") != std::string::npos && f.tree() == half && ed::FileTransaction::recover(f.host).empty());
}

// A file edited between the check and its turn fails the step and nothing is stuck; what a failed or undone step brings back has its mode.
JAGE_TEST(files, a_step_that_changed_nothing_puts_nothing_back) {
    const Folder f("files-between");
    f.fill();
    Tree want = f.tree();
    ed::FileResult r;
    ed::set_file_fault([&](std::string_view at) { if (at.starts_with("write settings")) f.write("settings.json", "edited meanwhile, no JSON"); return ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, f.plan(), r) == nullptr);
    ed::set_file_fault({});
    want["settings.json"] = "edited meanwhile, no JSON";
    const ed::KeptStore store(f.host.kept);
    JAGE_CHECK(f.tree() == want && r.text().find("put back") == std::string::npos && store.marked(ed::KeptStore::Mark::Stuck).empty() && store.marked(ed::KeptStore::Mark::Open).empty());
#if !defined(_WIN32)
    const Folder g("files-mode");
    g.write("run.sh", "old");
    g.write("gone.sh", "gone");
    g.write("from.sh", "copied");
    for (const char* x : {"run.sh", "gone.sh", "from.sh"}) JAGE_CHECK(p::set_file_mode(g.at(x), 0755));
    ed::FilePlan plan("Modes");
    plan.write("run.sh", "new", g.hash("run.sh"));
    plan.remove("gone.sh");
    plan.copy(g.at("from.sh"), "to.sh");
    const auto step = ed::FileTransaction::apply(g.host, plan, r);
    print(r);
    JAGE_CHECK(step != nullptr && p::file_mode(g.at("run.sh")) == 0755 && p::file_mode(g.at("to.sh")) == 0755);
    if (step == nullptr) return;
    JAGE_CHECK(step->undo().ok && p::file_mode(g.at("run.sh")) == 0755 && p::file_mode(g.at("gone.sh")) == 0755 && step->redo().ok && p::file_mode(g.at("run.sh")) == 0755 && p::file_mode(g.at("to.sh")) == 0755);
#endif
}

// A file that comes into a folder while the step removes it stays, and the folder with it.
JAGE_TEST(files, a_removal_takes_only_what_was_kept) {
    const Folder f("files-newcomer");
    f.fill();
    Tree want = f.tree();
    ed::FileResult r;
    ed::FilePlan plan("Remove");
    plan.remove("old");
    ed::set_file_fault([&](std::string_view at) { if (at == "journal" && !p::exists(f.at("old/new.txt"))) f.write("old/new.txt", "new"); return ed::FileFault::None; });
    JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr);
    ed::set_file_fault({});
    want["old/new.txt"] = "new";
    print(r);
    JAGE_CHECK(f.tree() == want);
    ed::FilePlan inside("Inside");
    inside.move("looks", "kept");
    inside.remove("looks/base.png");
    JAGE_CHECK(names(ed::FileTransaction::check(f.host, inside), "looks/base.png", "which moves"));
    // a removal that names the bytes it read takes no others
    ed::FilePlan read("Read"), stale("Stale");
    stale.remove("settings.json", f.hash("looks/base.png"));
    JAGE_CHECK(names(ed::FileTransaction::check(f.host, stale), "settings.json", "edited in the meantime"));
    read.remove("settings.json", f.hash("settings.json"));
    JAGE_CHECK(ed::FileTransaction::apply(f.host, read, r) != nullptr && !p::exists(f.at("settings.json")));
}

// M2 of its review: a files step joined with a scene command leaves the scene unsaved, in both directions, with its selection; a step
// whose files can never go back is passed by files=skip, and the steps below it are reached.
JAGE_TEST(files, joined_steps_mark_the_scene_and_a_blocked_one_can_be_passed) {
    const jage::test::TempDir dir("files-joined");
    const std::string game = dir.child("game"), made = p::join(game, "data/made.json");
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error));
    ed::Session s;
    s.autosave_enabled = false;
    JAGE_CHECK(s.open_project(game, error) && s.open_scene("main", error) != nullptr);
    if (s.active() == nullptr) return;
    const std::size_t before = s.active()->doc->entity_count();
    const auto run = [&](const char* command, const char* files = nullptr) { return s.run(command, files != nullptr ? j::Value(j::Object{{"files", j::Value(files)}}) : j::Value(j::Object{})); };
    const auto composite = [&](const char* file, const char* entity) {
        const std::size_t mark = s.undo_mark();
        ed::FilePlan plan(std::string("Import ") + entity);
        plan.write(file, entity);
        ed::FileResult r;
        const bool ok = s.apply_files(plan, r).ok && s.run("entity.create", j::Value(j::Object{{"name", j::Value(entity)}})).ok;
        s.join_undo(mark);
        return ok;
    };
    JAGE_CHECK(composite("data/made.json", "Made") && s.save_scene(*s.active(), error) && !s.active()->dirty);
    JAGE_CHECK(run("edit.undo").ok && !p::exists(made) && s.active()->doc->entity_count() == before && s.active()->dirty);
    JAGE_CHECK(s.save_scene(*s.active(), error) && run("edit.redo").ok && p::exists(made) && s.active()->doc->entity_count() == before + 1 && s.active()->dirty && s.selection().size() == 1);
    // the moved folder's old place is taken again: refused now and always, until the person passes it
    ed::FilePlan moved("Move data");
    moved.move("data", "moved");
    ed::FileResult r;
    JAGE_CHECK(s.apply_files(moved, r).ok && p::create_directories(p::join(game, "data")) && p::write_text(made, "from a checkout"));
    const ed::CommandResult refused = run("edit.undo");
    JAGE_CHECK(!refused.ok && refused.error.find("files=skip") != std::string::npos && !run("edit.undo", "leave").ok);
    JAGE_CHECK(run("edit.undo", "skip").ok && p::exists(p::join(game, "moved/made.json")));
    JAGE_CHECK(run("edit.redo").ok && p::exists(p::join(game, "moved/made.json")));  // it is still done
}

JAGE_TEST(files, dropping_a_finished_run_keeps_the_lock_of_its_undo) {
    const Folder f("files-run-lock");
    f.fill();
    const Tree before = f.tree();
    ed::FileResult r;
    auto first = ed::FileRun::begin(f.host, f.plan(), r);
    JAGE_CHECK(first != nullptr);
    if (!first) return;
    first->files();
    const auto step = first->end(r);
    JAGE_CHECK(r.ok && step);
    if (!step) return;
    const auto undo = ed::FileRun::begin(step, false, ed::OnChange::Refuse, r);
    JAGE_CHECK(undo != nullptr);
    if (!undo) return;
    std::thread([&] { undo->files(); }).join();
    first.reset();
    p::FileLock other;
    const std::string path = p::join(f.host.kept, "running.lock");
    bool busy = false;
    JAGE_CHECK(!other.acquire(path, &busy) && busy);
    other.release();
    JAGE_CHECK(undo->end(r) == step && r.ok && f.tree() == before);
    JAGE_CHECK(other.acquire(path));
}

// The end of a run in three parts is written on another thread; one that cannot be written takes the step back as ever.
JAGE_TEST(files, a_run_closes_on_another_thread_and_goes_back_when_its_end_is_not_written) {
    const Folder f("files-close");
    f.fill();
    const Tree before = f.tree();
    for (const bool fails : {false, true}) {
        ed::FileResult r;
        const std::unique_ptr<ed::FileRun> run = ed::FileRun::begin(f.host, f.plan(), r);
        JAGE_CHECK(run != nullptr);
        if (run == nullptr) return;
        run->files();
        run->turn_states();
        JAGE_CHECK(ed::FileTransaction::left_open(f.host));
        if (fails) ed::set_file_fault([](std::string_view at) { return at == "journal" ? ed::FileFault::Fail : ed::FileFault::None; });
        std::thread([&] { run->write_end(); }).join();
        ed::set_file_fault({});
        JAGE_CHECK(ed::FileTransaction::left_open(f.host) == fails);
        const auto step = run->end(r);
        JAGE_CHECK(r.ok == !fails && (step == nullptr) == fails && (f.tree() == before) == fails && !ed::FileTransaction::left_open(f.host));
        if (step != nullptr) JAGE_CHECK(step->undo().ok && f.tree() == before && step->redo().ok && step->undo().ok);
    }
}

// The state of a step that reads its file, as an asset database does.
struct Reads final : ed::FileParticipant {
    explicit Reads(std::string f) : file(std::move(f)) {}
    std::optional<ed::FileProblem> refuse(bool) const override { return std::nullopt; }
    bool turn(bool, ed::OnChange, std::string&) override { there = p::exists(file); return true; }
    std::string file;
    bool there = true;
};
JAGE_TEST(files, a_state_goes_back_after_the_files_it_reads) {
    Folder f("files-state-order");
    f.write("a.txt", "a");
    ed::FilePlan plan("Move a");
    plan.move("a.txt", "b.txt");
    const auto state = std::make_shared<Reads>(f.at("b.txt"));
    plan.with(state);
    int journals = 0;
    ed::set_file_fault([&](std::string_view at) { return at == "journal" && ++journals == 2 ? ed::FileFault::Fail : ed::FileFault::None; });
    ed::FileResult r;
    const auto done = ed::FileTransaction::apply(f.host, plan, r);
    ed::set_file_fault({});
    JAGE_CHECK(done == nullptr && !r.ok && f.text("a.txt") == "a" && !state->there);
}

// `jage edit` and `jage mcp` end with their session still open.
JAGE_TEST(files_child, a_session_until_the_end) {
    std::string folder, error;
    if (!p::get_env("JAGE_TEST_FILES_PROJECT", folder)) return;
    ed::Session& s = ed::global_session();
    s.autosave_enabled = false;
    ed::FilePlan plan("Write one");
    plan.write("data/one.json", "1");
    ed::FileResult r;
    JAGE_CHECK(s.open_project(folder, error) && s.open_scene("main", error) != nullptr && s.apply_files(plan, r).ok);
}
JAGE_TEST(files, a_process_ends_well_with_its_session_open) {
    const jage::test::TempDir dir("files-exit");
    const std::string game = dir.child("game");
    std::string error;
    JAGE_CHECK(sc::Project::create(game, "Game", error) && p::set_env("JAGE_TEST_FILES_PROJECT", game));
    p::ProcessResult res;
    const std::string_view args[] = {"files_child"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), args, res) && p::exists(p::join(game, "data/one.json")));
    (void)p::unset_env("JAGE_TEST_FILES_PROJECT");
}

// FileTransaction::update_writes retries a transient file hold and recovers cleanly after a crash between journal and rename.
JAGE_TEST(files, update_writes_retries_transient_fault_and_recovers_after_crash) {
    const Folder f("files-update-writes-fault");
    f.write("a.txt", "a");
    ed::FilePlan plan("Slider");
    plan.write("a.txt", "v1", f.hash("a.txt"));
    ed::FileResult r;
    const auto tx = ed::FileTransaction::apply(f.host, plan, r);
    JAGE_CHECK(tx != nullptr && r.ok && f.text("a.txt") == "v1");
    if (tx == nullptr) return;

    int calls = 0;
    ed::set_file_fault([&](std::string_view at) {
        if (at == "write a.txt" && ++calls == 1) return ed::FileFault::Fail;
        return ed::FileFault::None;
    });
    const ed::FileResult retry = tx->update_writes({{"a.txt", "v2", std::nullopt}});
    ed::set_file_fault({});
    JAGE_CHECK(retry.ok && calls == 2 && f.text("a.txt") == "v2");

    ed::set_file_fault([](std::string_view at) {
        return at == "write a.txt" ? ed::FileFault::Crash : ed::FileFault::None;
    });
    const ed::FileResult crashed = tx->update_writes({{"a.txt", "v3", std::nullopt}});
    ed::set_file_fault({});
    JAGE_CHECK(!crashed.ok && f.text("a.txt") == "v2");

    const std::vector<ed::FileTransaction::Recovered> rec = ed::FileTransaction::recover(f.host);
    JAGE_CHECK(rec.size() == 1 && rec[0].result.ok && rec[0].restored == 1 && f.text("a.txt") == "a");
    std::vector<p::FileInfo> listing;
    JAGE_CHECK(p::list_directory(f.dir.child("p"), listing));
    for (const p::FileInfo& fi : listing) JAGE_CHECK(fi.name.find(".tmp-") == std::string::npos);
}

// Linked project folder: new file follows confinement, keeps external-edit checks and refuses climbing or leaf links.
JAGE_TEST(files, linked_folder_new_file_follows_confinement_and_guards_existing) {
    Folder f("files-link-new");
    f.host.kept = f.at("cache/recovery/kept");
    const std::string outside = f.dir.child("outside"), other = f.dir.child("other");
    JAGE_CHECK(p::create_directories(outside) && p::create_directories(other));
    if (!p::create_directory_link(outside, f.at("linked"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const std::string resolved_out = p::resolved_path(outside);
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        ed::FilePlan plan("Denied new");
        plan.write("linked/denied.txt", "no");
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr && !r.ok && r.text().find("outside its root") != std::string::npos);
    }
    JAGE_CHECK(!p::exists(p::join(outside, "denied.txt")));
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p")), other}, {}});
        ed::FilePlan plan("Wrong allow");
        plan.write("linked/wrong.txt", "no");
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, plan, r) == nullptr && !r.ok);
    }
    JAGE_CHECK(!p::exists(p::join(outside, "wrong.txt")));
    {
        ed::FilePlan plan("Person new");
        plan.write("linked/sub/person.txt", "hello");
        ed::FileResult r;
        const auto tx = ed::FileTransaction::apply(f.host, plan, r);
        std::string got;
        JAGE_CHECK(tx != nullptr && r.ok && p::read_text(p::join(outside, "sub/person.txt"), got) && got == "hello");
        ed::FilePlan dup("Duplicate");
        dup.write("linked/sub/person.txt", "again");
        ed::FileResult dr;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, dup, dr) == nullptr && dr.text().find("already exists") != std::string::npos);
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p")), resolved_out}, {}});
        ed::FilePlan plan("Allowed new");
        plan.write("linked/allowed.txt", "yes");
        ed::FileResult r;
        const auto tx = ed::FileTransaction::apply(f.host, plan, r);
        std::string got;
        JAGE_CHECK(tx != nullptr && r.ok && p::read_text(p::join(outside, "allowed.txt"), got) && got == "yes");
    }
    {
        ed::FilePlan climb("Climb");
        climb.write("../outside/climb.txt", "no");
        ed::FileResult cr;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, climb, cr) == nullptr && !p::exists(p::join(outside, "climb.txt")));
    }
    const std::string secret = p::join(other, "secret.txt");
    JAGE_CHECK(p::write_text(secret, "keep"));
    if (p::create_symlink(secret, p::join(outside, "leaf.txt"))) {
        ed::FilePlan leaf("Leaf link");
        leaf.write("linked/leaf.txt", "bad", jage::core::content_hash(std::string_view("keep")));
        ed::FileResult lr;
        std::string got;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, leaf, lr) == nullptr && lr.text().find("is no plain file") != std::string::npos);
        JAGE_CHECK(p::read_text(secret, got) && got == "keep");
    }
}

// Linked project folder: replace checks real-target hash, keeps replaced bytes in kept store, and honours confinement.
JAGE_TEST(files, linked_folder_replace_follows_confinement_and_guards_external_edits) {
    Folder f("files-link-replace");
    f.host.kept = f.at("cache/recovery/kept");
    const std::string outside = f.dir.child("outside"), target = p::join(outside, "doc.txt");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(target, "v1"));
    if (!p::create_directory_link(outside, f.at("linked"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const std::string resolved_out = p::resolved_path(outside);
    const jage::core::ContentHash h1 = jage::core::content_hash(std::string_view("v1"));
    const jage::core::ContentHash stale = jage::core::content_hash(std::string_view("other"));
    {
        ed::FilePlan bad("Stale");
        bad.write("linked/doc.txt", "v2", stale);
        ed::FileResult r;
        std::string got;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, bad, r) == nullptr && r.text().find("edited in the meantime") != std::string::npos);
        JAGE_CHECK(p::read_text(target, got) && got == "v1");
    }
    std::string kept_id;
    {
        ed::FilePlan plan("Person replace");
        plan.write("linked/doc.txt", "v2", h1);
        ed::FileResult r;
        const auto tx = ed::FileTransaction::apply(f.host, plan, r);
        std::string got, kept;
        JAGE_CHECK(tx != nullptr && r.ok && p::read_text(target, got) && got == "v2");
        if (tx != nullptr) {
            kept_id = tx->kept_id();
            JAGE_CHECK(p::read_text(p::join(ed::KeptStore(f.host.kept).path(kept_id), "files/linked/doc.txt"), kept) && kept == "v1");
        }
    }
    const jage::core::ContentHash h2 = jage::core::content_hash(std::string_view("v2"));
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        ed::FilePlan denied("Denied replace");
        denied.write("linked/doc.txt", "v3", h2);
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, denied, r) == nullptr && r.text().find("outside its root") != std::string::npos);
    }
    {
        std::string got;
        JAGE_CHECK(p::read_text(target, got) && got == "v2");
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p")), resolved_out}, {}});
        ed::FilePlan allowed("Allowed replace");
        allowed.write("linked/doc.txt", "v3", h2);
        ed::FileResult r;
        std::string got;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, allowed, r) != nullptr && r.ok && p::read_text(target, got) && got == "v3");
    }
}

// Linked project folder: delete checks real-target hash, refuses removing the link itself, and honours confinement.
JAGE_TEST(files, linked_folder_delete_follows_confinement_and_guards_external_edits) {
    Folder f("files-link-delete");
    f.host.kept = f.at("cache/recovery/kept");
    const std::string outside = f.dir.child("outside"), gone = p::join(outside, "gone.txt"), allowed_file = p::join(outside, "allowed.txt");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(gone, "v1") && p::write_text(allowed_file, "a1"));
    if (!p::create_directory_link(outside, f.at("linked"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const std::string resolved_out = p::resolved_path(outside);
    const jage::core::ContentHash h1 = jage::core::content_hash(std::string_view("v1"));
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        ed::FilePlan denied("Denied delete");
        denied.remove("linked/gone.txt", h1);
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, denied, r) == nullptr && r.text().find("outside its root") != std::string::npos);
    }
    JAGE_CHECK(p::exists(gone));
    JAGE_CHECK(p::write_text(gone, "v2"));
    {
        ed::FilePlan stale("Stale delete");
        stale.remove("linked/gone.txt", h1);
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, stale, r) == nullptr && r.text().find("edited in the meantime") != std::string::npos && p::exists(gone));
    }
    {
        ed::FilePlan link_rm("Remove link itself");
        link_rm.remove("linked");
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, link_rm, r) == nullptr && r.text().find("is a link") != std::string::npos && p::exists(gone));
    }
    {
        ed::FilePlan plan("Person delete");
        plan.remove("linked/gone.txt", jage::core::content_hash(std::string_view("v2")));
        ed::FileResult r;
        const auto tx = ed::FileTransaction::apply(f.host, plan, r);
        std::string kept;
        JAGE_CHECK(tx != nullptr && r.ok && !p::exists(gone));
        if (tx != nullptr) JAGE_CHECK(p::read_text(p::join(ed::KeptStore(f.host.kept).path(tx->kept_id()), "files/linked/gone.txt"), kept) && kept == "v2");
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p")), resolved_out}, {}});
        ed::FilePlan allowed("Allowed delete");
        allowed.remove("linked/allowed.txt", jage::core::content_hash(std::string_view("a1")));
        ed::FileResult r;
        JAGE_CHECK(ed::FileTransaction::apply(f.host, allowed, r) != nullptr && r.ok && !p::exists(allowed_file));
    }
}

// Linked project folder: undo and redo honour confinement and refuse overwriting an outside edit on the real target.
JAGE_TEST(files, linked_folder_undo_and_redo_follow_confinement_and_guard_external_edits) {
    Folder f("files-link-undo");
    f.host.kept = f.at("cache/recovery/kept");
    const std::string outside = f.dir.child("outside"), doc = p::join(outside, "doc.txt"), fresh = p::join(outside, "sub/fresh.txt");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(doc, "v1"));
    if (!p::create_directory_link(outside, f.at("linked"))) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }
    const std::string resolved_out = p::resolved_path(outside);
    ed::FilePlan plan("Edit linked");
    plan.write("linked/doc.txt", "v2", jage::core::content_hash(std::string_view("v1")));
    plan.write("linked/sub/fresh.txt", "n");
    ed::FileResult r;
    const auto tx = ed::FileTransaction::apply(f.host, plan, r);
    JAGE_CHECK(tx != nullptr && r.ok && p::exists(fresh));
    if (tx == nullptr) return;
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        const ed::FileResult ur = tx->undo();
        JAGE_CHECK(!ur.ok && ur.text().find("outside its root") != std::string::npos);
    }
    {
        std::string got;
        JAGE_CHECK(p::read_text(doc, got) && got == "v2" && p::exists(fresh));
    }
    JAGE_CHECK(p::write_text(doc, "external"));
    {
        const ed::FileResult ur = tx->undo(ed::OnChange::Refuse);
        std::string got;
        JAGE_CHECK(!ur.ok && ur.text().find("edited since") != std::string::npos && p::read_text(doc, got) && got == "external" && p::exists(fresh));
    }
    {
        const ed::FileResult ur = tx->undo(ed::OnChange::Replace);
        std::string got;
        JAGE_CHECK(ur.ok && p::read_text(doc, got) && got == "v1" && !p::exists(fresh) && !p::exists(p::join(outside, "sub")));
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p")), resolved_out}, {}});
        const ed::FileResult rr = tx->redo();
        std::string got, fg;
        JAGE_CHECK(rr.ok && p::read_text(doc, got) && got == "external" && p::read_text(fresh, fg) && fg == "n");
    }
}

// An open journal touching a linked folder stays open when a confined caller cannot reach it, then recovers cleanly for a person.
JAGE_TEST(files, linked_folder_open_recovery_stays_open_under_refused_confinement_and_recovers_for_person) {
    Folder f("linked-open-recover");
    f.host.kept = f.at("cache/recovery/kept");
    const jage::test::TempDir out_dir("linked-open-recover-out");
    const std::string outside = out_dir.path();
    const std::string linked = f.at("linked");
    if (!p::create_directory_link(outside, linked)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }

    // Case A: new file written in an open transaction left behind on crash.
    const std::string added = p::join(outside, "added.txt");
    {
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        ed::FilePlan plan("Create linked");
        plan.passing = true;
        plan.write("linked/added.txt", "fresh");
        ed::FileResult r;
        (void)ed::FileTransaction::apply(f.host, plan, r);
        ed::set_file_fault({});
        JAGE_CHECK(!r.ok && p::exists(added) && ed::FileTransaction::left_open(f.host));
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        const auto rec = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(!rec.empty() && !rec.front().result.ok && ed::FileTransaction::left_open(f.host));
    }
    JAGE_CHECK(p::exists(added));
    {
        const auto rec = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(rec.size() == 1 && rec.front().result.ok && !p::exists(added) && !ed::FileTransaction::left_open(f.host));
    }

    // Case B: replaced file in an open transaction left behind on crash must not be marked stuck under refused confinement.
    const std::string existing = p::join(outside, "existing.txt");
    JAGE_CHECK(p::write_text(existing, "before"));
    {
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        ed::FilePlan plan("Replace linked");
        plan.passing = true;
        plan.write("linked/existing.txt", "after", jage::core::content_hash(std::string_view("before")));
        ed::FileResult r;
        (void)ed::FileTransaction::apply(f.host, plan, r);
        ed::set_file_fault({});
        std::string got;
        JAGE_CHECK(!r.ok && p::read_text(existing, got) && got == "after" && ed::FileTransaction::left_open(f.host));
    }
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        const auto rec = ed::FileTransaction::recover(f.host);
        JAGE_CHECK(!rec.empty() && !rec.front().result.ok && ed::FileTransaction::left_open(f.host));
    }
    {
        const auto rec = ed::FileTransaction::recover(f.host);
        std::string got;
        JAGE_CHECK(rec.size() == 1 && rec.front().result.ok && p::read_text(existing, got) && got == "before" && !ed::FileTransaction::left_open(f.host));
    }
}

// When a link target is gone, unconfined recovery restores the other reachable steps instead of abandoning the whole step.
JAGE_TEST(files, unconfined_open_recovery_restores_reachable_steps_when_link_target_is_gone) {
    Folder f("linked-open-partial");
    f.host.kept = f.at("cache/recovery/kept");
    const jage::test::TempDir out_dir("linked-open-partial-out");
    const std::string outside = out_dir.path();
    const std::string linked = f.at("linked");
    if (!p::create_directory_link(outside, linked)) { std::printf("    cannot make a folder link here\n"); JAGE_CHECK(false); return; }

    const std::string local_file = f.at("assets/local.txt");
    const std::string fresh_file = f.at("assets/fresh.txt");
    const std::string remote_file = p::join(outside, "remote.txt");
    JAGE_CHECK(p::create_directories(f.at("assets")) && p::write_text(local_file, "before-local") && p::write_text(remote_file, "before-remote"));

    {
        ed::set_file_fault([](std::string_view at) { return at == "end" ? ed::FileFault::Crash : ed::FileFault::None; });
        ed::FilePlan plan("Mixed linked and local");
        plan.passing = true;
        plan.write("assets/local.txt", "after-local", jage::core::content_hash(std::string_view("before-local")));
        plan.write("linked/remote.txt", "after-remote", jage::core::content_hash(std::string_view("before-remote")));
        plan.write("linked/added.txt", "created-remote");
        plan.write("assets/fresh.txt", "created-fresh");
        ed::FileResult r;
        (void)ed::FileTransaction::apply(f.host, plan, r);
        ed::set_file_fault({});
        std::string got_local, got_remote;
        JAGE_CHECK(!r.ok && p::read_text(local_file, got_local) && got_local == "after-local");
        JAGE_CHECK(p::read_text(remote_file, got_remote) && got_remote == "after-remote" && p::exists(fresh_file));
        JAGE_CHECK(ed::FileTransaction::left_open(f.host));
    }

    // Remove the linked target so linked/remote.txt cannot be resolved any more.
    JAGE_CHECK(p::remove_file(remote_file) && p::remove_file(p::join(outside, "added.txt")) && p::remove_directory(outside) && !p::exists(outside));

    // Confined recovery still leaves the whole open entry untouched to try again.
    {
        const p::ConfinementScope held({{p::resolved_path(f.dir.child("p"))}, {}});
        const auto rec = ed::FileTransaction::recover(f.host);
        std::string got_local;
        JAGE_CHECK(!rec.empty() && !rec.front().result.ok && ed::FileTransaction::left_open(f.host));
        JAGE_CHECK(p::read_text(local_file, got_local) && got_local == "after-local" && p::exists(fresh_file));
    }

    // Unconfined recovery restores every reachable step, reports the missing link, and closes as stuck.
    {
        const auto rec = ed::FileTransaction::recover(f.host);
        std::string got_local;
        const bool read_ok = p::read_text(local_file, got_local);
        if (rec.size() != 1 || rec.front().restored != 2 || got_local != "before-local" || p::exists(fresh_file)) {
            std::printf("    rec=%zu ok=%d restored=%zu local=%s fresh=%d text=%s\n", rec.size(),
                        rec.empty() ? -1 : static_cast<int>(rec.front().result.ok),
                        rec.empty() ? std::size_t{0} : rec.front().restored,
                        got_local.c_str(), static_cast<int>(p::exists(fresh_file)),
                        rec.empty() ? "" : rec.front().result.text().c_str());
        }
        JAGE_CHECK(rec.size() == 1 && !rec.front().result.ok && rec.front().restored == 2);
        JAGE_CHECK(read_ok && got_local == "before-local" && !p::exists(fresh_file));
        JAGE_CHECK(rec.front().result.text().find("linked/remote.txt") != std::string::npos);
        bool remote_has_kept = false, added_has_kept = false, saw_added = false;
        for (const ed::FileProblem& prob : rec.front().result.problems) {
            if (prob.path == "linked/remote.txt") remote_has_kept = prob.reason.find("its kept copy is in") != std::string::npos;
            if (prob.path == "linked/added.txt") { saw_added = true; added_has_kept = prob.reason.find("its kept copy is in") != std::string::npos; }
        }
        JAGE_CHECK(remote_has_kept && saw_added && !added_has_kept);
        JAGE_CHECK(!ed::FileTransaction::left_open(f.host));
    }
}
