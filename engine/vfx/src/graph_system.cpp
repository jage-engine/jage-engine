// The VFX graph effects of a world (manual 49, "The runtime"): spawners, CPU events, the form per system, LOD, culling, budgets,
// the floating origin, the CPU form's step and draws, the GPU form's updates.
#include "graph_system.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <utility>

#include "jage/animation/system.hpp"
#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/renderer/components.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/transform.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph_library.hpp"
#include "jage/vfx/sample_assets.hpp"

namespace jage::vfx {
namespace {

using W = std::uint32_t;
using graph::Base;
constexpr std::uint32_t kInfiniteLoops = 0xffffffffu;
constexpr double kMinPeriod = 1e-3;
constexpr std::size_t kMaxQueuedEvents = 256;

scene::Mat4 world_matrix(const ecs::World& w, ecs::Entity e) {
    if (const auto* l = w.get_read<scene::LocalToWorld>(e)) return l->value;
    if (const auto* t = w.get_read<scene::Transform>(e)) return scene::local_matrix(*t);
    return scene::Mat4{};
}

std::string setting_text(const core::json::Value& settings, std::string_view key, std::string_view fallback) {
    const core::json::Value* v = settings.type() == core::json::Type::Object ? settings.find(key) : nullptr;
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(fallback);
}

W word_of(Base b, double v) noexcept {
    if (!(v == v)) v = 0;
    switch (b) {
        case Base::Float: return std::bit_cast<W>(static_cast<float>(v));
        case Base::Int: return static_cast<W>(static_cast<std::int32_t>(std::clamp(v, -2147483648.0, 2147483647.0)));
        case Base::Uint: return static_cast<W>(std::clamp(v, 0.0, 4294967295.0));
        case Base::Bool: return v != 0.0 ? 1u : 0u;
    }
    return 0u;
}
Base base_of(graph::PortType t) noexcept {
    switch (t) {
        case graph::PortType::Int: return Base::Int;
        case graph::PortType::Uint: return Base::Uint;
        case graph::PortType::Bool: return Base::Bool;
        default: return Base::Float;
    }
}

// A graph and a budget row prepared to run, shared by every effect that plays it on that row.
struct PlanEntry {
    std::vector<std::uint32_t> group_capacity;
    std::shared_ptr<const BoundGraph> bound;
    graph::RunPlan plan;
    std::vector<std::shared_ptr<const graph::GpuProgram>> gpu;  // per system with the row's capacity; null where it has no GPU form
    std::vector<std::uint32_t> table_offsets;
    std::vector<float> tables;
    std::vector<std::string> paths;   // per system: its Initialize's path setting
    std::vector<std::uint8_t> needs_gpu;  // per system: an operation without a CPU form (a texture sampler) runs in it
    std::set<std::uint32_t> skinned_assets, skinned_properties;  // program assets and property slots a skinned mesh sampler reads
    std::vector<std::uint64_t> sample_assets;  // the meshes and point caches the graph names, which every effect playing it holds
    std::map<std::string, std::size_t> spawner_of, system_of;  // by node id
    bool ok = true;
};

struct BlockState {
    double timer = 0, next = 0, rate = 0, delay = 0;
    bool fired = false;
};
struct Spawner {
    enum class Phase : std::uint8_t { Idle, Before, Loop, After };
    Phase phase = Phase::Idle;
    double t = 0, before = 0, duration = 0, length = 0, after = 0;
    bool infinite = false;
    std::uint32_t loop = 0, loops = 0, starts = 0;
    double carry = 0;
    std::vector<BlockState> blocks;
    std::array<float, 3> last{};
    bool has_last = false;
    std::vector<GraphEventAttribute> attributes;  // the event that started it
};
struct RingSpawn { double until = 0; std::uint32_t first = 0, count = 0; };
struct SystemRun {
    bool gpu = false, decided = false, decided_gpu = false;  // form holds once decided with current GPU state
    std::vector<RingSpawn> spawns;
    std::uint32_t serial = 0;
    scene::Mat4 shift{};
    bool shifted = false;
    std::uint32_t live = 0;
    double scale_carry = 0;  // the fraction of a spawn the row's spawn_scale left over
};
struct Pending { std::string name; std::vector<GraphEventAttribute> attributes; };
// one spawn of a frame into a system: its count and its source attributes by name
struct Spawn { std::uint32_t count = 0; std::vector<GraphEventAttribute> attributes; std::vector<std::pair<std::string, std::vector<W>>> words; };

// a mesh or point cache an effect samples this frame: handle k + 1 is entry k
struct SampleEntry {
    std::uint64_t asset = 0;
    bool skinned = false, posed = false;
    std::shared_ptr<const ShapeMesh> mesh;
};
struct Instance {
    std::uint64_t asset = 0;
    std::vector<std::shared_ptr<const ShapeMesh>> held;   // the meshes and point caches its graph and overrides name, from its first update on
    std::vector<SampleEntry> samples;
    std::vector<const ShapeMesh*> sample_meshes;          // per entry: what both forms sample
    std::vector<W> asset_handles;                         // per program asset: the handle asset_handle gives
    std::vector<std::pair<W, W>> sample_words;            // property block words that hold a handle: word, entry
    // a skinned mesh posed for one System update: by asset, the rest's version it took its triangles from, its GPU set packed once
    struct Pose { ShapeMesh mesh; std::uint64_t update = ~0ull, rest_version = 0; bool posed = false; std::shared_ptr<const std::vector<float>> packed; };
    std::unordered_map<std::uint64_t, Pose> poses;
    std::string row;
    std::shared_ptr<const PlanEntry> entry;
    graph::GraphState state;
    std::vector<Spawner> spawners;
    std::vector<SystemRun> runs;
    std::vector<std::vector<Spawn>> frame_spawns;
    std::vector<std::vector<graph::SpawnRequest>> requests;
    std::vector<std::vector<W>> request_words;
    std::vector<std::uint8_t> skip;
    std::vector<W> props;
    std::vector<float> tables;
    std::vector<std::uint64_t> property_textures;  // per property slot of the program: the texture it names this frame, 0 for none
    bool own_tables = false;
    std::vector<Pending> events;
    scene::Mat4 previous{};
    float owed = 0;
    float distance = 0, lod_rate = 1;
    bool simulate = false, culled = false, visible_draw = true;
    std::uint64_t last_update = 0;   // the System update it last advanced in
    std::uint32_t generation = 0;    // its GPU rings': a new one after every reset, so no update of an old ring merges into it
    std::uint32_t dropped_events = 0;
    double elapsed = 0;
    bool playing = false, paused = false;
    std::uint32_t seed = 0, plays = 0;
};

}  // namespace

struct GraphRuntime::Impl {
    std::unordered_map<std::uint64_t, Instance> instances;
    std::map<std::pair<std::uint64_t, std::string>, std::shared_ptr<const PlanEntry>> plans;  // by asset id and row
    std::unique_ptr<ecs::Query> query;
    std::vector<ecs::Entity> entities;
};

GraphRuntime::GraphRuntime() : impl(std::make_unique<Impl>()) {}
GraphRuntime::~GraphRuntime() = default;

namespace {

std::shared_ptr<const PlanEntry> plan_for(GraphRuntime::Impl& im, std::uint64_t asset, const std::shared_ptr<const BoundGraph>& b, std::string_view row) {
    const auto key = std::make_pair(asset, std::string(row));
    if (const auto it = im.plans.find(key); it != im.plans.end() && it->second->bound == b) return it->second->ok ? it->second : nullptr;
    auto pe = std::make_shared<PlanEntry>();
    pe->bound = b;
    graph::RunOptions ro;
    ro.row = row;
    std::string error;
    if (!graph::make_plan(b->program, b->graph, ro, pe->plan, error)) {
        core::emit(core::Severity::Warning, "vfx", "ParticleGraph: " + error);
        pe->ok = false;
        im.plans[key] = pe;
        return nullptr;
    }
    // the outputs' assets: a 16-hex id names itself, a path the id its binding resolved
    auto asset_of = [&](const std::string& ref) { return graph_reference_id(*b, ref); };
    for (graph::RunPlan::System& ps : pe->plan.systems)
        for (graph::RunPlan::Output& o : ps.outputs) {
            o.look.material = asset_of(o.material);
            o.look.texture = asset_of(o.texture);
            o.look.normal_map = asset_of(o.normal_map);
            o.look.positive_lightmap = asset_of(o.positive_lightmap);
            o.look.negative_lightmap = asset_of(o.negative_lightmap);
            o.look.mesh = asset_of(o.mesh);
        }
    pe->sample_assets = graph_sample_assets(*b, asset);
    pe->table_offsets = graph::gpu_table_offsets(b->program);
    pe->tables = graph::gpu_tables(b->program);
    for (std::size_t k = 0; k < b->program.spawners.size(); ++k) pe->spawner_of[b->program.spawners[k].node] = k;
    for (std::size_t i = 0; i < b->program.systems.size(); ++i) pe->system_of[b->program.systems[i].initialize] = i;
    std::unique_ptr<graph::Program> adjusted;
    if (pe->plan.event_depth) {
        for (std::size_t i = 0; i < b->program.systems.size(); ++i) {
            if (pe->plan.systems[i].capacity == b->program.systems[i].capacity) continue;
            if (!adjusted) adjusted = std::make_unique<graph::Program>(b->program);
            adjusted->systems[i].capacity = pe->plan.systems[i].capacity;
        }
    }
    for (std::size_t i = 0; i < b->program.systems.size(); ++i) {
        const graph::SystemProgram& sp = b->program.systems[i];
        pe->paths.push_back(setting_text(sp.settings, "path", "auto"));
        bool needs = false;
        auto scan = [&](const graph::Section& sec) { for (const graph::Op& op : sec.ops) needs = needs || !graph::op_info(op.code).cpu_form; };
        scan(sp.initialize_ops);
        scan(sp.update_ops);
        for (const graph::OutputProgram& o : sp.outputs) scan(o.ops);
        pe->needs_gpu.push_back(needs ? 1u : 0u);
        // the handles a skinned mesh sampler reads: a literal asset or a property, through the frame value that carries it
        auto skinned = [&](const graph::Section& sec, bool frame) {
            const graph::Program& p = b->program;
            for (const graph::Op& op : sec.ops) {
                if ((op.code != graph::Opcode::SampleSkinnedMesh && op.code != graph::Opcode::PositionSkinnedMesh) || op.args.empty() || op.args[0] >= sec.ops.size()) continue;
                const graph::Op* src = &sec.ops[op.args[0]];
                if (!frame) {
                    if (src->code != graph::Opcode::LoadFrame || src->imm >= p.properties.frame_values.size() || p.properties.frame_values[src->imm].reg >= p.frame.ops.size()) continue;
                    src = &p.frame.ops[p.properties.frame_values[src->imm].reg];
                }
                if (src->code == graph::Opcode::AssetHandle) pe->skinned_assets.insert(src->imm);
                if (src->code == graph::Opcode::LoadProperty) pe->skinned_properties.insert(src->imm);
            }
        };
        if (i == 0) skinned(b->program.frame, true);
        skinned(sp.initialize_ops, false);
        skinned(sp.update_ops, false);
        for (const graph::OutputProgram& o : sp.outputs) skinned(o.ops, false);
        std::shared_ptr<const graph::GpuProgram> gp = i < b->gpu.size() ? b->gpu[i] : nullptr;
        const graph::RunPlan::System& ps = pe->plan.systems[i];
        pe->group_capacity.push_back(ps.capacity);
        if (adjusted && gp && gp->event_vectors) {
            auto linked = std::make_shared<graph::GpuProgram>();
            if (graph::generate_gpu(b->graph, *adjusted, static_cast<std::uint32_t>(i), *linked) && linked->ok) gp = std::move(linked);
            else gp.reset();
        }
        if (gp != nullptr && gp->capacity != ps.capacity) {
            auto copy = std::make_shared<graph::GpuProgram>(*gp);
            copy->capacity = ps.capacity;
            gp = std::move(copy);
        }
        pe->gpu.push_back(std::move(gp));
    }
    // Auto selects the whole event component if any member requests the GPU.
    for (std::size_t round = 0; round < pe->gpu.size(); ++round) {
        bool changed = false;
        for (std::size_t i = 0; i < pe->gpu.size(); ++i) for (const auto& event : b->program.systems[i].events) {
            const auto j = event.child;
            if (j >= pe->gpu.size() || !pe->plan.systems[j].enabled) continue;
            const auto capacity = std::max(pe->group_capacity[i], pe->group_capacity[j]);
            const std::uint8_t needs = pe->needs_gpu[i] || pe->needs_gpu[j] || pe->paths[i] == "gpu" || pe->paths[j] == "gpu";
            changed = changed || pe->group_capacity[i] != pe->group_capacity[j] || pe->needs_gpu[i] != needs || pe->needs_gpu[j] != needs;
            pe->group_capacity[i] = pe->group_capacity[j] = capacity;
            pe->needs_gpu[i] = pe->needs_gpu[j] = needs;
        }
        if (!changed) break;
    }
    std::shared_ptr<const PlanEntry> made = std::move(pe);
    im.plans[key] = made;
    return made;
}

double frame_number(const PlanEntry& pe, const graph::GraphState& st, std::uint32_t reg, std::uint32_t c) {
    const graph::Program& p = *pe.plan.program;
    if (reg == graph::kNoRegister || reg >= p.frame.ops.size()) return 0;
    const W w = graph::frame_word(pe.plan, st, reg, c);
    switch (p.frame.ops[reg].type.base) {
        case Base::Float: return static_cast<double>(std::bit_cast<float>(w));
        case Base::Int: return static_cast<std::int32_t>(w);
        case Base::Uint: return w;
        case Base::Bool: return w != 0 ? 1 : 0;
    }
    return 0;
}
double input(const PlanEntry& pe, const graph::GraphState& st, const std::vector<std::uint32_t>& inputs, std::size_t k, std::uint32_t c = 0) {
    return k < inputs.size() ? frame_number(pe, st, inputs[k], c) : 0.0;
}

double lerp(double a, double b, double t) { return a + (b - a) * t; }
// a spawn count from a double: NaN and negatives give 0
std::uint32_t count_of(double v) noexcept { return v > 0 ? static_cast<std::uint32_t>(std::min(std::floor(v), 16777216.0)) : 0u; }
// a spawn under the row's spawn_scale, its fraction carried to the system's next spawn, so a scaled rate of single spawns still spawns
std::uint32_t scaled(SystemRun& run, std::uint32_t count, double scale) noexcept {
    if (scale == 1.0) return count;
    const double v = static_cast<double>(count) * scale + run.scale_carry;
    const double whole = std::floor(v);
    run.scale_carry = v - whole;
    return count_of(whole);
}

// an output's draw this frame: the plan's look with the frame's soft distance and sizes on screen, the largest within the row's cap
// the texture a frame register of a texture type names: a literal's asset, a texture property's (with the entity's override), else none
std::uint64_t frame_texture(const PlanEntry& pe, const std::vector<std::uint64_t>& property_textures, std::uint32_t reg) {
    const graph::Program& p = *pe.plan.program;
    if (reg == graph::kNoRegister || reg >= p.frame.ops.size()) return 0;
    const graph::Op& op = p.frame.ops[reg];
    if (op.code == graph::Opcode::LoadProperty) return op.imm < property_textures.size() ? property_textures[op.imm] : 0;
    if (op.code == graph::Opcode::AssetHandle) return op.imm < pe.bound->asset_ids.size() ? pe.bound->asset_ids[op.imm] : 0;
    return 0;
}

GraphOutputDraw output_draw(const PlanEntry& pe, const graph::GraphState& st, const std::vector<std::uint64_t>& property_textures, std::size_t i, std::size_t o, float dt, const scene::Mat4& previous, std::uint64_t update) {
    const graph::RunPlan::Output& po = pe.plan.systems[i].outputs[o];
    GraphOutputDraw d = po.look;
    d.distance_sort = po.sort == graph::RecordSort::Distance;
    d.youngest_first = po.sort == graph::RecordSort::YoungestFirst;
    if (d.motion_vectors && !d.material) {
        d.motion_seconds = dt;
        d.motion_update = update;
        d.local_motion = !pe.plan.systems[i].world;
        if (d.local_motion) d.motion_previous = previous;
    }
    const graph::OutputProgram& op = pe.plan.program->systems[i].outputs[o];
    const std::vector<std::uint32_t>& in = op.inputs;
    const auto finite = [](double v, double fallback) { return std::isfinite(v) ? v : fallback; };
    d.soft_distance = static_cast<float>(std::max(0.0, finite(input(pe, st, in, 0), 0.5)));
    d.min_size = static_cast<float>(std::max(0.0, finite(input(pe, st, in, 1), 0.0)));
    d.max_size = static_cast<float>(std::clamp(finite(input(pe, st, in, 2), 1.0), 0.0, static_cast<double>(po.max_size_cap)));
    for (const graph::ShaderValue& sv : op.shader_values) {
        GraphShaderValue v;
        v.reference = sv.reference;
        using P = graph::PortType;
        v.type = sv.type == P::Vector2 ? GraphShaderType::Vector2 : sv.type == P::Vector3 ? GraphShaderType::Vector3 : sv.type == P::Vector4 ? GraphShaderType::Vector4
               : sv.type == P::Color ? GraphShaderType::Color : sv.type == P::Texture2D ? GraphShaderType::Texture2D : GraphShaderType::Float;
        if (v.type == GraphShaderType::Texture2D) v.texture = frame_texture(pe, property_textures, sv.reg);
        else for (std::uint32_t c = 0; c < graph::component_count(sv.type) && c < 4; ++c) v.value[c] = static_cast<float>(finite(frame_number(pe, st, sv.reg, c), 0.0));
        d.shader_values.push_back(std::move(v));
    }
    return d;
}

// the words of an event attribute for a system's source layout: the attribute's base, its numbers in order
std::vector<W> attribute_words(const graph::Graph& g, const GraphEventAttribute& a) {
    graph::PortType t = graph::PortType::Float;
    (void)graph::attribute_type(g, a.name, t);
    std::vector<W> out;
    for (const double v : a.value) out.push_back(word_of(base_of(t), v));
    return out;
}

// Spawn's own random stream: the effect's seed, the spawner and its start count
double spawner_random(const Instance& in, std::size_t spawner, std::uint32_t channel) {
    return static_cast<double>(random01(hash32(hash32(in.seed, 0x5100u + static_cast<std::uint32_t>(spawner)), in.spawners[spawner].starts), channel));
}

void begin_loop(Instance& in, const PlanEntry& pe, std::size_t k) {
    Spawner& sp = in.spawners[k];
    const graph::SpawnProgram& prog = pe.plan.program->spawners[k];
    const std::uint32_t ch = 16u + sp.loop * 64u;
    const std::string dmode = setting_text(prog.settings, "loop_duration_mode", "infinite");
    sp.infinite = dmode == "infinite";
    sp.duration = sp.infinite ? 0 : std::max(0.0, dmode == "random" ? lerp(input(pe, in.state, prog.inputs, 0), input(pe, in.state, prog.inputs, 1), spawner_random(in, k, ch)) : input(pe, in.state, prog.inputs, 0));
    const std::string amode = setting_text(prog.settings, "delay_after_mode", "none");
    sp.after = amode == "none" ? 0.0 : std::max(0.0, amode == "random" ? lerp(input(pe, in.state, prog.inputs, 6), input(pe, in.state, prog.inputs, 7), spawner_random(in, k, ch + 1)) : input(pe, in.state, prog.inputs, 6));
    sp.blocks.assign(prog.blocks.size(), BlockState{});
    sp.length = sp.duration;
    for (std::size_t b = 0; b < prog.blocks.size(); ++b) {
        const graph::SpawnBlock& blk = prog.blocks[b];
        BlockState& bs = sp.blocks[b];
        const std::uint32_t bc = ch + 2u + static_cast<std::uint32_t>(b) * 4u;
        if (blk.kind == "SingleBurst") {
            const bool random = setting_text(blk.settings, "delay_mode", "constant") == "random";
            bs.delay = std::max(0.0, random ? lerp(input(pe, in.state, blk.inputs, 2), input(pe, in.state, blk.inputs, 3), spawner_random(in, k, bc)) : input(pe, in.state, blk.inputs, 2));
            if (!sp.infinite) sp.length = std::max(sp.length, bs.delay);
        }
    }
    sp.t = 0;
    sp.carry = 0;
}

void start_spawner(Instance& in, const PlanEntry& pe, std::size_t k, const std::vector<GraphEventAttribute>& attributes) {
    Spawner& sp = in.spawners[k];
    const graph::SpawnProgram& prog = pe.plan.program->spawners[k];
    ++sp.starts;
    sp.attributes = attributes;
    sp.loop = 0;
    const std::string cmode = setting_text(prog.settings, "loop_count_mode", "infinite");
    if (cmode == "infinite") sp.loops = kInfiniteLoops;
    else {
        const double lo = input(pe, in.state, prog.inputs, 2), hi = cmode == "random" ? input(pe, in.state, prog.inputs, 3) : lo;
        const double pick = cmode == "random" ? std::floor(lerp(lo, hi + 1.0, spawner_random(in, k, 1))) : lo;
        const double loops = std::min(pick, std::max(lo, hi));
        sp.loops = loops > 0 ? static_cast<std::uint32_t>(std::min(loops, 4294967294.0)) : 0u;
    }
    const std::string bmode = setting_text(prog.settings, "delay_before_mode", "none");
    sp.before = bmode == "none" ? 0.0 : std::max(0.0, bmode == "random" ? lerp(input(pe, in.state, prog.inputs, 4), input(pe, in.state, prog.inputs, 5), spawner_random(in, k, 2)) : input(pe, in.state, prog.inputs, 4));
    if (sp.loops == 0) { sp.phase = Spawner::Phase::Idle; return; }
    begin_loop(in, pe, k);
    sp.phase = sp.before > 0 ? Spawner::Phase::Before : Spawner::Phase::Loop;
}

// the blocks over [t0, t0 + seg) of the loop: spawns into carry
void spawn_blocks(Instance& in, const PlanEntry& pe, std::size_t k, double t0, double seg, double scale, double dt) {
    Spawner& sp = in.spawners[k];
    const graph::SpawnProgram& prog = pe.plan.program->spawners[k];
    for (std::size_t b = 0; b < prog.blocks.size() && b < sp.blocks.size(); ++b) {
        const graph::SpawnBlock& blk = prog.blocks[b];
        BlockState& bs = sp.blocks[b];
        const std::uint32_t bc = 0x1000u + static_cast<std::uint32_t>(b) * 64u;
        if (blk.kind == "ConstantRate") sp.carry += std::max(0.0, input(pe, in.state, blk.inputs, 0)) * seg * scale;
        else if (blk.kind == "VariableRate") {
            double left = seg;
            while (left > 0) {
                if (bs.next <= 0) {
                    const std::uint32_t r = static_cast<std::uint32_t>(bs.timer) & 0xffffu;
                    bs.rate = std::max(0.0, lerp(input(pe, in.state, blk.inputs, 0), input(pe, in.state, blk.inputs, 1), spawner_random(in, k, bc + 2u * r)));
                    bs.next = std::max(kMinPeriod, lerp(input(pe, in.state, blk.inputs, 2), input(pe, in.state, blk.inputs, 3), spawner_random(in, k, bc + 2u * r + 1u)));
                    bs.timer += 1;
                }
                const double take = std::min(left, bs.next);
                sp.carry += bs.rate * take * scale;
                bs.next -= take;
                left -= take;
            }
        } else if (blk.kind == "SingleBurst") {
            if (!bs.fired && t0 + seg >= bs.delay) {
                bs.fired = true;
                const bool random = setting_text(blk.settings, "count_mode", "constant") == "random";
                const double n = random ? lerp(input(pe, in.state, blk.inputs, 0), input(pe, in.state, blk.inputs, 1), spawner_random(in, k, bc + 1u + sp.loop)) : input(pe, in.state, blk.inputs, 0);
                sp.carry += std::max(0.0, std::floor(n)) * scale;
            }
        } else if (blk.kind == "PeriodicBurst") {
            const bool rcount = setting_text(blk.settings, "count_mode", "constant") == "random", rperiod = setting_text(blk.settings, "period_mode", "constant") == "random";
            auto pick_period = [&]() {
                const std::uint32_t r = static_cast<std::uint32_t>(bs.rate) & 0xffffu;
                bs.rate += 1;
                return std::max(kMinPeriod, rperiod ? lerp(input(pe, in.state, blk.inputs, 2), input(pe, in.state, blk.inputs, 3), spawner_random(in, k, bc + 3u * r)) : input(pe, in.state, blk.inputs, 2));
            };
            if (bs.next <= 0) bs.next = pick_period();
            bs.timer += seg;
            for (int guard = 0; bs.timer >= bs.next && guard < 4096; ++guard) {
                bs.timer -= bs.next;
                const std::uint32_t r = static_cast<std::uint32_t>(bs.rate) & 0xffffu;
                const double n = rcount ? lerp(input(pe, in.state, blk.inputs, 0), input(pe, in.state, blk.inputs, 1), spawner_random(in, k, bc + 3u * r + 1u)) : input(pe, in.state, blk.inputs, 0);
                sp.carry += std::max(0.0, std::floor(n)) * scale;
                bs.next = pick_period();
            }
        } else if (blk.kind == "SpawnOverDistance") {
            const std::array<float, 3> at{static_cast<float>(input(pe, in.state, blk.inputs, 0, 0)), static_cast<float>(input(pe, in.state, blk.inputs, 0, 1)), static_cast<float>(input(pe, in.state, blk.inputs, 0, 2))};
            if (sp.has_last) {
                const double dx = static_cast<double>(at[0] - sp.last[0]), dy = static_cast<double>(at[1] - sp.last[1]), dz = static_cast<double>(at[2] - sp.last[2]);
                const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (dt > 0 && d / dt >= input(pe, in.state, blk.inputs, 2)) sp.carry += d * std::max(0.0, input(pe, in.state, blk.inputs, 1)) * scale * (dt > 0 ? seg / dt : 0.0);
            }
        }
    }
}

// the spawn event a spawner makes this frame: the starting event's attributes, then SetSpawnEventAttribute's
Spawn spawn_event(Instance& in, const PlanEntry& pe, std::size_t k, std::uint32_t count) {
    Spawn s;
    s.count = count;
    s.attributes = in.spawners[k].attributes;
    const graph::SpawnProgram& prog = pe.plan.program->spawners[k];
    for (std::size_t b = 0; b < prog.blocks.size(); ++b) {
        const graph::SpawnBlock& blk = prog.blocks[b];
        if (blk.kind != "SetSpawnEventAttribute" || blk.attribute.empty()) continue;
        const std::string random = setting_text(blk.settings, "random", "off");
        std::vector<W> words;
        const std::uint32_t lo_reg = blk.inputs.empty() ? graph::kNoRegister : blk.inputs[0];
        const std::uint32_t width = lo_reg < pe.plan.program->frame.ops.size() ? pe.plan.program->frame.ops[lo_reg].type.width : 0u;
        const Base base = lo_reg < pe.plan.program->frame.ops.size() ? pe.plan.program->frame.ops[lo_reg].type.base : Base::Float;
        for (std::uint32_t c = 0; c < width; ++c) {
            if (random == "off") { words.push_back(graph::frame_word(pe.plan, in.state, lo_reg, c)); continue; }
            const double r = spawner_random(in, k, 0x2000u + static_cast<std::uint32_t>(b) * 16u + (random == "per_component" ? c : 0u) + static_cast<std::uint32_t>(in.state.frames & 0xffffu) * 4096u);
            words.push_back(word_of(base, lerp(input(pe, in.state, blk.inputs, 0, c), input(pe, in.state, blk.inputs, 1, c), r)));
        }
        s.words.emplace_back(blk.attribute, std::move(words));
    }
    return s;
}

}  // namespace

namespace {

struct Ctx {
    System& sys;
    GraphRuntime& rt;
    const GraphFrameInput& in;
    Stats& stats;
};

// the effect starts: rings empty, spawners idle, a new seed, OnPlay
void restart(const System& sys, ecs::World& w, ecs::Entity e, Instance& in) {
    const auto* pg = w.get_read<ParticleGraph>(e);
    ++in.plays;
    const std::uint64_t id = sys.seed_id(e);
    const std::uint32_t mix = static_cast<std::uint32_t>(id) ^ hash32(static_cast<std::uint32_t>(id >> 32));
    in.seed = pg != nullptr && !pg->auto_random_seed ? pg->seed : hash32(mix, in.plays);
    in.elapsed = 0;
    in.playing = true;
    in.paused = false;
    in.owed = 0;
    in.entry = nullptr;  // the plan, the state and the rings are made again at the next frame
    const bool stopped = std::any_of(in.events.begin(), in.events.end(), [](const Pending& p) { return p.name == "OnStop"; });
    in.events.insert(stopped ? in.events.end() : in.events.begin(), Pending{"OnPlay", {}});
    if (auto* st = w.get<ParticleGraphState>(e)) { st->playing = true; st->paused = false; st->finished = false; st->elapsed = 0; st->seed = in.seed; st->plays = in.plays; }
}

void reset_instance(Instance& in) {
    const PlanEntry& pe = *in.entry;
    graph::reset(pe.plan, in.state);
    in.state.elapsed = in.elapsed;
    ++in.generation;
    const std::size_t n = pe.plan.systems.size();
    in.spawners.assign(pe.plan.program->spawners.size(), Spawner{});
    in.runs.assign(n, SystemRun{});
    in.frame_spawns.assign(n, {});
    in.requests.assign(n, {});
    in.request_words.assign(n, {});
    in.skip.assign(n, 0);
}

// the property block with the entity's overrides, the tables with its curves and gradients, the texture words
GraphTextureKind texture_kind(graph::PortType t) noexcept { return t == graph::PortType::Texture3D ? GraphTextureKind::Texture3D : t == graph::PortType::Cubemap ? GraphTextureKind::Cube : GraphTextureKind::Texture2D; }

void apply_overrides(const ecs::World& w, ecs::Entity e, Instance& in, std::vector<GraphTextureWord>& textures) {
    const PlanEntry& pe = *in.entry;
    const graph::Program& p = *pe.plan.program;
    const BoundGraph& b = *pe.bound;
    in.props.assign(pe.plan.defaults.begin(), pe.plan.defaults.end());
    in.own_tables = false;
    textures.clear();
    const auto* pg = w.get_read<ParticleGraph>(e);
    auto reference_id = [&](const std::string& ref) -> std::uint64_t {
        if (ref.size() == 16) { const assets::AssetId a = assets::AssetId::parse(ref); if (a.valid()) return a.value; }
        for (const auto& [name, id] : b.references) if (name == ref) return id;
        return 0;
    };
    const auto* curves = w.get_read<ParticleGraphCurves>(e);
    std::vector<std::uint64_t>& property_texture = in.property_textures;  // per property slot: the texture it names, 0 for none
    property_texture.clear();
    for (const graph::PropertySlot& ps : p.properties.properties) {
        const schema::StringId id = schema::intern(ps.id);
        const ParticleGraphOverride* o = nullptr;
        if (pg != nullptr) for (const ParticleGraphOverride& x : pg->overrides) if (x.property == id) o = &x;
        if (ps.type == graph::PropertyType::Texture2D || ps.type == graph::PropertyType::Texture3D || ps.type == graph::PropertyType::Cubemap) {
            const graph::Property* prop = b.graph.find_property(ps.id);
            const std::uint64_t asset = o != nullptr && o->texture.id != 0 ? o->texture.id : prop != nullptr ? reference_id(prop->value.asset) : 0;
            if (asset != 0 && ps.width > 0) textures.push_back(GraphTextureWord{ps.slot * 4u + ps.lane, asset, texture_kind(graph::property_port_type(ps.type))});
            property_texture.push_back(asset);
            continue;
        }
        property_texture.push_back(0);
        if (ps.table >= 0 && static_cast<std::size_t>(ps.table) < p.tables.size()) {
            std::vector<float> samples;
            if (ps.type == graph::PropertyType::Curve && curves != nullptr) {
                for (const ParticleGraphCurveOverride& c : curves->curves) {
                    if (!(c.property == id)) continue;
                    std::vector<CurveKey> keys(c.curve.keys, c.curve.keys + std::min<std::uint32_t>(c.curve.count, kCurveKeys));
                    if (keys.empty()) keys.push_back(CurveKey{0, c.curve.constant, 0, 0});
                    samples = graph::sample_curve_table(keys);
                    for (float& f : samples) f *= c.curve.multiplier;
                }
            } else if (ps.type == graph::PropertyType::Gradient && curves != nullptr) {
                for (const ParticleGraphGradientOverride& c : curves->gradients) {
                    if (!(c.property == id)) continue;
                    graph::GradientKeys gk;
                    gk.colors.assign(c.gradient.colors, c.gradient.colors + std::min<std::uint32_t>(c.gradient.color_count, kGradientKeys));
                    gk.alphas.assign(c.gradient.alphas, c.gradient.alphas + std::min<std::uint32_t>(c.gradient.alpha_count, kGradientKeys));
                    gk.stepped = c.gradient.stepped;
                    samples = graph::sample_gradient_table(gk);
                }
            }
            if (samples.empty()) continue;
            if (!in.own_tables) { in.tables = pe.tables; in.own_tables = true; }
            for (std::size_t t = 0; t < p.tables.size(); ++t) {
                if (p.tables[t].property != ps.id || samples.size() != p.tables[t].samples.size()) continue;
                std::copy(samples.begin(), samples.end(), in.tables.begin() + static_cast<std::ptrdiff_t>(pe.table_offsets[t]));
            }
            continue;
        }
        // numbers only: mesh and point cache handles are apply_samples'
        if (o == nullptr || ps.width == 0 || graph::is_asset(graph::property_port_type(ps.type))) continue;
        const float lanes[4] = {o->value.x, o->value.y, o->value.z, o->value.w};
        Base base = Base::Float;
        if (ps.type == graph::PropertyType::Int) base = Base::Int;
        else if (ps.type == graph::PropertyType::Uint) base = Base::Uint;
        else if (ps.type == graph::PropertyType::Bool) base = Base::Bool;
        for (std::uint32_t c = 0; c < ps.width && c < 4; ++c) {
            const std::size_t at = ps.slot * 4u + ps.lane + c;
            if (at < in.props.size()) in.props[at] = word_of(base, static_cast<double>(lanes[c]));
        }
    }
    // the frame values the particle sections read a texture through: a literal's asset_handle, a texture property's load
    for (const graph::FrameValue& fv : p.properties.frame_values) {
        if (fv.reg >= p.frame.ops.size()) continue;
        const graph::Op& op = p.frame.ops[fv.reg];
        if (op.code == graph::Opcode::LoadProperty && op.imm < property_texture.size() && property_texture[op.imm] != 0)
            textures.push_back(GraphTextureWord{fv.slot * 4u + fv.lane, property_texture[op.imm], texture_kind(graph::property_port_type(p.properties.properties[op.imm].type))});
        if (op.code != graph::Opcode::AssetHandle) continue;
        const std::uint32_t a = op.imm;
        const bool texture = a < p.asset_types.size() && (p.asset_types[a] == graph::PortType::Texture2D || p.asset_types[a] == graph::PortType::Texture3D || p.asset_types[a] == graph::PortType::Cubemap);
        if (a >= b.asset_ids.size() || !texture || b.asset_ids[a] == 0) continue;
        textures.push_back(GraphTextureWord{fv.slot * 4u + fv.lane, b.asset_ids[a], texture_kind(p.asset_types[a])});
    }
}

bool sample_type(graph::PortType t) { return t == graph::PortType::Mesh || t == graph::PortType::PointCache; }

// a mesh or point cache by id: bound, or bound now by the services' binder, each id asked once
std::shared_ptr<const ShapeMesh> sample_mesh(std::uint64_t id, bool waits) {
    if (std::shared_ptr<const ShapeMesh> m = shape_mesh(id)) return m;
    if (waits && asset_expected(id)) return nullptr;
    static std::mutex mutex;
    static std::set<std::uint64_t> tried;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (!tried.insert(id).second) return nullptr;
    }
    std::string error;
    const GraphSampleBinder binder = graph_sample_binder();
    if (binder != nullptr && binder(id, error)) return shape_mesh(id);
    core::emit(core::Severity::Warning, "vfx", "VFX graph mesh or point cache " + assets::AssetId{id}.str() + " is not bound and samples as none" + (error.empty() ? std::string() : ": " + error));
    return nullptr;
}

// the entity that draws `mesh` skinned near an effect: the effect's entity and its ancestors, then the entities below each of them
// (an effect on a bone finds the body beside it)
ecs::Entity skinned_holder(const ecs::World& w, ecs::Entity e, std::uint64_t mesh) {
    const auto holds = [&](ecs::Entity x) {
        const auto* mr = w.get_read<renderer::MeshRenderer>(x);
        return mr != nullptr && mr->mesh.id == mesh && w.get_read<renderer::SkinnedMesh>(x) != nullptr;
    };
    std::vector<ecs::Entity> chain;
    for (ecs::Entity x = e; w.alive(x) && chain.size() < 256; x = ecs::parent_of(w, x)) {
        if (holds(x)) return x;
        chain.push_back(x);
    }
    std::vector<ecs::Entity> open;
    std::size_t seen = 0;
    for (const ecs::Entity root : chain) {
        open.assign(1, root);
        for (std::size_t k = 0; k < open.size() && seen < 4096; ++k, ++seen)
            for (const schema::EntityRef c : ecs::children_of(w, open[k])) {
                const ecs::Entity ce = ecs::Entity::from_id(c.id);
                if (!w.alive(ce)) continue;
                if (holds(ce)) return ce;
                open.push_back(ce);
            }
    }
    return {};
}

// the mesh in its holder's pose, in the effect's space: its bone entities as the animation presents them (else their transforms),
// without bone entities its animator's pose; false leaves the rest pose. `rest_changed`: the rest mesh is another binding
bool pose_mesh(const ecs::World& w, ecs::Entity e, const scene::Mat4& effect_world, std::uint64_t asset, const ShapeMesh& rest, bool rest_changed, ShapeMesh& out) {
    const std::size_t nv = rest.positions.size(), joints = rest.inverse_bind.size();
    if (joints == 0 || rest.joints.size() != nv * 4 || rest.weights.size() != nv * 4) return false;
    const ecs::Entity holder = skinned_holder(w, e, asset);
    if (!w.alive(holder)) return false;
    const animation::Presented shown = animation::presented(w);
    const auto world_now = [&](ecs::Entity x) {
        if (shown.worlds != nullptr)
            if (const auto it = shown.worlds->find(x.id()); it != shown.worlds->end()) return it->second;
        return scene::world_of(w, x);
    };
    const auto* sm = w.get_read<renderer::SkinnedMesh>(holder);
    const scene::Mat4 holder_world = world_now(holder), to_effect = effect_world.inverse();
    std::vector<scene::Mat4> bones(joints);
    if (sm->bones.size() > 0) {
        for (std::size_t j = 0; j < joints; ++j) {
            const ecs::Entity bone = j < sm->bones.size() ? ecs::Entity::from_id(sm->bones[j].id) : ecs::Entity{};
            bones[j] = to_effect * (w.alive(bone) ? world_now(bone) : holder_world);
        }
    } else {
        if (!animation::model_bones(w, holder, asset, bones)) return false;
        const scene::Mat4 a = to_effect * holder_world;
        for (scene::Mat4& b : bones) b = a * b;
    }
    const bool turned = sm->bone_frame.x != 0 || sm->bone_frame.y != 0 || sm->bone_frame.z != 0 || sm->bone_frame.w != 1;
    const scene::Mat4 frame = scene::Mat4::rotation(sm->bone_frame);
    for (std::size_t j = 0; j < joints; ++j) bones[j] = turned ? bones[j] * frame * rest.inverse_bind[j] : bones[j] * rest.inverse_bind[j];
    out.positions.resize(nv);
    out.normals.resize(nv);
    const bool normals = rest.normals.size() == nv;
    for (std::size_t v = 0; v < nv; ++v) {
        schema::Vec4 p{0, 0, 0, 0}, n{0, 0, 0, 0};
        float total = 0;
        const schema::Vec3& rp = rest.positions[v];
        const schema::Vec3 rn = normals ? rest.normals[v] : schema::Vec3{0, 1, 0};
        for (std::size_t k = 0; k < 4; ++k) {
            const float wt = rest.weights[v * 4 + k];
            const std::uint16_t j = rest.joints[v * 4 + k];
            if (wt == 0.0f || j >= joints) continue;
            const schema::Vec4 a = bones[j].transform({rp.x, rp.y, rp.z, 1}), b = bones[j].transform({rn.x, rn.y, rn.z, 0});
            p = {p.x + a.x * wt, p.y + a.y * wt, p.z + a.z * wt, 0};
            n = {n.x + b.x * wt, n.y + b.y * wt, n.z + b.z * wt, 0};
            total += wt;
        }
        if (total <= 0.0f) { out.positions[v] = rp; out.normals[v] = rn; continue; }
        out.positions[v] = {p.x / total, p.y / total, p.z / total};
        const float l = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
        out.normals[v] = l > 0.0f ? schema::Vec3{n.x / l, n.y / l, n.z / l} : rn;
    }
    if (rest_changed || out.indices.size() != rest.indices.size()) { out.indices = rest.indices; out.colors = rest.colors; out.uvs = rest.uvs; }
    shape_mesh_areas(out);
    out.version = next_sample_version();
    return true;
}

// the meshes and point caches of the frame: each sample property's word and each literal's handle take entry k + 1 (manual 49, "Samplers")
void apply_samples(const ecs::World& w, ecs::Entity e, Instance& in, const scene::Mat4& m, std::uint64_t update, bool waits) {
    const PlanEntry& pe = *in.entry;
    const graph::Program& p = *pe.plan.program;
    const BoundGraph& b = *pe.bound;
    in.samples.clear();
    in.sample_words.clear();
    const auto entry = [&](std::uint64_t asset, bool skinned) -> W {
        if (asset == 0) return 0;
        for (std::size_t k = 0; k < in.samples.size(); ++k) if (in.samples[k].asset == asset && in.samples[k].skinned == skinned) return static_cast<W>(k + 1);
        in.samples.push_back(SampleEntry{asset, skinned, false, sample_mesh(asset, waits)});
        return static_cast<W>(in.samples.size());
    };
    const auto* pg = w.get_read<ParticleGraph>(e);
    std::vector<W> property_handle(p.properties.properties.size(), 0);
    for (std::size_t k = 0; k < p.properties.properties.size(); ++k) {
        const graph::PropertySlot& ps = p.properties.properties[k];
        if (!sample_type(graph::property_port_type(ps.type))) continue;
        const schema::StringId id = schema::intern(ps.id);
        std::uint64_t asset = 0;
        if (pg != nullptr)
            for (const ParticleGraphOverride& o : pg->overrides)
                if (o.property == id) asset = ps.type == graph::PropertyType::Mesh ? o.mesh.id : o.point_cache.id;
        if (asset == 0)
            if (const graph::Property* prop = b.graph.find_property(ps.id)) asset = graph_reference_id(b, prop->value.asset);
        property_handle[k] = entry(asset, pe.skinned_properties.count(static_cast<std::uint32_t>(k)) != 0);
        const std::size_t word = ps.slot * 4u + ps.lane;
        if (ps.width > 0 && word < in.props.size()) {
            in.props[word] = property_handle[k];
            if (property_handle[k] != 0) in.sample_words.emplace_back(static_cast<W>(word), property_handle[k] - 1);
        }
    }
    in.asset_handles.assign(p.assets.size(), 0);
    for (std::size_t a = 0; a < p.assets.size(); ++a) {
        const bool sample = a < p.asset_types.size() && sample_type(p.asset_types[a]);
        // a texture's word is 0 until the renderer writes its index: one the renderer has not (unresolved, unbound) reads none
        in.asset_handles[a] = sample ? entry(a < b.asset_ids.size() ? b.asset_ids[a] : 0, pe.skinned_assets.count(static_cast<std::uint32_t>(a)) != 0) : 0u;
    }
    // the frame values that carry a handle into the particle sections
    for (const graph::FrameValue& fv : p.properties.frame_values) {
        if (fv.reg >= p.frame.ops.size()) continue;
        const graph::Op& op = p.frame.ops[fv.reg];
        W h = 0;
        if (op.code == graph::Opcode::AssetHandle && op.imm < in.asset_handles.size() && op.imm < p.asset_types.size() && sample_type(p.asset_types[op.imm])) h = in.asset_handles[op.imm];
        if (op.code == graph::Opcode::LoadProperty && op.imm < property_handle.size()) h = property_handle[op.imm];
        if (h != 0) in.sample_words.emplace_back(fv.slot * 4u + fv.lane, h - 1);
    }
    in.sample_meshes.assign(in.samples.size(), nullptr);
    for (std::size_t k = 0; k < in.samples.size(); ++k) {
        SampleEntry& s = in.samples[k];
        in.sample_meshes[k] = s.mesh.get();
        if (!s.skinned || s.mesh == nullptr) continue;
        // once per System update, whatever its slices
        Instance::Pose& pose = in.poses[s.asset];
        if (pose.update != update) {
            const bool rest_changed = pose.rest_version != s.mesh->version;
            pose.posed = pose_mesh(w, e, m, s.asset, *s.mesh, rest_changed, pose.mesh);
            pose.rest_version = s.mesh->version;
            pose.update = update;
            pose.packed = nullptr;
        }
        s.posed = pose.posed;
        if (s.posed) in.sample_meshes[k] = &pose.mesh;
    }
}

// the GPU form's sets of the frame's entries: a mesh asset's own, a pose packed for the frame
std::vector<GraphSampleSet> sample_sets(ecs::Entity e, Instance& in) {
    std::vector<GraphSampleSet> out;
    for (const SampleEntry& s : in.samples) {
        GraphSampleSet set;
        set.key = s.asset;
        if (s.posed) {
            Instance::Pose& pose = in.poses.at(s.asset);
            set.key = hash32(static_cast<std::uint32_t>(e.id()), static_cast<std::uint32_t>(e.id() >> 32)) ^ (s.asset * 0x9e3779b97f4a7c15ull);
            set.version = pose.mesh.version;
            set.per_frame = true;
            if (pose.packed == nullptr) pose.packed = std::make_shared<const std::vector<float>>(pack_sample_set(pose.mesh));
            set.data = pose.packed;
        } else if (s.mesh != nullptr) {
            set.version = s.mesh->version;
            set.data = std::shared_ptr<const std::vector<float>>(s.mesh, &s.mesh->packed);
        }
        out.push_back(std::move(set));
    }
    return out;
}

// the world box of a GPU form system: its Initialize's bounds through the effect's matrix
void system_box(const PlanEntry& pe, const graph::GraphState& st, std::size_t i, const scene::Mat4& m, schema::Vec3& lo, schema::Vec3& hi) {
    const graph::SystemProgram& sp = pe.plan.program->systems[i];
    const double c[3] = {input(pe, st, sp.inputs, 0, 0), input(pe, st, sp.inputs, 0, 1), input(pe, st, sp.inputs, 0, 2)};
    const double h[3] = {std::fabs(input(pe, st, sp.inputs, 1, 0)) * 0.5, std::fabs(input(pe, st, sp.inputs, 1, 1)) * 0.5, std::fabs(input(pe, st, sp.inputs, 1, 2)) * 0.5};
    lo = {1e30f, 1e30f, 1e30f};
    hi = {-1e30f, -1e30f, -1e30f};
    for (int k = 0; k < 8; ++k) {
        schema::Vec3 p{static_cast<float>(c[0] + ((k & 1) != 0 ? h[0] : -h[0])), static_cast<float>(c[1] + ((k & 2) != 0 ? h[1] : -h[1])), static_cast<float>(c[2] + ((k & 4) != 0 ? h[2] : -h[2]))};
        if (sp.space != graph::Space::World) p = m.transform_point(p);
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
}

// the frame's events and spawners: per system the spawns, and the output events
void run_spawners(Ctx& cx, ecs::Entity e, Instance& in, double dt) {
    const PlanEntry& pe = *in.entry;
    const graph::Program& p = *pe.plan.program;
    const graph::Graph& g = pe.bound->graph;
    for (auto& v : in.frame_spawns) v.clear();
    const std::map<std::string, std::size_t>& spawner_of = pe.spawner_of;
    const std::map<std::string, std::size_t>& system_of = pe.system_of;
    const double scale = static_cast<double>(in.lod_rate);
    auto deliver = [&](const std::string& target, const std::string& from, std::uint32_t count, const std::vector<GraphEventAttribute>& attrs, const Spawn* spawn) {
        if (const auto s = spawner_of.find(target); s != spawner_of.end()) {
            const graph::SpawnProgram& t = p.spawners[s->second];
            if (count == 0 || t.kind != "Spawn") return;
            if (std::find(t.stops.begin(), t.stops.end(), from) != t.stops.end()) in.spawners[s->second].phase = Spawner::Phase::Idle;
            else if (std::find(t.starts.begin(), t.starts.end(), from) != t.starts.end()) start_spawner(in, pe, s->second, attrs);
            return;
        }
        if (const auto i = system_of.find(target); i != system_of.end()) {
            if (count == 0) return;
            Spawn sp = spawn != nullptr ? *spawn : Spawn{};
            sp.count = count;
            if (spawn == nullptr) sp.attributes = attrs;
            in.frame_spawns[i->second].push_back(std::move(sp));
            return;
        }
        const graph::Node* n = g.find_node(target);
        if (n != nullptr && n->kind == "OutputEvent" && count > 0) cx.rt.output_events.push_back(GraphOutputEvent{e, n->setting("name", "OnReceived"), count, attrs});
    };
    // the CPU events of the frame, in the order they came: Event contexts of the name, and the implicit start and stop of Spawn contexts
    std::vector<Pending> events = std::move(in.events);
    in.events.clear();
    for (const Pending& ev : events) {
        for (std::size_t k = 0; k < p.spawners.size(); ++k) {
            const graph::SpawnProgram& sp = p.spawners[k];
            if (sp.kind == "Event" && setting_text(sp.settings, "name", "OnPlay") == ev.name) {
                std::uint32_t count = 1;
                for (const GraphEventAttribute& a : ev.attributes) if (a.name == "spawnCount" && !a.value.empty()) count = count_of(a.value[0]);
                for (const std::string& t : sp.targets) deliver(t, sp.node, spawner_of.contains(t) ? 1u : count, ev.attributes, nullptr);
            }
            if (sp.kind != "Spawn") continue;
            if (ev.name == "OnPlay" && sp.starts.empty()) start_spawner(in, pe, k, ev.attributes);
            if (ev.name == "OnStop" && sp.stops.empty()) in.spawners[k].phase = Spawner::Phase::Idle;
        }
    }
    // the Spawn contexts advance in order: loops, delays and their blocks
    for (std::size_t k = 0; k < p.spawners.size(); ++k) {
        const graph::SpawnProgram& prog = p.spawners[k];
        if (prog.kind != "Spawn") continue;
        Spawner& sp = in.spawners[k];
        for (std::size_t b = 0; b < prog.blocks.size(); ++b)
            if (prog.blocks[b].kind == "SpawnOverDistance" && sp.phase == Spawner::Phase::Idle) sp.has_last = false;
        double left = dt;
        for (int guard = 0; left > 0 && sp.phase != Spawner::Phase::Idle && guard < 1024; ++guard) {
            bool next_loop = false;
            if (sp.phase == Spawner::Phase::Before) {
                const double take = std::min(left, sp.before - sp.t);
                sp.t += take;
                left -= take;
                if (sp.t >= sp.before) { sp.phase = Spawner::Phase::Loop; sp.t = 0; }
            } else if (sp.phase == Spawner::Phase::Loop) {
                const double take = sp.infinite ? left : std::min(left, sp.length - sp.t);
                spawn_blocks(in, pe, k, sp.t, take, scale, dt);
                sp.t += take;
                left -= take;
                if (!sp.infinite && sp.t >= sp.length) {
                    sp.t = 0;
                    if (sp.after > 0) sp.phase = Spawner::Phase::After;
                    else next_loop = true;
                }
            } else {
                const double take = std::min(left, sp.after - sp.t);
                sp.t += take;
                left -= take;
                next_loop = sp.t >= sp.after;
            }
            if (!next_loop) continue;
            ++sp.loop;
            if (sp.loops != kInfiniteLoops && sp.loop >= sp.loops) { sp.phase = Spawner::Phase::Idle; break; }
            begin_loop(in, pe, k);
            sp.phase = Spawner::Phase::Loop;
        }
        for (std::size_t b = 0; b < prog.blocks.size(); ++b) {
            if (prog.blocks[b].kind != "SpawnOverDistance") continue;
            sp.last = {static_cast<float>(input(pe, in.state, prog.blocks[b].inputs, 0, 0)), static_cast<float>(input(pe, in.state, prog.blocks[b].inputs, 0, 1)), static_cast<float>(input(pe, in.state, prog.blocks[b].inputs, 0, 2))};
            sp.has_last = true;
        }
        if (!(sp.carry == sp.carry)) sp.carry = 0;
        const double whole = std::floor(sp.carry);
        sp.carry -= whole;
        const std::uint32_t count = count_of(whole);
        if (count == 0) continue;
        const Spawn made = spawn_event(in, pe, k, count);
        for (const std::string& t : prog.targets) deliver(t, prog.node, count, made.attributes, &made);
    }
}

// a system's spawns of the frame as the CPU form's requests (source words per its layout), capped by `room`
void cpu_requests(Instance& in, std::size_t i, std::uint32_t room, std::uint32_t& dropped) {
    const PlanEntry& pe = *in.entry;
    const graph::RunPlan::System& ps = pe.plan.systems[i];
    const graph::Graph& g = pe.bound->graph;
    std::vector<W>& words = in.request_words[i];
    std::vector<graph::SpawnRequest>& reqs = in.requests[i];
    words.clear();
    reqs.clear();
    std::vector<std::pair<std::uint32_t, std::size_t>> made;
    for (const Spawn& s : in.frame_spawns[i]) {
        std::uint32_t n = scaled(in.runs[i], s.count, ps.spawn_scale);
        const std::uint32_t take = std::min(n, room);
        dropped += n - take;
        room -= take;
        n = take;
        const std::size_t at = words.size();
        words.resize(at + ps.source.words, 0u);
        for (std::size_t a = 0; a < ps.source.names.size(); ++a) {
            const std::string& name = ps.source.names[a];
            const std::vector<W>* src = nullptr;
            std::vector<W> tmp;
            for (const auto& [attr, w] : s.words) if (attr == name) src = &w;
            if (src == nullptr)
                for (const GraphEventAttribute& ea : s.attributes) if (ea.name == name) { tmp = attribute_words(g, ea); src = &tmp; }
            if (src == nullptr) continue;
            for (std::uint32_t c = 0; c < ps.source.widths[a] && c < src->size(); ++c) words[at + ps.source.offsets[a] + c] = (*src)[c];
        }
        made.emplace_back(n, at);
    }
    for (const auto& [n, at] : made) reqs.push_back(graph::SpawnRequest{n, std::span<const W>(words.data() + at, ps.source.words)});
}

}  // namespace

bool GraphRuntime::queue_event(ecs::Entity e, std::string name, std::vector<GraphEventAttribute> attributes) {
    if (name == "OnPlay" || name == "OnStop") return false;
    Instance& in = impl->instances[e.id()];
    if (in.events.size() >= kMaxQueuedEvents) { ++in.dropped_events; return false; }
    in.events.push_back(Pending{std::move(name), std::move(attributes)});
    return true;
}

void GraphRuntime::present_play(System& sys, ecs::Entity e, System::Start how) {
    ecs::World& w = sys.world();
    if (!w.has<ParticleGraph>(e) || how == System::Start::Keep) return;
    if (!w.has<ParticleGraphState>(e) && sys.may_add()) (void)w.add(e, ecs::type_id<ParticleGraphState>());
    Instance& in = impl->instances[e.id()];
    if (how == System::Start::IfIdle) { if (!in.playing) restart(sys, w, e, in); return; }
    if (how == System::Start::Resume || (how == System::Start::Unchanged && in.paused)) {
        in.paused = false;
        if (auto* st = w.get<ParticleGraphState>(e)) st->paused = false;
        return;
    }
    // Play always recovers an effect that spawns nothing any more, as an emitter's Play restarts one that stopped emitting
    const bool spawning = in.entry == nullptr || std::any_of(in.spawners.begin(), in.spawners.end(), [](const Spawner& sp) { return sp.phase != Spawner::Phase::Idle; });
    if (how == System::Start::Restart || !in.playing || !spawning) restart(sys, w, e, in);
}

void GraphRuntime::present_stop(System& sys, ecs::Entity e, bool clear) {
    ecs::World& w = sys.world();
    const auto it = impl->instances.find(e.id());
    if (it == impl->instances.end()) return;
    Instance& in = it->second;
    in.playing = false;
    in.events.push_back(Pending{"OnStop", {}});
    if (clear && in.entry != nullptr) reset_instance(in);
    if (auto* st = w.get<ParticleGraphState>(e)) st->playing = false;
}

void GraphRuntime::clear(ecs::Entity e) {
    const auto it = impl->instances.find(e.id());
    if (it != impl->instances.end() && it->second.entry != nullptr) reset_instance(it->second);
}

void GraphRuntime::present_pause(System& sys, ecs::Entity e) {
    ecs::World& w = sys.world();
    if (!w.has<ParticleGraph>(e)) return;
    impl->instances[e.id()].paused = true;
    if (auto* st = w.get<ParticleGraphState>(e)) st->paused = true;
}

void GraphRuntime::prepare(System& sys, const GraphFrameInput& fin, Stats& stats) {
    ecs::World& w = sys.world();
    draws.clear();
    output_events.clear();
    candidates.clear();
    if (impl->query == nullptr) impl->query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<ParticleGraph>()}, {}, {}, {}, false});
    std::vector<ecs::Entity>& es = impl->entities;
    es.clear();
    for (ecs::ChunkView& v : impl->query->chunks())
        for (std::uint32_t r = 0; r < v.count; ++r) if (v.enabled(r)) es.push_back(v.entities()[r]);
    std::sort(es.begin(), es.end(), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); });
    // instances of entities that are gone or disabled go
    std::erase_if(impl->instances, [&](const auto& kv) { return !std::binary_search(es.begin(), es.end(), ecs::Entity::from_id(kv.first), [](ecs::Entity a, ecs::Entity b) { return a.id() < b.id(); }); });
    const Budget& budget = sys.budget();
    for (const ecs::Entity e : es) {
        if (!w.has<ParticleGraphState>(e)) {
            if (!fin.may_add) continue;
            (void)w.add(e, ecs::type_id<ParticleGraphState>());
        }
        const ParticleGraph& pg = *w.get_read<ParticleGraph>(e);
        Instance& in = impl->instances[e.id()];
        ParticleGraphState& st = *w.get<ParticleGraphState>(e);
        std::shared_ptr<const BoundGraph> b = bound_graph(pg.asset.id);
        if (b != nullptr && !b->ok) b = nullptr;
        // a graph without a stop count starts here, on awake or by its playing flag; the others start in strict code
        const auto* ps = w.get_read<ParticleStop>(e);
        const bool counted = ps != nullptr && ps->counted;
        if (!counted && !in.playing && !st.finished && (pg.playing || (pg.play_on_awake && in.plays == 0))) restart(sys, w, e, in);
        if (b == nullptr) { in.entry = nullptr; continue; }
        const bool replans = in.entry == nullptr || in.entry->bound != b || in.row != budget.row || in.asset != pg.asset.id;
        // in a world without ticks a new plan waits while what the graph names is read, a playing one goes on as it was
        const bool waits = replans && !sys.deferred() && asset_expected(pg.asset.id);
        if (waits && (in.entry == nullptr || in.asset != pg.asset.id)) { in.entry = nullptr; continue; }
        if (replans && !waits) {
            // a new plan (a budget row, a rebound graph, another asset): new rings, and a playing effect starts its spawners as Play would
            const bool replan = in.entry != nullptr && in.playing;
            in.row = budget.row;
            in.asset = pg.asset.id;
            in.entry = plan_for(*impl, pg.asset.id, b, budget.row);
            if (in.entry == nullptr) continue;
            reset_instance(in);
            in.previous = world_matrix(w, e);
            if (replan && std::none_of(in.events.begin(), in.events.end(), [](const Pending& p) { return p.name == "OnPlay"; })) in.events.insert(in.events.begin(), Pending{"OnPlay", {}});
        }
        // an effect holds what its graph and its overrides name, played or not, so the bindings live exactly as long as effects name them
        in.held.clear();
        for (const std::uint64_t a : in.entry->sample_assets) if (std::shared_ptr<const ShapeMesh> s = shape_mesh(a)) in.held.push_back(std::move(s));
        for (const ParticleGraphOverride& o : pg.overrides)
            for (const std::uint64_t a : {o.mesh.id, o.point_cache.id})
                if (a != 0) if (std::shared_ptr<const ShapeMesh> s = shape_mesh(a)) in.held.push_back(std::move(s));
        const scene::Mat4 m = world_matrix(w, e);
        const schema::Vec3 at{m.m[12], m.m[13], m.m[14]};
        in.distance = fin.has_camera ? length(at - fin.camera) : 0.0f;
        in.culled = false;
        in.lod_rate = 1;
        if (const auto* lod = w.get_read<ParticleLod>(e); lod != nullptr && fin.has_camera) {
            const float d = in.distance / std::max(0.0001f, budget.lod_bias);
            if (lod->cull_distance > 0 && d > lod->cull_distance) { in.culled = true; ++stats.culled; }
            in.lod_rate = d > lod->distance_2 ? lod->rate_2 : d > lod->distance_1 ? lod->rate_1 : 1.0f;
        }
        std::uint32_t systems = 0, cpu = 0;
        for (std::size_t i = 0; i < in.entry->plan.systems.size(); ++i) {
            if (!in.entry->plan.systems[i].enabled) continue;
            ++systems;
            if (i >= in.runs.size() || !in.runs[i].gpu) ++cpu;
        }
        candidates.push_back(GraphCandidate{e, in.distance, systems, !in.culled, cpu});
    }
    // plans no effect plays any more (a replaced binding, a left row) go with their bound graphs
    std::erase_if(impl->plans, [](const auto& kv) { return kv.second.use_count() == 1 && (kv.second->ok || kv.second->bound != bound_graph(kv.first.first)); });
}

