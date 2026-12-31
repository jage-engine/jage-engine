#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/jobs/load_room.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/test/test.hpp"

namespace sc = jage::scene;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
struct FreeMemory {
    explicit FreeMemory(std::uint64_t bytes) { jage::jobs::LoadRoom::set_free_for_test(bytes); }
    ~FreeMemory() { jage::jobs::LoadRoom::set_free_for_test({}); }
    FreeMemory(const FreeMemory&) = delete;
    FreeMemory& operator=(const FreeMemory&) = delete;
};

// A folder in memory whose object files count who reads them; the first reads wait for a second reader.
struct CountingTree final : p::MountedTree {
    std::map<std::string, std::string, std::less<>> files;
    bool meet = false;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    mutable std::size_t inside = 0, most = 0;
    mutable bool met = false, gave_up = false;
    mutable std::set<std::string> asked;

    bool read(std::string_view path, std::vector<std::uint8_t>& out) const override {
        const auto it = files.find(path);
        if (it == files.end()) return false;
        if (path.starts_with("objects/")) {
            std::unique_lock lock(mutex);
            most = std::max(most, ++inside);
            if (inside > 1) { met = true; changed.notify_all(); }
            if (meet && !met && !gave_up) gave_up = !changed.wait_for(lock, std::chrono::seconds(5), [this] { return met; });
            --inside;
        }
        out.assign(it->second.begin(), it->second.end());
        return true;
    }
    bool stat(std::string_view path, p::FileInfo& out) const override {
        out = {};
        if (path.empty() || path == "objects") { out.directory = true; return true; }
        const auto it = files.find(path);
        if (it == files.end()) return false;
        out.name = std::string(path.substr(path.rfind('/') + 1));
        out.size = it->second.size();
        return true;
    }
    bool list(std::string_view path, std::vector<p::FileInfo>& out) const override {
        if (path != "objects") return false;
        for (const auto& [name, text] : files) {
            p::FileInfo f;
            if (name.starts_with("objects/") && stat(name, f)) out.push_back(f);
        }
        return true;
    }
    std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t, std::span<std::uint64_t> bytes) const override {
        const std::lock_guard lock(mutex);
        asked.insert(paths.begin(), paths.end());
        std::ranges::fill(bytes, std::uint64_t{1});
        return paths.size();
    }
};

