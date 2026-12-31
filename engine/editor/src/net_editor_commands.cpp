#include <algorithm>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/packages.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/net.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/net/simulator.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/replication/sea.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/ecs_bridge.hpp"
#include "jage/scene/origin.hpp"
#include "jage/scene/prefab.hpp"
#include "jage/scene/project.hpp"
#include "jage/scene/project_loader.hpp"
#include "jage/scene/scene_hooks.hpp"
#include "jage/schema/schema.hpp"
#include "jage/sim/sim.hpp"

#include "play_filling.hpp"

// Multiplayer play in the editor (manual 27 "Multiplayer play"): a server and clients of the active scene in this process, each client
// behind its own network simulator, on one clock the play commands drive.
namespace jage::editor {
void name_play_entities(const ecs::World& world, const scene::Instantiated& inst);  // session.cpp
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using replication::LocalHost;
using replication::LocalHostOptions;

constexpr std::uint32_t kMaxPlayClients = 32;

class EditorNetPlay final : public NetPlay {
public:
    // `scene`: the open document every world instantiates, empty: the built-in sea.
    EditorNetPlay(LocalHostOptions o, std::string scene) : sea_(scene.empty()), opening_(std::make_unique<Opening>()) {
        hz_ = o.hz;
        o.clock = [this] { return now_; };
        o.setup = [this](replication::Session& s) { setup(s); };
        profiles_.assign(o.clients, o.profile);
        if (o.max_clients == 0) o.max_clients = std::max<std::uint32_t>(o.clients + 8, 16);
        opening_->clients = std::exchange(o.clients, 0);
        opening_->scene = std::move(scene);
        opening_->options = std::move(o);
    }
    ~EditorNetPlay() override { host_.reset(); }

    // The scene expanded once, then one world after the other: no world runs before the last one is there, so the frames change nothing.
    bool open(Session& s, std::int64_t slice_ns, std::string& error) override {
        const std::int64_t began = platform::monotonic_ns();
        begin_slice(s);
        while (opening_ != nullptr) {
            if (!open_part(s, slice_ns > 0, error)) return false;
            if (slice_ns > 0 && opening_ != nullptr && (waits() || platform::monotonic_ns() - began >= slice_ns)) {
                opening_->types = schema::registration_revision();
                note_step(s);
                return false;
            }
        }
        return true;
    }
    bool waits() const noexcept override { return opening_ != nullptr && opening_->ahead != nullptr && !opening_->ahead->ready(); }
    void started(Session& s) override {
        std::vector<scene::Issue> said = std::exchange(issues_, {});
        for (const scene::Issue& i : scene::take_unknown_fields(said)) s.log(core::Severity::Warning, "net", i.text());
        for (const scene::Issue& i : said) s.log(core::Severity::Warning, "net", i.text());
        s.log(core::Severity::Info, "net", "multiplayer play started: a server and " + std::to_string(host_->client_count()) + " clients behind " + host_->options().profile);
    }

    void frame(std::int64_t dt_ns) override {
        // a long editor hitch runs at most a quarter second, as the simulation clock caps a frame
        now_ += std::clamp<std::int64_t>(dt_ns, 0, 250'000'000);
        update();
    }
    void step() override {
        now_ += sim::nth_frame_ns(++steps_, std::max<std::uint32_t>(hz_, 1));
        update();
    }
    ecs::World& world() override { return view_ == 0 ? host_->server().world() : host_->client(view_ - 1).world(); }
    sim::Simulation& simulation() override { return view_ == 0 ? host_->server().simulation() : host_->client(view_ - 1).simulation(); }
    std::string_view kind() const noexcept override { return kKind; }
    static constexpr std::string_view kKind = "local-host";

    LocalHost& host() noexcept { return *host_; }
    std::size_t view() const noexcept { return view_; }
    bool set_view(std::size_t v) {
        if (v > host_->client_count()) return false;
        if (v != view_) simulation().set_hold(false);  // the clock of a world that is not viewed waits for no ground
        view_ = v;
        return true;
    }
    std::vector<std::string>& profiles() noexcept { return profiles_; }
    std::int64_t now() const noexcept { return now_; }
    bool sea() const noexcept { return sea_; }
    void add_client(const std::string& profile) {
        (void)host_->add_client();
        profiles_.push_back(profile);
        (void)host_->set_profile(host_->client_count() - 1, profile);
    }
    void remove_client(std::size_t i) {
        host_->remove_client(i);
        profiles_.erase(profiles_.begin() + static_cast<std::ptrdiff_t>(i));
        if (view_ > host_->client_count()) view_ = 0;
    }

private:
    static constexpr std::string_view kExpands = "expanding the scene's prefabs";
    struct Opening {
        LocalHostOptions options;
        std::uint32_t clients = 0;
        std::string scene;
        std::uint64_t opened = 0, revision = 0;  // what is expanded: an edit begins again
        std::uint64_t types = 0;                  // the types registered at the end of the last slice: another set begins again too
        scene::PrefabCache prefabs;
        std::unique_ptr<scene::PrefabExpansion> expansion;
        bool expanded = false;
        replication::Session* session = nullptr;  // the world that fills now
        std::unique_ptr<scene::Instantiation> world;
        std::vector<ecs::Entity> leave;
        std::size_t left = 0;
        std::shared_ptr<scene::SceneAhead> ahead;
        bool arrived = false;  // arrival_ is there
        ~Opening() { if (ahead != nullptr) ahead->stop(); }
    };

