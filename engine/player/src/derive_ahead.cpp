#include "jage/player/derive_ahead.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <memory>
#include <set>
#include <span>
#include <thread>

#include "jage/animation/tools.hpp"
#include "jage/assets/impulse_response.hpp"
#include "jage/assets/mesh.hpp"
#include "jage/audio/audio.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_lookup.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/command.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/progress.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/start_shaders.hpp"
#include "jage/player/world_start.hpp"
#include "jage/renderer/impostor.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/sprite_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::player {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct Outcome { bool ran = false, derived = false; std::string failure = {}; };

std::string play_pipeline_file(std::string_view project, const rhi::Device& device) {
    const std::string folder = platform::canonical_path(project);
    if (folder.empty()) return {};
    const std::string key = folder + "|" + std::string(core::version_string()) + "|" + std::string(rhi::backend_name(device.capabilities().backend));
    return platform::join(platform::join(platform::engine_cache_directory(), "loading"), "editor-" + std::to_string(core::fnv1a64(key)) + ".pipelines");
}

// A cache's folder with what its disk has left, "/caches/shaders, 3.2 MiB free on its disk"; a folder that is not there has its parent's disk.
std::string place_text(const std::string& folder) {
    std::uint64_t free = 0;
    std::string at = folder;
    while (!platform::free_disk_bytes(at, free)) {
        std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return folder;
        at = std::move(up);
    }
    char text[48];
    std::snprintf(text, sizeof text, ", %.1f MiB free on its disk", static_cast<double>(free) / (1024.0 * 1024.0));
    return folder + text;
}

// Tells the steps of a start that take a flag about a cancel.
class CancelFlag {
public:
    explicit CancelFlag(const core::Work* work) {
        if (work != nullptr) thread_ = std::thread([this, work] {
            while (!done_.load(std::memory_order_acquire)) {
                if (work->cancelled()) stop.store(true, std::memory_order_release);
                platform::sleep_ns(50'000'000);
            }
        });
    }
    ~CancelFlag() {
        done_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }
    CancelFlag(const CancelFlag&) = delete;
    CancelFlag& operator=(const CancelFlag&) = delete;
    std::atomic<bool> stop{false};

private:
    std::atomic<bool> done_{false};
    std::thread thread_;
};

class Deriver {
public:
    Deriver(const DeriveAheadDesc& desc, DeriveAheadResult& out, scene::Project& project, assets::Database& db, std::string profile)
        : d_(desc), out_(out), project_(project), db_(db), root_(db.root()), profile_(std::move(profile)) {}

    void run() {
        std::vector<std::string> documents;
        for (const scene::DocumentEntry& e : project_.documents()) {
            // play loads the persistent scenes beside a world
            const bool wanted = d_.world.empty() || e.name == d_.world || (e.persistent && e.kind == "scene");
            if (wanted) documents.push_back(e.name);
            if (wanted && e.kind == "world") world(e.name, documents);
        }
        DeriveNeeds needs;
        list_derive_needs({.project = &project_, .db = &db_, .profile = profile_, .whole = d_.world.empty(), .documents = std::move(documents), .work = d_.work}, needs);
        for (DeriveFailure& f : needs.failures) fail(f.kind, std::move(f.asset), std::move(f.reason));
        textures(needs);
        for_each(DeriveKind::Sprite, "Sprites", needs.sprites.size(), [&](std::size_t i) { return needs.sprites[i].path; }, [&](std::size_t i, Outcome& o) { sprite(needs.sprites[i].id, o); });
        meshes(needs);
        impostors(needs);
        motion(DeriveKind::Clip, "Animation clips", needs.clips);
        motion(DeriveKind::PoseDatabase, "Pose databases", needs.poses);
        audio(needs);
        glyphs(needs);
        shaders_only();
    }
    void shaders_only() {
        shaders_of_views();
        if (const std::uint64_t lost = shaders::cache_write_failures() - lost_before_; lost != 0) {
            out_.store_failed = true;
            fail(DeriveKind::Shader, "store", std::to_string(lost) + (lost == 1 ? " program" : " programs") + " could not be stored in " + place_text(shaders::cache_directory()) + ": the next start compiles them again");
        }
        out_.cancelled = stopped();
    }

private:
    [[nodiscard]] bool stopped() const { return d_.work != nullptr && d_.work->cancelled(); }
    DeriveCount& count(DeriveKind k) { return out_.counts[static_cast<std::size_t>(k)]; }
    void step(std::string_view title, std::string_view item, std::size_t done, std::size_t total) const {
        if (d_.work != nullptr) d_.work->step(std::string(title) + ": " + std::string(item), done, total);
    }
    void fail(DeriveKind kind, std::string asset, std::string reason) {
        ++count(kind).failed;
        out_.failures.push_back({kind, std::move(asset), std::move(reason)});
    }
    void land(DeriveKind kind, std::string_view asset, const Outcome& o) {
        if (!o.ran) return;
        if (!o.failure.empty()) fail(kind, std::string(asset), o.failure);
        else if (o.derived) ++count(kind).derived;
        else ++count(kind).present;
    }