std::string object_text(std::uint32_t id) {
    std::string t = "{\"id\": \"" + sc::LocalId{id}.str() + "\", \"name\": \"Object " + std::to_string(id) + "\", \"components\": {\"Transform\": {\"position\": [" + std::to_string(id) + ".5, 0.0, 1.0]}}";
    if (id % 7 == 0) t += ", \"children\": [{\"id\": \"" + sc::LocalId{100'000 + id}.str() + "\", \"name\": \"Child\", \"components\": {}}]";
    return t + "}";
}

std::string file_of(std::uint32_t id) { return "objects/" + sc::LocalId{id}.str() + ".json"; }

struct Mount {
    std::string root;
    std::shared_ptr<CountingTree> tree = std::make_shared<CountingTree>();
    explicit Mount(std::string at) : root(std::move(at)) {}
    void up() { p::mount(root, tree); }
    ~Mount() { p::unmount(root); }
};

void fill(CountingTree& tree, std::uint32_t count) {
    std::string order;
    for (std::uint32_t i = 1; i <= count; ++i) {
        tree.files[file_of(i)] = object_text(i);
        if (i % 3 != 0) order = "\"" + sc::LocalId{i}.str() + "\"" + (order.empty() ? "" : ", ") + order;
    }
    tree.files["scene.json"] = "{\"format\": \"jage-scene\", \"version\": 1, \"name\": \"Many\", \"kind\": \"scene\", \"objects\": [" + order + ", \"" + sc::LocalId{90'000}.str() + "\"]}";
}

// All a load gives, as text: the order of the objects, their ids and values, the hashes of the files, what was left out and why.
std::string all_of(const std::string& folder, sc::FolderReadTimes& times) {
    sc::Document d;
    std::vector<sc::Issue> issues;
    std::string out = d.load(folder, issues) ? "loaded\n" : "refused\n";
    times = d.read_times();
    for (const sc::LocalId id : d.all()) {
        const sc::Entity& e = *d.find(id);
        out += id.str() + " " + e.parent.str() + " " + std::to_string(e.stable) + " " + e.name;
        for (const auto& [type, value] : e.components) out += " " + type + j::write_line(value);
        out += "\n";
    }
    for (const auto& [name, hash] : d.files()) out += name + " " + std::to_string(hash) + "\n";
    for (const sc::DocumentFile& f : d.files_read()) out += f.name + "\n";
    for (const std::string& u : d.unread()) out += "unread " + u + "\n";
    for (const sc::Issue& i : issues) out += i.text() + "\n";
    jage::ecs::World world;
    (void)sc::instantiate(d, world);
    return out + "next " + d.next_id().str() + " world " + std::to_string(jage::ecs::world_hash(world)) + " document " + std::to_string(d.content_hash()) + "\n";
}
}  // namespace

// Bug: a scene's many small files were read one after the other, 11.9 s of a load of 14.8 s with 121,429 of them.
JAGE_TEST(document, a_folders_object_files_are_read_side_by_side_within_the_free_memory) {
    const jage::test::TempDir dir("scene-side-by-side", false);
    const jage::jobs::ScopedStart pool(4);
    if (jage::jobs::worker_count() < 3) { std::printf("    a pool of %u: nobody reads beside the caller\n", jage::jobs::worker_count()); return; }
    constexpr std::uint32_t kObjects = 900;
    sc::FolderReadTimes times;
    std::string free, full;
    {
        Mount m(dir.child("free") + "/many");
        fill(*m.tree, kObjects);
        m.tree->meet = true;
        m.up();
        free = all_of(m.root, times);
        std::printf("    %zu readers at once, %u threads, %zu files asked for ahead\n", m.tree->most, times.threads, m.tree->asked.size());
        JAGE_CHECK(m.tree->met && m.tree->most >= 2 && times.threads >= 2 && times.files == kObjects + 1 && !m.tree->asked.empty());
    }
    {
        const FreeMemory none(0);
        Mount m(dir.child("full") + "/many");
        fill(*m.tree, kObjects);
        m.up();
        full = all_of(m.root, times);
        JAGE_CHECK(m.tree->most == 1 && times.threads == 1);
    }
    // only the paths in the messages differ: ids a file lacks come from the folder's own name
    for (std::size_t at = 0; (at = full.find("/full/", at)) != std::string::npos;) full.replace(at, 6, "/free/");
    JAGE_CHECK(free == full && free.starts_with("loaded"));
}

// Bug: a command line and an editor without a window run no pool, and there one thread read every file.
JAGE_TEST(document, a_folders_object_files_are_read_side_by_side_where_no_pool_runs) {
    const jage::test::TempDir dir("scene-no-pool", false);
    JAGE_CHECK(!jage::jobs::started());
    struct Asked {
        explicit Asked(unsigned n) { jage::jobs::request_workers(n); }
        ~Asked() { jage::jobs::request_workers(0); }
        Asked(const Asked&) = delete;
        Asked& operator=(const Asked&) = delete;
    };
    std::string first;
    for (const unsigned threads : {1u, 4u}) {
        const Asked option(threads);
        Mount m(dir.child("threads"));
        fill(*m.tree, 900);
        m.tree->meet = threads > 1;
        m.up();
        sc::FolderReadTimes times;
        const std::string now = all_of(m.root, times);
        std::printf("    asked for %u: %zu readers at once, %u threads\n", threads, m.tree->most, times.threads);
        if (threads == 1) { first = now; JAGE_CHECK(m.tree->most == 1 && times.threads == 1); }
        else JAGE_CHECK(m.tree->met && m.tree->most >= 2 && times.threads >= 2 && times.threads <= threads && now == first);
    }
    JAGE_CHECK(first.starts_with("loaded") && !jage::jobs::started());
}

JAGE_TEST(document, a_folder_loads_the_same_on_any_number_of_threads) {
    const jage::test::TempDir dir("scene-threads", false);
    Mount m(dir.child("many"));
    CountingTree& t = *m.tree;
    fill(t, 1'200);
    t.files[file_of(40)] = "{ \"id\": ";                                            // no JSON
    t.files[file_of(41)] = object_text(700);                                          // another file's id
    t.files[file_of(700)] = "[";                                                      // that file, unreadable
    t.files[file_of(42)] = object_text(710);
    t.files[file_of(43)] = object_text(5'000);                                        // an id no file is named after
    t.files[file_of(44)] = object_text(44) + std::string(300'000, ' ');               // a large file among small ones
    t.files[file_of(45)] = "{\"id\": \"" + sc::LocalId{45}.str() + "\", \"name\": \"Holder\", \"components\": {}, \"children\": [{\"name\": \"No id\", \"components\": {}}]}";
    m.up();
    std::string first;
    for (const unsigned threads : {1u, 2u, 3u, 8u}) {
        const jage::jobs::ScopedStart pool(threads);
        for (int round = 0; round < 3; ++round) {
            sc::FolderReadTimes times;
            const std::string now = all_of(m.root, times);
            if (first.empty()) first = now;
            JAGE_CHECK(now == first && times.threads >= 1 && times.threads <= jage::jobs::worker_count());
        }
    }
    JAGE_CHECK(first.starts_with("loaded") && first.find("malformed") != std::string::npos && first.find("listed in scene.json but missing") != std::string::npos);
}
