// A streamed world in the player: client residency, chunk assets on jage-stream-assets and jobs, uploads on the render thread.
#include "jage/core/profile_stream.hpp"
#include "client_streaming.hpp"
#include "client_settings.hpp"
#include "spawn_hold.hpp"
#include "start_ground.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/player/chunk_stand_ins.hpp"
#include "jage/player/stream_arrivals.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/persist/client_content.hpp"
#include "jage/persist/server_events.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/weather/regions.hpp"
#include "jage/weather/weather.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/renderer/streamed_assets.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/thread.hpp"
#include "jage/player/world_start.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/transform.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/sim/sim.hpp"
#include "jage/streaming/client_package.hpp"
#include "jage/streaming/index.hpp"
#include "jage/streaming/pack.hpp"
#include "jage/streaming/residency.hpp"
#include "jage/streaming/streamed_world.hpp"
#if defined(JAGE_PLAYER_RENDER_TWINS)
#include "jage/sequencer/player.hpp"
#endif
#if JAGE_PLAYER_TERRAIN
#include "jage/terrain/streamed.hpp"
#include "jage/vegetation/render.hpp"
#endif

namespace jage::player {

renderer::FrameTime FrameUploads::time(std::int64_t period_ns, std::int64_t elapsed_ns) const {
    renderer::FrameTime t = whole ? renderer::FrameTime{} : renderer::FrameTime::of_frame(period_ns, elapsed_ns);
    t.covered = unbounded || whole;
    return t;
}

FrameUploads frame_uploads(bool screen, bool picture_waits, bool moving) {
    const bool game_cover = scripting::bindings::cover_active(), covered = screen || game_cover;
    return {covered, covered ? !game_cover && !moving : picture_waits};
}
namespace {

constexpr std::string_view kStreamingKeys[] = {"client.world", "client.origin", "client.terrain_layers", "client.terrain_surface_material", "client.terrain_slots", "client.lead_frames",
                                               "client.frame_hz", "client.commits_per_frame", "client.destroys_per_frame", "client.reads_in_flight", "client.memory_mib",
                                               "client.proxy_radius", "client.spawn_hold_seconds", "client.activate_radius", "client.load_radius", "client.linger_s",
                                               "client.interest_radius", "client.interest_hops"};
JAGE_SETTINGS_SECTION("streaming", kStreamingKeys);
constexpr std::string_view kLoadingKeys[] = {"detail"};
JAGE_SETTINGS_SECTION("loading", kLoadingKeys);

std::int64_t rank(std::vector<std::int64_t> v, unsigned percent) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    const std::size_t r = (static_cast<std::size_t>(percent) * v.size() + 99) / 100;
    return v[r == 0 ? 0 : r - 1];
}

constexpr std::int64_t kLeaveSliceNs = 4'000'000;    // a frame's share of taking the chunks out of a world
constexpr std::int64_t kGroundSliceNs = 8'000'000;   // and of bringing the ground of a hold in
constexpr std::uint32_t kSourceGapFrames = 120;      // a joined world's rings stay that long without a source
constexpr std::uint32_t kOwnBodyFrames = 120;        // and the own body holds that long for a source to come after it
constexpr double kSeekSeconds = 10;                  // a presented joined world has that long to get a source or a camera

}  // namespace

struct ClientStreaming::Impl {
    // Reads, packs and derives beside the frames, on its own project instance; the frame thread takes the answer once it ended.
    struct Start {
        std::string folder, world, profile;
        bool built = false;
        double pack_wait_s = 600;
        bool levels_beside = false;
        persist::ClientContent* content = nullptr;
        PreparedWorld prepared;
#if JAGE_PLAYER_TERRAIN
        std::unique_ptr<vegetation::TableStart> plants;  // over `prepared`
        core::Nanoseconds plants_ns = -1;  // when their first slice began
#endif
        std::string error;
        bool ok = false;
        std::atomic<bool> stop{false}, ended{false};
        platform::ThreadHandle thread{};
        core::Work work;

        explicit Start(const std::string& name) : world(name), work("Open " + name) {}
        ~Start() {
            stop.store(true, std::memory_order_release);
            std::optional<core::LoadWait> held;
            if (thread.joinable && !ended.load(std::memory_order_acquire)) held.emplace("the preparation of a world that ends");
            if (thread.joinable) platform::join_thread(thread);
        }
        void run() {
            const jobs::BackgroundScope off_frame;
            scene::Project p;
            ok = p.open(folder, error) && (content == nullptr || content->open(error));
            if (!ok) return;
            const WorldStartDesc desc{.project = &p, .world = world, .profile = profile, .pack = !built, .index_path = built ? persist::world_index_path(folder, world) : std::string(),
                                      .pack_wait_seconds = pack_wait_s, .stop = &stop, .work = &work, .levels_beside = levels_beside};
            ok = prepare_world(desc, prepared, error);
        }
        static void main(void* self) {
            Start& s = *static_cast<Start*>(self);
            platform::set_current_thread_name("jage-world-start");
            s.run();
            s.ended.store(true, std::memory_order_release);
        }
    };
    enum class Phase : std::uint8_t { Preparing, Terrain, Vegetation, FarTiles, Rings, Running };
    Phase phase = Phase::Preparing;
    bool waits = false;                      // LatePolicy::Wait: a run compared by frame number
    std::unique_ptr<persist::ClientContent> content;  // before `starting`, whose thread reads it until it is joined
    std::unique_ptr<Start> starting;
    scene::Project* project_ = nullptr;
    std::string profile_name_;
    std::uint64_t own_tick = 0;              // this stream's own tick when nothing waits; else how far its holds took it ahead of the caller's
    std::int64_t rings_ns = 0;
    bool asks = false, anyway = false, said = false;  // set_asks; it was told to start; a long hold named its chunks
    std::uint32_t hold_frames = 0;
    StartGroundClock ground_clock;
    StreamStart start_state;
    std::vector<std::uint32_t> let_go;       // units under a source missing when the start went on anyway: nothing waits for them
    bool swap_due = false, holds = true, late_ground = false, waits_for_ground = false;
    std::atomic<std::uint32_t> undrawn{0};   // ticks since a frame drew, whose render thread uploads
    std::int64_t hold_ns = 0;
    std::unique_ptr<streaming::WorldIndex> index_held = std::make_unique<streaming::WorldIndex>();
    streaming::WorldIndex* index_ = index_held.get();
    streaming::ResidencyProfile profile;
    std::unique_ptr<renderer::StreamedAssets> assets;
#if JAGE_PLAYER_TERRAIN
    std::unique_ptr<terrain::StreamedTerrain> terrain;  // the world's terrain when it has terrain.jagefar
    std::unique_ptr<assets::Database> vegetation_db;
    std::unique_ptr<vegetation::VegetationRenderer> vegetation;  // the world's cells when its scene.json names a table
#endif
    std::uint64_t upload_peak = 0;
    renderer::Renderer* renderer = nullptr;
    std::function<void()> gate;
    bool built = false;
    std::vector<std::string> paths;          // per unit, the package's file
    std::vector<core::Sha256> hashes;        // per unit, a project run's check of what it reads
    std::vector<std::uint64_t> sizes, proxy_sizes;  // per unit, the index's lengths: a file of another length is not read
    std::vector<std::string> proxy_paths;    // per chunk, its proxy package's file, empty without one
    std::vector<core::Sha256> proxy_hashes;
    std::vector<std::string> keys;           // per chunk, its far-field set's key "chunk:<name>"
    std::int64_t hlod_sum = 0;
    std::uint64_t hlod_frames = 0;
    StreamingReport rep;
    std::unique_ptr<ecs::Query> sources;
    std::vector<std::uint32_t> body_chunks;  // under what the always loaded document lets fall
    std::vector<std::uint32_t> cells;        // per source, the chunk it stood in
    std::vector<std::int64_t> commit_ns;     // the latest 4096 activation frames' commit, a ring
    std::size_t commit_at = 0;
    std::uint32_t ring_hops = 0;             // the interest's door hops when the world has doors
    std::uint64_t ring_seen = 0;             // the sources' entities and activate radii the last ring check saw
    std::int64_t idle_sum = 0;
    bool first = true;
    persist::ContentRelease answered{};
    std::string index_path;
    sim::Simulation* steps = nullptr;
    sim::SystemId follow = sim::kNoSystem;
    persist::ZoneRefusalCode refusal{};
    std::string refusal_text;
    std::int64_t read_delay_ns = 0;          // the slow reader after the spawn hold
    bool follows_models = false, watches_project = false;
    double pack_wait_s = 600;                // for another process's pack of the world
    double hold_run_s = 0;                   // --spawn-hold; 0: the project's or the default
    double hold_limit_s = kSpawnHoldDefaultSeconds;
    // the world the chunks stand in, which follows the presented one (manual 26, "Which world is streamed"); null between two worlds
    ecs::World* streamed = nullptr;
    std::uint64_t world_id = 0;
    std::uint64_t home_id = 0;               // the host's own world, where the start was
#if JAGE_PLAYER_TERRAIN
    std::shared_ptr<const weather::CloudGround> clouds_land;  // the terrain under the clouds of every world the chunks stand in
#endif
    std::vector<streaming::LayerState> home_layers;  // its layer states while the chunks are elsewhere
    std::uint64_t last_tick = 0;
    bool leaving = false;                    // the chunks go out of `streamed` in slices
    bool holding = false;                    // the ground of the new place is not in yet
    bool body_waits = false;                 // with `holding`: one stands there, so the host's steps or the own body's prediction stand
    bool waits_for_source = false;           // the own body stands where no ring reaches yet
    bool loading = false;                    // the first rings of the new place are not in yet: Application.WorldLoading
    bool anew = false;                       // since a change of world or a jump that holds, not a cut of the camera
    std::int64_t hold_began = 0;
    bool holds_steps = false;                // of these the host's own simulation
    bool walked_to = false;                  // the hold is one of ordinary movement: ground read too late
    bool changing = false;                   // the chunks go to another world, whose ground is not in yet
    bool change_asks = false;                // set_change_asks
    std::vector<std::uint32_t> gone_without; // units a hold ended without: no body on its way to them holds again
    std::uint32_t ring_total = 0;            // activations those rings asked for
    std::int64_t load_began = 0, load_frame_max = 0;
    std::uint32_t load_frames = 0;
    StartGroundClock ring_clock;
    std::unique_ptr<ecs::Query> owned;       // a joined world's own bodies
    std::uint32_t own_let_go = streaming::kNoChunk;  // a unit under the own body no ring came for
    std::vector<std::uint32_t> sources_stood, own_stood;  // the chunks of the sources and of the own bodies a step ago
    struct Placed { ecs::Entity body; std::uint32_t chunk = 0, frames = 0; bool walked = false; };
    std::vector<Placed> placed, placed_now;  // what can fall and its chunk a step ago, in the order of the walk
    std::vector<Placed> landed;              // of them, what came from afar to a chunk whose ground is not in
    bool bodies_seen = false;
    std::uint64_t pictures = 0, ground_picture = 0;  // drawn so far, and as the ground of the first step came in
    std::int64_t ground_in_ns = 0;                   // since when it is in; 0: not yet
    std::uint32_t unseen_frames = 0;
    bool picture_lacks = false;
    std::unique_ptr<ecs::Query> motors, rigid;  // the host's world's
    std::vector<std::uint32_t> ring_units;   // what the first rings asked for, taken as their ground is in
    bool rings_listed = false;
    std::uint32_t ring_left = 0;
    std::uint32_t gap = 0;                   // frames a joined world has no source
    streaming::StreamingSource lent_values;  // the project's rings, for a camera without a source of its own
    ecs::Entity lent{};                      // the camera of `streamed` that carries them
    bool lends = false;                      // `streamed` has no source of the game's
    std::uint64_t seek_id = 0;               // a presented world without a source and a camera, since when, given up
    std::int64_t seek_began = 0;
    bool seek_over = false;
    struct ZoneFollow { std::shared_ptr<Impl*> owner; replication::Session* session = nullptr; persist::ContentRelease answered{}; };
    std::shared_ptr<Impl*> self = std::make_shared<Impl*>(this);
    std::vector<std::uint64_t> followed;     // sessions whose zone's releases are read
    ChunkStandIns stand_ins;                 // the always-loaded objects that stand in for a chunk
    StreamArrivals arrivals;                 // what the reflection probes wait for
    std::uint64_t stage_world = 0;
    streaming::Residency residency;          // last: its I/O thread reads the members above, so it stops before they go

    void follow_zone(replication::ClientReplication& c, persist::ContentRelease& was_answered) {
        persist::answer_releases(c, *content, was_answered);
        persist::ZoneRefusalCode code{};
        std::string text;
        if (!persist::zone_refusal(c, code, text)) return;
        refusal = code;
        refusal_text = text;
        core::emit(core::Severity::Warning, "player", "the server refused this client (" + std::string(persist::zone_refusal_name(code)) + "): " + text);
    }

    // Every joined world's zone announces its content releases in that world: they are read in its steps, streamed or not.
    void follow_sessions() {
        if (!content) return;
        for (replication::Session* s : replication::sessions()) {
            if (s == nullptr || s->client() == nullptr || std::find(followed.begin(), followed.end(), s->id()) != followed.end()) continue;
            followed.push_back(s->id());
            auto f = std::make_shared<ZoneFollow>(ZoneFollow{self, s, {}});
            sim::System d = sim::declared("persist.client.release");
            d.main = [](ecs::World&, const sim::Tick&, void* user) {
                auto& z = *static_cast<ZoneFollow*>(user);
                if (Impl* m = *z.owner; m != nullptr && m->content && z.session->client() != nullptr) m->follow_zone(*z.session->client(), z.answered);
            };
            d.user = f.get();
            (void)s->simulation().add(d);
            s->attach(std::move(f));
        }
    }

