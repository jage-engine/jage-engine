// Ghost types, ghost images, input presses, the registries, and the schema of replication's components.
#include <algorithm>
#include <bit>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "internal.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/animation/components.hpp"
#include "jage/core/version.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/navigation/navigation.hpp"
#include "jage/physics/physical_animation.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/components.hpp"

namespace jage::replication {
namespace detail {

namespace {
constexpr std::uint64_t kTransform = core::fnv1a64("Transform");
constexpr std::uint64_t kWorldPosition = core::fnv1a64("WorldPosition");
constexpr std::uint64_t kInputPress = core::fnv1a64("InputPress");

template <typename T>
T load(const std::uint8_t* p) noexcept {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}
template <typename T>
void store(std::uint8_t* p, T v) noexcept { std::memcpy(p, &v, sizeof(T)); }
}  // namespace

namespace {
bool has_predicted_grid(const Program& p, bool all = false) {
    for (const FieldOp& op : p.ops) {
        if (!all && op.prediction == Prediction::None) continue;
        if (op.code == FieldCode::Stepped || op.code == FieldCode::Quantized) return true;
        if (op.nested != nullptr && has_predicted_grid(*op.nested, all || op.prediction == Prediction::All)) return true;
    }
    return false;
}

bool has_scoped_field(const Program& p) {
    for (const FieldOp& op : p.ops)
        if (op.send_to != schema::ReplicateTo::All || (op.nested != nullptr && has_scoped_field(*op.nested))) return true;
    return false;
}
}  // namespace

void GhostType::refresh() {
    const bool first = programs.empty();
    bool changed = false;
    programs.resize(components.size());
    transform = -1;
    world_position = -1;
    scoped = false;
    enableable = 0;
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (components[i] == kTransform) transform = static_cast<std::int32_t>(i);
        if (components[i] == kWorldPosition) world_position = static_cast<std::int32_t>(i);
    }
    for (std::size_t i = 0; i < components.size(); ++i) {
        const Program* p = (components[i] == kTransform && world_position >= 0)
                               ? replicated_transform_scale_only_program()
                               : replicated_program(components[i]);
        changed = changed || programs[i] != p;
        programs[i] = p;
        if (const schema::Type* st = schema::find_type(components[i]); st != nullptr && st->enableable) enableable |= std::uint64_t{1} << i;
        if (programs[i] != nullptr && has_scoped_field(*programs[i])) scoped = true;
    }
    if (changed && !first) ++layout;
    if (first || changed || correction_base.size() != components.size()) {
        predicted_grid = std::any_of(programs.begin(), programs.end(), [](const Program* p) { return p && has_predicted_grid(*p); });
        correction_base.resize(components.size());
        std::uint32_t n = kCorrectionGhostSlots;
        for (std::size_t i = 0; i < components.size(); ++i) {
            correction_base[i] = n;
            n += 1 + (programs[i] != nullptr ? leaf_count(*programs[i]) : 0);
        }
        corrections.assign(n, CorrectionCount{});
    }
}

GhostType* GhostTypes::add(std::uint64_t hash, std::string name, ecs::Entity prefab, const GhostConfig& config, std::vector<std::uint64_t> components, bool adhoc) JAGE_LIFETIMEBOUND {
    if (GhostType* t = find(hash)) {
        t->prefab = prefab;
        t->config = config;
        t->components = std::move(components);
        t->refresh();
        return t;
    }
    auto t = std::make_unique<GhostType>();
    t->hash = hash;
    t->name = std::move(name);
    t->prefab = prefab;
    t->config = config;
    t->components = std::move(components);
    t->adhoc = adhoc;
    t->counter = "net.bytes." + t->name;
    t->index = static_cast<std::uint32_t>(all_.size());
    t->refresh();
    GhostType* raw = t.get();
    by_hash_.emplace(hash, raw);
    all_.push_back(std::move(t));
    return raw;
}

GhostType* GhostTypes::find(std::uint64_t hash) const noexcept JAGE_LIFETIMEBOUND {
    const auto it = by_hash_.find(hash);
    return it == by_hash_.end() ? nullptr : it->second;
}

std::uint64_t adhoc_hash(std::span<const std::uint64_t> components) noexcept {
    std::uint64_t h = core::fnv1a64("jage.ghost.adhoc");
    for (const std::uint64_t c : components) h = (h ^ c) * 0x100000001b3ull;
    return h | (std::uint64_t{1} << 63);
}

GhostType* GhostTypes::adhoc(std::vector<std::uint64_t> components) JAGE_LIFETIMEBOUND {
    const std::uint64_t hash = adhoc_hash(components);
    if (GhostType* t = find(hash)) return t;
    char name[32];
    std::snprintf(name, sizeof name, "ghost-%08x", static_cast<unsigned>(hash & 0xffffffffu));
    GhostConfig config;
    config.name = name;
    return add(hash, name, {}, config, std::move(components), true);
}

void replicated_components(std::span<const ecs::TypeId> types, std::vector<std::uint64_t>& out) {
    out.clear();
    for (const ecs::TypeId t : types)
        if (replicated_program(t) != nullptr) out.push_back(t);
    std::sort(out.begin(), out.end());
    if (out.size() > kMaxGhostComponents) out.resize(kMaxGhostComponents);
}

void entity_components(const ecs::World& w, ecs::Entity e, std::vector<ecs::TypeId>& out) {
    out.clear();
    const ecs::Archetype* a = w.archetype_of(e);
    if (a == nullptr) return;
    for (const ecs::Archetype::Column& c : a->columns()) out.push_back(c.type);
}

namespace {
void collect_descendants(const ecs::World& w, ecs::Entity e, bool is_root, std::vector<ecs::Entity>& out) {
    if (!is_root) out.push_back(e);
    for (const schema::EntityRef ref : ecs::children_of(w, e)) {
        const ecs::Entity child = ecs::Entity::from_id(ref.id);
        if (w.alive(child)) collect_descendants(w, child, false, out);
    }
}
}  // namespace

bool has_nested_ghost(const ecs::World& w, ecs::Entity root, std::string_view prefab_name) {
    ecs::Entity anc = ecs::parent_of(w, root);
    for (int guard = 0; anc.valid() && guard < 100000; ++guard) {
        if (w.has<NetGhostPrefab>(anc) || w.has<NetGhost>(anc)) {
            core::emit(core::Severity::Error, "replication",
                       "register_prefab: a ghost is a root; prefab '" + std::string(prefab_name) + "' has ancestor entity " + std::to_string(anc.id()) + " carrying NetGhost or NetGhostPrefab and was refused");
            return true;
        }
        anc = ecs::parent_of(w, anc);
    }
    std::vector<ecs::Entity> descendants;
    collect_descendants(w, root, true, descendants);
    for (const ecs::Entity d : descendants) {
        if (w.has<NetGhost>(d) || w.has<NetGhostPrefab>(d)) {
            core::emit(core::Severity::Error, "replication",
                       "register_prefab: a ghost is a root; prefab '" + std::string(prefab_name) + "' carries NetGhost on descendant entity " + std::to_string(d.id()) + " and was refused");
            return true;
        }
    }
    return false;
}

void check_traversal_prefab(const ecs::World& w, ecs::Entity prefab, std::string_view prefab_name) {
    if (!w.has<animation::Traversal>(prefab)) return;
    std::string missing;
    for (const ecs::TypeId t : {ecs::type_id<animation::AnimatorState>(), ecs::type_id<animation::MotionWarp>(), ecs::type_id<animation::TraversalState>()}) {
        if (w.has(prefab, t)) continue;
        if (!missing.empty()) missing += ", ";
        missing += schema::find_type(t)->name;
    }
    if (missing.empty()) return;
    core::emit(core::Severity::Warning, "replication",
               "register_prefab: prefab '" + std::string(prefab_name) + "' has a Traversal without " + missing + ": the server corrects its owner in every crossing; add them to the prefab (manual 32)");
}

void mark_prefab_descendants(ecs::World& w, ecs::Entity root) {
    std::vector<ecs::Entity> descendants;
    collect_descendants(w, root, true, descendants);
    for (const ecs::Entity d : descendants) {
        if (!w.has<scene::PrefabTemplate>(d) && !w.has<NetGhostPrefab>(d)) {
            if (!w.enabled(d) && !w.has<scene::PrefabTemplateHidden>(d)) w.add(d, ecs::type_id<scene::PrefabTemplateHidden>());
            w.add(d, ecs::type_id<scene::PrefabTemplate>());
        }
        w.set_enabled(d, false);
    }
}

const std::uint8_t* image_part(const std::uint8_t* image JAGE_LIFETIMEBOUND, std::uint32_t index) noexcept {
    const std::uint32_t off = load<std::uint32_t>(image + 8 + 4 * index);
    return image + off;
}

std::uint64_t image_disabled(const GhostType& t, const std::uint8_t* image) noexcept {
    return load<std::uint64_t>(image + 8 + 4 * static_cast<std::size_t>(t.count())) & t.enableable;
}

void capture_ghost(const GhostType& t, std::span<const void* const> components, std::vector<std::uint8_t>& out, const EntityMap* map, std::uint64_t disabled,
                   std::vector<NonFiniteLane>* non_finite, Capture form) {
    const std::size_t start = out.size();
    const std::uint32_t n = t.count();
    out.resize(start + t.header_bytes(), 0);
    std::uint64_t mask = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        if (components[i] == nullptr || t.programs[i] == nullptr) continue;
        const auto off = static_cast<std::uint32_t>(out.size() - start);
        capture_image(*t.programs[i], components[i], out, map, non_finite, form);
        store<std::uint32_t>(out.data() + start + 8 + 4 * i, off);
        mask |= std::uint64_t{1} << i;
    }
    store<std::uint64_t>(out.data() + start, mask);
    store<std::uint64_t>(out.data() + start + 8 + 4 * static_cast<std::size_t>(n), disabled & t.enableable & mask);
}