namespace {

// one frame of one effect: spawners, the CPU form's step, the GPU form's updates, the readouts
void advance(Ctx& cx, ecs::Entity e, Instance& in, float dt, bool draw, float motion_dt, std::uint32_t cpu_share, std::uint32_t& cpu_room, std::uint32_t& gpu_slots) {
    // an effect that did not run in the last update (culled, cut) starts its GPU rings anew: the renderer let them go
    const bool gap = in.last_update + 1 < cx.in.update;
    in.last_update = cx.in.update;
    ecs::World& w = cx.sys.world();
    const PlanEntry& pe = *in.entry;
    const graph::Program& p = *pe.plan.program;
    const Budget& budget = cx.sys.budget();
    ParticleGraphState& st = *w.get<ParticleGraphState>(e);
    const std::size_t n = pe.plan.systems.size();
    const scene::Mat4 m = world_matrix(w, e);
    // Decide every system's target form and unify linked pairs before resetting any system.
    std::uint32_t pending_slots = gpu_slots;
    std::vector<std::uint8_t> target_gpu(n, 0);
    std::vector<std::uint8_t> decided_now(n, 0);
    for (std::size_t i = 0; i < n; ++i) {
        const graph::RunPlan::System& ps = pe.plan.systems[i];
        const SystemRun& run = in.runs[i];
        const bool can = ps.enabled && pe.gpu[i] != nullptr && cx.in.gpu_available && budget.gpu_path;
        const bool untouched = run.serial == 0 && (i >= in.state.systems.size() || (in.state.systems[i].stats.alive == 0 && in.state.systems[i].serial == 0));
        const bool can_promote = !run.gpu && !run.decided_gpu && cx.in.gpu_available && untouched;
        if (run.decided && (!run.gpu || can) && !can_promote) {
            target_gpu[i] = run.gpu ? 1u : 0u;
            if (run.gpu) pending_slots += ps.capacity;
            continue;
        }
        const std::string& path = pe.paths[i];
        const bool want = path == "gpu" || (path == "auto" && (pe.group_capacity[i] >= budget.gpu_threshold || pe.needs_gpu[i] != 0));
        const bool gpu = want && can && pending_slots + ps.capacity <= budget.max_gpu_particles;
        if (gpu) pending_slots += ps.capacity;
        target_gpu[i] = gpu ? 1u : 0u;
        decided_now[i] = 1u;
    }
    // Every connected pair must use the same form throughout its simulation.
    bool changed = true;
    while (changed) {
        changed = false;
        for (std::size_t i = 0; i < n; ++i) for (const auto& event : p.systems[i].events) {
            if (event.child >= n || !pe.plan.systems[event.child].enabled || target_gpu[i] == target_gpu[event.child]) continue;
            const auto k = target_gpu[i] != 0 ? i : static_cast<std::size_t>(event.child);
            pending_slots -= pe.plan.systems[k].capacity;
            target_gpu[k] = 0;
            decided_now[k] = 1u;
            changed = true;
        }
    }
    gpu_slots = pending_slots;
    bool gpu_gap = false;
    bool form_changed = false;
    for (std::size_t i = 0; i < n; ++i) {
        SystemRun& run = in.runs[i];
        const bool gpu = target_gpu[i] != 0;
        const bool was_decided = run.decided;
        const bool was_gpu = run.gpu;
        const bool was_final = run.decided_gpu;
        if (was_decided && gpu != was_gpu) {
            graph::reset_system(pe.plan, in.state, i);
            run = SystemRun{};
            form_changed = true;
        }
        if (!was_decided || decided_now[i]) {
            run.gpu = gpu;
            run.decided = true;
            run.decided_gpu = was_final || cx.in.gpu_available || cx.in.simulated || (was_decided && was_gpu && !gpu);
        } else {
            gpu_gap = gpu_gap || (gap && run.gpu);
        }
        in.skip[i] = run.gpu ? 1u : 0u;
    }
    if (form_changed || gpu_gap) {
        ++in.generation;
        if (gpu_gap) for (SystemRun& run : in.runs) if (run.gpu) { run.spawns.clear(); run.serial = 0; }
    }
    std::vector<GraphTextureWord> textures;
    apply_overrides(w, e, in, textures);
    apply_samples(w, e, in, m, cx.in.update, !cx.sys.deferred());
    graph::StepInput sin;
    sin.dt = dt;
    sin.seed = in.seed;
    std::memcpy(sin.local_to_world.data(), m.m, sizeof m.m);
    const scene::Mat4 inv = m.inverse();
    std::memcpy(sin.world_to_local.data(), inv.m, sizeof inv.m);
    sin.camera[0] = cx.in.camera.x; sin.camera[1] = cx.in.camera.y; sin.camera[2] = cx.in.camera.z;
    if (cx.in.wind != nullptr) sin.wind = *cx.in.wind;
    if (cx.in.wind_ground != nullptr) sin.wind_exposure = cx.in.wind_ground->at(static_cast<double>(m.m[12]), static_cast<double>(m.m[14]));
    sin.properties = in.props;
    if (in.own_tables) { sin.tables = in.tables; sin.table_offsets = pe.table_offsets; }
    sin.world = cx.in.collider;
    sin.asset_handles = in.asset_handles;
    sin.mesh = [](const void* user, std::uint32_t handle) -> const ShapeMesh* {
        const auto& meshes = *static_cast<const std::vector<const ShapeMesh*>*>(user);
        return handle >= 1 && handle <= meshes.size() ? meshes[handle - 1] : nullptr;
    };
    sin.mesh_user = &in.sample_meshes;
    sin.skip = in.skip;
    sin.records = draw;
    sin.view_sort = true;
    (void)graph::evaluate_frame(pe.plan, in.state, sin, in.state.elapsed + static_cast<double>(dt));
    run_spawners(cx, e, in, static_cast<double>(dt));
    // the CPU form
    std::uint32_t room = std::min(cpu_share, cpu_room);
    bool any_cpu = false;
    for (std::size_t i = 0; i < n; ++i) {
        in.requests[i].clear();
        if (in.runs[i].gpu || !pe.plan.systems[i].enabled) continue;
        any_cpu = true;
        std::uint32_t dropped = 0;
        cpu_requests(in, i, room, dropped);
        for (const graph::SpawnRequest& r : in.requests[i]) {
            room -= std::min(room, r.count);
            cpu_room -= std::min(cpu_room, r.count);
        }
        if (dropped > 0) ++cx.stats.budget_limited;
    }
    sin.spawns = in.requests;
    if (any_cpu || in.state.systems.empty()) graph::step(pe.plan, in.state, sin);
    else { in.state.elapsed += static_cast<double>(dt); ++in.state.frames; }
    // the GPU form: rings by serial, the spawn events, the update the renderer simulates
    st.systems.resize(n);
    st.bounds_min = {1e30f, 1e30f, 1e30f};
    st.bounds_max = {-1e30f, -1e30f, -1e30f};
    auto grow = [&](const schema::Vec3& lo, const schema::Vec3& hi) {
        st.bounds_min = {std::min(st.bounds_min.x, lo.x), std::min(st.bounds_min.y, lo.y), std::min(st.bounds_min.z, lo.z)};
        st.bounds_max = {std::max(st.bounds_max.x, hi.x), std::max(st.bounds_max.y, hi.y), std::max(st.bounds_max.z, hi.z)};
    };
    std::vector<GraphSampleSet> sets;
    bool sets_made = false;
    for (std::size_t i = 0; i < n; ++i) {
        const graph::RunPlan::System& ps = pe.plan.systems[i];
        SystemRun& run = in.runs[i];
        ParticleGraphSystem& out = st.systems[i];
        out.capacity = ps.capacity;
        out.enabled = ps.enabled;
        if (!out.on_gpu || gap) { out.alive = 0; out.dropped = 0; }
        out.on_gpu = run.gpu;
        if (!run.gpu) {
            const graph::GraphState::System& s = in.state.systems[i];
            out.alive = s.stats.alive;
            out.spawned = s.stats.spawned;
            out.dropped = s.stats.dropped;
            cx.stats.graph_events += s.stats.events;
            cx.stats.graph_events_dropped += s.stats.events_dropped;
            // the Initialize's box too, so an effect whose particles have not reached the view yet is not culled at its origin
            if (ps.enabled) {
                schema::Vec3 lo, hi;
                system_box(pe, in.state, i, m, lo, hi);
                grow(lo, hi);
            }
            for (std::size_t o = 0; o < s.outputs.size(); ++o) {
                const graph::OutputRecords& rec = s.outputs[o];
                if (rec.records.empty()) continue;
                grow({rec.lo[0], rec.lo[1], rec.lo[2]}, {rec.hi[0], rec.hi[1], rec.hi[2]});
                if (draw) cx.rt.draws.push_back(GraphCpuDraw{e, static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(o), &rec, p.systems[i].outputs[o].alignment, m, output_draw(pe, in.state, in.property_textures, i, o, motion_dt, in.previous, cx.in.update)});
            }
            continue;
        }
        // the GPU ring: a spawn takes only slots whose particles are dead for sure
        std::uint32_t want = 0;
        std::vector<graph::SourceEvent> events;
        const graph::GpuProgram& gp = *pe.gpu[i];
        for (const Spawn& sp : in.frame_spawns[i]) {
            const std::uint32_t k = scaled(run, sp.count, ps.spawn_scale);
            if (k == 0) continue;
            if (!p.systems[i].source_attributes.empty()) {
                graph::SourceEvent ev;
                ev.first = want;
                ev.count = k;
                ev.values.assign(p.systems[i].source_attributes.size() * 4u, 0.0f);
                for (std::size_t a = 0; a < p.systems[i].source_attributes.size(); ++a) {
                    const std::string& name = p.systems[i].source_attributes[a];
                    std::vector<W> words;
                    for (const auto& [attr, wv] : sp.words) if (attr == name) words = wv;
                    if (words.empty()) for (const GraphEventAttribute& ea : sp.attributes) if (ea.name == name) words = attribute_words(pe.bound->graph, ea);
                    for (std::size_t c = 0; c < words.size() && c < 4; ++c) ev.values[a * 4 + c] = std::bit_cast<float>(words[c]);
                }
                events.push_back(std::move(ev));
            }
            want += k;
        }
        const std::uint32_t oldest = run.spawns.empty() ? run.serial : run.spawns.front().first;
        std::size_t gone = 0;
        while (gone < run.spawns.size() && in.state.elapsed >= run.spawns[gone].until) ++gone;
        run.spawns.erase(run.spawns.begin(), run.spawns.begin() + static_cast<std::ptrdiff_t>(gone));
        std::uint32_t held = 0;
        for (const RingSpawn& r : run.spawns) held += r.count;
        const std::uint32_t spawn = std::min(want, ps.strips ? ps.capacity : ps.capacity > held ? ps.capacity - held : 0u);
        if (spawn < want) {
            out.dropped = want - spawn;
            std::erase_if(events, [&](const graph::SourceEvent& ev) { return ev.first >= spawn; });
            for (graph::SourceEvent& ev : events) ev.count = std::min(ev.count, spawn - ev.first);
        } else if (!ps.event_fed) {
            out.dropped = 0;
        }
        if (spawn > 0) run.spawns.push_back(RingSpawn{ps.immortal ? std::numeric_limits<double>::infinity() : in.state.elapsed + ps.max_lifetime, run.serial, spawn});
        if (ps.strips && held + spawn > ps.capacity) {
            auto excess = held + spawn - ps.capacity;
            for (auto& old : run.spawns) {
                const auto removed = std::min(excess, old.count);
                old.count -= removed;
                old.first += removed;
                excess -= removed;
                if (!excess) break;
            }
            std::erase_if(run.spawns, [](const auto& old) { return !old.count; });
        }
        GraphGpuUpdate u;
        u.entity = e;
        u.system = static_cast<std::uint32_t>(i);
        u.program = pe.gpu[i];
        u.event_level = ps.event_level;
        u.first_serial = run.serial;
        u.spawn = spawn;
        run.serial += spawn;
        u.live = std::min({ps.capacity, run.serial - oldest, run.serial});
        u.live_first = run.serial - u.live;
        if (ps.event_fed || ps.strips) { u.live_first = 0; u.live = ps.capacity; }
        u.dt = dt;
        u.total = static_cast<float>(in.state.elapsed);
        u.seed = hash32(in.seed, static_cast<std::uint32_t>(i));
        u.local_to_world = m;
        u.props.resize(static_cast<std::size_t>(gp.property_slots) * 4u, 0.0f);
        for (std::size_t k = 0; k < u.props.size() && k < in.state.properties.size(); ++k) u.props[k] = std::bit_cast<float>(in.state.properties[k]);
        for (const auto& event : p.systems[i].events) {
            const W per = event.count_reg == graph::kNoRegister ? 1u : graph::frame_word(pe.plan, in.state, event.count_reg, 0);
            u.props.insert(u.props.end(), {std::bit_cast<float>(per), 0.0f, 0.0f, 0.0f});
        }
        if (in.own_tables) u.tables = in.tables;
        if (!events.empty()) u.sources = graph::gpu_sources(gp, events);
        u.update = cx.in.update;
        u.generation = in.generation;
        u.shifted = run.shifted;
        u.shift = run.shift;
        run.shifted = false;
        run.shift = scene::Mat4{};
        system_box(pe, in.state, i, m, u.bounds_min, u.bounds_max);
        u.draw = draw;
        u.textures = textures;
        if (gp.samples && !in.sample_words.empty()) {
            if (!sets_made) { sets = sample_sets(e, in); sets_made = true; }
            u.sample_sets = sets;
            u.samples = in.sample_words;
        }
        for (std::size_t o = 0; o < pe.plan.systems[i].outputs.size(); ++o) u.outputs.push_back(output_draw(pe, in.state, in.property_textures, i, o, motion_dt, in.previous, cx.in.update));
        grow(u.bounds_min, u.bounds_max);
        if (!ps.event_fed) out.alive = std::min(ps.capacity, held + spawn);
        out.spawned = spawn;
        run.live = u.live;
        cx.sys.submit_graph_update(std::move(u));
        if (draw) ++cx.stats.graph_gpu_systems;
    }
    if (st.bounds_min.x > st.bounds_max.x) {
        const schema::Vec3 at{m.m[12], m.m[13], m.m[14]};
        st.bounds_min = st.bounds_max = at;
    }
    in.elapsed = in.state.elapsed;
    st.elapsed = in.elapsed;
    if (draw) in.previous = m;
    // an effect without a stop count ends by itself after its bound; one with a count ends by its stop action
    const auto* stop = w.get_read<ParticleStop>(e);
    const bool counted = stop != nullptr && stop->counted;
    if (!counted && in.playing && p.stop_finite && in.elapsed > p.stop_bound) {
        in.playing = false;
        st.playing = false;
        st.finished = true;
    }
    for (const ParticleGraphSystem& s : st.systems) {
        cx.stats.graph_spawned += s.spawned;
        if (draw) {
            cx.stats.graph_particles += s.alive;
            if (s.on_gpu) cx.stats.graph_gpu_particles += s.alive;
            else cx.rt.cpu_alive += s.alive;
        }
    }
    if (draw) cx.stats.graph_systems += static_cast<std::uint32_t>(n);
}

}  // namespace

