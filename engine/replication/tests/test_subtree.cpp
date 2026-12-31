#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/extract.hpp"
#include "jage/replication/hosting.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/test/loopback.hpp"
#include "jage/test/test.hpp"

using namespace jage;
using namespace jage::replication;
using jage::test::check;

namespace {

struct CapturedDiag {
    core::Severity severity = core::Severity::Info;
    std::string subsystem;
    std::string message;
};

void capture_diag_cb(const core::Diagnostic& d, void* user) {
    static_cast<std::vector<CapturedDiag>*>(user)->push_back(CapturedDiag{d.severity, std::string(d.subsystem), std::string(d.message)});
}

struct DiagCapture {
    std::vector<CapturedDiag> entries;
    core::DiagnosticSink prev = nullptr;
    void* prev_user = nullptr;
    DiagCapture() {
        prev = core::diagnostic_sink(&prev_user);
        core::set_diagnostic_sink(&capture_diag_cb, &entries);
    }
    ~DiagCapture() { core::set_diagnostic_sink(prev, prev_user); }
    DiagCapture(const DiagCapture&) = delete;
    DiagCapture& operator=(const DiagCapture&) = delete;
};

constexpr std::int64_t kFrame = 1'000'000'000 / 60;
constexpr std::uint64_t kSailMesh = 0x1111222233334444ull;
constexpr std::uint64_t kSailMaterial = 0x5555666677778888ull;

void step_host(LocalHost& host, std::int64_t& now, double seconds) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        host.update(now);
    }
}

void step_sessions(std::int64_t& now, double seconds, std::initializer_list<Session*> sessions) {
    const std::int64_t end = now + static_cast<std::int64_t>(seconds * 1e9);
    while (now < end) {
        now += kFrame;
        for (Session* s : sessions) s->update(now);
    }
}

// Frames on the real clock until done holds: a UDP datagram reaches its socket after the frame that sent it.
bool step_sessions_until(std::int64_t& now, const std::function<bool()>& done, std::initializer_list<Session*> sessions) {
    return test::step_real_until(now, [&](std::int64_t at) { for (Session* s : sessions) s->update(at); }, done);
}

std::uint64_t ghost_type_hash(std::string_view name) noexcept {
    return core::fnv1a64(name) & ~(std::uint64_t{1} << 63);
}

std::vector<ecs::Entity> live_mesh_renderers(ecs::World& w) {
    std::vector<ecs::Entity> out;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<renderer::MeshRenderer>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto ents = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i)
            if (v.enabled(i)) out.push_back(ents[i]);
    });
    return out;
}

std::vector<ecs::Entity> live_ghosts(ecs::World& w) {
    std::vector<ecs::Entity> out;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        const auto ents = v.entities();
        for (std::uint32_t i = 0; i < v.count; ++i) out.push_back(ents[i]);
    });
    return out;
}

ecs::Entity first_player_ghost(ecs::World& w) {
    ecs::Entity found{};
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<NetActor>(), ecs::type_id<NetGhost>()}, {ecs::type_id<NetGhostPrefab>(), ecs::type_id<scene::PrefabTemplate>()}, {}, {}, false});
    q.each_chunk([&](ecs::ChunkView& v) {
        if (!found.valid() && v.count != 0) found = v.entities()[0];
    });
    return found;
}

std::vector<renderer::ExtractedInstance> extract_instances(ecs::World& w) {
    renderer::Extractor extractor;
    std::vector<renderer::ExtractedInstance> instances;
    std::vector<renderer::ExtractedLight> lights;
    renderer::ExtractedCamera cam;
    (void)extractor.extract(w, instances, lights, cam, true);
    return instances;
}