void capture_ghost(const GhostType& t, const ecs::World& w, ecs::Entity e, std::vector<std::uint8_t>& out, const EntityMap* map, std::vector<NonFiniteLane>* non_finite, Capture form) {
    const void* ptrs[kMaxGhostComponents];
    std::uint64_t disabled = 0;
    for (std::uint32_t i = 0; i < t.count(); ++i) {
        ptrs[i] = w.get_read(e, t.components[i]);
        if ((t.enableable >> i & 1u) != 0 && ptrs[i] != nullptr && !w.component_enabled(e, t.components[i])) disabled |= std::uint64_t{1} << i;
    }
    capture_ghost(t, std::span<const void* const>(ptrs, t.count()), out, map, disabled, non_finite, form);
}

void NonFiniteReport::tell(ecs::Entity e, std::string_view side, std::uint64_t& counter, std::vector<NonFiniteLane>& found) {
    constexpr std::size_t kMaxTold = 65536;
    const std::lock_guard lock(mutex_);
    for (const NonFiniteLane& l : found) {
        ++counter;
        const std::uint64_t key = core::hash_combine(core::hash_combine(e.id(), l.type), l.lane);
        if (told_.size() >= kMaxTold || !told_.insert(key).second) continue;
        const schema::Type* t = schema::find_type(l.type);
        core::emit(core::Severity::Warning, "replication", std::string(side) + ": entity " + std::to_string(e.id()) + " holds NaN or an infinity in float lane " + std::to_string(l.lane) + " of " +
                   std::string(t != nullptr ? t->name : std::string_view("a component")) + "; sent as the field's default within its range (told once, counted in non_finite_sent)");
    }
    found.clear();
}

bool ghost_equal(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b) noexcept {
    const std::uint64_t m = image_mask(a);
    if (m != image_mask(b) || image_disabled(t, a) != image_disabled(t, b)) return false;
    for (std::uint32_t i = 0; i < t.count(); ++i)
        if ((m >> i & 1u) != 0 && t.programs[i] != nullptr && !equal(*t.programs[i], image_part(a, i), image_part(b, i))) return false;
    return true;
}

bool ghost_first_difference(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, double epsilon, Audience audience, GhostDifference& out) noexcept {
    out = GhostDifference{};
    const std::uint64_t m = image_mask(a);
    if (m != image_mask(b)) {
        out.cause = CorrectionCause::Components;
        return true;
    }
    if (const std::uint64_t off = image_disabled(t, a) ^ image_disabled(t, b); off != 0) {
        out.cause = CorrectionCause::ComponentEnabled;
        out.component = static_cast<std::uint32_t>(std::countr_zero(off));
        return true;
    }
    for (std::uint32_t i = 0; i < t.count(); ++i) {
        const Program* p = t.programs[i];
        if ((m >> i & 1u) == 0 || p == nullptr || p->prediction == Prediction::None) continue;
        const auto* mine = image_part(a, i);
        const auto* server = image_part(b, i);
        if (p->prediction == Prediction::All && close(*p, mine, server, epsilon, audience)) continue;
        if (p->buffers > 64) return true;
        if (prediction_difference(*p, mine, server, epsilon, audience, out.field)) {
            out.cause = CorrectionCause::Field;
            out.component = i;
            return true;
        }
    }
    return false;
}

std::uint32_t correction_slot(const GhostType& t, const GhostDifference& d) noexcept {
    switch (d.cause) {
        case CorrectionCause::NoRecord: return 0;
        case CorrectionCause::Enabled: return 1;
        case CorrectionCause::Components: return 2;
        case CorrectionCause::None: return 3;
        case CorrectionCause::ComponentEnabled: return d.component < t.correction_base.size() ? t.correction_base[d.component] : UINT32_MAX;
        case CorrectionCause::Field: return d.component < t.correction_base.size() ? t.correction_base[d.component] + 1 + d.field.slot : UINT32_MAX;
    }
    return UINT32_MAX;
}