void GraphRuntime::simulate(System& sys, const GraphFrameInput& fin, std::uint32_t cpu_share, std::uint32_t cpu_room, std::uint32_t& gpu_slots, Stats& stats) {
    JAGE_PROFILE_ZONE("vfx.graph-effects", "vfx");
    ecs::World& w = sys.world();
    Ctx cx{sys, *this, fin, stats};
    cpu_alive = 0;
    for (const GraphCandidate& c : candidates) {
        const auto it = impl->instances.find(c.entity.id());
        if (it == impl->instances.end() || it->second.entry == nullptr || !w.alive(c.entity)) continue;
        Instance& in = it->second;
        const ParticleGraph& pg = *w.get_read<ParticleGraph>(c.entity);
        ParticleGraphState& st = *w.get<ParticleGraphState>(c.entity);
        ++stats.graph_effects;
        st.lod_rate = in.lod_rate;
        st.culled = !c.simulate;
        const float scaled = pg.use_unscaled_time ? fin.dt_real : fin.dt_real * fin.time_scale;
        float dt = scaled * pg.simulation_speed;
        std::uint32_t alive = 0;
        for (const ParticleGraphSystem& s : st.systems) alive += s.alive;
        const bool run = c.simulate && (in.playing || !in.events.empty() || alive > 0);
        // out of view: Automatic pauses an effect without an end, PauseAndCatchup owes the time
        const bool catchup = in.owed > 0;
        const bool looping = !in.entry->plan.program->stop_finite;
        if (in.paused) { dt = 0; ++stats.paused; }
        else if (!st.visible && pg.culling != ParticleCulling::AlwaysSimulate && (pg.culling != ParticleCulling::Automatic || looping)) {
            if (pg.culling == ParticleCulling::PauseAndCatchup) in.owed += dt;
            dt = 0;
            ++stats.paused;
        } else if (in.owed > 0) {
            dt += std::min(in.owed, 5.0f);
            in.owed = 0;
        }
        stats.graph_events_dropped += std::exchange(in.dropped_events, 0u);
        if (!run) continue;
        // long frames and owed time in slices of the row's max_step, as emitters; records on the last
        const float step_s = std::max(0.001f, sys.budget().max_step);
        const std::uint32_t slices = dt > step_s ? std::min(64u, core::saturate_cast<std::uint32_t>(std::ceil(dt / step_s))) : 1u;
        for (std::uint32_t k = 0; k < slices; ++k) advance(cx, c.entity, in, dt / static_cast<float>(slices), k + 1 == slices, catchup ? 0.0f : dt, cpu_share, cpu_room, gpu_slots);
        ++stats.simulated;
    }
    // meshes and point caches no effect samples any more go (an entity's instance holds what it sampled last)
    (void)release_unused_sample_meshes();
    core::counter("graph-sample-meshes", "vfx", static_cast<std::int64_t>(sample_mesh_count()));
    core::counter("graph-systems", "vfx", stats.graph_systems);
    core::counter("graph-particles", "vfx", stats.graph_particles);
    core::counter("graph-events", "vfx", stats.graph_events);
    core::counter("graph-events-dropped", "vfx", stats.graph_events_dropped);
}

