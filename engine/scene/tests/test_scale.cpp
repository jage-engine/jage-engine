#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace {
// The checked folder of a project document, empty when the name leaves the project.
[[maybe_unused]] std::string scene_dir(const jage::scene::Project& p, std::string_view name) { std::string full, error; return p.scene_path(name, "", full, error) ? full : std::string(); }
}  // namespace

namespace sc = jage::scene;
namespace ecs = jage::ecs;
namespace jobs = jage::jobs;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
double seconds(std::int64_t ns) { return static_cast<double>(ns) / 1e9; }
double zone_seconds(std::string_view name) {
    std::int64_t total = 0;
    for (const auto profile_snapshot = jage::core::capture(); const jage::core::Zone& z : profile_snapshot.zones) if (z.name == name) total += z.end - z.start;
    return seconds(total);
}
}  // namespace

// Large scene: 225 790 objects in 1 024 chunk-like scene directories; a sanitizer build runs 1/64 of it, JAGE_SCALE_DIVISOR sets another divisor.
JAGE_TEST(scale, synthetic_project_loads_saves_diffs_and_instantiates) {
    std::string env;
    std::uint32_t divisor = jage::test::sanitized() ? 64 : 1;
    if (p::get_env("JAGE_SCALE_DIVISOR", env) && std::atoi(env.c_str()) >= 1) divisor = static_cast<std::uint32_t>(std::atoi(env.c_str()));
    sc::SyntheticSpec spec;
    spec.objects /= divisor;
    spec.scenes /= divisor;
    const jage::test::TempDir root_tmp_1("scale", false);
    const std::string& root = root_tmp_1.path();
    std::string error;
    std::int64_t t = p::monotonic_ns();
    JAGE_CHECK(sc::generate_synthetic_project(root, spec, error));
    const double generate_s = seconds(p::monotonic_ns() - t);
    sc::Project project;
    JAGE_CHECK(project.open(root, error));

    // sequential document work per scene: load, save unchanged, edit a copy, diff, save the edit
    std::int64_t load_ns = 0, save_same_ns = 0, diff_ns = 0, save_edit_ns = 0;
    std::size_t entities = 0, root_files = 0, changes = 0;
    std::vector<sc::Issue> issues;
    j::Array moved;
    moved.emplace_back(-1.0);
    moved.emplace_back(0.0);
    moved.emplace_back(0.0);
    for (std::uint32_t i = 0; i < spec.scenes; ++i) {
        const std::string dir = scene_dir(project, sc::synthetic_scene_name(i));
        sc::Document a, b;
        t = p::monotonic_ns();
        const bool loaded = a.load(dir, issues);
        load_ns += p::monotonic_ns() - t;
        JAGE_CHECK(loaded && issues.empty());
        entities += a.entity_count();
        root_files += a.roots().size();
        t = p::monotonic_ns();
        const bool same = a.save(dir, issues);
        save_same_ns += p::monotonic_ns() - t;
        JAGE_CHECK(same && issues.empty());
        JAGE_CHECK(b.load(dir, issues) && sc::apply(b, sc::cmd_rename(b.roots().front(), "renamed")).ok && sc::apply(b, sc::cmd_set_property(b.roots().front(), "Transform", "position", j::Value(moved))).ok);
        t = p::monotonic_ns();
        const std::vector<sc::Change> diff = sc::diff(a, b);
        diff_ns += p::monotonic_ns() - t;
        changes += diff.size();
        t = p::monotonic_ns();
        const bool edited = b.save(dir, issues);
        save_edit_ns += p::monotonic_ns() - t;
        JAGE_CHECK(edited && issues.empty());
        if (i == 0) {
            sc::Document again;
            JAGE_CHECK(again.load(dir, issues) && again.content_hash() == b.content_hash() && again.content_hash() != a.content_hash());
        }
    }
    JAGE_CHECK(entities == spec.objects && changes == 2 * static_cast<std::size_t>(spec.scenes));

    // the whole project in one world: parse and expand on the workers, instantiate on the main thread; then one thread alone
    const bool own_pool = !jobs::started();
    if (own_pool) jobs::start();
    std::int64_t open_ns = 0, open_one_ns = 0, unload_ns = 0;
    double prepare_s = 0, instantiate_s = 0;
    const unsigned workers = jobs::worker_count();
    {
        ecs::World world;
        sc::SceneManager flow(world, project);
        jage::core::reset();
        t = p::monotonic_ns();
        for (std::uint32_t i = 0; i < spec.scenes; ++i) JAGE_CHECK(flow.load_async(sc::synthetic_scene_name(i)).valid());
        flow.wait_all();
        open_ns = p::monotonic_ns() - t;
        prepare_s = zone_seconds("scene.prepare");
        instantiate_s = zone_seconds("scene.instantiate");
        JAGE_CHECK(world.entity_count() == spec.objects);
        t = p::monotonic_ns();
        for (const sc::SceneHandle h : flow.scenes()) (void)flow.unload(h);
        unload_ns = p::monotonic_ns() - t;
        JAGE_CHECK(world.entity_count() == 0);
        t = p::monotonic_ns();
        for (std::uint32_t i = 0; i < spec.scenes; ++i) JAGE_CHECK(flow.load(sc::synthetic_scene_name(i), sc::LoadMode::Additive, issues).valid());
        open_one_ns = p::monotonic_ns() - t;
        JAGE_CHECK(world.entity_count() == spec.objects);
    }
    if (own_pool) jobs::stop();

    std::printf("scale: %u objects, %zu object files, %u scenes (generate %.1f s)\n", spec.objects, root_files, spec.scenes, generate_s);
    std::printf("scale: load %.2f s, save unchanged %.2f s, diff of %zu changes %.2f s, save of %u edited files %.2f s\n", seconds(load_ns), seconds(save_same_ns), changes, seconds(diff_ns), spec.scenes, seconds(save_edit_ns));
    std::printf("scale: open on %u workers %.2f s (parse and expand %.2f s of work, instantiate %.2f s), open on one thread %.2f s, unload %.2f s\n", workers, seconds(open_ns), prepare_s, instantiate_s, seconds(open_one_ns), seconds(unload_ns));
    // generous bounds at the full size: a regression of an order of magnitude, not a benchmark; the 64th of a sanitizer build trips them on a hang only
    jage::test::hang_guard("scene.scale load", seconds(load_ns), 600, "s");
    jage::test::hang_guard("scene.scale save unchanged", seconds(save_same_ns), 600, "s");
    jage::test::hang_guard("scene.scale diff", seconds(diff_ns), 600, "s");
    jage::test::hang_guard("scene.scale save of the edited files", seconds(save_edit_ns), 600, "s");
    jage::test::hang_guard("scene.scale open", seconds(open_ns), 600, "s");
    jage::test::hang_guard("scene.scale open on one thread", seconds(open_one_ns), 1200, "s");
    jage::test::hang_guard("scene.scale unload", seconds(unload_ns), 600, "s");
    (void)p::remove_directory(root);
}