void count_correction(GhostType& t, const GhostDifference& d) noexcept {
    const std::uint32_t slot = correction_slot(t, d);
    if (slot >= t.corrections.size()) return;
    CorrectionCount& c = t.corrections[slot];
    ++c.first;
    if (d.cause != CorrectionCause::Field) return;
    if (d.field.near_step) ++c.near_step;
    if (d.field.numeric && d.field.gap > c.max_gap) c.max_gap = d.field.gap;
}

bool correction_slot_name(const GhostType& t, std::uint32_t slot, std::string& component, std::string& field, double& step) {
    component.clear();
    field.clear();
    step = 0;
    if (slot >= t.corrections.size()) return false;
    constexpr std::string_view kGhostCauses[kCorrectionGhostSlots] = {"(no prediction recorded)", "(enable bit)", "(components present)", "(beyond the counted buffers)"};
    if (slot < kCorrectionGhostSlots) {
        field = kGhostCauses[slot];
        return true;
    }
    std::size_t i = t.correction_base.size();
    while (i > 0 && t.correction_base[i - 1] > slot) --i;
    if (i == 0) return false;
    --i;
    const schema::Type* st = schema::find_type(t.components[i]);
    component = st != nullptr ? std::string(st->name) : std::to_string(t.components[i]);
    if (slot == t.correction_base[i]) {
        field = "(enable bit)";
        return true;
    }
    if (t.programs[i] == nullptr) return false;
    field = leaf_name(*t.programs[i], slot - t.correction_base[i] - 1);
    step = leaf_step(*t.programs[i], slot - t.correction_base[i] - 1);
    return !field.empty();
}

void encode_ghost(const GhostType& t, const std::uint8_t* base, const std::uint8_t* now, BitWriter& w, const EntityMap* map, Audience audience) {
    const std::uint32_t n = t.count();
    const std::uint64_t nm = image_mask(now);
    const std::uint64_t nd = image_disabled(t, now);
    if (base == nullptr) {
        w.write(nm, n);
        for (std::uint32_t i = 0; i < n; ++i)
            if ((t.enableable & nm) >> i & 1u) w.bit((nd >> i & 1u) != 0);
        for (std::uint32_t i = 0; i < n; ++i) {
            if ((nm >> i & 1u) == 0 || t.programs[i] == nullptr) continue;
            w.bit(true);
            encode(*t.programs[i], nullptr, image_part(now, i), w, map, audience);
        }
        return;
    }
    const std::uint64_t bm = image_mask(base);
    const bool presence_changed = nm != bm;
    w.bit(presence_changed);
    if (presence_changed) w.write(nm, n);
    if (t.enableable != 0) {
        const std::uint64_t nd_m = nd & t.enableable & nm;
        const std::uint64_t bd_m = image_disabled(t, base) & t.enableable & bm;
        const bool dis_changed = nd_m != bd_m;
        w.bit(dis_changed);
        if (dis_changed) {
            for (std::uint32_t i = 0; i < n; ++i)
                if ((t.enableable >> i & 1u) != 0) w.bit((nd_m >> i & 1u) != 0);
        }
    }
    std::uint64_t changed_mask = 0;
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((nm >> i & 1u) == 0 || t.programs[i] == nullptr) continue;
        const std::uint8_t* bp = (bm >> i & 1u) != 0 ? image_part(base, i) : nullptr;
        const std::uint8_t* np = image_part(now, i);
        if (bp == nullptr || !equal(*t.programs[i], bp, np)) changed_mask |= std::uint64_t{1} << i;
    }
    if (n != 0) {
        const std::uint32_t idx_bits = n <= 1 ? 0u : static_cast<std::uint32_t>(std::bit_width(n - 1));
        if (n <= 1 + idx_bits) {
            w.write(changed_mask, n);
        } else {
            const std::uint32_t k = static_cast<std::uint32_t>(std::popcount(changed_mask));
            const bool sparse = (k + 1 + k * idx_bits) < n;
            w.bit(!sparse);
            if (sparse) {
                for (std::uint32_t c = 0; c < k; ++c) w.bit(true);
                w.bit(false);
                for (std::uint32_t i = 0; i < n; ++i)
                    if ((changed_mask >> i & 1u) != 0) w.write(i, idx_bits);
            } else {
                w.write(changed_mask, n);
            }
        }
    }
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((changed_mask >> i & 1u) == 0) continue;
        const std::uint8_t* bp = (bm >> i & 1u) != 0 ? image_part(base, i) : nullptr;
        encode(*t.programs[i], bp, image_part(now, i), w, map, audience);
    }
}

