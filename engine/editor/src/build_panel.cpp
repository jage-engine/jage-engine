// The Build panel: the pack layout with each pack's delta against the last shipped build, the platforms with their package state, and its commands (manual 28).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "edit_step.hpp"
#include "device_ask.hpp"
#include "jage/build/build.hpp"
#include "jage/build/devices.hpp"
#include "jage/build/engine_parts.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/patch.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/core/doctor.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/ui/choices.hpp"

namespace jage::editor {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

std::string mib(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MiB", static_cast<double>(bytes) / static_cast<double>(build::kMiB));
    return buf;
}

std::string platform_of(const CommandArgs& a) { return a.str("platform", build::host_platform()); }
// a platform is a name, never a path: it names a folder below <project>/builds
bool platform_named(const CommandArgs& a, std::string& error) {
    const std::string store = a.str("storefront");
    if (!store.empty() && store != "steam" && store != "epic") { error = "storefront must be steam or epic"; return false; }
    const std::string pl = platform_of(a);
    const auto name = [](char c) { return c == '_' || c == '-' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    if (!pl.empty() && pl.size() <= 64 && std::all_of(pl.begin(), pl.end(), name)) return true;
    error = "platform: an exporter's name (letters, digits, - and _), not a path";
    return false;
}
std::string layout_path(Session& s, const CommandArgs& a) {
    const std::string root = platform::join(platform::join(s.project_folder(), "builds"), platform_of(a));
    const std::string store = a.str("storefront");
    return store.empty() ? root : platform::join(root, store);
}
bool build_dir(Session& s, const CommandArgs& a, Reach reach, std::string& dir, std::string& error) {
    if (const std::string given = a.str("out"); !given.empty()) return caller_path(s, "out", given, reach, dir, error);
    dir = layout_path(s, a);
    return reach != Reach::Write || platform::confinement_admits_write(dir, error);
}
bool shipped_index(Session& s, const CommandArgs& a, Reach reach, std::string& file, std::string& error) {
    if (const std::string given = a.str("shipped"); !given.empty()) return caller_path(s, "shipped", given, reach, file, error);
    file = layout_path(s, a) + ".shipped.json";
    return reach != Reach::Write || platform::confinement_admits_write(file, error);
}
// the paths build.estimate and build.layout measure: the build folder and the last shipped index, both read
bool estimate_paths(Session& s, const CommandArgs& a, std::string& dir, std::string& shipped, std::string& error) {
    return build_dir(s, a, Reach::Read, dir, error) && shipped_index(s, a, Reach::Read, shipped, error);
}

bool estimate(const std::string& dir, const std::string& shipped, build::PatchReport& report, std::string& error) {
    build::ChunkIndex next, base;
    if (!build::index_build(dir, 0, next, error)) return false;
    if (!build::index_build(shipped, next.chunk, base, error)) return false;
    return build::estimate_patch(base, next, dir, build::Store::steam(), report, error);
}

// the boot scene and the scenes a build ships, as project.json lists them
Value scenes_json(const scene::Project& p) {
    Array scenes;
    for (const scene::DocumentEntry& d : p.documents()) {
        if (d.kind != "scene") continue;
        const bool ships = d.ship || d.boot || d.persistent;
        scenes.emplace_back(Object{{"name", Value(d.name)}, {"boot", Value(d.boot)}, {"ship", Value(ships)}, {"development", Value(!ships && d.ship_development)}, {"persistent", Value(d.persistent)}});
    }
    return Value(std::move(scenes));
}
CommandResult measure_packs(const std::string& project, const std::string& pl, bool dev, const std::string& dir, const std::string& shipped) {
    std::vector<build::PackItem> items;
    build::DerivedSources derived;
    std::vector<std::string> warnings, issues;
    std::string error;
    if (!build::collect_items(project, items, warnings, error, nullptr, &derived, dev)) return CommandResult::fail(error);
    build::PacksDocument doc;
    if (!build::load_packs(project, items, doc, issues)) return CommandResult::fail("packs.json: " + issues.front());
    build::Assignment as = build::assign_packs(doc, items, pl, dev);
    build::check_derived_packs(doc, items, derived, pl, as, dev);
    build::PatchReport report;
    std::string estimate_error;
    const bool measured = estimate(dir, shipped, report, estimate_error);
    Array packs;
    for (std::size_t p = 0; p < doc.packs.size(); ++p) {
        std::uint64_t count = 0, bytes = 0, delta = 0, changed = 0;
        for (std::size_t i = 0; i < items.size(); ++i) if (as.pack_of[i] == static_cast<int>(p)) { ++count; bytes += items[i].bytes; }
        // a split pack has parts <name>-2, ...: their deltas add up
        for (const build::PackDelta& d : report.packs) {
            const std::string stem = d.file.substr(0, d.file.size() - std::string_view(".jagepack").size());
            if (stem == "packs/" + doc.packs[p].name || stem.starts_with("packs/" + doc.packs[p].name + "-")) { delta += d.download; changed += d.changed_packages; }
        }
        Object o;
        o.emplace_back("name", Value(doc.packs[p].name));
        o.emplace_back("items", Value(count));
        o.emplace_back("bytes", Value(bytes));
        o.emplace_back("ship", Value(doc.packs[p].ship));
        o.emplace_back("development", Value(doc.packs[p].development));
        o.emplace_back("encrypted", Value(doc.packs[p].encrypted));
        o.emplace_back("mod_visible", Value(doc.packs[p].mod_visible));
        o.emplace_back("delta", Value(delta));
        o.emplace_back("changed_packages", Value(changed));
        packs.emplace_back(std::move(o));
    }
    Array iss;
    for (const std::string& i : as.issues) iss.emplace_back(i);
    Object o;
    o.emplace_back("platform", Value(pl));
    o.emplace_back("from_file", Value(doc.from_file));
    o.emplace_back("layout", Value(as.layout_hash));
    o.emplace_back("packs", Value(std::move(packs)));
    o.emplace_back("issues", Value(std::move(iss)));
    o.emplace_back("measured", Value(measured));
    o.emplace_back("estimate", measured ? report.json() : Value(estimate_error));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult build_layout(Session& s, const CommandArgs& a) {
    if (std::string platform_error; !platform_named(a, platform_error)) return CommandResult::fail(platform_error);
    const std::string pl = platform_of(a);
    const bool dev = a.flag("development");
    std::string error, dir, shipped;
    if (!estimate_paths(s, a, dir, shipped, error)) return CommandResult::fail(error);
    // what the session listed reaches the file; the layout lists nothing itself
    return saved_first(s, "build.layout", a, {}, true, [a, project = s.project_folder(), pl, dev, dir, shipped](Session& to) {
        return answer_beside(to, a, "Measure the packs", [project, pl, dev, dir, shipped] { return measure_packs(project, pl, dev, dir, shipped); }, [](Session& in, CommandResult r) {
            if (r.ok) r.value.set("scenes", scenes_json(*in.project()));
            return r;
        });
    });
}

CommandResult build_run(Session& s, const CommandArgs& a) {
    if (s.clearing_cache()) return CommandResult::fail("the project cache is being cleared: build when it is done");
    if (std::string platform_error; !platform_named(a, platform_error)) return CommandResult::fail(platform_error);
    build::BuildOptions o;
    o.project = s.project_folder();
    o.platform = platform_of(a);
    o.profile = a.str("profile", "desktop");
    o.storefront = a.str("storefront");
    if (const std::string tbp = a.str("textures_by_path"); !tbp.empty()) o.textures_by_path = tbp;
    o.server = a.flag("server");
    o.trust_extensions = s.extensions_allowed();
    o.verify_bake = a.flag("verify_bake");
    o.release = a.flag("release");
    if (o.release && a.flag("test_build")) return CommandResult::fail("a release build is for players and a test build for a try: name one of release and test_build");
    TestBuild kind = test_build_of(s, a, o.platform);
    if (o.server || o.release) kind.said = false;
    {
        std::string error;
        if (!build_dir(s, a, Reach::Write, o.out, error)) return CommandResult::fail(error);
        const auto checked = [&](std::string_view key, Reach reach, std::string& into) {
            const std::string given = a.str(key);
            into = given;
            return given.empty() || caller_path(s, key, given, reach, into, error);
        };
        if (!checked("runtime", Reach::Read, o.runtime) || !checked("symbols", Reach::Write, o.symbols) || !checked("code_base", Reach::Read, o.code_base) || !checked("base", Reach::Read, o.base)) return CommandResult::fail(error);
    }
    o.reblock = a.flag("reblock");
    if (o.base.empty()) {
        const auto shipped = layout_path(s, a) + ".shipped.json";
        if (platform::exists(shipped)) o.base = shipped;
    }
    std::uint64_t lock_wait = 0;
    std::string wait_error;
    if (!a.whole("lock_wait", static_cast<std::uint64_t>(o.native_lock_wait_ms / 1000), 0, 86400, lock_wait, wait_error)) return CommandResult::fail(wait_error);
    o.native_lock_wait_ms = static_cast<std::int64_t>(lock_wait) * 1000;
    const std::pair<std::string_view, std::vector<std::string>*> lists[] = {{"assemblies", &o.assemblies}, {"libraries", &o.libraries}};
    for (const auto& [key, into] : lists) {
        const Value* list = a.get(key);
        if (list == nullptr || list->type() != core::json::Type::Array) continue;
        for (const Value& x : list->as_array()) {
            std::string path, error;
            if (!caller_path(s, std::string(key) + "[" + std::to_string(into->size()) + "]", x.as_string(), Reach::Read, path, error)) return CommandResult::fail(error);
            into->push_back(std::move(path));
        }
    }
    // the exporter's own options (an installed plug-in's included), as `jage build --<name> <value>` takes them
    if (const Value* options = a.get("options"); options != nullptr && options->type() == core::json::Type::Object && !options->as_object().empty()) {
        std::string why;
        const build::Exporter* e = build::exporter_for(o.platform, why);
        if (e == nullptr) return CommandResult::fail(why);
        for (const auto& [name, value] : options->as_object()) {
            const auto known = e->options();
            if (std::none_of(known.begin(), known.end(), [&](const build::ExporterOption& x) { return x.name == name; })) {
                const build::RefusedOptions refused = e->refused();
                if (std::find(refused.names.begin(), refused.names.end(), name) != refused.names.end()) return CommandResult::fail(name + ": " + std::string(refused.reason));
                return CommandResult::fail("the exporter of " + o.platform + " has no option " + name);
            }
            if (std::any_of(known.begin(), known.end(), [&](const build::ExporterOption& x) { return x.name == name && x.after_build; }))
                return CommandResult::fail("--" + name + " runs after a build of the command line (jage build ... --" + name + "), which build.run does not run");
            if (value.type() != core::json::Type::String) return CommandResult::fail("build.run options are text: " + name);
            if (std::string refusal; exporter_tool_folder(name) && !caller_program_allowed("build.run", "options." + name, value.as_string(), refusal))
                return CommandResult::fail(refusal);
            // a switch (an option without a value) is the text true or false
            if (std::any_of(known.begin(), known.end(), [&](const build::ExporterOption& x) { return x.name == name && x.value.empty(); })) {
                if (value.as_string() != "true" && value.as_string() != "false") return CommandResult::fail(name + " is a switch: true or false");
                if (value.as_string() == "true") o.exporter_options.emplace_back(name, "on");
                continue;
            }
            if (!value.as_string().empty()) o.exporter_options.emplace_back(name, value.as_string());
        }
    }
    if (s.frame_loop) {
        std::string why;
        const build::Exporter* e = build::exporter_for(o.platform, why);
        if (e == nullptr) return CommandResult::fail(why);
        const auto known = e->options();
        std::vector<std::string> args{"build", o.project, "--platform", o.platform, "--out", o.out, "--profile", o.profile, "--lock-wait", std::to_string(lock_wait)};
        if (!o.storefront.empty()) args.insert(args.end(), {"--storefront", o.storefront});
        if (o.textures_by_path.has_value() && !o.textures_by_path->empty()) args.insert(args.end(), {"--textures-by-path", *o.textures_by_path});
        if (!o.runtime.empty()) args.insert(args.end(), {"--runtime", o.runtime});
        if (!o.symbols.empty()) args.insert(args.end(), {"--symbols", o.symbols});
        if (o.verify_bake) args.push_back("--verify-bake");
        if (o.server) args.push_back("--server");
        if (o.release) args.push_back("--release");
        if (!o.base.empty()) args.insert(args.end(), {"--base", o.base});
        if (o.reblock) args.push_back("--reblock");
        if (a.flag("load_player")) args.push_back("--load-player");
        if (!o.code_base.empty()) args.insert(args.end(), {"--code-base", o.code_base});
        for (const std::string& asm_path : o.assemblies) args.insert(args.end(), {"--assembly", asm_path});
        for (const std::string& lib_path : o.libraries) args.insert(args.end(), {"--library", lib_path});
        for (const auto& [name, val] : o.exporter_options) {
            args.push_back("--" + name);
            const bool is_switch = std::any_of(known.begin(), known.end(), [&](const build::ExporterOption& x) { return x.name == name && x.value.empty(); });
            if (!is_switch) args.push_back(val);
        }
        const std::string title = "Build " + std::string(platform::file_name(s.project_folder())) + " for " + std::string(e->display_name());
        auto start = [a, title, args = std::move(args)](Session& in, bool test_build) mutable {
            if (std::string late; !in.settle_work(late)) return CommandResult::fail("cannot build while terrain writes are pending: " + late);
            if (test_build) args.insert(args.end(), {"--development", "--coreclr"});
            args.push_back("--json");
            return saved_first(in, "build.run", a, {.all = true}, true, [title, args = std::move(args), wait = a.flag("wait")](Session& to) mutable {
                if (to.extensions_allowed()) args.push_back("--trust-extensions");
                std::string program, error;
                if (!to.settle_work(error)) return CommandResult::fail("cannot build yet: " + error);  // what the save began
                if (!to.tool_program(program, error)) return CommandResult::fail(error);
                return start_operation(to, platform::OperationDesc{title, platform::ProgramClass::Engine, std::move(program), args, "build"}, wait, [](Session& session, const platform::OperationState&) { session.touch("build"); });
            });
        };
        if (kind.said) return start(s, *kind.said);
        const auto test_build = std::make_shared<bool>(false);
        return checked_first(s, "build.run", a, "Check what the build needs", [kind, test_build] { *test_build = kind.decided(); },
                             [start = std::move(start), test_build](Session& in) mutable { return start(in, *test_build); });
    }
    if (std::string late; !s.settle_work(late)) return CommandResult::fail("cannot build while terrain writes are pending: " + late);
    o.development = o.coreclr = kind.decided();
    if (!s.save_assets()) return CommandResult::fail("cannot write the asset manifest");
    build::BuildResult r;
    std::string error;
    if (!build::build_project(o, r, error)) return CommandResult::fail(error);
    s.touch("build");
    Value patch;
    if (!o.base.empty()) {
        build::PatchReport report;
        if (!estimate(o.out, o.base, report, error)) {
            r.warnings.push_back("patch estimate unavailable for " + o.base + ": " + error);
        } else {
            if (!report.within_budget) r.warnings.push_back("patch over budget, download " + mib(report.download));
            patch = report.json();
        }
    }
    Array packs;
    for (const build::PackReport& p : r.packs) packs.emplace_back(Object{{"name", Value(p.name)}, {"file", Value(p.file)}, {"size", Value(p.size)}, {"packages", Value(p.packages)}});
    Array warnings;
    for (const std::string& w : r.warnings) warnings.emplace_back(w);
    Array native;
    for (const build::NativeLibraryReport& n : r.native_libraries) native.emplace_back(Object{{"file", Value(n.file)}, {"key", Value(n.key)}, {"bytes", Value(n.bytes)}});
    Array native_inputs;
    for (const std::string& line : r.native_inputs) native_inputs.emplace_back(line);
    Array runtime_symbols;
    for (const std::string& f : r.runtime_symbols) runtime_symbols.emplace_back(f);
    Array module_patches;
    for (const std::string& f : r.module_patches) module_patches.emplace_back(f);
    return CommandResult::success(Value(Object{{"blocks", r.blocks.json()}, {"patch", std::move(patch)}, {"build", Value(r.build_id)}, {"out", Value(o.out)}, {"signing", Value(r.signing)}, {"release_key", Value(r.release_key)}, {"release_key_file", Value(r.release_key_file)},
                                               {"notes", Value(Array(r.notes.begin(), r.notes.end()))}, {"game_library", Value(r.game_library)}, {"game_patch", Value(r.game_patch)}, {"module_patches", Value(std::move(module_patches))}, {"native_cached", Value(r.native_cached)},
                                               {"native_key", Value(r.native_key)}, {"native_inputs", Value(std::move(native_inputs))}, {"symbols", Value(r.symbols)}, {"runtime_symbols", Value(std::move(runtime_symbols))}, {"packs", Value(std::move(packs))},
                                               {"native_libraries", Value(std::move(native))}, {"warnings", Value(std::move(warnings))}}));
}

CommandResult build_estimate(Session& s, const CommandArgs& a) {
    if (std::string platform_error; !platform_named(a, platform_error)) return CommandResult::fail(platform_error);
    std::string error, dir, shipped;
    if (!estimate_paths(s, a, dir, shipped, error)) return CommandResult::fail(error);
    return answer_beside(s, a, "Estimate the patch", [dir, shipped] {
        build::PatchReport report;
        std::string why;
        return estimate(dir, shipped, report, why) ? CommandResult::success(report.json()) : CommandResult::fail(why);
    });
}

CommandResult build_ship(Session& s, const CommandArgs& a) {
    if (std::string platform_error; !platform_named(a, platform_error)) return CommandResult::fail(platform_error);
    std::string error, dir, file;
    if (!build_dir(s, a, Reach::Read, dir, error) || !shipped_index(s, a, Reach::Write, file, error)) return CommandResult::fail(error);
    const auto indexed = std::make_shared<build::ChunkIndex>();
    return answer_beside(s, a, "Note the shipped build", [dir, indexed] {
        std::string why;
        if (!build::index_build(dir, 0, *indexed, why)) return CommandResult::fail(why);
        return CommandResult::success();
    }, [file, indexed](Session& to, CommandResult r) {
        if (!r.ok) return r;
        std::string why, written;
        if (const auto root = to.resolved_root(); root != nullptr) {
            std::string rel, ignored;
            if (root->relative_of(file, rel, ignored) && !rel.empty()) {
                std::string prev;
                std::optional<core::ContentHash> before;
                if (!read_guarded_file(to, rel, prev, before, why)) return CommandResult::fail(why);
                if (before.has_value()) {
                    Value parsed;
                    core::json::ParseError pe;
                    build::ChunkIndex existing;
                    if (!core::json::parse(prev, parsed, pe) || !build::index_from_json(parsed, existing, ignored)) {
                        if (to.ask_overwrite && !to.asks_nobody()) {
                            if (!to.ask_overwrite(rel + " already exists and is not a shipped build index. Keep the existing file and write over it?"))
                                return CommandResult::fail("cancelled, " + rel + " was not changed");
                        } else {
                            return CommandResult::fail(rel + " already exists and is not a shipped build index: not written over");
                        }
                    }
                }
            }
        }
        if (!write_guarded_output(to, "Record Shipped Build", file, core::json::write(build::index_json(*indexed)) + "\n", written, why, true))
            return CommandResult::fail("cannot write " + file + ": " + why);
        to.touch("build");
        return CommandResult::success(Value(Object{{"shipped", Value(written)}, {"build", Value(indexed->build_id)}}));
    });
}

CommandResult build_scenes(Session& s, const CommandArgs& a) {
    scene::Project& p = *s.project();
    const auto parse_names = [&](const Value* v, std::string_view label, std::vector<std::string>& out, std::string& err) -> bool {
        if (v == nullptr) return true;
        const std::string bad = std::string(label) + " takes scene names, as [\"main\", \"forest\"] or main,forest";
        if (v->type() == core::json::Type::Array) {
            for (const Value& x : v->as_array()) { if (x.type() != core::json::Type::String) { err = bad; return false; } out.push_back(x.as_string()); }
            return true;
        }
        if (v->type() == core::json::Type::String) {
            for (std::string_view rest = v->as_string(); !rest.empty();) {
                const std::size_t comma = rest.find(',');
                if (const std::string_view name = rest.substr(0, comma); !name.empty()) out.emplace_back(name);
                rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 1);
            }
            return true;
        }
        err = bad;
        return false;
    };
    std::vector<std::string> ship, dev;
    std::string parse_err;
    const Value* list = a.get("ship");
    const Value* dev_list = a.get("development");
    if (!parse_names(list, "ship", ship, parse_err)) return CommandResult::fail(parse_err);
    if (!parse_names(dev_list, "development", dev, parse_err)) return CommandResult::fail(parse_err);
    const std::string boot = a.str("boot");
    std::string names;
    for (const scene::DocumentEntry& d : p.documents()) if (d.kind == "scene") names += (names.empty() ? "" : ", ") + d.name;
    const auto is_scene = [&](const std::string& n) { const scene::DocumentEntry* d = p.document(n); return d != nullptr && d->kind == "scene"; };
    if (!boot.empty() && !is_scene(boot)) return CommandResult::fail("no scene " + boot + " in project.json; its scenes: " + names);
    for (const std::string& n : ship) if (!is_scene(n)) return CommandResult::fail("no scene " + n + " in project.json; its scenes: " + names);
    for (const std::string& n : dev) if (!is_scene(n)) return CommandResult::fail("no scene " + n + " in project.json; its scenes: " + names);
    for (const std::string& n : dev) {
        const scene::DocumentEntry* d = p.document(n);
        const bool is_boot = !boot.empty() ? n == boot : (d != nullptr && d->boot);
        if (is_boot) return CommandResult::fail("boot scene " + n + " always ships and cannot be development-only");
        if (d != nullptr && d->persistent) return CommandResult::fail("persistent scene " + n + " always ships and cannot be development-only");
        if (list != nullptr && std::find(ship.begin(), ship.end(), n) != ship.end())
            return CommandResult::fail("scene " + n + " cannot be in both ship and development");
    }
    if (!boot.empty() || list != nullptr || dev_list != nullptr) {
        EditStep step(s, "Set Scenes of the Build");
        (void)step.project();
        for (scene::DocumentEntry& d : p.documents()) {
            if (d.kind != "scene") continue;
            if (!boot.empty()) {
                d.boot = d.name == boot;
                if (d.boot) { d.ship = true; d.ship_development = false; }
            }
            if (list != nullptr) {
                d.ship = std::find(ship.begin(), ship.end(), d.name) != ship.end() || d.boot || d.persistent;
                if (d.ship) d.ship_development = false;
            }
            if (dev_list != nullptr) {
                const bool in_dev = std::find(dev.begin(), dev.end(), d.name) != dev.end();
                if (in_dev) {
                    d.ship = false;
                    d.ship_development = true;
                } else {
                    d.ship_development = false;
                }
            }
        }
        std::string error;
        if (!step.done(error)) return CommandResult::fail(error);
        s.touch("build");
    }
    return CommandResult::success(Value(Object{{"scenes", scenes_json(p)}}));
}
CommandResult build_textures_by_path(Session& s, const CommandArgs& a) {
    const std::string profile = a.str("profile");
    const Value* val = a.get("value");
    std::string error;
    if (val != nullptr) {
        Value parsed = *val;
        if (parsed.type() == core::json::Type::String) {
            std::string_view text = parsed.as_string();
            if (text.starts_with("folders:")) {
                text.remove_prefix(8);
                Array folders;
                std::size_t pos = 0;
                while (pos <= text.size()) {
                    const std::size_t comma = text.find(',', pos);
                    std::string part(comma == std::string::npos ? text.substr(pos) : text.substr(pos, comma - pos));
                    while (!part.empty() && part.front() == ' ') part.erase(part.begin());
                    while (!part.empty() && part.back() == ' ') part.pop_back();
                    if (!part.empty()) folders.emplace_back(std::move(part));
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
                parsed = Value(std::move(folders));
            }
        }
        EditStep step(s, "Set Textures by Path", "build textures_by_path");
        (void)step.project();
        if (!build::set_textures_by_path_setting(*s.project(), profile, parsed, error) || !step.done(error)) return CommandResult::fail(error);
        s.touch("build");
    }
    Value out;
    if (!build::read_textures_by_path_json(*s.project(), profile, out, error)) return CommandResult::fail(error);
    if (val != nullptr) out.set("save", s.project_save_result());
    return CommandResult::success(std::move(out));
}

CommandResult app_get(Session& s, const CommandArgs&) {
    build::AppSettings settings;
    std::string error;
    if (!build::read_app_settings(s.project()->settings(), s.project()->name(), settings, error)) return CommandResult::fail(error);
    return CommandResult::success(build::app_settings_json(settings));
}

CommandResult app_set(Session& s, const CommandArgs& a) {
    const Value* value = a.get("value");
    std::string error;
    if (a.str("field").empty() || value == nullptr) return CommandResult::fail("app.set needs field and value");
    Value boolean;
    const std::string field = a.str("field");
    if ((field == "android_kiosk" || field == "android_test_only" || field == "keep_screen_on" || field == "android_fullscreen" || field == "android_edge_touches" || field == "speech" || field == "share" || field == "haptics" || field == "android_bundle" || field == "android_asset_packs" || field == "windows_10") && value->type() == core::json::Type::String) {
        core::json::ParseError parse_error;
        if (!core::json::parse(value->as_string(), boolean, parse_error) || (!boolean.is_null() && boolean.type() != core::json::Type::Bool)) return CommandResult::fail(field + " takes true, false or null");
        value = &boolean;
    }
    EditStep step(s, "Set App " + field, "app " + field);
    if (!build::set_app_setting(step.project(), field, *value, error) || !step.done(error)) return CommandResult::fail(error);
    s.touch("build");
    CommandResult r = app_get(s, a);
    if (r.ok) r.value.set("save", s.project_save_result());
    return r;
}

Value platform_row(const build::PlatformState& r) {
    return Value(Object{{"platform", Value(r.platform)}, {"display_name", Value(r.display_name)}, {"state", Value(r.state)}, {"class", Value(r.access)}, {"feed", Value(r.feed)},
                        {"file", Value(r.file)}, {"size", Value(r.size)}, {"release", Value(r.listed)}, {"detail", Value(r.detail)}});
}

// key_file and key_files: vendor classes' key files, each for its own class
bool key_files_of(const Session& s, const CommandArgs& a, std::vector<std::string>& out, std::string& error) {
    out.clear();
    std::string file;
    if (const std::string given = a.str("key_file"); !given.empty()) {
        if (!caller_path(s, "key_file", given, Reach::Read, file, error)) return false;
        out.push_back(std::move(file));
    }
    if (const Value* list = a.get("key_files"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& x : list->as_array()) {
            if (x.type() != core::json::Type::String || x.as_string().empty()) continue;
            if (!caller_path(s, "key_files[" + std::to_string(out.size()) + "]", x.as_string(), Reach::Read, file, error)) return false;
            out.push_back(std::move(file));
        }
    return true;
}

// the feed of `feed`, or every configured one; a name or a URL stays as given, a folder is checked
bool export_sources(const Session& s, const CommandArgs& a, std::vector<build::FeedSource>& out, std::string& error) {
    out.clear();
    std::string feed = a.str("feed");
    if (feed.empty()) return build::read_feed_sources({}, out, error);
    if (!build::is_feed_url(feed) && platform::is_absolute(feed)) {
        const std::string given = feed;
        if (!caller_path(s, "feed", given, Reach::Read, feed, error)) return false;
    }
    std::string token = a.str("token_file");
    if (const std::string given = token; !given.empty() && !caller_path(s, "token_file", given, Reach::Read, token, error)) return false;
    build::FeedSource one;
    if (!build::resolve_feed({}, feed, token, a.str("pin"), one, error)) return false;
    out.push_back(std::move(one));
    return true;
}

// jage doctor's scope: the named platforms (every one this engine builds by default), the named project or the open one
core::DoctorScope doctor_scope_of(const std::string& project, const CommandArgs& a) {
    std::vector<std::string> platforms;
    if (const Value* list = a.get("platforms"); list != nullptr && list->type() == core::json::Type::Array)
        for (const Value& x : list->as_array()) platforms.push_back(x.as_string());
    return build::doctor_scope(platforms, project, a.flag("offline"));
}
bool doctor_project(Session& s, const CommandArgs& a, Reach reach, std::string& project, std::string& error) {
    if (const std::string given = a.str("project"); !given.empty()) return caller_path(s, "project", given, reach, project, error);
    project = s.project_folder();
    return true;
}

Value findings_json(const core::DoctorScope& scope) {
    std::vector<core::Finding> found;
    core::run_doctor(scope, found);
    Array list;
    for (const core::Finding& f : found) list.push_back(core::finding_json(f));
    return Value(std::move(list));
}

CommandResult doctor_run(Session& s, const CommandArgs& a) {
    std::string project, error;
    if (!doctor_project(s, a, Reach::Read, project, error)) return CommandResult::fail(error);
    return answer_beside(s, a, "Check this machine", [scope = doctor_scope_of(project, a)] { return CommandResult::success(Value(Object{{"findings", findings_json(scope)}})); });
}

CommandResult doctor_fix(Session& s, const CommandArgs& a) {
    std::string project, error;
    if (!doctor_project(s, a, Reach::Write, project, error)) return CommandResult::fail(error);
    // a platform module's fix installs its parts: an operation of the module group with progress and Cancel, never a wait on the frame thread
    if (const std::string finding = a.str("finding"); finding.starts_with("platform.")) {
        const std::size_t dot = finding.find('.', 9);
        const std::string module = finding.substr(9, dot == std::string::npos ? std::string::npos : dot - 9);
        if (dot != std::string::npos && build::find_platform_module(module) != nullptr) {
            std::string program;
            if (!s.tool_program(program, error)) return CommandResult::fail(error);
            std::vector<std::string> args{"engine", "module", "fix", module, "--finding", finding};
            if (!project.empty()) args.insert(args.end(), {"--project", project});
            return start_operation(s, platform::OperationDesc{"Fix " + finding, platform::ProgramClass::Engine, std::move(program), std::move(args), "module"}, a.flag("wait"), [](Session& session, const platform::OperationState&) { session.touch("build"); });
        }
    }
    return answer_beside(s, a, "Fix " + a.str("finding"), [scope = doctor_scope_of(project, a), finding = a.str("finding")] {
        std::string done, why;
        if (!core::run_doctor_fix(scope, finding, done, why)) return CommandResult::fail(why);
        return CommandResult::success(Value(Object{{"done", Value(done)}, {"findings", findings_json(scope)}}));
    });
}

CommandResult platform_rows(const std::vector<build::FeedSource>& sources, const std::vector<std::string>& keys, const std::vector<std::string>& abis) {
    std::vector<build::PlatformState> rows;
    std::vector<std::string> problems;
    std::string error;
    if (!build::platform_states({}, sources, keys, rows, problems, error, abis)) return CommandResult::fail(error);
    Array list, bad;
    for (const build::PlatformState& r : rows) list.push_back(platform_row(r));
    for (const std::string& pr : problems) bad.emplace_back(pr);
    Value v(Object{{"platforms", Value(std::move(list))}, {"problems", Value(std::move(bad))}, {"feeds", Value(static_cast<std::uint64_t>(sources.size()))}, {"home", Value(build::export_home())}});
    if (problems.empty()) return CommandResult::success(std::move(v));
    // as jage export available exits 1 without --json: a listing with a problem (a feed that refused, a package that no longer verifies) fails, its rows still in the answer
    CommandResult r = CommandResult::fail(problems.size() == 1 ? problems.front() : std::to_string(problems.size()) + " problems, the first: " + problems.front());
    r.value = std::move(v);
    return r;
}

CommandResult export_platforms(Session& s, const CommandArgs& a) {
    std::vector<build::FeedSource> sources;
    std::vector<std::string> keys;
    std::string error;
    if (!a.flag("local") && !export_sources(s, a, sources, error)) return CommandResult::fail(error);
    if (!key_files_of(s, a, keys, error)) return CommandResult::fail(error);
    return answer_beside(s, a, sources.empty() ? "Look at the export packages" : "Read the feeds", [sources, keys, abis = build::android::project_abis(s.project_folder())] { return platform_rows(sources, keys, abis); });
}

CommandResult export_install(Session& s, const CommandArgs& a) {
    const std::string pl = a.str("platform");
    if (pl.empty()) return CommandResult::fail("export.install needs a platform");
    std::vector<build::FeedSource> sources;
    std::vector<std::string> keys;
    std::string error;
    if (!export_sources(s, a, sources, error) || !key_files_of(s, a, keys, error)) return CommandResult::fail(error);
    const bool any = a.str("feed").empty();
    return answer_beside(s, a, "Install the " + pl + " export package", [sources, keys, pl, any, abis = build::android::project_abis(s.project_folder())] {
        build::InstalledExport x;
        std::string why, feed;
        // a player of this engine's own release needs no feed
        std::vector<build::InstalledExport> players;
        bool named = false;
        if (any && build::install_listed_players({}, pl, abis, players, named, why)) {
            x = std::move(players.front());
            feed = "the release of JAGE " + build::engine_version_name();
        } else if (named || !build::install_export_from_sources({}, sources, pl, keys, x, feed, why)) return CommandResult::fail(why);
        return CommandResult::success(Value(Object{{"platform", Value(x.manifest.platform)}, {"class", Value(x.manifest.access)}, {"signing", Value(x.signing)}, {"commit", Value(x.manifest.engine_commit)},
                                                   {"feed", Value(feed)}, {"folder", Value(x.folder)}}));
    }, [](Session& to, CommandResult r) { if (r.ok) to.touch("build"); return r; });
}

CommandResult export_remove(Session& s, const CommandArgs& a) {
    const std::string pl = a.str("platform"), key = a.str("key");
    if (pl.empty() == key.empty()) return CommandResult::fail("export.remove takes a platform or a vendor class's key (key: nda:<vendor>), one of them");
    return answer_beside(s, a, "Remove " + (key.empty() ? "the " + pl + " export package" : key), [pl, key] {
        std::string why;
        if (key.empty() ? !build::remove_export({}, pl, why) : !build::remove_export_key({}, key, why)) return CommandResult::fail(why);
        return CommandResult::success(Value(key.empty() ? Object{{"removed", Value(pl)}} : Object{{"removed_key", Value(key)}}));
    }, [](Session& to, CommandResult r) { if (r.ok) to.touch("build"); return r; });
}

constexpr CommandParam kAppGet[] = {{"", "", "", false}};
constexpr CommandParam kAppSet[] = {{"field", "string", "product_name, company_name, version, bundle_identifier, category, copyright, icon, usage.camera, usage.local_network, usage.microphone, usage.photo_library, usage.photo_album, android_package, orientation, android_kiosk, android_test_only, android_former_activity, android_admin_receiver, android_data_folder, android_ar, android_icon_foreground, android_icon_background, android_icon_monochrome, android_bundle, android_asset_packs, windows_10, ios_ar, keep_screen_on, android_fullscreen, android_edge_touches, speech, share, haptics, ios.bundle_id, orientations, drawable_scale or suspend_save_seconds", true},
                                    {"value", "any", "text for the other fields (android_ar and ios_ar required or optional, android_icon_foreground, android_icon_background and android_icon_monochrome a path of an image or SVG below the project, the background also a colour such as #1A73E8, android_former_activity the full class name of an earlier release's activity, android_admin_receiver the full class name of a kiosk's admin receiver, android_data_folder the folder of the saves below the app's files, ios.bundle_id the iOS app's own bundle identifier, such as com.example.game, without which it has the one of bundle_identifier); android_kiosk, android_test_only, android_bundle (a store bundle beside the APK), android_asset_packs (its packs in install-time asset packs), windows_10 (a Windows game with Microsoft's Direct3D 12 runtime, for Windows 10 too), keep_screen_on, android_fullscreen, android_edge_touches, speech, share and haptics take true or false; orientations a list of one or more of portrait, portrait-upside-down, landscape-left and landscape-right; drawable_scale a number from 0.25 to 1, suspend_save_seconds one from 0.1 to 30 (JSON text in MCP); null removes a setting, as does empty text for a text setting", true}};
constexpr CommandParam kTexturesByPath[] = {{"profile", "string", "project profile name (empty for the project default)"}, {"value", "any", "auto, all, none, an array or comma-separated list of folder prefixes below assets/, or null to clear"}};
constexpr CommandParam kScenes[] = {{"boot", "string", "the scene the built game starts with; it always ships"}, {"ship", "array", "the scenes a build ships, as [\"main\", \"forest\"] or main,forest; the others stay out of the build, the boot and persistent scenes always ship"}, {"development", "array", "additional scenes included only in --development builds, as [\"greybox\", \"art_gym\"] or greybox,art_gym; never the boot or a persistent scene"}};
constexpr CommandParam kLayout[] = {{"storefront", "string", "the public steam or epic layout selected from project.json"}, {"platform", "string", "a platform of jage build (its exporters' names); the editor's platform by default"}, {"out", "string", "the build folder; builds/<platform> with a subfolder per storefront by default"}, {"shipped", "string", "the last shipped build's chunk index; the build folder name plus .shipped.json by default"}, {"development", "bool", "include development-only scenes and development packs in the layout"}};
constexpr CommandParam kRun[] = {{"verify_bake", "bool", "bake twice in fresh processes and compare every output"},
                                 {"base", "string", "release folder or patch index, by default the last recorded shipment"}, {"reblock", "bool", "form blocks anew and estimate the download"}, {"load_player", "bool", "download the platform's player of this engine's release first when it is missing"},
                                 {"storefront", "string", "the public steam or epic layout selected from project.json"}, {"platform", "string", "a platform of jage build (its exporters' names, an installed package's plug-in included)"}, {"options", "object", "the exporter's own options by name, as jage build --<name> <value> takes them"}, {"out", "string", "builds/<platform> with a subfolder per storefront by default"}, {"profile", "string", "the project profile, desktop by default"}, {"textures_by_path", "string", "override build.textures_by_path for this build: auto, all, none, or comma-separated folder prefixes below assets/"}, {"runtime", "string", "the player runtime folder"}, {"assemblies", "array", "game assemblies after the project's"}, {"libraries", "array", "assemblies the game references, after the project's"}, {"server", "bool", "a server build: the game ships as IL for CoreCLR; a client build compiles it with NativeAOT"}, {"symbols", "string", "where the symbol file goes under the build id, builds/symbols by default"}, {"release", "bool", "a build to give out: signed with the project's own release key, which its first release build makes, as jage build --release"}, {"test_build", "bool", "the game's C# on .NET's own runtime, for a try and not for players, which every machine makes for every desktop platform; the last Build And Run's choice for the platform, else true where this machine makes no finished game for it"}, {"code_base", "string", "a shipped client build: its game library stays, the new one ships as a binary diff"}, {"lock_wait", "number", "seconds a client build waits for another build of the same game to finish compiling, 1800 by default; 0 fails at once, naming the process that compiles"}, {"wait", "bool", "in a window, returns when the build ends with its result; false (default in a window) starts a build operation and returns its id at once"}};
constexpr CommandParam kShip[] = {{"storefront", "string", "the public steam or epic layout selected from project.json"}, {"platform", "string", "a platform of jage build (its exporters' names)"}, {"out", "string", "the build folder"}, {"shipped", "string", "where the chunk index goes"}};

constexpr CommandParam kPlatforms[] = {{"feed", "string", "a configured feed's name, a folder or a feed service's URL; every configured feed by default"}, {"token_file", "string", "the access token's file for a URL, else JAGE_EXPORT_TOKEN"},
                                     {"pin", "string", "the service certificate's SHA-256 for a URL"}, {"key_file", "string", "a vendor class's key file"}, {"key_files", "array", "vendor classes' key files, each for its own class"},
                                     {"local", "bool", "only what is installed and what this engine knows, no feed read"}};
constexpr CommandParam kInstall[] = {{"platform", "string", "the platform whose export package to install", true}, {"feed", "string", "a configured feed's name, a folder or a URL; the configured feeds in their order by default, a feed that refuses stopping the install"},
                                     {"token_file", "string", "the access token's file for a URL, else JAGE_EXPORT_TOKEN"}, {"pin", "string", "the service certificate's SHA-256 for a URL"}, {"key_file", "string", "a vendor class's key file, kept for the builds after"},
                                     {"key_files", "array", "vendor classes' key files, each for its own class"}};
constexpr CommandParam kDoctor[] = {{"platforms", "array", "the platforms to check; every platform this engine builds by default"}, {"project", "string", "the project folder; the open project by default"},
                                    {"offline", "bool", "read no feed"}};
constexpr CommandParam kDoctorFix[] = {{"finding", "string", "the id of a runnable finding of doctor.run", true}, {"platforms", "array", "the platforms of the run that reported it"},
                                       {"project", "string", "the project folder; the open project by default"}, {"offline", "bool", "read no feed"},
                                       {"wait", "bool", "a platform module's fix (platform.<platform>.<id>) runs as an operation: returns when it ended, with its result; else the operation's id at once"}};
constexpr CommandParam kRemove[] = {{"platform", "string", "the platform whose installed export package to remove"}, {"key", "string", "a vendor class nda:<vendor> whose kept key to remove (jage export remove --key)"}};

class BuildPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "build"; }
    ~BuildPanel() override { end_device_read(); }
    // the device menu's list, read on a worker of its own every 2 s while a mobile platform is shown
    void tick(Session& s, ui::Element& root, float) override {
        if (CommandResult started; starting_ && starting_(s, started)) {
            starting_ = nullptr;
            began(started);
        }
        if (linker_ != nullptr && linker_->second) {
            linker_missing_ = std::move(linker_->first);
            linker_.reset();
            dirty = true;
        }
        if (CommandResult listed; listing_ && listing_(s, listed)) {
            listing_ = nullptr;
            action_error_ = listed.ok ? std::string() : listed.error;
            ++layout_turn_;
            dirty = true;
        }
        // a running build's seconds move without a rebuild
        if (ui::Element* label = root.find("build-progress-text"); label != nullptr) { const std::string text = running_text(); if (text != label->text()) label->set_text(text); }
        if (s.has_project()) {
            const std::uint64_t rev = s.operations().revision();
            if (rev != seen_ops_rev_) {
                seen_ops_rev_ = rev;
                const std::uint64_t latest = s.operations().latest_id("build");
                platform::OperationProgress prog;
                const bool has = latest > op_floor_ && s.operations().progress(latest, prog);
                const std::uint64_t id = has ? prog.id : 0;
                const int st = has ? static_cast<int>(prog.stage) : -1;
                const std::string step = has ? prog.step : std::string();
                const std::uint64_t done = has ? prog.done : 0;
                const std::uint64_t total = has ? prog.total : 0;
                if (id != seen_op_id_ || st != seen_op_stage_ || step != seen_op_step_ || done != seen_op_done_ || total != seen_op_total_) {
                    if (id == seen_op_id_ && seen_op_stage_ == static_cast<int>(platform::OperationState::Stage::Running) && st != seen_op_stage_) ++layout_turn_;
                    seen_op_id_ = id;
                    seen_op_stage_ = st;
                    seen_op_step_ = step;
                    seen_op_done_ = done;
                    seen_op_total_ = total;
                    dirty = true;
                }
            }
        }
        if (!s.has_project() || !mobile()) return;
        if (devices_read_ != nullptr) {
            if (!devices_read_->done.load(std::memory_order_acquire)) return;
            Devices next = std::move(devices_read_->answer);
            const bool current = devices_read_->platform == platform_;
            end_device_read();
            // a list of the platform chosen before is dropped
            devices_read_ns_ = current ? platform::monotonic_ns() : 0;
            // a list a person asked for stays when the panel's own look finds no server, which it cannot tell under ADB_SERVER_SOCKET
            if (!current || (next.list.idle && devices_.asked)) return;
            if (next.text != devices_.text) dirty = true;
            devices_ = std::move(next);
            return;
        }
        if (devices_read_ns_ != 0 && platform::monotonic_ns() - devices_read_ns_ < 2'000'000'000) return;
        auto read = std::make_unique<DeviceRead>();
        read->platform = platform_;
        read->project = s.project_folder();
        // the device is asked about itself: only one this person said yes to or chose in this panel's menu, never one a project merely remembers
        if (device_chosen_ || build::device_taken(platform_, device_)) read->device = device_;
        read->asked = std::exchange(read_asked_, false);
        if (!platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, &DeviceRead::run, read.get(), read->thread)) return;
        devices_read_ = std::move(read);
    }
    void build(Session& s, ui::Element& root) override {
        // the preferences of the project open now: the first build and every project change read them
        if (prefs_project_ != s.project_revision()) {
            prefs_project_ = s.project_revision();
            platform_ = build::host_platform();
            ++layout_turn_;
            parked_.clear();
            devices_ = Devices{};
            devices_read_ns_ = 0;
            linker_read_ = false;
            release_ = false;
            sync_result_ = Value();
            // Ignore ended build ops from earlier projects, never a build already running now.
            op_floor_ = s.operations().latest_id("build", true);
            seen_ops_rev_ = 0;
            seen_op_id_ = 0;
            seen_op_stage_ = -1;
            seen_op_step_.clear();
            seen_op_done_ = 0;
            seen_op_total_ = 0;
            if (const Value* p = s.build_and_run.find("platform"); p != nullptr && p->type() == core::json::Type::String && !p->as_string().empty()) platform_ = p->as_string();
            storefront_.clear();
            if (const Value* saved = s.build_and_run.find("storefront"); saved && saved->type() == core::json::Type::String) storefront_ = saved->as_string();
            restore(s, platform_);
        }
        read_platforms(s);
        // the packages need no project: without one the panel lists and installs them
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project: open one to build"); show_action_error(root); show_platforms(s, root); return; }
        ui::Element& bar = add_child(root, "VisualElement", "build-bar", "jage-toolbar jage-toolbar--wraps");
        const Value& stores = s.project()->stores();
        if (stores.type() == core::json::Type::Object && !stores.as_object().empty()) {
            std::vector<std::string> choices;
            std::string labels;
            for (const auto& entry : stores.as_object()) {
                labels += (labels.empty() ? "" : ",") + entry.first;
                choices.push_back(entry.first);
            }
            ui::Element& store = add_child(bar, "Dropdown", "build-storefront", "");
            store.set_attribute("choices", labels);
            const auto selected = std::ranges::find(choices, storefront_);
            if (selected == choices.end()) storefront_ = choices.front();
            else store.set_selected_index(static_cast<std::size_t>(selected - choices.begin()));
            store.on_change = [this, choices](ui::Element& e) {
                if (e.selected_index() < choices.size()) storefront_ = choices[e.selected_index()];
                ++layout_turn_;
                dirty = true;
            };
        } else storefront_.clear();
        ui::Element& platforms = add_child(bar, "Dropdown", "build-platform", "");
        // the platforms are the exporters of jage build, the in-tree ones and every registered one, and every installed package's, a plug-in's included
        std::vector<std::string> choices;
        for (const build::Exporter* e : build::exporters()) choices.emplace_back(e->name());
        if (const Value* list = platforms_.find("platforms"); list != nullptr && list->type() == core::json::Type::Array)
            for (const Value& p : list->as_array()) {
                const std::string name = p.find("platform")->as_string();
                // the package of one ABI of Android is no platform of its own
                if (p.find("state")->as_string() == "installed" && !name.empty() && !name.starts_with("android-") && std::find(choices.begin(), choices.end(), name) == choices.end()) choices.push_back(name);
            }
        std::string names;
        for (const std::string& c : choices) ui::append_choice(names, c);
        platforms.set_attribute("choices", names);
        for (std::size_t i = 0; i < choices.size(); ++i) if (choices[i] == platform_) platforms.set_selected_index(i);
        platforms.on_change = [&s, this, choices](ui::Element& e) {
            parked_[platform_] = Parked{options_, device_, device_chosen_, test_};
            platform_ = choices[std::min<std::size_t>(e.selected_index(), choices.size() - 1)];
            ++layout_turn_;
            restore(s, platform_);
            devices_ = Devices{};
            devices_read_ns_ = 0;
            dirty = true;
        };
        // the exporter's own options, an installed plug-in's loaded from its verified package when it is chosen
        std::string why;
        ui::Element* more = nullptr;
        if (const build::Exporter* e = build::exporter_for(platform_, why))
            for (const build::ExporterOption& o : e->options()) {
                // the editor's build runs no step after it: an option of that step has no field here
                if (o.after_build) continue;
                if (o.choice != nullptr) { show_choice(s, root, bar, *o.choice); continue; }
                if (more == nullptr) more = &show_options_head(root, std::string(e->display_name()));
                const std::string name(o.name);
                ui::Element& row = add_child(*more, "VisualElement", "", "jage-field");
                add_child(row, "Label", "", "jage-field__label", name);
                if (o.value.empty()) {
                    ui::Element& on = add_child(row, "Toggle", "build-option-" + name, "");
                    on.set_attribute("alt", name);
                    on.set_checked(!options_[name].empty() && options_[name] != "false");
                    on.on_change = [this, name](ui::Element& t) { options_[name] = t.checked() ? "true" : ""; };
                    continue;
                }
                ui::Element& field = add_child(row, "TextField", "build-option-" + name, "jage-grow", options_[name]);
                field.set_attribute("alt", name);
                field.set_attribute("placeholder", std::string(o.value));
                field.on_text_changed = [this, name](ui::Element& f) { options_[name] = f.text(); };
            }
        // a test build ships the C# as IL; it is the only one where this machine makes no release client of the platform
        native_refused_.clear();
        const bool on_host = platform_ == build::host_platform();
        const build::Exporter* chosen = build::exporter_for(platform_, why);
        const bool il_game = chosen != nullptr && build::ships_il_client(*chosen) && s.project_has_csharp();
        if (il_game) native_refused_ = build::native_client_refused(*chosen, build::host_platform());
        if (!native_refused_.empty()) release_ = false;
        if (on_host || il_game) {
            if (on_host && !linker_read_) {
                linker_read_ = true;
                const auto read = std::make_shared<std::pair<std::string, bool>>();
                const auto look = [read, platform = platform_, project = s.project_folder()] { read->first = build::native_linker_missing(platform, project); };
                // the module's check runs the machine's tools: a window shows the toggle first and its answer after it
                if (std::string busy; !s.beside_frame()) { look(); linker_missing_ = read->first; }
                else if (s.start_background("build.linker", "", look, [read](Session&) { read->second = true; }, busy)) linker_ = read;
                else linker_read_ = false;  // the check before it still runs, its end shows the panel anew
            }
            ui::Element& test = add_child(bar, "Toggle", "build-test", "", "Test build");
            test.set_checked(is_test());
            test.set_enabled(native_refused_.empty());
            test.set_attribute("tooltip", on_host ? "Starts on this machine and is not for players: the game's C# runs on .NET's own runtime" : "For a try on " + std::string(chosen->display_name()) + " and not for players: the game's C# runs on .NET's own runtime");
            test.on_change = [this](ui::Element& e) { test_ = e.checked(); release_ = release_ && !e.checked(); dirty = true; };
        }
        ui::Element& release = add_child(bar, "Toggle", "build-release", "", "Release build");
        release.set_checked(release_);
        release.set_enabled(native_refused_.empty());
        release.set_attribute("tooltip", "For players: signed with this project's own release key, which the first release build makes");
        release.on_change = [this](ui::Element& e) { release_ = e.checked(); dirty = true; };
        const std::optional<platform::OperationState> op = latest_build_op(s);
        seen_ops_rev_ = s.operations().revision();
        seen_op_id_ = op ? op->id : 0;
        seen_op_stage_ = op ? static_cast<int>(op->stage) : -1;
        seen_op_step_ = op ? op->step : std::string();
        seen_op_done_ = op ? op->done : 0;
        seen_op_total_ = op ? op->total : 0;
        const bool building_now = starting_ || (op && op->stage == platform::OperationState::Stage::Running);
        ui::Element& run = add_child(bar, "Button", "build-run", "", "Build");
        run.set_enabled(!building_now);
        run.on_click = [&s, this](ui::Element&) {
            sync_result_ = Value();
            act(s, "build.run", run_args());
            reblock_ = false;
            ++layout_turn_;
        };
        if (mobile()) show_devices(s, bar, building_now);
        else show_desktop_run(s, bar, building_now);
        ui::Element& ship = add_child(bar, "Button", "build-ship", "", "Record as shipped");
        ship.set_enabled(!building_now);
        ship.set_attribute("tooltip", "Record as shipped: the download of the next update is counted from this build");
        ship.on_click = [&s, this](ui::Element&) { act(s, "build.ship", args()); ++layout_turn_; };
        ui::Element& refresh = add_child(bar, "Button", "build-refresh", "", "Refresh");
        refresh.on_click = [this](ui::Element&) {
            linker_read_ = false;
            ++layout_turn_;
            ++platforms_turn_;
            local_ = true;
            if (devices_.asked) { read_asked_ = true; devices_read_ns_ = 0; }
            dirty = true;
        };
        const CommandResult* const packs = layout_read_.now(s, "build.layout", args(), std::to_string(layout_turn_), [this] { dirty = true; });
        const Value layout = packs == nullptr ? Value() : packs->ok ? packs->value : Value(Object{{"error", Value(packs->error)}});
        if (platform_ == build::host_platform() && !linker_missing_.empty())
            add_child(root, "Label", "build-test-note", "jage-hint", (is_test() ? "A test build needs no more tools. For a finished game: " : "Without Test build this build stops: ") + linker_missing_);
        if (!native_refused_.empty()) add_child(root, "Label", "build-host", "jage-hint", "This machine makes test builds of a C# game for this platform. Release build: " + native_refused_);
        show_build_status(s, root, op);
        if (!building_now) show_missing_player(s, root);
        show_action_error(root);
        const Value* e = layout.find("error");
        if (e != nullptr) add_child(root, "Label", "build-layout-error", "jage-console--error", e->as_string());
        // a refusal for unlisted sources offers the listing as the user's own step
        if (assets::is_unlisted_refusal(action_error_) || (e != nullptr && assets::is_unlisted_refusal(e->as_string()))) {
            ui::Element& listing = add_child(root, "Button", "build-list-sources", "", "List new sources");
            listing.set_enabled(!listing_);
            listing.on_click = [&s, this](ui::Element&) { act(s, "asset.scan", Value(Object{})); if (!listing_) ++layout_turn_; };
        }
        if (packs == nullptr) add_child(root, "Label", "build-measuring", "jage-hint", "Measuring the packs");
        if (e != nullptr || packs == nullptr) { show_platforms(s, root); return; }
        const bool measured = layout.find("measured")->as_bool();
        add_child(root, "Label", "", "jage-dim", std::string(layout.find("from_file")->as_bool() ? "packs.json" : "default layout (no packs.json)") + ", layout " + layout.find("layout")->as_string().substr(0, 12));
        if (const auto* settings = s.project()->settings().find("build"); settings && settings->find("bake_steps")) {
            const Value& steps = *settings->find("bake_steps");
            if (steps.type() == core::json::Type::Array && !steps.as_array().empty()) {
                auto& verify = add_child(root, "Toggle", "build-verify-bake", "", "Verify bake steps");
                verify.set_checked(verify_bake_);
                verify.set_attribute("tooltip", "Run every step twice and compare the files before shipping them");
                verify.on_change = [this](ui::Element& e) { verify_bake_ = e.checked(); };
                for (const auto& step : steps.as_array())
                    if (step.type() == core::json::Type::String) add_child(root, "Label", "", "jage-hint", step.as_string());
            }
        }
        // the scenes in the build: the boot scene and a ship toggle per scene (build.scenes)
        if (const Value* scenes = layout.find("scenes"); scenes != nullptr && !scenes->as_array().empty()) {
            ui::Element& box = add_child(root, "VisualElement", "build-scenes", "jage-component");
            add_child(box, "Label", "", "jage-title", "Scenes in build");
            ui::Element& boot_row = add_child(box, "VisualElement", "", "jage-row");
            add_child(boot_row, "Label", "", "jage-grow", "Boot scene");
            ui::Element& boot = add_child(boot_row, "Dropdown", "build-boot", "");
            std::vector<std::string> scene_names;
            std::string scene_choices;
            for (const Value& sc : scenes->as_array()) { scene_names.push_back(sc.find("name")->as_string()); ui::append_choice(scene_choices, scene_names.back()); }
            boot.set_attribute("choices", scene_choices);
            for (std::size_t i = 0; i < scene_names.size(); ++i) if (scenes->as_array()[i].find("boot")->as_bool()) boot.set_selected_index(i);
            boot.on_change = [&s, scene_names, this](ui::Element& e) {
                const CommandResult r = s.run("build.scenes", Value(Object{{"boot", Value(scene_names[std::min<std::size_t>(e.selected_index(), scene_names.size() - 1)])}}));
                if (!r.ok) s.log(core::Severity::Error, "build", r.error);
                ++layout_turn_;
                dirty = true;
            };
            for (const Value& sc : scenes->as_array()) {
                const std::string name = sc.find("name")->as_string();
                const bool is_boot = sc.find("boot")->as_bool(), is_persistent = sc.find("persistent")->as_bool();
                ui::Element& row = add_child(box, "VisualElement", "", "jage-row");
                add_child(row, "Label", "", "jage-grow", name + (is_boot ? " (boot)" : is_persistent ? " (persistent)" : ""));
                ui::Element& toggle = add_child(row, "Toggle", "build-ship-" + name, "", "Ship");
                toggle.set_checked(sc.find("ship")->as_bool());
                toggle.on_change = [&s, scenes = *scenes, name, this](ui::Element& e) {
                    Array ship;
                    for (const Value& x : scenes.as_array()) {
                        const std::string& n = x.find("name")->as_string();
                        if (n == name ? e.checked() : x.find("ship")->as_bool()) ship.emplace_back(n);
                    }
                    const CommandResult r = s.run("build.scenes", Value(Object{{"ship", Value(std::move(ship))}}));
                    if (!r.ok) s.log(core::Severity::Error, "build", r.error);
                    ++layout_turn_;
                    dirty = true;
                };
                if (!is_boot && !is_persistent) {
                    ui::Element& dev_toggle = add_child(row, "Toggle", "build-dev-" + name, "", "Dev");
                    const Value* dev_flag = sc.find("development");
                    dev_toggle.set_checked(dev_flag != nullptr && dev_flag->as_bool());
                    dev_toggle.on_change = [&s, scenes = *scenes, name, this](ui::Element& e) {
                        Array dev;
                        for (const Value& x : scenes.as_array()) {
                            const std::string& n = x.find("name")->as_string();
                            const Value* df = x.find("development");
                            if (n == name ? e.checked() : (df != nullptr && df->as_bool())) dev.emplace_back(n);
                        }
                        const CommandResult r = s.run("build.scenes", Value(Object{{"development", Value(std::move(dev))}}));
                        if (!r.ok) s.log(core::Severity::Error, "build", r.error);
                        ++layout_turn_;
                        dirty = true;
                    };
                }
            }
        }
        if (layout.find("measured")->as_bool()) {
            ui::Element& toggle = add_child(root, "Toggle", "build-reblock", "", "Form new blocks on the next build");
            toggle.set_checked(reblock_);
            toggle.on_change = [this](ui::Element& e) { reblock_ = e.checked(); };
        } else reblock_ = false;
        {
            Value tbp;
            std::string tbp_err;
            if (build::read_textures_by_path_json(*s.project(), "", tbp, tbp_err)) {
                const std::string mode = tbp.find("mode") != nullptr ? tbp.find("mode")->as_string() : std::string("auto");
                if (!tbp_folders_edited_) {
                    tbp_folders_.clear();
                    if (const Value* fl = tbp.find("folders"); fl != nullptr && fl->type() == core::json::Type::Array) {
                        for (const Value& x : fl->as_array())
                            if (x.type() == core::json::Type::String) tbp_folders_ += (tbp_folders_.empty() ? "" : ", ") + x.as_string();
                    }
                }
                ui::Element& tbox = add_child(root, "VisualElement", "build-textures-by-path-box", "jage-col");
                ui::Element& trow = add_child(tbox, "VisualElement", "", "jage-row");
                add_child(trow, "Label", "", "jage-grow", "Textures by path");
                ui::Element& drop = add_child(trow, "Dropdown", "build-textures-by-path", "");
                const std::vector<std::string> modes{"auto", "all", "folders", "none"};
                std::string mchoices;
                for (const std::string& m : modes) ui::append_choice(mchoices, m);
                drop.set_attribute("choices", mchoices);
                const std::string shown_mode = tbp_folders_open_ ? std::string("folders") : mode;
                for (std::size_t i = 0; i < modes.size(); ++i) if (modes[i] == shown_mode) drop.set_selected_index(i);
                drop.on_change = [&s, modes, this](ui::Element& e) {
                    const std::string chosen = modes[std::min<std::size_t>(e.selected_index(), modes.size() - 1)];
                    if (chosen == "folders") {
                        tbp_folders_open_ = true;
                        dirty = true;
                        return;
                    }
                    tbp_folders_open_ = false;
                    tbp_folders_edited_ = false;
                    const CommandResult r = s.run("build.textures_by_path", Value(Object{{"value", Value(chosen)}}));
                    if (!r.ok) s.log(core::Severity::Error, "build", r.error);
                    dirty = true;
                };
                if (shown_mode == "folders") {
                    ui::Element& frow = add_child(tbox, "VisualElement", "", "jage-row");
                    ui::Element& fld = add_child(frow, "TextField", "build-textures-by-path-folders", "jage-grow", tbp_folders_);
                    fld.set_attribute("placeholder", "textures/ui, textures/dynamic");
                    fld.on_text_changed = [this](ui::Element& f) { tbp_folders_ = f.text(); tbp_folders_edited_ = true; };
                    ui::Element& apply = add_child(frow, "Button", "build-textures-by-path-apply", "", "Apply");
                    apply.on_click = [&s, this](ui::Element&) {
                        const CommandResult r = s.run("build.textures_by_path", Value(Object{{"value", Value("folders:" + tbp_folders_)}}));
                        if (!r.ok) { s.log(core::Severity::Error, "build", r.error); return; }
                        tbp_folders_open_ = false;
                        tbp_folders_edited_ = false;
                        dirty = true;
                    };
                }
            }
        }
        ui::Element& list = add_child(root, "ScrollView", "build-packs", "jage-grow");
        for (const Value& p : layout.find("packs")->as_array()) {
            ui::Element& row = add_child(list, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-grow", p.find("name")->as_string() + (p.find("ship")->as_bool() ? "" : " (not shipped)") + (p.find("encrypted")->as_bool() ? ", encrypted" : "") + (p.find("mod_visible")->as_bool() ? ", mod-visible" : ""));
            add_child(row, "Label", "", "jage-dim", std::to_string(p.find("items")->as_int()) + " items, " + mib(static_cast<std::uint64_t>(p.find("bytes")->as_int())));
            add_child(row, "Label", "", measured && p.find("delta")->as_int() > 0 ? "jage-console--warning" : "jage-dim",
                      measured ? "delta " + mib(static_cast<std::uint64_t>(p.find("delta")->as_int())) + ", " + std::to_string(p.find("changed_packages")->as_int()) + " changed" : "no delta");
        }
        for (const Value& i : layout.find("issues")->as_array()) add_child(root, "Label", "", "jage-console--error", i.as_string());
        const Value* est = layout.find("estimate");
        if (measured) {
            const bool ok = est->find("within_budget")->as_bool();
            add_child(root, "Label", "build-estimate", ok ? "jage-dim" : "jage-console--warning", "patch against the last shipped build: " + mib(static_cast<std::uint64_t>(est->find("download")->as_int())) + (ok ? ", within budget" : ", OVER BUDGET"));
        } else {
            add_child(root, "Label", "build-estimate", "jage-hint", "no delta: " + est->as_string());
        }
        show_platforms(s, root);
    }

private:
    // a button's command: its failure stays on the panel until the next action succeeds, and goes to the console
    // how a build or a run that was asked for began; `to`: the device it goes to
    void began(const CommandResult& r) {
        const Value* finding = r.value.find("finding");
        action_error_ = r.ok ? std::string() : started_missing_.empty() || finding != nullptr ? r.error : started_missing_;
        // the device of an accepted run stays the panel's, also when another one is plugged in instead
        if (r.ok && !started_device_.empty()) device_ = started_device_;
        dirty = true;
    }
    void run_now(Session& s, Object args, std::string to, std::string missing) {
        if (verify_bake_) args.emplace_back("verify_bake", Value(true));
        started_device_ = std::move(to);
        started_missing_ = std::move(missing);
        const CommandResult r = s.run("build.and-run", Value(std::move(args)));
        starting_ = r.later;
        if (r.later) { action_error_.clear(); dirty = true; return; }
        began(r);
        if (!r.ok) s.log(core::Severity::Error, "build", action_error_);
    }
    void act(Session& s, std::string_view command, const Value& params) {
        const CommandResult r = s.run(command, params);
        if (command == "asset.scan") listing_ = r.later;
        else if (command == "build.run") { starting_ = r.later; started_device_.clear(); started_missing_.clear(); }
        else if (r.later) {
            when_answered(s, r, [this, command = std::string(command)](Session&, const CommandResult& end) { acted(command, end); });
            return;
        }
        if (!r.ok) s.log(core::Severity::Error, "build", r.error);
        else if (command == "build.run" && !r.later && r.value.find("operation") == nullptr) sync_result_ = r.value;
        acted(command, r);
    }
    void acted(std::string_view command, const CommandResult& r) {
        action_error_ = r.ok ? std::string() : r.error;
        if (command == "build.ship") ++layout_turn_;
        ++platforms_turn_;
        dirty = true;
    }
    void show_action_error(ui::Element& root) const {
        if (!action_error_.empty()) add_child(root, "Label", "build-action-error", "jage-console--error", action_error_);
    }
    // a listing with a problem fails and still holds its rows: the rows are shown, the problems below them
    void read_platforms(Session& s) {
        Array keys;
        for (const std::string& k : key_files_) keys.emplace_back(k);
        const CommandResult* const r = platforms_read_.now(s, "export.platforms", Value(Object{{"local", Value(local_)}, {"key_files", Value(std::move(keys))}}), std::to_string(platforms_turn_), [this] { dirty = true; });
        if (r != nullptr) platforms_ = r->ok || r->value.find("platforms") != nullptr ? r->value : Value(Object{{"error", Value(r->error)}});
    }
    // each platform with its package state; the feeds are read on the button, the first view is local
    void show_platforms(Session& s, ui::Element& root) {
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "", "jage-grow", "Platforms");
        ui::Element& check = add_child(bar, "Button", "export-check", "", "Check feeds");
        check.on_click = [this](ui::Element&) { ++platforms_turn_; local_ = false; dirty = true; };
        read_platforms(s);
        if (platforms_.is_null()) { add_child(root, "Label", "export-reading", "jage-hint", "Looking at the export packages"); return; }
        if (const Value* e = platforms_.find("error")) { add_child(root, "Label", "export-error", "jage-console--error", e->as_string()); return; }
        ui::Element& list = add_child(root, "VisualElement", "export-platforms", "");
        for (const Value& p : platforms_.find("platforms")->as_array()) {
            const std::string name = p.find("platform")->as_string(), status = p.find("state")->as_string(), access = p.find("class")->as_string(), feed = p.find("feed")->as_string();
            const std::string shown = p.find("display_name")->as_string().empty() ? name : p.find("display_name")->as_string(), key = name.empty() ? access : name;
            ui::Element& row = add_child(list, "VisualElement", "export-row-" + key, "jage-row");
            add_child(row, "Label", "", "jage-grow", name.empty() ? "class " + access : shown + " (" + name + ")");
            const bool missing = status == "needs-licence" || status == "needs-key";
            std::string text = status;
            if (!access.empty()) text += ", " + access;
            if (!feed.empty()) text += ", " + feed;
            if (p.find("release")->as_bool()) text += ", " + build::download_size(p.find("size")->as_uint());
            add_child(row, "Label", "export-state-" + key, missing ? "jage-console--warning" : "jage-dim", text);
            if (status == "needs-key") {
                // the vendor's key file, kept by this panel for the listing and the installs after, one per vendor class
                if (const Value* d = p.find("detail"); d != nullptr && !d->as_string().empty()) add_child(row, "Label", "export-detail-" + key, "jage-dim", d->as_string());
                ui::Element& field = add_child(row, "TextField", "export-key-" + key, "jage-grow", "");
                field.set_attribute("placeholder", "key file of " + access);
                ui::Element& use = add_child(row, "Button", "export-use-key-" + key, "", "Use key");
                use.on_click = [this, &field](ui::Element&) {
                    // a key file that reads takes its class's place, the newest one kept; one that does not read is said on the panel
                    build::ExportKey key;
                    std::string why;
                    if (!build::read_export_key_file(field.text(), key, why)) action_error_ = "key file " + field.text() + ": " + why;
                    else {
                        action_error_.clear();
                        std::erase_if(key_files_, [&](const std::string& f) { build::ExportKey k; std::string e; return build::read_export_key_file(f, k, e) && k.access == key.access; });
                        key_files_.push_back(field.text());
                    }
                    ++platforms_turn_;
                    dirty = true;
                };
            } else if (status == "available") {
                ui::Element& install = add_child(row, "Button", "export-install-" + name, "", "Install");
                install.on_click = [&s, this, name](ui::Element&) {
                    Array keys;
                    for (const std::string& k : key_files_) keys.emplace_back(k);
                    act(s, "export.install", Value(Object{{"platform", Value(name)}, {"key_files", Value(std::move(keys))}}));
                };
            } else if (status == "installed" && !access.empty()) {
                ui::Element& remove = add_child(row, "Button", "export-remove-" + name, "", "Remove");
                remove.on_click = [&s, this, name](ui::Element&) { act(s, "export.remove", Value(Object{{"platform", Value(name)}})); };
            }
        }
        for (const Value& pr : platforms_.find("problems")->as_array()) add_child(root, "Label", "export-problem", "jage-console--error", pr.as_string());
        if (!local_ && platforms_.find("feeds")->as_int() == 0) add_child(root, "Label", "export-no-feed", "jage-hint", "no feed is configured: jage export feeds add <name> <folder or URL>");
    }

    // decided once per chosen platform: an installed plug-in's exporter is verified when it is looked up
    [[nodiscard]] bool mobile() {
        if (mobile_platform_ != platform_) {
            mobile_platform_ = platform_;
            std::string why;
            const build::Exporter* e = build::exporter_for(platform_, why);
            mobile_ = e != nullptr && e->family() == "mobile";
        }
        return mobile_;
    }
    // the last list or its error; `text` empty: none was read yet
    struct Devices {
        build::DeviceList list;
        std::string error, text;
        bool asked = false;  // a list a person asked for
    };
    // one read of the device list on a thread of its own; `stop` ends its adb or devicectl calls when the panel goes
    struct DeviceRead {
        std::string platform, project, device;
        bool asked = false;  // a person asked for this list; the others start no adb server
        std::atomic<bool> stop{false}, done{false};
        Devices answer;
        platform::ThreadHandle thread;
        static void run(void* arg) {
            auto* r = static_cast<DeviceRead*>(arg);
            build::DeviceQuery q;
            q.project = r->project;
            q.device = r->device;
            q.stop = &r->stop;
            q.running_only = !r->asked;
            Devices& d = r->answer;
            d.text = build::list_devices(r->platform, q, d.list, d.error) ? (d.list.idle ? "idle " : "") + core::json::write(build::devices_json(r->platform, d.list)) + d.list.named : "error " + d.error;
            d.asked = r->asked && d.error.empty();
            r->done.store(true, std::memory_order_release);
        }
    };
    void end_device_read() {
        if (devices_read_ == nullptr) return;
        devices_read_->stop.store(true, std::memory_order_release);
        platform::join_thread(devices_read_->thread);
        devices_read_.reset();
    }
    // the device menu and Build & Run of a mobile platform: the run goes to the device the menu shows and to no other
    void show_devices(Session& s, ui::Element& bar, bool building_now) {
        const build::DeviceList& list = devices_.list;
        std::vector<std::string> ids;
        std::string names;
        const auto entry = [&](std::string id, const std::string& text) {
            ui::append_choice(names, text);
            ids.push_back(std::move(id));
        };
        // the chosen device, else ANDROID_SERIAL's, stays in the menu while it is away; with neither the only one connected stands there
        const std::string& wanted = device_.empty() ? list.named : device_;
        const std::vector<std::size_t> hits = build::named_devices(list, wanted);
        const std::size_t at = !wanted.empty() ? (hits.size() == 1 ? hits[0] : std::string::npos) : build::only_device(platform_, list);
        const bool listed = !devices_.text.empty() && devices_.error.empty();
        shown_device_ = at != std::string::npos ? list.devices[at].id : wanted;
        std::string missing = "choose a device in the menu first";
        if (listed && list.idle) {
            // adb's server opens every device that is plugged in, so a person starts it, not an open panel
            missing = "read the devices first";
            add_child(bar, "Label", "build-device", "jage-hint", wanted.empty() ? std::string("devices not read") : wanted);
            add_child(bar, "Button", "build-read-devices", "", "Read devices").on_click = [this](ui::Element&) {
                read_asked_ = true;
                devices_ = Devices{};
                devices_read_ns_ = 0;
                dirty = true;
            };
        } else if (!listed || (list.devices.empty() && wanted.empty())) {
            missing = devices_.text.empty() ? std::string("reading devices") : listed ? "no device: " + build::connect_steps(platform_) : devices_.error;
            add_child(bar, "Label", "build-device", "jage-hint", missing);
        } else {
            if (hits.empty() && !wanted.empty()) missing = wanted + " is not connected: connect it, or choose a device in the menu";
            if (at == std::string::npos) entry(wanted, wanted.empty() ? std::string("Choose a device") : wanted + (hits.empty() ? " (not connected)" : " (several devices)"));
            for (const build::Device& d : list.devices) entry(d.id, d.name + " " + d.id + (build::may_take(d) ? std::string() : " (" + d.why + ")"));
            ui::Element& menu = add_child(bar, "Dropdown", "build-device", "");
            menu.set_attribute("choices", names);
            menu.set_selected_index(at == std::string::npos ? 0 : at);
            menu.on_change = [this, ids](ui::Element& e) {
                device_ = shown_device_ = ids[std::min<std::size_t>(e.selected_index(), ids.size() - 1)];
                device_chosen_ = true;
                devices_read_ns_ = 0;  // the chosen device is asked at once
                dirty = true;
            };
        }
        ui::Element& go = add_child(bar, "Button", "build-and-run", "", "Build & Run");
        go.set_enabled(!building_now);
        go.on_click = [&s, this, missing](ui::Element&) {
            sync_result_ = Value();
            Object options;
            for (const auto& [name, value] : options_) if (!value.empty()) options.emplace_back(name, Value(value));
            const auto simulated = options_.find("simulator");
            Object args{{"platform", Value(platform_)}, {"storefront", Value(storefront_)}, {"options", Value(std::move(options))}};
            // a simulator is no device of this menu
            const bool device = simulated == options_.end() || simulated->second != "true";
            // the device of the question is the one that is sent, whatever the menu shows when the box closes
            std::string to = shown_device_;
            if (device && !to.empty() && !build::device_taken(platform_, to)) {
                // the question names the device as the list does; one that is not in the list is not sent
                const auto at = std::find_if(devices_.list.devices.begin(), devices_.list.devices.end(), [&](const build::Device& d) { return d.id == to; });
                if (at == devices_.list.devices.end()) to.clear();
                else if (!person_takes_device(platform_, to, at->name)) return;
            }
            if (device) args.emplace_back("device", Value(to));
            run_now(s, std::move(args), device ? to : std::string(), device && to.empty() ? missing : std::string());
        };
    }
    // a choice of the developer: the project's setting as a switch, and one line for the state it is in
    // the exporter's options below the bar, folded until the person opens them or one is set
    ui::Element& show_options_head(ui::Element& root, const std::string& display_name) {
        const bool open = options_open_.value_or(std::ranges::any_of(options_, [](const auto& o) { return !o.second.empty(); }));
        ui::Element& box = add_child(root, "VisualElement", "build-options", "jage-component");
        ui::Element& head = add_child(box, "VisualElement", "build-options-head", "jage-foldout");
        head.set_picking(true);
        add_icon(head, open ? Icon::ChevronDown : Icon::ChevronRight, "jage-foldout__chevron");
        add_child(head, "Label", "", "jage-grow jage-foldout__title", "Options for " + display_name);
        head.on_click = [this, open](ui::Element&) { options_open_ = !open; dirty = true; };
        return add_child(box, "VisualElement", "build-options-rows", open ? "" : "jage-bar-hidden");
    }
    void show_choice(Session& s, ui::Element& root, ui::Element& bar, const build::ExporterChoice& choice) {
        const Value* player = s.project()->settings().find("player");
        const Value* set = player != nullptr ? player->find(choice.setting) : nullptr;
        const bool on = set != nullptr && set->type() == core::json::Type::Bool && set->as_bool();
        std::string name = "build-" + std::string(choice.setting);
        std::ranges::replace(name, '_', '-');
        ui::Element& toggle = add_child(bar, "Toggle", name, "", std::string(choice.label));
        toggle.set_checked(on);
        toggle.on_change = [&s, this, setting = std::string(choice.setting)](ui::Element& e) { act(s, "app.set", Value(Object{{"field", Value(setting)}, {"value", Value(e.checked())}})); };
        add_child(root, "Label", name + "-state", "jage-hint", std::string(on ? choice.when_on : choice.when_off));
    }
    void show_desktop_run(Session& s, ui::Element& bar, bool building_now) {
        std::string why;
        const build::Exporter* e = build::exporter_for(platform_, why);
        if (e == nullptr || e->family() != "desktop") return;
        const auto known = e->options();
        const bool has_launch = std::any_of(known.begin(), known.end(), [](const build::ExporterOption& o) { return o.name == "launch"; });
        if (!has_launch) return;
        const bool is_host = platform_ == build::host_platform();
        ui::Element& go = add_child(bar, "Button", "build-and-run", "", "Build & Run");
        go.set_enabled(is_host && !building_now);
        if (!is_host) go.set_attribute("tooltip", "Runs on " + std::string(e->display_name()) + " only");
        go.on_click = [&s, this](ui::Element&) {
            sync_result_ = Value();
            Object options;
            for (const auto& [name, value] : options_) if (!value.empty()) options.emplace_back(name, Value(value));
            Object given{{"platform", Value(platform_)}, {"storefront", Value(storefront_)}, {"options", Value(std::move(options))}};
            if (test_) given.emplace_back("test_build", Value(*test_));
            run_now(s, std::move(given), {}, {});
        };
    }
    std::optional<platform::OperationState> latest_build_op(Session& s) const {
        const std::uint64_t id = s.operations().latest_id("build");
        if (id <= op_floor_) return std::nullopt;
        platform::OperationState out;
        if (!s.operations().find(id, out)) return std::nullopt;
        return out;
    }
    // "Build Orbit: Compile the shaders, 2 of 5 (1:04)"
    [[nodiscard]] std::string running_text() const {
        const std::int64_t seconds = (platform::monotonic_ns() - running_since_ns_) / 1'000'000'000;
        char time[32];
        std::snprintf(time, sizeof time, " (%lld:%02lld)", static_cast<long long>(seconds / 60), static_cast<long long>(seconds % 60));
        return running_ + time;
    }
    // the player this engine's release brings for the chosen platform and this computer lacks: its size, and the build that loads it first
    void show_missing_player(Session& s, ui::Element& root) {
        const Value* list = platforms_.find("platforms");
        if (list == nullptr || list->type() != core::json::Type::Array) return;
        const auto simulated = [this](const char* name) { const auto it = options_.find(name); return it != options_.end() && it->second == "true"; };
        if (simulated("simulator") || simulated("catalyst")) return;
        for (const Value& p : list->as_array()) {
            if (p.find("platform")->as_string() != platform_ || p.find("state")->as_string() != "available" || !p.find("release")->as_bool()) continue;
            ui::Element& row = add_child(root, "VisualElement", "build-player", "jage-toolbar");
            add_child(row, "Label", "build-player-text", "jage-grow", "JAGE needs one download to build for " + p.find("display_name")->as_string() + ": the player, " +
                      build::download_size(p.find("size")->as_uint()) + ", once for this version of JAGE");
            add_child(row, "Button", "build-player-load", "", "Download and build").on_click = [&s, this](ui::Element&) {
                sync_result_ = Value();
                Value args = run_args();
                args.as_object().emplace_back("load_player", Value(true));
                act(s, "build.run", args);
            };
            return;
        }
    }
    void show_build_status(Session& s, ui::Element& root, const std::optional<platform::OperationState>& op) {
        if (op && op->stage == platform::OperationState::Stage::Running) {
            ui::Element& row = add_child(root, "VisualElement", "build-progress", "jage-toolbar");
            running_ = op->title;
            if (!op->step.empty()) running_ += ": " + op->step;
            // steps are counted in tens, a download in bytes
            if (op->total >= 1'000'000) running_ += ", " + build::download_size(op->done) + " of " + build::download_size(op->total);
            else if (op->total != 0) running_ += ", " + std::to_string(op->done) + " of " + std::to_string(op->total);
            running_since_ns_ = platform::monotonic_ns() - static_cast<std::int64_t>(op->seconds * 1e9);
            add_child(row, "Label", "build-progress-text", "jage-grow", running_text());
            ui::Element& cancel = add_child(row, "Button", "build-cancel", "", "Cancel");
            const std::uint64_t id = op->id;
            cancel.on_click = [&s, this, id](ui::Element&) {
                const CommandResult r = s.run("operation.cancel", Value(Object{{"id", Value(id)}}));
                if (!r.ok) action_error_ = r.error;
                dirty = true;
            };
            return;
        }
        if (op && op->stage == platform::OperationState::Stage::Failed) {
            add_child(root, "Label", "build-result-error", "jage-console--error", op->error.empty() ? op->title + " failed" : op->error);
            return;
        }
        if (op && op->stage == platform::OperationState::Stage::Cancelled) {
            add_child(root, "Label", "build-result-text", "jage-hint", op->title + ": cancelled");
            return;
        }
        const Value* res = (op && op->stage == platform::OperationState::Stage::Succeeded && op->result.type() == core::json::Type::Object)
            ? &op->result
            : (sync_result_.type() == core::json::Type::Object ? &sync_result_ : nullptr);
        if (res == nullptr) return;
        const Value* out_v = res->find("out");
        const std::string out_dir = out_v != nullptr && out_v->type() == core::json::Type::String ? out_v->as_string() : std::string();
        const Value* pl_v = res->find("platform");
        const std::string pl = pl_v != nullptr && pl_v->type() == core::json::Type::String ? pl_v->as_string() : platform_;
        const Value* launch_v = res->find("launch");
        std::string summary;
        if (launch_v != nullptr && launch_v->type() == core::json::Type::Object) {
            summary = "Built and ran " + pl;
            if (const Value* code_v = launch_v->find("exit_code"); code_v != nullptr && code_v->type() == core::json::Type::Int)
                summary += " (exit " + std::to_string(code_v->as_int()) + ")";
        } else {
            summary = "Built " + pl;
        }
        if (op && op->seconds > 0.0) {
            char buf[32];
            std::snprintf(buf, sizeof buf, " in %.1fs", op->seconds);
            summary += buf;
        }
        if (!out_dir.empty()) summary += ": " + out_dir;
        ui::Element& row = add_child(root, "VisualElement", "build-result", "jage-toolbar");
        add_child(row, "Label", "build-result-text", "jage-grow", summary);
        if (const Value* stats = res->find("blocks"); stats && stats->find("summary")) {
            std::string line = stats->find("summary")->as_string();
            bool over = false;
            if (const Value* patch = res->find("patch"); patch && patch->find("download")) {
                line += ", download " + mib(static_cast<std::uint64_t>(patch->find("download")->as_int()));
                over = patch->find("within_budget") && !patch->find("within_budget")->as_bool();
                if (over) line += ", patch over budget";
            }
            add_child(root, "Label", "build-blocks", over ? "jage-console--warning" : "jage-hint", line);
        }
        if (const Value* warnings = res->find("warnings")) for (const auto& warning : warnings->as_array()) {
            const auto& text = warning.as_string();
            if (text.starts_with("forming new blocks because ") || text.starts_with("patch estimate unavailable for "))
                add_child(root, "Label", "", "jage-console--warning", text);
        }
        if (const Value* key = res->find("release_key_file"); key != nullptr && key->type() == core::json::Type::String && !key->as_string().empty())
            add_child(root, "Label", "build-release-key", "jage-hint", "Signed with this project's release key, the file " + key->as_string() + ". Keep a copy of it in a safe place: a game you have given out takes updates from no other key");
        if (!out_dir.empty()) {
            ui::Element& open = add_child(row, "Button", "build-open-output", "", "Show in " + std::string(platform::file_manager_name()));
            open.on_click = [&s, out_dir](ui::Element&) {
                std::string err;
                const RefusalWatch refusals;
                if (start_tool(s, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {out_dir}}, err) == 0 && !refusals.shown(err)) s.log(core::Severity::Warning, "build", err);
            };
        }
    }
    Value args() const { return Value(Object{{"platform", Value(platform_)}, {"storefront", Value(storefront_)}}); }
    // the fields and the device of `platform`: as typed in this panel before, else its last Build & Run of the preferences, its exporter's declared options only
    void restore(const Session& s, const std::string& platform) {
        options_.clear();
        device_.clear();
        device_chosen_ = false;
        test_.reset();
        if (const auto it = parked_.find(platform); it != parked_.end()) {
            options_ = it->second.options;
            device_ = it->second.device;
            device_chosen_ = it->second.chosen;
            test_ = it->second.test;
            return;
        }
        const Value* saved = nullptr;
        if (const Value* all = s.build_and_run.find("platforms"); all != nullptr && all->type() == core::json::Type::Object) saved = all->find(platform);
        if (const Value* p = s.build_and_run.find("platform"); saved == nullptr && p != nullptr && p->type() == core::json::Type::String && p->as_string() == platform) saved = &s.build_and_run;
        if (saved == nullptr || saved->type() != core::json::Type::Object) return;
        if (const Value* d = saved->find("device"); d != nullptr && d->type() == core::json::Type::String) device_ = d->as_string();
        if (const Value* t = saved->find("test_build"); t != nullptr && t->type() == core::json::Type::Bool) test_ = t->as_bool();
        std::string why;
        const build::Exporter* e = build::exporter_for(platform, why);
        const Value* o = saved->find("options");
        if (e == nullptr || o == nullptr || o->type() != core::json::Type::Object) return;
        for (const build::ExporterOption& eo : e->options())
            if (const Value* v = o->find(eo.name); !eo.after_build && v != nullptr && v->type() == core::json::Type::String) options_[std::string(eo.name)] = v->as_string();
    }
    // a game that another build compiles shows its holder after 10 s, not after the whole compile
    Value run_args() const {
        Object options;
        for (const auto& [name, value] : options_) if (!value.empty()) options.emplace_back(name, Value(value));
        Object given{{"platform", Value(platform_)}, {"storefront", Value(storefront_)}, {"lock_wait", Value(10)}, {"options", Value(std::move(options))}};
        if (verify_bake_) given.emplace_back("verify_bake", Value(true));
        if (reblock_) given.emplace_back("reblock", Value(true));
        if (release_) given.emplace_back("release", Value(true));
        else if (test_ || !native_refused_.empty()) given.emplace_back("test_build", Value(is_test()));
        return Value(std::move(given));
    }
    std::string storefront_;
    std::string platform_ = build::host_platform();
    HeldAnswer layout_read_, platforms_read_;
    int layout_turn_ = 0, platforms_turn_ = 0;  // raised where what is shown may no longer be so
    Value platforms_;
    bool local_ = true;
    std::vector<std::string> key_files_;
    std::map<std::string, std::string> options_;
    std::optional<bool> options_open_;  // as the person left the options' box; none before that
    struct Parked {
        std::map<std::string, std::string> options;
        std::string device;
        bool chosen = false;
        std::optional<bool> test;
    };
    std::map<std::string, Parked> parked_;  // the fields of the platforms chosen before in this panel
    std::string action_error_;
    LaterAnswer listing_;  // the answer of a rescan that runs beside the frames
    LaterAnswer starting_;  // of a build that waits until everything is saved
    std::string started_device_, started_missing_;            // its device, and what to say when none was chosen
    std::shared_ptr<std::pair<std::string, bool>> linker_;    // the check of this machine's linker beside the frames, and whether it is over
    std::unique_ptr<DeviceRead> devices_read_;
    Devices devices_;
    std::string shown_device_;  // the id the menu shows now, which Build & Run sends
    bool read_asked_ = false;   // the next list was asked for by a person and may start adb's server
    std::int64_t devices_read_ns_ = 0;  // when the last list arrived; 0: read at the next tick
    std::string device_;
    bool device_chosen_ = false;  // device_ was chosen in this panel's menu
    [[nodiscard]] bool is_test() const { return !native_refused_.empty() || (!release_ && test_.value_or(platform_ == build::host_platform() && !linker_missing_.empty())); }
    bool verify_bake_ = false;
    bool reblock_ = false;
    bool release_ = false;         // Build makes a release build; Build & Run stays a try on this machine or a device
    std::optional<bool> test_;     // the toggle's choice; empty: a test build where this machine has no linker
    std::string linker_missing_;
    bool linker_read_ = false;
    std::uint64_t prefs_project_ = ~std::uint64_t{0};
    std::string mobile_platform_;
    bool mobile_ = false;
    std::string native_refused_;   // why this machine makes no release client of the chosen platform's C# game
    Value sync_result_;
    std::uint64_t op_floor_ = 0;
    std::uint64_t seen_ops_rev_ = 0;
    std::uint64_t seen_op_id_ = 0;
    int seen_op_stage_ = -1;
    std::string seen_op_step_;
    std::string running_;
    std::int64_t running_since_ns_ = 0;
    std::uint64_t seen_op_done_ = 0;
    std::uint64_t seen_op_total_ = 0;
    std::string tbp_folders_;
    bool tbp_folders_open_ = false;
    bool tbp_folders_edited_ = false;
};

}  // namespace

