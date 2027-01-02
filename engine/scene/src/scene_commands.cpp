// CLI twin of the editor's scene operations plus the test-scene probe.
#include <algorithm>
#include <map>
#include <memory>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "jage/core/command.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/commands.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/diff.hpp"
#include "jage/scene/document.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/validation.hpp"
#include "jage/scene/runtime.hpp"
#include "jage/scene/synthetic.hpp"

namespace jage::scene {
namespace {

std::map<std::string, SceneSubcommand, std::less<>>& subcommands() {
    static auto* m = new std::map<std::string, SceneSubcommand, std::less<>>();
    return *m;
}

bool open_scene(const std::string& project_dir, std::string_view name, Project& project, Document& doc, std::vector<Issue>& issues) {
    std::string error;
    if (!project.open(project_dir, error)) { std::printf("%s\n", error.c_str()); return false; }
    if (!project.load_document(name, doc, issues, error)) { for (const Issue& i : issues) std::printf("  %s\n", i.text().c_str()); return false; }
    return true;
}

void print_tree(const Document& d, LocalId id, int depth) {
    const Entity* e = d.find(id);
    if (e == nullptr) return;
    std::printf("%*s%s [%s]", depth * 2, "", e->name.c_str(), e->id.str().c_str());
    if (e->prefab != nullptr) std::printf(" prefab %s (%zu overrides)", e->prefab->path.c_str(), e->prefab->overrides.size());
    for (const auto& [type, value] : e->components) std::printf(" %s", type.c_str());
    std::printf("\n");
    for (const LocalId c : e->children) print_tree(d, c, depth + 1);
}

struct FlowFlags {
    std::vector<std::string_view> positional, preload;
    std::string_view active;
    std::uint64_t objects = SyntheticSpec{}.objects, scenes = SyntheticSpec{}.scenes, seed = 1, budget = 0;
    bool all = false, single = false, async = false, hold = false, events = false, time = false, ok = true;
    bool world = false;
    WorldSpec world_spec;
};

bool parse_quantiles(std::string_view text, Distribution& d) {
    std::uint64_t v[4] = {};
    std::size_t at = 0;
    for (int i = 0; i < 4; ++i) {
        const std::size_t comma = text.find(',', at);
        const std::string part(text.substr(at, comma == std::string_view::npos ? std::string_view::npos : comma - at));
        char* end = nullptr;
        v[i] = std::strtoull(part.c_str(), &end, 10);
        if (part.empty() || end == nullptr || *end != 0 || v[i] > 0xFFFFFFFFull || (i < 3) == (comma == std::string_view::npos)) return false;
        at = comma + 1;
    }
    d.p50 = static_cast<std::uint32_t>(v[0]); d.p90 = static_cast<std::uint32_t>(v[1]); d.p99 = static_cast<std::uint32_t>(v[2]); d.max = static_cast<std::uint32_t>(v[3]);
    return true;
}

FlowFlags parse_flow_flags(std::span<const std::string_view> args, std::size_t first) {
    FlowFlags f;
    const auto value = [&](std::size_t& i) { if (i + 1 >= args.size()) { f.ok = false; return std::string_view{}; } return args[++i]; };
    for (std::size_t i = first; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--all") f.all = true;
        else if (a == "--single") f.single = true;
        else if (a == "--async") f.async = true;
        else if (a == "--hold") f.hold = f.async = true;
        else if (a == "--events") f.events = true;
        else if (a == "--budget") { f.budget = std::strtoull(std::string(value(i)).c_str(), nullptr, 10); f.async = true; }
        else if (a == "--time") f.time = true;
        else if (a == "--active") f.active = value(i);
        else if (a == "--load") f.preload.push_back(value(i));
        else if (a == "--objects") f.objects = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--scenes") f.scenes = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--seed") { f.seed = std::strtoull(std::string(value(i)).c_str(), nullptr, 10); f.world_spec.seed = f.seed; }
        else if (a == "--world") {
            const std::string v(value(i));
            unsigned x = 0, z = 0;
            char tail = 0;
            if (std::sscanf(v.c_str(), "%ux%u%c", &x, &z, &tail) != 2) f.ok = false;
            f.world = true;
            f.world_spec.count_x = x;
            f.world_spec.count_z = z;
        }
        else if (a == "--cell") f.world_spec.cell = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--name") f.world_spec.name = std::string(value(i));
        else if (a == "--distribution") { if (!parse_quantiles(value(i), f.world_spec.entities)) f.ok = false; }
        else if (a == "--colliders") { if (!parse_quantiles(value(i), f.world_spec.colliders)) f.ok = false; }
        else if (a == "--entities") f.world_spec.entities.total = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--collider-total") f.world_spec.colliders.total = std::strtoull(std::string(value(i)).c_str(), nullptr, 10);
        else if (a == "--far-reaching") f.world_spec.far_reaching = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--outliers") f.world_spec.outliers = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--terrain") f.world_spec.terrain = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--paint") f.world_spec.paint = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--holes") f.world_spec.holes = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--interiors") f.world_spec.interiors = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--interior-entities") f.world_spec.interior_entities = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--start-region") f.world_spec.start_region = std::string(value(i));
        else if (a == "--teleporters") f.world_spec.teleporters = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--vegetation") f.world_spec.vegetation = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a == "--as") {
            const std::string_view v = value(i);
            if (v == "world") f.world_spec.layout = WorldLayout::World;
            else if (v == "scene") f.world_spec.layout = WorldLayout::Scene;
            else if (v == "cells") f.world_spec.layout = WorldLayout::Cells;
            else f.ok = false;
        }
        else if (a == "--origin") {
            char tail = 0;
            if (std::sscanf(std::string(value(i)).c_str(), "%lf,%lf%c", &f.world_spec.origin_x, &f.world_spec.origin_z, &tail) != 2 || !std::isfinite(f.world_spec.origin_x) || !std::isfinite(f.world_spec.origin_z)) f.ok = false;
        }
        else if (a == "--render") f.world_spec.render.emplace_back(value(i));
        else if (a == "--render-copies") f.world_spec.render_copies = static_cast<std::uint32_t>(std::strtoul(std::string(value(i)).c_str(), nullptr, 10));
        else if (a.starts_with("--")) f.ok = false;
        else f.positional.push_back(a);
    }
    return f;
}