bool decode_ghost(const GhostType& t, const std::uint8_t* base, BitReader& r, std::vector<std::uint8_t>& out, Audience audience, bool parse_only) {
    const std::uint32_t n = t.count();
    const bool delta = base != nullptr || parse_only;
    if (!delta) {
        const std::uint64_t nm = r.read(n);
        if (!r.ok() || (n < 64 && (nm >> n) != 0)) return false;
        std::uint64_t nd = 0;
        for (std::uint32_t i = 0; i < n; ++i)
            if (((t.enableable & nm) >> i & 1u) != 0 && r.bit()) nd |= std::uint64_t{1} << i;
        out.assign(t.header_bytes(), 0);
        store<std::uint64_t>(out.data() + 8 + 4 * static_cast<std::size_t>(n), nd);
        thread_local std::vector<std::uint8_t> part;
        for (std::uint32_t i = 0; i < n; ++i) {
            if ((nm >> i & 1u) == 0) continue;
            if (t.programs[i] == nullptr) return false;
            const auto off = static_cast<std::uint32_t>(out.size());
            if (!r.bit()) return false;  // unchanged against no baseline: malformed
            if (!decode(*t.programs[i], nullptr, r, part, audience)) return false;
            out.insert(out.end(), part.begin(), part.end());
            store<std::uint32_t>(out.data() + 8 + 4 * i, off);
        }
        store<std::uint64_t>(out.data(), nm);
        return r.ok();
    }
    const std::uint64_t bm = base != nullptr ? image_mask(base) : 0;
    const bool presence_changed = r.bit();
    const std::uint64_t nm = presence_changed ? r.read(n) : bm;
    if (!r.ok() || (n < 64 && (nm >> n) != 0)) return false;
    std::uint64_t nd = base != nullptr ? (image_disabled(t, base) & t.enableable & nm) : 0;
    if (t.enableable != 0 && r.bit()) {
        nd = 0;
        for (std::uint32_t i = 0; i < n; ++i)
            if ((t.enableable >> i & 1u) != 0 && r.bit()) nd |= std::uint64_t{1} << i;
        nd &= nm;
    }
    std::uint64_t changed_mask = 0;
    if (n != 0) {
        const std::uint32_t idx_bits = n <= 1 ? 0u : static_cast<std::uint32_t>(std::bit_width(n - 1));
        if (n <= 1 + idx_bits || r.bit()) {
            changed_mask = r.read(n);
        } else {
            std::uint32_t k = 0;
            while (r.bit()) {
                if (++k > n) return false;
            }
            std::int32_t prev = -1;
            for (std::uint32_t c = 0; c < k; ++c) {
                const std::uint64_t idx = r.read(idx_bits);
                if (!r.ok() || idx >= n || static_cast<std::int32_t>(idx) <= prev) return false;
                changed_mask |= std::uint64_t{1} << idx;
                prev = static_cast<std::int32_t>(idx);
            }
        }
    }
    if (!r.ok()) return false;
    if (!parse_only && (changed_mask & ~nm) != 0) return false;
    thread_local std::vector<std::uint8_t> part;
    if (parse_only) {
        for (std::uint32_t i = 0; i < n; ++i) {
            if ((changed_mask >> i & 1u) == 0) continue;
            if (t.programs[i] == nullptr) return false;
            if (!decode(*t.programs[i], nullptr, r, part, audience, true)) return false;
        }
        return r.ok();
    }
    out.assign(t.header_bytes(), 0);
    store<std::uint64_t>(out.data() + 8 + 4 * static_cast<std::size_t>(n), nd);
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((nm >> i & 1u) == 0) continue;
        if (t.programs[i] == nullptr) return false;
        const std::uint8_t* bp = (bm >> i & 1u) != 0 ? image_part(base, i) : nullptr;
        const auto off = static_cast<std::uint32_t>(out.size());
        if ((changed_mask >> i & 1u) == 0) {
            if (bp == nullptr) return false;
            out.insert(out.end(), bp, bp + image_size(*t.programs[i], bp));
        } else {
            if (!decode(*t.programs[i], bp, r, part, audience)) return false;
            out.insert(out.end(), part.begin(), part.end());
        }
        store<std::uint32_t>(out.data() + 8 + 4 * i, off);
    }
    store<std::uint64_t>(out.data(), nm);
    return r.ok();
}

void restore_ghost(const GhostType& t, const std::uint8_t* image, ecs::World& w, ecs::Entity e, const EntityMap* map, Audience audience) {
    const std::uint64_t m = image_mask(image);
    for (std::uint32_t i = 0; i < t.count(); ++i) {
        const ecs::TypeId type = t.components[i];
        if ((m >> i & 1u) == 0) {
            if (w.has(e, type)) w.remove(e, type);
            continue;
        }
        if (t.programs[i] == nullptr) continue;
        if (!w.has(e, type) && !w.add(e, type)) continue;
        if (void* p = w.get(e, type)) restore(*t.programs[i], image_part(image, i), p, map, audience);
        if ((t.enableable >> i & 1u) != 0) {
            const bool on = (image_disabled(t, image) >> i & 1u) == 0;
            if (w.component_enabled(e, type) != on) w.set_component_enabled(e, type, on);
        }
    }
}

void interpolate_ghost(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, float f, float teleport, std::vector<std::uint8_t>& out) {
    const std::uint32_t n = t.count();
    const std::uint64_t am = image_mask(a), bm = image_mask(b);
    out.assign(t.header_bytes(), 0);
    // the bits of the older image hold until the pair moves on, as the entity bit does
    store<std::uint64_t>(out.data() + 8 + 4 * static_cast<std::size_t>(n), image_disabled(t, a));
    thread_local std::vector<std::uint8_t> part;
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((am >> i & 1u) == 0 || t.programs[i] == nullptr) continue;
        const auto off = static_cast<std::uint32_t>(out.size());
        const std::uint8_t* ap = image_part(a, i);
        if ((bm >> i & 1u) != 0) {
            interpolate(*t.programs[i], ap, image_part(b, i), f, teleport, part);
            out.insert(out.end(), part.begin(), part.end());
        } else {
            out.insert(out.end(), ap, ap + image_size(*t.programs[i], ap));
        }
        store<std::uint32_t>(out.data() + 8 + 4 * i, off);
    }
    store<std::uint64_t>(out.data(), am);
}

void extrapolate_ghost(const GhostType& t, const std::uint8_t* a, const std::uint8_t* b, float f, std::vector<std::uint8_t>& out) {
    const std::uint32_t n = t.count();
    const std::uint64_t am = image_mask(a), bm = image_mask(b);
    out.assign(t.header_bytes(), 0);
    store<std::uint64_t>(out.data() + 8 + 4 * static_cast<std::size_t>(n), image_disabled(t, b));
    thread_local std::vector<std::uint8_t> part;
    for (std::uint32_t i = 0; i < n; ++i) {
        if ((bm >> i & 1u) == 0 || t.programs[i] == nullptr) continue;
        const auto off = static_cast<std::uint32_t>(out.size());
        const std::uint8_t* bp = image_part(b, i);
        if ((am >> i & 1u) != 0) {
            extrapolate(*t.programs[i], image_part(a, i), bp, f, part);
            out.insert(out.end(), part.begin(), part.end());
        } else {
            out.insert(out.end(), bp, bp + image_size(*t.programs[i], bp));
        }
        store<std::uint32_t>(out.data() + 8 + 4 * i, off);
    }
    store<std::uint64_t>(out.data(), bm);
}