    ~Impl() { close(); }

    void close() {
        if (closing) return;
        closing = true;
        streaming::forget_streamed_world(home_id);
        if (told_id != home_id) streaming::forget_streamed_world(told_id);
        streaming::tell_joined_streamed_world({}, {});
        *self = nullptr;
        for (replication::Session* s : replication::sessions()) if (s != nullptr && s->client() != nullptr) s->client()->hold_prediction(false);
        if (starting) starting->stop.store(true, std::memory_order_release);
        leave_stage();
#if JAGE_PLAYER_TERRAIN
        vegetation.reset();
        if (terrain) terrain->close();
#endif
        if (streamed != nullptr) take_lent_back(*streamed);  // the next stream of this world lends its own
        residency.close();
        if (assets) assets->close();
        drop_queries();
        if (steps != nullptr && follow != sim::kNoSystem) (void)steps->remove(follow);
        if (content && persist::active_client_content() == content.get()) persist::set_active_client_content(nullptr);
    }
    [[nodiscard]] bool closed() const {
        if (starting && starting->thread.joinable && !starting->ended.load(std::memory_order_acquire)) return false;
#if JAGE_PLAYER_TERRAIN
        if (starting && starting->plants != nullptr && !starting->plants->laid_out()) return false;
        if (terrain && !terrain->closed()) return false;
#endif
        return residency.closed() && (!assets || assets->closed());
    }
    bool closing = false;
    void drop_queries() {
        sources.reset();
        owned.reset();
        motors.reset();
        rigid.reset();
    }
    void leave_stage() {
#if defined(JAGE_PLAYER_RENDER_TWINS)
        if (stage_world != 0) if (auto* stage = sequencer::Stage::find(stage_world)) stage->bind_residency(nullptr);
#endif
        stage_world = 0;
    }
    void enter_stage([[maybe_unused]] ecs::World& w) {
#if defined(JAGE_PLAYER_RENDER_TWINS)
        stage_world = w.id();
        sequencer::Stage::of(w).bind_residency(&residency);
#endif
    }

    static bool sized(const std::string& path, std::uint64_t stored, std::string& error) {
        platform::FileInfo info;
        if (!platform::stat(path, info)) { error = "cannot read " + path; return false; }
        if (info.size != stored) { error = path + " holds " + std::to_string(info.size) + " bytes, the index names " + std::to_string(stored); return false; }
        return true;
    }
    static bool read(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
        const Impl& m = *static_cast<const Impl*>(context);
        if (chunk >= m.paths.size() || m.paths[chunk].empty()) { error = "no package for chunk " + std::to_string(chunk); return false; }
        if ((!m.built && !sized(m.paths[chunk], m.sizes[chunk], error)) || !platform::read_file(m.paths[chunk], out)) { if (error.empty()) error = "cannot read " + m.paths[chunk]; return false; }
        if (!m.built && !(core::sha256(out) == m.hashes[chunk])) { error = m.paths[chunk] + " changed since its pack"; return false; }
        return true;
    }
    static bool read_proxy(void* context, std::uint32_t chunk, std::vector<std::uint8_t>& out, std::string& error) {
        const Impl& m = *static_cast<const Impl*>(context);
        if (chunk >= m.proxy_paths.size() || m.proxy_paths[chunk].empty()) { error = "no proxy package for chunk " + std::to_string(chunk); return false; }
        if ((!m.built && !sized(m.proxy_paths[chunk], m.proxy_sizes[chunk], error)) || !platform::read_file(m.proxy_paths[chunk], out)) { if (error.empty()) error = "cannot read " + m.proxy_paths[chunk]; return false; }
        if (!m.built && !(core::sha256(out) == m.proxy_hashes[chunk])) { error = m.proxy_paths[chunk] + " changed since its pack"; return false; }
        return true;
    }
    static void proxies(void* c, std::uint32_t chunk, std::vector<std::uint8_t>& package, const streaming::ProxyPackage& view) {
        Impl& m = *static_cast<Impl*>(c);
        std::vector<std::span<const std::uint8_t>> cells;
        for (std::size_t i = 1; i < view.files.size(); ++i) cells.push_back(view.files[i].bytes);
        const std::span<const std::uint8_t> index = view.files.front().bytes;
        m.assets->want_proxies(chunk, m.keys[chunk], std::move(package), index, std::move(cells));
    }
    static bool proxies_ready(void* c, std::uint32_t chunk) { return static_cast<Impl*>(c)->assets->proxies_ready(chunk); }
    static void hurry_proxies(void* c, std::uint32_t chunk) {
        Impl& m = *static_cast<Impl*>(c);
        if (m.gate) m.gate();
        m.assets->finish_proxies(chunk);
    }
    static void drop_proxies(void* c, std::uint32_t chunk) { static_cast<Impl*>(c)->assets->drop_proxies(chunk); }
    static void sources_drawn(void* c, std::uint32_t chunk, bool drawn) {
        Impl& m = *static_cast<Impl*>(c);
        m.renderer->set_streamed_hlod_sources(m.keys[chunk], drawn);
        m.stand_ins.switched(chunk, drawn);
        m.arrivals.switched(chunk, drawn);
    }
    static void prefer(void* c, std::uint32_t chunk) { static_cast<Impl*>(c)->assets->prefer(chunk); }
    static void want_members(void* c, std::uint32_t chunk, std::span<const std::uint64_t> ids, std::span<const streaming::ClientMember> members) {
        Impl& m = *static_cast<Impl*>(c);
        if (!m.renderer->coarse_loading()) { want(c, chunk, ids); return; }
        auto groups = std::make_shared<renderer::LoadGroups>();
        if (m.streamed) {
            const auto cameras = renderer::cameras_in_render_order(*m.streamed);
            if (!cameras.empty() && !cameras.back().camera.target_texture.id) {
                const auto& camera = cameras.back();
                const auto& p = camera.world.m;
                m.grid.update(*m.streamed);
                const auto at = m.grid.from_local({p[12], p[13], p[14]});
                groups->view = {at.x, at.y, at.z, static_cast<double>(camera.camera.fov),
                                camera.camera.orthographic ? static_cast<double>(camera.camera.ortho_size) : 0.0, true};
            }
        }
        for (const auto& member : members) {
            auto& row = groups->groups[std::to_string(member.group)];
            row.count = member.levels;
            row.x = static_cast<double>(member.x); row.y = static_cast<double>(member.y); row.z = static_cast<double>(member.z); row.diameter = static_cast<double>(member.size);
            row.levels[member.level].push_back({member.mesh, member.material, {}});
        }
        m.assets->want(chunk, ids, std::move(groups));
        if (m.project_ && !ids.empty()) audio::prewarm_assets(m.project_->folder(), ids);
    }
    static void want(void* c, std::uint32_t chunk, std::span<const std::uint64_t> ids) {
        Impl& m = *static_cast<Impl*>(c);
        m.assets->want(chunk, ids);
        if (m.project_ != nullptr && !ids.empty()) audio::prewarm_assets(m.project_->folder(), ids);
    }
#if JAGE_PLAYER_TERRAIN
    static void terrain_view(void* c, std::uint32_t chunk, const streaming::ClientTerrain& view) {
        Impl& m = *static_cast<Impl*>(c);
        const streaming::ChunkRecord& r = m.index_->record(chunk % m.index_->chunk_count());
        if (m.terrain) m.terrain->want(chunk, r.x, r.z, view);
    }
    static void vegetation_view(void* c, std::uint32_t chunk, const streaming::ClientVegetation& view) {
        Impl& m = *static_cast<Impl*>(c);
        if (!m.vegetation) return;
        const streaming::ChunkRecord& r = m.index_->record(chunk % m.index_->chunk_count());
        std::string error;
        if (!m.vegetation->admit(r.x, r.z, view.stream, error)) core::emit(core::Severity::Warning, "player", "vegetation: chunk (" + std::to_string(r.x) + ", " + std::to_string(r.z) + "): " + error);
    }
    static bool ready(void* c, std::uint32_t chunk) { Impl& m = *static_cast<Impl*>(c); return m.assets->ready(chunk) && (!m.terrain || m.terrain->ready(chunk)); }
    static void renew(void* c, std::uint32_t chunk) {
        Impl& m = *static_cast<Impl*>(c);
        m.assets->release(chunk);
        if (m.terrain) m.terrain->renew(chunk);
    }
    static void release(void* c, std::uint32_t chunk) {
        Impl& m = *static_cast<Impl*>(c);
        m.assets->release(chunk);
        if (m.terrain) m.terrain->release(chunk);
        if (m.terrain && chunk >= m.index_->unit_count()) m.terrain->drop_renewed(chunk - m.index_->unit_count());
        if (chunk >= m.index_->unit_count()) return;
        const std::uint32_t ground = streaming::ground_chunk(chunk, m.index_->chunk_count());
        if (m.vegetation && ground != streaming::kNoChunk) { const streaming::ChunkRecord& r = m.index_->record(ground); m.vegetation->evict(r.x, r.z); }
    }
    static void hurry(void* c, std::uint32_t chunk) {
        Impl& m = *static_cast<Impl*>(c);
        if (m.gate) m.gate();
        m.assets->finish(chunk);
        if (m.terrain) m.terrain->finish(chunk);
    }
#else
    static bool ready(void* c, std::uint32_t chunk) { return static_cast<Impl*>(c)->assets->ready(chunk); }
    static void release(void* c, std::uint32_t chunk) { static_cast<Impl*>(c)->assets->release(chunk); }
    static void hurry(void* c, std::uint32_t chunk) {
        Impl& m = *static_cast<Impl*>(c);
        if (m.gate) m.gate();
        m.assets->finish(chunk);
    }
#endif
    // the render thread's upload step: the chunk assets and proxies, then the terrain tiles in the time they leave
    void upload_step(const renderer::FrameTime& time) {
        [[maybe_unused]] const std::int64_t until = time.until();
        assets->upload(time);
        std::uint64_t spent = assets->counters().frame_bytes;
#if JAGE_PLAYER_TERRAIN
        if (terrain) {
            terrain->upload(until);
            spent += terrain->counters().frame_bytes;
        }
#endif
        upload_peak = std::max(upload_peak, spent);
    }
#if JAGE_PLAYER_TERRAIN
    // the world's vegetation table (scene.json's vegetation block) over the near terrain; a world without one pays nothing
    // Its objects come in slices of frames; false without an error: the next frame goes on.
    bool start_vegetation(Start& start, std::string& error) {
        constexpr std::int64_t kSliceNs = 4'000'000;
        PreparedWorld& p = start.prepared;
        if (!p.cells_error.empty()) { error = "vegetation: " + p.cells_error; return false; }
        if (!terrain || !p.cells.table_present) return true;
        if (start.plants_ns < 0) start.plants_ns = core::now();
        stage_vegetation(start);
        if (!start.plants->run(waits ? 0 : kSliceNs, error)) {
            if (!error.empty()) error = "vegetation: " + error;
            return false;
        }
        vegetation::TableBake bake = start.plants->take();
        start.plants.reset();
        vegetation = vegetation::VegetationRenderer::create(*renderer, terrain->near_terrain(), p.cells.grid, std::move(p.cells.table), std::move(bake), error);
        if (!vegetation) { error = "vegetation: " + error; return false; }
        core::profile_point(core::TraceKind::Step, "Start vegetation", "Vegetation", 0, start.plants_ns);
        return true;
    }
    // Lays the plants' arrays out on a job, beside the terrain's.
    void stage_vegetation(Start& start) {
        PreparedWorld& p = start.prepared;
        if (start.plants != nullptr || !p.cells_error.empty() || !p.cells.table_present) return;
        vegetation_db = std::move(p.cells_db);
        start.plants = std::make_unique<vegetation::TableStart>(*renderer, *vegetation_db, p.cells.table, p.cells_table);
    }
    std::int32_t widest_load_radius() {
        std::int32_t load_radius = lent_values.load_radius;  // another world's camera may carry the project's rings later
        for (ecs::ChunkView& v : sources->chunks()) {
            const auto src = v.get_read<streaming::StreamingSource>();
            for (std::uint32_t r = 0; r < v.count; ++r) load_radius = std::max(load_radius, src[r].load_radius);
        }
        return load_radius;
    }
    bool start_terrain(const scene::Project& project, std::string_view profile_name, PreparedWorldTerrain&& prepared, std::string& error) {
        WorldTerrain out;
        core::ProfileStep terrain_step("Terrain layers and ground", "Terrain");
        if (!start_world_terrain(*renderer, project, profile_name, std::move(prepared), widest_load_radius(), profile.margin, out, error)) return false;
        terrain = std::move(out.terrain);
        rep.terrain = terrain != nullptr;
        rep.terrain_slots = out.slots;
        return true;
    }
#endif