void print_issues(const std::vector<Issue>& issues) { for (const Issue& i : issues) std::printf("  issue %s\n", i.text().c_str()); }

void print_world(SceneManager& flow) {
    ecs::World& world = flow.world();
    std::printf("world: %zu entities, hash %016llx\n", world.entity_count(), static_cast<unsigned long long>(ecs::world_hash(world)));
    for (const SceneHandle h : flow.scenes()) {
        const LoadedScene* s = flow.scene(h);
        std::printf("  %s: %zu entities%s%s\n", s->name.c_str(), s->entities.size(), h == flow.active() ? ", active" : "", s->persistent ? ", persistent" : "");
    }
}

// Boots a headless play world of the project, loads the requested scenes additively, then runs the subcommand's step.
int run_flow(std::string_view sub, const FlowFlags& f) {
    if (f.positional.empty()) { std::fputs(core::usage_text(*core::find_command("scene")).c_str(), stdout); return 2; }
    std::string error;
    Project project;
    if (!project.open(f.positional[0], error)) { std::printf("%s\n", error.c_str()); return 1; }
    const bool own_pool = f.async && !jobs::started();
    if (own_pool) jobs::start();
    int exit_code = 0;
    {
        ecs::World world;
        SceneManager flow(world, project);
        std::vector<Issue> issues;
        const std::int64_t t0 = platform::monotonic_ns();
        if (!flow.boot(issues)) exit_code = 1;
        std::vector<std::string_view> names(f.preload.begin(), f.preload.end());
        if (sub == "load") {
            if (f.all) { for (const DocumentEntry& e : project.documents()) if (e.kind == "scene" && !e.boot && !e.persistent) names.push_back(e.name); }
            else names.insert(names.end(), f.positional.begin() + 1, f.positional.end());
        }
        std::vector<SceneHandle> requested;
        for (const std::string_view n : names) {
            const LoadMode mode = f.single ? LoadMode::Single : LoadMode::Additive;
            const SceneHandle h = f.async ? flow.load_async(n, mode, !f.hold) : flow.load(n, mode, issues);
            if (!h.valid()) exit_code = 1;
            if (f.async) requested.push_back(h);
        }
        flow.wait_all();
        if (f.hold) {
            // prepared and held, then all activated in one frame
            for (const SceneHandle h : requested) if (const LoadedScene* s = flow.scene(h); s != nullptr && s->state == SceneState::Ready) std::printf("held %s: ready, progress %.2f\n", s->name.c_str(), static_cast<double>(flow.progress(h)));
            const std::size_t before = world.entity_count();
            for (const SceneHandle h : requested) (void)flow.allow_activation(h);
            flow.frame();
            std::printf("activated %zu scenes in one frame: %zu entities made\n", requested.size(), world.entity_count() - before);
        }
        for (const SceneHandle h : requested) if (const LoadedScene* s = flow.scene(h)) {
            issues.insert(issues.end(), s->issues.begin(), s->issues.end());
            if (s->state == SceneState::Failed) exit_code = 1;
        }
        if (!f.active.empty() && !flow.set_active(flow.find(f.active))) { std::printf("cannot activate %s\n", std::string(f.active).c_str()); exit_code = 1; }
        const std::int64_t t1 = platform::monotonic_ns();
        if (sub == "unload") {
            if (f.positional.size() < 2) { std::printf("usage: jage scene unload <project> <scene> [--load <scene>]... [--async] [--budget N] [--events]\n"); exit_code = 2; }
            else {
                const std::string_view target = f.positional[1];
                SceneHandle h = flow.find(target);
                if (!h.valid()) h = flow.load(target, LoadMode::Additive, issues);
                const std::size_t removed = h.valid() ? flow.scene(h)->entities.size() : 0;
                const std::size_t with = world.entity_count();
                if (f.async && h.valid()) {
                    if (f.budget != 0) flow.set_unload_budget(static_cast<std::size_t>(std::min<std::uint64_t>(f.budget, SIZE_MAX)));
                    bool ok = flow.unload_async(h);
                    std::string steps;
                    std::size_t frames = 0;
                    for (; ok && flow.scene(h) != nullptr && frames < 1'000'000; ++frames) {
                        flow.frame();
                        char text[16];
                        std::snprintf(text, sizeof text, " %.2f", static_cast<double>(flow.progress(h)));
                        steps += text;
                    }
                    ok = ok && flow.scene(h) == nullptr;
                    if (!ok || world.entity_count() != with - removed) exit_code = 1;
                    std::printf("unloaded %s over %zu frames (progress%s), %zu prefab documents released\n", std::string(target).c_str(), frames, steps.c_str(), flow.released_documents());
                } else if (!h.valid() || !flow.unload(h) || world.entity_count() != with - removed) {
                    exit_code = 1;
                }
                std::printf("unloaded %s: %zu entities removed, world %zu -> %zu\n", std::string(target).c_str(), removed, with, world.entity_count());
            }
        }
        if (sub == "list") for (const DocumentEntry& e : project.documents()) std::printf("document %s: %s%s%s\n", e.name.c_str(), e.kind.c_str(), e.boot ? ", boot" : "", e.persistent ? ", persistent" : "");
        if (f.events) {
            for (const SceneEvent& e : flow.take_events()) {
                const std::string name(flow.scene_name(e.scene));
                if (e.kind == SceneEventKind::Loaded) std::printf("event loaded %s%s\n", name.c_str(), e.mode == LoadMode::Single ? " (single)" : "");
                else if (e.kind == SceneEventKind::Unloaded) std::printf("event unloaded %s\n", name.c_str());
                else std::printf("event active %s -> %s\n", e.previous.valid() ? std::string(flow.scene_name(e.previous)).c_str() : "none", e.scene.valid() ? name.c_str() : "none");
            }
        }
        print_issues(issues);
        if (f.time) {
            std::printf("time: %.1f ms for boot and %zu loads\n", static_cast<double>(t1 - t0) / 1e6, names.size());
            for (const SceneHandle h : flow.scenes()) if (const LoadedScene* s = flow.scene(h); s != nullptr && s->times.entities != 0) std::printf("  %s: %s\n", s->name.c_str(), load_times_text(s->times).c_str());
        }
        print_world(flow);
    }
    if (own_pool) jobs::stop();
    return exit_code;
}

