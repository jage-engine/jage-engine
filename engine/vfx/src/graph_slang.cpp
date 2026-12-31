// The VFX graph's GPU form (manual 49, "The GPU form"): one Slang compute program per system from the compiler's sections.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/vfx/graph_gpu.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

namespace jage::vfx::graph {
namespace {
using O = Opcode;

std::string num(double v) {
    std::string s = core::json::shortest_number(static_cast<float>(v));
    if (s.find_first_of(".eEn") == std::string::npos) s += ".0";
    return v < 0 ? "(" + s + ")" : s;
}
std::string unum(std::uint32_t v) { return std::to_string(v) + "u"; }

std::string type_name(RegType t) {
    const std::string b(base_name(t.base));
    if (t.width <= 1) return b;
    return b + std::to_string(t.width);
}

enum class Kind : std::uint8_t { Initialize, Update, Output };

// An effect shares one event range. A child reads parent, slot and trigger order.
bool event_layout(const Program& p, GpuProgram& out) {
    const auto& sys = p.systems[out.system];
    out.triggers.resize(sys.events.size());
    std::uint64_t cursor = 0;
    for (std::size_t child = 0; child < p.systems.size(); ++child) {
        const auto stride = static_cast<std::uint32_t>(1 + p.systems[child].source_attributes.size());
        const auto first = cursor;
        for (std::size_t parent = 0; parent < p.systems.size(); ++parent) {
            const auto& sp = p.systems[parent];
            const auto count = static_cast<std::uint32_t>(std::count_if(sp.events.begin(), sp.events.end(), [child](const auto& e) { return e.child == child; }));
            if (count == 0) continue;
            if (parent == out.system) {
                std::uint32_t offset = 0;
                for (std::size_t k = 0; k < sp.events.size(); ++k) if (sp.events[k].child == child)
                    out.triggers[k] = {static_cast<std::uint32_t>(cursor) + stride * offset++, stride * count};
            }
            cursor += static_cast<std::uint64_t>(sp.capacity) * stride * count;
            if (cursor > kMaxGpuVectors) return false;
        }
        if (first == cursor) continue;
        const auto slots = (cursor - first) / stride;
        if (child == out.system) {
            out.event_base = static_cast<std::uint32_t>(first);
            out.event_slots = static_cast<std::uint32_t>(slots);
        }
        cursor += (slots + 63) / 64;
        if (cursor > kMaxGpuVectors || slots > 65535u * 64u) return false;
    }
    if (out.event_slots || !out.triggers.empty()) out.event_vectors = static_cast<std::uint32_t>(cursor);
    return true;
}

struct Gen {
    const Program& p;
    const SystemProgram& sys;
    GpuProgram& out;
    std::vector<std::uint32_t> table_at;
    std::string body;
    const Section* sec = nullptr;
    Kind kind = Kind::Initialize;
    std::uint32_t output = 0;
    bool textures = false;  // a texture is sampled: the program imports the bindless tables
    bool exposed = false;   // the program samples the scene's colour: its records hold their eight-bit colour exposed
    bool gusts = false;     // Scene Wind: the program imports gusts.slang
    bool samplers = false;  // a sampler of vfx_graph_sample.slang: the program imports it and binds gSamples and gColor

    void error(const Op& op, std::string message) { out.issues.push_back(Issue{IssueKind::Error, op.node.empty() ? sys.initialize : op.node, std::move(message), {}, -1, {}}); }

    [[nodiscard]] RegType type_of(std::uint32_t r) const { return sec->ops[r].type; }
    static std::string reg(std::uint32_t r) { return "r" + std::to_string(r); }
    // lane i of register r: a scalar repeats, a missing lane is 0
    [[nodiscard]] std::string lane(std::uint32_t r, std::uint32_t i) const {
        const RegType t = type_of(r);
        if (t.width <= 1) return reg(r);
        if (i >= t.width) return t.base == Base::Bool ? "false" : t.base == Base::Float ? "0.0" : t.base == Base::Uint ? "0u" : "0";
        if (t.width <= 4) return reg(r) + "." + "xyzw"[i];
        return reg(r) + "[" + std::to_string(i) + "]";
    }
    // a lane converted to another base
    [[nodiscard]] std::string lane_as(std::uint32_t r, std::uint32_t i, Base to) const {
        const Base from = type_of(r).base;
        std::string x = lane(r, std::min<std::uint32_t>(i, std::max<std::uint32_t>(type_of(r).width, 1) - 1));
        if (type_of(r).width <= 1) x = reg(r);
        return convert_lane(x, from, to);
    }
    static std::string convert_lane(const std::string& x, Base from, Base to) {
        if (from == to) return x;
        switch (to) {
            case Base::Float: return from == Base::Bool ? "(" + x + " ? 1.0 : 0.0)" : "float(" + x + ")";
            case Base::Uint: return from == Base::Float ? "vg_to_uint(" + x + ")" : from == Base::Int ? "uint(max(" + x + ", 0))" : "(" + x + " ? 1u : 0u)";
            case Base::Int: return from == Base::Float ? "vg_to_int(" + x + ")" : from == Base::Uint ? "int(min(" + x + ", 2147483647u))" : "(" + x + " ? 1 : 0)";
            case Base::Bool: return "(" + x + " != " + (from == Base::Float ? "0.0" : from == Base::Uint ? "0u" : "0") + ")";
        }
        return x;
    }
    // a register as a value of `t`: a scalar repeats, lanes past its width are 0
    [[nodiscard]] std::string as(std::uint32_t r, RegType t) const {
        const RegType rt = type_of(r);
        if (rt == t) return reg(r);
        if (t.width <= 1) return lane_as(r, 0, t.base);
        std::string s = type_name(t) + "(";
        for (std::uint32_t i = 0; i < t.width; ++i) {
            if (i > 0) s += ", ";
            s += rt.width <= 1 ? convert_lane(reg(r), rt.base, t.base) : convert_lane(lane(r, i), rt.base, t.base);
        }
        return s + ")";
    }
    [[nodiscard]] std::string f3(std::uint32_t r) const { return as(r, {Base::Float, 3}); }
    [[nodiscard]] std::string f1(std::uint32_t r) const { return as(r, {Base::Float, 1}); }
    [[nodiscard]] std::string u1(std::uint32_t r) const { return as(r, {Base::Uint, 1}); }