    // A source added after the start is held to the start's ring rule: one that breaks it is an error naming it.
    void check_ring() {
        if (!(rep.interest_radius > 0)) return;
        // a source replaced or its radius changed checks again, not only a change of their count
        const std::uint64_t seen = streaming::sources_key(*sources);
        if (seen == ring_seen) return;
        ring_seen = seen;
        for (ecs::ChunkView& v : sources->chunks()) {
            const auto src = v.get_read<streaming::StreamingSource>();
            const auto ids = v.entities();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                std::string error;
                if (!streaming::client_ring_covers_interest(src[r].activate_radius, index_->grid().cell, rep.interest_radius, ring_hops, error))
                    core::emit(core::Severity::Error, "player", "streaming source of entity " + std::to_string(ids[r].index) + ": " + error);
            }
        }
    }

    bool expired_now(SpawnHoldClock& watch, std::int64_t now, std::int64_t began, const renderer::StreamedAssetCounters& ac, std::string& error) {
        const bool expired = watch.step(now, ac.derivations_started + ac.derivations_ended, ac.derivation_work, ac.derivations_running);
        rep.spawn_hold_derivation_ns = watch.progress_ns();
        if (!expired) return false;
        char text[320];
        const unsigned long long chunks = static_cast<unsigned long long>(residency.pending_loads()) + residency.pending_proxies() + ac.proxy_in_flight;
        std::snprintf(text, sizeof text, "the streamed world's first rings did not load within the spawn hold of %g s (waited %.2f s, %.2f s of it derivation progress): %llu chunk and far-field loads and %llu assets pending, %s",
                      hold_limit_s, static_cast<double>(now - began) * 1e-9, static_cast<double>(watch.progress_ns()) * 1e-9, chunks, static_cast<unsigned long long>(ac.in_flight),
                      ac.derivations_running != 0 ? "a derivation running without progress" : "no derivation running");
        error = text;
        return true;
    }

    void note_commit(std::int64_t ns) {
        ++rep.commits;
        if (commit_ns.size() < 4096) commit_ns.push_back(ns); else commit_ns[commit_at++ % 4096] = ns;
        rep.commit_max_ns = std::max(rep.commit_max_ns, ns);
    }

    // A run that waits: the first requests' lead passes here, before the first step, in the order their ticks give. Later chunks keep theirs.
    [[nodiscard]] bool activate_rings(ecs::World& world, std::uint64_t tick, std::string& error) {
        JAGE_PROFILE_ZONE("stream.activate_rings", "player");
        const std::uint64_t last = tick + profile.lead_ticks + index_->unit_count() + 1;
        for (std::uint64_t at = tick; at < last && !residency.settled(); ++own_tick) {
            residency.update(world, ++at);
            const std::uint64_t before = residency.counters().activations;
            const std::int64_t c0 = platform::thread_cpu_ns();
            residency.commit(world, at);
            if (broken(error)) return false;
            if (residency.counters().activations != before) note_commit(platform::thread_cpu_ns() - c0);
        }
        return true;
    }

    // The next part of the start while the frames go on; true once the rings may be asked for.
    [[nodiscard]] bool open_step(ecs::World& world, std::string& error) {
        if (!waits && !starting->ended.load(std::memory_order_acquire)) return false;
        if (gate) gate();  // the steps make the renderer's objects and the streamer the render thread uploads from
        if (!waits && !renderer->device().takes_work()) return false;
        switch (phase) {
            case Phase::Preparing:
                if (!starting->ok) { error = starting->error; return false; }
                if (!take_start(world, error)) return false;
#if JAGE_PLAYER_TERRAIN
                if (!waits && starting->prepared.terrain.present) {
                    stage_world_terrain(*renderer, *project_, profile_name_, starting->prepared.terrain, widest_load_radius(), profile.margin);
                    stage_vegetation(*starting);
                }
#endif
                phase = Phase::Terrain;
                return waits;
#if JAGE_PLAYER_TERRAIN
            case Phase::Terrain:
                // this step runs again until the terrain is staged: the land is there the first time alone
                if (starting->prepared.terrain.clouds_land) weather::set_cloud_ground(world, clouds_land = std::move(starting->prepared.terrain.clouds_land));
                if (!waits && !step_world_terrain(*renderer, starting->prepared.terrain)) return false;
                phase = Phase::Vegetation;
                return start_terrain(*project_, profile_name_, std::move(starting->prepared.terrain), error) && waits;
            case Phase::Vegetation:
                if (!start_vegetation(*starting, error)) return false;
                phase = Phase::FarTiles;
                return waits;
            case Phase::FarTiles: {
                constexpr std::size_t kFarTilesPerFrame = 4;
                if (terrain && !terrain->add_far(waits ? ~std::size_t{0} : kFarTilesPerFrame, error)) return false;
                if (terrain && terrain->far_pending() != 0) return false;
                break;
            }
#else
            case Phase::Terrain:
            case Phase::Vegetation:
            case Phase::FarTiles: break;
#endif
            case Phase::Rings:
            case Phase::Running: return true;
        }
        if (!attach(world, error)) return false;
        starting.reset();
        renderer::StreamedAssets::start_read_hold();
        rings_ns = platform::monotonic_ns();
        phase = Phase::Rings;
        return true;
    }
    [[nodiscard]] bool take_start(ecs::World& world, std::string& error);
    [[nodiscard]] bool attach(ecs::World& world, std::string& error);

    // One frame of the hold: what is bound activates now, nearest to a source first, until the slice is over or nothing more is there.
    void ground_slice(ecs::World& world) {
        if (hold_frames == 0) own_tick += profile.lead_ticks;  // the lead spreads activations over a running game's frames
        if (gate) gate();
        const std::int64_t began = platform::monotonic_ns();  // the wait for the render thread takes nothing from the slice
        const auto uploaded = [&] {
            std::uint64_t bytes = assets->counters().upload_bytes;
#if JAGE_PLAYER_TERRAIN
            if (terrain) bytes += terrain->counters().upload_bytes;
#endif
            return bytes;
        };
        bool moved = false;
        do {
            const std::uint64_t before = uploaded();
            upload_step({.covered = true});
            residency.update(world, ++own_tick);
            moved = residency.commit_ground(world, own_tick) || residency.commit_ready(world, own_tick) || uploaded() != before;
        } while (moved && platform::monotonic_ns() - began < kGroundSliceNs);
    }

    [[nodiscard]] std::uint64_t moves() const {
        const streaming::ResidencyCounters& rc = residency.counters();
        const renderer::StreamedAssetCounters ac = assets->counters();
        return rc.reads + rc.loads + rc.activations + ac.prepared + ac.bound + ac.failed + ac.upload_bytes + ac.derivation_work + ac.derivations_started + ac.derivations_ended;
    }

    // True once the ground of the first step, or of a new place, is in, or it goes on without it (manual 26, "The ground of the first step"). An
    // error at the start for ground that cannot come: its chunk failed, or nobody can say start_anyway and nothing moved for the limit.
    [[nodiscard]] bool ground_step(ecs::World& world, std::string& error) {
        ++hold_frames;
        std::optional<schema::Vec3> pose;
        if (const std::optional<scripting::bindings::StartPose> at = scripting::bindings::start_pose(); at && !anew) pose = at->position;
        std::vector<std::uint32_t> bodies = body_chunks;
        std::uint32_t adrift = streaming::kNoChunk;  // under the own body, and no ring asked for it: its camera follows within some frames
        each_own_body(world, [&](ecs::Entity, const schema::Vec3&, std::uint32_t chunk) {
            bodies.push_back(chunk);
            if (adrift == streaming::kNoChunk) adrift = missing_unit(chunk, own_let_go);
        });
        for (const Placed& p : landed) bodies.push_back(p.chunk);  // moved again while it held
        const StartGround ground = start_ground(world, residency, *index_, *sources, bodies, pose);
        const std::int64_t now = platform::monotonic_ns();
        const double idle_s = ground_clock.idle_seconds(now, moves());
        const bool still = idle_s >= (asks ? kStartGroundIdleSeconds : std::min(kStartGroundIdleSeconds, hold_limit_s));
        if (adrift != streaming::kNoChunk && hold_frames > kOwnBodyFrames) own_let_go = std::exchange(adrift, streaming::kNoChunk);
        waits_for_source = adrift != streaming::kNoChunk;
        const bool stays = !anew || (changing && change_asks && !waits);  // over ground that never comes, until start_anyway
        if (!anew) {
            ring_units = ground.picture;
            ring_left = static_cast<std::uint32_t>(ring_units.size());
            ring_total = std::max(ring_total, ring_left);
            rep.spawn_hold_limit_s = hold_limit_s;
            rep.spawn_hold_ns = now - rings_ns;
        }
        if (!anew || changing) {
            start_state.active = ground.active;
            start_state.needed = ground.needed;
            start_state.missing = still && stays ? start_ground_names(ground.own, *index_) : std::string();
        }
        const double waited_s = static_cast<double>(now - (anew ? hold_began : rings_ns)) * 1e-9;
        const std::string missing = start_ground_text(ground, residency, *index_);
        if (!anew && ground.state() == GroundState::Failed) { error = missing; return false; }
        if (!anew && !asks && !ground.own.empty() && idle_s >= hold_limit_s) {
            char text[160];
            std::snprintf(text, sizeof text, "the ground under the start did not load within the spawn hold of %g s without progress (waited %.2f s): chunk ", hold_limit_s, waited_s);
            error = text + start_ground_names(ground.own, *index_);
            return false;
        }
        if (!anyway && (waits_for_source || (ground.state() == GroundState::Waiting && (!still || (stays && !ground.own.empty()))))) {
            if (waited_s >= kStartGroundSaysSeconds && !std::exchange(said, true))
                core::emit(core::Severity::Info, "player", "streamed world " + rep.world + ": " + (anew ? "what stands there" : "the first step") + " waits for the ground of " + (missing.empty() ? "the own body" : missing));
            return false;
        }
        start_state.missing.clear();
        changing = false;
        let_go = ground.own;
        gone_without = ground.own;
        gone_without.insert(gone_without.end(), ground.around.begin(), ground.around.end());
        char text[160];
        std::snprintf(text, sizeof text, "%u of %u chunks around the %s after %.3f s and %u frames, %u chunks still load", ground.active, ground.needed, anew ? "new place" : "start", waited_s, hold_frames,
                      residency.pending_loads());
        core::emit(missing.empty() ? core::Severity::Info : core::Severity::Warning, "player",
                   "streamed world " + rep.world + ": " + text + (missing.empty() ? std::string() : "; the game " + std::string(anew ? "goes on" : "starts") + " without the ground of " + missing));
        return true;
    }

    // The ground is in the world: true once a picture drawn since then lacks nothing. Where nobody draws or makes shaders beside the
    // frames there is nothing to wait for.
    [[nodiscard]] bool ground_shown() {
        constexpr std::uint32_t kUnseenFrames = 10;
        constexpr std::int64_t kLongestNs = 120'000'000'000;  // a frame that asks for new pipelines without end
        const std::int64_t now = platform::monotonic_ns();
        if (ground_in_ns == 0) {
            ground_in_ns = now;
            ground_picture = pictures;
        }
        if (waits || anyway || pictures == 0 || now - ground_in_ns > kLongestNs) return true;
        if (pictures == ground_picture) return ++unseen_frames > kUnseenFrames;
        return !picture_lacks;
    }

    // The character or dynamic body that carries `e`: what falls or walks when its chunk's ground is not there.
    [[nodiscard]] static ecs::Entity body_of(ecs::World& world, ecs::Entity e) {
        for (int hops = 0; hops < 64 && e.valid() && world.alive(e); ++hops, e = ecs::parent_of(world, e)) {
            if (world.has<physics::CharacterMotor>(e)) return e;
            if (const physics::RigidBody* b = world.get_read<physics::RigidBody>(e); b != nullptr && b->motion == physics::MotionType::Dynamic) return e;
        }
        return {};
    }
    [[nodiscard]] static bool carries_body(ecs::World& world, ecs::Entity e) { return body_of(world, e).valid(); }
    [[nodiscard]] static schema::Vec3 velocity_of(ecs::World& world, ecs::Entity body) {
        if (const physics::CharacterMotor* m = world.get_read<physics::CharacterMotor>(body)) return m->velocity;
        const physics::RigidBody* b = world.get_read<physics::RigidBody>(body);
        return b != nullptr ? b->linear_velocity : schema::Vec3{};
    }

    // The first rings are in once nothing they asked for is left, or nothing moves any more.
    void look_at_rings() {
        if (!holding && !std::exchange(rings_listed, true)) {  // a fast source asks for new ones all the time: they are not the first rings
            ring_units.clear();
            for (std::uint32_t u = 0; u < index_->unit_count(); ++u) if (residency.requested(u)) ring_units.push_back(u);
        }
        if (rings_listed) std::erase_if(ring_units, [&](std::uint32_t u) { return !residency.requested(u); });
        ring_left = rings_listed ? static_cast<std::uint32_t>(ring_units.size()) : residency.pending_activations();
        ring_total = std::max(ring_total, ring_left);
        if (holding || (ring_left != 0 && !ring_clock.stuck(platform::monotonic_ns(), moves()))) return;
        loading = false;
        const std::int64_t took = platform::monotonic_ns() - load_began;
        rep.load_ns = took;
        rep.load_frames = load_frames;
        if (anew) {
            char text[160];
            std::snprintf(text, sizeof text, "the rings are in after %.3f s and %u frames, the longest %.1f ms of them here", static_cast<double>(took) * 1e-9, load_frames, static_cast<double>(load_frame_max) * 1e-6);
            core::emit(core::Severity::Info, "player", "streamed world " + rep.world + ": " + text);
        }
    }

    // ---- which world the chunks stand in ----

    [[nodiscard]] static bool joined(const ecs::World& w) { return replication::client_of(w) != nullptr; }
    [[nodiscard]] static ecs::QueryDesc source_rows() { return ecs::QueryDesc{.all = {ecs::type_id<streaming::StreamingSource>(), ecs::type_id<scene::LocalToWorld>()}}; }
    [[nodiscard]] static bool has_source(ecs::World& w) { return ecs::Query(w, source_rows()).entity_count() != 0; }
    [[nodiscard]] static bool has_camera(ecs::World& w) { return !renderer::cameras_in_render_order(w).empty(); }

    // The host's own world and every joined one; another world only when it brings a source, so a preview leaves the chunks where they are.
    [[nodiscard]] bool follows(ecs::World& w) const { return w.id() == home_id || w.id() == world_id || joined(w) || has_source(w); }

    // Whether a joined world without a source and a camera will get none: its connection ended, or it had its time.
    [[nodiscard]] bool given_up(ecs::World& w) const {
        const replication::ClientReplication* c = replication::client_of(w);
        if (c == nullptr) return true;
        const replication::NetConnection* link = w.alive(c->connection()) ? w.get_read<replication::NetConnection>(c->connection()) : nullptr;
        return (link != nullptr && link->state == replication::NetLinkState::Disconnected) || (seek_id == w.id() && seek_over);
    }

    // Ordinary movement came to ground that is not in.
    [[nodiscard]] bool ground_late() const { return !waits && (late_ground || (holding && walked_to)); }
    // Application.WorldLoading of the presented world at this moment, on the frame thread.
    [[nodiscard]] bool loading_now(ecs::World* shown) {
        if (shown == nullptr || !follows(*shown)) return false;
        if (streamed == nullptr || leaving || world_id != shown->id()) return has_source(*shown) || has_camera(*shown) || !given_up(*shown);
        return phase != Phase::Running || loading || ground_late() || away(*streamed).unit != streaming::kNoChunk;
    }
    [[nodiscard]] float rings_share() const {
        if (!loading && phase == Phase::Running) return 1;
        return streamed == nullptr || leaving || ring_total == 0 ? 0.0f : 1.0f - static_cast<float>(std::min(ring_left, ring_total)) / static_cast<float>(ring_total);
    }

    // What was moved since its last step, by itself or with its parent, stands where the Transforms say already.
    [[nodiscard]] static schema::Vec3 place_of(ecs::World& w, ecs::Entity e, const scene::LocalToWorld& composed) {
        if (ecs::parent_of(w, e).valid()) return scene::LocalToWorld{scene::world_matrix(w, e)}.position();
        if (const scene::Transform* t = w.get_read<scene::Transform>(e)) return t->position;
        return composed.position();
    }
    // The chunk of a place a Transform names: the grid keeps the authored frame wherever a floating origin went.
    mutable scene::GridFrame grid;
    [[nodiscard]] std::uint32_t chunk_at(const ecs::World& w, const schema::Vec3& p) const {
        grid.update(w);
        const schema::Vec3d at = grid.from_local(p);
        return index_->locate(at.x, at.y, at.z);
    }

    // A unit of the chunk that belongs there and is neither in, nor asked for, nor read; `but` counts as there.
    [[nodiscard]] std::uint32_t missing_unit(std::uint32_t chunk, std::uint32_t but) const {
        for (std::uint32_t u = chunk; chunk != streaming::kNoChunk && u < index_->unit_count(); u += index_->chunk_count())
            if (u != but && residency.can_activate(u) && !residency.failed(u) && !residency.activated(u) && !residency.requested(u) && residency.state(u) != streaming::ChunkState::Loaded) return u;
        return streaming::kNoChunk;
    }

    template <typename Fn>
    void each_own_body(ecs::World& w, Fn&& fn) {
        if (!owned) return;
        for (ecs::ChunkView& v : owned->chunks()) {
            const auto at = v.get_read<scene::LocalToWorld>();
            for (std::uint32_t r = 0; r < v.count; ++r) {
                const ecs::Entity e = v.entities()[r];
                if (!v.matches(r) || !carries_body(w, e)) continue;
                const schema::Vec3 p = place_of(w, e, at[r]);
                if (const std::uint32_t c = chunk_at(w, p); c != streaming::kNoChunk) fn(e, p, c);
            }
        }
    }

    [[nodiscard]] bool next_to(std::uint32_t a, std::uint32_t b) const {
        if (a == streaming::kNoChunk || b == streaming::kNoChunk || index_->is_graph(a) || index_->is_graph(b)) return false;
        const streaming::ChunkRecord &p = index_->record(a), &q = index_->record(b);
        return std::abs(int{p.x} - int{q.x}) <= 1 && std::abs(int{p.z} - int{q.z}) <= 1;
    }
    // Whether `chunk` is one of these or next to one: walked to, or the same place under another body.
    [[nodiscard]] bool reached_from(const std::vector<std::uint32_t>& chunks, std::uint32_t chunk) const {
        return std::any_of(chunks.begin(), chunks.end(), [&](std::uint32_t c) { return c == chunk || next_to(c, chunk); });
    }

    // What came from afar: a source, or the own body of a joined world, in a chunk nobody walked to and nothing is in yet. A layer that turns
    // on moves nobody.
    struct Jump { std::uint32_t unit = streaming::kNoChunk; bool carried = false; };  // carried: a body stands there
    template <typename Fn>
    void each_source(ecs::World& w, Fn&& fn) {
        for (ecs::ChunkView& v : sources->chunks()) {
            const auto src = v.get_read<streaming::StreamingSource>();
            const auto at = v.get_read<scene::LocalToWorld>();
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.matches(r) && src[r].target == streaming::SourceTarget::Activated) fn(v.entities()[r], src[r].ground, chunk_at(w, place_of(w, v.entities()[r], at[r])));
        }
    }
    // A source that says so, or one on a character or a dynamic body, needs the ground of its chunk.
    [[nodiscard]] static bool needs_ground(ecs::World& w, ecs::Entity e, streaming::SourceGround ground) {
        return ground == streaming::SourceGround::Always || (ground == streaming::SourceGround::Body && carries_body(w, e));
    }
    [[nodiscard]] static bool has(const std::vector<std::uint32_t>& list, std::uint32_t c) { return std::find(list.begin(), list.end(), c) != list.end(); }
    [[nodiscard]] Jump away(ecs::World& w) {
        Jump found;
        each_source(w, [&](ecs::Entity e, streaming::SourceGround ground, std::uint32_t chunk) {
            if (found.unit != streaming::kNoChunk || reached_from(sources_stood, chunk)) return;
            if (const std::uint32_t u = missing_unit(chunk, streaming::kNoChunk); u != streaming::kNoChunk && !has(let_go, u)) found = {u, needs_ground(w, e, ground)};
        });
        each_own_body(w, [&](ecs::Entity, const schema::Vec3&, std::uint32_t chunk) {
            if (reached_from(own_stood, chunk)) return;
            if (const std::uint32_t u = missing_unit(chunk, own_let_go); u != streaming::kNoChunk) found = {u, true};
        });
        return found;
    }
    // Between two bodies or two sources the last places stay.
    void note_places(ecs::World& w) {
        std::vector<std::uint32_t> s, o;
        each_source(w, [&](ecs::Entity, streaming::SourceGround, std::uint32_t chunk) { s.push_back(chunk); });
        each_own_body(w, [&](ecs::Entity, const schema::Vec3&, std::uint32_t chunk) { o.push_back(chunk); });
        if (!s.empty()) sources_stood = std::move(s);
        if (!o.empty()) own_stood = std::move(o);
    }

    // The characters and dynamic bodies the ground has to hold: all of the host's world, the own ones of a joined one.
    template <typename Fn>
    void each_body(ecs::World& w, Fn&& fn) {
        if (owned) return each_own_body(w, [&](ecs::Entity e, const schema::Vec3& at, std::uint32_t) { fn(e, at, true); });
        if (w.id() != home_id) return;
        if (!motors) {
            const ecs::TypeId motor = ecs::type_id<physics::CharacterMotor>(), body = ecs::type_id<physics::RigidBody>(), at = ecs::type_id<scene::LocalToWorld>();
            motors = std::make_unique<ecs::Query>(w, ecs::QueryDesc{.all = {motor, at}});
            rigid = std::make_unique<ecs::Query>(w, ecs::QueryDesc{.all = {body, at}, .none = {motor}});
        }
        for (ecs::ChunkView& v : motors->chunks()) {
            const auto at = v.get_read<scene::LocalToWorld>();
            for (std::uint32_t r = 0; r < v.count; ++r) if (v.matches(r)) fn(v.entities()[r], place_of(w, v.entities()[r], at[r]), true);
        }
        for (ecs::ChunkView& v : rigid->chunks()) {
            const auto at = v.get_read<scene::LocalToWorld>();
            const auto body = v.get_read<physics::RigidBody>();
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (v.matches(r) && body[r].motion == physics::MotionType::Dynamic) fn(v.entities()[r], place_of(w, v.entities()[r], at[r]), false);
        }
    }

    // A run compared by frame number looks at the activations, whose ticks do not depend on the reads.
    [[nodiscard]] bool ground_in(std::uint32_t unit) const { return waits ? residency.activated(unit) : residency.ground_in(unit); }
    // Whether the colliders of a unit that belongs there are not in the world, asked for or not.
    [[nodiscard]] bool without_ground(std::uint32_t chunk) const {
        for (std::uint32_t u = chunk; chunk != streaming::kNoChunk && u < index_->unit_count(); u += index_->chunk_count())
            if (residency.can_activate(u) && !residency.failed(u) && !ground_in(u) && !has(let_go, u) && u != own_let_go) return true;
        return false;
    }
    // Whether some of them are on their way.
    [[nodiscard]] bool ground_comes(std::uint32_t chunk) const {
        for (std::uint32_t u = chunk; chunk != streaming::kNoChunk && u < index_->unit_count(); u += index_->chunk_count())
            if (residency.requested(u) && !residency.failed(u) && !ground_in(u) && !has(let_go, u) && !has(gone_without, u) && u != own_let_go) return true;
        return false;
    }
    // The chunk a body enters before the ground is looked at again: its speed over the longest time one frame steps.
    [[nodiscard]] std::uint32_t chunk_ahead(ecs::World& w, ecs::Entity e, const schema::Vec3& at) const {
        const ecs::Entity body = body_of(w, e);
        if (!body.valid()) return streaming::kNoChunk;
        const schema::Vec3 v = velocity_of(w, body);
        const auto s = static_cast<float>(static_cast<double>(sim::Pacing{}.max_frame_ns) * 1e-9);
        return chunk_at(w, {at.x + v.x * s, at.y + v.y * s, at.z + v.z * s});
    }
    // Where every body stands now, and in `landed` the chunks they need: come from afar, walked to, or walked to before the next look. True when
    // one came from afar, or a character is new, where the ground is not in.
    bool note_bodies(ecs::World& w) {
        placed_now.clear();
        bool fell = false;
        std::size_t next = 0;
        std::erase_if(gone_without, [&](std::uint32_t u) { return !residency.requested(u) || ground_in(u); });
        const bool walks = !waits && residency.pending_activations() != 0;
        std::vector<ecs::Entity> aloft;  // bodies whose source says that it needs no ground
        if (walks) each_source(w, [&](ecs::Entity e, streaming::SourceGround ground, std::uint32_t) { if (ground == streaming::SourceGround::Never) aloft.push_back(body_of(w, e)); });
        const auto needs = [&](ecs::Entity e, std::uint32_t chunk, bool walked) {
            if (std::none_of(landed.begin(), landed.end(), [&](const Placed& p) { return p.body == e && p.chunk == chunk; })) landed.push_back({e, chunk, 0, walked});
        };
        each_body(w, [&](ecs::Entity e, const schema::Vec3& at, bool character) {
            const std::uint32_t chunk = chunk_at(w, at);
            placed_now.push_back({e, chunk, 0});
            if (!bodies_seen || first) return;
            std::size_t i = next;
            if (i >= placed.size() || placed[i].body != e) i = static_cast<std::size_t>(std::find_if(placed.begin(), placed.end(), [&](const Placed& p) { return p.body == e; }) - placed.begin());
            if (i < placed.size()) {
                next = i + 1;
                const bool stays = placed[i].chunk == chunk;
                if (!stays) std::erase_if(landed, [&](const Placed& p) { return p.body == e; });
                if (stays || next_to(placed[i].chunk, chunk)) {
                    if (!walks || std::find(aloft.begin(), aloft.end(), body_of(w, e)) != aloft.end()) return;
                    if (!stays && without_ground(chunk)) needs(e, chunk, true);
                    if (const std::uint32_t ahead = chunk_ahead(w, e, at); ahead != chunk && ground_comes(ahead)) needs(e, ahead, true);
                    return;
                }
            } else if (const scene::SceneOwner* o = w.get_read<scene::SceneOwner>(e); !character || reached_from(own_stood, chunk) || (o != nullptr && o->scene >= scene::kChunkOwnerBase)) {
                return;
            }
            if (!without_ground(chunk)) return;
            needs(e, chunk, false);
            fell = true;
        });
        placed.swap(placed_now);
        bodies_seen = true;
        return fell;
    }
    // Whether the ground of one that landed is on its way. No ring may ever ask for it: its camera has some frames to follow.
    [[nodiscard]] bool ground_owed(ecs::World& w) {
        bool owed = false;
        std::erase_if(landed, [&](Placed& p) {
            if (!w.alive(p.body) || !without_ground(p.chunk)) return true;
            const bool comes = ground_comes(p.chunk);
            owed = owed || comes;
            return !comes && ++p.frames > kOwnBodyFrames;
        });
        return owed;
    }
    // Read already, it goes in before the step: true while it is still owed after `kGroundSliceNs`, or not read yet.
    [[nodiscard]] bool settle_ground(ecs::World& w, std::uint64_t tick) {
        const std::int64_t began = platform::monotonic_ns();
        const auto owed = [&] { return std::any_of(landed.begin(), landed.end(), [&](const Placed& p) { return ground_comes(p.chunk); }); };
        while (!waits && platform::monotonic_ns() - began < kGroundSliceNs && residency.commit_ground(w, tick))
            if (!owed()) return false;
        return owed();
    }

    // The ground of a new place comes in first. `stands`: a body waits there, so the host's simulation holds, or a joined world's prediction.
    void hold_ground(ecs::World& w, bool stands, std::vector<std::uint32_t> under) {
        anew = holding = true;
        body_waits = stands;
        holds_steps = stands && w.id() == home_id && !joined(w);
        anyway = said = waits_for_source = walked_to = changing = false;
        start_state.missing.clear();
        let_go.clear();
        landed.clear();
        own_let_go = streaming::kNoChunk;
        hold_frames = 0;
        hold_began = platform::monotonic_ns();
        ground_clock = {};
        body_chunks = std::move(under);
    }
    void begin_rings() {
        loading = true;
        rings_listed = false;
        load_frames = ring_total = ring_left = 0;
        load_frame_max = 0;
        load_began = platform::monotonic_ns();
        ring_clock = {};
    }
    void begin_hold(ecs::World& w, bool stands) {
        begin_rings();
        hold_ground(w, stands, chunks_under_bodies(w, *index_));
    }

    // A jump inside the world, a passage or a teleport: the rings around the new place come in as at a start.
    void take_jump(ecs::World& w, const Jump& jump) {
        const bool stands = jump.carried || !landed.empty();
        ++rep.jumps;
        if (waits && !stands && !joined(w)) {  // a cut of the camera alone: its rings come in at the clock's pace
            begin_rings();
            anew = false;
            return;
        }
        begin_hold(w, stands);
    }

    // Before the update: who came where since the last step. What moved is composed, so the rings of this update are around it.
    void look_for_jump(ecs::World& w) {
        const Jump jump = phase != Phase::Running || holding ? Jump{} : away(w);
        const bool fell = note_bodies(w);
        note_places(w);
        if (jump.unit == streaming::kNoChunk && !fell) return;
        scene::TransformSystem transforms;
        (void)transforms.update(w);
        if (jump.unit != streaming::kNoChunk) take_jump(w, jump);
    }

    // The last camera carries the project's rings where a world has no source; true once it has one.
    bool lend_source(ecs::World& w) {
        if (has_source(w)) return true;
        const std::vector<renderer::CameraEntry> cameras = renderer::cameras_in_render_order(w);
        if (cameras.empty() || !w.set(cameras.back().entity, lent_values)) return false;
        lent = cameras.back().entity;
        return lends = true;
    }
    void take_lent_back(ecs::World& w) {
        const ecs::Entity e = std::exchange(lent, {});
        const streaming::StreamingSource* s = e.valid() && w.alive(e) ? w.get_read<streaming::StreamingSource>(e) : nullptr;
        // other values are the game's own by now
        if (s != nullptr && std::memcmp(s, &lent_values, sizeof lent_values) == 0) w.remove(e, ecs::type_id<streaming::StreamingSource>());
    }

    // The lent source moves to the camera drawn last and goes once the game has its own. A joined world's body goes and the next one comes
    // between two connections: without a source the rings stay for a while, then follow the camera.
    void mind_sources(ecs::World& w) {
        if (lent.valid()) {
            if (sources->entity_count() > 1) {
                take_lent_back(w);
                lends = false;
            } else if (const std::vector<renderer::CameraEntry> cameras = renderer::cameras_in_render_order(w); !cameras.empty() && cameras.back().entity != lent) {
                take_lent_back(w);
            }
        }
        bool keep = false;
        if (sources->entity_count() != 0) gap = 0;
        else if (joined(w) || lends) keep = ++gap <= kSourceGapFrames;
        if (gap != 0 && (lends || !keep) && lend_source(w)) {
            gap = 0;
            keep = false;
        }
        residency.keep_sources(keep);
    }

    // Nothing of the world is read after this; `gone`: nor written, it was destroyed or is being destroyed.
    // Scenes.Streamed's GroundReady (manual 41, "The world a game stands in"); a joined world is told its own here.
    void tell_ground() {
        const std::uint64_t at = streamed != nullptr && !leaving ? world_id : 0;
        const bool in = at != 0 && phase == Phase::Running && !holding && !late_ground;
        if (at == told_id && in == told_ground) return;
        if (at != told_id && told_id == home_id) streaming::tell_streamed_ground(home_id, false);
        else if (at != told_id) streaming::forget_streamed_world(told_id);
        if (at != 0 && at != home_id) streaming::tell_streamed_world(at, world_name, world_folder);
        streaming::tell_streamed_ground(at, in);
        told_id = at;
        told_ground = in;
    }
    std::uint64_t told_id = 0;
    bool told_ground = false;

    void end_world(bool gone) {
        if (gone) residency.drop_world(last_tick);
        streamed = nullptr;
        world_id = 0;
        leaving = lends = false;
        lent = {};
        drop_queries();
        leave_stage();
    }

    // The chunks stand in `next`. False: they are on their way, one slice a frame, or `next` has nothing to stream around yet.
    bool stand_in_world(ecs::World& next, std::uint64_t tick, std::string& error) {
        if (streamed != nullptr && world_id == next.id() && !leaving) return true;
        if (!anew || !loading || seek_id != next.id()) {
            anew = true;
            begin_rings();
            seek_id = next.id();
            seek_began = load_began;
            seek_over = false;
        }
        holding = body_waits = changing = true;
        holds_steps = next.id() == home_id && !joined(next);
        if (phase != Phase::Running) run();
        if (streamed != nullptr) {
            if (!leaving) {
                leaving = true;
                take_lent_back(*streamed);
                if (world_id == home_id) {
                    home_layers.clear();
                    for (std::uint32_t l = 0; l < residency.layer_count(); ++l) home_layers.push_back(residency.layer_state(l));
                }
            }
            if (!residency.leave(tick, waits ? std::numeric_limits<std::int64_t>::max() : kLeaveSliceNs)) return false;
            end_world(false);
        }
        if (lend_source(next)) {
            if (!residency.enter(next, tick, error)) return false;
            enter_world(next);
            return true;
        }
        if (joined(next) && !seek_over && static_cast<double>(platform::monotonic_ns() - seek_began) * 1e-9 < kSeekSeconds) return false;
        if (!std::exchange(seek_over, true) && joined(next))
            core::emit(core::Severity::Warning, "player", "streamed world " + rep.world + ": the presented joined world has neither a StreamingSource nor a camera, so no chunk streams in it");
        holding = body_waits = holds_steps = changing = false;
        return false;
    }

    void enter_world(ecs::World& next) {
        ++rep.world_changes;
        streamed = &next;
        world_id = next.id();
        scene::TransformSystem transforms;
        (void)transforms.update(next);
        sources = std::make_unique<ecs::Query>(next, source_rows());
        if (joined(next))
            owned = std::make_unique<ecs::Query>(next, ecs::QueryDesc{.all = {ecs::type_id<replication::NetOwnedLocally>(), ecs::type_id<scene::LocalToWorld>()}, .none = {ecs::type_id<replication::NetStandIn>()}});
        stand_ins.start(*renderer, *index_);
        arrivals.start(*index_);
        enter_stage(next);
        renderer->set_occlusion_graph(next, renderer::world_index_occlusion_graph(*index_));
#if JAGE_PLAYER_TERRAIN
        if (clouds_land) weather::set_cloud_ground(next, clouds_land);
#endif
        cells.clear();
        ring_seen = 0;
        gap = 0;
        seek_over = bodies_seen = false;
        sources_stood.clear();
        own_stood.clear();
        for (std::uint32_t l = 0; l < residency.layer_count(); ++l)
            (void)residency.set_layer_state(l, next.id() == home_id && l < home_layers.size() ? home_layers[l] : streaming::LayerState::Activated);
        const std::int64_t began = load_began;
        const std::uint32_t frames = load_frames;
        begin_hold(next, true);
        changing = true;
        load_began = began;
        load_frames = frames;
    }

    // A frame that may not end before the ground is in: every read and binding first, then the activations nearest first, so runs repeat.
    [[nodiscard]] bool finish_rings(ecs::World& w, std::uint64_t tick, std::string& error) {
        const StreamingReport start = rep;
        const bool in = spawn_hold(w, tick, error);
        rep.spawn_hold_ns = start.spawn_hold_ns;
        rep.spawn_hold_limit_s = start.spawn_hold_limit_s;
        rep.spawn_hold_derivation_ns = start.spawn_hold_derivation_ns;
        if (!in) return false;
        while (loading || holding) {
            ++own_tick;
            residency.update(w, ++tick);
            while (residency.commit_ready(w, tick)) {}
            if (broken(error)) return false;
            if (holding) holding = !ground_step(w, error);
            if (waits_for_source) return true;  // its camera moves in the frames to come
            if (loading) look_at_rings();
            if ((loading || holding) && residency.pending_loads() != 0) platform::sleep_ns(200'000);
        }
        return true;
    }

    // A joined world predicts on its own chunks: where they are not in, the own body stands where the server has it. Nothing streams in one
    // that got neither a source nor a camera in its time, so nothing is waited for there.
    void hold_predictions(ecs::World& home) {
        const bool late = streamed == nullptr || leaving || (holding && body_waits) || (!waits && (phase != Phase::Running || late_ground));
        const auto tell = [&](replication::ClientReplication& c, std::uint64_t id) { c.hold_prediction(!(seek_over && seek_id == id) && (late || id != world_id)); };
        if (replication::ClientReplication* c = replication::client_of(home)) tell(*c, home.id());
        for (replication::Session* s : replication::sessions()) if (s != nullptr && s->client() != nullptr) tell(*s->client(), s->world().id());
    }
    // And the host's own simulation, whose clock is no server's.
    void hold_steps(ecs::World& home) {
        holds = !joined(home) && (phase != Phase::Running ? !waits : (holding && holds_steps) || (late_ground && world_id == home_id));
    }

    // The first step runs on its ground; what is drawn around it still comes in, and a loading screen of the game's own waits for that.
    void run_on_ground() {
        run();
        loading = rings_listed = true;
        load_frames = rep.load_frames;
        ring_clock = {};
    }
    // The start is over: the first step, or another world takes the chunks.
    void run() {
        phase = Phase::Running;
        first = false;
        rep.load_ns = platform::monotonic_ns() - load_began;
        rep.load_frames = static_cast<decltype(rep.load_frames)>(rep.loading_frames);
        residency.set_read_delay_ns(read_delay_ns);
    }

    // Ground of an ordinary movement that was read too late.
    void say_late(ecs::World& world, std::uint32_t chunk, std::int32_t radius, const char* under) {
        ++rep.ground_holds;
        core::emit(core::Severity::Warning, "player", std::string("the ground under ") + under + " is late: chunk " + index_->unit_name(chunk) + " is still read, load radius " + std::to_string(radius) + " cells; " +
                                                          (joined(world) ? "prediction holds until it is in" : "the simulation holds until it is in") + ". A larger load radius reads it earlier (manual 41)");
    }
    [[nodiscard]] std::int32_t widest_load_radius() const {
        std::int32_t radius = 0;
        for (ecs::ChunkView& v : sources->chunks()) for (const streaming::StreamingSource& s : v.get_read<streaming::StreamingSource>()) radius = std::max(radius, s.load_radius);
        return radius;
    }

    // The ground under every source that needs it: late holds the simulation, or a connected client's prediction, and is reported, for a
    // hold in ordinary movement means that the load ring is too small.
    void watch_ground(ecs::World& world) {
        std::uint32_t late = streaming::kNoChunk;
        std::int32_t radius = 0;
        if (!holding && residency.counters().pending != 0)
            for (ecs::ChunkView& v : sources->chunks()) {
                const auto src = v.get_read<streaming::StreamingSource>();
                const auto ltw = v.get_read<scene::LocalToWorld>();
                const auto ids = v.entities();
                for (std::uint32_t r = 0; r < v.count && late == streaming::kNoChunk; ++r) {
                    if (src[r].ground == streaming::SourceGround::Never) continue;
                    const std::uint32_t c = chunk_at(world, ltw[r].position());
                    if (c == streaming::kNoChunk || !residency.due(c) || residency.ground_in(c)) continue;  // a swapped chunk's block stays until the new one
                    if (std::find(let_go.begin(), let_go.end(), c) != let_go.end()) continue;
                    if (!needs_ground(world, ids[r], src[r].ground)) continue;
                    late = c;
                    radius = src[r].load_radius;
                }
            }
        const std::int64_t now = platform::monotonic_ns();
        const bool was = late_ground;
        late_ground = late != streaming::kNoChunk;
        if (late_ground && !was) {
            hold_ns = now;
            say_late(world, late, radius, "a streaming source");
        }
        if (was) rep.ground_hold_ns += now - std::exchange(hold_ns, now);
    }

    // The start's rings read, decoded and bound; the limit skips time in which a derivation works (manual 26, "The spawn hold").
    [[nodiscard]] bool spawn_hold(ecs::World& world, std::uint64_t tick, std::string& error) {
        core::ProfileStep wait_step("Wait for the world around the start", "Streaming");
        JAGE_PROFILE_ZONE("stream.spawn_hold", "player");
        const core::LoadWait held("a streamed world's first rings");
        const std::int64_t t0 = platform::monotonic_ns();
        rep.spawn_hold_limit_s = hold_limit_s;
        if (gate) gate();
        renderer::StreamedAssets::start_read_hold();
        const renderer::StreamedAssetCounters a0 = assets->counters();
        SpawnHoldClock clock(hold_limit_s, t0, a0.derivations_started + a0.derivations_ended, a0.derivation_work);
        std::array<std::uint64_t, 4> stepped{a0.derivation_work, a0.derivations_started + a0.derivations_ended, ~0ull, ~0ull};
        std::int64_t stepped_at = t0;
        while (residency.pending_loads() != 0 || residency.pending_assets() != 0 || residency.pending_proxies() != 0 || assets->counters().proxy_in_flight != 0) {
            upload_step({.covered = true});
            residency.update(world, tick);
            if (broken(error)) break;
            const std::int64_t now = platform::monotonic_ns();
            const renderer::StreamedAssetCounters ac = assets->counters();
            // a watched run's step while the hold moves (manual 04, "Watched runs"), one a second at most
            const std::array<std::uint64_t, 4> moved{ac.derivation_work, ac.derivations_started + ac.derivations_ended, residency.pending_loads() + residency.pending_proxies(), residency.pending_assets()};
            if (platform::progress_steps_on() && moved != stepped && now - stepped_at >= 1'000'000'000) {
                stepped = moved;
                stepped_at = now;
                platform::progress_step("spawn " + std::to_string(moved[2]) + " loads " + std::to_string(moved[3]) + " assets " + std::to_string(ac.derivations_running) + " deriving");
            }
            if (expired_now(clock, now, t0, ac, error)) break;
            platform::sleep_ns(SpawnHoldClock::kPollNs);
        }
        rep.spawn_hold_ns = platform::monotonic_ns() - t0;
        return error.empty() && !broken(error);
    }

    // corrupt bytes on the client are a fatal exit, the chunk named with its reason.
    [[nodiscard]] bool broken(std::string& error) const {
        const std::uint32_t c = residency.broken();
        if (c == streaming::kNoChunk) return false;
        error = "chunk " + index_->unit_name(c) + " did not load: " + std::string(residency.failure(c));
        return true;
    }

    // `count` false at the start: the spawn's chunks are the hold's, not entries. A chunk is located in 3D, an interior under a street
    // or the start region below the grid as much as a cell; each of its units whose layer is Activated must be activated on entry.
    void track_entries(const ecs::World& world, bool count) {
        std::size_t i = 0;
        for (ecs::ChunkView& v : sources->chunks()) {
            const auto ltw = v.get_read<scene::LocalToWorld>();
            for (std::uint32_t r = 0; r < v.count; ++r, ++i) {
                const std::uint32_t c = chunk_at(world, ltw[r].position());
                if (i >= cells.size()) cells.push_back(streaming::kNoChunk);
                if (c == cells[i]) continue;
                cells[i] = c;
                if (!count || c == streaming::kNoChunk || (index_->record(c).flags & (streaming::flags::kAbsent | streaming::flags::kFailed)) != 0) continue;
                ++rep.entries;
                if (index_->is_graph(c)) ++rep.graph_entries;
                for (std::uint32_t u = c; u < index_->unit_count(); u += index_->chunk_count()) {
                    if (paths[u].empty() || residency.layer_effective(index_->unit_layer(u)) != streaming::LayerState::Activated || residency.activated(u)) continue;
                    ++rep.entry_misses;
                    core::emit(core::Severity::Warning, "player", "a streaming source entered chunk " + index_->unit_name(u) + " before it was activated");
                }
            }
        }
    }

    // A fetched release mounted, its changed assets bound again and the changed units swapped: their rows drawn until the new ones activate.
    void follow_content(ecs::World& world, std::uint64_t tick) {
        if (steps == nullptr && replication::session_of(world) == nullptr)
            if (replication::ClientReplication* c = replication::client_of(world)) follow_zone(*c, answered);
        const std::int64_t t0 = platform::thread_cpu_ns();
        swap_due = swap_due || content->poll();
        if (!swap_due) return;
        // no read may still look at the old packages: none begins, and the swap waits for the frame that finds the last one answered
        residency.pause_reads(true);
        if (!waits && residency.reads_unanswered() != 0) return;
        swap_due = false;
        if (gate) gate();
        std::string error;
        if (!assets->refresh(content->take_database(), error)) core::emit(core::Severity::Error, "player", "streamed world " + rep.world + ": the new release's assets: " + error);
        if (!swap(world, tick, error)) core::emit(core::Severity::Error, "player", "streamed world " + rep.world + ": the new release's packages: " + error);
        residency.pause_reads(false);
        rep.content_swap_max_ns = std::max(rep.content_swap_max_ns, platform::thread_cpu_ns() - t0);
    }

    bool swap(ecs::World& world, std::uint64_t tick, std::string& error) {
        std::unique_ptr<streaming::WorldIndex> next = content->take_index();
        if (!next) { error = "the release names no index of world " + rep.world; return false; }
        if (!next->has_target(streaming::PackageTarget::Client) || next->unit_count() != index_->unit_count()) { error = "the release changes the world's units or names no client packages"; return false; }
        std::vector<std::uint32_t> changed;
        streaming::PackageReader reader;
        reader.read = &Impl::read;
        reader.read_proxy = &Impl::read_proxy;
        reader.context = this;
        if (!residency.swap_packages(world, *next, reader, tick, changed, error)) return false;
        for (std::uint32_t c = 0; c < next->unit_count(); ++c) {
            const streaming::PackageEntry* e = next->package(streaming::PackageTarget::Client, c);
            const streaming::PackageEntry* pe = next->package(streaming::PackageTarget::Proxy, c);
            if (e != nullptr && e->present()) std::memcpy(hashes[c].bytes.data(), e->sha256, 32);
            if (pe != nullptr && pe->present()) std::memcpy(proxy_hashes[c].bytes.data(), pe->sha256, 32);
            if (pe != nullptr && pe->present() && proxy_paths[c].empty()) proxy_paths[c] = streamed_file(*next, c, "proxy");
            if (e != nullptr && e->present() && paths[c].empty()) paths[c] = streamed_file(*next, c, "client");
        }
        if (assets) assets->set_world_materials(*next);
        if (renderer != nullptr && next->has_flipped()) {
            renderer->add_census_flipped_materials(renderer::world_index_flipped_materials(*next));
        }
        if (renderer != nullptr) renderer->set_occlusion_graph(world, renderer::world_index_occlusion_graph(*next));
        index_held = std::move(next);
        index_ = index_held.get();
        ++rep.content_swaps;
        rep.content_units_swapped += changed.size();
        return true;
    }

    std::string root, world_name, world_folder;
    [[nodiscard]] std::string streamed_file(const streaming::WorldIndex& in, std::uint32_t c, std::string_view kind) const {
        return platform::join(platform::join(platform::join(platform::join(root, "streaming"), world_name), kind), in.unit_name(c) + ".jagechunk");
    }

    bool step(ecs::World& world, std::uint64_t tick, std::string& error);  // a frame in the world the chunks stand in

    // The server's layer states, when this world is a client of one: each change followed by the residency's queue and budgets. Compared by
    // content: the next server of a switch counts its ticks anew, and until its first states the ones before it hold.
    void follow_layers(ecs::World& world) {
        const replication::ClientReplication* client = replication::client_of(world);
        if (client == nullptr || !client->layer_tick().valid()) return;
        rep.layer_changes += streaming::follow_layer_states(residency, client->layer_states());
    }
};

