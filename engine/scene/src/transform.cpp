#include "jage/scene/transform.hpp"
#include "jage/scene/camera2d.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "jage/core/profiler.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/scene/origin.hpp"
#include "jage/sim/sim.hpp"

JAGE_SYSTEM("transform", "scene") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(1'000'000'000).reads<jage::scene::Transform, jage::scene::AffineTransform, jage::ecs::Parent>().writes<jage::scene::LocalToWorld>()
        .doc("composes LocalToWorld from Transform or AffineTransform along Parent level by level, one run_systems phase per level, after the game's late-simulation systems");
}

JAGE_SYSTEM("transform-frame", "scene") {
    s.group(jage::schema::SystemGroup::Presentation).order(2'000'000'000).reads<jage::scene::Transform, jage::scene::AffineTransform, jage::ecs::Parent>()
        .doc("composes LocalToWorld again after the frame's Presentation systems, so a Transform or AffineTransform written per frame is drawn in that frame");
}

namespace jage::scene {
namespace {

constexpr std::size_t kMaxChain = 100000;  // the cycle rule keeps chains acyclic; this only bounds a damaged world

// The nearest ancestor with a Transform or AffineTransform, kNullEntity when none (a dead parent ends the chain).
ecs::Entity anchor_of(const ecs::World& w, ecs::Entity e) {
    std::size_t guard = 0;
    for (ecs::Entity cur = ecs::parent_of(w, e); cur.valid() && guard < kMaxChain; cur = ecs::parent_of(w, cur), ++guard)
        if (w.has<Transform>(cur) || w.has<AffineTransform>(cur)) return cur;
    return ecs::kNullEntity;
}

}  // namespace

double affine_linear_det(const double m[12]) noexcept {
    return m[0] * (m[4] * m[8] - m[5] * m[7]) - m[3] * (m[1] * m[8] - m[2] * m[7]) + m[6] * (m[1] * m[5] - m[2] * m[4]);
}

double affine_linear_shear(const double m[12]) noexcept {
    double u[3][3] = {};
    for (int c = 0; c < 3; ++c) {
        const double x = m[c * 3 + 0], y = m[c * 3 + 1], z = m[c * 3 + 2];
        const double len = std::sqrt(x * x + y * y + z * z);
        if (!(len > 0.0)) return 0.0;
        u[c][0] = x / len; u[c][1] = y / len; u[c][2] = z / len;
    }
    const double d01 = std::fabs(u[0][0] * u[1][0] + u[0][1] * u[1][1] + u[0][2] * u[1][2]);
    const double d02 = std::fabs(u[0][0] * u[2][0] + u[0][1] * u[2][1] + u[0][2] * u[2][2]);
    const double d12 = std::fabs(u[1][0] * u[2][0] + u[1][1] * u[2][1] + u[1][2] * u[2][2]);
    return std::max({d01, d02, d12});
}

bool affine_matrix_valid(const double m[12]) noexcept {
    for (int i = 0; i < 12; ++i) if (!std::isfinite(m[i])) return false;
    double prod = 1.0;
    for (int c = 0; c < 3; ++c) {
        const double x = m[c * 3 + 0], y = m[c * 3 + 1], z = m[c * 3 + 2];
        const double len = std::sqrt(x * x + y * y + z * z);
        if (!(len > 0.0) || !std::isfinite(len)) return false;
        prod *= len;
    }
    const double det = std::fabs(affine_linear_det(m));
    return std::isfinite(det) && det > 1e-12 * prod;
}

Transform nearest_trs(const double m[12]) noexcept {
    Transform t;
    t.position = schema::Vec3{static_cast<float>(m[9]), static_cast<float>(m[10]), static_cast<float>(m[11])};
    double s[3] = {1.0, 1.0, 1.0};
    double r[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    for (int c = 0; c < 3; ++c) s[c] = std::sqrt(m[c * 3] * m[c * 3] + m[c * 3 + 1] * m[c * 3 + 1] + m[c * 3 + 2] * m[c * 3 + 2]);
    if (affine_linear_det(m) < 0.0) s[0] = -s[0];
    t.scale = schema::Vec3{static_cast<float>(s[0]), static_cast<float>(s[1]), static_cast<float>(s[2])};
    if (std::fabs(s[0]) > 0.0 && std::fabs(s[1]) > 0.0 && std::fabs(s[2]) > 0.0) {
        // Gram-Schmidt orthonormalisation of the right-handed columns
        double u0[3] = {m[0] / s[0], m[1] / s[0], m[2] / s[0]};
        double u1[3] = {m[3] / s[1], m[4] / s[1], m[5] / s[1]};
        const double dot01 = u0[0] * u1[0] + u0[1] * u1[1] + u0[2] * u1[2];
        for (int k = 0; k < 3; ++k) u1[k] -= dot01 * u0[k];
        const double l1 = std::sqrt(u1[0] * u1[0] + u1[1] * u1[1] + u1[2] * u1[2]);
        if (l1 > 1e-12) {
            for (int k = 0; k < 3; ++k) u1[k] /= l1;
            const double u2[3] = {u0[1] * u1[2] - u0[2] * u1[1], u0[2] * u1[0] - u0[0] * u1[2], u0[0] * u1[1] - u0[1] * u1[0]};
            for (int k = 0; k < 3; ++k) { r[0][k] = u0[k]; r[1][k] = u1[k]; r[2][k] = u2[k]; }
        }
    }
    const double m00 = r[0][0], m11 = r[1][1], m22 = r[2][2], tr = m00 + m11 + m22;
    double qx = 0, qy = 0, qz = 0, qw = 1;
    if (tr > 0.0) {
        const double k = std::sqrt(tr + 1.0) * 2.0;
        qw = 0.25 * k; qx = (r[1][2] - r[2][1]) / k; qy = (r[2][0] - r[0][2]) / k; qz = (r[0][1] - r[1][0]) / k;
    } else if (m00 > m11 && m00 > m22) {
        const double k = std::sqrt(1.0 + m00 - m11 - m22) * 2.0;
        qw = (r[1][2] - r[2][1]) / k; qx = 0.25 * k; qy = (r[1][0] + r[0][1]) / k; qz = (r[2][0] + r[0][2]) / k;
    } else if (m11 > m22) {
        const double k = std::sqrt(1.0 + m11 - m00 - m22) * 2.0;
        qw = (r[2][0] - r[0][2]) / k; qx = (r[1][0] + r[0][1]) / k; qy = 0.25 * k; qz = (r[2][1] + r[1][2]) / k;
    } else {
        const double k = std::sqrt(1.0 + m22 - m00 - m11) * 2.0;
        qw = (r[0][1] - r[1][0]) / k; qx = (r[2][0] + r[0][2]) / k; qy = (r[2][1] + r[1][2]) / k; qz = 0.25 * k;
    }
    const double ql = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    if (ql > 0.0) { qx /= ql; qy /= ql; qz /= ql; qw /= ql; }
    t.rotation = schema::Quat{static_cast<float>(qx), static_cast<float>(qy), static_cast<float>(qz), static_cast<float>(qw)};
    return t;
}

bool read_affine_json(const core::json::Value& v, double out[12]) noexcept {
    if (v.type() != core::json::Type::Object) return false;
    const core::json::Value* mv = v.find("matrix");
    if (mv == nullptr) {
        const double id[12] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0};
        for (int i = 0; i < 12; ++i) out[i] = id[i];
        return true;
    }
    if (mv->type() != core::json::Type::Array || mv->as_array().size() != 12) return false;
    for (std::size_t i = 0; i < 12; ++i) {
        if (!mv->as_array()[i].is_number()) return false;
        out[i] = mv->as_array()[i].as_double();
    }
    return true;
}

Mat4 world_matrix(const ecs::World& w, ecs::Entity e) {
    thread_local std::vector<ecs::Entity> chain;
    chain.clear();
    for (ecs::Entity cur = e; cur.valid() && chain.size() < kMaxChain; cur = ecs::parent_of(w, cur)) chain.push_back(cur);
    Mat4 result;
    for (std::size_t i = chain.size(); i-- > 0;) {
        if (const AffineTransform* a = w.get_read<AffineTransform>(chain[i])) result = result * local_matrix(*a);
        else if (const Transform* t = w.get_read<Transform>(chain[i])) result = result * local_matrix(*t);
    }
    return result;
}

Mat4 world_of(const ecs::World& w, ecs::Entity e) {
    if (const LocalToWorld* l = w.get_read<LocalToWorld>(e)) return l->value;
    return world_matrix(w, e);
}

Mat4 components_local_matrix(const std::map<std::string, core::json::Value>& components) {
    if (const auto it = components.find("AffineTransform"); it != components.end()) {
        AffineTransform a;
        if (read_affine_json(it->second, a.matrix)) return local_matrix(a);
    }
    const auto it = components.find(std::string(schema::StructTraits<Transform>::name));
    if (it == components.end()) return Mat4{};
    const schema::ReadScope read("scene");  // the job of an asynchronous load composes too
    const schema::Type* type = schema::find_type(schema::StructTraits<Transform>::name);
    if (type == nullptr) return Mat4{};
    Transform t;
    std::vector<schema::Issue> issues;
    (void)schema::from_json(*type, it->second, &t, issues);  // a wrong field keeps its default, as the instantiated world does
    return local_matrix(t);
}

Mat4 document_world_matrix(const Document& doc, LocalId id) {
    std::vector<const Entity*> chain;
    for (const Entity* e = doc.find(id); e != nullptr && chain.size() < kMaxChain; e = e->parent.valid() ? doc.find(e->parent) : nullptr) chain.push_back(e);
    Mat4 result;
    for (std::size_t i = chain.size(); i-- > 0;) result = result * components_local_matrix(chain[i]->components);
    return result;
}

struct TransformSystem::State {
    struct Work { const Transform* local; const AffineTransform* affine; const Mat4* parent; std::uint32_t row; ecs::Entity entity; };
    // one level's rows, grouped by chunk; the chunk calls of run_systems find theirs by chunk serial
    std::vector<Work> work;
    std::vector<std::uint8_t> changed;
    std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> ranges;
    std::unique_ptr<ecs::Query> roots, kids, missing, orphaned;
    ecs::SystemDesc phase[2];                  // the roots, the children
    static constexpr std::uint32_t none = UINT32_MAX;
    struct Node {
        ecs::Entity anchor{};
        std::uint32_t first = none, next = none;  // dependants of each anchor, by entity index
        std::uint32_t level = none, slot = 0;
        bool direct = false;
    };
    struct Row { std::uint32_t view, row; };
    struct Level {
        std::vector<Row> rows;
        std::vector<std::uint64_t> bits;  // pending rows in chunk order
    };
    std::vector<Node> nodes;
    std::vector<Level> levels;
    std::vector<std::uint32_t> direct;  // children whose anchor has no stored matrix
    std::uint64_t rows_seen = 0;
    void mark(const Node& n) { levels[n.level].bits[n.slot / 64] |= std::uint64_t{1} << (n.slot % 64); }
    std::uint32_t update = 0;
    std::vector<ecs::Entity> path;
    // an update's scratch: a world that moves every frame composes without an allocation per container
    std::vector<ecs::Entity> gained;
    std::vector<ecs::ChunkView> root_views, kid_views;
    std::vector<std::uint8_t> root_dirty, kid_dirty;
    std::vector<Mat4> composed_anchors;        // anchors without a LocalToWorld (their row fits no chunk with it)
    std::vector<std::pair<std::uint32_t, ecs::Entity>> pending;  // (row in a level, anchor)
};

namespace {

const ecs::TypeId kTransform = ecs::type_id<Transform>(), kAffineTransform = ecs::type_id<AffineTransform>(), kLocalToWorld = ecs::type_id<LocalToWorld>(), kParent = ecs::type_id<ecs::Parent>();

void compose_chunk(ecs::World&, ecs::ChunkView& v, void* user) {
    auto& s = *static_cast<TransformSystem::State*>(user);
    const auto it = s.ranges.find(v.chunk_serial());
    if (it == s.ranges.end()) return;
    const auto* current = static_cast<const LocalToWorld*>(v.column_read(kLocalToWorld));
    LocalToWorld* out = nullptr;
    const Mat4 identity;
    for (std::uint32_t i = it->second.first; i < it->second.second; ++i) {
        const TransformSystem::State::Work& x = s.work[i];
        const Mat4 m = (x.parent != nullptr ? *x.parent : identity) * (x.affine != nullptr ? local_matrix(*x.affine) : local_matrix(*x.local));
        if (std::memcmp(m.m, current[x.row].value.m, sizeof m.m) == 0) continue;  // an unchanged value leaves the version alone
        if (out == nullptr) out = static_cast<LocalToWorld*>(v.column(kLocalToWorld));
        out[x.row].value = m;
        s.changed[i] = 1;
    }
}

// Levels from the Parent chain: a stale or written cached depth cannot reorder a level.
std::uint32_t level_of(const ecs::World& w, ecs::Entity e, TransformSystem::State& s) {
    s.path.clear();
    std::uint32_t base = 0;
    for (ecs::Entity cur = e; s.path.size() < kMaxChain;) {
        if (cur.index < s.nodes.size() && s.nodes[cur.index].level != TransformSystem::State::none) { base = s.nodes[cur.index].level + 1; break; }
        s.path.push_back(cur);
        const ecs::Parent* p = w.get_read<ecs::Parent>(cur);
        if (p == nullptr || p->entity.id == 0 || !w.alive(ecs::Entity::from_id(p->entity.id))) break;
        cur = ecs::Entity::from_id(p->entity.id);
    }
    for (std::size_t i = s.path.size(); i-- > 0; ++base) {
        const std::uint32_t index = s.path[i].index;
        if (index >= s.nodes.size()) s.nodes.resize(std::size_t{index} + 1);
        s.nodes[index].level = base;
    }
    return s.nodes[e.index].level;
}

void rebuild_levels(const ecs::World& w, TransformSystem::State& s, TransformStats& st) {
    using State = TransformSystem::State;
    for (auto& n : s.nodes) n.first = n.level = State::none;
    for (auto& level : s.levels) { level.rows.clear(); level.bits.clear(); }
    s.direct.clear();
    std::size_t depth = 1;
    for (std::uint32_t k = 0; k < s.kid_views.size(); ++k) {
        const auto entities = s.kid_views[k].entities();
        st.visited += entities.size();
        for (std::uint32_t r = 0; r < entities.size(); ++r) {
            const ecs::Entity e = entities[r];
            const std::size_t d = level_of(w, e, s);
            depth = std::max(depth, d + 1);
            if (s.levels.size() < depth) s.levels.resize(depth);
            auto& level = s.levels[d];
            const ecs::Entity anchor = anchor_of(w, e);
            if (anchor.valid() && anchor.index >= s.nodes.size()) s.nodes.resize(std::size_t{anchor.index} + 1);
            auto& n = s.nodes[e.index];
            n.slot = static_cast<std::uint32_t>(level.rows.size());
            level.rows.push_back({k, r});
            if (n.slot % 64 == 0) level.bits.push_back(0);
            const bool moved = n.anchor != anchor || n.direct;
            n.anchor = anchor;
            n.direct = anchor.valid() && !w.has<LocalToWorld>(anchor);
            if (n.direct) s.direct.push_back(e.index);
            else if (anchor.valid()) {
                auto& parent = s.nodes[anchor.index];
                n.next = parent.first;
                parent.first = e.index;
            }
            if (s.kid_dirty[k] || moved || n.direct) s.mark(n);
        }
    }
    s.levels.resize(depth);
}

// Looked up once, in a read scope and under no lock: a job may make the first pass of a process.
const schema::SystemType& transform_declaration() {
    static std::atomic<const schema::SystemType*> kept{nullptr};
    const schema::SystemType* d = kept.load(std::memory_order_acquire);
    if (d != nullptr) return *d;
    const schema::ReadScope read("scene");
    d = &schema::declared_system("transform");
    kept.store(d, std::memory_order_release);
    return *d;
}

struct Scheduled;
std::mutex g_scheduled_mutex;
std::unordered_map<std::uint64_t, std::vector<Scheduled*>> g_scheduled;  // world id -> the states of the Simulations running the system

struct Scheduled {
    TransformSystem system;
    TransformStats last;
    std::mutex running;
    std::uint64_t world = 0;
    ~Scheduled() {
        {
            const std::lock_guard<std::mutex> lock(g_scheduled_mutex);
            const auto it = g_scheduled.find(world);
            if (it != g_scheduled.end()) {
                std::erase(it->second, this);
                if (it->second.empty()) g_scheduled.erase(it);
            }
        }
        const std::lock_guard<std::mutex> wait(running);  // a compose that found this state ends first
    }
};

void run_scheduled(ecs::World& w, const sim::Tick&, void* user) {
    auto* s = static_cast<Scheduled*>(user);
    const std::lock_guard<std::mutex> lock(s->running);
    s->last = s->system.update(w);
}

void run_server_world_transforms(ecs::World& w, const sim::Tick&, void*) {
    if (find_scene_origin(w) != nullptr) return;
    if (world_space(w) != WorldSpace::Flat) return;
    ecs::Query q(w, ecs::QueryDesc{{ecs::type_id<WorldPosition>(), ecs::type_id<Transform>()}, {ecs::type_id<ecs::Parent>()}, {}, {}, true});
    for (ecs::ChunkView& v : q.chunks()) {
        if (v.change_version(ecs::type_id<WorldPosition>()) < v.change_version(ecs::type_id<Transform>())) continue;
        const std::span<const WorldPosition> pos = v.get_read<WorldPosition>();
        const std::span<Transform> tr = v.get<Transform>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            tr[i].position = {static_cast<float>(pos[i].ecef.x), static_cast<float>(pos[i].ecef.y), static_cast<float>(pos[i].ecef.z)};
            tr[i].rotation = {static_cast<float>(pos[i].rotation.x), static_cast<float>(pos[i].rotation.y), static_cast<float>(pos[i].rotation.z), static_cast<float>(pos[i].rotation.w)};
        }
    }
}

}  // namespace

TransformSystem::TransformSystem() : s_(std::make_unique<State>()) {}
TransformSystem::~TransformSystem() = default;

TransformSystem::Writes TransformSystem::writes_of(const ecs::World& w) noexcept {
    return Writes{w.id(), w.structure(), w.writes(kTransform), w.writes(kAffineTransform), w.writes(kParent), w.writes(kLocalToWorld), w.archetype_count()};
}

void TransformSystem::reset() noexcept {
    writes_seen_ = {};
    world_id_ = 0;
    updated_ = false;
    seen_.clear();
    s_->nodes.clear();
    for (auto* q : {&s_->roots, &s_->kids, &s_->missing, &s_->orphaned}) q->reset();
}

TransformStats TransformSystem::update(ecs::World& w) {
    const schema::SystemType& declared = transform_declaration();
    JAGE_PROFILE_ZONE(declared.name, declared.subsystem);
    TransformStats st;
    State& s = *s_;
    if (w.id() != world_id_ || s.roots == nullptr) {
        reset();
        world_id_ = w.id();
        s.roots = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{kLocalToWorld}, {kParent}, {kTransform, kAffineTransform}, {}, true});
        s.kids = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{kLocalToWorld, kParent}, {}, {kTransform, kAffineTransform}, {}, true});
        s.missing = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{}, {kLocalToWorld}, {kTransform, kAffineTransform}, {}, true});
        s.orphaned = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{kLocalToWorld}, {kTransform, kAffineTransform}, {}, {}, true});
        // writes stay undeclared: the chunks with rows are made writable here, the chunk calls stamp only what changed
        s.phase[0] = ecs::system_desc(declared, s.roots.get(), &compose_chunk, &s);
        s.phase[1] = ecs::system_desc(declared, s.kids.get(), &compose_chunk, &s);
        for (ecs::SystemDesc& d : s.phase) {
            d.writes.clear();
            d.select_chunk = [](const ecs::ChunkView& v, void* user) { return static_cast<State*>(user)->ranges.contains(v.chunk_serial()); };
        }
    }
    if (updated_ && writes_of(w) == writes_seen_) {
        st.unchanged = true;
        return st;
    }

    // every Transform or AffineTransform has a LocalToWorld (moved in archetype and row order), no LocalToWorld lacks both
    {
        std::vector<ecs::Entity>& ents = s.gained;
        ents.clear();
        for (ecs::ChunkView& v : s.missing->chunks()) for (const ecs::Entity e : v.entities()) ents.push_back(e);
        for (const ecs::Entity e : ents) if (w.can_add(e, kLocalToWorld) && w.add(e, kLocalToWorld)) ++st.added;
        ents.clear();
        for (ecs::ChunkView& v : s.orphaned->chunks()) for (const ecs::Entity e : v.entities()) ents.push_back(e);
        for (const ecs::Entity e : ents) w.remove(e, kLocalToWorld);
    }

    // from here to the arm a write to what the pass reads would be lost: builds with assertions name one
    static const ecs::TypeId kReads[] = {kTransform, kAffineTransform, kParent};
    w.guard_writes(kReads);

    // a chunk is recomposed only when one of its write stamps moved since the last update
    const bool had_update = updated_;
    updated_ = true;
    ++s.update;
    const auto dirty = [&](const ecs::ChunkView& v, bool child) {
        const Seen now{v.write_stamp(kTransform), v.write_stamp(kAffineTransform), child ? v.write_stamp(kParent) : 0u, v.write_stamp(kLocalToWorld), s.update};
        auto& seen = seen_[v.chunk_serial()];
        const bool changed = now.transform != seen.transform || now.affine != seen.affine || now.parent != seen.parent || now.local_to_world != seen.local_to_world;
        seen = now;
        return changed;
    };
    // copies: run_systems refreshes the queries' own views
    const auto views_of = [](ecs::Query& q, std::vector<ecs::ChunkView>& into) -> const std::vector<ecs::ChunkView>& {
        const std::span<ecs::ChunkView> now = q.chunks();
        into.assign(now.begin(), now.end());
        return into;
    };
    const std::vector<ecs::ChunkView>& roots = views_of(*s.roots, s.root_views);
    const std::vector<ecs::ChunkView>& kids = views_of(*s.kids, s.kid_views);
    std::vector<std::uint8_t>& root_dirty = s.root_dirty;
    std::vector<std::uint8_t>& kid_dirty = s.kid_dirty;
    root_dirty.assign(roots.size(), 0);
    kid_dirty.assign(kids.size(), 0);
    for (std::size_t i = 0; i < roots.size(); ++i) root_dirty[i] = dirty(roots[i], false) ? 1 : 0;
    for (std::size_t i = 0; i < kids.size(); ++i) kid_dirty[i] = dirty(kids[i], true) ? 1 : 0;
    st.chunks = static_cast<std::uint32_t>(roots.size() + kids.size());

    ecs::RowChange change{};
    const bool rebuild = !had_update || writes_seen_.parent != w.writes(kParent) ||
        (s.rows_seen != w.row_changes() && (s.roots->rows_changed(s.rows_seen, change) || s.kids->rows_changed(s.rows_seen, change) || s.missing->rows_changed(s.rows_seen, change)));
    s.rows_seen = w.row_changes();
    if (rebuild) rebuild_levels(w, s, st);
    else {
        for (std::size_t k = 0; k < kids.size(); ++k) {
            if (!kid_dirty[k]) continue;
            for (const ecs::Entity e : kids[k].entities()) s.mark(s.nodes[e.index]);
        }
        for (const auto i : s.direct) s.mark(s.nodes[i]);
    }

    std::vector<Mat4>& composed_anchors = s.composed_anchors;
    auto& pending = s.pending;
    for (std::size_t d = 0; d < s.levels.size(); ++d) {
        s.work.clear();
        s.ranges.clear();
        pending.clear();
        auto& level = s.levels[d];
        for (std::size_t word = 0; word < level.bits.size(); ++word) {
            for (auto bits = level.bits[word]; bits != 0; bits &= bits - 1) {
                const auto i = static_cast<std::uint32_t>(word * 64) + static_cast<std::uint32_t>(std::countr_zero(bits));
                const auto& row = level.rows[i];
                const auto e = kids[row.view].entities()[row.row];
                pending.emplace_back(i, s.nodes[e.index].anchor);
            }
            level.bits[word] = 0;
        }
        if (!rebuild) st.visited += pending.size();
        if (d == 0)
            for (std::size_t k = 0; k < roots.size(); ++k)
                if (root_dirty[k] != 0 && roots[k].count != 0) roots[k].archetype->make_writable(roots[k].chunk_index);
        for (const auto& p : pending) {
            const auto& v = kids[level.rows[p.first].view];
            v.archetype->make_writable(v.chunk_index);
        }
        // pointers taken after every copy of a mapped chunk this level makes
        if (d == 0)
            for (std::size_t k = 0; k < roots.size(); ++k) {
                if (root_dirty[k] == 0 || roots[k].count == 0) continue;
                st.visited += roots[k].count;
                const auto* local = static_cast<const Transform*>(roots[k].column_read(kTransform));
                const auto* aff = static_cast<const AffineTransform*>(roots[k].column_read(kAffineTransform));
                const std::span<const ecs::Entity> ents = roots[k].entities();
                const auto begin = static_cast<std::uint32_t>(s.work.size());
                for (std::uint32_t r = 0; r < roots[k].count; ++r) s.work.push_back(State::Work{local != nullptr ? local + r : nullptr, aff != nullptr ? aff + r : nullptr, nullptr, r, ents[r]});
                s.ranges[roots[k].chunk_serial()] = {begin, static_cast<std::uint32_t>(s.work.size())};
            }
        composed_anchors.clear();
        composed_anchors.reserve(pending.size());
        for (const auto& [i, anchor] : pending) {
            const State::Row& row = level.rows[i];
            const Mat4* parent = nullptr;
            if (anchor.valid()) {
                if (const LocalToWorld* l = w.get_read<LocalToWorld>(anchor)) parent = &l->value;
                else { composed_anchors.push_back(world_matrix(w, anchor)); parent = &composed_anchors.back(); }
            }
            const ecs::ChunkView& v = kids[row.view];
            const auto* local = static_cast<const Transform*>(v.column_read(kTransform));
            const auto* aff = static_cast<const AffineTransform*>(v.column_read(kAffineTransform));
            auto [range, added] = s.ranges.try_emplace(v.chunk_serial(), static_cast<std::uint32_t>(s.work.size()), 0u);
            (void)added;
            s.work.push_back(State::Work{local != nullptr ? local + row.row : nullptr, aff != nullptr ? aff + row.row : nullptr, parent, row.row, v.entities()[row.row]});
            range->second.second = static_cast<std::uint32_t>(s.work.size());  // a level's rows of one chunk are consecutive
        }
        if (s.work.empty()) continue;
        st.levels = static_cast<std::uint32_t>(d + 1);
        st.composed += s.work.size();
        st.dirty_chunks += static_cast<std::uint32_t>(s.ranges.size());
        s.changed.assign(s.work.size(), 0);
        ecs::run_systems(w, d == 0 ? std::span<ecs::SystemDesc>(s.phase) : std::span<ecs::SystemDesc>(s.phase + 1, 1));
        for (std::size_t i = 0; i < s.work.size(); ++i) {
            if (s.changed[i] == 0) continue;
            ++st.written;
            const ecs::Entity e = s.work[i].entity;
            if (e.index < s.nodes.size())
                for (auto j = s.nodes[e.index].first; j != State::none; j = s.nodes[j].next) s.mark(s.nodes[j]);
        }
    }
    if (st.written != 0) {
        for (const auto& v : roots) seen_[v.chunk_serial()].local_to_world = v.write_stamp(kLocalToWorld);
        for (const auto& v : kids) seen_[v.chunk_serial()].local_to_world = v.write_stamp(kLocalToWorld);
    }
    // chunks that went
    if (seen_.size() != roots.size() + kids.size()) std::erase_if(seen_, [&](const auto& c) { return c.second.update != s.update; });
    w.arm_writes();
    writes_seen_ = writes_of(w);
    w.unguard_writes();
    return st;
}