    void begin_slice(Session& s) {
        if (opening_ == nullptr) return;
        Opening& o = *opening_;
        if (o.types != schema::registration_revision()) {
            o.expansion.reset();
            o.world.reset();
            o.session = nullptr;
            o.leave.clear();
            o.expanded = o.arrived = false;
            if (o.ahead != nullptr) o.ahead->stop();
            o.ahead.reset();
            host_.reset();
            csg_net_.clear();
        }
        note_step(s);
    }
    void note_step(Session& s) {
        const Opening& o = *opening_;
        if (!sea_ && !o.expanded) (void)s.start_step(kExpands, o.expansion != nullptr ? o.expansion->done() : 0, o.expansion != nullptr ? o.expansion->total() : 0);
        else if (waits()) (void)s.start_step(kTilesStep);
        else (void)s.start_step("opening the networked worlds", host_ != nullptr ? host_->client_count() + (o.session == nullptr ? 1u : 0u) : 0u, o.clients + 1u);
    }
    bool open_part(Session& s, bool beside, std::string& error) {
        Opening& o = *opening_;
        if (!sea_ && !o.expanded) return expand_part(s, error);
        if (!sea_ && !o.arrived) return arrive_part(beside);
        if (host_ == nullptr) {
            host_ = std::make_unique<LocalHost>(o.options);
            fill(host_->server());
        } else if (o.world != nullptr) {
            if (!o.world->step()) return true;
            const scene::Instantiated made = o.world->take();
            name_play_entities(o.session->world(), made);
            o.world.reset();
            o.leave = ghosts_to_leave(*o.session);
            o.left = 0;
        } else if (o.left < o.leave.size()) {
            o.session->world().destroy(o.leave[o.left++]);
        } else if (o.session != nullptr) {
            if (std::exchange(o.session, nullptr) != &host_->server()) (void)host_->join_client();
        } else if (host_->client_count() < o.clients) {
            fill(host_->make_client());
        } else {
            opening_.reset();
        }
        return true;
    }
    // What the scene's listeners read or derive, once for every world of this play: on a job, or here where nothing goes on beside it.
    bool arrive_part(bool beside) {
        Opening& o = *opening_;
        if (beside && jobs::started()) {
            if (o.ahead == nullptr) {
                o.ahead = std::make_shared<scene::SceneAhead>();
                o.ahead->start(*project_, doc_);
            }
            if (!o.ahead->ready()) return true;
            arrival_ = o.ahead->take();
        } else if (scene::scene_entering_reads(*doc_)) {
            const core::LoadWait wait("what a multiplayer play's scene brings, read by a caller that goes on with its result", doc_->name());
            arrival_ = scene::prepare_scene_entering(*project_, *doc_);
        }
        o.arrived = true;
        return true;
    }
    bool expand_part(Session& s, std::string& error) {
        Opening& o = *opening_;
        const OpenDocument* d = s.document(o.scene);
        if (d == nullptr || s.project() == nullptr) { error = "the scene " + o.scene + " was closed"; return false; }
        if (o.expansion == nullptr || o.opened != d->opened || o.revision != d->revision) {
            o.expansion.reset();
            issues_.clear();
            doc_ = std::make_shared<scene::Document>();
            o.opened = d->opened;
            o.revision = d->revision;
            project_ = s.project();
            o.expansion = std::make_unique<scene::PrefabExpansion>(*d->doc, scene::project_prefab_loader(*s.project(), o.prefabs), *doc_, issues_, &o.prefabs);
        }
        if (o.expansion->step()) { o.expansion.reset(); o.expanded = true; }
        return true;
    }
    void fill(replication::Session& s) {
        opening_->session = &s;
        if (sea_) return;
        scene::notify_scene_entering(s.world(), *project_, 0, *doc_, arrival_);
        opening_->world = std::make_unique<scene::Instantiation>(*doc_, s.world());
    }