void System::report_graph_events(ecs::Entity e, std::uint32_t system, std::uint32_t live, std::uint32_t events, std::uint32_t dropped) {
    if (!world_.alive(e)) return;
    auto* state = world_.get<ParticleGraphState>(e);
    if (!state || system >= state->systems.size() || !state->systems[system].on_gpu) return;
    auto& child = state->systems[system];
    stats_.graph_particles -= std::min(child.alive, stats_.graph_particles);
    stats_.graph_particles += live;
    stats_.graph_gpu_particles -= std::min(child.alive, stats_.graph_gpu_particles);
    stats_.graph_gpu_particles += live;
    child.alive = live;
    child.dropped = dropped;
    stats_.graph_events += events;
    stats_.graph_events_dropped += dropped;
    core::counter("graph-events", "vfx", stats_.graph_events);
    core::counter("graph-events-dropped", "vfx", stats_.graph_events_dropped);
    core::counter("graph-particles", "vfx", stats_.graph_particles);
}

void GraphRuntime::present_simulate(System& sys, ecs::Entity e, float seconds, bool restart_it) {
    ecs::World& w = sys.world();
    if (!w.has<ParticleGraph>(e)) return;
    if (restart_it) { present_stop(sys, e, true); present_play(sys, e, System::Start::Restart); }
    Instance& in = impl->instances[e.id()];
    const ParticleGraph& pg = *w.get_read<ParticleGraph>(e);
    std::shared_ptr<const BoundGraph> b = bound_graph(pg.asset.id);
    if (b == nullptr || !b->ok || !w.has<ParticleGraphState>(e)) return;
    if (in.entry == nullptr || in.entry->bound != b) {
        in.row = sys.budget().row;
        in.asset = pg.asset.id;
        in.entry = plan_for(*impl, pg.asset.id, b, sys.budget().row);
        if (in.entry == nullptr) return;
        reset_instance(in);
    }
    Stats stats;
    GraphFrameInput fin;
    fin.gpu_available = false;
    fin.simulated = true;
    Ctx cx{sys, *this, fin, stats};
    std::uint32_t slots = 0, room = sys.budget().max_particles;
    const float step_s = std::max(0.001f, sys.budget().max_step);
    fin.update = in.last_update + 1;
    for (float done = 0; done < seconds; done += step_s) { advance(cx, e, in, std::min(step_s, seconds - done), false, 0.0f, room, room, slots); ++fin.update; }
    std::erase_if(draws, [&](const GraphCpuDraw& d) { return d.entity == e; });
}