// Builds a NetPlayerPrefab root with one child carrying a MeshRenderer at local offset (1.5, 3, -0.5).
ecs::Entity register_sloop_prefab(Session& s, bool as_player_prefab = true) {
    renderer::link_renderer_components();
    ecs::World& w = s.world();
    const ecs::Entity root = w.create<scene::Transform, NetActor>();
    const ecs::Entity sail = w.create<scene::Transform, renderer::MeshRenderer>();
    *w.get<scene::Transform>(sail) = scene::Transform::from_position({1.5f, 3.0f, -0.5f});
    renderer::MeshRenderer* mr = w.get<renderer::MeshRenderer>(sail);
    mr->mesh.id = kSailMesh;
    mr->material.id = kSailMaterial;
    check(ecs::set_parent(w, sail, root), "prefab sail parents under root");
    GhostConfig cfg;
    cfg.name = "subtree.sloop";
    cfg.mode = NetGhostMode::OwnerPredicted;
    if (s.server() != nullptr) {
        check(s.server()->register_prefab(root, cfg), "server registers sloop prefab");
        if (as_player_prefab) {
            const ecs::Entity holder = w.create<NetPlayerPrefab>();
            w.get<NetPlayerPrefab>(holder)->prefab = schema::EntityRef{root.id()};
        }
    } else {
        check(s.client()->register_prefab(root, cfg), "client registers sloop prefab");
    }
    return root;
}

bool near(float a, float b, float eps = 0.01f) noexcept { return std::fabs(a - b) <= eps; }

}  // namespace

