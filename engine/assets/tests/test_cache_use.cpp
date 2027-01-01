// What a project's sessions use of its derivation cache (manual 10, "What a project uses"): it stays, whatever the bound.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <sys/time.h>
#include <unistd.h>
#endif

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/doctor.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"

namespace a = jage::assets;
namespace p = jage::platform;
using Session = a::DerivationCache::UseSession;
using Use = Session::Use;

namespace {

bool require_child_process() {
#if defined(__EMSCRIPTEN__)
    jage::test::skip("a web page cannot start a child process");
    return false;
#else
    return true;
#endif
}

constexpr std::size_t kSize = 1000;  // of every entry

jage::core::Sha256 key_of(const std::string& name) { return jage::core::sha256("use " + name); }
std::vector<std::uint8_t> blob() { return std::vector<std::uint8_t>(kSize, 0x5Au); }

struct Project {
    jage::test::TempDir folder;
    std::string root, dir, lists;
    explicit Project(const char* tag) : folder(std::string("use-") + tag), root(folder.path()), dir(p::join(root, "cache/derived")), lists(p::join(dir, ".used")) {}
    [[nodiscard]] bool has(const std::string& name) const {
        const std::string hex = key_of(name).hex();
        return p::exists(p::join(p::join(dir, hex.substr(0, 2)), hex));
    }
    [[nodiscard]] std::size_t count(const std::vector<std::string>& names) const { return static_cast<std::size_t>(std::ranges::count_if(names, [&](const std::string& n) { return has(n); })); }
    [[nodiscard]] std::uint64_t bytes() const { return a::DerivationCache(dir, std::string_view{}, 0u).bytes(); }
    [[nodiscard]] std::vector<std::string> files(std::string_view end) const {
        std::vector<p::FileInfo> all;
        (void)p::list_directory(lists, all);
        std::vector<std::string> out;
        for (const p::FileInfo& f : all) if (f.name.ends_with(end)) out.push_back(f.name);
        std::ranges::sort(out);
        return out;
    }
};

std::vector<std::string> named(const std::string& prefix, int n) {
    std::vector<std::string> out;
    for (int i = 0; i < n; ++i) out.push_back(prefix + std::to_string(i));
    return out;
}

// The warnings that name the setting, while it lives.
struct Said {
    std::vector<std::string> lines;
    void* user = nullptr;
    jage::core::DiagnosticSink before = jage::core::diagnostic_sink(&user);
    Said() {
        jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* to) {
            if (d.severity != jage::core::Severity::Info) static_cast<Said*>(to)->lines.emplace_back(d.message);
        }, this);
    }
    ~Said() { jage::core::set_diagnostic_sink(before, user); }
};

struct Start { int derived = 0; Use use; };
// One start of a game: it reads what it needs and derives what is not there, under the hold a player has.
Start start(const Project& project, std::uint64_t bound, const std::vector<std::string>& needs, std::string_view kind = "play") {
    Start out;
    a::DerivationCache cache(project.dir, std::string_view{}, bound);
    Session session(cache, kind);
    {
        const a::DerivationCache::PinScope hold(cache, true, true);
        std::vector<std::uint8_t> got;
        for (const std::string& n : needs) {
            if (cache.read(key_of(n), got)) continue;
            ++out.derived;
            JAGE_CHECK(cache.write(key_of(n), blob()));
        }
        session.started();
        out.use = session.finish();
    }
    return out;
}

// A write of something no session uses, as a tool without one makes it.
void write_unused(const Project& project, const std::string& name) {
    a::DerivationCache tool(project.dir, std::string_view{}, 0u);
    JAGE_CHECK(tool.write(key_of(name), blob()));
}

#if !defined(_WIN32)
bool make_older(const std::string& path, std::int64_t seconds) {
    const auto at = static_cast<time_t>(p::wall_ns() / 1'000'000'000 - seconds);
    const timeval times[2] = {{at, 0}, {at, 0}};
    return ::utimes(path.c_str(), times) == 0;
}
#endif

struct FreeDisk {
    explicit FreeDisk(std::int64_t bytes) { p::detail::set_free_disk_bytes(bytes); }
    ~FreeDisk() { p::detail::set_free_disk_bytes(-1); }
};

}  // namespace