std::unique_ptr<Panel> make_build_panel() { return std::make_unique<BuildPanel>(); }

void link_build_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("app.get", "Application Settings", "Build", "", "what names the built game to the operating system, with every default filled in: name, company, version, bundle identifier, category, copyright, icon, usage reasons, Android package, orientation, kiosk switch", kAppGet, &app_get, true, false, false, None);
JAGE_EDITOR_COMMAND("app.set", "Set Application Setting", "Build", "", "sets one of the application settings in project.json player and saves it", kAppSet, &app_set, true, false, true, None);
JAGE_EDITOR_COMMAND("build.textures_by_path", "Textures by Path", "Build", "", "reads or sets build.textures_by_path (auto, all, none, or folder prefixes below assets/) in project.json and saves it", kTexturesByPath, &build_textures_by_path, true, false, true, None);
JAGE_EDITOR_COMMAND("build.scenes", "Scenes in Build", "Build", "", "the boot scene and the scenes a build ships (project.json documents): sets them when boot or ship is given and saves; returns every scene with its flags", kScenes, &build_scenes, true, false, true, None);
JAGE_EDITOR_COMMAND("build.layout", "Pack Layout", "Build", "", "the pack layout of packs.json for a platform: items and bytes per pack, the validation issues and each pack's delta against the last shipped build", kLayout, &build_layout, true, false, false, None);
JAGE_EDITOR_COMMAND("build.run", "Build Project", "Build", "", "builds the project into builds/<platform> with a subfolder per storefront (jage build)", kRun, &build_run, true, false, false, Runs);
JAGE_EDITOR_COMMAND("build.estimate", "Estimate Patch", "Build", "", "the chunk-delta patch from the last shipped build to the current one, with the budgets", kLayout, &build_estimate, true, false, false, None);
JAGE_EDITOR_COMMAND("build.ship", "Record as Shipped", "Build", "", "records the current build's chunk index as the last shipped one, the baseline of every delta", kShip, &build_ship, true, false, false, None);
JAGE_EDITOR_COMMAND("doctor.run", "Check This Machine", "Build", "", "what this machine needs for the engine, each platform and the project: one finding per check with its fix, runnable ones marked (jage doctor)", kDoctor, &doctor_run, false, false, false, None);
JAGE_EDITOR_COMMAND("doctor.fix", "Run a Doctor Fix", "Build", "", "runs the fix of a runnable finding of doctor.run, then checks again (jage doctor --fix <finding id>); a platform module's fix installs its parts as an operation (jage engine module fix --progress)", kDoctorFix, &doctor_fix, false, false, false, None);
JAGE_EDITOR_COMMAND("export.platforms", "Platforms and Export Packages", "Build", "", "every platform with its export package's state for this user: installed, available, needs-licence, needs-key or not-offered, read from the configured feeds (jage export available)", kPlatforms, &export_platforms, false, false, false, None);
JAGE_EDITOR_COMMAND("export.install", "Install Export Package", "Build", "", "installs a platform's export package from a feed after its index and signature verified (jage export install <platform>)", kInstall, &export_install, false, false, false, None);
JAGE_EDITOR_COMMAND("export.remove", "Remove Export Package", "Build", "", "removes a platform's installed export package (jage export remove <platform>)", kRemove, &export_remove, false, false, false, None);