ClientStreaming::ClientStreaming() : impl_(std::make_unique<Impl>()) {}
ClientStreaming::~ClientStreaming() = default;
void ClientStreaming::set_waits(bool waits) { impl_->waits = waits; }
void ClientStreaming::set_asks(bool asks) { impl_->asks = asks; }
void ClientStreaming::set_change_asks(bool asks) { impl_->change_asks = asks; }
void ClientStreaming::start_anyway() { impl_->anyway = true; }
void ClientStreaming::picture_drawn(bool lacks) {
    ++impl_->pictures;
    impl_->picture_lacks = lacks;
}
StreamStart ClientStreaming::start_state() const {
    const Impl& m = *impl_;
    StreamStart out = m.start_state;
    if (m.phase == Impl::Phase::Preparing) out.stage = StreamStage::Reading;
    else if (m.phase < Impl::Phase::Rings) out.stage = StreamStage::Opening;
    else if (m.phase == Impl::Phase::Rings) out.stage = StreamStage::Ground;
    else if (m.changing && !m.waits) out.stage = m.streamed == nullptr || m.leaving ? StreamStage::Opening : StreamStage::Ground;
    else out.stage = StreamStage::Running;
    return out;
}
bool ClientStreaming::start_drawn() const { return impl_->anyway || progress() >= 1.0f; }
bool ClientStreaming::holds_steps() const noexcept { return impl_->holds; }
bool ClientStreaming::waits_for_ground() const noexcept { return impl_->waits_for_ground; }
bool ClientStreaming::loading(ecs::World* shown) { return impl_->loading_now(shown); }
void ClientStreaming::world_ends(std::uint64_t id) {
    if (id != 0 && impl_->world_id == id) impl_->end_world(true);
    if (id != 0 && impl_->told_id == id) streaming::forget_streamed_world(std::exchange(impl_->told_id, 0));
}
bool ClientStreaming::started() const noexcept { return impl_->phase == Impl::Phase::Running; }
bool ClientStreaming::ground_late() const noexcept { return !impl_->waits && (impl_->phase != Impl::Phase::Running || impl_->ground_late()); }
void ClientStreaming::close() { impl_->close(); }
bool ClientStreaming::closed() const noexcept { return impl_->closed(); }
float ClientStreaming::progress() const noexcept {
    const Impl& m = *impl_;
    if (m.phase == Impl::Phase::Running) return m.rings_share();
    return m.phase == Impl::Phase::Rings ? m.rings_share() : 0.0f;
}