    // One after the other: what its own work already spreads over the workers, or counts by the cache's misses.
    void for_each(DeriveKind kind, std::string_view title, std::size_t n, const std::function<std::string(std::size_t)>& name, const std::function<void(std::size_t, Outcome&)>& one) {
        for (std::size_t i = 0; i < n && !stopped(); ++i) {
            const std::string asset = name(i);
            step(title, asset, i, n);
            Outcome o{.ran = true};
            one(i, o);
            land(kind, asset, o);
        }
    }

    // Batches side by side; a cancel lets the begun ones end.
    void batches(std::string_view title, std::size_t n, std::size_t batch, const std::function<std::string(std::size_t)>& name, const std::function<void(std::size_t, std::size_t)>& range) {
        if (n == 0) return;
        std::atomic<std::size_t> begun{0};
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{.name = "derive-ahead", .subsystem = "player", .count = n, .batch = batch, .fn = [&](std::size_t b, std::size_t e) {
            if (stopped()) return;
            step(title, name(b), begun.fetch_add(e - b, std::memory_order_relaxed), n);
            range(b, e);
        }, .signal = &done});
        jobs::wait(done);
    }

    // The packages, index, terrain and plants a start of the world makes; its chunks join the documents.
    void world(const std::string& name, std::vector<std::string>& documents) {
        if (stopped()) return;
        PreparedWorld made;
        std::string error;
        const CancelFlag flag(d_.work);
        const bool ok = prepare_world(WorldStartDesc{.project = &project_, .world = name, .stop = &flag.stop, .work = d_.work}, made, error);
        if (stopped()) return;
        DeriveCount& c = count(DeriveKind::World);
        c.derived += made.pack.baked + made.pack.proxies_packed;
        c.present += made.pack.reused + made.pack.proxies_reused;
        const auto cache = [&](assets::Database* db) {
            if (db == nullptr) return;
            c.derived += static_cast<std::uint32_t>(db->derivations().misses());
            c.present += static_cast<std::uint32_t>(db->derivations().hits());
        };
        cache(made.databases.callers.get());
#if JAGE_PLAYER_TERRAIN
        cache(made.terrain.surface.get());
        cache(made.cells_db.get());
        if (!made.cells_error.empty()) fail(DeriveKind::World, name, "vegetation: " + made.cells_error);
#endif
        for (const streaming::LeftOut& l : made.pack.left_out) {
            // the world keeps such a component as data, and play reads it with the game's code
            if (l.objects != 0) out_.notes.push_back({DeriveKind::World, name, l.text()});
            else fail(DeriveKind::World, name, l.text());
        }
        if (!ok) fail(DeriveKind::World, name, error.empty() ? "does not start" : error);
        if (made.index == nullptr) return;
        for (std::uint32_t u = 0; u < made.index->unit_count(); ++u) {
            const std::string unit = name + "/" + made.index->unit_name(u);
            std::string folder;
            if (project_.scene_path(unit, "chunk.json", folder, error) && platform::exists(folder)) documents.push_back(unit);
        }
    }

    void prederived(DeriveKind kind, const renderer::PrederiveResult& r) {
        DeriveCount& c = count(kind);
        c.derived += r.derived;
        c.present += r.planned - r.missing;
        for (const std::string& e : r.errors) {
            const std::size_t colon = e.find(": ");
            fail(kind, e.substr(0, colon), colon == std::string::npos ? e : e.substr(colon + 2));
        }
    }

    void textures(const DeriveNeeds& needs) {
        const auto run = [&](DeriveKind kind, std::string_view title, const auto& plans, const auto& derive) {
            if (stopped()) return;
            prederived(kind, derive(db_.derivations(), plans, renderer::PrederiveDesc{.go_on = [&](std::size_t begun, std::size_t missing, std::string_view asset) {
                step(title, asset, begun, missing);
                return !stopped();
            }}));
        };
        run(DeriveKind::Texture, "Textures", needs.textures, renderer::prederive_textures);
        run(DeriveKind::TerrainSlice, "Terrain textures", needs.slices, renderer::prederive_terrain_slices);
    }

    void sprite(std::uint64_t page, Outcome& o) {
        const std::uint64_t before = db_.derivations().misses();
        renderer::PreparedSpritePage made;
        std::string error;
        if (!renderer::prepare_sprite_page(db_, page, profile_, made, error)) o.failure = error.empty() ? "its page does not derive" : error;
        o.derived = db_.derivations().misses() != before;
    }

    // A model's file is read once for all its meshes, each primitive under the key a load asks for (assets::load_model_primitives).
    void model_meshes(const DeriveNeeds::ModelMeshes& need, std::string& failure, std::vector<std::string>& names, std::vector<Outcome>& outcomes) {
        assets::AssetRecord rec;
        std::vector<std::uint8_t> bytes;
        assets::Model model;
        if (!db_.ensure_imported(need.model, rec) || rec.intermediate_files.empty() || !platform::read_file(platform::join(rec.intermediate_dir, rec.intermediate_files[0]), bytes) ||
            !assets::deserialize_model(bytes, model)) {
            failure = rec.error.empty() ? "its import does not read" : rec.error;
            return;
        }
        const core::Sha256 hash = core::sha256(bytes);
        std::vector<const assets::MeshPrimitive*> list;
        std::set<std::string> keys;
        const auto want = [&](std::string_view name) {
            const auto it = std::ranges::find_if(model.meshes, [&](const assets::MeshData& d) { return !d.primitives.empty() && (name.empty() || d.name == name); });
            if (it == model.meshes.end()) return;
            for (const assets::MeshPrimitive& p : it->primitives) if (keys.insert(assets::mesh_derivation_key(hash, p.name, {}).hex()).second) list.push_back(&p);
        };
        if (need.first) want({});
        for (const std::string& name : need.meshes) want(name);
        outcomes.resize(list.size());
        for (const assets::MeshPrimitive* p : list) names.push_back(p->name);
        jobs::Counter done;
        jobs::parallel_for(jobs::ParallelForDesc{.name = "derive-ahead", .subsystem = "player", .count = list.size(), .batch = 1, .fn = [&](std::size_t b, std::size_t e) {
            for (std::size_t i = b; i < e; ++i) {
                if (stopped()) return;
                Outcome& o = outcomes[i];
                o.ran = true;
                if (assets::mesh_derived(db_.derivations(), hash, list[i]->name, {})) continue;
                assets::MeshBlob blob;
                std::string error;
                o.derived = assets::derive_mesh(db_.derivations(), *list[i], hash, {}, blob, error);
                if (!o.derived) o.failure = error;
            }
        }, .signal = &done});
        jobs::wait(done);
    }

    void meshes(const DeriveNeeds& needs) {
        if (stopped()) return;
        const std::vector<DeriveNeeds::ModelMeshes>& list = needs.meshes;
        std::vector<std::string> failures(list.size());
        std::vector<std::vector<std::string>> names(list.size());
        std::vector<std::vector<Outcome>> outcomes(list.size());
        // the file, what is read out of it and what comes of that
        const auto held = [&](std::size_t i) {
            platform::FileInfo info;
            return platform::stat(platform::join(root_, "assets/" + list[i].path), info) ? 3 * static_cast<std::uint64_t>(info.size) : 0;
        };
        renderer::LoadRoom room;
        (void)renderer::run_in_room(room, {.name = "derive-ahead", .subsystem = "player", .count = list.size(), .bytes = held,
            .go_on = [&](std::size_t i) { step("Meshes", list[i].path, i, list.size()); return !stopped(); },
            .one = [&](std::size_t i) { model_meshes(list[i], failures[i], names[i], outcomes[i]); }});
        for (std::size_t m = 0; m < list.size(); ++m) {
            if (!failures[m].empty()) fail(DeriveKind::Mesh, list[m].path, failures[m]);
            for (std::size_t i = 0; i < outcomes[m].size(); ++i) land(DeriveKind::Mesh, list[m].path + "#" + names[m][i], outcomes[m][i]);
        }
    }

    void impostors(const DeriveNeeds& needs) {
        const std::string profile = shaders::default_profile();
        const renderer::RenderSettings own = own_settings(profile);
        renderer::ImpostorCaptureDevice device;  // one for the captures of every scene
        std::set<std::string> seen;
        for (std::size_t i = 0; i < needs.impostors.size() && !stopped(); ++i) {
            const DeriveNeeds::Scene& s = needs.impostors[i];
            step("Impostors", s.name, i, needs.impostors.size());
            std::vector<renderer::ProjectImpostor> made;
            std::vector<renderer::ImpostorFailure> failures;
            renderer::ImpostorDerivation how;
            how.failures = &failures;
            how.device = &device;
            how.pace.go_on = [this](double) { return !stopped(); };
            std::string error;
            (void)renderer::derive_project_impostors(project_, db_, s.expanded, own, profile, made, error, how);
            if (!stopped()) for (const renderer::ImpostorFailure& f : failures) fail(DeriveKind::Impostor, s.name + "#" + f.entity, f.reason);
            for (const renderer::ProjectImpostor& p : made)
                if (seen.insert(p.packed_derivation.hex() + p.texture_derivation.hex()).second) land(DeriveKind::Impostor, s.name + "#" + p.name, Outcome{true, p.baked || p.encoded, {}});
        }
    }

    void motion(DeriveKind kind, std::string_view title, const std::vector<DeriveNeeds::Motion>& list) {
        std::vector<Outcome> outcomes(list.size());
        batches(title, list.size(), 8, [&](std::size_t i) { return list[i].path; }, [&](std::size_t b, std::size_t e) {
            std::vector<animation::MotionId> ids;
            for (std::size_t i = b; i < e; ++i) ids.push_back({list[i].id, kind == DeriveKind::PoseDatabase});
            std::string error;
            if (!animation::derive_motion(root_, ids, [&](std::size_t i, bool derived, const std::string& failure) { outcomes[b + i] = Outcome{true, derived, failure}; return !stopped(); }, error))
                for (std::size_t i = b; i < e; ++i) outcomes[i] = Outcome{true, false, error};
        });
        for (std::size_t i = 0; i < list.size(); ++i) land(kind, list[i].path, outcomes[i]);
    }

    void audio(const DeriveNeeds& needs) {
        const audio::ClipPolicy policy = audio::project_engine_desc(root_).clips;
        const std::uint64_t limit = assets::derivation_cache_max_bytes_for_project(root_);
        std::vector<Outcome> outcomes(needs.audio.size());
        batches("Audio", needs.audio.size(), 4, [&](std::size_t i) { return needs.audio[i]; }, [&](std::size_t b, std::size_t e) {
            // a cache of its own, so its misses are this batch's
            assets::DerivationCache cache(platform::join(root_, "cache/derived"), std::string_view(db_.derivations().server_url()), limit);
            for (std::size_t i = b; i < e; ++i) {
                if (stopped()) return;
                const std::string file = db_.checked_file(needs.audio[i]);
                const assets::ManifestEntry* entry = db_.manifest().find_path(needs.audio[i]);
                const Value* settings = entry != nullptr ? &entry->settings : nullptr;
                const std::uint64_t before = cache.misses();
                core::Sha256 key;
                std::string error;
                bool ok = true;
                if (assets::impulse_response_role(settings, needs.audio[i])) {
                    ok = assets::derive_impulse_response_file(cache, file, settings, key, error);
                } else {
                    audio::ClipLoadType load = audio::ClipLoadType::DecompressOnLoad;
                    audio::ClipPolicy clip = policy;
                    ok = settings == nullptr || audio::clip_settings(*settings, clip, load, error);
                    // the other load types play the source itself: nothing to derive, so no item
                    if (ok && load != audio::ClipLoadType::DecompressOnLoad) {
                        if (!audio::check_source_clip(file, error)) outcomes[i] = Outcome{true, false, error};
                        continue;
                    }
                    ok = ok && audio::derive_clip_file(file, clip, cache, key, error);
                }
                outcomes[i] = Outcome{true, cache.misses() != before, ok ? std::string() : error.empty() ? std::string("does not derive") : error};
            }
        });
        for (std::size_t i = 0; i < needs.audio.size(); ++i) land(DeriveKind::Audio, needs.audio[i], outcomes[i]);
    }

    // The glyphs of the localisation tables, the recorded list and the fonts whose whole set the build takes.
    void glyphs(const DeriveNeeds& needs) {
        const std::string library = ui::engine_font_directory();
        std::vector<std::pair<std::string, std::string>> files;  // shown name, path
        for (const ui::DefaultFace& f : ui::default_faces())
            for (const std::string_view name : {f.file, f.bold_file})
                if (const std::string path = platform::join(library, name); !name.empty() && platform::exists(path)) files.emplace_back("fonts/" + std::string(name), path);
        for (const std::string& f : needs.fonts) files.emplace_back(f, db_.checked_file(f));
        ui::ProjectGlyphSets sets(root_, library);
        for (std::size_t i = 0; i < files.size() && !stopped(); ++i) {
            const auto& [name, path] = files[i];
            step("Glyph pages", name, i, files.size());
            std::vector<std::uint8_t> bytes;
            assets::Font font;
            std::string error;
            if (!platform::read_file(path, bytes)) { fail(DeriveKind::GlyphPages, name, "cannot read the file"); continue; }
            if (!font.load(bytes, error)) { fail(DeriveKind::GlyphPages, name, error); continue; }
            if (font.pixel_cell() > 0) continue;  // a pixel face draws its own bitmaps
            const std::uint64_t before = sets.derived();
            assets::GlyphPageSet set;
            const bool ok = sets.set_for(path, font, core::sha256(bytes), set, assets::GlyphPageParams{});
            land(DeriveKind::GlyphPages, name, Outcome{true, sets.derived() != before, ok ? std::string() : std::string("its glyph pages do not derive")});
        }
    }

    // The project's own renderer settings: what its editor and its player draw with before a script changes them.
    [[nodiscard]] renderer::RenderSettings own_settings(std::string_view profile) const {
        renderer::RenderSettings own;
        const Value* chosen = nullptr;
        for (const scene::Profile& p : project_.profiles()) if (p.name == profile) chosen = &p.settings;
        std::vector<std::string> issues;
        renderer::render_settings_from_json(renderer::project_renderer_json(project_.settings(), chosen, profile), own, issues);
        return own;
    }

    // What the views compile as they open and every form the project's materials can draw in, on this machine's device.
    void shaders_of_views() {
        if (stopped() || !shaders::compiler_available() || (!d_.platform.empty() && d_.platform != build::host_platform())) return;
        rhi::DeviceDesc dd;
        dd.name = "jage-derive-ahead";
        const std::unique_ptr<rhi::Device> device = rhi::create_device(dd);
        if (device == nullptr || device->capabilities().backend == rhi::Backend::Null) { fail(DeriveKind::Shader, "views", "this machine has no graphics device to compile for"); return; }
        std::set<std::uint64_t> seen;
        std::size_t done = 0;
        const auto stage = [&](const shaders::CompileRequest& q, const shaders::CompileResult& r) {
            if (r.left_out) return;
            ++done;
            if (!seen.insert(r.key).second) return;
            const std::string name = std::string(platform::file_name(q.source_path)) + " " + q.entry;
            land(DeriveKind::Shader, name, Outcome{true, r.ok && !r.from_cache, r.ok ? std::string() : r.diagnostics.empty() ? std::string("does not compile") : r.diagnostics});
        };
        const shaders::BatchScope warm;
        renderer::Renderer view(*device);
        const std::vector<shaders::CompileRequest> asked = programs_of_views(view, *device);
        const std::vector<shaders::CompileResult> made = shaders::compile_batch(asked, [&](std::size_t ended) {
            step("Shaders of the views", platform::file_name(asked[std::min(ended, asked.size() - 1)].source_path), ended, asked.size());
            return !stopped();
        });
        for (std::size_t i = 0; i < made.size(); ++i) stage(asked[i], made[i]);
        if (stopped()) return;
        std::string error;
        if (!view.init(error)) { fail(DeriveKind::Shader, "views", "the renderer does not start: " + error); return; }
        if (!renderer::bind_material_assets(view, project_, error, {}, {}, d_.shaders_only)) fail(DeriveKind::Shader, "materials", error);
        renderer::ShaderCensus census = renderer::shader_census_from_json(project_.settings());
        renderer::scan_census_content(project_, census);
        // with a list of a Play the driver makes that list alone, below; without one it makes every pipeline of the materials
        const std::vector<std::uint8_t> played = play_pipelines(project_.folder(), *device);
        census.list_only = !played.empty();
        done = 0;
        const renderer::CensusReport report{.stage = stage, .next = [&](std::size_t ended) {
            if (d_.work != nullptr) d_.work->step("Shaders of the materials", done + ended);
            return !stopped();
        }};
        census.report = &report;
        (void)renderer::census_every_scene(view, own_settings(shaders::default_profile()), census);
        if (stopped() || played.empty()) return;
        std::atomic<bool> cancel{false};
        const std::size_t total = rhi::pipeline_list_size(played);
        const std::size_t replayed = rhi::replay_pipelines(*device, played, &cancel, [&](std::size_t count, const auto& make) {
            for (std::size_t i = 0; i < count; ++i) {
                if (stopped()) { cancel.store(true); return; }
                if (d_.work != nullptr) d_.work->step("Programs of Play", i, count);
                make(i);
            }
        });
        core::emit(core::Severity::Info, "player", "made " + std::to_string(replayed) + " of " + std::to_string(total) + " pipelines from the project's Plays");
    }

    const std::uint64_t lost_before_ = shaders::cache_write_failures();
    const DeriveAheadDesc& d_;
    DeriveAheadResult& out_;
    scene::Project& project_;
    assets::Database& db_;
    std::string root_, profile_;
};

