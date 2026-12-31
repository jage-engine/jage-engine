// Pass 4 of the VFX graph compiler: lifetime bounds and the effect's stop bound by interval arithmetic in strict double code (manual 49).
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>

#include "jage/core/detmath.hpp"
#include "jage/vfx/graph_compile.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::vfx::graph {
namespace {
using O = Opcode;
constexpr double kInf = std::numeric_limits<double>::infinity();
constexpr Interval kAll{-kInf, kInf};

Interval hull(Interval a, Interval b) { return {std::min(a.lo, b.lo), std::max(a.hi, b.hi)}; }
bool bad(Interval a) { return std::isnan(a.lo) || std::isnan(a.hi); }
Interval sane(Interval a) { return bad(a) ? kAll : a; }
Interval of4(double a, double b, double c, double d) {
    if (std::isnan(a) || std::isnan(b) || std::isnan(c) || std::isnan(d)) return kAll;
    return {std::min({a, b, c, d}), std::max({a, b, c, d})};
}
Interval mul(Interval a, Interval b) {
    auto m = [](double x, double y) { return (x == 0 || y == 0) ? 0.0 : x * y; };
    return of4(m(a.lo, b.lo), m(a.lo, b.hi), m(a.hi, b.lo), m(a.hi, b.hi));
}
Interval div(Interval a, Interval b) {
    if (b.lo <= 0 && b.hi >= 0) return kAll;
    return of4(a.lo / b.lo, a.lo / b.hi, a.hi / b.lo, a.hi / b.hi);
}
double max_abs(Interval a) { return std::max(std::fabs(a.lo), std::fabs(a.hi)); }

struct Evaluator {
    const Graph& g;
    const Program& p;
    std::vector<Interval> frame;
    const std::map<std::uint32_t, Interval>* attributes = nullptr;

    Interval constant(const Constant& c) const {
        if (c.value.empty()) return {0, 0};
        Interval r{c.value[0], c.value[0]};
        for (const double v : c.value) r = hull(r, Interval{v, v});
        return r;
    }

    Interval property(std::uint32_t index) const {
        if (index >= p.properties.properties.size()) return kAll;
        const std::string& id = p.properties.properties[index].id;
        const Property* prop = g.find_property(id);
        if (prop == nullptr) return kAll;
        if (prop->has_range) return {prop->range_min, prop->range_max};
        if (prop->type == PropertyType::Bool) return {0, 1};
        if (prop->type == PropertyType::Uint) return {0, 4294967295.0};
        return kAll;
    }

    std::vector<Interval> run(const Section& s) const {
        std::vector<Interval> r(s.ops.size(), kAll);
        for (std::size_t i = 0; i < s.ops.size(); ++i) r[i] = sane(eval(s.ops[i], r));
        return r;
    }