WorldChunks world_chunks(const scene::Project& project, std::string_view name) {
    WorldChunks result{std::string(name)};
    std::string folder, file, error;
    std::vector<platform::FileInfo> entries;
    if (!project.scene_path(name, "chunks", folder, error) || !platform::list_if_there(folder, entries)) return result;
    for (const auto& entry : entries) {
        if (!entry.directory || entry.name.contains('@')) continue;
        if (project.below(folder, entry.name + "/chunk.json", file, error) && platform::exists(file)) ++result.count;
    }
    return result;
}

std::string WorldChunks::warning(ecs::World& world, bool headless) const {
    if (!count || streaming::streamed_world_of(world).name == scene || scripting::bindings::loads_chunks(world, scene)) return {};
    return "scene " + scene + " has " + std::to_string(count) + (count == 1 ? " chunk" : " chunks") +
           " without streaming. Only persistent objects load. " +
           (headless ? "A --headless run has no graphics device and streams no world. Use --offscreen in its place, with --stream <world> or with streaming.client.world set to "
                     : "Use --stream <world> or set streaming.client.world to ") + scene + ".";
}

std::string streamed_world(const scene::Project& project, std::string_view option) {
    if (!option.empty()) return std::string(option);
    if (const core::json::Value* c = client_section(project.settings()))
        if (const core::json::Value* w = c->find("world"); w != nullptr && w->type() == core::json::Type::String) return w->as_string();
    return {};
}