// Cancels the newest work once its time is over.
class TimeLimit {
public:
    explicit TimeLimit(unsigned seconds) {
        if (seconds == 0) return;
        thread_ = std::thread([this, end = platform::monotonic_ns() + std::int64_t{seconds} * 1'000'000'000, id = core::running_work().front().id] {
            while (!done_.load(std::memory_order_acquire)) {
                if (platform::monotonic_ns() >= end) { over_.store(core::cancel_work(id), std::memory_order_release); return; }
                platform::sleep_ns(50'000'000);
            }
        });
    }
    ~TimeLimit() {
        done_.store(true, std::memory_order_release);
        if (thread_.joinable()) thread_.join();
    }
    TimeLimit(const TimeLimit&) = delete;
    TimeLimit& operator=(const TimeLimit&) = delete;
    [[nodiscard]] bool over() const noexcept { return over_.load(std::memory_order_acquire); }

private:
    std::atomic<bool> done_{false}, over_{false};
    std::thread thread_;
};

// The texture profile a loose project of `platform` binds with.
bool texture_profile(std::string_view platform, std::string& out, std::string& error) {
    std::string_view family = "desktop";
    if (!platform.empty()) {
        const build::Exporter* e = build::exporter_for(platform, error);
        if (e == nullptr) return false;
        family = e->family();
    }
    out = std::string(renderer::bind_texture_profile({}, family));
    return true;
}