bool image_world_pose(const GhostType& t, const std::uint8_t* image, schema::Vec3d& position, schema::Quatd& rotation) noexcept {
    if (t.world_position >= 0 && (image_mask(image) >> t.world_position & 1u) != 0) {
        const std::uint8_t* part = image_part(image, static_cast<std::uint32_t>(t.world_position));
        std::memcpy(&position, part + offsetof(scene::WorldPosition, ecef), sizeof(schema::Vec3d));
        std::memcpy(&rotation, part + offsetof(scene::WorldPosition, rotation), sizeof(schema::Quatd));
        return true;
    }
    if (t.transform < 0 || (image_mask(image) >> t.transform & 1u) == 0) return false;
    const std::uint8_t* part = image_part(image, static_cast<std::uint32_t>(t.transform));
    schema::Vec3 p{};
    schema::Quat r{};
    std::memcpy(&p, part + offsetof(scene::Transform, position), sizeof(schema::Vec3));
    std::memcpy(&r, part + offsetof(scene::Transform, rotation), sizeof(schema::Quat));
    position = {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
    rotation = {static_cast<double>(r.x), static_cast<double>(r.y), static_cast<double>(r.z), static_cast<double>(r.w)};
    return true;
}

bool image_world_position(const GhostType& t, const std::uint8_t* image, schema::Vec3d& out) noexcept {
    if (t.world_position >= 0 && (image_mask(image) >> t.world_position & 1u) != 0) {
        std::memcpy(&out, image_part(image, static_cast<std::uint32_t>(t.world_position)) + offsetof(scene::WorldPosition, ecef), sizeof(schema::Vec3d));
        return true;
    }
    if (t.transform < 0 || (image_mask(image) >> t.transform & 1u) == 0) return false;
    schema::Vec3 p{};
    std::memcpy(&p, image_part(image, static_cast<std::uint32_t>(t.transform)) + offsetof(scene::Transform, position), sizeof(schema::Vec3));
    out = {static_cast<double>(p.x), static_cast<double>(p.y), static_cast<double>(p.z)};
    return true;
}

bool image_pose(const GhostType& t, const std::uint8_t* image, schema::Vec3& position, schema::Quat& rotation) noexcept {
    if (t.world_position >= 0 && (image_mask(image) >> t.world_position & 1u) != 0) {
        schema::Vec3d p{};
        schema::Quatd r{};
        if (!image_world_pose(t, image, p, r)) return false;
        position = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        rotation = {static_cast<float>(r.x), static_cast<float>(r.y), static_cast<float>(r.z), static_cast<float>(r.w)};
        return true;
    }
    if (t.transform < 0 || (image_mask(image) >> t.transform & 1u) == 0) return false;
    const std::uint8_t* part = image_part(image, static_cast<std::uint32_t>(t.transform));
    std::memcpy(&position, part + offsetof(scene::Transform, position), sizeof(schema::Vec3));
    std::memcpy(&rotation, part + offsetof(scene::Transform, rotation), sizeof(schema::Quat));
    return true;
}

bool image_position(const GhostType& t, const std::uint8_t* image, schema::Vec3& out) noexcept {
    if (t.world_position >= 0 && (image_mask(image) >> t.world_position & 1u) != 0) {
        schema::Vec3d p{};
        if (!image_world_position(t, image, p)) return false;
        out = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        return true;
    }
    if (t.transform < 0 || (image_mask(image) >> t.transform & 1u) == 0) return false;
    std::memcpy(&out, image_part(image, static_cast<std::uint32_t>(t.transform)) + offsetof(scene::Transform, position), sizeof(schema::Vec3));
    return true;
}

namespace {

void collect_presses(const schema::Type& t, std::uint32_t base, std::vector<std::uint32_t>& out, int depth) {
    if (depth > 8) return;
    for (const schema::Field& f : t.fields) {
        if (f.kind != schema::Kind::Struct) continue;
        for (std::uint32_t e = 0; e < (f.count == 0 ? 1 : f.count); ++e) {
            const std::uint32_t at = base + f.offset + e * f.size;
            if (f.type == kInputPress) out.push_back(at);
            else if (const schema::Type* n = schema::find_type(f.type)) collect_presses(*n, at, out, depth + 1);
        }
    }
}

struct Presses {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::pair<std::uint64_t, std::vector<std::uint32_t>>> by_type;  // layout and offsets
};
Presses& presses() {
    static Presses& p = *new Presses();  // never destroyed: sessions may run until the process ends
    return p;
}

}  // namespace

const std::vector<std::uint32_t>& press_offsets(std::uint64_t type) {
    static const std::vector<std::uint32_t> none;
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr) return none;
    Presses& p = presses();
    std::lock_guard lock(p.mutex);
    const std::uint64_t layout = schema::layout_fingerprint(*t);
    auto& e = p.by_type[type];
    if (e.first != layout) {
        e.first = layout;
        e.second.clear();
        collect_presses(*t, 0, e.second, 0);
    }
    return e.second;
}

void to_running(std::uint64_t type, std::uint8_t* value, const std::uint8_t* previous_running) {
    for (const std::uint32_t off : press_offsets(type)) {
        const std::uint32_t before = previous_running != nullptr ? load<std::uint32_t>(previous_running + off) : 0;
        store<std::uint32_t>(value + off, before + load<std::uint32_t>(value + off));
    }
}

void take_presses(std::uint64_t type, std::uint8_t* running, const std::uint8_t* before) {
    if (before == nullptr) return;
    for (const std::uint32_t off : press_offsets(type)) store<std::uint32_t>(running + off, load<std::uint32_t>(running + off) - load<std::uint32_t>(before + off));
}

void to_presses(std::uint64_t type, std::uint8_t* value, const std::uint8_t* running, std::uint8_t* applied) {
    for (const std::uint32_t off : press_offsets(type)) {
        const std::uint32_t r = load<std::uint32_t>(running + off), a = load<std::uint32_t>(applied + off);
        // a running count below the applied one is a new command stream (a reconnect): nothing to catch up; a tick takes kMaxPressesPerTick
        store<std::uint32_t>(value + off, r >= a ? std::min(r - a, kMaxPressesPerTick) : 0);
        store<std::uint32_t>(applied + off, r);
    }
}

namespace {
struct Bound {
    ServerReplication* server = nullptr;
    ClientReplication* client = nullptr;
};
struct Registry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, Bound> worlds;
    std::unordered_map<std::uint64_t, std::uint32_t> event_routes;
    std::unordered_set<std::uint64_t> inputs;
};
Registry& registry() {
    static Registry& r = *new Registry();  // never destroyed: sessions may run until the process ends
    return r;
}
}  // namespace

void bind_world(const ecs::World& w, ServerReplication* server, ClientReplication* client) {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    r.worlds[w.id()] = Bound{server, client};
}

void unbind_world(std::uint64_t world_id) {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    r.worlds.erase(world_id);
}

std::int64_t now_or(const std::function<std::int64_t()>& clock) noexcept { return clock ? clock() : platform::monotonic_ns(); }

}  // namespace detail

static bool may_travel(std::uint64_t type) {
    const schema::Type* t = schema::find_type(type);
    const std::string why = t != nullptr ? unstated_network_type(*t, core::modules()) : std::string();
    if (!why.empty()) core::emit(core::Severity::Error, "replication", why);
    return why.empty();
}

void register_event_component(std::uint64_t type, std::uint32_t routes) {
    if (routes != 0 && !may_travel(type)) return;
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    r.event_routes[type] = routes;
}

std::uint32_t event_component_routes(std::uint64_t type) noexcept {
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    const auto it = r.event_routes.find(type);
    return it == r.event_routes.end() ? 0 : it->second;
}

std::vector<std::uint64_t> event_component_types() {
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    std::vector<std::uint64_t> out;
    out.reserve(r.event_routes.size());
    for (const auto& [type, routes] : r.event_routes) out.push_back(type);
    std::sort(out.begin(), out.end());
    return out;
}

bool register_input(std::uint64_t type) {
    if (const schema::Type* t = schema::find_type(type); t != nullptr && !defaults_copy_as_bytes(*t)) {
        core::emit(core::Severity::Error, "replication", "register_input: " + std::string(t->name) + " refused: its default value holds memory a byte copy would share");
        return false;
    }
    if (!may_travel(type)) return false;
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    r.inputs.insert(type);
    return true;
}