    // declares register `i` and assigns it the lanes given
    void define_lanes(std::uint32_t i, const std::vector<std::string>& lanes) {
        const RegType t = sec->ops[i].type;
        if (t.width > 4) {
            body += "    " + std::string(base_name(t.base)) + " " + reg(i) + "[" + std::to_string(t.width) + "];\n";
            for (std::uint32_t k = 0; k < t.width; ++k) body += "    " + reg(i) + "[" + std::to_string(k) + "] = " + (k < lanes.size() ? lanes[k] : "0.0") + ";\n";
            return;
        }
        std::string v = t.width <= 1 ? lanes[0] : type_name(t) + "(";
        if (t.width > 1)
            for (std::uint32_t k = 0; k < t.width; ++k) v += (k > 0 ? ", " : "") + (k < lanes.size() ? lanes[k] : std::string(t.base == Base::Bool ? "false" : t.base == Base::Float ? "0.0" : t.base == Base::Uint ? "0u" : "0"));
        if (t.width > 1) v += ")";
        body += "    " + type_name(t) + " " + reg(i) + " = " + v + ";\n";
    }
    void define(std::uint32_t i, const std::string& expr) {
        const RegType t = sec->ops[i].type;
        body += "    " + type_name(t) + " " + reg(i) + " = " + expr + ";\n";
    }
    // a register as a float array of `n` lanes, 0 past its width
    std::string array(std::uint32_t r, std::uint32_t n, std::uint32_t at) {
        const std::string name = "a" + std::to_string(at) + "_" + std::to_string(r);
        body += "    float " + name + "[" + std::to_string(n) + "];\n";
        for (std::uint32_t k = 0; k < n; ++k) body += "    " + name + "[" + std::to_string(k) + "] = " + (k < type_of(r).width ? lane_as(r, k, Base::Float) : std::string("0.0")) + ";\n";
        return name;
    }
    // per lane of the result: fn(lane of each argument)
    void lanewise(std::uint32_t i, const Op& op, const std::string& fn) {
        std::vector<std::string> lanes;
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(op.type.width, 1); ++k) {
            std::string e = fn + "(";
            for (std::size_t a = 0; a < op.args.size(); ++a) e += (a > 0 ? ", " : "") + lane_as(op.args[a], type_of(op.args[a]).width <= 1 ? 0 : k, op.type.base);
            lanes.push_back(e + ")");
        }
        define_lanes(i, lanes);
    }
    void binary(std::uint32_t i, const Op& op, const std::string& symbol) {
        if (op.type.width > 4) {
            std::vector<std::string> lanes;
            for (std::uint32_t k = 0; k < op.type.width; ++k) lanes.push_back("(" + lane_as(op.args[0], k, op.type.base) + " " + symbol + " " + lane_as(op.args[1], k, op.type.base) + ")");
            define_lanes(i, lanes);
            return;
        }
        define(i, "(" + as(op.args[0], op.type) + " " + symbol + " " + as(op.args[1], op.type) + ")");
    }
    // a float function per lane: the arguments as floats, an integer result truncated back as convert does (vg_to_int, vg_to_uint)
    template <typename F>
    void float_lanes(std::uint32_t i, const Op& op, F text) {
        std::vector<std::string> lanes;
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(op.type.width, 1); ++k) {
            std::vector<std::string> x;
            for (const std::uint32_t r : op.args) x.push_back(lane_as(r, type_of(r).width <= 1 ? 0 : k, Base::Float));
            lanes.push_back(convert_lane(text(x), Base::Float, op.type.base));
        }
        define_lanes(i, lanes);
    }
    // a float function: the vector call on float types, per lane on integer ones
    void fcall(std::uint32_t i, const Op& op, const std::string& fn) {
        if (op.type.base == Base::Float) { call(i, op, fn); return; }
        float_lanes(i, op, [&](const std::vector<std::string>& x) {
            std::string e = fn + "(";
            for (std::size_t a = 0; a < x.size(); ++a) e += (a > 0 ? ", " : "") + x[a];
            return e + ")";
        });
    }
    void call(std::uint32_t i, const Op& op, const std::string& fn) {
        std::string e = fn + "(";
        for (std::size_t a = 0; a < op.args.size(); ++a) e += (a > 0 ? ", " : "") + as(op.args[a], op.type);
        define(i, e + ")");
    }
    // a value of the out array of a fused op
    void fused(std::uint32_t i, const Op& op, std::uint32_t n, const std::string& call_text) {
        const std::string name = "f" + std::to_string(i);
        body += "    float " + name + "[" + std::to_string(n) + "];\n";
        body += "    " + call_text + name + ");\n";
        std::vector<std::string> lanes;
        for (std::uint32_t k = 0; k < op.type.width; ++k) lanes.push_back(name + "[" + std::to_string(std::min(k, n - 1)) + "]");
        define_lanes(i, lanes);
    }