constexpr int kTimeOver = 3;  // the exit code of a run its --max-seconds ended and the next one goes on from

bool whole_number(std::string_view text, unsigned most, unsigned& out) {
    const auto r = std::from_chars(text.data(), text.data() + text.size(), out);
    return r.ec == std::errc{} && r.ptr == text.data() + text.size() && out >= 1 && out <= most;
}

int derive_run(std::span<const std::string_view> args, core::Progress& progress, core::json::Value& result) {
    DeriveAheadDesc desc;
    bool json = false;
    unsigned seconds = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        if (a == "--json") json = true;
        else if (a == "--progress") continue;
        else if (a == "--shaders") desc.shaders_only = true;
        else if ((a == "--threads" || a == "--max-seconds") && i + 1 < args.size()) {
            const bool threads = a == "--threads";
            const unsigned most = threads ? 64u : 604'800u;
            if (!whole_number(args[++i], most, threads ? desc.threads : seconds)) { progress.print("jage assets derive: %s takes a whole number from 1 to %u\n", threads ? "--threads" : "--max-seconds", most); return 2; }
        }
        else if ((a == "--world" || a == "--platform") && i + 1 < args.size()) (a == "--world" ? desc.world : desc.platform) = std::string(args[++i]);
        else if (!a.starts_with("--") && desc.project.empty()) desc.project = std::string(a);
        else { progress.print("jage assets derive: unexpected %s\n", std::string(a).c_str()); return 2; }
    }
    if (desc.project.empty()) { progress.print("usage: jage assets derive <project> [--world <name>] [--platform <name>] [--shaders] [--threads <n>] [--max-seconds <n>] [--json]\n"); return 2; }
    if (desc.shaders_only && !(desc.world.empty() && desc.platform.empty())) { progress.print("jage assets derive: --shaders takes the whole project's materials for this machine, no --world and no --platform\n"); return 2; }
    core::Work work("Deriving " + std::string(platform::file_name(desc.project)), true);
    desc.work = &work;
    const TimeLimit limit(seconds);
    DeriveAheadResult made;
    std::string error;
    if (!derive_ahead(desc, made, error)) { progress.print("%s\n", error.c_str()); return 1; }
    result = derive_ahead_json(desc, made);
    if (json && !progress.on()) {
        std::printf("%s\n", core::json::write(result).c_str());
    } else {
        for (std::size_t k = 0; k < made.counts.size(); ++k) {
            const DeriveCount& c = made.counts[k];
            if (c.derived + c.present + c.failed == 0) continue;
            progress.print("%-16s %6u derived, %6u already there, %4u failed\n", std::string(derive_kind_name(static_cast<DeriveKind>(k))).c_str(), c.derived, c.present, c.failed);
        }
        for (const DeriveFailure& f : made.failures) progress.print("  failed %s %s: %s\n", std::string(derive_kind_name(f.kind)).c_str(), f.asset.c_str(), f.reason.c_str());
        for (const DeriveFailure& n : made.notes) progress.print("  note %s %s: %s\n", std::string(derive_kind_name(n.kind)).c_str(), n.asset.c_str(), n.reason.c_str());
        if (!made.cache_over.empty()) progress.print("%s\n", made.cache_over.c_str());
        const DeriveCount t = made.total();
        progress.print("%s: %u derived, %u already there, %u failed in %.1f s\n", !made.cancelled ? (made.failures.empty() ? "done" : "ended with failures") : limit.over() ? "the time is over" : "cancelled", t.derived, t.present, t.failed, made.seconds);
    }
    if (made.cancelled && limit.over() && !made.store_failed) return kTimeOver;
    return made.failures.empty() && !made.cancelled ? 0 : 1;
}