    Interval eval(const Op& op, const std::vector<Interval>& r) const {
        auto a = [&](std::size_t k) { return k < op.args.size() && op.args[k] < r.size() ? r[op.args[k]] : kAll; };
        switch (op.code) {
            case O::Const: return op.imm < p.constants.size() ? constant(p.constants[op.imm]) : kAll;
            case O::LoadProperty: return property(op.imm);
            case O::LoadFrame: {
                if (op.imm >= p.properties.frame_values.size()) return kAll;
                const std::uint32_t reg = p.properties.frame_values[op.imm].reg;
                return reg < frame.size() ? frame[reg] : kAll;
            }
            case O::LoadAttribute: {
                if (attributes == nullptr) return kAll;
                const auto it = attributes->find(op.imm);
                return it != attributes->end() ? it->second : kAll;
            }
            case O::DeltaTime: case O::TotalTime: case O::ParticleTotalTime: case O::SpawnTime: return {0, kInf};
            case O::Random: return {0, 1};
            case O::SampleCurve: case O::SampleGradient: {
                if (op.imm >= p.tables.size() || !p.tables[op.imm].property.empty()) return kAll;
                const double b = static_cast<double>(p.tables[op.imm].bound);
                return {-b, b};
            }
            case O::Add: return {a(0).lo + a(1).lo, a(0).hi + a(1).hi};
            case O::Sub: return {a(0).lo - a(1).hi, a(0).hi - a(1).lo};
            case O::Mul: return mul(a(0), a(1));
            case O::Div: return div(a(0), a(1));
            case O::Neg: return {-a(0).hi, -a(0).lo};
            case O::Min: return {std::min(a(0).lo, a(1).lo), std::min(a(0).hi, a(1).hi)};
            case O::Max: return {std::max(a(0).lo, a(1).lo), std::max(a(0).hi, a(1).hi)};
            case O::Clamp: return {std::min(std::max(a(0).lo, a(1).lo), a(2).lo), std::min(std::max(a(0).hi, a(1).hi), a(2).hi)};
            case O::Saturate: case O::Frac: case O::Smoothstep: return {0, 1};
            case O::Abs: {
                const Interval x = a(0);
                if (x.lo >= 0) return x;
                if (x.hi <= 0) return {-x.hi, -x.lo};
                return {0, max_abs(x)};
            }
            case O::Floor: return {std::floor(a(0).lo), std::floor(a(0).hi)};
            case O::Ceil: return {std::ceil(a(0).lo), std::ceil(a(0).hi)};
            case O::Round: return {std::floor(a(0).lo), std::ceil(a(0).hi)};
            case O::Sign: case O::Sin: case O::Cos: return {-1, 1};
            case O::Sqrt: return a(0).lo >= 0 ? Interval{std::sqrt(a(0).lo), std::sqrt(a(0).hi)} : kAll;
            case O::Exp: return {core::detmath::exp(std::max(a(0).lo, -745.0)), std::isinf(a(0).hi) ? kInf : core::detmath::exp(std::min(a(0).hi, 709.0))};
            case O::Lerp: {
                const Interval t = a(2);
                if (t.lo >= 0 && t.hi <= 1) return hull(a(0), a(1));
                return hull(a(0), Interval{a(0).lo + mul(Interval{a(1).lo - a(0).hi, a(1).hi - a(0).lo}, t).lo, a(0).hi + mul(Interval{a(1).lo - a(0).hi, a(1).hi - a(0).lo}, t).hi});
            }
            case O::Select: return hull(a(1), a(2));
            case O::Convert: case O::Slice: case O::Swizzle: return a(0);
            case O::Construct: case O::Insert: {
                Interval h = a(0);
                for (std::size_t k = 1; k < op.args.size(); ++k) h = hull(h, a(k));
                return h;
            }
            case O::CmpEq: case O::CmpNe: case O::CmpLt: case O::CmpLe: case O::CmpGt: case O::CmpGe: case O::And: case O::Or: case O::Xor: case O::Not: case O::LoadAlive: return {0, 1};
            case O::Length: case O::Distance: return {0, kInf};
            default: return kAll;
        }
    }
};

}  // namespace