    void constant(std::uint32_t i, const Op& op) {
        const Constant& c = p.constants[op.imm];
        std::vector<std::string> lanes;
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(op.type.width, 1); ++k) {
            const double v = c.value.empty() ? 0.0 : c.value[std::min<std::size_t>(k, c.value.size() - 1)];
            switch (op.type.base) {
                case Base::Float: lanes.push_back(num(v)); break;
                case Base::Uint: lanes.push_back(unum(static_cast<std::uint32_t>(v))); break;
                case Base::Int: {
                    const std::int64_t n = static_cast<std::int64_t>(v);
                    lanes.push_back(n == -2147483648LL ? "(-2147483647 - 1)" : n < 0 ? "(" + std::to_string(n) + ")" : std::to_string(n));
                    break;
                }
                case Base::Bool: lanes.push_back(v != 0 ? "true" : "false"); break;
            }
        }
        define_lanes(i, lanes);
    }
    // lanes of float4 rows: `row(k)` names row k, from `lane` on
    static std::vector<std::string> row_lanes(RegType t, std::uint32_t lane0, const std::function<std::string(std::uint32_t)>& row, std::uint32_t row0) {
        std::vector<std::string> lanes;
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k) {
            const std::uint32_t at = lane0 + k;
            const std::string raw = row(row0 + at / 4) + "." + "xyzw"[at % 4];
            switch (t.base) {
                case Base::Float: lanes.push_back(raw); break;
                case Base::Uint: lanes.push_back("asuint(" + raw + ")"); break;
                case Base::Int: lanes.push_back("asint(" + raw + ")"); break;
                case Base::Bool: lanes.push_back("(asuint(" + raw + ") != 0u)"); break;
            }
        }
        return lanes;
    }
    std::string stored_lane(std::uint32_t r, std::uint32_t k) const {
        const Base b = type_of(r).base;
        const std::string x = lane(r, k);
        switch (b) {
            case Base::Float: return x;
            case Base::Uint: case Base::Int: return "asfloat(" + x + ")";
            case Base::Bool: return "asfloat(" + x + " ? 1u : 0u)";
        }
        return x;
    }

    void op(std::uint32_t i) {
        const Op& op = sec->ops[i];
        const auto& a = op.args;
        const RegType t = op.type;
        const bool fl = t.base == Base::Float;
        switch (op.code) {
            case O::Const: constant(i, op); return;
            case O::LoadFrame: {
                const FrameValue& fv = p.properties.frame_values[op.imm];
                const auto& origin = p.frame.ops[fv.reg];
                const auto texture = [](PortType pt) { return pt == PortType::Texture2D || pt == PortType::Texture3D || pt == PortType::Cubemap; };
                const bool handle = (origin.code == O::LoadProperty && texture(property_port_type(p.properties.properties[origin.imm].type))) ||
                                    (origin.code == O::AssetHandle && texture(p.asset_types[origin.imm]));
                if (handle) out.texture_words.push_back(fv.slot * 4 + fv.lane);
                define_lanes(i, row_lanes(t, t.width > 4 ? 0 : fv.lane, [handle](std::uint32_t k) {
                    return (handle ? "gProps[gFrames[0].offsets.z + " : "gProps[gSim.offsets.z + ") + std::to_string(k) + "]";
                }, fv.slot));
                return;
            }
            case O::LoadAttribute: {
                const StoredAttribute& s = sys.layout.attributes[op.imm];
                define_lanes(i, row_lanes(t, s.lane, [](std::uint32_t k) { return "s.st[" + std::to_string(k) + "]"; }, s.row));
                return;
            }
            case O::StoreAttribute: {
                const StoredAttribute& s = sys.layout.attributes[op.imm];
                for (std::uint32_t k = 0; k < s.type.width; ++k) {
                    const std::uint32_t at = s.lane + k;
                    body += "    s.st[" + std::to_string(s.row + at / 4) + "]." + "xyzw"[at % 4] + " = " + stored_lane(a[0], std::min<std::uint32_t>(k, std::max<std::uint32_t>(type_of(a[0]).width, 1) - 1)) + ";\n";
                }
                return;
            }
            case O::TriggerEvent: {
                const auto& trigger = out.triggers[op.imm];
                const std::string at = unum(trigger.base) + " + s.slot * " + unum(trigger.stride);
                body += "    if (" + lane_as(a[1], 0, Base::Bool) + ") {\n";
                body += "        uint count = " + lane_as(a[0], 0, Base::Uint) + ", per = asuint(gProps[gSim.offsets.z + " + unum(out.property_slots + op.imm) + "].x);\n";
                body += "        uint n = count > 0xffffffffu / max(per, 1u) ? 0xffffffffu : count * per;\n";
                body += "        gEvents[gSim.offsets.y + " + at + "] = uint4(n, count, s.pid, " + unum(out.system) + ");\n";
                for (std::size_t k = 2; k < op.args.size(); ++k) {
                    body += "        gEvents[gSim.offsets.y + " + at + " + " + unum(static_cast<std::uint32_t>(k - 1)) + "] = asuint(float4(";
                    for (std::uint32_t c = 0; c < 4; ++c) {
                        if (c) body += ", ";
                        body += c < type_of(a[k]).width ? stored_lane(a[k], c) : "0.0";
                    }
                    body += "));\n";
                }
                body += "    }\n";
                return;
            }
            case O::LoadSource: {
                const std::string src = "src" + std::to_string(i);
                if (out.event_slots) body += "    float4 " + src + " = asfloat(gEvents[gSim.offsets.y + s.eventAt + " + unum(op.imm + 1) + "]);\n";
                else body += "    float4 " + src + " = vg_source(s.sindex, " + unum(op.imm) + ");\n";
                define_lanes(i, row_lanes(t, 0, [&](std::uint32_t) { return src; }, 0));
                return;
            }
            case O::LoadAlive: define(i, "s.alive"); return;
            case O::Kill: body += "    s.alive = s.alive && !" + lane_as(a[0], 0, Base::Bool) + ";\n"; return;
            case O::Cull:
                if (kind == Kind::Output) body += "    visible = visible && !" + lane_as(a[0], 0, Base::Bool) + ";\n";
                return;
            case O::DeltaTime: define(i, "gSim.time.x"); return;
            case O::TotalTime: define(i, "gSim.time.y"); return;
            case O::ParticleTotalTime: define(i, "s.ptime"); return;
            case O::SystemSeed: define(i, "gSim.counts.w"); return;
            case O::StripIndex: define(i, "s.strip"); return;
            case O::IndexInStrip: define(i, "s.point"); return;
            case O::ParticleId: define(i, "s.pid"); return;
            case O::ParticleSeed: define(i, "s.pseed"); return;
            case O::SpawnIndex: define(i, "s.sindex"); return;
            case O::SpawnCount: define(i, "float(s.scount)"); return;
            case O::SpawnTime: define(i, "s.stime"); return;
            case O::LocalToWorld: {
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < 16; ++k) lanes.push_back("gSim.emitter[" + std::to_string(k / 4) + "]." + "xyzw"[k % 4]);
                define_lanes(i, lanes);
                return;
            }
            case O::Add: binary(i, op, "+"); return;
            case O::Sub: binary(i, op, "-"); return;
            case O::Mul: binary(i, op, "*"); return;
            case O::Div:
                if (fl) binary(i, op, "/");
                else lanewise(i, op, t.base == Base::Uint ? "vg_div_u" : "vg_div_i");
                return;
            case O::Mod: lanewise(i, op, fl ? "vg_mod" : t.base == Base::Uint ? "vg_mod_u" : "vg_mod_i"); return;
            case O::Neg: define(i, "-" + as(a[0], t)); return;
            case O::Rcp: if (fl) define(i, "(1.0 / " + as(a[0], t) + ")"); else float_lanes(i, op, [](const std::vector<std::string>& x) { return "(1.0 / " + x[0] + ")"; }); return;
            case O::Pow: fcall(i, op, "pow"); return;
            case O::Sqrt: fcall(i, op, "sqrt"); return;
            case O::Exp: fcall(i, op, "exp"); return;
            case O::Exp2: fcall(i, op, "exp2"); return;
            case O::Log: fcall(i, op, "log"); return;
            case O::Log2: fcall(i, op, "log2"); return;
            case O::Log10: fcall(i, op, "log10"); return;
            case O::Min: call(i, op, "min"); return;
            case O::Max: call(i, op, "max"); return;
            case O::Clamp: define(i, "min(max(" + as(a[0], t) + ", " + as(a[1], t) + "), " + as(a[2], t) + ")"); return;
            case O::Saturate: fcall(i, op, "saturate"); return;
            case O::Abs: call(i, op, "abs"); return;
            case O::Sign: lanewise(i, op, fl ? "vg_sign" : "vg_sign_i"); return;
            case O::Floor: fcall(i, op, "floor"); return;
            case O::Ceil: fcall(i, op, "ceil"); return;
            case O::Round: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_round(" + x[0] + ")"; }); return;
            case O::Frac: if (fl) define(i, "(" + as(a[0], t) + " - floor(" + as(a[0], t) + "))"); else float_lanes(i, op, [](const std::vector<std::string>& x) { return "(" + x[0] + " - floor(" + x[0] + "))"; }); return;
            case O::Lerp:
                if (fl) define(i, "(" + as(a[0], t) + " + (" + as(a[1], t) + " - " + as(a[0], t) + ") * " + as(a[2], t) + ")");
                else float_lanes(i, op, [](const std::vector<std::string>& x) { return "(" + x[0] + " + (" + x[1] + " - " + x[0] + ") * " + x[2] + ")"; });
                return;
            case O::Smoothstep: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_smoothstep(" + x[0] + ", " + x[1] + ", " + x[2] + ")"; }); return;
            case O::Sin: fcall(i, op, "sin"); return;
            case O::Cos: fcall(i, op, "cos"); return;
            case O::Tan: fcall(i, op, "tan"); return;
            case O::Asin: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_asin(" + x[0] + ")"; }); return;
            case O::Acos: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_acos(" + x[0] + ")"; }); return;
            case O::Atan: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_atan(" + x[0] + ")"; }); return;
            case O::Atan2: float_lanes(i, op, [](const std::vector<std::string>& x) { return "vg_atan2(" + x[0] + ", " + x[1] + ")"; }); return;
            case O::CmpEq: case O::CmpNe: case O::CmpLt: case O::CmpLe: case O::CmpGt: case O::CmpGe: {
                static constexpr const char* kSym[] = {"==", "!=", "<", "<=", ">", ">="};
                const Base b = type_of(a[0]).base == Base::Float || type_of(a[1]).base == Base::Float ? Base::Float : type_of(a[0]).base;
                define(i, "(" + lane_as(a[0], 0, b) + " " + kSym[static_cast<int>(op.code) - static_cast<int>(O::CmpEq)] + " " + lane_as(a[1], 0, b) + ")");
                return;
            }
            case O::And: define(i, "(" + lane_as(a[0], 0, Base::Bool) + " && " + lane_as(a[1], 0, Base::Bool) + ")"); return;
            case O::Or: define(i, "(" + lane_as(a[0], 0, Base::Bool) + " || " + lane_as(a[1], 0, Base::Bool) + ")"); return;
            case O::Xor: define(i, "(" + lane_as(a[0], 0, Base::Bool) + " != " + lane_as(a[1], 0, Base::Bool) + ")"); return;
            case O::Not: define(i, "!" + lane_as(a[0], 0, Base::Bool)); return;
            case O::Select: {
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k)
                    lanes.push_back("(" + lane_as(a[0], 0, Base::Bool) + " ? " + lane_as(a[1], type_of(a[1]).width <= 1 ? 0 : k, t.base) + " : " + lane_as(a[2], type_of(a[2]).width <= 1 ? 0 : k, t.base) + ")");
                define_lanes(i, lanes);
                return;
            }
            case O::BitAnd: define(i, "(" + u1(a[0]) + " & " + u1(a[1]) + ")"); return;
            case O::BitOr: define(i, "(" + u1(a[0]) + " | " + u1(a[1]) + ")"); return;
            case O::BitXor: define(i, "(" + u1(a[0]) + " ^ " + u1(a[1]) + ")"); return;
            case O::BitNot: define(i, "(~" + u1(a[0]) + ")"); return;
            case O::Shl: define(i, "vg_shl(" + u1(a[0]) + ", " + u1(a[1]) + ")"); return;
            case O::Shr: define(i, "vg_shr(" + u1(a[0]) + ", " + u1(a[1]) + ")"); return;
            case O::Convert: {
                const RegType from = type_of(a[0]);
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k) {
                    if (from.width <= 1) lanes.push_back(convert_lane(reg(a[0]), from.base, t.base));
                    else if (k < from.width) lanes.push_back(convert_lane(lane(a[0], k), from.base, t.base));
                    else lanes.push_back(convert_lane(op.imm == 1 && k + 1u == static_cast<std::uint32_t>(t.width) ? "1.0" : "0.0", Base::Float, t.base));
                }
                define_lanes(i, lanes);
                return;
            }
            case O::Slice: {
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k) lanes.push_back(lane_as(a[0], std::min<std::uint32_t>(op.imm + k, std::max<std::uint32_t>(type_of(a[0]).width, 1) - 1), t.base));
                define_lanes(i, lanes);
                return;
            }
            case O::Insert: {
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k) {
                    if (k >= op.imm && k < op.imm + op.imm2) lanes.push_back(lane_as(a[1], type_of(a[1]).width <= 1 ? 0 : k - op.imm, t.base));
                    else lanes.push_back(k < type_of(a[0]).width || type_of(a[0]).width <= 1 ? lane_as(a[0], type_of(a[0]).width <= 1 ? 0 : k, t.base) : convert_lane("0.0", Base::Float, t.base));
                }
                define_lanes(i, lanes);
                return;
            }
            case O::Construct: {
                std::vector<std::string> lanes;
                for (const std::uint32_t r : a)
                    for (std::uint32_t k = 0; k < std::max<std::uint32_t>(type_of(r).width, 1); ++k) lanes.push_back(lane_as(r, k, t.base));
                lanes.resize(std::max<std::uint32_t>(t.width, 1), convert_lane("0.0", Base::Float, t.base));
                define_lanes(i, lanes);
                return;
            }
            case O::Swizzle: {
                std::vector<std::string> lanes;
                for (std::uint32_t k = 0; k < std::max<std::uint32_t>(t.width, 1); ++k)
                    lanes.push_back(lane_as(a[0], std::min<std::uint32_t>((op.imm >> (2 * k)) & 3u, std::max<std::uint32_t>(type_of(a[0]).width, 1) - 1), t.base));
                define_lanes(i, lanes);
                return;
            }
            case O::Dot: {
                const std::uint32_t w = std::max<std::uint32_t>(type_of(a[0]).width, 1);
                std::string e = "0.0";
                for (std::uint32_t k = 0; k < w; ++k) {
                    const std::uint32_t wb = std::max<std::uint32_t>(type_of(a[1]).width, 1);
                    e = "(" + e + " + " + lane_as(a[0], k, Base::Float) + " * " + (wb == 1 ? lane_as(a[1], 0, Base::Float) : k < wb ? lane_as(a[1], k, Base::Float) : std::string("0.0")) + ")";
                }
                define(i, e);
                return;
            }
            case O::Cross: define(i, "cross(" + f3(a[0]) + ", " + f3(a[1]) + ")"); return;
            case O::Length: case O::Distance: {
                const RegType w{Base::Float, static_cast<std::uint8_t>(std::min<std::uint32_t>(std::max<std::uint32_t>(type_of(a[0]).width, 1), 4))};
                const std::string x = op.code == O::Distance ? "(" + as(a[0], w) + " - " + as(a[1], w) + ")" : as(a[0], w);
                define(i, w.width == 1 ? "abs(" + x + ")" : "length(" + x + ")");
                return;
            }
            case O::Normalize: {
                const std::string x = as(a[0], t);
                define(i, t.width <= 1 ? "vg_sign(" + x + ")" : "(length(" + x + ") > 0.0 ? " + x + " / length(" + x + ") : " + x + ")");
                return;
            }
            case O::Rotate2D: define(i, "vg_rotate_2d(" + as(a[0], {Base::Float, 2}) + ", " + as(a[1], {Base::Float, 2}) + ", " + f1(a[2]) + ")"); return;
            case O::Rotate3D: define(i, "vg_rotate_3d(" + f3(a[0]) + ", " + f3(a[1]) + ", " + f3(a[2]) + ", " + f1(a[3]) + ")"); return;
            case O::LookAt: fused(i, op, 16, "vg_look_at(" + f3(a[0]) + ", " + f3(a[1]) + ", " + f3(a[2]) + ", "); return;
            case O::TransformPosition: case O::TransformDirection: case O::TransformVector: {
                const std::string m = array(a[0], 16, i);
                const char* fn = op.code == O::TransformPosition ? "vg_transform_position" : op.code == O::TransformDirection ? "vg_transform_direction" : "vg_transform_vector";
                define(i, std::string(fn) + "(" + m + ", " + f3(a[1]) + ")");
                return;
            }
            case O::Random: define(i, "vg_random(" + u1(a[0]) + ", " + unum(op.imm) + ")"); return;
            case O::RandomDirection: define(i, "vg_random_direction(" + f1(a[0]) + ", " + f1(a[1]) + ")"); return;
            case O::Noise:
                define(i, "vg_noise(" + f3(a[0]) + ", " + f1(a[1]) + ", " + as(a[2], {Base::Int, 1}) + ", " + f1(a[3]) + ", " + f1(a[4]) + ", " + unum(op.imm) + ")");
                return;
            case O::CurlNoise:
                define(i, "vg_curl_noise(" + f3(a[0]) + ", " + f1(a[1]) + ", " + as(a[2], {Base::Int, 1}) + ", " + f1(a[3]) + ", " + f1(a[4]) + ", " + f1(a[5]) + ", " + unum(op.imm) + ")");
                return;
            case O::FieldNoise: {
                const std::string box = array(a[1], 9, i);
                define(i, "vg_field_noise(" + f3(a[0]) + ", " + box + ", " + f1(a[2]) + ", " + as(a[3], {Base::Int, 1}) + ", " + f1(a[4]) + ", " + f1(a[5]) + ", " + unum(op.imm) + ")");
                return;
            }
            case O::SceneWind: {
                gusts = true;
                std::string rows;
                for (std::size_t k = 1; k < a.size(); ++k) rows += ", " + as(a[k], {Base::Uint, 4});
                define(i, "vg_scene_wind(" + f3(a[0]) + rows + ")");
                return;
            }
            case O::SampleCurve: define(i, "table_curve(" + unum(table_at[op.imm]) + ", " + f1(a[0]) + ")"); return;
            case O::SampleGradient: define(i, "table_gradient(" + unum(table_at[op.imm]) + ", " + f1(a[0]) + ")"); return;
            case O::SampleShape: {
                const std::string shape = array(a[0], 10, i);
                fused(i, op, 6, "vg_sample_shape(" + shape + ", " + f1(a[1]) + ", " + f1(a[2]) + ", " + f3(a[3]) + ", " + unum(op.imm) + ", " + unum(op.imm2) + ", ");
                return;
            }
            case O::Sequential: {
                const std::string idx = u1(a[0]), wrap = unum(op.imm2);
                if (op.imm == 0 && a.size() >= 4) fused(i, op, 6, "vg_sequential_line(" + idx + ", " + f3(a[1]) + ", " + f3(a[2]) + ", " + u1(a[3]) + ", " + wrap + ", ");
                else if (op.imm == 1 && a.size() >= 6) fused(i, op, 6, "vg_sequential_circle(" + idx + ", " + f3(a[1]) + ", " + f3(a[2]) + ", " + f3(a[3]) + ", " + f1(a[4]) + ", " + u1(a[5]) + ", " + wrap + ", ");
                else if (op.imm == 2 && a.size() >= 8)
                    fused(i, op, 6, "vg_sequential_grid(" + idx + ", " + f3(a[1]) + ", " + f3(a[2]) + ", " + f3(a[3]) + ", " + f3(a[4]) + ", " + u1(a[5]) + ", " + u1(a[6]) + ", " + u1(a[7]) + ", " + wrap + ", ");
                else error(op, "sequential takes its block's ports");
                return;
            }
            case O::Collide: {
                if (op.imm == 4) {
                    samplers = true;
                    const std::string box = array(a[2], 9, i);
                    fused(i, op, 10, "vg_collide_sdf(" + f3(a[0]) + ", " + f3(a[1]) + ", " + u1(a[5]) + ", " + box + ", " + as(a[3], {Base::Float, 4}) + ", " + f1(a[4]) + ", " + unum(op.imm2) + ", ");
                    return;
                }
                if (op.imm == 5) out.depth = true;
                const std::string shape = array(a[2], 10, i);
                fused(i, op, 10, "vg_collide(" + f3(a[0]) + ", " + f3(a[1]) + ", " + shape + ", " + as(a[3], {Base::Float, 4}) + ", " + f1(a[4]) + ", " + unum(op.imm) + ", " + unum(op.imm2) + ", gSim, " + std::string(sys.space == Space::World ? "kIdentityColumns" : "gSim.emitter") + ", ");
                return;
            }
            case O::Inside: {
                const std::string shape = array(a[0], 10, i);
                define(i, "vg_inside(" + shape + ", " + f3(a[1]) + ", " + unum(op.imm) + ")");
                return;
            }
            case O::Conform: {
                if (op.imm == 1) {
                    samplers = true;
                    const std::string box = array(a[2], 9, i);
                    define(i, "vg_conform_sdf(" + f3(a[0]) + ", " + f3(a[1]) + ", " + u1(a[5]) + ", " + box + ", " + as(a[3], {Base::Float, 4}) + ", " + f1(a[4]) + ")");
                    return;
                }
                const std::string shape = array(a[2], 10, i);
                define(i, "vg_conform_sphere(" + f3(a[0]) + ", " + f3(a[1]) + ", " + shape + ", " + as(a[3], {Base::Float, 4}) + ", " + f1(a[4]) + ")");
                return;
            }
            case O::Orient: fused(i, op, 9, "vg_orient(" + f3(a[0]) + ", " + f3(a[1]) + ", " + f3(a[2]) + ", " + f3(a[3]) + ", " + f3(a[4]) + ", " + unum(op.imm) + ", " + unum(op.imm2) + ", "); return;
            case O::CameraFade: define(i, "vg_camera_fade(" + f3(a[0]) + ", " + f3(a[1]) + ", " + as(a[2], {Base::Float, 2}) + ")"); return;
            case O::WriteRecord: record(op); return;
            case O::SampleTexture2D:
                textures = true;
                define(i, "sample_bindless_level(" + u1(a[0]) + ", gFrames[0].more.x, " + as(a[1], {Base::Float, 2}) + ", " + f1(a[2]) + ")");
                return;
            case O::SampleMap: {
                textures = true;
                const std::string texel = "vg_texture_map(" + u1(a[0]) + ", " + f1(a[1]) + ", " + unum(op.imm) + ")";
                define(i, t.width >= 4 ? texel : texel + "." + std::string("xyzw").substr(0, std::max<std::uint32_t>(t.width, 1)));
                return;
            }
            case O::SampleTexture3D:
                samplers = true;
                define(i, "vg_texture_3d(" + u1(a[0]) + ", gFrames[0].more.x, " + f3(a[1]) + ", " + f1(a[2]) + ")");
                return;
            case O::SampleCubemap:
                samplers = true;
                define(i, "vg_cubemap(" + u1(a[0]) + ", gFrames[0].more.x, " + f3(a[1]) + ", " + f1(a[2]) + ")");
                return;
            case O::SampleSdf: {
                samplers = true;
                const std::string box = array(a[1], 9, i);
                fused(i, op, 4, "vg_sample_sdf(" + u1(a[0]) + ", " + box + ", " + f3(a[2]) + ", ");
                return;
            }
            case O::PositionSdf: {
                samplers = true;
                const std::string box = array(a[1], 9, i);
                fused(i, op, 6, "vg_position_sdf(" + u1(a[0]) + ", " + box + ", " + f1(a[2]) + ", float3(" + f1(a[3]) + ", " + f1(a[4]) + ", " + f1(a[5]) + "), " + unum(op.imm) + ", ");
                return;
            }
            case O::SampleVectorField: {
                samplers = true;
                const std::string box = array(a[1], 9, i);
                define(i, "vg_vector_field(" + u1(a[0]) + ", gFrames[0].more.x, " + box + ", " + f3(a[2]) + ", " + unum(op.imm) + ")");
                return;
            }
            case O::SampleMesh: case O::SampleSkinnedMesh: case O::PositionMesh: case O::PositionSkinnedMesh:
                samplers = true;
                fused(i, op, 12, "vg_mesh_point(" + u1(a[0]) + ", " + u1(a[1]) + ", " + unum(op.imm) + ", ");
                return;
            case O::SamplePointCache:
                samplers = true;
                fused(i, op, 8, "vg_point_cache(" + u1(a[0]) + ", " + u1(a[1]) + ", ");
                return;
            case O::PositionPointCache:
                samplers = true;
                fused(i, op, 6, "vg_point_cache_position(" + u1(a[0]) + ", " + u1(a[1]) + ", ");
                return;
            case O::SampleSceneDepth:
                samplers = true;
                out.depth = true;
                fused(i, op, 4, "vg_scene_depth(gSim, " + as(a[0], {Base::Float, 2}) + ", " + world() + ", ");
                return;
            case O::PositionDepth:
                samplers = true;
                out.depth = true;
                fused(i, op, 7, "vg_position_depth(gSim, " + as(a[0], {Base::Float, 2}) + ", " + f1(a[1]) + ", " + u1(a[2]) + ", " + unum(op.imm) + ", " + unum(op.imm2) + ", " + world() + ", ");
                return;
            case O::SampleSceneColor:
                samplers = true;
                out.color = true;
                define(i, "vg_scene_color(gSim, " + as(a[0], {Base::Float, 2}) + ")");
                return;
            default: break;
        }
        error(op, std::string(op_info(op.code).name) + " has no GPU form");
    }

    [[nodiscard]] std::string world() const { return sys.space == Space::World ? "true" : "false"; }

    void record(const Op& op) {
        const auto& a = op.args;
        const bool world = op.imm == 1;
        const bool axes = out.alignments[output] == "axes" || out.alignments[output] == "fixed_axis";
        body += "    float3 wp = " + std::string(world ? f3(a[0]) : "matrix_point(gSim.emitter, " + f3(a[0]) + ")") + ";\n";
        body += "    float3 wv = " + std::string(world ? f3(a[6]) : "matrix_vector(gSim.emitter, " + f3(a[6]) + ")") + ";\n";
        if (axes) {
            const auto axis = [&](std::uint32_t r) { return world ? f3(r) : "nz(matrix_vector(gSim.emitter, " + f3(r) + "))"; };
            body += "    float3 ang = radians(" + f3(a[5]) + "), ax = " + axis(a[9]) + ", ay = " + axis(a[10]) + ", az = " + axis(a[11]) + ";\n";
            body += "    float3 ex, ey, ez;\n    vg_euler_axes(ang, ex, ey, ez);\n";
            body += "    float3 rot = vg_axes_euler(ax * ex.x + ay * ex.y + az * ex.z, ax * ey.x + ay * ey.y + az * ey.z, ax * ez.x + ay * ez.y + az * ez.z);\n";
        } else {
            body += "    float3 rot = radians(" + f3(a[5]) + ");\n";
        }
        body += "    bool live = s.alive && visible && " + lane_as(a[12], 0, Base::Bool) + ";\n";
        if (out.ribbons[output]) body += "    s.slot = s.strip * (gSim.counts.x / kStrips) + s.point;\n";
        body += "    write_record(gSim.offsets.w + base, s.slot, float4(wp, rot.z), float4(" + f3(a[4]) + " * " + f1(a[3]) + ", asfloat(pack_color(float4(" + f3(a[1]) + (exposed ? " * gSim.time.w, " : ", ") + f1(a[2]) +
                ")))), float4(wv, " + f1(a[7]) + "), float4(rot.x, rot.y, asfloat(live ? 4u + 8u * s.stripStart : 0u), asfloat(pack_pivot(-(" + f3(a[8]) + ")))));\n";
        body += "    if (live_words) write_live_word(gSim.offsets.w + base, gSim.counts.x, s.slot, live);\n";
    }

    void section(const Section& s, Kind k, std::uint32_t o) {
        sec = &s;
        kind = k;
        output = o;
        body.clear();
        for (std::uint32_t i = 0; i < s.ops.size(); ++i) op(i);
    }
};

}  // namespace