std::shared_ptr<void> attach_transform_system(sim::Simulation& sim) {
    auto state = std::make_shared<Scheduled>();
    state->world = sim.world().id();
    sim::System s = sim::declared("transform");
    s.main = &run_scheduled;
    s.user = state.get();
    std::string error;
    if (sim.add(std::move(s), &error) == sim::kNoSystem) return nullptr;  // reported by add
    sim::System follow = sim::declared("camera-follow-2d");
    follow.main = [](ecs::World& world, const sim::Tick& tick, void*) { update_cameras_2d(world, tick.dt); };
    (void)sim.add(std::move(follow), &error);  // reported by add
    sim::System world_tr = sim::declared("geo-transforms");
    world_tr.main = &run_server_world_transforms;
    world_tr.user = nullptr;
    (void)sim.add(std::move(world_tr), &error);
    // the frame's pass on the same state: what Presentation wrote after the steps
    sim::System frame = sim::declared("transform-frame");
    frame.main = &run_scheduled;
    frame.user = state.get();
    (void)sim.add(std::move(frame), &error);  // reported by add; the step's system stays
    const std::lock_guard<std::mutex> lock(g_scheduled_mutex);
    g_scheduled[state->world].push_back(state.get());
    return state;
}

bool transforms_scheduled(const ecs::World& w) noexcept {
    const std::lock_guard<std::mutex> lock(g_scheduled_mutex);
    return g_scheduled.contains(w.id());
}

namespace {
template <typename Fn>
TransformStats with_scheduled(const ecs::World& w, Fn fn) {
    std::unique_lock<std::mutex> lock(g_scheduled_mutex);
    const auto it = g_scheduled.find(w.id());
    if (it == g_scheduled.end()) return {};
    Scheduled& s = *it->second.front();
    // the registry lock only finds the state; the state's own lock covers the update and keeps it alive
    const std::lock_guard<std::mutex> run(s.running);
    lock.unlock();
    return fn(s);
}
}  // namespace

TransformStats compose_scheduled(ecs::World& w) {
    return with_scheduled(w, [&](Scheduled& s) { return s.last = s.system.update(w); });
}

TransformStats scheduled_transform_stats(const ecs::World& w) {
    return with_scheduled(w, [](const Scheduled& s) { return s.last; });
}

}  // namespace jage::scene