bool is_input(std::uint64_t type) noexcept {
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    return r.inputs.contains(type);
}

ServerReplication* server_of(const ecs::World& w) noexcept {
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(w.id());
    return it == r.worlds.end() ? nullptr : it->second.server;
}

ClientReplication* client_of(const ecs::World& w) noexcept {
    detail::Registry& r = detail::registry();
    std::lock_guard lock(r.mutex);
    const auto it = r.worlds.find(w.id());
    return it == r.worlds.end() ? nullptr : it->second.client;
}

namespace {

// a ghost in a client world is the server's to simulate: navigation's agents skip it there (manual 27, "Navigation")
bool simulates(const ecs::World& world, ecs::Entity entity) { return !world.has<NetGhost>(entity) || client_of(world) == nullptr; }

const schema::Registration g_authority{[] {
    navigation::set_authority(&simulates);
    physics::set_ragdoll_authority(&simulates);
}};

}  // namespace

NetRole role_of(const ecs::World& w) noexcept {
    if (server_of(w) != nullptr) return NetRole::Server;
    if (client_of(w) != nullptr) return NetRole::Client;
    return NetRole::None;
}

void InputHistory::add(NetTick tick, std::span<const std::uint8_t> value) {
    if (slots_.size() != capacity_) slots_.resize(capacity_);
    // a full ring trades slots with it: with an image's room from the start none of them allocates again
    counted_.reserve(value.size());
    // where it goes: after the newest entry pos or before it, searched from the newest end, where ticks arrive
    std::size_t pos = count_;
    while (pos > 0 && !tick.newer_than((*this)[pos - 1].tick)) {
        if ((*this)[pos - 1].tick == tick) {
            (*this)[pos - 1].value.assign(value.begin(), value.end());
            return;
        }
        --pos;
    }
    if (count_ == capacity_) {
        if (pos == 0) return;  // older than everything a full history holds
        std::swap(counted_, (*this)[0].value);
        head_ = static_cast<std::uint32_t>(slot(1));
        --count_;
        --pos;
    }
    // a slot past the newest, then moved down to its place; swaps keep every slot's storage
    for (std::size_t i = count_; i > pos; --i) std::swap((*this)[i], (*this)[i - 1]);
    ++count_;
    InputEntry& e = (*this)[pos];
    e.tick = tick;
    e.value.assign(value.begin(), value.end());
}

void InputHistory::clear() noexcept {
    if (count_ != 0) std::swap(counted_, (*this)[count_ - 1].value);
    count_ = 0;
    ++clears_;
}

const std::uint8_t* InputHistory::counts_before(NetTick tick) const noexcept JAGE_LIFETIMEBOUND {
    if (const InputEntry* before = at(NetTick{tick.value - 1})) return before->value.data();
    return counted_.empty() ? nullptr : counted_.data();
}

const InputEntry* InputHistory::at(NetTick tick) const noexcept JAGE_LIFETIMEBOUND {
    for (std::size_t i = count_; i > 0; --i)
        if (tick.since((*this)[i - 1].tick) >= 0) return &(*this)[i - 1];
    return nullptr;
}

}  // namespace jage::replication

// the schema of replication's components
using NetTick = jage::replication::NetTick;
using InputPress = jage::replication::InputPress;
using NetConnection = jage::replication::NetConnection;
using NetConnectionId = jage::replication::NetConnectionId;
using NetServerStanding = jage::replication::NetServerStanding;
using NetClientStanding = jage::replication::NetClientStanding;
using NetInGame = jage::replication::NetInGame;
using NetApproved = jage::replication::NetApproved;
using NetDisconnectRequest = jage::replication::NetDisconnectRequest;
using NetCommandTarget = jage::replication::NetCommandTarget;
using NetFocus = jage::replication::NetFocus;
using NetGhost = jage::replication::NetGhost;
using NetGhostPrefab = jage::replication::NetGhostPrefab;
using NetOwner = jage::replication::NetOwner;
using NetOwnedLocally = jage::replication::NetOwnedLocally;
using NetStandIn = jage::replication::NetStandIn;
using NetAwaitsCommand = jage::replication::NetAwaitsCommand;
using NetSwitchPhase = jage::replication::NetSwitchPhase;
using NetSwitch = jage::replication::NetSwitch;
using NetPredicted = jage::replication::NetPredicted;
using NetPredictedSpawn = jage::replication::NetPredictedSpawn;
using Simulated = jage::replication::Simulated;
using NetAutoCommandTarget = jage::replication::NetAutoCommandTarget;
using NetInterpolationDelay = jage::replication::NetInterpolationDelay;
using NetImportance = jage::replication::NetImportance;
using NetAlwaysRelevant = jage::replication::NetAlwaysRelevant;
using NetRelevanceRadius = jage::replication::NetRelevanceRadius;
using NetCarrier = jage::replication::NetCarrier;
using NetEventSource = jage::replication::NetEventSource;
using NetEventTarget = jage::replication::NetEventTarget;
using NetTime = jage::replication::NetTime;
using NetTickRate = jage::replication::NetTickRate;
using NetWorldInfo = jage::replication::NetWorldInfo;
using NetDriver = jage::replication::NetDriver;
using NetRelevancy = jage::replication::NetRelevancy;
using NetHitShape = jage::replication::NetHitShape;
using NetHitRig = jage::replication::NetHitRig;
using NetRole = jage::replication::NetRole;
using NetLinkState = jage::replication::NetLinkState;
using NetGhostMode = jage::replication::NetGhostMode;
using NetRelevancyMode = jage::replication::NetRelevancyMode;
using NetDisconnectReason = jage::replication::NetDisconnectReason;
using NetProtocolVersion = jage::replication::NetProtocolVersion;
using NetSendSettings = jage::replication::NetSendSettings;
using NetSeesAll = jage::replication::NetSeesAll;
using NetExtrapolation = jage::replication::NetExtrapolation;
using DrawnBetweenSteps = jage::replication::DrawnBetweenSteps;
using NetPriorityEntry = jage::replication::NetPriorityEntry;
using NetConnectionPriority = jage::replication::NetConnectionPriority;

JAGE_ENUM(NetRole, {"None", 0}, {"Server", 1}, {"Client", 2}, {"ThinClient", 3});
JAGE_ENUM(NetLinkState, {"Connecting", 0}, {"Connected", 1}, {"Disconnected", 2}, {"Standing", 3}, {"Resumed", 4});
JAGE_ENUM(NetSwitchPhase, {"Waiting", 0}, {"Arrived", 1}, {"Failed", 2}, {"TimedOut", 3});
JAGE_ENUM(NetGhostMode, {"Interpolated", 0}, {"Predicted", 1}, {"OwnerPredicted", 2});
JAGE_ENUM(NetRelevancyMode, {"Disabled", 0}, {"SetIsRelevant", 1}, {"SetIsIrrelevant", 2});
JAGE_ENUM(NetDisconnectReason, {"None", 0}, {"Requested", 1}, {"Timeout", 2}, {"Denied", 3}, {"TokenExpired", 4}, {"ConnectFailed", 5},
          {"ProtocolError", 6}, {"ServerShutdown", 7}, {"VersionMismatch", 8}, {"NotApproved", 9}, {"AuthenticationFailed", 10}, {"ClosedByPeer", 11});