bool has_gpu_form(Opcode op) noexcept {
    switch (op) {
        case O::LoadProperty: case O::AssetHandle: case O::WorldToLocal: case O::ViewMatrix: case O::Camera: case O::GustRow:
            return false;
        default: return true;
    }
}

std::vector<std::uint32_t> gpu_table_offsets(const Program& p) {
    std::vector<std::uint32_t> at;
    std::uint32_t n = 0;
    for (const Table& t : p.tables) {
        at.push_back(n);
        n += static_cast<std::uint32_t>(t.samples.size());
    }
    return at;
}

std::vector<float> gpu_tables(const Program& p) {
    std::vector<float> out;
    for (const Table& t : p.tables) out.insert(out.end(), t.samples.begin(), t.samples.end());
    if (out.empty()) out.push_back(0);
    return out;
}

std::vector<float> gpu_sources(const GpuProgram& gp, const std::vector<SourceEvent>& events) {
    const std::uint32_t rows = gp.source_rows;
    std::vector<float> out(4, 0.0f);
    std::uint32_t head[4] = {static_cast<std::uint32_t>(events.size()), rows, 0, 0};
    std::memcpy(out.data(), head, sizeof head);
    for (const SourceEvent& e : events) {
        const std::size_t at = out.size();
        out.resize(at + 4 + static_cast<std::size_t>(rows) * 4, 0.0f);
        const std::uint32_t ev[4] = {e.first, e.count, 0, 0};
        std::memcpy(out.data() + at, ev, sizeof ev);
        for (std::size_t k = 0; k < e.values.size() && k < static_cast<std::size_t>(rows) * 4; ++k) out[at + 4 + k] = e.values[k];
    }
    return out;
}