// Rule (a): a NetPlayerPrefab with a child MeshRenderer spawns the child with its parent, local transform and renderer on server and client; the child is not a ghost.
JAGE_TEST(subtree, a_net_player_prefab_spawns_its_child_mesh_renderer_on_server_and_client) {
    renderer::link_renderer_components();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.setup = [](Session& s) {
        if (s.server() != nullptr) check(host(s, "subtree"), "hosted server");
        else check(join(s), "joined client");
        (void)register_sloop_prefab(s);
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    // before spawn: the template's child is disabled and extracts nothing
    check(extract_instances(sw).empty() && extract_instances(cw).empty(), "prefab template child does not draw before spawn");

    step_host(host, now, 0.5);
    const ecs::Entity s_root = first_player_ghost(sw);
    const ecs::Entity c_root = first_player_ghost(cw);
    check(sw.alive(s_root) && cw.alive(c_root), "player ghost spawned on server and client");

    sw.get<scene::Transform>(s_root)->position = {10.0f, 0.0f, 20.0f};
    step_host(host, now, 0.3);

    const auto s_kids = ecs::children_of(sw, s_root);
    const auto c_kids = ecs::children_of(cw, c_root);
    check(s_kids.size() == 1 && c_kids.size() == 1, "spawned root has one child on server and client");
    if (s_kids.size() != 1 || c_kids.size() != 1) return;

    const ecs::Entity s_sail = ecs::Entity::from_id(s_kids[0].id);
    const ecs::Entity c_sail = ecs::Entity::from_id(c_kids[0].id);
    check(ecs::parent_of(sw, s_sail) == s_root && ecs::parent_of(cw, c_sail) == c_root, "child parent link points at spawned root");
    check(!sw.has<NetGhost>(s_sail) && !cw.has<NetGhost>(c_sail), "visual child is not a ghost of its own");
    check(live_ghosts(sw).size() == 1 && live_ghosts(cw).size() == 1, "only the root is a ghost on server and client");

    const scene::Transform* s_tr = sw.get_read<scene::Transform>(s_sail);
    const scene::Transform* c_tr = cw.get_read<scene::Transform>(c_sail);
    check(s_tr != nullptr && c_tr != nullptr && near(s_tr->position.x, 1.5f) && near(s_tr->position.y, 3.0f) && near(s_tr->position.z, -0.5f) &&
              near(c_tr->position.x, 1.5f) && near(c_tr->position.y, 3.0f) && near(c_tr->position.z, -0.5f),
          "child keeps its local transform on server and client");

    const auto s_draws = extract_instances(sw);
    const auto c_draws = extract_instances(cw);
    check(s_draws.size() == 1 && c_draws.size() == 1, "child mesh renderer extracts once on server and client");
    if (s_draws.size() == 1 && c_draws.size() == 1) {
        const schema::Vec3 sp{s_draws[0].world.at(0, 3), s_draws[0].world.at(1, 3), s_draws[0].world.at(2, 3)};
        const schema::Vec3 cp{c_draws[0].world.at(0, 3), c_draws[0].world.at(1, 3), c_draws[0].world.at(2, 3)};
        check(s_draws[0].entity == s_sail && s_draws[0].mesh_key == kSailMesh && s_draws[0].material_key == kSailMaterial, "server extracts the spawned sail");
        check(c_draws[0].entity == c_sail && c_draws[0].mesh_key == kSailMesh && c_draws[0].material_key == kSailMaterial, "client extracts the spawned sail");
        check(near(sp.x, 11.5f) && near(sp.y, 3.0f) && near(sp.z, 19.5f), "server child world matrix composes root and child");
        check(near(cp.x, 11.5f) && near(cp.y, 3.0f) && near(cp.z, 19.5f), "client child world matrix composes root and child");
    }
}

// Rule (b): despawning removes the whole nested subtree on server and client, and expired predicted spawns remove their subtree too.
JAGE_TEST(subtree, despawn_removes_the_whole_subtree_on_server_and_client) {
    renderer::link_renderer_components();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.server.enter_radius = -1.0f;
    o.setup = [](Session& s) {
        ecs::World& w = s.world();
        if (s.client() != nullptr) w.add(s.client()->connection(), ecs::type_id<NetInGame>());
        const ecs::Entity root = w.create<scene::Transform>();
        const ecs::Entity mast = w.create<scene::Transform>();
        const ecs::Entity sail = w.create<scene::Transform, renderer::MeshRenderer>();
        *w.get<scene::Transform>(mast) = scene::Transform::from_position({0.0f, 2.0f, 0.0f});
        *w.get<scene::Transform>(sail) = scene::Transform::from_position({0.0f, 1.5f, 0.5f});
        w.get<renderer::MeshRenderer>(sail)->mesh.id = kSailMesh;
        w.get<renderer::MeshRenderer>(sail)->material.id = kSailMaterial;
        check(ecs::set_parent(w, mast, root) && ecs::set_parent(w, sail, mast), "nested prefab hierarchy builds");
        GhostConfig cfg;
        cfg.name = "subtree.brig";
        cfg.mode = NetGhostMode::Interpolated;
        if (s.server() != nullptr) check(s.server()->register_prefab(root, cfg), "server registers brig");
        else check(s.client()->register_prefab(root, cfg), "client registers brig");
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();
    step_host(host, now, 0.4);

    const ecs::Entity s_root = host.server().server()->spawn(ghost_type_hash("subtree.brig"), 0);
    step_host(host, now, 0.3);
    const auto s_masts = ecs::children_of(sw, s_root);
    check(s_masts.size() == 1, "server brig has mast");
    const ecs::Entity s_mast = s_masts.empty() ? ecs::kNullEntity : ecs::Entity::from_id(s_masts[0].id);
    const auto s_sails = ecs::children_of(sw, s_mast);
    check(s_sails.size() == 1, "server mast has sail");
    const ecs::Entity s_sail = s_sails.empty() ? ecs::kNullEntity : ecs::Entity::from_id(s_sails[0].id);

    const auto c_ghosts = live_ghosts(cw);
    check(c_ghosts.size() == 1, "client received brig ghost");
    const ecs::Entity c_root = c_ghosts.empty() ? ecs::kNullEntity : c_ghosts[0];
    const auto c_masts = ecs::children_of(cw, c_root);
    check(c_masts.size() == 1, "client brig has mast");
    const ecs::Entity c_mast = c_masts.empty() ? ecs::kNullEntity : ecs::Entity::from_id(c_masts[0].id);
    const auto c_sails = ecs::children_of(cw, c_mast);
    check(c_sails.size() == 1, "client mast has sail");
    const ecs::Entity c_sail = c_sails.empty() ? ecs::kNullEntity : ecs::Entity::from_id(c_sails[0].id);
    check(extract_instances(sw).size() == 1 && extract_instances(cw).size() == 1, "nested sail draws on both sides");

    ecs::destroy_subtree(sw, s_root);
    step_host(host, now, 0.3);
    check(!sw.alive(s_root) && !sw.alive(s_mast) && !sw.alive(s_sail), "server despawn removes root, mast and sail");
    check(!cw.alive(c_root) && !cw.alive(c_mast) && !cw.alive(c_sail), "client despawn removes root, mast and sail");
    check(extract_instances(sw).empty() && extract_instances(cw).empty(), "no orphaned mesh renderer stays after despawn");

    // predicted spawn on client gets its subtree and drops it when unmatched
    const ecs::Entity pred = host.client(0).client()->spawn_predicted(ghost_type_hash("subtree.brig"));
    check(cw.alive(pred) && ecs::children_of(cw, pred).size() == 1, "predicted spawn carries its subtree");
    const ecs::Entity pred_mast = ecs::children_of(cw, pred).empty() ? ecs::kNullEntity : ecs::Entity::from_id(ecs::children_of(cw, pred)[0].id);
    const ecs::Entity pred_sail = ecs::children_of(cw, pred_mast).empty() ? ecs::kNullEntity : ecs::Entity::from_id(ecs::children_of(cw, pred_mast)[0].id);
    check(cw.alive(pred_sail) && extract_instances(cw).size() == 1, "predicted spawn sail draws");
    step_host(host, now, 0.6);
    check(!cw.alive(pred) && !cw.alive(pred_mast) && !cw.alive(pred_sail) && extract_instances(cw).empty(), "expired predicted spawn removes its whole subtree");
}

// Rule (b): held state, server switch (stand-in drop) and reconnect never double the children.
JAGE_TEST(subtree, hold_switch_and_reconnect_do_not_double_children) {
    renderer::link_renderer_components();
    std::int64_t now = 0;
    auto make_server = [&] {
        SessionOptions so;
        so.role = NetRole::Server;
        so.clock = [&now] { return now; };
        auto s = std::make_unique<Session>(so);
        std::string err;
        check(s->listen_udp(net::Address::ipv4(127, 0, 0, 1, 0), err), "server listens: " + err);
        check(host(*s, "subtree"), "hosted server");
        (void)register_sloop_prefab(*s);
        return s;
    };
    auto server_a = make_server();
    auto server_b = make_server();

    SessionOptions co;
    co.role = NetRole::Client;
    co.clock = [&now] { return now; };
    Session client(co);
    check(join(client), "joined client");
    (void)register_sloop_prefab(client);

    auto token_for = [](const Session& s) {
        std::uint8_t tok[net::kConnectTokenBytes] = {};
        std::string err;
        const net::TokenKey tk{kLocalKeyId, local_token_key()};
        check(issue_ticket(tk, s.listen_address(), NetTicket{1, 101, 0}, 60, tok, err), "ticket issued: " + err);
        return std::vector<std::uint8_t>(tok, tok + sizeof tok);
    };

    std::string err;
    check(client.connect_udp(token_for(*server_a), err), "client connects to server A: " + err);
    check(step_sessions_until(now, [&] { return !live_mesh_renderers(client.world()).empty(); }, {server_a.get(), &client}), "the client's body arrives from server A");
    step_sessions(now, 0.5, {server_a.get(), &client});
    const ecs::Entity a_root = first_player_ghost(server_a->world());
    check(server_a->world().alive(a_root) && live_mesh_renderers(server_a->world()).size() == 1, "server A has one sail");
    check(live_mesh_renderers(client.world()).size() == 1 && extract_instances(client.world()).size() == 1, "client has one sail on server A");

    // held state on server (handover pause and resume): children stay intact and never double
    server_a->world().set_enabled(a_root, false);
    server_a->server()->hold(a_root, true);
    step_sessions(now, 0.2, {server_a.get(), &client});
    server_a->world().set_enabled(a_root, true);
    server_a->server()->hold(a_root, false);
    step_sessions(now, 0.2, {server_a.get(), &client});
    check(ecs::children_of(server_a->world(), a_root).size() == 1 && live_mesh_renderers(server_a->world()).size() == 1, "held and resumed ghost keeps one child on server");
    check(live_mesh_renderers(client.world()).size() == 1 && extract_instances(client.world()).size() == 1, "held and resumed ghost keeps one child on client");

    // server switch (stand-in -> new server's body replaces stand-in without leaving orphaned children)
    check(client.switch_server(token_for(*server_b), err), "client switches to server B: " + err);
    check(live_mesh_renderers(client.world()).size() == 1, "stand-in keeps its child during switch");
    const auto switched = [&] {
        ecs::Query stand_ins(client.world(), ecs::QueryDesc{{ecs::type_id<NetStandIn>()}, {}, {}, {}, false});
        return stand_ins.entity_count() == 0 && client.world().alive(first_player_ghost(client.world()));
    };
    check(step_sessions_until(now, switched, {server_a.get(), server_b.get(), &client}), "server B's body replaces the stand-in");
    step_sessions(now, 0.6, {server_a.get(), server_b.get(), &client});
    const ecs::Entity b_root = first_player_ghost(server_b->world());
    const ecs::Entity c_root = first_player_ghost(client.world());
    check(server_b->world().alive(b_root) && client.world().alive(c_root), "body spawned on server B and client");
    check(live_mesh_renderers(client.world()).size() == 1 && extract_instances(client.world()).size() == 1, "switch drops stand-in subtree and does not double children");

    // disconnect and reconnect: client despawns old subtree; server B despawns the old body and admits one fresh body on reconnect
    client.disconnect();
    ecs::destroy_subtree(server_b->world(), b_root);
    check(step_sessions_until(now, [&] { return live_mesh_renderers(client.world()).empty(); }, {server_b.get(), &client}), "the client's close despawns its subtree");
    step_sessions(now, 0.2, {server_b.get(), &client});
    check(live_mesh_renderers(client.world()).empty() && extract_instances(client.world()).empty(), "disconnect removes client subtree");
    check(client.connect_udp(token_for(*server_b), err), "client reconnects to server B: " + err);
    check(step_sessions_until(now, [&] { return !live_mesh_renderers(client.world()).empty(); }, {server_b.get(), &client}), "the fresh body arrives from server B");
    step_sessions(now, 0.5, {server_b.get(), &client});
    const ecs::Entity c_rejoined = first_player_ghost(client.world());
    check(client.world().alive(c_rejoined) && ecs::children_of(client.world(), c_rejoined).size() == 1, "reconnected player has one child");
    check(live_mesh_renderers(client.world()).size() == 1 && extract_instances(client.world()).size() == 1, "reconnect does not double children");
}

// A ghost is a root: register_prefab refuses any prefab carrying NetGhost on a descendant, and children travel with their root under interest.
JAGE_TEST(subtree, register_prefab_refuses_a_net_ghost_descendant_and_children_travel_with_their_root) {
    renderer::link_renderer_components();
    std::int64_t now = 0;
    LocalHostOptions o;
    o.clients = 1;
    o.profile = "lan";
    o.clock = [&now] { return now; };
    o.server.enter_radius = 40.0f;
    o.server.leave_radius = 50.0f;
    o.setup = [](Session& s) {
        if (s.server() != nullptr) check(host(s, "subtree"), "hosted server");
        else check(join(s), "joined client");
        (void)register_sloop_prefab(s);

        ecs::World& w = s.world();
        const ecs::Entity root = w.create<scene::Transform>();
        const ecs::Entity hull = w.create<scene::Transform, renderer::MeshRenderer>();
        *w.get<scene::Transform>(hull) = scene::Transform::from_position({0.0f, 1.0f, 0.0f});
        w.get<renderer::MeshRenderer>(hull)->mesh.id = kSailMesh;
        w.get<renderer::MeshRenderer>(hull)->material.id = kSailMaterial;
        const ecs::Entity deck = w.create<scene::Transform, renderer::MeshRenderer>();
        *w.get<scene::Transform>(deck) = scene::Transform::from_position({0.0f, 2.0f, 1.0f});
        w.get<renderer::MeshRenderer>(deck)->mesh.id = kSailMesh + 1;
        w.get<renderer::MeshRenderer>(deck)->material.id = kSailMaterial;
        check(ecs::set_parent(w, hull, root) && ecs::set_parent(w, deck, root), "hull and deck parent under gunboat prefab");
        GhostConfig cfg;
        cfg.name = "subtree.gunboat";
        cfg.mode = NetGhostMode::Interpolated;
        if (s.server() != nullptr) check(s.server()->register_prefab(root, cfg), "server registers gunboat");
        else check(s.client()->register_prefab(root, cfg), "client registers gunboat");
    };
    LocalHost host(o);
    ecs::World& sw = host.server().world();
    ecs::World& cw = host.client(0).world();

    // Direct child and nested grandchild with NetGhost are refused on both server and client with an Error naming the rule.
    auto check_refusal = [](Session& s, bool nested, const char* name) {
        ecs::World& w = s.world();
        const ecs::Entity bad_root = w.create<scene::Transform>();
        const ecs::Entity mid = w.create<scene::Transform>();
        const ecs::Entity marked = w.create<scene::Transform, NetGhost>();
        if (nested) check(ecs::set_parent(w, mid, bad_root) && ecs::set_parent(w, marked, mid), "nested NetGhost prefab builds");
        else check(ecs::set_parent(w, marked, bad_root), "child NetGhost prefab builds");
        GhostConfig cfg;
        cfg.name = name;
        cfg.mode = NetGhostMode::Interpolated;
        DiagCapture diag;
        const bool ok = s.server() != nullptr ? s.server()->register_prefab(bad_root, cfg) : s.client()->register_prefab(bad_root, cfg);
        check(!ok, std::string(name) + " is refused by register_prefab");
        check(!w.has<NetGhostPrefab>(bad_root), std::string(name) + " root is not marked as registered prefab");
        bool saw_rule_error = false;
        for (const CapturedDiag& d : diag.entries) {
            if (d.severity == core::Severity::Error && d.subsystem == "replication" &&
                d.message.find("a ghost is a root") != std::string::npos &&
                d.message.find("NetGhost") != std::string::npos &&
                d.message.find("descendant") != std::string::npos) {
                saw_rule_error = true;
            }
        }
        check(saw_rule_error, std::string(name) + " emits Error naming the root-only NetGhost rule");
        if (s.server() != nullptr) {
            const std::uint64_t h = ghost_type_hash(name);
            check(!s.server()->prefab(h).valid() && !s.server()->spawn(h, 0).valid(), std::string(name) + " cannot be spawned");
        }
        ecs::destroy_subtree(w, bad_root);
    };
    check_refusal(host.server(), false, "subtree.bad_server_child");
    check_refusal(host.server(), true, "subtree.bad_server_grandchild");
    check_refusal(host.client(0), false, "subtree.bad_client_child");
    check_refusal(host.client(0), true, "subtree.bad_client_grandchild");

    // Reverse registration order: registering a parent prefab first and then a child or grandchild template must also be refused.
    auto check_ancestor_refusal = [](Session& s, const char* parent_name, const char* child_name, const char* grand_name) {
        ecs::World& w = s.world();
        const ecs::Entity ship = w.create<scene::Transform>();
        const ecs::Entity turret = w.create<scene::Transform>();
        const ecs::Entity barrel = w.create<scene::Transform>();
        check(ecs::set_parent(w, turret, ship) && ecs::set_parent(w, barrel, turret), "ancestor refusal hierarchy builds");
        GhostConfig pcfg;
        pcfg.name = parent_name;
        pcfg.mode = NetGhostMode::Interpolated;
        const bool parent_ok = s.server() != nullptr ? s.server()->register_prefab(ship, pcfg) : s.client()->register_prefab(ship, pcfg);
        check(parent_ok, std::string(parent_name) + " registers as root prefab");
        auto try_sub = [&](ecs::Entity sub, const char* name) {
            GhostConfig scfg;
            scfg.name = name;
            scfg.mode = NetGhostMode::Interpolated;
            DiagCapture diag;
            const bool ok = s.server() != nullptr ? s.server()->register_prefab(sub, scfg) : s.client()->register_prefab(sub, scfg);
            check(!ok, std::string(name) + " is refused when an ancestor is a ghost prefab");
            check(!w.has<NetGhost>(sub) && !w.has<NetGhostPrefab>(sub), std::string(name) + " does not receive NetGhost or NetGhostPrefab");
            bool saw_rule_error = false;
            for (const CapturedDiag& d : diag.entries) {
                if (d.severity == core::Severity::Error && d.subsystem == "replication" &&
                    d.message.find("a ghost is a root") != std::string::npos &&
                    d.message.find("ancestor") != std::string::npos) {
                    saw_rule_error = true;
                }
            }
            check(saw_rule_error, std::string(name) + " emits Error naming the root-only ancestor rule");
            if (s.server() != nullptr) {
                const std::uint64_t h = ghost_type_hash(name);
                check(!s.server()->prefab(h).valid() && !s.server()->spawn(h, 0).valid(), std::string(name) + " cannot be spawned");
            }
        };
        try_sub(turret, child_name);
        try_sub(barrel, grand_name);
        ecs::destroy_subtree(w, ship);
    };
    check_ancestor_refusal(host.server(), "subtree.anc_srv_root", "subtree.anc_srv_child", "subtree.anc_srv_grand");
    check_ancestor_refusal(host.client(0), "subtree.anc_cli_root", "subtree.anc_cli_child", "subtree.anc_cli_grand");

    step_host(host, now, 0.5);
    check(live_ghosts(sw).size() == 1 && live_ghosts(cw).size() == 1, "player ghost admitted at origin with interest on");
    check(live_mesh_renderers(cw).size() == 1, "client draws only its own player sail initially");

    // Spawn gunboat outside interest radius: neither root nor children appear on client.
    const ecs::Entity s_boat = host.server().server()->spawn(ghost_type_hash("subtree.gunboat"), 0);
    check(sw.alive(s_boat), "gunboat spawned on server");
    sw.get<scene::Transform>(s_boat)->position = {200.0f, 0.0f, 0.0f};
    step_host(host, now, 0.4);
    check(live_ghosts(sw).size() == 2 && live_mesh_renderers(sw).size() == 3, "server holds player and gunboat subtrees");
    check(live_ghosts(cw).size() == 1 && live_mesh_renderers(cw).size() == 1, "out-of-interest gunboat and its children stay off client");

    // Move gunboat inside enter_radius: root and both children spawn on client at composed world positions.
    sw.get<scene::Transform>(s_boat)->position = {10.0f, 0.0f, 5.0f};
    step_host(host, now, 0.4);
    check(live_ghosts(cw).size() == 2 && live_mesh_renderers(cw).size() == 3, "in-interest gunboat spawns with both visual children on client");
    const auto c_draws = extract_instances(cw);
    bool saw_hull = false, saw_deck = false;
    for (const renderer::ExtractedInstance& inst : c_draws) {
        const schema::Vec3 pos{inst.world.at(0, 3), inst.world.at(1, 3), inst.world.at(2, 3)};
        if (inst.mesh_key == kSailMesh && near(pos.x, 10.0f) && near(pos.y, 1.0f) && near(pos.z, 5.0f)) saw_hull = true;
        if (inst.mesh_key == kSailMesh + 1 && near(pos.x, 10.0f) && near(pos.y, 2.0f) && near(pos.z, 6.0f)) saw_deck = true;
    }
    check(saw_hull && saw_deck, "client children compose root world position under interest");

    // Move gunboat beyond leave_radius: client despawns root and both children cleanly.
    sw.get<scene::Transform>(s_boat)->position = {200.0f, 0.0f, 0.0f};
    step_host(host, now, 0.4);
    check(live_ghosts(cw).size() == 1 && live_mesh_renderers(cw).size() == 1, "leaving interest removes gunboat and its children on client");
    check(live_ghosts(sw).size() == 2 && live_mesh_renderers(sw).size() == 3, "server keeps gunboat subtree while out of client interest");
}

// Rule (c): entity creation order of the subtree is fixed (the prefab's order), so two runs with the same inputs produce identical entity ids.
JAGE_TEST(subtree, subtree_spawn_entity_creation_order_is_deterministic) {
    renderer::link_renderer_components();
    auto run_once = [](std::vector<std::uint64_t>& server_ids, std::vector<std::uint64_t>& client_ids) {
        std::int64_t now = 0;
        LocalHostOptions o;
        o.clients = 1;
        o.profile = "lan";
        o.clock = [&now] { return now; };
        o.server.enter_radius = -1.0f;
        o.setup = [](Session& s) {
            ecs::World& w = s.world();
            if (s.client() != nullptr) w.add(s.client()->connection(), ecs::type_id<NetInGame>());
            const ecs::Entity root = w.create<scene::Transform, NetActor>();
            const ecs::Entity a = w.create<scene::Transform, renderer::MeshRenderer>();
            const ecs::Entity a1 = w.create<scene::Transform>();
            const ecs::Entity b = w.create<scene::Transform, renderer::MeshRenderer>();
            check(ecs::set_parent(w, a, root) && ecs::set_parent(w, a1, a) && ecs::set_parent(w, b, root), "deterministic prefab hierarchy builds");
            GhostConfig cfg;
            cfg.name = "subtree.det";
            cfg.mode = NetGhostMode::Interpolated;
            if (s.server() != nullptr) check(s.server()->register_prefab(root, cfg), "server registers det");
            else check(s.client()->register_prefab(root, cfg), "client registers det");
        };
        LocalHost host(o);
        step_host(host, now, 0.4);
        const ecs::Entity s_root = host.server().server()->spawn(ghost_type_hash("subtree.det"), 0);
        step_host(host, now, 0.3);
        const ecs::Entity c_root = first_player_ghost(host.client(0).world());
        auto collect_ids = [](const ecs::World& w, ecs::Entity r, std::vector<std::uint64_t>& out) {
            auto walk = [&](auto&& self, ecs::Entity e) -> void {
                if (!w.alive(e)) return;
                out.push_back(e.id());
                for (const schema::EntityRef c : ecs::children_of(w, e)) self(self, ecs::Entity::from_id(c.id));
            };
            walk(walk, r);
        };
        collect_ids(host.server().world(), s_root, server_ids);
        collect_ids(host.client(0).world(), c_root, client_ids);
    };

    std::vector<std::uint64_t> s1, c1, s2, c2;
    run_once(s1, c1);
    run_once(s2, c2);
    check(s1.size() == 4 && c1.size() == 4, "all four subtree entities created on both sides");
    check(s1.size() == 4 && s1[0] < s1[1] && s1[1] < s1[2] && s1[2] < s1[3], "server copies ascend in prefab pre-order (root, a, a1, b)");
    check(c1.size() == 4 && c1[0] < c1[1] && c1[1] < c1[2] && c1[2] < c1[3], "client copies ascend in prefab pre-order (root, a, a1, b)");
    check(s1 == s2, "server subtree entity ids are identical across two runs");
    check(c1 == c2, "client subtree entity ids are identical across two runs");
}