JAGE_TEST(cache_use, hits_on_an_old_entry_never_renew_its_time_on_a_frame_thread) {
    const Project project("frame-hits");
    a::DerivationCache cache(project.dir, std::string_view{}, 0u);
    for (const std::string action : {"read", "has", "touch"}) {
        const auto key = key_of(action);
        const std::string path = cache.path_of(key);
        JAGE_CHECK(cache.write(key, blob()));
        JAGE_CHECK(p::set_modified_time(path, p::wall_ns() - 48ll * 3600 * 1'000'000'000));
        p::FileInfo before, after;
        JAGE_CHECK(p::stat(path, before));
        Session session(cache, "play");
        {
            const jage::core::FrameThread frame("warm cache hit");
            std::vector<std::uint8_t> bytes;
            if (action == "read") JAGE_CHECK(cache.read(key, bytes) && bytes == blob());
            else if (action == "has") JAGE_CHECK(cache.has(key));
            else JAGE_CHECK(cache.touch(key));
        }
        JAGE_CHECK(p::stat(path, after) && before.modified_ns == after.modified_ns);
        JAGE_CHECK(cache.touch(key) && p::stat(path, after) && before.modified_ns < after.modified_ns);
    }
}

// Bug: a project whose derived data is larger than the bound lost a part of it at every end and derived that part again at every start.
JAGE_TEST(cache_use, the_second_and_third_start_over_the_bound_derive_nothing_and_each_says_so_once) {
    const Project project("over");
    const std::vector<std::string> needs = named("asset", 8);
    write_unused(project, "unused");
    for (int n = 0; n < 3; ++n) {
        const Said said;
        const Start s = start(project, 5000, needs);
        std::printf("    start %d derived %d, said %zu: %s\n", n + 1, s.derived, said.lines.size(), said.lines.empty() ? "" : said.lines[0].c_str());
        JAGE_CHECK(s.derived == (n == 0 ? 8 : 0) && s.use.made == static_cast<std::uint64_t>(s.derived) && s.use.thrown_before == 0);
        JAGE_CHECK(project.count(needs) == 8 && !project.has("unused"));
        JAGE_CHECK(s.use.over() && s.use.entries == 8 && s.use.bytes == 8000 && s.use.kept_bytes == 8000 && s.use.limit == 5000);
        JAGE_CHECK(said.lines.size() == 1);
        if (said.lines.size() == 1)
            JAGE_CHECK(said.lines[0].find("8000 bytes") != std::string::npos && said.lines[0].find("5000 bytes") != std::string::npos &&
                       said.lines[0].find("\"settings\": {\"cache\": {\"derivation_max_bytes\": \"10K\"}}") != std::string::npos && said.lines[0].find("project.json") != std::string::npos);
    }
    // the size it names takes the set, and nothing is said any more
    const Said said;
    JAGE_CHECK(start(project, 10 << 10, needs).derived == 0 && said.lines.empty());
}

// The common case while people work: the project is just over the bound and one asset changes between two starts.
JAGE_TEST(cache_use, one_changed_asset_a_session_derives_one_entry_just_over_the_bound) {
    const Project project("edit");
    std::vector<std::string> needs = named("asset", 8);
    JAGE_CHECK(start(project, 7500, needs).derived == 8);
    std::uint64_t most = 0;
    for (std::size_t n = 0; n < 8; ++n) {
        needs[n] += " changed";
        const Start s = start(project, 7500, needs);
        JAGE_CHECK(s.derived == 1 && s.use.thrown_before == 0);
        most = std::max(most, project.bytes());
        JAGE_CHECK(start(project, 7500, needs).derived == 0);
    }
    std::printf("    8000 bytes used, 7500 kept, one entry changed in each of 8 sessions: at most %llu bytes on disk\n", static_cast<unsigned long long>(most));
    JAGE_CHECK(most <= 11000);  // the set and the old versions of the last three sessions
}

JAGE_TEST(cache_use, entries_of_assets_that_are_gone_go_first_and_the_total_returns_under_the_bound) {
    const Project project("gone");
    const std::vector<std::string> all = named("asset", 8), left(all.begin(), all.begin() + 4), gone(all.begin() + 4, all.end());
    JAGE_CHECK(start(project, 5000, all).derived == 8 && project.bytes() == 8000);
    for (int n = 0; n < 3; ++n) JAGE_CHECK(start(project, 5000, left).derived == 0);
    std::printf("    after three sessions without them %zu of the 4 entries of gone assets are left, %llu bytes of 5000\n", project.count(gone), static_cast<unsigned long long>(project.bytes()));
    JAGE_CHECK(project.count(left) == 4 && project.count(gone) == 1 && project.bytes() == 5000);
    // what comes back was thrown away before, and the start says so
    const Start again = start(project, 5000, all);
    JAGE_CHECK(again.derived == 3 && again.use.made == 3 && again.use.thrown_before == 3 && again.use.made_seconds >= 0);
    JAGE_CHECK(Session::made_text(again.use).starts_with("derived in this start: 3 entries in ") && Session::made_text(again.use).ends_with("3 of them thrown away before"));
}

// Another process: a game that ends, and one that is killed with its list half written behind it.
JAGE_TEST(cache_use_child, play) {
    std::string dir, how;
    JAGE_CHECK(p::get_env("JAGE_TEST_CACHE_DIR", dir) && p::get_env("JAGE_TEST_CACHE_TAG", how));
    JAGE_CHECK(a::DerivationCache(dir, std::string_view{}, 0u).write(key_of("unused"), blob()));  // before the session, and not by the editor's process
    a::DerivationCache cache(dir, std::string_view{}, 2000u);
    Session session(cache, "play");
    const std::vector<std::string> needs = named(how, 4);
    for (std::size_t n = 0; n < needs.size(); ++n) {
        if (n + 1 == needs.size() && how == "killed") p::sleep_ns(2'200'000'000);  // the list is written every two seconds
        JAGE_CHECK(cache.write(key_of(needs[n]), blob()));
    }
    if (how == "killed") std::_Exit(0);
    session.started();
    (void)session.finish();
    (void)cache.evict();
}

// Another process: an editor, whose session is a static made before anything else asked for the cache, so it ends after what was made later.
JAGE_TEST(cache_use_exit_child, leave) {
    struct Held {
        std::unique_ptr<a::DerivationCache> cache;
        std::unique_ptr<a::DerivationCache::PinScope> hold;
        std::unique_ptr<Session> session;
    };
    static Held held;
    std::string dir;
    JAGE_CHECK(p::get_env("JAGE_TEST_CACHE_DIR", dir));
    p::detail::set_free_disk_bytes(std::int64_t{1} << 30);
    held.cache = std::make_unique<a::DerivationCache>(dir, std::string_view{}, 5000u);
    held.hold = std::make_unique<a::DerivationCache::PinScope>(*held.cache, true, true);
    held.session = std::make_unique<Session>(*held.cache, "edit");
    for (const std::string& n : named("kept", 2)) JAGE_CHECK(held.cache->write(key_of(n), blob()));
}

// Bug: an editor that quit with a project open aborted, the table of sessions was gone before its session ended.
JAGE_TEST(cache_use, a_session_that_ends_with_its_process_writes_its_list) {
    if (!require_child_process()) return;
    const Project project("exit");
    JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_DIR", project.dir));
    p::ProcessResult result;
    const std::string_view args[] = {"cache_use_exit_child"};
    JAGE_CHECK(jage::test::run_process(p::executable_path(), args, result));
    (void)p::unset_env("JAGE_TEST_CACHE_DIR");
    const std::vector<std::string> lists = project.files(".run");
    std::string text;
    JAGE_CHECK(lists.size() == 1 && p::read_text(p::join(project.lists, lists[0]), text) && text.ends_with("= 2\n"));
    JAGE_CHECK(project.count(named("kept", 2)) == 2);
}

JAGE_TEST(cache_use, two_processes_on_one_cache_keep_each_others_set) {
    if (!require_child_process()) return;
    const Project project("processes");
    const std::vector<std::string> own = named("editor", 4);
    a::DerivationCache cache(project.dir, std::string_view{}, 2000u);
    Session editor(cache, "edit");
    for (const std::string& n : own) JAGE_CHECK(cache.write(key_of(n), blob()));
    editor.started();
    JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_DIR", project.dir));
    for (const char* how : {"player", "killed"}) {
        JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_TAG", how));
        p::ProcessResult result;
        const std::string_view args[] = {"cache_use_child"};
        JAGE_CHECK(jage::test::run_process(p::executable_path(), args, result));
        JAGE_CHECK(project.count(own) == 4 && project.count(named(how, 4)) == 4);
        // this process goes on, over the bound: the other's set stays though the other is gone
        JAGE_CHECK(cache.write(key_of(std::string("later of ") + how), blob()));
        (void)cache.evict();
        std::printf("    after the process \"%s\": %zu of 4 of the editor's, %zu of 4 of its own, the unused one %s\n", how, project.count(own), project.count(named(how, 4)), project.has("unused") ? "stays" : "went");
        JAGE_CHECK(project.count(own) == 4);
        JAGE_CHECK(project.count(named(how, 4)) == 4);
        JAGE_CHECK(!project.has("unused"));
    }
    (void)p::unset_env("JAGE_TEST_CACHE_DIR");
    (void)p::unset_env("JAGE_TEST_CACHE_TAG");
}

// Bug: what an editor had found since it last wrote its list went when a player ended, and the editor derived it again.
JAGE_TEST(cache_use, what_an_editor_has_just_found_stays_when_a_player_ends) {
    if (!require_child_process()) return;
    const Project project("found");
    const Said quiet;
    a::DerivationCache cache(project.dir, std::string_view{}, 2000u);
    Session editor(cache, "edit");
    // entries of an hour ago that no list names, laid down past the editor's caches
    const auto old_entry = [&](const std::string& name) {
        const std::string path = cache.path_of(key_of(name));
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(path))) && p::write_text(path, std::string(kSize, 'x')) && p::set_modified_time(path, p::wall_ns() - 3600ll * 1'000'000'000));
    };
    JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_DIR", project.dir));
    for (const std::string when : {"before its first list", "between two writes", "under a hold"}) {
        old_entry("found " + when);
        old_entry("other " + when);
        const jage::core::Sha256 found = key_of("found " + when);
        std::vector<std::uint8_t> got;
        if (when == "before its first list") {
            JAGE_CHECK(cache.has(found));
        } else if (when == "between two writes") {
            editor.started();
            JAGE_CHECK(cache.read(found, got) && got.size() == kSize);
        } else {
            const a::DerivationCache::PinScope play(cache, true, true);
            JAGE_CHECK(cache.has(found));
        }
        JAGE_CHECK(p::set_env("JAGE_TEST_CACHE_TAG", "played " + when));
        p::ProcessResult result;
        const std::string_view args[] = {"cache_use_child"};
        JAGE_CHECK(jage::test::run_process(p::executable_path(), args, result));
        std::printf("    found %s: %s, the other one %s\n", when.c_str(), project.has("found " + when) ? "stays" : "went", project.has("other " + when) ? "stays" : "went");
        JAGE_CHECK(project.has("found " + when) && !project.has("other " + when));
    }
    (void)p::unset_env("JAGE_TEST_CACHE_DIR");
    (void)p::unset_env("JAGE_TEST_CACHE_TAG");
}

#if !defined(_WIN32)
JAGE_TEST(cache_use, a_damaged_list_spares_what_it_names_and_never_widens_an_eviction) {
    const std::vector<std::string> needs = named("asset", 8);
    const auto damage = [](std::string text, int how) {
        if (how == 0) return std::string();
        if (how == 1) return text.substr(0, text.size() / 2);
        if (how == 2) return text.substr(0, text.size() - 3);
        if (how == 3) return text.replace(text.size() / 2, 40, 40, '\0');
        if (how == 4) return text.erase(text.find('\n') + 1, 70);  // a line is missing
        return text.erase(0, 5);                                    // not a list by its first line
    };
    for (int how = 0; how <= 5; ++how) {
        const Project project("damaged");
        const Said quiet;
        write_unused(project, "old");
        JAGE_CHECK(make_older(a::DerivationCache(project.dir, std::string_view{}, 0u).path_of(key_of("old")), 3 * 24 * 3600));
        JAGE_CHECK(start(project, 0, needs).derived == 8);  // without a bound, so that the old entry stands when the list is damaged
        const std::vector<std::string> lists = project.files(".done");
        JAGE_CHECK(lists.size() == 1);
        if (lists.size() != 1) return;
        const std::string file = p::join(project.lists, lists[0]);
        std::string text;
        JAGE_CHECK(p::read_text(file, text) && p::write_text(file, damage(text, how)));
        (void)a::DerivationCache(project.dir, std::string_view{}, 5000u).evict();
        JAGE_CHECK(project.count(needs) == 8 && !project.has("old"));
        // it is none of the last three: a whole one behind it counts until three others came
        JAGE_CHECK(start(project, 5000, needs).derived == 0 && project.files(".done").size() == 2);
    }
    // a folder of lists that breaks off while it is read, as on a network volume, says nothing about what is used
    const Project project("unread");
    JAGE_CHECK(start(project, 0, needs).derived == 8);
    p::detail::set_listing_fault([](std::string_view folder) { return folder.ends_with(".used"); });
    const std::uint64_t dropped = a::DerivationCache(project.dir, std::string_view{}, 5000u).evict();
    p::detail::set_listing_fault(nullptr);
    JAGE_CHECK(dropped == 0 && project.count(needs) == 8);
}
#endif

JAGE_TEST(cache_use, a_list_goes_after_three_newer_ones_of_its_kind_or_thirty_days) {
    const Project project("prune");
    const std::vector<std::string> needs = named("asset", 2);
    for (int n = 0; n < 5; ++n) JAGE_CHECK(start(project, 100'000, needs, n == 0 ? "play another world" : "play").derived == (n == 0 ? 2 : 0));
    std::vector<std::string> lists = project.files(".done");
    JAGE_CHECK(lists.size() == 4);
    // the other world was last played 31 days before
    const std::string other = [&] {
        for (const std::string& l : lists) if (std::ranges::count_if(lists, [&](const std::string& o) { return o.substr(0, 16) == l.substr(0, 16); }) == 1) return l;
        return std::string();
    }();
    JAGE_CHECK(!other.empty());
    if (other.empty()) return;
    char stamp[17];
    std::snprintf(stamp, sizeof stamp, "%016llx", static_cast<unsigned long long>(p::wall_ns() - 31ll * 24 * 3600 * 1'000'000'000));
    std::string old = other;
    old.replace(17, 16, stamp);
    JAGE_CHECK(p::rename(p::join(project.lists, other), p::join(project.lists, old)));
    JAGE_CHECK(start(project, 100'000, needs).derived == 0);
    lists = project.files(".done");
    JAGE_CHECK(lists.size() == 3 && std::ranges::find(lists, old) == lists.end());
    // commands that end before a start is through leave three lists at most as well
    for (int n = 0; n < 6; ++n) {
        a::DerivationCache cache(project.dir, std::string_view{}, 100'000u);
        Session command(cache, "command");
        JAGE_CHECK(cache.touch(key_of(needs[0])));
    }
    JAGE_CHECK(project.files(".run").size() == 3 && project.files(".done").size() == 3);
}

JAGE_TEST(cache_use, a_clearing_takes_the_lists_and_a_session_that_goes_on_writes_its_own_anew) {
    const Project project("clear");
    const Said quiet;
    const std::vector<std::string> before = named("before", 8), after = named("after", 3);
    a::DerivationCache cache(project.dir, std::string_view{}, 2000u);
    Session session(cache, "edit");
    for (const std::string& n : before) JAGE_CHECK(cache.write(key_of(n), blob()));
    session.started();
    JAGE_CHECK(project.files(".done").size() == 1 && project.count(before) == 8);
    const a::DerivationCache::Cleared cleared = cache.clear();
    JAGE_CHECK(cleared.entries == 8 && project.files(".done").empty());
    for (const std::string& n : after) JAGE_CHECK(cache.write(key_of(n), blob()));
    const Use use = session.finish();
    JAGE_CHECK(project.count(after) == 3 && use.entries == 3 && use.kept_bytes == 3000);
    (void)a::DerivationCache(project.dir, std::string_view{}, 1000u).evict();
    JAGE_CHECK(project.count(after) == 3 && project.files(".done").size() == 1);
}

JAGE_TEST(cache_use, a_disk_under_the_floor_takes_nothing_past_the_bound_and_no_more_than_goes) {
    const Project project("disk");
    const FreeDisk low(std::int64_t{1} << 30);
    const Said said;
    const std::vector<std::string> needs = named("asset", 4);
    write_unused(project, "unused");
    a::DerivationCache cache(project.dir, std::string_view{}, 4500u);
    Session session(cache, "play", false);
    // under the bound entries come in, and what nobody uses goes for them
    for (const std::string& n : needs) JAGE_CHECK(cache.write(key_of(n), blob()));
    JAGE_CHECK(project.count(needs) == 4 && !project.has("unused") && project.bytes() == 4000 && said.lines.empty());
    // past it the disk keeps its room: the entry is for this run alone, and one line says why
    const std::uint64_t lost = a::DerivationCache::lost_entries(project.dir);
    JAGE_CHECK(!cache.write(key_of("more"), blob()) && !cache.write(key_of("still more"), blob()));
    JAGE_CHECK(project.count(needs) == 4 && project.bytes() == 4000 && a::DerivationCache::lost_entries(project.dir) == lost + 2);
    for (const std::string& l : said.lines) std::printf("    %s\n", l.c_str());
    JAGE_CHECK(said.lines.size() == 1 && said.lines[0].find("1024 MiB free") != std::string::npos && said.lines[0].find("2048 MiB") != std::string::npos);
    p::detail::set_free_disk_bytes(std::int64_t{1} << 40);
    JAGE_CHECK(cache.write(key_of("more"), blob()) && project.has("more") && project.count(needs) == 4);
}

// Bug: each cache on a folder counted its own entries alone, so on a disk without room two of them went past the bound together.
JAGE_TEST(cache_use, the_caches_of_one_folder_share_the_room_of_a_low_disk) {
    const FreeDisk low(std::int64_t{1} << 30);
    const Said quiet;
    {
        const Project project("shared");
        a::DerivationCache first(project.dir, std::string_view{}, 4500u), second(project.dir, std::string_view{}, 4500u);
        JAGE_CHECK(first.bytes() == 0 && second.bytes() == 0);
        const Session session(first, "play", false);
        for (const std::string& n : named("first", 3)) JAGE_CHECK(first.write(key_of(n), blob()));
        JAGE_CHECK(second.write(key_of("second"), blob()) && !second.write(key_of("past the bound"), blob()) && !first.write(key_of("past it too"), blob()));
        std::printf("    two caches one after the other: %llu bytes of 4500\n", static_cast<unsigned long long>(project.bytes()));
        JAGE_CHECK(project.bytes() == 4000);
    }
    const Project project("at-once");
    a::DerivationCache first(project.dir, std::string_view{}, 4500u), second(project.dir, std::string_view{}, 4500u);
    JAGE_CHECK(first.bytes() == 0 && second.bytes() == 0);
    const Session session(first, "play", false);
    std::atomic<std::uint64_t> stored{0};
    std::vector<std::thread> threads;
    for (int n = 0; n < 8; ++n)
        threads.emplace_back([&, n] {
            if ((n % 2 == 0 ? first : second).write(key_of("at once " + std::to_string(n)), blob())) stored += kSize;
        });
    for (std::thread& t : threads) t.join();
    std::printf("    eight threads at once on two caches: %llu bytes of 4500\n", static_cast<unsigned long long>(project.bytes()));
    JAGE_CHECK(project.bytes() == stored && stored <= 4500);
}

#if !defined(_WIN32)
// Bug: a cache opened with the folder alone, as a sound's load opens it, kept 4 GiB and threw a larger project's entries away whatever project.json said.
JAGE_TEST(cache_use, a_cache_opened_by_its_folder_alone_keeps_what_the_project_says) {
    const Project project("folder");
    const FreeDisk room(std::int64_t{1} << 40);
    JAGE_CHECK(p::write_text(p::join(project.root, "project.json"), R"({"format":"jage-project","version":1,"name":"Folder","documents":[],"settings":{"cache":{"derivation_max_bytes":"8G"}},"profiles":[]})"));
    const std::vector<std::string> large = named("large", 5);
    for (const std::string& n : large) {
        write_unused(project, n);
        JAGE_CHECK(::truncate(a::DerivationCache(project.dir, std::string_view{}, 0u).path_of(key_of(n)).c_str(), off_t{1} << 30) == 0);  // 1 GiB without a block
    }
    a::DerivationCache cache(project.dir);
    JAGE_CHECK(cache.write(key_of("sound"), blob()));
    std::printf("    %zu of 5 entries of 1 GiB are left after a write through a cache opened by its folder\n", project.count(large));
    JAGE_CHECK(project.count(large) == 5 && cache.max_bytes() == std::uint64_t{8} << 30);
    JAGE_CHECK(a::DerivationCache(p::join(project.root, "elsewhere")).max_bytes() == std::uint64_t{4} << 30);
    JAGE_CHECK(p::remove_file(p::join(project.root, "project.json")) && a::DerivationCache(project.dir).max_bytes() == a::kDefaultDerivationCacheMaxBytes);
}
#endif

JAGE_TEST(cache_use, lists_of_fifty_thousand_entries_are_read_beside_the_frames) {
    const Project project("many");
    const Said quiet;
    JAGE_CHECK(start(project, 100'000, named("asset", 2)).derived == 2);
    const std::vector<std::string> lists = project.files(".done");
    JAGE_CHECK(lists.size() == 1);
    if (lists.size() != 1) return;
    std::string text;
    JAGE_CHECK(p::read_text(p::join(project.lists, lists[0]), text));
    text.resize(text.find('\n') + 1);
    constexpr int kEntries = 50'000;
    for (int n = 0; n < kEntries; ++n) text += key_of("many" + std::to_string(n)).hex() + " 330000\n";
    text += "= " + std::to_string(kEntries) + "\n";
    // three sessions of another kind, of processes long gone
    for (int n = 0; n < 3; ++n) JAGE_CHECK(p::write_text(p::join(project.lists, "00000000000000aa" + lists[0].substr(16, 18) + "2147483646-" + std::to_string(n) + ".done"), text));
    write_unused(project, "unused");
    a::DerivationCache cache(project.dir, std::string_view{}, 1000u);
    const std::int64_t began = p::monotonic_ns();
    JAGE_CHECK(cache.evict() == 1);
    const std::int64_t took = p::monotonic_ns() - began;
    std::printf("    an eviction that reads three lists of %d entries: %.1f ms\n", kEntries, static_cast<double>(took) / 1e6);
    JAGE_CHECK(!project.has("unused") && project.count(named("asset", 2)) == 2);
    // with the pool at work the game's thread only hands its start to a job
    const jage::jobs::ScopedStart pool(2);
    a::DerivationCache game(project.dir, std::string_view{}, 1000u);
    Session session(game, "play");
    JAGE_CHECK(game.touch(key_of("asset0")));
    const std::int64_t asked = p::monotonic_ns();
    session.started();
    session.tick();
    const std::int64_t frame = p::monotonic_ns() - asked;
    const Use use = session.finish();
    std::printf("    the start's end took the game's thread %.3f ms\n", static_cast<double>(frame) / 1e6);
    JAGE_CHECK(use.entries == 1 && use.kept_entries == 2);  // an entry that is named and not there takes no room
}

JAGE_TEST(cache_use, the_doctor_names_a_set_over_the_bound) {
    const Project project("doctor");
    const Said quiet;
    const auto write = [&](const char* bound) {
        return p::write_text(p::join(project.root, "project.json"), std::string(R"({"format":"jage-project","version":1,"name":"Doctor","documents":[],"settings":{"cache":{"derivation_max_bytes":)") + bound + R"(}},"profiles":[]})");
    };
    JAGE_CHECK(write("5000") && start(project, 5000, named("asset", 8)).derived == 8);
    write_unused(project, "unused");
    const jage::core::DoctorCheck* check = jage::core::find_doctor_check("cache");
    JAGE_CHECK(check != nullptr);
    if (check == nullptr) return;
    jage::core::DoctorScope scope;
    std::vector<jage::core::Finding> none, over, fits;
    check->check(scope, none);
    scope.project = project.root;
    check->check(scope, over);
    JAGE_CHECK(none.empty() && over.size() >= 1 && over[0].id == "cache.derived" && over[0].severity == jage::core::Finding::Severity::Warning);
    if (!over.empty()) {
        std::printf("    %s; %s\n", over[0].summary.c_str(), over[0].fix.c_str());
        JAGE_CHECK(over[0].summary.find("9000 bytes") != std::string::npos && over[0].summary.find("8000 bytes") != std::string::npos && over[0].fix.find("\"derivation_max_bytes\": \"10K\"") != std::string::npos);
    }
    JAGE_CHECK(write("\"10K\""));
    check->check(scope, fits);
    JAGE_CHECK(!fits.empty() && fits[0].severity == jage::core::Finding::Severity::Ok && project.has("unused"));
}