std::vector<float> merge_gpu_sources(const std::vector<float>& older, std::uint32_t older_spawn, const std::vector<float>& newer) {
    const auto head = [](const std::vector<float>& v, std::uint32_t i) { std::uint32_t u = 0; if (v.size() >= 4) std::memcpy(&u, &v[i], 4); return u; };
    if (older.size() < 4 || head(older, 0) == 0) {
        std::vector<float> out = newer;
        for (std::size_t at = 4; newer.size() >= 4 && at + 4 <= out.size(); at += 4 + static_cast<std::size_t>(head(newer, 1)) * 4) {
            std::uint32_t first = 0;
            std::memcpy(&first, &out[at], 4);
            first += older_spawn;
            std::memcpy(&out[at], &first, 4);
        }
        return out;
    }
    if (newer.size() < 4 || head(newer, 0) == 0) return older;
    std::vector<float> out = older;
    const std::uint32_t rows = std::max(head(older, 1), head(newer, 1));
    if (head(newer, 1) != head(older, 1)) return newer;
    const std::uint32_t count = head(older, 0) + head(newer, 0);
    std::memcpy(&out[0], &count, 4);
    for (std::size_t at = 4; at + 4 <= newer.size(); at += 4 + static_cast<std::size_t>(rows) * 4) {
        const std::size_t base = out.size();
        out.insert(out.end(), newer.begin() + static_cast<std::ptrdiff_t>(at), newer.begin() + static_cast<std::ptrdiff_t>(std::min(newer.size(), at + 4 + static_cast<std::size_t>(rows) * 4)));
        std::uint32_t first = 0;
        std::memcpy(&first, &out[base], 4);
        first += older_spawn;
        std::memcpy(&out[base], &first, 4);
    }
    return out;
}