void GraphRuntime::follow_origin(ecs::World& w, const scene::OriginWatch& o) {
    for (auto& [id, in] : impl->instances) {
        o.map_matrix(in.previous.m);
        if (in.entry == nullptr) continue;
        const PlanEntry& pe = *in.entry;
        const graph::Program& p = *pe.plan.program;
        // the CPU form's arrays and the spawners are the System's own: a restore does not bring them into the new frame
        for (Spawner& sp : in.spawners)
            if (sp.has_last) {
                const schema::Vec3 v = o.map(schema::Vec3{sp.last[0], sp.last[1], sp.last[2]});
                sp.last = {v.x, v.y, v.z};
            }
        for (std::size_t i = 0; i < pe.plan.systems.size() && i < in.runs.size(); ++i) {
            if (p.systems[i].space != graph::Space::World) continue;
            SystemRun& run = in.runs[i];
            if (run.gpu) {
                // the GPU form maps its stored positions and vectors once, before its next update
                if (!run.shifted) run.shift = scene::Mat4{};
                o.map_matrix(run.shift.m);
                run.shifted = true;
                continue;
            }
            if (i >= in.state.systems.size()) continue;
            graph::GraphState::System& s = in.state.systems[i];
            const graph::RunPlan::System& ps = pe.plan.systems[i];
            const graph::Layout& layout = p.systems[i].layout;
            for (std::size_t a = 0; a < layout.attributes.size(); ++a) {
                const graph::AttributeInfo* info = graph::find_standard_attribute(layout.attributes[a].name);
                if (info == nullptr || layout.attributes[a].type.width != 3 || !graph::is_spaced(info->type)) continue;
                const bool point = info->type == graph::PortType::Position;
                W* cx = s.columns[ps.component_base[a]];
                W* cy = s.columns[ps.component_base[a] + 1];
                W* cz = s.columns[ps.component_base[a] + 2];
                for (std::uint32_t slot = 0; slot < ps.capacity; ++slot) {
                    if (s.alive[slot] == 0) continue;
                    const schema::Vec3 v{std::bit_cast<float>(cx[slot]), std::bit_cast<float>(cy[slot]), std::bit_cast<float>(cz[slot])};
                    const schema::Vec3 r = point ? o.map(v) : o.map_direction(v);
                    cx[slot] = std::bit_cast<W>(r.x);
                    cy[slot] = std::bit_cast<W>(r.y);
                    cz[slot] = std::bit_cast<W>(r.z);
                }
            }
        }
    }
    (void)w;
}

const std::vector<GraphCpuDraw>& graph_cpu_draws(const System& sys) noexcept { return sys.graph_runtime().draws; }
const std::vector<GraphOutputEvent>& graph_output_events(const System& sys) noexcept { return sys.graph_runtime().output_events; }

bool send_graph_event(ecs::World& w, ecs::Entity e, std::string_view name, std::span<const GraphEventAttribute> attributes) {
    if (!w.has<ParticleGraph>(e)) return false;
    return system_for(w).graph_runtime().queue_event(e, std::string(name), std::vector<GraphEventAttribute>(attributes.begin(), attributes.end()));
}

}  // namespace jage::vfx