    // A client receives the scene's ghosts from the server: its own copies leave, the ghost prefabs stay as templates.
    static std::vector<ecs::Entity> ghosts_to_leave(replication::Session& s) {
        std::vector<ecs::Entity> ghosts;
        if (s.role() == replication::NetRole::Server) return ghosts;
        ecs::Query q(s.world(), ecs::QueryDesc{{ecs::type_id<replication::NetGhost>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, true});
        q.each_chunk([&](ecs::ChunkView& v) { for (const ecs::Entity e : v.entities()) ghosts.push_back(e); });
        return ghosts;
    }

    void setup(replication::Session& s) {
        csg_net_.push_back(csg::install_net(s));
        if (sea_) {
            replication::SeaRules rules;
            rules.npcs = 20;
            replication::install_sea(s, rules);
            return;
        }
        if (opening_ != nullptr) return;  // its world fills in the opening's parts
        scene::notify_scene_entering(s.world(), *project_, 0, *doc_, arrival_);
        name_play_entities(s.world(), scene::instantiate(*doc_, s.world()));
        for (const ecs::Entity e : ghosts_to_leave(s)) s.world().destroy(e);
    }
    void update() {
        host_->update(now_);
        // the editor's clients go in game as soon as they are connected
        for (std::size_t i = 0; i < host_->client_count(); ++i) {
            replication::Session& c = host_->client(i);
            replication::ClientReplication* r = c.client();
            if (r == nullptr) continue;
            const ecs::Entity conn = r->connection();
            if (c.world().alive(conn) && !c.world().has<replication::NetInGame>(conn)) c.world().add(conn, ecs::type_id<replication::NetInGame>());
        }
    }

    std::vector<std::shared_ptr<void>> csg_net_;  // CsgBody replication in every world of the host
    std::unique_ptr<LocalHost> host_;
    std::shared_ptr<scene::Document> doc_;  // the scene expanded, what a client that joins later starts from
    scene::SceneArrival arrival_;  // made once with it: every world gets a copy
    const scene::Project* project_ = nullptr;  // the session's: a project that closes ends the play
    std::vector<scene::Issue> issues_;
    std::vector<std::string> profiles_;
    std::int64_t now_ = 0;
    std::uint32_t hz_ = 30;
    std::uint64_t steps_ = 0;  // the steps of step(), each its exact share of a second
    std::size_t view_ = 0;
    bool sea_ = false;
    std::unique_ptr<Opening> opening_;  // after what it points into
};

EditorNetPlay* net_play(Session& s) {
    NetPlay* p = s.net_play();
    return p != nullptr && p->kind() == EditorNetPlay::kKind ? static_cast<EditorNetPlay*>(p) : nullptr;
}

Value link_json(const net::SimulatedLink* l, const std::string& profile) {
    Object o;
    o.emplace_back("profile", Value(profile));
    if (l == nullptr) return Value(std::move(o));
    const net::SimStats up = l->outgoing_stats(), down = l->incoming_stats();
    o.emplace_back("sent", Value(static_cast<std::int64_t>(up.sent + down.sent)));
    o.emplace_back("lost", Value(static_cast<std::int64_t>(up.lost + up.burst_lost + up.queue_dropped + down.lost + down.burst_lost + down.queue_dropped)));
    o.emplace_back("duplicated", Value(static_cast<std::int64_t>(up.duplicated + down.duplicated)));
    o.emplace_back("reordered", Value(static_cast<std::int64_t>(up.reordered + down.reordered)));
    return Value(std::move(o));
}

Value types_json(const std::vector<replication::GhostTypeStats>& types) {
    Array a;
    for (const replication::GhostTypeStats& t : types) {
        Object o;
        o.emplace_back("name", Value(t.name));
        o.emplace_back("ghosts", Value(static_cast<std::int64_t>(t.ghosts)));
        o.emplace_back("bytes", Value(static_cast<std::int64_t>(t.bytes)));
        o.emplace_back("kbps", Value(t.kbps));
        a.emplace_back(Value(std::move(o)));
    }
    return Value(std::move(a));
}

std::string field_text(const replication::CorrectionField& f) { return f.type + " " + (f.component.empty() ? f.field : f.component + "." + f.field); }

Value status_json(Session& s) {
    Object o;
    EditorNetPlay* p = net_play(s);
    o.emplace_back("playing", Value(p != nullptr));
    if (s.play_starting()) o.emplace_back("starting", Value(s.play_note()));
    if (p == nullptr) return Value(std::move(o));
    LocalHost& h = p->host();
    o.emplace_back("content", Value(std::string(p->sea() ? "sea" : "scene")));
    o.emplace_back("paused", Value(p->paused));
    o.emplace_back("time_s", Value(static_cast<double>(p->now()) * 1e-9));
    o.emplace_back("view", Value(p->view() == 0 ? std::string("server") : h.client(p->view() - 1).name()));
    {
        replication::Session& sv = h.server();
        const replication::ServerReplication* r = sv.server();
        Object so;
        so.emplace_back("tick", Value(static_cast<std::int64_t>(r != nullptr ? r->tick().value : 0)));
        so.emplace_back("entities", Value(static_cast<std::int64_t>(sv.world().entity_count())));
        if (r != nullptr) {
            const replication::ServerStats& st = r->stats();
            so.emplace_back("world_space", Value(std::string(scene::world_space_name(r->world_space()))));
            so.emplace_back("connections", Value(static_cast<std::int64_t>(st.connections)));
            so.emplace_back("in_game", Value(static_cast<std::int64_t>(st.in_game)));
            so.emplace_back("ghosts", Value(static_cast<std::int64_t>(st.ghosts)));
            so.emplace_back("inputs_missing", Value(static_cast<std::int64_t>(st.inputs_missing)));
            so.emplace_back("inputs_neutral", Value(static_cast<std::int64_t>(st.inputs_neutral)));
            so.emplace_back("snapshot_bytes", Value(static_cast<std::int64_t>(st.snapshot_bytes)));
            so.emplace_back("send_ms", Value(st.send_ns * 1e-6));
            so.emplace_back("types", types_json(r->type_stats()));
        }
        o.emplace_back("server", Value(std::move(so)));
    }
    Array clients;
    for (std::size_t i = 0; i < h.client_count(); ++i) {
        replication::Session& c = h.client(i);
        const replication::ClientReplication* r = c.client();
        Object co;
        co.emplace_back("index", Value(static_cast<std::int64_t>(i)));
        co.emplace_back("name", Value(c.name()));
        co.emplace_back("link", link_json(h.link(i), i < p->profiles().size() ? p->profiles()[i] : std::string("none")));
        co.emplace_back("entities", Value(static_cast<std::int64_t>(c.world().entity_count())));
        if (r != nullptr) {
            const replication::ClientStats& st = r->stats();
            const scene::SceneOrigin* origin = scene::find_scene_origin(c.world());
            co.emplace_back("origin_shifts", Value(static_cast<std::int64_t>(origin != nullptr ? origin->moves : 0)));
            co.emplace_back("synchronised", Value(r->synchronised()));
            co.emplace_back("predicted_tick", Value(static_cast<std::int64_t>(r->predicted_tick().value)));
            co.emplace_back("ghosts", Value(static_cast<std::int64_t>(st.ghosts)));
            co.emplace_back("rtt_ms", Value(st.rtt_ms));
            co.emplace_back("interpolation_ticks", Value(st.interpolation_ticks));
            co.emplace_back("draw_between_steps", Value(r->config().draw_between_steps));
            co.emplace_back("jitter_ticks", Value(st.jitter_ticks));
            co.emplace_back("corrections", Value(static_cast<std::int64_t>(st.corrections)));
            co.emplace_back("resimulated_ticks", Value(static_cast<std::int64_t>(st.resimulated_ticks)));
            co.emplace_back("snapshot_bytes", Value(static_cast<std::int64_t>(st.snapshot_bytes)));
            co.emplace_back("command_slack", Value(st.command_slack));
            co.emplace_back("lead_ticks", Value(st.lead_ticks));
            co.emplace_back("skipped_ticks", Value(static_cast<std::int64_t>(st.skipped_ticks)));
            co.emplace_back("reconcile_skipped", Value(static_cast<std::int64_t>(st.reconcile_skipped)));
            co.emplace_back("ticks_unsent", Value(static_cast<std::int64_t>(st.ticks_unsent)));
            co.emplace_back("clock_error_ticks", Value(st.clock_error_ticks));
            co.emplace_back("clock_placements", Value(static_cast<std::int64_t>(st.clock_placements)));
            co.emplace_back("clock_margin_ticks", Value(st.clock_margin_ticks));
            co.emplace_back("step_pairs", Value(static_cast<std::int64_t>(st.step_pairs)));
            co.emplace_back("clock_locked", Value(st.clock_locked));
            co.emplace_back("clock_unlocked_frames", Value(static_cast<std::int64_t>(st.clock_unlocked_frames)));
            co.emplace_back("clock_placement_ticks", Value(st.clock_placement_ticks));
            // the three fields that decided most corrections (net.corrections prints the whole table)
            Array top;
            const std::vector<replication::CorrectionField> rows = r->correction_fields();
            for (std::size_t k = 0; k < rows.size() && k < 3; ++k) top.emplace_back(Value(field_text(rows[k]) + " " + std::to_string(rows[k].first)));
            co.emplace_back("corrected_fields", Value(std::move(top)));
        }
        clients.emplace_back(Value(std::move(co)));
    }
    o.emplace_back("clients", Value(std::move(clients)));
    return Value(std::move(o));
}

bool profile_arg(const CommandArgs& a, std::string& profile, std::string& error) {
    profile = a.str("profile", "none");
    net::SimProfile p;
    if (net::sim_profile(profile, p)) return true;
    error = "profile: one of";
    for (const std::string_view n : net::sim_profile_names()) error += " " + std::string(n);
    return false;
}

CommandResult net_play_start(Session& s, const CommandArgs& a) {
    if (s.playing()) return CommandResult::fail("already playing: stop play mode first");
    if (s.play_starting() || s.play_ready() || s.play_build() != 0 || s.play_waits()) return CommandResult::fail("a Play starts already; play.stop cancels it");
    if (std::optional<CommandResult> waits = s.after_read("net.play", a.params); waits.has_value()) return std::move(*waits);
    if (s.clearing_cache()) return CommandResult::fail("the project cache is being cleared: play when it is done");
    if (std::string absent; s.project() != nullptr && !assets::project_has_modules(s.project()->folder(), absent)) return CommandResult::fail(absent);
    std::uint64_t clients = 2, hz = 0, seed = 1;
    std::string error, profile;
    const std::uint32_t project_hz = s.project() != nullptr ? scene::project_base_rate(*s.project(), 30) : 30;
    if (!a.whole("clients", 2, 0, kMaxPlayClients, clients, error) || !a.whole("hz", std::min<std::uint64_t>(project_hz, 240), 1, 240, hz, error) || !a.whole("seed", 1, 0, kMaxWholeArg, seed, error))
        return CommandResult::fail(error);
    if (!profile_arg(a, profile, error)) return CommandResult::fail(error);
    const std::string content = a.str("content", "scene");
    if (content != "scene" && content != "sea") return CommandResult::fail("content: scene (the active scene) or sea (the built-in replication scene)");
    const OpenDocument* d = content == "scene" ? s.active() : nullptr;
    if (content == "scene" && (d == nullptr || s.project() == nullptr)) return CommandResult::fail("no active scene (content sea plays without one)");
    s.load_project_settings();
    LocalHostOptions o;
    o.clients = static_cast<std::uint32_t>(clients);
    o.hz = static_cast<std::uint32_t>(hz);
    o.profile = profile;
    o.seed = seed;
    o.thin = a.flag("thin");
    o.client.correction_log = a.flag("correction_log");
    o.client.draw_between_steps = a.flag("draw_between_steps", true);
    auto play = std::make_unique<EditorNetPlay>(std::move(o), d != nullptr ? d->name : std::string());
    if (d != nullptr && (s.in_window() || s.play_opens_beside())) {
        const bool client = !s.in_window();
        s.open_networked(std::move(play));
        CommandResult r = CommandResult::success(status_json(s));
        if (a.flag("wait") || client) r.later = [](Session& session, CommandResult& out) {
            if (session.play_starting() && session.net_play() == nullptr) return false;
            out = session.net_play() != nullptr ? CommandResult::success(status_json(session)) : CommandResult::fail(session.play_refusal());
            return true;
        };
        return r;
    }
    if (!play->open(s, 0, error) || !s.play_networked(std::move(play), error)) return CommandResult::fail(error);
    return CommandResult::success(status_json(s));
}

CommandResult net_play_status(Session& s, const CommandArgs&) { return CommandResult::success(status_json(s)); }

// Every client's correction table, or one client's; `reset` clears it after printing it.
CommandResult net_play_corrections(Session& s, const CommandArgs& a) {
    EditorNetPlay* p = net_play(s);
    if (p == nullptr) return CommandResult::fail("no multiplayer play (net.play)");
    LocalHost& h = p->host();
    std::size_t from = 0, to = h.client_count();
    if (a.get("client") != nullptr) {
        std::uint64_t i = 0;
        std::string error;
        if (!a.whole("client", 0, 0, kMaxPlayClients, i, error)) return CommandResult::fail(error);
        if (i >= h.client_count()) return CommandResult::fail("client: no client " + std::to_string(i));
        from = static_cast<std::size_t>(i);
        to = from + 1;
    }
    const bool reset = a.flag("reset");
    Array clients;
    for (std::size_t i = from; i < to; ++i) {
        replication::ClientReplication* r = h.client(i).client();
        if (r == nullptr) continue;
        Object co;
        co.emplace_back("index", Value(static_cast<std::int64_t>(i)));
        co.emplace_back("name", Value(h.client(i).name()));
        co.emplace_back("corrections", Value(static_cast<std::int64_t>(r->stats().corrections)));
        co.emplace_back("corrected_ghosts", Value(static_cast<std::int64_t>(r->stats().corrected_ghosts)));
        const std::vector<replication::CorrectionField> rows = r->correction_fields();
        Array out;
        for (const replication::CorrectionField& f : rows) {
            Object row;
            row.emplace_back("type", Value(f.type));
            row.emplace_back("component", Value(f.component));
            row.emplace_back("field", Value(f.field));
            row.emplace_back("first", Value(static_cast<std::int64_t>(f.first)));
            row.emplace_back("near_step", Value(static_cast<std::int64_t>(f.near_step)));
            row.emplace_back("max_difference", Value(f.max_difference));
            row.emplace_back("step", Value(f.step));
            out.emplace_back(Value(std::move(row)));
        }
        co.emplace_back("rows", Value(std::move(out)));
        co.emplace_back("table", Value(replication::correction_table_text(rows)));
        if (reset) r->reset_correction_fields();
        clients.emplace_back(Value(std::move(co)));
    }
    Object o;
    o.emplace_back("reset", Value(reset));
    o.emplace_back("clients", Value(std::move(clients)));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult net_play_view(Session& s, const CommandArgs& a) {
    EditorNetPlay* p = net_play(s);
    if (p == nullptr) return CommandResult::fail("no multiplayer play (net.play)");
    const Value* v = a.get("world");
    std::size_t view = 0;
    const std::string text = v != nullptr ? std::string(v->as_string()) : std::string();
    if (std::uint64_t i = 0; v != nullptr && v->is_number()) {
        std::string error;
        if (!a.whole("world", 0, 0, kMaxPlayClients, i, error)) return CommandResult::fail(error);
        view = static_cast<std::size_t>(i) + 1;
    } else if (!text.empty() && text.find_first_not_of("0123456789") == std::string::npos) {  // the schema's type: a client index as text
        const auto r = std::from_chars(text.data(), text.data() + text.size(), i);
        if (r.ec != std::errc() || i > kMaxPlayClients) return CommandResult::fail("world: no client " + text);
        view = static_cast<std::size_t>(i) + 1;
    } else if (a.str("world", "server") != "server") {
        return CommandResult::fail("world: server or a client index");
    }
    const std::size_t before = p->view();
    if (!p->set_view(view)) return CommandResult::fail("world: no client " + std::to_string(view - 1));
    if (view != before) s.begin_view_start();
    s.touch("play");
    return CommandResult::success(status_json(s));
}

CommandResult net_play_simulate(Session& s, const CommandArgs& a) {
    EditorNetPlay* p = net_play(s);
    if (p == nullptr) return CommandResult::fail("no multiplayer play (net.play)");
    std::uint64_t client = 0;
    std::string error;
    if (!a.whole("client", 0, 0, kMaxPlayClients, client, error)) return CommandResult::fail(error);
    if (client >= p->host().client_count()) return CommandResult::fail("client: no client " + std::to_string(client));
    const std::size_t idx = static_cast<std::size_t>(client);
    std::string name = a.str("profile", p->profiles()[idx]);
    net::SimProfile profile;
    if (!net::sim_profile(name, profile)) {
        if (!profile_arg(a, name, error)) return CommandResult::fail(error);
    }
    // single values on top of the named profile
    const bool custom = a.get("latency_ms") != nullptr || a.get("jitter_ms") != nullptr || a.get("loss") != nullptr || a.get("bandwidth_kbps") != nullptr;
    profile.latency_ms = std::clamp(a.num("latency_ms", profile.latency_ms), 0.0, 5000.0);
    profile.jitter_ms = std::clamp(a.num("jitter_ms", profile.jitter_ms), 0.0, 5000.0);
    profile.loss = std::clamp(a.num("loss", profile.loss), 0.0, 1.0);
    profile.bandwidth_kbps = std::max(a.num("bandwidth_kbps", profile.bandwidth_kbps), 0.0);
    if (!p->host().set_profile(idx, profile, profile)) return CommandResult::fail("client " + std::to_string(client) + " has no simulated link");
    p->profiles()[idx] = custom ? name + " (custom)" : name;
    return CommandResult::success(status_json(s));
}

CommandResult net_play_client(Session& s, const CommandArgs& a) {
    EditorNetPlay* p = net_play(s);
    if (p == nullptr) return CommandResult::fail("no multiplayer play (net.play)");
    const std::string op = a.str("op", "add");
    std::string error;
    if (op == "add") {
        if (p->host().client_count() >= kMaxPlayClients) return CommandResult::fail("at most " + std::to_string(kMaxPlayClients) + " clients");
        std::string profile;
        if (!profile_arg(a, profile, error)) return CommandResult::fail(error);
        p->add_client(profile);
    } else if (op == "remove") {
        std::uint64_t i = 0;
        if (!a.whole("client", 0, 0, kMaxPlayClients, i, error)) return CommandResult::fail(error);
        if (i >= p->host().client_count()) return CommandResult::fail("client: no client " + std::to_string(i));
        p->remove_client(static_cast<std::size_t>(i));
    } else {
        return CommandResult::fail("op: add or remove");
    }
    s.touch("play");
    return CommandResult::success(status_json(s));
}

bool whole_text(std::string_view x, std::uint64_t& out) {
    if (x.empty()) return false;
    const auto r = std::from_chars(x.data(), x.data() + x.size(), out);
    return r.ec == std::errc() && r.ptr == x.data() + x.size();
}

// an entity as an id or index:generation
bool entity_arg(const Value* v, ecs::Entity& e) {
    std::uint64_t id = 0;
    if (v == nullptr) return false;
    if (v->is_number() && v->as_double() > 0) {
        id = core::saturate_cast<std::uint64_t>(v->as_double());
    } else if (v->type() == core::json::Type::String) {
        const std::string& t = v->as_string();
        const std::size_t colon = t.find(':');
        if (colon == std::string::npos) {
            if (!whole_text(t, id)) return false;
        } else {
            std::uint64_t index = 0, generation = 0;
            if (!whole_text(std::string_view(t).substr(0, colon), index) || !whole_text(std::string_view(t).substr(colon + 1), generation) || index > 0xFFFFFFFFu ||
                generation == 0)
                return false;
            id = generation << 32 | index;
        }
    } else {
        return false;
    }
    e = ecs::Entity::from_id(id);
    return true;
}

std::string entity_text(ecs::Entity e) { return std::to_string(e.id() & 0xFFFFFFFFu) + ":" + std::to_string(e.id() >> 32); }

const char* mode_name(replication::NetGhostMode m) {
    return m == replication::NetGhostMode::Predicted ? "predicted" : m == replication::NetGhostMode::OwnerPredicted ? "owner predicted" : "interpolated";
}

Value vec3d_json(const core::Vec3d& v) {
    Array a;
    a.emplace_back(v.x);
    a.emplace_back(v.y);
    a.emplace_back(v.z);
    return Value(std::move(a));
}

Value ghost_json(const ecs::World& w, const replication::GhostInfo& g, ecs::Entity e, bool detail) {
    Object o;
    o.emplace_back("id", Value(static_cast<std::int64_t>(g.id)));
    o.emplace_back("entity", Value(entity_text(e)));
    o.emplace_back("type", Value(g.type));
    o.emplace_back("mode", Value(std::string(mode_name(g.mode))));
    o.emplace_back("owner", Value(static_cast<std::int64_t>(g.owner)));
    o.emplace_back("enabled", Value(g.enabled));
    if (w.alive(e))
        if (const scene::WorldPosition* wp = w.get_read<scene::WorldPosition>(e)) o.emplace_back("world_position", vec3d_json(wp->ecef));
    if (!detail) return Value(std::move(o));
    o.emplace_back("predicted", Value(g.predicted));
    o.emplace_back("version", Value(static_cast<std::int64_t>(g.version)));
    o.emplace_back("spawn_tick", Value(static_cast<std::int64_t>(g.spawn_tick.value)));
    o.emplace_back("newest_tick", Value(static_cast<std::int64_t>(g.newest_tick.value)));
    o.emplace_back("held", Value(static_cast<std::int64_t>(g.held)));
    o.emplace_back("capacity", Value(static_cast<std::int64_t>(g.capacity)));
    o.emplace_back("image_bytes", Value(static_cast<std::int64_t>(g.image_bytes)));
    Array conns;
    for (const replication::GhostConnectionInfo& c : g.connections) {
        Object co;
        co.emplace_back("connection", Value(static_cast<std::int64_t>(c.connection)));
        co.emplace_back("state", Value(std::string(c.state)));
        co.emplace_back("interest", Value(c.interest));
        co.emplace_back("acked_version", Value(static_cast<std::int64_t>(c.acked_version)));
        co.emplace_back("acked_tick", Value(static_cast<std::int64_t>(c.acked_tick.value)));
        co.emplace_back("priority", Value(static_cast<double>(c.priority)));
        conns.emplace_back(Value(std::move(co)));
    }
    o.emplace_back("connections", Value(std::move(conns)));
    return Value(std::move(o));
}

// The replication inspector: the ghosts of the viewed world, or one ghost with every connection's view of it.
CommandResult net_play_inspect(Session& s, const CommandArgs& a) {
    ecs::World* w = s.world();
    if (w == nullptr) return CommandResult::fail("not playing");
    const replication::ServerReplication* server = replication::server_of(*w);
    const replication::ClientReplication* client = replication::client_of(*w);
    if (server == nullptr && client == nullptr) return CommandResult::fail("the viewed world replicates nothing (net.play)");
    auto info = [&](ecs::Entity e) { return server != nullptr ? server->ghost_info(e) : client->ghost_info(e); };
    if (a.get("entity") == nullptr) {
        std::vector<ecs::Entity> list;
        ecs::Query q(*w, ecs::QueryDesc{{ecs::type_id<replication::NetGhost>()}, {ecs::type_id<replication::NetGhostPrefab>()}, {}, {}, false});
        q.each_chunk([&](ecs::ChunkView& v) { for (const ecs::Entity e : v.entities()) list.push_back(e); });
        Array ghosts;
        for (const ecs::Entity e : list)
            if (const replication::GhostInfo g = info(e); g.ghost) ghosts.emplace_back(ghost_json(*w, g, e, false));
        const scene::WorldSpace space = server != nullptr ? server->world_space() : client->world_space();
        const scene::SceneOrigin* origin = scene::find_scene_origin(*w);
        Object o;
        o.emplace_back("world", Value(std::string(server != nullptr ? "server" : "client")));
        o.emplace_back("world_space", Value(std::string(scene::world_space_name(space))));
        o.emplace_back("scene_origin", vec3d_json(origin != nullptr ? origin->ecef : core::Vec3d{}));
        o.emplace_back("origin_shifts", Value(static_cast<std::int64_t>(origin != nullptr ? origin->moves : 0)));
        o.emplace_back("ghosts", Value(std::move(ghosts)));
        return CommandResult::success(Value(std::move(o)));
    }
    ecs::Entity e{};
    if (!entity_arg(a.get("entity"), e)) return CommandResult::fail("entity: an id or index:generation");
    const replication::GhostInfo g = info(e);
    if (!g.ghost) return CommandResult::fail("entity " + entity_text(e) + " is no ghost of the viewed world");
    return CommandResult::success(ghost_json(*w, g, e, true));
}

constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kInspect[] = {{"entity", "string", "a ghost of the viewed world: its id or index:generation; absent: every ghost", false}};
constexpr CommandParam kPlay[] = {
    {"clients", "number", "clients besides the server (default 2, up to 32)", false},
    {"profile", "string", "the network simulator profile of every client: none (default), lan, wifi, d21, mobile, congested, hostile", false},
    {"content", "string", "scene (default): every world instantiates the active scene, a client without its ghosts; sea: the built-in replication scene", false},
    {"hz", "number", "the simulation rate of every world (default the project's time.base_rate_hz, at most 240, and 30 without one)", false},
    {"thin", "bool", "thin clients: no prediction, no presentation (load tests)", false},
    {"seed", "number", "the simulators' random seed (default 1)", false},
    {"correction_log", "bool", "every client logs a line per correction of a predicted ghost: the first differing field with both values (manual 27)", false},
    {"draw_between_steps", "bool", "every client draws its ghosts between two steps (default); false: where the last step left them (manual 27)", false},
    {"wait", "bool", "in a window: answer once the worlds are up and it plays, or it was refused (default false: `starting` says how far it is)", false}};
constexpr CommandParam kCorrections[] = {
    {"client", "number", "a client index; absent: every client", false},
    {"reset", "bool", "clear the table after printing it", false}};
constexpr CommandParam kView[] = {{"world", "string", "server (default) or a client index: the world the viewport, the inspector and the play commands see", false}};
constexpr CommandParam kSimulate[] = {
    {"client", "number", "the client index (default 0)", false},
    {"profile", "string", "a named profile to start from (default the client's current one)", false},
    {"latency_ms", "number", "one-way latency on top of the profile", false},
    {"jitter_ms", "number", "uniform extra delay", false},
    {"loss", "number", "loss probability per datagram, 0 to 1", false},
    {"bandwidth_kbps", "number", "the link's rate, 0 unlimited", false}};
constexpr CommandParam kClient[] = {
    {"op", "string", "add (default) or remove", false},
    {"client", "number", "the client index to remove", false},
    {"profile", "string", "the network simulator profile of an added client (default none)", false}};
}  // namespace

void link_net_editor_commands() noexcept {}

replication::Session* play_server_session(Session& s) {
    EditorNetPlay* p = net_play(s);
    return p != nullptr ? &p->host().server() : nullptr;
}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("net.play", "Multiplayer Play", "Play", "", "starts play mode as a server and clients in this process, each client behind a network simulator (manual 27)", kPlay, &net_play_start, false, false, true, Runs);
JAGE_EDITOR_COMMAND("net.status", "Multiplayer Status", "Play", "", "the server and every client of multiplayer play: ticks, ghosts, round trip, corrections and the fields that decided most of them, bytes per ghost type, link losses, missed inputs, the client clock's skips, error, lock, placements and step pairs", kNoParams, &net_play_status, false, false, false, None);
JAGE_EDITOR_COMMAND("net.corrections", "Correction Table", "Play", "", "each client's correction table: per ghost type, component and field the corrections it decided first, those near the step, the largest difference; reset clears it", kCorrections, &net_play_corrections, false, false, false, None);
JAGE_EDITOR_COMMAND("net.view", "View Multiplayer World", "Play", "", "picks the world of multiplayer play the viewport, the inspector and the play commands see", kView, &net_play_view, false, false, true, None);
JAGE_EDITOR_COMMAND("net.simulate", "Network Simulator", "Play", "", "changes the network simulator of a client while it plays: a named profile and single values on top", kSimulate, &net_play_simulate, false, false, true, None);
JAGE_EDITOR_COMMAND("net.inspect", "Replication Inspector", "Play", "", "the ghosts of the viewed world, or one ghost: id, type, mode, owner, enable bit, versions and each connection's state, interest, acknowledged version and priority", kInspect, &net_play_inspect, false, false, false, None);
JAGE_EDITOR_COMMAND("net.client", "Add or Remove Client", "Play", "", "adds a client to multiplayer play or removes one, as a player joining or leaving", kClient, &net_play_client, false, false, true, Runs);