bool tell_streamed(const scene::Project& project, const ecs::World& home, std::string_view world_name, std::string& error) {
    std::string folder;
    if (!project.scene_relative(world_name, folder, error)) return false;
    streaming::tell_streamed_world(home.id(), world_name, folder);
    return true;
}

bool ClientStreaming::start(ecs::World& world, renderer::Renderer& renderer, scene::Project& project, std::string_view world_name, std::string_view profile, bool built,
                            const ContentSource& content, std::function<void()> gate, std::string& error) {
    JAGE_PROFILE_ZONE("stream.start", "player");
    if (std::string folded, why; !platform::fold_relative(world_name, folded, why) || folded != world_name || folded.find('/') != std::string::npos) {
        error = "the world name " + platform::detail::quoted(world_name) + " is no folder name of its own";
        return false;
    }
    // Overlap the fallback sky's first atmosphere with the package and terrain reads.
    if (!ecs::Query(world, ecs::QueryDesc{{ecs::type_id<renderer::Environment>()}, {}, {}, {}, false}).any() &&
        !weather::find_sky(world) && !weather::find_weather(world) && !weather::has_regions(world))
        weather::prefetch_tables(weather::atmosphere_of(weather::Sky{}, weather::ResolvedWeather{}));
    Impl& m = *impl_;
    m.gate = std::move(gate);
    m.built = built;
    m.renderer = &renderer;
    m.home_id = world.id();
    m.load_began = platform::monotonic_ns();
    m.rep.active = true;
    m.rep.world = std::string(world_name);
    m.root = std::string(project.folder());
    m.world_name = std::string(world_name);
    if (!tell_streamed(project, world, world_name, error)) return false;
    (void)project.scene_relative(world_name, m.world_folder, error);
    streaming::tell_joined_streamed_world(m.world_name, m.world_folder);
    m.project_ = &project;
    m.profile_name_ = std::string(profile);
    // a built game's content release: the last one resumed before the world's index is read; zones announce newer ones
    std::string origin = content.origin;
    if (const core::json::Value* o = client_key(project, profile, "origin"); origin.empty() && o != nullptr && o->type() == core::json::Type::String) origin = o->as_string();
    if (built) {
        persist::ClientContentOptions co;
        co.base = content.base;
        co.content_root = m.root;
        co.open_database = [root = project.resolved_root()] {
            auto database = std::make_shared<assets::Database>(root);
            return database->open() ? database : nullptr;
        };
        co.trusted_key = content.key;
        co.cache = !content.cache.empty() ? content.cache : platform::join(platform::engine_cache_directory(), "content/" + std::string(project.name()) + "-" + std::string(world_name));
        co.origin = origin;
        co.world = std::string(world_name);
        m.content = std::make_unique<persist::ClientContent>(co);
        m.steps = content.steps;
    }
    m.starting = std::make_unique<Impl::Start>(m.world_name);
    m.starting->folder = m.root;
    m.starting->profile = m.profile_name_;
    m.starting->built = built;
    m.starting->pack_wait_s = m.pack_wait_s;
    m.starting->levels_beside = renderer.levels_beside();
    m.starting->content = m.content.get();
    if (!m.waits) {
        if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &Impl::Start::main, m.starting.get(), m.starting->thread)) return true;
        error = "the thread jage-world-start did not start";
        return false;
    }
    const core::LoadWait held("a streamed world's start");
    m.starting->run();
    while (m.phase < Impl::Phase::Rings)
        if (!m.open_step(world, error) && !error.empty()) return false;
    return true;
}