int cmd_derive(std::span<const std::string_view> args) {
    core::Progress progress(core::Progress::progress_requested(args));
    const core::WorkRecords records(progress);
    core::json::Value result;
    const int code = derive_run(args, progress, result);
    if (!progress.on() || code == 2) return code;
    return code == 0 ? progress.succeed(result) : progress.refuse(progress.last_line(), code, result);
}

}  // namespace

void store_play_pipelines(std::string_view project, rhi::Device& device, std::span<const std::uint8_t> list) {
    device.pipeline_cache_flush();
    const std::string file = play_pipeline_file(project, device);
    if (file.empty() || rhi::pipeline_list_size(list) == 0) return;
    const std::string folder(platform::parent_path(file));
    const platform::EngineRootAccess access(platform::EngineRoot::Loading, folder, platform::EngineFolderOnly{});
    std::vector<std::uint8_t> previous;
    (void)platform::read_file(file, previous);
    const auto combined = rhi::merge_pipeline_lists(previous, list);
    if (combined != previous && (!platform::create_directories(folder) || !platform::write_file(file, combined)))
        core::emit(core::Severity::Warning, "editor", "could not store the pipelines of Play in " + file);
}

std::vector<std::uint8_t> play_pipelines(std::string_view project, const rhi::Device& device) {
    const std::string file = play_pipeline_file(project, device);
    if (file.empty()) return {};
    const platform::EngineRootAccess access(platform::EngineRoot::Loading, platform::parent_path(file), platform::EngineFolderOnly{});
    std::vector<std::uint8_t> list;
    if (!platform::read_file(file, list) || !rhi::is_pipeline_list(list)) return {};
    // the store writes a list in order, so one that does not read back as the same bytes is cut off or damaged
    if (rhi::merge_pipeline_lists(list, {}) != list) return {};
    if (rhi::pipeline_list_size(rhi::supported_pipeline_list(list, device.capabilities())) == 0) return {};
    return list;
}