JAGE_STRUCT_IMPL(NetTick, 1) { JAGE_FIELD(value).doc("the server tick, 0 invalid; ticks compare by their wrapping distance"); }
JAGE_STRUCT_IMPL(InputPress, 1) { JAGE_FIELD(count).doc("presses in this tick; the client sends running totals, so a lost packet loses no press"); }
JAGE_COMPONENT_IMPL(NetConnection, 3) {
    JAGE_FIELD(slot).read_only().doc("the transport's client index on the server, 0 on a client");
    JAGE_FIELD(state).read_only().doc("connecting, connected or disconnected (one tick on the server, then the entity goes)");
    JAGE_FIELD(reason).read_only().doc("why it closed, once disconnected: the transport's reason, the one the peer gave, or ClosedByPeer; a client keeps it through a rejoin until the next welcome");
    JAGE_FIELD(client_id).read_only().doc("the client id of the connect token");
    JAGE_FIELD(session).hidden().doc("the session of the world, for the C# surface");
    JAGE_FIELD(game_code).read_only().doc("the game-defined disconnect code, 0 when unspecified and on every close replication makes itself (a version refusal's details travel in the server's version); kept like reason");
}
JAGE_COMPONENT_IMPL(NetConnectionId, 1) {
    b.enableable();
    JAGE_FIELD(value).read_only().doc("the connection's id, 1 and up, assigned by the server; off on the server in a closed connection's closing step");
}
JAGE_COMPONENT_IMPL(NetServerStanding, 1) { JAGE_FIELD(seconds).read_only().doc("how long the server has taken no step while its process lives; the component goes when it runs again"); }
JAGE_COMPONENT_IMPL(NetClientStanding, 1) { JAGE_FIELD(seconds).read_only().doc("how long this client's player has stood or been away while the connection holds; the component goes with the client's next update"); }
JAGE_COMPONENT_IMPL(NetInGame, 1) {}
JAGE_COMPONENT_IMPL(NetApproved, 1) {}
JAGE_COMPONENT_IMPL(NetDisconnectRequest, 3) {
    JAGE_FIELD(game_code).doc("the game-defined disconnect code sent by the server, 0 when unspecified");
    JAGE_FIELD(reason).doc("the reason the peer learns; None closes as Requested");
}
JAGE_COMPONENT_IMPL(NetCommandTarget, 1) { JAGE_FIELD(target).doc("the entity the connection's inputs drive"); }
JAGE_COMPONENT_IMPL(NetFocus, 1) { JAGE_FIELD(position).doc("the connection's interest focus; without it the command target's position"); }
JAGE_COMPONENT_IMPL(NetGhost, 1) {
    JAGE_FIELD(id).read_only().doc("the ghost id, stable for the ghost's life and never reused");
    JAGE_FIELD(type).read_only().doc("the name hash of the ghost type");
    JAGE_FIELD(spawn_tick).read_only().doc("the server tick it appeared at");
    JAGE_FIELD(mode).doc("interpolated, predicted, or predicted by its owner and interpolated by the others");
}
JAGE_COMPONENT_IMPL(NetGhostPrefab, 1) { JAGE_FIELD(type).read_only().doc("the ghost type this disabled entity is the template of"); }
JAGE_COMPONENT_IMPL(NetOwner, 1) { JAGE_FIELD(connection).replicated().doc("the owning connection's id, 0 for the server"); }
JAGE_COMPONENT_IMPL(NetOwnedLocally, 1) {}
JAGE_COMPONENT_IMPL(NetStandIn, 1) {}
JAGE_COMPONENT_IMPL(NetAwaitsCommand, 1) {
    b.doc("server: an arrived body whose owner has kept commands for it: not simulated before the first of them reaches its tick (manual 27)");
    JAGE_FIELD(ticks).doc("ticks it waits at most, then it is simulated without one");
}
JAGE_COMPONENT_IMPL(NetSwitch, 1) {
    b.not_saved();
    b.doc("client, on the connection entity: the newest switch in place to another server (manual 27)");
    JAGE_FIELD(phase).read_only().doc("waiting for the next server's body; arrived; failed: refused or lost before it came; timed out: the stand-in went after stand_in_seconds");
    JAGE_FIELD(seconds).read_only().doc("seconds since the switch began, at its end how long it took");
}
JAGE_COMPONENT_IMPL(NetPredicted, 1) {}
JAGE_COMPONENT_IMPL(NetPredictedSpawn, 1) { JAGE_FIELD(tick).read_only().doc("the predicted tick that spawned it; unmatched, it goes when that tick is confirmed"); }
JAGE_COMPONENT_IMPL(Simulated, 1) { b.engine_owned(); }
JAGE_COMPONENT_IMPL(NetAutoCommandTarget, 1) { JAGE_FIELD(enabled).doc("the owner's inputs reach this ghost without a command target"); }
JAGE_COMPONENT_IMPL(NetInterpolationDelay, 1) { JAGE_FIELD(ticks).read_only().doc("how far behind its inputs the owner saw the world: the rewind of lag compensation"); }
JAGE_COMPONENT_IMPL(NetImportance, 1) { JAGE_FIELD(value).min(0).doc("scales the ghost's send priority"); }
JAGE_COMPONENT_IMPL(NetAlwaysRelevant, 1) {}
JAGE_COMPONENT_IMPL(NetRelevanceRadius, 1) {
    b.doc("on the server: how far around a player this ghost is relevant, in place of the radius of its type or the zone");
    JAGE_FIELD(enter_radius).min(0).doc("metres along the ground within which a client gets the ghost, whatever its height; 0 leaves it to its type or the zone");
    JAGE_FIELD(leave_radius).min(0).doc("metres along the ground past which a client that has it loses it; at or below enter_radius it is that and a margin");
    JAGE_FIELD(height_limit).min(0).doc("the most metres it may be above or below the player; 0 is any height");
}
JAGE_COMPONENT_IMPL(NetCarrier, 1) { b.doc("a ghost characters stand on and are carried by: a predicting client poses it at the end of the tick before each predicted tick (manual 27)"); }
JAGE_COMPONENT_IMPL(NetExtrapolation, 1) {
    JAGE_FIELD(max_ticks).doc("ticks a client runs the ghost on past its newest state at the pace of its newest two, on the prefab of every world; 0 (the zero value of a C# struct) holds");
}
JAGE_COMPONENT_IMPL(NetSeesAll, 1) { b.doc("server, on a connection entity: every placed ghost is in its interest, at the full rate and without the distance falloff; the server reads its own world only"); }
JAGE_COMPONENT_IMPL(DrawnBetweenSteps, 1) {
    b.doc("on a root entity of a client world that a step places beside a ghost: every frame draws it with the ghosts, its children with it, and the next step finds the step's pose again (manual 27)");
    JAGE_FIELD(ghost).doc("the ghost whose drawn offset moves the entity, whichever time line draws that ghost; null: the entity is drawn between its own last two steps, as a predicted ghost is");
}
JAGE_STRUCT_IMPL(NetPriorityEntry, 1) {
    JAGE_FIELD(ghost).doc("the ghost id (NetGhost.id) whose send priority is scaled for this connection");
    JAGE_FIELD(weight).min(0).doc("multiplied into the ghost's send priority for this connection (finite, 0 to 1e6; 0: only when nothing else is waiting)");
}
JAGE_COMPONENT_IMPL(NetConnectionPriority, 1) {
    b.doc("server, on a connection entity: per-ghost priority weights multiplied into each candidate's priority for that connection (manual 27)");
    JAGE_FIELD(entries).doc("ghost id and weight pairs applied to this connection's snapshot priority");
}
JAGE_COMPONENT_IMPL(NetEventSource, 1) { JAGE_FIELD(connection).read_only().doc("the connection a received event came from"); }
JAGE_COMPONENT_IMPL(NetEventTarget, 1) { JAGE_FIELD(connection).doc("where the event goes; null: every connection in game (server) or the server (client)"); }
JAGE_COMPONENT_IMPL(NetTime, 1) {
    JAGE_FIELD(server_tick).read_only().doc("the tick being simulated; on a client the predicted tick");
    JAGE_FIELD(server_tick_fraction).read_only().doc("how much of the tick has elapsed, 1 for whole ticks");
    JAGE_FIELD(interpolation_tick).read_only().doc("client: the tick the client drew for remote ghosts, never past the newest snapshot");
    JAGE_FIELD(interpolation_fraction).read_only().doc("client: from the tick before the interpolation tick (0) to it (1), a lag-compensation view");
    JAGE_FIELD(confirmed_tick).read_only().doc("client: the newest snapshot applied");
    JAGE_FIELD(resimulating).read_only().doc("1 while a client replays ticks after a correction");
    JAGE_FIELD(rtt_ms).read_only().doc("client: the round trip to the server");
}
JAGE_COMPONENT_IMPL(NetTickRate, 1) {
    JAGE_FIELD(simulation_hz).read_only().doc("server ticks per second");
    JAGE_FIELD(send_hz).read_only().doc("snapshots per second: on the server the applied rate, on a client the rate it observes from the snapshot ticks");
    JAGE_FIELD(max_steps_per_frame).doc("steps a frame may run to catch up");
    JAGE_FIELD(interpolation_ticks).read_only().doc("client: the current interpolation delay");
}
JAGE_COMPONENT_IMPL(NetWorldInfo, 1) {
    JAGE_FIELD(role).read_only().doc("server, client or thin client");
    JAGE_FIELD(session).hidden().doc("the session of the world, for the C# surface");
}
JAGE_COMPONENT_IMPL(NetDriver, 1) { JAGE_FIELD(session).hidden().doc("the session whose transport the world runs on"); }
JAGE_COMPONENT_IMPL(NetRelevancy, 1) {
    JAGE_FIELD(mode).doc("disabled; only the set's pairs are relevant; or the set's pairs are irrelevant");
    JAGE_FIELD(session).hidden().doc("the session that holds the set, for the C# surface");
}
JAGE_COMPONENT_IMPL(NetProtocolVersion, 2) {
    JAGE_FIELD(engine).read_only().doc("the wire format of this engine build");
    JAGE_FIELD(game).doc("the game's own protocol version: a client of another one is closed with VersionMismatch");
    JAGE_FIELD(events).read_only().doc("hash of the network events, event components and inputs with their routes and fields");
    JAGE_FIELD(components).read_only().doc("hash of the replicated components and their fields");
    JAGE_FIELD(code).read_only().doc("the game's sources: the first 16 hex digits of its sources hash, 0 when none is known");
    JAGE_FIELD(build).read_only().doc("the engine build: the first 12 hex digits of its commit, 0 when unknown");
}
JAGE_COMPONENT_IMPL(NetSendSettings, 4) {
    JAGE_FIELD(snapshot_bytes).min(128).doc("bytes a snapshot to one connection may carry, also bounded by the transport's send budget");
    JAGE_FIELD(enter_radius).doc("interest: ghosts within this distance of a focus join, below 0 everything");
    JAGE_FIELD(leave_radius).doc("interest: members stay until this distance");
    JAGE_FIELD(distance_priority).min(0).doc("a ghost's priority falls with distance d by 1 / (1 + d * this)");
    JAGE_FIELD(ring1_radius).min(0).doc("beyond this distance from every focus a ghost goes at most every ring1_interval ticks; 0: no ring");
    JAGE_FIELD(ring1_interval).min(1).doc("ticks between two sends of a ghost beyond ring1_radius");
    JAGE_FIELD(ring2_radius).min(0).doc("the next ring, further out");
    JAGE_FIELD(ring2_interval).min(1).doc("ticks between two sends beyond ring2_radius");
    JAGE_FIELD(ring3_radius).min(0).doc("the outermost ring");
    JAGE_FIELD(ring3_interval).min(1).doc("ticks between two sends beyond ring3_radius");
    JAGE_FIELD(send_hz).doc("snapshots per second and connection, a divisor of the simulation rate (another value is kept out with a warning); 0: the server's own rate");
    JAGE_FIELD(carrier_radius).min(0).doc("a NetCarrier within this distance of a focus goes first into a snapshot, up to half of its bytes, as one under a character the connection sees does at any distance");
    JAGE_FIELD(owned_priority).min(0).doc("multiplies the send priority of ghosts this connection owns, up to 1e6; 0 counts as 1, so settings written without it do not starve the own body");
}
JAGE_COMPONENT_IMPL(NetHitShape, 1) {
    JAGE_FIELD(radius).min(0).doc("the sphere lag compensation tests, around the Transform's position");
    JAGE_FIELD(center).doc("the sphere's offset from the position");
}
JAGE_COMPONENT_IMPL(NetHitRig, 1) { JAGE_FIELD(rig).doc("the capsules lag compensation tests in the root's space: a rig of NetLag.AddRig, 0 for the NetHitShape sphere"); }

static const jage::schema::Registration jage_net_prefab_marker{[] { jage::ecs::mark_prefab_component(jage::ecs::type_id<NetGhostPrefab>()); }};

namespace jage::replication {
void link_components() noexcept {}
}  // namespace jage::replication