// What the start read, taken over: the paths, the profile's numbers, the sources and the asset streamer.
bool ClientStreaming::Impl::take_start(ecs::World& world, std::string& error) {
    Impl& m = *this;
    PreparedWorld& ready = starting->prepared;
    const scene::Project& project = *project_;
    if (m.content) {
        persist::set_active_client_content(m.content.get());
        if (m.steps != nullptr) {
            sim::System d = sim::declared("persist.client.release");
            d.main = [](ecs::World& w, const sim::Tick&, void* user) {
                auto& self = *static_cast<Impl*>(user);
                if (replication::ClientReplication* c = replication::client_of(w)) self.follow_zone(*c, self.answered);
            };
            d.user = &m;
            m.follow = m.steps->add(d);
        }
    }
    m.index_path = ready.pack.index;
    if (!built) {
        const streaming::PackResult& pr = ready.pack;
        m.rep.baked = pr.baked;
        m.rep.reused = pr.reused;
        m.rep.proxies_packed = pr.proxies_packed;
        m.rep.proxies_stale = pr.proxies_stale;
        if (pr.proxies_stale != 0)
            core::emit(core::Severity::Warning, "player", "streamed world " + world_name + ": " + std::to_string(pr.proxies_stale) + " chunks changed since their far-field bake (" + pr.stale.front() +
                                                              " first) draw no proxy; run jage hlod bake " + std::string(project.folder()) + " " + world_name);
        core::emit(core::Severity::Info, "player", "streamed world " + world_name + ": " + std::to_string(pr.chunks) + " client packages (" + std::to_string(pr.baked) + " baked, " +
                                                   std::to_string(pr.reused) + " reused) in " + pr.times);
    }
    m.index_held = std::move(ready.index);
    m.index_ = m.index_held.get();
    if (!m.index_->has_target(streaming::PackageTarget::Client)) { error = "the index of world " + world_name + " names no client packages"; return false; }
    if (m.index_->has_flipped()) {
        m.renderer->add_census_flipped_materials(renderer::world_index_flipped_materials(*m.index_));
    }
    m.renderer->set_occlusion_graph(world, renderer::world_index_occlusion_graph(*m.index_));
    const std::uint32_t n = m.index_->unit_count();
    m.paths.assign(n, {});
    m.hashes.assign(n, {});
    m.proxy_paths.assign(n, {});
    m.proxy_hashes.assign(n, {});
    m.sizes.assign(n, 0);
    m.proxy_sizes.assign(n, 0);
    m.keys.assign(n, {});
    for (std::uint32_t c = 0; c < n; ++c) {
        m.keys[c] = "chunk:" + m.index_->unit_name(c);
        const streaming::PackageEntry* pe = m.index_->package(streaming::PackageTarget::Proxy, c);
        if (pe != nullptr && pe->present()) {
            ++m.rep.proxy_chunks;
            std::memcpy(m.proxy_hashes[c].bytes.data(), pe->sha256, 32);
            m.proxy_sizes[c] = pe->stored;
            m.proxy_paths[c] = built ? platform::join(platform::join(platform::join(platform::join(std::string(project.folder()), "streaming"), world_name), "proxy"), m.index_->unit_name(c) + ".jagechunk")
                                     : std::move(ready.proxy_paths[c]);
        }
        const streaming::PackageEntry* e = m.index_->package(streaming::PackageTarget::Client, c);
        if (e == nullptr || !e->present()) continue;
        ++m.rep.chunks;
        std::memcpy(m.hashes[c].bytes.data(), e->sha256, 32);
        m.sizes[c] = e->stored;
        m.paths[c] = built ? platform::join(platform::join(platform::join(platform::join(std::string(project.folder()), "streaming"), world_name), "client"), m.index_->unit_name(c) + ".jagechunk")
                           : std::move(ready.paths[c]);
    }
    m.profile = streaming::ResidencyProfile::client();
    m.profile.lead_ticks = core::saturate_cast<std::uint32_t>(number(project, profile_name_, "lead_frames", m.profile.lead_ticks));
    m.profile.tick_hz = number(project, profile_name_, "frame_hz", m.profile.tick_hz);
    m.profile.commits_per_tick = core::saturate_cast<std::uint32_t>(number(project, profile_name_, "commits_per_frame", m.profile.commits_per_tick));
    m.profile.destroys_per_tick = core::saturate_cast<std::uint32_t>(number(project, profile_name_, "destroys_per_frame", m.profile.destroys_per_tick));
    m.profile.reads_in_flight = core::saturate_cast<std::uint32_t>(number(project, profile_name_, "reads_in_flight", m.profile.reads_in_flight));
    m.profile.memory_budget = core::saturate_cast<std::uint64_t>(number(project, profile_name_, "memory_mib", static_cast<double>(m.profile.memory_budget >> 20)) * 1048576.0);
    m.profile.proxy_radius = core::saturate_cast<std::int32_t>(number(project, profile_name_, "proxy_radius", m.profile.proxy_radius));
    if (const core::json::Value* hold = client_key(project, profile_name_, "spawn_hold_seconds")) {
        if (!hold->is_number() || !spawn_hold_seconds_valid(hold->as_double())) { error = spawn_hold_error("streaming.client.spawn_hold_seconds", core::json::write(*hold)); return false; }
        m.hold_limit_s = hold->as_double();
    }
    if (m.hold_run_s > 0) m.hold_limit_s = m.hold_run_s;
    if (m.profile.proxy_radius < 0) { error = "streaming.client: proxy_radius is 0 or more cells"; return false; }
    m.rep.proxy_radius = m.rep.proxy_chunks != 0 ? m.profile.proxy_radius : 0;
    if (m.profile.commits_per_tick == 0) { error = "streaming.client: commits_per_frame must be above 0"; return false; }
    m.rep.memory_budget = m.profile.memory_budget;
    // the sources: the world's, else the first camera with the profile's rings, at their composed positions
    streaming::link_streaming_components();
    scene::TransformSystem transforms;
    (void)transforms.update(world);
    ecs::QueryDesc q;
    q.all = {ecs::type_id<streaming::StreamingSource>(), ecs::type_id<scene::LocalToWorld>()};
    m.sources = std::make_unique<ecs::Query>(world, std::move(q));
    m.body_chunks = chunks_under_bodies(world, *m.index_);
    m.lent_values = client_streaming_source_defaults(project, profile_name_);
    if (!m.lend_source(world)) { error = "world " + world_name + " streams around a StreamingSource or a camera, and the scene has neither"; return false; }
    m.lent = {};  // the start's camera keeps it
    m.lends = false;
    // a ghost of the server's interest spawns from baked chunk data: every source's activate ring must hold the leave radius
    m.rep.interest_radius = number(project, profile_name_, "interest_radius", 0);
    const auto portals = m.index_->portals();
    const bool doors = std::any_of(portals.begin(), portals.end(), [](const streaming::PortalRecord& p) { return p.kind == static_cast<std::uint16_t>(streaming::PortalKind::Door); });
    m.ring_hops = doors ? core::saturate_cast<std::uint32_t>(number(project, profile_name_, "interest_hops", 1)) : 0;
    if (m.rep.interest_radius > 0) {
        for (ecs::ChunkView& v : m.sources->chunks()) {
            const auto src = v.get_read<streaming::StreamingSource>();
            for (std::uint32_t r = 0; r < v.count; ++r)
                if (!streaming::client_ring_covers_interest(src[r].activate_radius, m.index_->grid().cell, m.rep.interest_radius, m.ring_hops, error)) return false;
        }
    }
    m.assets = std::make_unique<renderer::StreamedAssets>(*m.renderer, *project_);
    if (m.follows_models) follow_models(*m.assets);
    m.assets->set_follows_scenes(m.follows_models);
    m.assets->set_world_materials(*m.index_);
    if (!m.assets->start(std::move(ready.databases), error)) return false;
    if (m.watches_project) m.assets->watch_project();
    if (m.waits) m.profile.late = streaming::LatePolicy::Wait;
    return true;
}

bool ClientStreaming::Impl::attach(ecs::World& world, std::string& error) {
    Impl& m = *this;
    streaming::ChunkAssets ca;
    ca.want = &Impl::want;
    ca.want_members = &Impl::want_members;
    ca.ready = &Impl::ready;
    ca.hurry = &Impl::hurry;
    ca.prefer = &Impl::prefer;
    ca.release = &Impl::release;
    ca.proxies = &Impl::proxies;
    ca.proxies_ready = &Impl::proxies_ready;
    ca.hurry_proxies = &Impl::hurry_proxies;
    ca.drop_proxies = &Impl::drop_proxies;
    ca.sources_drawn = &Impl::sources_drawn;
#if JAGE_PLAYER_TERRAIN
    ca.terrain = &Impl::terrain_view;
    ca.renew = &Impl::renew;
    ca.vegetation = &Impl::vegetation_view;
#endif
    ca.context = &m;
    m.residency.set_chunk_assets(ca);
    m.assets->set_place_query([&m](renderer::StreamedAssets::Place place, renderer::LoadDetail detail) {
        if (!m.index_ || !m.streamed || m.world_id != place.world || m.leaving) return false;
        auto chunk = place.chunk;
        if (place.position) {
            m.grid.update(*m.streamed);
            const auto at = m.grid.from_local({static_cast<float>(place.x), 0, static_cast<float>(place.z)});
            chunk = m.index_->cell_of(at.x, at.z);
        }
        if (chunk >= m.index_->chunk_count()) return false;
        const auto state = m.residency.state(chunk);
        if (state == streaming::ChunkState::Failed) return true;
        if (state != streaming::ChunkState::Loaded && state != streaming::ChunkState::Activated) return false;
        return m.assets->ready(chunk, detail);
    });
    m.stand_ins.start(*m.renderer, *m.index_);
    m.arrivals.start(*m.index_);
    m.residency.keep_log(false);
    streaming::PackageReader reader;
    reader.read = &Impl::read;
    reader.read_proxy = &Impl::read_proxy;
    reader.context = &m;
    reader.exact_lengths = !built;
    if (!m.residency.attach(world, *m.index_, reader, m.profile, error)) return false;
    m.enter_stage(world);
    m.streamed = &world;
    m.world_id = world.id();
    return true;
}

bool ClientStreaming::frame(ecs::World& home, ecs::World* shown, std::uint64_t tick, std::string& error) {
    JAGE_PROFILE_ZONE("player.stream", "player");
    Impl& m = *impl_;
    const std::int64_t began = platform::monotonic_ns();
    bool ok = true;
    if (m.phase < Impl::Phase::Rings) {
        ++m.rep.loading_frames;
        ok = m.open_step(home, error) || error.empty();
    }
    if (m.phase >= Impl::Phase::Rings && ok) {
        m.follow_sessions();
        m.last_tick = tick = m.waits ? tick + m.own_tick : m.own_tick;
        ecs::World& target = shown != nullptr && m.follows(*shown) ? *shown : m.streamed != nullptr ? *m.streamed : home;
        const bool was_loading = m.loading;
        ok = m.stand_in_world(target, tick, error) ? m.step(target, tick, error) : error.empty();
        if (was_loading || m.loading) {
            ++m.load_frames;
            m.load_frame_max = std::max(m.load_frame_max, platform::monotonic_ns() - began);
            if (m.anew) m.rep.load_frame_max_ns = std::max(m.rep.load_frame_max_ns, m.load_frame_max);
        }
    }
    // a hidden view or a window without a picture: what the chunks wait for is bound here
    if (constexpr std::uint32_t kDrawsStop = 2; ok && !m.waits && m.phase == Impl::Phase::Running && m.assets && m.undrawn.fetch_add(1, std::memory_order_acq_rel) >= kDrawsStop) {
        if (m.gate) m.gate();
        m.upload_step({.covered = true});
    }
    m.hold_predictions(home);
    m.hold_steps(home);
    m.waits_for_ground = m.phase != Impl::Phase::Running ? !m.waits : (m.holding && m.body_waits) || m.late_ground;
    m.tell_ground();
    return ok;
}