bool generate_gpu(const Graph& g, const Program& p, std::uint32_t system, GpuProgram& out) {
    out = GpuProgram{};
    out.system = system;
    if (system >= p.systems.size()) {
        out.issues.push_back(Issue{IssueKind::Error, {}, "the program has no system " + std::to_string(system), {}, -1, {}});
        return false;
    }
    const SystemProgram& sys = p.systems[system];
    if (!event_layout(p, out)) {
        out.issues.push_back(Issue{IssueKind::Error, sys.initialize, "the event range exceeds the GPU dispatch or storage limit", {}, -1, {}});
        return false;
    }
    if (const auto* data = sys.settings.find("data"); data && data->as_string() == "strips") {
        const auto* count = sys.settings.find("strip_count");
        out.strips = count ? static_cast<std::uint32_t>(count->as_int()) : 1u;
        if (!out.strips || sys.capacity % out.strips || sys.capacity / out.strips < 2) {
            out.issues.push_back(Issue{IssueKind::Error, sys.initialize, "invalid strip layout", {}, -1, {}});
            return false;
        }
    }
    out.capacity = sys.capacity;
    out.outputs = static_cast<std::uint32_t>(sys.outputs.size());
    out.property_slots = p.properties.slots;
    out.source_rows = static_cast<std::uint32_t>(sys.source_attributes.size());
    for (const OutputProgram& o : sys.outputs) out.alignments.push_back(o.alignment);
    // the alive flag takes the first free lane of the layout, or a row of its own
    std::vector<std::uint32_t> used(sys.layout.rows, 0);
    for (const StoredAttribute& a : sys.layout.attributes)
        for (std::uint32_t k = 0; k < std::max<std::uint32_t>(a.type.width, 1); ++k) {
            const std::uint32_t at = a.row * 4 + a.lane + k;
            if (at / 4 < used.size()) used[at / 4] = std::max(used[at / 4], at % 4 + 1);
        }
    out.alive_row = sys.layout.rows;
    for (std::uint32_t r = 0; r < used.size(); ++r)
        if (used[r] < 4) { out.alive_row = r; out.alive_lane = used[r]; break; }
    out.rows = std::max(sys.layout.rows, out.alive_row + 1);
    Gen gen{p, sys, out, gpu_table_offsets(p), {}, nullptr, Kind::Initialize, 0};
    const auto samples_color = [](const Section& s) { return std::any_of(s.ops.begin(), s.ops.end(), [](const Op& op) { return op.code == O::SampleSceneColor; }); };
    gen.exposed = samples_color(sys.initialize_ops) || samples_color(sys.update_ops) || std::any_of(sys.outputs.begin(), sys.outputs.end(), [&](const OutputProgram& o) { return samples_color(o.ops); });
    out.tables = gpu_tables(p);
    out.table_floats = static_cast<std::uint32_t>(out.tables.size());

    gen.section(sys.initialize_ops, Kind::Initialize, 0);
    const std::string init = gen.body;
    gen.section(sys.update_ops, Kind::Update, 0);
    const std::string update = gen.body;
    std::vector<std::string> outputs;
    for (std::uint32_t o = 0; o < sys.outputs.size(); ++o) {
        const bool ribbon = sys.outputs[o].kind == "OutputStripQuad" && out.strips;
        const auto* texture = sys.outputs[o].settings.find("texture_mode");
        out.ribbons.push_back(ribbon ? (texture && texture->as_string() == "repeat_per_segment" ? 2u : 1u) : 0u);
        if (!ribbon && sys.outputs[o].kind != "OutputQuad" && sys.outputs[o].kind != "OutputMesh") out.issues.push_back(Issue{IssueKind::Error, sys.outputs[o].node, sys.outputs[o].kind + " has no GPU form", {}, -1, {}});
        gen.section(sys.outputs[o].ops, Kind::Output, o);
        outputs.push_back(gen.body);
    }
    out.buffers = {"gFrames", "gProps", "gTables", "gState", "gParticleRecordsOut", "gDepth", "gSource"};
    if (out.event_vectors) out.buffers.push_back("gEvents");
    out.samples = gen.samplers;
    if (gen.samplers) out.buffers.insert(out.buffers.end(), {"gSamples", "gColor"});
    // the buffers a dispatch writes stay inside what 32-bit indices address and the draws' keys tell apart
    const std::uint64_t cap = sys.capacity;
    const std::uint64_t state = cap * out.rows + (out.event_slots ? cap + out.strips + 1u : 0u), records = static_cast<std::uint64_t>(out.outputs) * (cap * 4 + (cap + 3) / 4);
    if (state > kMaxGpuVectors || records > kMaxGpuVectors)
        out.issues.push_back(Issue{IssueKind::Error, sys.initialize, "the system's state (" + std::to_string(state) + " float4) or records (" + std::to_string(records) + " float4) exceed the GPU form's " + std::to_string(kMaxGpuVectors), {}, -1, {}});
    if (out.outputs > kMaxGpuOutputs)
        out.issues.push_back(Issue{IssueKind::Error, sys.initialize, "the system has " + std::to_string(out.outputs) + " outputs, more than the GPU form's " + std::to_string(kMaxGpuOutputs), {}, -1, {}});

    // the floating origin's move maps the stored attributes in space: positions as points, directions and vectors as vectors
    std::string shift;
    if (sys.space == Space::World)
        for (const StoredAttribute& a : sys.layout.attributes) {
            PortType t = PortType::Float;
            if (!attribute_type(g, a.name, t) || !is_spaced(t) || a.type.width != 3) continue;
            std::string v = "float3(";
            for (std::uint32_t k = 0; k < 3; ++k) v += (k > 0 ? ", " : "") + std::string("s.st[") + std::to_string(a.row + (a.lane + k) / 4) + "]." + "xyzw"[(a.lane + k) % 4];
            v += ")";
            const std::string moved = "m_" + a.name;
            shift += "        float3 " + moved + " = " + std::string(t == PortType::Position ? "shift_point" : "shift_vector") + "(gSim.shift, " + v + ");\n";
            for (std::uint32_t k = 0; k < 3; ++k) shift += "        s.st[" + std::to_string(a.row + (a.lane + k) / 4) + "]." + "xyzw"[(a.lane + k) % 4] + " = " + moved + "." + "xyz"[k] + ";\n";
        }

    const std::string alive_lane = "s.st[" + std::to_string(out.alive_row) + "]." + std::string(1, "xyzw"[out.alive_lane]);
    std::string src;
    // only engine-made text: no name of the document enters the program
    src += "// VFX graph program (manual 49, \"The GPU form\"): GPU form " + std::to_string(kGpuFormVersion) + ", compiler " + std::to_string(kCompilerVersion) + "\n";
    src += "import vfx_sim;\n";
    std::sort(out.texture_words.begin(), out.texture_words.end());
    out.texture_words.erase(std::unique(out.texture_words.begin(), out.texture_words.end()), out.texture_words.end());
    if (gen.samplers) src += "import vfx_graph_sample;\n";
    if (gen.gusts) {
        src += "import gusts;\n";
        src += "float4 vg_scene_wind(float3 p, uint4 wind, uint4 shape, uint4 layer0, uint4 layer1, uint4 cells, uint4 seeds, uint4 ground) {\n    GustRows g = (GustRows)0;\n";
        src += "    g.wind = asfloat(wind); g.shape = asfloat(shape); g.layer[0] = asfloat(layer0); g.layer[1] = asfloat(layer1); g.cells = asint(cells); g.seeds = seeds;\n";
        src += "    float share = g.wind.w > 0.0 ? saturate(gust_shares(min(gust_fronts(g, p.xz, 0.0, 0.9), 1.0), asfloat(ground.x)).x) : 0.5;\n";
        src += "    float speed = g.wind.z * (1.0 + g.wind.w * (2.0 * share - 1.0));\n    return float4(g.wind.x * speed, 0.0, g.wind.y * speed, share);\n}\n";
    }
    if (gen.textures) {
        // textures: handles from the property block, explicit levels (compute has no derivatives), the sampler in the frame header
        src += "import bindless;\n";
        src += "float4 vg_texture_map(uint t, float where, uint mode) {\n    uint w, h;\n    bindless_texture(t).GetDimensions(w, h);\n    uint n = max(w * h, 1u);\n";
        src += "    uint k = mode == 1u ? uint(saturate(where) * float(n - 1u) + 0.5) : (mode == 0u || mode == 2u ? uint(max(where, 0.0)) % n : min(uint(saturate(where) * float(n)), n - 1u));\n";
        src += "    return bindless_texture(t).Load(int3(int(k % max(w, 1u)), int(k / max(w, 1u)), 0));\n}\n";
    }
    src += "\nStructuredBuffer<GraphFrame> gFrames;\nstatic GraphFrame gSim;\nStructuredBuffer<float4> gProps;\nStructuredBuffer<float4> gSource;\n\n";
    src += "static const uint kRows = " + std::to_string(out.rows) + "u;\n\n";
    src += "static const uint kStrips = " + unum(out.strips) + ";\n";
    if (out.event_vectors) src += "RWStructuredBuffer<uint4> gEvents;\n";
    if (out.event_slots) {
        src += "static const uint kEventBase = " + unum(out.event_base) + ", kEventSlots = " + unum(out.event_slots) + ", kEventStride = " + unum(1 + out.source_rows) + ";\n";
        src += "static const uint kEventBlocks = kEventBase + kEventSlots * kEventStride;\n";
        src += R"slang(groupshared uint2 vg_counts[64];
groupshared uint2 vg_mask[64];
uint vg_sat_add(uint a, uint b) { return a + min(b, 0xffffffffu - a); }
void vg_count_events(uint i) {
    uint lane = i & 63u;
    uint2 count = uint2(0, 0);
    if (i < kEventSlots) count = gEvents[gSim.offsets.y + kEventBase + i * kEventStride].xy;
    vg_counts[lane] = count;
    uint bit = count.x != 0u ? 1u << (lane & 31u) : 0u;
    vg_mask[lane] = lane < 32u ? uint2(bit, 0) : uint2(0, bit);
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 32u; step != 0u; step >>= 1u) {
        if (lane < step) {
            uint2 a = vg_counts[lane], b = vg_counts[lane + step];
            vg_counts[lane] = uint2(vg_sat_add(a.x, b.x), vg_sat_add(a.y, b.y));
            vg_mask[lane] |= vg_mask[lane + step];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0u) gEvents[gSim.offsets.y + kEventBlocks + i / 64u] = uint4(vg_counts[0], vg_mask[0]);
}
uint vg_find_event(uint k);
void vg_scan_events(uint i) {
    if (i != 0u) return;
    uint total = 0u, raw = 0u;
    for (uint k = 0u; k < (kEventSlots + 63u) / 64u; ++k) {
        uint4 row = gEvents[gSim.offsets.y + kEventBlocks + k];
        gEvents[gSim.offsets.y + kEventBlocks + k] = uint4(total, row.x, row.zw);
        total = vg_sat_add(total, row.x);
        raw = vg_sat_add(raw, row.y);
    }
    uint at = gSim.counts.x * kRows;
    uint head = asuint(gState[gSim.offsets.x + at].x), take = min(total, gSim.counts.x);
    uint refused = total - take;
    if (kStrips != 0u) {
        uint points = gSim.counts.x / max(1u, kStrips);
        uint k = 0u;
        for (uint block = 0u; block < (kEventSlots + 63u) / 64u && k < take; ++block) {
            uint2 mask = gEvents[gSim.offsets.y + kEventBlocks + block].zw;
            for (uint halfIndex = 0u; halfIndex < 2u; ++halfIndex) {
                uint bits = mask[halfIndex];
                while (bits != 0u && k < take) {
                    uint slot = block * 64u + halfIndex * 32u + uint(firstbitlow(bits));
                    bits &= bits - 1u;
                    uint source = kEventBase + slot * kEventStride;
                    uint4 record = gEvents[gSim.offsets.y + source];
                    uint strip = record.z % max(1u, kStrips);
                    uint counter = at + 1u + gSim.counts.x + strip;
                    uint4 last = asuint(gState[gSim.offsets.x + counter]);
                    uint h = last.x;
                    uint start = h == 0u || any(last.yz != record.zw) ? 1u : 0u;
                    uint end = k + min(record.x, take - k);
                    while (k < end) {
                        uint row = at + 1u + strip + kStrips * (h % points);
                        if (asuint(gState[gSim.offsets.x + row].w) != 0u) { refused += end - k; k = end; break; }
                        gState[gSim.offsets.x + row] = asfloat(uint4(0u, k, start, source + 1u));
                        start = 0u;
                        ++h;
                        ++k;
                    }
                    if (h != last.x) gState[gSim.offsets.x + counter] = asfloat(uint4(h, record.zw, 0u));
                }
            }
        }
    }
    gState[gSim.offsets.x + at] = asfloat(uint4(head + take, take, raw, refused));
}
void vg_event_stats(uint lane) {
    uint at = gSim.counts.x * kRows;
    uint2 tally = uint2(0, 0);
    for (uint i = lane; i < gSim.counts.x; i += 64u)
        tally += asuint(gState[gSim.offsets.x + at + 1u + i].yz);
    if (kStrips != 0u) tally.y = 0u;
    vg_counts[lane] = tally;
    GroupMemoryBarrierWithGroupSync();
    for (uint step = 32u; step != 0u; step >>= 1u) {
        if (lane < step) vg_counts[lane] += vg_counts[lane + step];
        GroupMemoryBarrierWithGroupSync();
    }
    if (lane == 0u) {
        uint4 row = asuint(gState[gSim.offsets.x + at]);
        gState[gSim.offsets.x + at] = asfloat(uint4(row.x, vg_counts[0].x, row.z, vg_sat_add(row.w, vg_counts[0].y)));
    }
}
uint vg_find_event(uint k) {
    uint lo = 0u, hi = (kEventSlots + 63u) / 64u;
    while (lo + 1u < hi) {
        uint mid = (lo + hi) / 2u;
        if (gEvents[gSim.offsets.y + kEventBlocks + mid].x <= k) lo = mid;
        else hi = mid;
    }
    uint4 block = gEvents[gSim.offsets.y + kEventBlocks + lo];
    k -= block.x;
    for (uint halfIndex = 0u; halfIndex < 2u; ++halfIndex) {
        uint bits = halfIndex == 0u ? block.z : block.w;
        while (bits != 0u) {
            uint slot = lo * 64u + halfIndex * 32u + uint(firstbitlow(bits));
            uint at = kEventBase + slot * kEventStride;
            uint n = gEvents[gSim.offsets.y + at].x;
            if (k < n) return at;
            k -= n;
            bits &= bits - 1u;
        }
    }
    return kEventBase;
}
)slang";
    }
    src += "struct VgParticle {\n    float4 st[" + std::to_string(out.rows) + "];\n    bool alive;\n    uint slot, pid, pseed, sindex, scount, eventAt, strip, point, stripStart;\n    float stime, ptime;\n};\n\n";
    src += "uint vg_div_u(uint a, uint b) { return b != 0u ? a / b : 0u; }\nint vg_div_i(int a, int b) { return b != 0 ? a / b : 0; }\n";
    src += "uint vg_mod_u(uint a, uint b) { return b != 0u ? a % b : 0u; }\nint vg_mod_i(int a, int b) { return b != 0 ? a % b : 0; }\n";
    src += "int vg_sign_i(int x) { return x > 0 ? 1 : (x < 0 ? -1 : 0); }\n";
    src += "// a source attribute of the spawn event that made spawn k (gSource: events and rows a header, then per event its range and rows)\n";
    src += "float4 vg_source(uint k, uint index) {\n    uint4 head = asuint(gSource[gSim.more.z + 0]);\n    uint at = 1u;\n";
    src += "    for (uint e = 0u; e < head.x; ++e) {\n        uint4 ev = asuint(gSource[gSim.more.z + at]);\n        if (k >= ev.x && k < ev.x + ev.y && index < head.y) return gSource[gSim.more.z + at + 1u + index];\n        at += 1u + head.y;\n    }\n";
    src += "    return float4(0, 0, 0, 0);\n}\n";
    src += "\nvoid vg_initialize(inout VgParticle s) {\n" + init + "}\n";
    src += "\nvoid vg_update(inout VgParticle s) {\n" + update + "}\n";
    for (std::uint32_t o = 0; o < outputs.size(); ++o) src += "\nvoid vg_output" + std::to_string(o) + "(VgParticle s, uint base, bool live_words) {\n    bool visible = true;\n" + outputs[o] + "}\n";
    src += "\nvoid vg_simulate(uint3 id, bool live_words) {\n    gSim = gFrames[id.y];\n    if (gSim.more.y == 4u) {\n        if (id.x < gSim.more.w) gState[gSim.offsets.x + id.x] = float4(0.0);\n        return;\n    }\n";
    if (out.event_slots)
        src += "    if (gSim.more.y == 1u) { vg_count_events(id.x); return; }\n    if (gSim.more.y == 2u) { vg_scan_events(id.x); return; }\n    if (gSim.more.y == 3u) { vg_event_stats(id.x); return; }\n";
    src += "    uint capacity = gSim.counts.x, first = gSim.counts.y, spawn = gSim.counts.z;\n    uint i = id.x;\n    if (i >= capacity) return;\n";
    for (const auto& t : out.triggers)
        src += "    gEvents[gSim.offsets.y + " + unum(t.base) + " + i * " + unum(t.stride) + "] = uint4(0, 0, 0, 0);\n";
    if (out.event_slots)
        src += "    uint2 ring = asuint(gState[gSim.offsets.x + capacity * kRows].xy);\n    spawn = ring.y;\n    first = ring.x - spawn;\n";
    src += "    VgParticle s;\n    s.slot = i;\n    s.eventAt = 0u;\n";
    for (std::uint32_t r = 0; r < out.rows; ++r) src += "    s.st[" + std::to_string(r) + "] = gState[gSim.offsets.x + i * kRows + " + std::to_string(r) + "u];\n";
    src += "    s.alive = asuint(" + alive_lane + ") != 0u;\n";
    src += "    uint k = (i + capacity - first % capacity) % capacity;\n    float dt = gSim.time.x;\n";
    src += "    s.strip = 0u;\n    s.point = 0u;\n    s.stripStart = 0u;\n";
    if (out.strips) {
        src += "    uint points = capacity / kStrips;\n    s.strip = i % kStrips;\n";
        if (out.event_slots) src += "    uint h = asuint(gState[gSim.offsets.x + capacity * kRows + 1u + capacity + s.strip].x);\n";
        else src += "    uint h = (first + spawn + kStrips - 1u - s.strip) / kStrips;\n";
        src += "    s.point = (i / kStrips + points - (h < points ? 0u : h % points)) % points;\n";
    }
    if (out.event_slots) {
        src += "    uint serialAt = capacity * kRows + 1u + i;\n";
        if (out.strips) {
            src += "    uint4 eventSlot = asuint(gState[gSim.offsets.x + serialAt]);\n    s.stripStart = eventSlot.z;\n    bool occupied = eventSlot.z != 0u;\n";
            src += "    if (eventSlot.w != 0u) {\n        k = eventSlot.y;\n        s.eventAt = eventSlot.w - 1u;\n";
        } else {
            src += "    bool occupied = k < spawn && s.alive;\n    if (k < spawn && !s.alive) {\n        s.eventAt = vg_find_event(k);\n";
        }
    } else src += "    if (k < spawn) {\n";
    src += "        s.pid = first + k;\n        s.pseed = hash2(gSim.counts.w, s.pid);\n        s.sindex = k;\n        s.scount = spawn;\n";
    src += "        s.stime = dt * (float(k) + 0.5) / float(spawn);\n        s.ptime = gSim.time.y - dt + s.stime;\n        s.alive = true;\n";
    for (std::uint32_t r = 0; r < out.rows; ++r) src += "        s.st[" + std::to_string(r) + "] = float4(0, 0, 0, 0);\n";
    src += "        vg_initialize(s);\n        s.ptime = gSim.time.y;\n";
    if (!sys.update.empty()) src += "        if (s.alive) vg_update(s);\n";
    src += "    } else {\n";
    if (out.event_slots) src += "        s.pid = asuint(gState[gSim.offsets.x + serialAt].x);\n";
    else src += "        uint newest = first + spawn - 1u;\n        s.pid = newest - ((newest % capacity + capacity - i) % capacity);\n";
    src += "        s.pseed = hash2(gSim.counts.w, s.pid);\n";
    src += "        s.sindex = 0u;\n        s.scount = 0u;\n        s.stime = 0.0;\n        s.ptime = gSim.time.y;\n";
    if (!shift.empty()) src += "        if (s.alive && (gSim.info.z & kGraphShift) != 0u) {\n" + shift + "        }\n";
    if (!sys.update.empty()) src += "        if (s.alive) vg_update(s);\n";
    src += "    }\n";
    if (out.event_slots)
        src += "    gState[gSim.offsets.x + serialAt] = asfloat(uint4(s.pid, s.alive ? 1u : 0u, occupied ? 1u : 0u, 0u));\n";
    src += "    " + alive_lane + " = asfloat(s.alive ? 1u : 0u);\n";
    for (std::uint32_t r = 0; r < out.rows; ++r) src += "    gState[gSim.offsets.x + i * kRows + " + std::to_string(r) + "u] = s.st[" + std::to_string(r) + "];\n";
    src += "    uint stride = capacity * 4u + (capacity + 3u) / 4u;\n";
    for (std::uint32_t o = 0; o < outputs.size(); ++o) src += "    vg_output" + std::to_string(o) + "(s, " + std::to_string(o) + "u * stride, live_words);\n";
    src += "}\n\n";
    src += "[shader(\"compute\")]\n[numthreads(64, 1, 1)]\nvoid csSimulate(uint3 id : SV_DispatchThreadID) { vg_simulate(id, false); }\n\n";
    src += "[shader(\"compute\")]\n[numthreads(64, 1, 1)]\nvoid csSimulateLive(uint3 id : SV_DispatchThreadID) { vg_simulate(id, true); }\n";
    out.source = std::move(src);
    out.hash = core::xxh64(out.source.data(), out.source.size(), 0x76675f67u);
    out.ok = !has_errors(out.issues);
    return out.ok;
}

}  // namespace jage::vfx::graph

JAGE_FP_STRICT_END