int cmd_generate_world(const FlowFlags& f) {
    std::string error;
    WorldReport report;
    const std::int64_t t0 = platform::monotonic_ns();
    if (!generate_synthetic_world(f.positional[0], f.world_spec, report, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::uint64_t entities = 0, colliders = 0;
    for (const std::uint32_t c : report.entities) entities += c;
    for (const std::uint32_t c : report.colliders) colliders += c;
    std::vector<std::uint32_t> sorted = report.entities;
    std::sort(sorted.begin(), sorted.end());
    const auto q = [&](std::uint32_t p) { return sorted[nearest_rank(p, static_cast<std::uint32_t>(sorted.size()))]; };
    std::printf("generated world %s: %ux%u chunks of %u m, %llu entities (p50 %u, p90 %u, p99 %u, max %u), %llu colliders, %zu far-reaching, %zu outliers, terrain %u samples, render palette %zu meshes and %zu materials at %s in %.1f s\n",
                f.world_spec.name.c_str(), f.world_spec.count_x, f.world_spec.count_z, f.world_spec.cell, static_cast<unsigned long long>(entities), q(50), q(90), q(99), sorted.back(),
                static_cast<unsigned long long>(colliders), report.far_reaching.size(), report.outliers.size(), f.world_spec.terrain, report.meshes.size(), report.materials.size(), std::string(f.positional[0]).c_str(),
                static_cast<double>(platform::monotonic_ns() - t0) / 1e9);
    if (!report.interiors.empty() || !f.world_spec.start_region.empty())
        std::printf("graph chunks: %zu interiors of %u entities with a door each, start region %s with %zu teleporters in and one out\n", report.interiors.size(), f.world_spec.interior_entities,
                    f.world_spec.start_region.empty() ? "none" : f.world_spec.start_region.c_str(), report.teleporter_cells.size());
    if (f.world_spec.paint != 0 || !report.holes.empty()) std::printf("terrain: %u paint layers, %zu chunks with a hole of 24 quads\n", f.world_spec.paint, report.holes.size());
    if (report.vegetation != 0) std::printf("layer vegetation: %llu trees, %u in each cell's <key>@vegetation\n", static_cast<unsigned long long>(report.vegetation), f.world_spec.vegetation);
    return 0;
}

int cmd_generate(const FlowFlags& f) {
    if (f.positional.empty()) { std::printf("usage: jage scene generate <folder> [--objects N] [--scenes N] [--seed N] | generate <folder> --world <X>x<Z> --cell <m> --distribution <p50,p90,p99,max> --entities N --colliders <p50,p90,p99,max> --collider-total N [--far-reaching N] [--outliers N] [--terrain <samples> [--paint <layers>] [--holes <chunks>]] [--origin <x,z>] [--interiors N] [--interior-entities N] [--start-region <name>] [--teleporters N] [--vegetation N] [--as world|scene|cells] [--render <file.glb|file.png>]... [--render-copies N] [--name <world>] [--seed N]\n"); return 2; }
    if (f.world) return cmd_generate_world(f);
    std::string error;
    SyntheticSpec spec;
    spec.objects = static_cast<std::uint32_t>(f.objects);
    spec.scenes = static_cast<std::uint32_t>(f.scenes);
    spec.seed = f.seed;
    const std::int64_t t0 = platform::monotonic_ns();
    if (!generate_synthetic_project(f.positional[0], spec, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("generated %u objects in %u scenes at %s in %.1f s\n", spec.objects, spec.scenes, std::string(f.positional[0]).c_str(), static_cast<double>(platform::monotonic_ns() - t0) / 1e9);
    return 0;
}

// jage scene bench: the bounded load and save of a generated scene and path_inside seven parts deep (manual 11, "Paths of a project").
int cmd_bench(std::span<const std::string_view> args) {
    static const char* const kUsage = "usage: jage scene bench <folder> [--objects N] [--runs N]\n";
    if (args.size() < 2) { std::printf("%s", kUsage); return 2; }
    std::uint64_t objects = 10'000, runs = 10;
    bool objects_given = false;
    for (std::size_t i = 2; i < args.size(); i += 2) {
        std::uint64_t* target = args[i] == "--objects" ? &objects : args[i] == "--runs" ? &runs : nullptr;
        if (target == nullptr) { std::printf("unknown argument %s\n%s", std::string(args[i]).c_str(), kUsage); return 2; }
        if (i + 1 >= args.size()) { std::printf("%s takes a count\n%s", std::string(args[i]).c_str(), kUsage); return 2; }
        const std::string text(args[i + 1]);
        char* end = nullptr;
        const unsigned long long v = std::strtoull(text.c_str(), &end, 10);
        if (end == text.c_str() || *end != '\0' || v == 0 || v > 10'000'000) { std::printf("%s takes a count of 1 to 10000000, not %s\n", std::string(args[i]).c_str(), text.c_str()); return 2; }
        *target = v;
        objects_given = objects_given || target == &objects;
    }
    const std::string folder(args[1]);
    std::string error;
    if (!platform::exists(platform::join(folder, "project.json"))) {
        SyntheticSpec spec;
        spec.objects = static_cast<std::uint32_t>(objects);
        spec.scenes = 1;
        if (!generate_synthetic_project(folder, spec, error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("generated %llu objects in %s\n", static_cast<unsigned long long>(objects), folder.c_str());
    } else if (objects_given) {
        std::printf("%s holds a project already: --objects %llu is not used, its scene is timed as it is\n", folder.c_str(), static_cast<unsigned long long>(objects));
    }
    Project project;
    if (!project.open(folder, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const std::string name = synthetic_scene_name(0);
    const auto median = [](std::vector<double> v) { std::sort(v.begin(), v.end()); return v.empty() ? 0.0 : v[v.size() / 2]; };
    const auto range = [](const std::vector<double>& v) { return std::pair<double, double>{*std::min_element(v.begin(), v.end()), *std::max_element(v.begin(), v.end())}; };
    std::vector<double> load_ms, save_ms, check_us;
    std::size_t entities = 0;
    std::string first_name;  // the renamed root's name before the runs, written back after them
    bool renamed = false;
    const auto write_back = [&]() {
        if (!renamed) return true;
        Document doc;
        std::vector<Issue> issues;
        std::string why;
        const std::vector<LocalId> roots = project.load_document(name, doc, issues, why) ? doc.roots() : std::vector<LocalId>{};
        if (roots.empty()) { std::printf("the renamed root was not written back: %s\n", why.c_str()); return false; }
        doc.find(roots.front())->name = first_name;
        if (!project.save_document(name, doc, issues, why)) { std::printf("the renamed root was not written back: %s\n", why.c_str()); return false; }
        return true;
    };
    for (std::uint64_t r = 0; r < runs; ++r) {
        Document doc;
        std::vector<Issue> issues;
        const std::int64_t t0 = platform::monotonic_ns();
        if (!project.load_document(name, doc, issues, error)) { std::printf("%s\n", error.c_str()); (void)write_back(); return 1; }
        load_ms.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e6);
        entities = doc.entity_count();
        // one root renamed, so each save writes one object file and compares the rest
        if (const std::vector<LocalId> roots = doc.roots(); !roots.empty()) {
            if (!renamed) first_name = doc.find(roots.front())->name;
            renamed = true;
            doc.find(roots.front())->name = "bench-" + std::to_string(r);
        }
        const std::int64_t t1 = platform::monotonic_ns();
        if (!project.save_document(name, doc, issues, error)) { std::printf("%s\n", error.c_str()); (void)write_back(); return 1; }
        save_ms.push_back(static_cast<double>(platform::monotonic_ns() - t1) / 1e6);
    }
    if (!write_back()) return 1;
    // path_inside of cache/bench/b/c/d/e/f.txt below the project root: seven parts, every one there; only what the bench made is removed
    std::string chain, made;
    for (const char* part : {"bench", "bench/b", "bench/b/c", "bench/b/c/d", "bench/b/c/d/e", "bench/b/c/d/e/f.txt"}) {
        std::string at;
        if (!project.cache_file(part, at, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (made.empty() && !platform::exists(at)) made = at;
        if (std::string_view(part) == "bench/b/c/d/e") chain = at;
    }
    const auto remove_made = [&]() { return made.empty() || (platform::is_directory(made) ? platform::remove_directory(made) : platform::remove_file(made)); };
    if (!platform::create_directories(chain)) { std::printf("cannot create %s\n", chain.c_str()); (void)remove_made(); return 1; }
    if (!platform::exists(platform::join(chain, "f.txt")) && !platform::write_text(platform::join(chain, "f.txt"), "f")) { std::printf("cannot write %s\n", platform::join(chain, "f.txt").c_str()); (void)remove_made(); return 1; }
    const std::string root = project.resolved_root()->resolved();
    constexpr int kCalls = 20'000;
    bool checked = true;
    for (std::uint64_t r = 0; r < runs && checked; ++r) {
        std::string full;
        const std::int64_t t0 = platform::monotonic_ns();
        for (int c = 0; c < kCalls && checked; ++c) checked = platform::path_inside(root, "cache/bench/b/c/d/e/f.txt", full, error);
        check_us.push_back(static_cast<double>(platform::monotonic_ns() - t0) / 1e3 / kCalls);
    }
    if (!remove_made()) { std::printf("cannot remove %s\n", made.c_str()); return 1; }
    if (!checked) { std::printf("%s\n", error.c_str()); return 1; }
    const auto [load_lo, load_hi] = range(load_ms);
    const auto [save_lo, save_hi] = range(save_ms);
    const auto [check_lo, check_hi] = range(check_us);
    std::printf("scene %s: %zu entities\n", name.c_str(), entities);
    std::printf("bounded load: median %.1f ms (%.1f to %.1f) over %llu runs\n", median(load_ms), load_lo, load_hi, static_cast<unsigned long long>(runs));
    std::printf("bounded save (one object changed): median %.1f ms (%.1f to %.1f)\n", median(save_ms), save_lo, save_hi);
    std::printf("path_inside, seven parts, all there: median %.2f us per call (%.2f to %.2f), %d calls a run\n", median(check_us), check_lo, check_hi, kCalls);
    return 0;
}

// Saves and prints why not, or which files stayed.
bool save_scene(const Document& d) {
    std::vector<Issue> issues;
    if (!d.save(issues)) { std::printf("cannot save: %s\n", issues.empty() ? "no reason given" : issues.front().text().c_str()); return false; }
    if (const std::string kept = d.kept_text(); !kept.empty()) std::printf("%s\n", kept.c_str());
    return true;
}

int inspect_scene(std::string_view sub, std::string_view project_dir, std::string_view name) {
    std::vector<Issue> issues;
    Project project;
    Document d;
    if (!open_scene(std::string(project_dir), name, project, d, issues)) return 1;
    const std::vector<Issue> fields = take_unknown_fields(issues);  // the load names their files, the validation only the folder
    if (sub == "validate") {
        d.validate(issues);
        ProjectChecks(project).validate(d, issues);
        (void)take_unknown_fields(issues);
    }
    for (const Issue& i : issues) std::printf("  issue %s\n", i.text().c_str());
    for (const Issue& i : fields) std::printf("  warning %s\n", i.text().c_str());
    if (sub == "expand") {
        Document out;
        PrefabCache prefabs;
        (void)expand_prefabs(d, project_prefab_loader(project, prefabs), out, issues, prefabs);
        for (const LocalId r : out.roots()) print_tree(out, r, 0);
        return 0;
    }
    std::printf("%s: %zu entities, %zu singletons, hash %016llx\n", std::string(d.name()).c_str(), d.entity_count(), d.singletons().size(), static_cast<unsigned long long>(d.content_hash()));
    if (sub == "show") for (const LocalId r : d.roots()) print_tree(d, r, 0);
    return issues.empty() ? 0 : 1;
}

int cmd_validate(std::span<const std::string_view> args) {
    if (args.size() != 2) { std::puts("usage: jage validate <project> <scene>"); return 2; }
    return inspect_scene("validate", args[0], args[1]);
}

int cmd_scene(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("scene")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    std::string error;
    std::vector<Issue> issues;
    if (sub == "load" || sub == "unload" || sub == "list" || sub == "generate") {
        const FlowFlags flags = parse_flow_flags(args, 1);
        if (!flags.ok) { std::printf("bad arguments for scene %s\n", std::string(sub).c_str()); return 2; }
        return sub == "generate" ? cmd_generate(flags) : run_flow(sub, flags);
    }
    if (sub == "bench") return cmd_bench(args);
    if (sub == "project-create" && args.size() > 2) {
        if (!Project::create(args[1], args[2], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("created project %s at %s\n", std::string(args[2]).c_str(), std::string(args[1]).c_str());
        return 0;
    }
    if (sub == "create" && args.size() > 2) {
        Project project;
        if (!project.open(args[1], error)) { std::printf("%s\n", error.c_str()); return 1; }
        const bool prefab = args.size() > 3 && args[3] == "--prefab";
        if (project.document(args[2]) != nullptr) { std::printf("document exists\n"); return 1; }
        if (!project.add_document(args[2], prefab ? "prefab" : "scene", false, false, &error)) { std::printf("cannot create: %s\n", error.c_str()); return 1; }
        Document d;
        d.set_name(args[2]);
        d.set_prefab(prefab);
        if (!project.save_document(args[2], d, issues, error) || !project.save(error)) { (void)project.remove_document(args[2]); std::printf("cannot create: %s\n", error.c_str()); return 1; }
        std::printf("created %s %s\n", prefab ? "prefab" : "scene", std::string(args[2]).c_str());
        return 0;
    }
    if ((sub == "show" || sub == "validate" || sub == "expand") && args.size() > 2) return inspect_scene(sub, args[1], args[2]);
    if (sub == "apply" && args.size() > 3) {
        Project project;
        Document d;
        if (!open_scene(std::string(args[1]), args[2], project, d, issues)) return 1;
        std::string text;
        if (!platform::read_text(args[3], text)) { std::printf("cannot read %s\n", std::string(args[3]).c_str()); return 1; }
        core::json::Value v;
        core::json::ParseError perr;
        Command c;
        if (!core::json::parse(text, v, perr) || !Command::from_json(v, c, error)) { std::printf("bad command: %s %s\n", perr.message.c_str(), error.c_str()); return 1; }
        const Result r = apply(d, c);
        if (!r.ok) { std::printf("refused: %s\n", r.reason.c_str()); return 1; }
        if (!save_scene(d)) return 1;
        std::printf("applied %s; inverse: %s\n", std::string(command_name(c.type)).c_str(), core::json::write(r.inverse.to_json()).c_str());
        return 0;
    }
    if (sub == "replay" && args.size() > 3) {
        Project project;
        Document d;
        if (!open_scene(std::string(args[1]), args[2], project, d, issues)) return 1;
        std::size_t applied = 0;
        if (!replay_journal(d, args[3], applied, error)) { std::printf("%s (after %zu commands)\n", error.c_str(), applied); return 1; }
        if (!save_scene(d)) return 1;
        std::printf("replayed %zu commands; hash %016llx\n", applied, static_cast<unsigned long long>(d.content_hash()));
        return 0;
    }
    if (sub == "diff" && args.size() > 2) {
        Document a, b;
        if (args[1] == "--git") {
            if (args.size() < 6) { std::printf("diff --git <repo> <refA> <refB> <scene-path>\n"); return 2; }
            if (!load_from_git(args[2], args[3], args[5], a, error) || !load_from_git(args[2], args[4], args[5], b, error)) { std::printf("%s\n", error.c_str()); return 1; }
        } else {
            if (!a.load(args[1], issues) || !b.load(args[2], issues)) { std::printf("cannot load both scenes\n"); return 1; }
        }
        const std::vector<Change> changes = diff(a, b);
        std::printf("%s", format_diff(changes).c_str());
        return 0;
    }
    if (const auto it = subcommands().find(sub); it != subcommands().end()) return it->second(args.subspan(1));
    std::printf("unknown scene subcommand\n");
    return 2;
}

bool probe_scene_round_trip() {
    platform::ScopedTempDir root_temp("scene-probe");
    const std::string& root = root_temp.path();
    std::string error;
    if (!Project::create(root, "probe", error)) return false;
    Project project;
    if (!project.open(root, error)) return false;
    Document d;
    std::vector<Issue> issues;
    if (!project.load_document("main", d, issues, error) || !issues.empty()) return false;
    UndoStack undo(d);
    const Result r = undo.apply(cmd_create("Probe", {}));
    if (!r.ok || !undo.apply(cmd_set_component(r.created, "Parent", core::json::Value(core::json::Object{}))).ok) return false;
    if (!undo.undo().ok || !undo.redo().ok) return false;
    if (!d.save()) return false;
    Document back;
    const bool ok = project.load_document("main", back, issues, error) && back.content_hash() == d.content_hash() && back.entity_count() == 1;
    return ok;
}

bool probe_scene_flow() {
    platform::ScopedTempDir root_temp("scene-flow-probe");
    const std::string& root = root_temp.path();
    std::string error;
    if (!Project::create(root, "probe", error)) return false;
    Project project;
    if (!project.open(root, error)) return false;
    const schema::Type* transform = schema::find_type("Transform");
    if (transform == nullptr) return false;
    const Transform origin;
    std::vector<Issue> issues;
    const auto write = [&](const char* name, int roots, bool persistent) {
        if (!project.add_document(name, "scene", false, persistent)) return false;
        Document d;
        d.set_name(name);
        for (int i = 0; i < roots; ++i) {
            Entity& e = d.create("object-" + std::to_string(i), {});
            e.components["Transform"] = schema::to_json(*transform, &origin, scene_ref_codec());
            const LocalId id = e.id;
            d.create("part-" + std::to_string(i), id).components["Transform"] = schema::to_json(*transform, &origin, scene_ref_codec());
        }
        return project.save_document(name, d, issues, error);
    };
    if (!write("hud", 2, true) || !write("forest", 5, false) || !project.save(error)) return false;
    bool ok = true;
    {
        ecs::World world, sync_world;
        SceneManager flow(world, project), reference(sync_world, project);
        ok = flow.boot(issues) && reference.boot(issues);
        const std::size_t base = world.entity_count();
        const SceneHandle forest = flow.load_async("forest");
        flow.wait(forest);
        const SceneHandle same = reference.load("forest", LoadMode::Additive, issues);
        ok = ok && forest.valid() && same.valid() && flow.scene(forest)->entities.size() == 10 && world.entity_count() == base + 10;
        ok = ok && ecs::world_hash(world) == ecs::world_hash(sync_world) && flow.owner_of(flow.scene(forest)->entities.front()) == forest;
        ok = ok && flow.unload(forest) && world.entity_count() == base && flow.scene(flow.persistent())->entities.size() == 4;
        // held until its activation, then out again over a frame
        const SceneHandle held = flow.load_async("forest", LoadMode::Additive, false);
        flow.wait_all();
        ok = ok && flow.scene(held)->state == SceneState::Ready && world.entity_count() == base && flow.allow_activation(held);
        flow.frame();
        ok = ok && world.entity_count() == base + 10 && flow.unload_async(held);
        flow.frame();
        ok = ok && flow.scene(held) == nullptr && world.entity_count() == base;
    }
    return ok && issues.empty();
}

}  // namespace

bool add_scene_subcommand(std::string_view name, SceneSubcommand command) { return subcommands().emplace(std::string(name), command).second; }

}  // namespace jage::scene

JAGE_COMMAND("validate", "scene", "check a scene and its project references, as scene validate", "<project> <scene>", &jage::scene::cmd_validate, None);
JAGE_COMMAND("scene", "scene", "create, show, validate, apply commands to, replay, expand and diff scene documents, load and unload them in a headless play world, release the assets no loaded scene uses, generate a synthetic project or world, time the bounded load and save and the path check", "create <project> <name> [--prefab] | show <project> <scene> | validate <project> <scene> | apply <project> <scene> <command.json> | replay <project> "
             "<scene> <journal> | expand <project> <scene> | diff <dirA> <dirB> | diff --git <repo> <refA> <refB> <scene-path> | project-create <folder> <name> | "
             "load <project> (<scene>... | --all) [--active <scene>] [--single] [--async] [--hold] [--events] [--time] | unload <project> <scene> [--load <scene>]... [--async] [--budget N] [--events] | list <project> "
             "[--load <scene>]... | release-unused <project> [--load <scene>]... [--single <scene>] | generate <folder> [--objects N] [--scenes N] [--seed N] | bench <folder> [--objects N] [--runs N] | generate <folder> --world <X>x<Z> --cell <m> --distribution <p50,p90,p99,max> --entities N --colliders <p50,p90,p99,max> --collider-total N [--far-reaching N] [--outliers N] [--terrain <samples> [--paint <layers>] [--holes <chunks>]] [--origin <x,z>] [--interiors N] [--interior-entities N] [--start-region <name>] [--teleporters N] [--vegetation N] [--as world|scene|cells] [--render <file.glb|file.png>]... [--render-copies N] [--name <world>] [--seed N]", &jage::scene::cmd_scene, None,
             {.values = "active load budget objects scenes seed runs world cell distribution entities colliders collider-total far-reaching outliers terrain paint holes "
                          "origin interiors interior-entities start-region teleporters vegetation as render-copies name",
              .paths = "git render",
              .flags = "prefab all async hold events time single",
              .start = [](auto a) -> std::size_t { return a[0] == "apply" || a[0] == "replay" || a[0] == "diff" ? a.size() : 1; }});
JAGE_TEST_SCENE_PROBE("round-trip", "scene", &jage::scene::probe_scene_round_trip);
JAGE_TEST_SCENE_PROBE("flow", "scene", &jage::scene::probe_scene_flow);