bool ClientStreaming::Impl::step(ecs::World& world, std::uint64_t tick, std::string& error) {
    Impl& m = *this;
    if (!m.waits) {
        tick = ++m.own_tick;
        m.first = false;
    }
    if (m.content && !m.first && m.phase == Impl::Phase::Running) m.follow_content(world, tick);
    const bool settled = m.residency.settled() && !m.first;
    const std::uint64_t transitions = m.residency.counters().transitions, activations = m.residency.counters().activations;
    m.follow_layers(world);
    m.check_ring();
    m.mind_sources(world);
    m.look_for_jump(world);
    const std::int64_t c0 = platform::thread_cpu_ns();
    m.residency.update(world, tick);
    const std::int64_t c1 = platform::thread_cpu_ns();
    if (m.phase == Impl::Phase::Running && !(m.holding && m.body_waits) && m.ground_owed(world) && m.settle_ground(world, tick)) {
        if (m.holding) {  // a camera came first, what falls after it
            m.body_waits = true;
            m.holds_steps = m.world_id == m.home_id && !Impl::joined(world);
        } else {
            std::vector<std::uint32_t> under;
            for (const Impl::Placed& p : m.landed) under.push_back(p.chunk);
            const bool walked = std::all_of(m.landed.begin(), m.landed.end(), [](const Impl::Placed& p) { return p.walked; });
            if (walked) m.say_late(world, under.front(), m.widest_load_radius(), "a body on its way");
            m.hold_ground(world, true, std::move(under));
            m.walked_to = walked;
        }
    }
    const bool starts = m.phase == Impl::Phase::Rings, comes = m.anew && (m.loading || m.holding), spawn = starts || comes || (m.loading && !m.waits);
    if (m.first) {
        if (!m.spawn_hold(world, tick, error)) return false;
        m.run();
    }
    const std::int64_t c2 = platform::thread_cpu_ns();
    if (comes && m.waits) {
        if (!m.finish_rings(world, tick, error)) return false;
    } else if (m.phase == Impl::Phase::Rings || (!m.waits && (m.holding || m.loading))) {
        m.ground_slice(world);
        if (m.phase == Impl::Phase::Running && !m.holding) m.residency.commit(world, m.own_tick);  // what is due by now and not in is late, as in any other frame
    } else {
        // the ground of what is asked for ahead of its picture, at the pace of the activations
        for (std::uint32_t k = 0; !m.waits && k < m.profile.commits_per_tick && m.residency.commit_ground(world, tick); ++k) {}
        m.residency.commit(world, tick);
    }
    const std::int64_t c3 = platform::thread_cpu_ns();
    if (m.residency.counters().activations != activations) m.note_commit(c3 - c2);
    // a server's client keeps the lead, as its server does
    if (m.waits && starts && replication::client_of(world) == nullptr && !m.activate_rings(world, tick, error)) return false;
    const std::int64_t s0 = platform::thread_cpu_ns();
    m.stand_ins.frame(world);
    bool ground = false;
    std::vector<std::uint32_t> building;
#if JAGE_PLAYER_TERRAIN
    ground = m.terrain != nullptr;
    if (ground) building = m.terrain->building();
#endif
    m.arrivals.frame(*m.renderer, m.residency, ground, building);
    m.rep.stand_ins = m.stand_ins.stand_ins();
    m.rep.stand_ins_hidden_peak = std::max(m.rep.stand_ins_hidden_peak, m.stand_ins.hidden());
    m.rep.stand_ins_max_ns = std::max(m.rep.stand_ins_max_ns, platform::thread_cpu_ns() - s0);
    if (m.phase == Impl::Phase::Rings) {
        ++m.rep.loading_frames;
        if ((m.ground_in_ns != 0 || m.ground_step(world, error)) && m.ground_shown()) m.run_on_ground();
        if (!error.empty()) return false;
    } else if (m.holding && !m.waits) {
        m.holding = !m.ground_step(world, error);
        if (!m.holding && std::exchange(m.walked_to, false)) m.rep.ground_hold_ns += platform::monotonic_ns() - m.hold_began;
    }
    if (m.loading) m.look_at_rings();
    // after the commit, so a chunk that failed at its activation (its assets did not bind) ends the run before the simulation step
    if (m.phase == Impl::Phase::Running && m.broken(error)) return false;
    m.rep.update_max_ns = std::max(m.rep.update_max_ns, c1 - c0);
    const streaming::ResidencyCounters& rc = m.residency.counters();
    if (settled && rc.transitions == transitions) {
        const std::int64_t idle = (c1 - c0) + (c3 - c2);
        ++m.rep.idle_frames;
        m.idle_sum += idle;
        m.rep.idle_max_ns = std::max(m.rep.idle_max_ns, idle);
    }
    m.rep.activated_peak = std::max(m.rep.activated_peak, rc.activated);
    m.rep.loaded_peak = std::max(m.rep.loaded_peak, rc.loaded + rc.activated);
    m.track_entries(world, !spawn);
    if (!m.waits && m.phase == Impl::Phase::Running) m.watch_ground(world);
    if (m.rep.proxy_radius > 0 && !spawn) {
        // the frame before's far-field bookkeeping, as the renderer built it on this thread
        const renderer::RenderStats& rs = m.renderer->stats();
        m.rep.hlod_max_ns = std::max(m.rep.hlod_max_ns, rs.hlod_ns);
        m.hlod_sum += rs.hlod_ns;
        ++m.hlod_frames;
        m.rep.proxy_shown_peak = std::max(m.rep.proxy_shown_peak, rs.hlod_streamed_shown);
        m.rep.proxy_shown_min = m.hlod_frames == 1 ? rs.hlod_streamed_shown : std::min(m.rep.proxy_shown_min, rs.hlod_streamed_shown);
        m.rep.proxy_sets_peak = std::max(m.rep.proxy_sets_peak, rs.hlod_streamed_sets);
    }
    core::counter("stream-activated", "player", static_cast<std::int64_t>(rc.activated));
    core::counter("stream-late", "player", static_cast<std::int64_t>(rc.late));
    return true;
}

void ClientStreaming::set_read_delay_ns(std::int64_t ns) { impl_->read_delay_ns = ns; }
void ClientStreaming::set_spawn_hold_seconds(double seconds) { impl_->hold_run_s = seconds; }
void ClientStreaming::set_pack_wait_seconds(double seconds) { impl_->pack_wait_s = seconds; }
void ClientStreaming::set_follows_models(bool follows) noexcept { impl_->follows_models = follows; }
void ClientStreaming::set_watches_project(bool watches) noexcept { impl_->watches_project = watches; }

void follow_models(renderer::StreamedAssets& assets) {
    assets.set_model_reader([](const renderer::StreamedAssets::ReloadedMesh& changed) { return animation::read_model_reload(changed.folder, changed.model, changed.mesh, changed.joints); });
}

bool spawn_hold_seconds_valid(double seconds) noexcept { return std::isfinite(seconds) && seconds > 0 && seconds <= kSpawnHoldMaxSeconds; }
std::string spawn_hold_error(std::string_view name, std::string_view text) {
    return std::string(name) + " takes seconds above 0 and at most 3600, not " + std::string(text);
}

void ClientStreaming::upload(const renderer::FrameTime& time) {
    Impl& m = *impl_;
    if (m.renderer == nullptr) return;
    m.undrawn.store(0, std::memory_order_release);
    const renderer::RenderStats& rs = m.renderer->stats();
    StreamingReport& r = m.rep;
    r.store_bytes_peak = std::max(r.store_bytes_peak, rs.store_bytes);
    r.store_records_peak = std::max(r.store_records_peak, rs.store_records);
    r.store_entered += rs.store_entered; r.store_left += rs.store_left;
    r.store_entered_peak = std::max(r.store_entered_peak, rs.store_entered);
    r.store_left_peak = std::max(r.store_left_peak, rs.store_left);
    r.store_waiting_peak = std::max(r.store_waiting_peak, rs.store_waiting);
    r.store_waiting_frames += rs.store_waiting != 0 ? 1u : 0u;
    if (!m.assets) return;
    const std::uint64_t used_bytes = rs.store_bytes + m.renderer->device().frame_stats().ui_upload_bytes;
    m.upload_step(time);
    r.frame_bytes_peak = std::max(r.frame_bytes_peak, used_bytes + m.assets->counters().frame_bytes);
}

renderer::StreamedAssets* ClientStreaming::assets() noexcept { return impl_->assets.get(); }

std::uint64_t ClientStreaming::last_asset_bytes() const { return impl_->assets ? impl_->assets->counters().frame_bytes : 0; }

std::string StreamingReport::summary() const {
    return std::to_string(chunks_active) + " chunks active, " + std::to_string(chunks_loaded) + " loaded, terrain tiles " +
           std::to_string(terrain_added) + " of " + std::to_string(terrain_wanted) + " added, " +
           std::to_string(terrain_failed) + " failed, " + std::to_string(assets_failed) + " assets failed";
}

void ClientStreaming::report(StreamingReport& out) const {
    const Impl& m = *impl_;
    out = m.rep;
    const streaming::ResidencyCounters& rc = m.residency.counters();
    out.chunks_active = rc.activated;
    out.chunks_loaded = rc.loaded + rc.activated;
    if (m.index_->unit_layers() > 1) {
        out.chunks_active = out.chunks_loaded = 0;
        for (std::uint32_t c = 0; c < m.index_->chunk_count(); ++c) {
            bool loaded = false;
            for (std::uint32_t layer = 0; layer < m.index_->unit_layers(); ++layer) {
                const auto state = m.residency.state(m.index_->unit_of(c, layer));
                if (state == streaming::ChunkState::Activated) { ++out.chunks_active; loaded = true; break; }
                if (state == streaming::ChunkState::Loaded) loaded = true;
            }
            if (loaded) ++out.chunks_loaded;
        }
    }
    out.sequence = m.residency.sequence_hash().hex();
    out.transitions = rc.transitions;
    out.loads = rc.loads;
    out.activations = rc.activations;
    out.deactivations = rc.deactivations;
    out.unloads = rc.unloads;
    out.failures = rc.failures;
    out.reads_unanswered = m.residency.reads_unanswered();
    out.derivations = m.assets ? m.assets->counters().derivations_ended : 0;
    out.late = rc.late;
    out.chunk_data_peak = rc.resident_peak;
    out.charged_peak = rc.charged_peak;
    out.commit_p99_ns = rank(m.commit_ns, 99);
    out.idle_mean_ns = m.rep.idle_frames == 0 ? 0 : m.idle_sum / static_cast<std::int64_t>(m.rep.idle_frames);
    if (m.assets) {
        const renderer::StreamedAssetCounters c = m.assets->counters();
        out.upload_bytes = c.upload_bytes;
        out.upload_frame_peak = c.frame_bytes_peak;
        out.upload_step_peak_ns = c.frame_ns_peak;
        out.assets_bound = c.bound;
        out.assets_released = c.released;
        out.assets_failed = c.failed;
        out.assets_hurried = c.hurried;
        out.gpu_resident_peak = c.resident_peak;
        out.proxy_sets_bound = c.proxy_sets_bound;
        out.proxy_sets_failed = c.proxy_sets_failed;
        out.proxy_upload_bytes = c.proxy_upload_bytes;
        out.proxy_gpu_peak = c.proxy_gpu_peak;
        out.proxy_cpu_peak = c.proxy_cpu_peak;
    }
    out.proxy_loads = rc.proxy_loads;
    out.proxy_unloads = rc.proxy_unloads;
    out.proxy_late = rc.proxy_late;
    out.proxy_failures = rc.proxy_failures + out.proxy_sets_failed;
    out.proxy_read_bytes = rc.proxy_read_bytes;
    out.proxy_cpu_peak += rc.proxy_held_peak;
    out.hlod_mean_ns = m.hlod_frames == 0 ? 0 : m.hlod_sum / static_cast<std::int64_t>(m.hlod_frames);
    out.upload_combined_peak = m.upload_peak;
#if JAGE_PLAYER_TERRAIN
    if (m.terrain) {
        const terrain::StreamedTerrainCounters t = m.terrain->counters();
        out.far_tiles = t.far_tiles;
        out.terrain_wanted = t.wanted; out.terrain_added = t.added; out.terrain_removed = t.removed;
        out.terrain_slot_misses = t.slot_misses; out.terrain_failed = t.failed; out.terrain_hurried = t.hurried;
        out.terrain_upload_bytes = t.upload_bytes; out.terrain_frame_peak = t.frame_bytes_peak; out.terrain_gpu_peak = t.gpu_peak;
        out.terrain_clamped_frames = t.clamped_frames; out.terrain_clamped_peak = t.clamped_peak; out.terrain_build_max_ns = t.build_ns_max;
    }
#endif
    out.footprint_peak = platform::peak_resident_bytes();
    if (m.content) {
        const persist::ContentRelease r = m.content->running();
        core::Sha256 w;
        std::memcpy(w.bytes.data(), r.world, 32);
        out.content_state = std::string(persist::content_state_name(m.content->state()));
        out.content_build = m.content->updater().build();
        out.content_world = w.hex();
        out.content_sequence = r.sequence;
        out.content_fetched_bytes = m.content->counters().fetched_bytes;
        out.content_refetched = m.content->counters().resumed.refetched;
        out.content_refusal = static_cast<std::uint16_t>(m.refusal);
        out.content_refusal_text = m.refusal_text;
    }
}

const streaming::WorldIndex* ClientStreaming::index() const noexcept {
    return impl_ ? impl_->index_ : nullptr;
}

const streaming::Residency* ClientStreaming::residency() const noexcept {
    return impl_ ? &impl_->residency : nullptr;
}

bool ClientStreaming::settled() const noexcept {
    if (!impl_) return true;
    const Impl& m = *impl_;
    if (m.first || m.leaving || m.phase != Impl::Phase::Running || !m.residency.settled()
        || m.residency.pending_assets() != 0
        || m.residency.pending_proxies() != 0
        || m.residency.counters().loading != 0)
        return false;
    if (m.assets && (m.assets->counters().in_flight != 0 || m.assets->counters().proxy_in_flight != 0))
        return false;
#if JAGE_PLAYER_TERRAIN
    if (m.terrain && m.terrain->counters().in_flight != 0)
        return false;
#endif
    return m.renderer == nullptr || m.renderer->stats().store_waiting == 0;
}

streaming::StreamingSource client_streaming_source_defaults(const scene::Project& project, std::string_view profile) {
    streaming::StreamingSource s;
    s.activate_radius = core::saturate_cast<std::int32_t>(number(project, profile, "activate_radius", 1));
    s.load_radius = core::saturate_cast<std::int32_t>(number(project, profile, "load_radius", 2));
    s.linger_s = static_cast<float>(number(project, profile, "linger_s", 0));
    return s;
}

}  // namespace jage::player