constinit core::Registry<DeriveViewShaders> derive_view_shaders{"derive view shaders", "player", [](const DeriveViewShaders& v) noexcept { return v.name; }};

std::string_view derive_kind_name(DeriveKind kind) noexcept {
    static constexpr std::string_view kNames[] = {"world", "texture", "terrain-slice", "sprite", "mesh", "impostor", "clip", "pose-database", "audio", "glyph-pages", "shader", "document"};
    static_assert(std::size(kNames) == static_cast<std::size_t>(DeriveKind::Count));
    return kNames[static_cast<std::size_t>(kind)];
}

DeriveCount DeriveAheadResult::total() const noexcept {
    DeriveCount t;
    for (const DeriveCount& c : counts) { t.derived += c.derived; t.present += c.present; t.failed += c.failed; }
    return t;
}

bool derive_ahead(const DeriveAheadDesc& desc, DeriveAheadResult& out, std::string& error) {
    out = DeriveAheadResult{};
    const std::int64_t start = platform::monotonic_ns();
    std::string profile;
    if (!texture_profile(desc.platform, profile, error)) return false;
    scene::Project project;
    if (!project.open(desc.project, error)) return false;
    if (!desc.world.empty())
        if (const scene::DocumentEntry* e = project.document(desc.world); e == nullptr || e->kind != "world") { error = "the project has no world " + desc.world; return false; }
    const shaders::ProjectRootScope root_scope(project.resolved_root());
    const jobs::ScopedStart pool(desc.threads);
    assets::Database db(project.resolved_root());
    if (desc.shaders_only) {
        Deriver(desc, out, project, db, std::move(profile)).shaders_only();
        out.seconds = static_cast<double>(platform::monotonic_ns() - start) * 1e-9;
        return true;
    }
    if (!db.open()) { error = "the project's asset database did not open"; return false; }
    const std::string derived = db.derivations().directory();
    const std::uint64_t lost_before = assets::DerivationCache::lost_entries(derived);
    if (db.derivations().read_only()) { error = "the project's derivation cache cannot be written: " + place_text(db.derivations().directory()); return false; }
    assets::DerivationCache::UseSession use(db.derivations(), "derive|" + desc.world + "|" + profile, false);
    db.set_listing(assets::Listing::Refuse);
    if (error = assets::unlisted_refusal(db); !error.empty()) return false;
    if (desc.work != nullptr) desc.work->step("Importing the project's sources");
    db.scan();
    if (!db.save()) { error = "cannot save the asset manifest or index"; return false; }
    // held until the end, so a full cache drops nothing this run made
    assets::DerivationCache::PinScope hold(db.derivations(), true);
    Deriver(desc, out, project, db, std::move(profile)).run();
    if (assets::DerivationCache::lost_entries(derived) != lost_before) { error = "the project's derivation cache could not be written: " + place_text(derived); return false; }
    std::ranges::stable_sort(out.failures, [](const DeriveFailure& a, const DeriveFailure& b) { return a.kind != b.kind ? a.kind < b.kind : a.asset < b.asset; });
    out.cache_bytes = db.derivations().bytes();
    out.cache_limit = db.derivations().max_bytes();
    if (!out.cancelled) use.started();
    const assets::DerivationCache::UseSession::Use used = use.finish();
    out.cache_used = used.kept_bytes;
    if (used.over()) out.cache_over = assets::DerivationCache::UseSession::over_text(used);
    out.seconds = static_cast<double>(platform::monotonic_ns() - start) * 1e-9;
    return true;
}