bool bound_program(const Graph& g, Program& p) {
    Evaluator ev{g, p, {}, nullptr};
    ev.frame = ev.run(p.frame);
    bool ok = true;
    auto frame_at = [&](std::uint32_t reg) { return reg < ev.frame.size() ? ev.frame[reg] : kAll; };
    for (SystemProgram& s : p.systems) {
        if (s.immortal) { s.max_lifetime = kInf; continue; }
        std::uint32_t slot = 0xffffffffu, age_slot = 0xffffffffu;
        for (std::size_t i = 0; i < s.layout.attributes.size(); ++i) {
            if (s.layout.attributes[i].name == "lifetime") slot = static_cast<std::uint32_t>(i);
            if (s.layout.attributes[i].name == "age") age_slot = static_cast<std::uint32_t>(i);
        }
        auto stored = [&](const Section& sec, const std::vector<Interval>& r, std::uint32_t at, Interval fallback, bool& found) {
            Interval out = fallback;
            found = false;
            for (const Op& op : sec.ops)
                if (op.code == O::StoreAttribute && op.imm == at && !op.args.empty()) { out = r[op.args[0]]; found = true; }
            return out;
        };
        auto fail = [&](const std::string& node, const std::string& why, const std::string& setting) {
            p.issues.push_back(Issue{IssueKind::Error, node, "the lifetime of system " + s.name + " has no bound: " + why, {}, -1, setting});
            s.max_lifetime = kInf;
            ok = false;
        };
        ev.attributes = nullptr;
        bool found = false;
        const std::vector<Interval> init = ev.run(s.initialize_ops);
        Interval life = stored(s.initialize_ops, init, slot, kAll, found);
        if (!found) life = {1, 1};
        const Interval start_age = stored(s.initialize_ops, init, age_slot, Interval{0, 0}, found);
        std::map<std::uint32_t, Interval> attrs{{slot, life}, {age_slot, start_age}};
        ev.attributes = &attrs;
        const std::vector<Interval> upd = ev.run(s.update_ops);
        const Interval once = stored(s.update_ops, upd, slot, life, found);
        if (found) {
            const Interval h = hull(life, once);
            attrs[slot] = h;
            const Interval twice = stored(s.update_ops, ev.run(s.update_ops), slot, h, found);
            life = twice.hi > h.hi ? Interval{h.lo, kInf} : h;
        }
        ev.attributes = nullptr;
        // age only grows: every store of the Update adds a value of 0 or more to the loaded age
        std::function<bool(std::uint32_t, int)> grows = [&](std::uint32_t reg, int depth) -> bool {
            if (reg >= s.update_ops.ops.size() || depth > 4096) return false;
            const Op& op = s.update_ops.ops[reg];
            if (op.code == O::LoadAttribute) return op.imm == age_slot;
            if (op.code == O::Add && op.args.size() == 2)
                return (grows(op.args[0], depth + 1) && upd[op.args[1]].lo >= 0) || (grows(op.args[1], depth + 1) && upd[op.args[0]].lo >= 0);
            if (op.code == O::Select && op.args.size() == 3) return grows(op.args[1], depth + 1) && grows(op.args[2], depth + 1);
            return false;
        };
        const Node* update = g.find_node(s.update);
        if (update != nullptr && !update->setting_flag("age_particles", true)) { fail(s.update, "the Update reaps by age but does not age its particles", "age_particles"); continue; }
        bool shrinks = false;
        for (const Op& op : s.update_ops.ops)
            if (op.code == O::StoreAttribute && op.imm == age_slot && !op.args.empty() && !grows(op.args[0], 0)) {
                std::string writer = s.update_ops.ops[op.args[0]].node;
                if (const Context* c = g.find_context(s.update); c != nullptr && writer.empty())
                    for (const std::string& b : c->blocks)
                        if (const Node* bn = g.find_node(b); bn != nullptr && bn->setting("attribute") == "age") { writer = b; break; }
                fail(writer.empty() ? s.update : writer, "the Update sets age other than by adding a value of 0 or more", "");
                shrinks = true;
                break;
            }
        if (shrinks) continue;
        if (!std::isfinite(life.hi) || !std::isfinite(start_age.lo)) {
            fail(s.initialize, "give the values it comes from a range, or set max_lifetime_mode authored with a max_lifetime", "max_lifetime_mode");
        } else {
            s.max_lifetime = std::max(0.0, life.hi - std::min(0.0, start_age.lo));
        }
    }
    // the longest chain of lifetimes through GPU events from each system
    std::vector<double> chain(p.systems.size(), -1);
    std::function<double(std::size_t, int)> chain_of = [&](std::size_t i, int depth) -> double {
        if (chain[i] >= 0) return chain[i];
        double longest = 0;
        if (depth < 1024)
            for (const EventOutput& e : p.systems[i].events)
                if (e.child < p.systems.size()) longest = std::max(longest, chain_of(e.child, depth + 1));
        return chain[i] = p.systems[i].max_lifetime + longest;
    };
    // the span of each spawner from play: its start offset, its delays and loops, its bursts' delays
    std::map<std::string, const SpawnProgram*> by_node;
    for (const SpawnProgram& sp : p.spawners) by_node[sp.node] = &sp;
    std::map<std::string, double> span;
    std::function<double(const SpawnProgram&, int)> span_of = [&](const SpawnProgram& sp, int depth) -> double {
        if (const auto it = span.find(sp.node); it != span.end()) return it->second;
        double start = 0;
        const auto setting = [&](std::string_view key, std::string_view fallback) {
            const core::json::Value* v = sp.settings.find(key);
            return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(fallback);
        };
        double own = 0;
        if (sp.kind == "Event") {
            own = setting("name", "OnPlay") == "OnPlay" ? 0.0 : kInf;
        } else {
            for (const std::string& from : sp.starts) {
                const auto it = by_node.find(from);
                start = std::max(start, it != by_node.end() && depth < 1024 ? span_of(*it->second, depth + 1) : 0.0);
            }
            auto value = [&](std::size_t lo, std::size_t hi, std::string_view mode) {
                if (mode == "none") return 0.0;
                const double a = lo < sp.inputs.size() ? frame_at(sp.inputs[lo]).hi : kInf;
                const double b = hi < sp.inputs.size() ? frame_at(sp.inputs[hi]).hi : kInf;
                return mode == "random" ? std::max(a, b) : a;
            };
            const std::string duration_mode = setting("loop_duration_mode", "infinite"), count_mode = setting("loop_count_mode", "infinite");
            if (duration_mode == "infinite" || count_mode == "infinite") own = kInf;
            else {
                const double duration = value(0, 1, duration_mode), count = std::max(0.0, value(2, 3, count_mode));
                const double before = value(4, 5, setting("delay_before_mode", "none")), after = value(6, 7, setting("delay_after_mode", "none"));
                double burst = 0;
                for (const SpawnBlock& b : sp.blocks) {
                    if (b.kind != "SingleBurst") continue;
                    const core::json::Value* m = b.settings.find("delay_mode");
                    const bool random = m != nullptr && m->type() == core::json::Type::String && m->as_string() == "random";
                    const double d = b.inputs.size() > 2 ? frame_at(b.inputs[2]).hi : kInf;
                    const double dm = b.inputs.size() > 3 ? frame_at(b.inputs[3]).hi : kInf;
                    burst = std::max(burst, random ? std::max(d, dm) : d);
                }
                own = before + count * (std::max(duration, burst) + after);
                if (std::isnan(own)) own = kInf;
            }
        }
        return span[sp.node] = start + own;
    };
    std::map<std::string, std::size_t> system_of;
    for (std::size_t i = 0; i < p.systems.size(); ++i) system_of[p.systems[i].initialize] = i;
    double stop = 0, emission = 0, longest_chain = 0;
    for (const SpawnProgram& sp : p.spawners)
        for (const std::string& t : sp.targets)
            if (const auto it = system_of.find(t); it != system_of.end()) {
                stop = std::max(stop, span_of(sp, 0) + chain_of(it->second, 0));
                emission = std::max(emission, span_of(sp, 0));
            }
    for (std::size_t i = 0; i < p.systems.size(); ++i) longest_chain = std::max(longest_chain, chain_of(i, 0));
    p.stop_finite = std::isfinite(stop);
    p.stop_bound = p.stop_finite ? stop : 0;
    p.emission_bound = p.stop_finite ? emission : 0;
    p.lifetime_chain = std::isfinite(longest_chain) ? longest_chain : 0;
    return ok;
}

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