core::json::Value derive_ahead_json(const DeriveAheadDesc& desc, const DeriveAheadResult& r) {
    const auto counts = [](const DeriveCount& c) { return Object{{"derived", Value(std::uint64_t{c.derived})}, {"present", Value(std::uint64_t{c.present})}, {"failed", Value(std::uint64_t{c.failed})}}; };
    Object kinds;
    for (std::size_t k = 0; k < r.counts.size(); ++k)
        if (const DeriveCount& c = r.counts[k]; c.derived + c.present + c.failed > 0) kinds.emplace_back(std::string(derive_kind_name(static_cast<DeriveKind>(k))), Value(counts(c)));
    const auto named = [](const std::vector<DeriveFailure>& of) {
        Array out;
        for (const DeriveFailure& f : of) out.emplace_back(Object{{"kind", Value(derive_kind_name(f.kind))}, {"asset", Value(f.asset)}, {"reason", Value(f.reason)}});
        return Value(std::move(out));
    };
    Object v = counts(r.total());
    v.emplace_back("kinds", Value(std::move(kinds)));
    v.emplace_back("failures", named(r.failures));
    v.emplace_back("notes", named(r.notes));
    v.emplace_back("world", Value(desc.world));
    v.emplace_back("platform", Value(desc.platform.empty() ? build::host_platform() : desc.platform));
    v.emplace_back("cancelled", Value(r.cancelled));
    v.emplace_back("seconds", Value(r.seconds));
    v.emplace_back("cache_bytes", Value(r.cache_bytes));
    v.emplace_back("cache_limit_bytes", Value(r.cache_limit));
    v.emplace_back("cache_used_bytes", Value(r.cache_used));
    return Value(std::move(v));
}

JAGE_REGISTER(assets::assets_verb_registry, assets::AssetsVerb{"derive", &cmd_derive});

}  // namespace jage::player
