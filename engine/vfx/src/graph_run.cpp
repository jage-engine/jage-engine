// The CPU form of a VFX graph (manual 49, "The CPU form"): rings, batches of 64 particles on the job system, events, records, sort.
#include "jage/vfx/graph_run.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>

#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/vfx/curves.hpp"
#include "jage/vfx/graph_library.hpp"

namespace jage::vfx::graph {
namespace {

using W = std::uint32_t;
using core::json::Value;
constexpr std::uint32_t kInitTask = 1, kUpdateTask = 0, kOutputTask = 2;

W hash2(W a, W b) noexcept { return jage::vfx::hash32(a, b); }

W words_of(Base b, double v) noexcept {
    switch (b) {
        case Base::Float: return std::bit_cast<W>(static_cast<float>(v));
        case Base::Int: return static_cast<W>(static_cast<std::int32_t>(std::clamp(v, -2147483648.0, 2147483647.0)));
        case Base::Uint: return static_cast<W>(std::clamp(v, 0.0, 4294967295.0));
        case Base::Bool: return v != 0.0 ? 1u : 0u;
    }
    return 0u;
}
Base property_base(PropertyType t) noexcept {
    switch (t) {
        case PropertyType::Int: return Base::Int;
        case PropertyType::Bool: return Base::Bool;
        case PropertyType::Uint: case PropertyType::Texture2D: case PropertyType::Texture3D: case PropertyType::Cubemap: case PropertyType::Mesh: case PropertyType::PointCache: return Base::Uint;
        default: return Base::Float;
    }
}
const Value* setting_of(const core::json::Value& settings, std::string_view key) {
    if (settings.type() != core::json::Type::Object) return nullptr;
    return settings.find(key);
}
std::string setting_text(const core::json::Value& settings, std::string_view key, std::string_view fallback) {
    const Value* v = setting_of(settings, key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(fallback);
}
double setting_number(const core::json::Value& settings, std::string_view key, double fallback) {
    const Value* v = setting_of(settings, key);
    return v != nullptr && v->is_number() ? v->as_double() : fallback;
}
bool setting_bool(const core::json::Value& settings, std::string_view key, bool fallback) {
    const Value* v = setting_of(settings, key);
    return v != nullptr && v->type() == core::json::Type::Bool ? v->as_bool() : fallback;
}
// an output's look: its settings, then the row's overrides of soft, flipbook_blend, shading and max_size_on_screen
void output_look(const OutputProgram& op, const std::vector<TierOverride>& tiers, std::string_view row, RunPlan::Output& o) {
    GraphOutputDraw& d = o.look;
    const std::string blend = setting_text(op.settings, "blend", "alpha");
    d.blend = blend == "additive" ? GraphBlend::Additive : blend == "premultiplied" ? GraphBlend::Premultiplied : blend == "opaque" ? GraphBlend::Opaque : GraphBlend::Alpha;
    d.alignment = op.alignment == "axes" ? GraphAlignment::Axes : op.alignment == "fixed_axis" ? GraphAlignment::FixedAxis : op.alignment == "face_camera_position" ? GraphAlignment::CameraPosition : op.alignment == "along_velocity" ? GraphAlignment::Velocity : GraphAlignment::CameraPlane;
    const auto apply_shading = [&](std::string_view mode) {
        d.six_way = mode == "six_way";
        d.lit = mode == "lit" || d.six_way;
    };
    apply_shading(setting_text(op.settings, "shading", "unlit"));
    d.soft = setting_bool(op.settings, "soft", false);
    d.motion_vectors = setting_bool(op.settings, "motion_vectors", false);
    d.flipbook_blend = setting_bool(op.settings, "flipbook_blend", false);
    d.flipbook_x = static_cast<std::uint32_t>(std::clamp(setting_number(op.settings, "flipbook_x", 1), 1.0, 16777216.0));
    d.flipbook_y = static_cast<std::uint32_t>(std::clamp(setting_number(op.settings, "flipbook_y", 1), 1.0, 16777216.0));
    d.brightness = static_cast<float>(setting_number(op.settings, "brightness", 1));
    d.smoothness = static_cast<float>(setting_number(op.settings, "smoothness", 0.5));
    d.metallic = static_cast<float>(setting_number(op.settings, "metallic", 0));
    d.absorption = static_cast<float>(std::clamp(setting_number(op.settings, "absorption", 0), 0.0, 1.0));
    d.ambient = static_cast<float>(std::clamp(setting_number(op.settings, "ambient", 1), 0.0, 4.0));
    d.sorting_layer = setting_text(op.settings, "sorting_layer", "Default");
    d.sorting_order = static_cast<std::int32_t>(std::clamp(setting_number(op.settings, "sorting_order", 0), -32768.0, 32767.0));
    o.material = setting_text(op.settings, "material", "");
    o.texture = setting_text(op.settings, "texture", "");
    o.normal_map = setting_text(op.settings, "normal_map", "");
    o.positive_lightmap = setting_text(op.settings, "positive_lightmap", "");
    o.negative_lightmap = setting_text(op.settings, "negative_lightmap", "");
    o.mesh = op.kind == "OutputMesh" ? setting_text(op.settings, "mesh", "") : std::string();
    d.mesh_output = op.kind == "OutputMesh";
    for (const TierOverride& t : tiers) {
        if (row.empty() || t.row != row || t.node != op.node) continue;
        d.soft = setting_bool(t.settings, "soft", d.soft);
        d.motion_vectors = setting_bool(t.settings, "motion_vectors", d.motion_vectors);
        d.flipbook_blend = setting_bool(t.settings, "flipbook_blend", d.flipbook_blend);
        if (const Value* v = setting_of(t.settings, "shading"); v != nullptr && v->type() == core::json::Type::String) apply_shading(v->as_string());
        o.max_size_cap = static_cast<float>(std::clamp(setting_number(t.settings, "max_size_on_screen", static_cast<double>(o.max_size_cap)), 0.0, 1.0));
    }
    if (d.mesh_output) d.motion_vectors = false;
    d.enabled = o.enabled;
}

RecordSort sort_of(const std::string& sort, const std::string& blend) {
    if (sort == "off") return RecordSort::Off;
    if (sort == "distance") return RecordSort::Distance;
    if (sort == "youngest_first") return RecordSort::YoungestFirst;
    if (sort == "oldest_first") return RecordSort::OldestFirst;
    return blend == "alpha" || blend == "premultiplied" ? RecordSort::Distance : RecordSort::Off;
}

// runs `fn(task, scratch)` for tasks [first, first + count): in chunks on the job system, each chunk with its own scratch
template <typename Fn>
void run_tasks(GraphState& st, const RunPlan& plan, std::size_t first, std::size_t count, bool use_jobs, Fn fn) {
    if (count == 0) return;
    const std::size_t workers = use_jobs && jobs::started() ? std::max(1u, jobs::worker_count()) : 1u;
    const std::size_t want = workers > 1 ? std::min(count, workers * 4) : 1;
    const std::size_t per = (count + want - 1) / want;
    const std::size_t chunks = (count + per - 1) / per;
    if (st.scratch.size() < chunks) st.scratch.resize(chunks);
    for (std::size_t c = 0; c < chunks; ++c)
        if (st.scratch[c].lanes.size() < plan.max_lane_words) st.scratch[c].lanes.resize(plan.max_lane_words);
    auto chunk = [&](std::size_t c) {
        const std::size_t end = std::min(count, (c + 1) * per);
        for (std::size_t i = c * per; i < end; ++i) fn(first + i, st.scratch[c]);
    };
    if (chunks == 1) { chunk(0); return; }
    jobs::Counter done;
    jobs::ParallelForDesc d;
    d.name = "vfx-graph";
    d.subsystem = "vfx";
    d.count = chunks;
    d.batch = 1;
    d.fn = [&chunk](std::size_t b, std::size_t e) { for (std::size_t c = b; c < e; ++c) chunk(c); };
    d.signal = &done;
    jobs::parallel_for(std::move(d));
    jobs::wait(done);
}

// slot runs of `count` consecutive serials from `serial` in a ring of `capacity`, cut into batches of kLanes
template <typename Fn>
void ring_batches(std::uint32_t serial, std::uint32_t count, std::uint32_t capacity, Fn fn) {
    std::uint32_t done = 0;
    while (done < count) {
        const std::uint32_t slot = (serial + done) % capacity;
        const std::uint32_t n = std::min({count - done, capacity - slot, kLanes});
        fn(slot, n);
        done += n;
    }
}

// a stable sort of `index` by `key` ascending, four passes of eight bits
void radix_sort(std::vector<W>& key, std::vector<W>& index, std::vector<W>& key_tmp, std::vector<W>& index_tmp) {
    const std::size_t n = key.size();
    key_tmp.resize(n);
    index_tmp.resize(n);
    for (W shift = 0; shift < 32u; shift += 8u) {
        std::array<std::uint32_t, 257> count{};
        for (std::size_t k = 0; k < n; ++k) ++count[((key[k] >> shift) & 255u) + 1u];
        for (std::size_t d = 0; d < 256; ++d) count[d + 1] += count[d];
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint32_t at = count[(key[k] >> shift) & 255u]++;
            key_tmp[at] = key[k];
            index_tmp[at] = index[k];
        }
        key.swap(key_tmp);
        index.swap(index_tmp);
    }
}

}  // namespace

bool make_plan(const Program& p, const Graph& g, const RunOptions& options, RunPlan& out, std::string& error) {
    out = RunPlan{};
    out.program = &p;
    out.frame = plan_section(p.frame);
    std::uint32_t max_words = 0;
    out.systems.resize(p.systems.size());
    for (std::size_t i = 0; i < p.systems.size(); ++i) {
        const SystemProgram& sp = p.systems[i];
        RunPlan::System& s = out.systems[i];
        s.capacity = options.capacity != 0 ? options.capacity : sp.capacity;
        s.world = sp.space == Space::World;
        s.has_update = !sp.update.empty();
        s.max_lifetime = sp.max_lifetime;
        s.immortal = sp.immortal;
        for (const TierOverride& t : sp.tiers) {
            if (options.row.empty() || t.row != options.row || t.node != sp.initialize) continue;
            if (const Value* v = setting_of(t.settings, "capacity"); v != nullptr && v->is_number() && options.capacity == 0) s.capacity = static_cast<std::uint32_t>(std::clamp<std::int64_t>(v->as_int(), 1, 16777216));
            if (const Value* v = setting_of(t.settings, "spawn_scale"); v != nullptr && v->is_number()) s.spawn_scale = v->as_double();
            if (const Value* v = setting_of(t.settings, "enabled"); v != nullptr && v->type() == core::json::Type::Bool) s.enabled = v->as_bool();
        }
        if (s.capacity == 0) { error = "system " + sp.name + " has no capacity"; return false; }
        if (setting_text(sp.settings, "data", "particles") == "strips") {
            const auto* count = setting_of(sp.settings, "strip_count");
            s.strips = count ? static_cast<std::uint32_t>(count->as_int()) : 1u;
            if (!s.strips || s.capacity % s.strips || s.capacity / s.strips < 2) {
                error = "strip capacity must give each strip the same number of points, at least two";
                return false;
            }
        }
        s.initialize = plan_section(sp.initialize_ops);
        s.update = plan_section(sp.update_ops);
        max_words = std::max({max_words, s.initialize.lane_words, s.update.lane_words});
        for (const StoredAttribute& a : sp.layout.attributes) {
            s.component_base.push_back(s.components);
            s.components += a.type.width;
        }
        for (const OutputProgram& op : sp.outputs) {
            RunPlan::Output o;
            o.node = op.node;
            o.ops = plan_section(op.ops);
            o.axes = op.alignment == "axes" || op.alignment == "fixed_axis";
            std::string sort = setting_text(op.settings, "sort", "auto");
            for (const TierOverride& t : sp.tiers) {
                if (options.row.empty() || t.row != options.row || t.node != op.node) continue;
                if (const Value* v = setting_of(t.settings, "enabled"); v != nullptr && v->type() == core::json::Type::Bool) o.enabled = v->as_bool();
                if (const Value* v = setting_of(t.settings, "sort"); v != nullptr && v->type() == core::json::Type::String) sort = v->as_string();
            }
            o.strip = op.kind == "OutputStripQuad";
            o.repeat = setting_text(op.settings, "texture_mode", "stretch") == "repeat_per_segment";
            if (o.strip && !s.strips) { error = "a strip output needs a strip system"; return false; }
            o.sort = o.strip ? RecordSort::Off : sort_of(sort, setting_text(op.settings, "blend", "alpha"));
            output_look(op, sp.tiers, options.row, o);
            max_words = std::max(max_words, o.ops.lane_words);
            s.outputs.push_back(std::move(o));
        }
        // the source words: each attribute's width from the standard table, else from what reads it
        s.source.names = sp.source_attributes;
        for (std::size_t k = 0; k < sp.source_attributes.size(); ++k) {
            std::uint32_t width = 0;
            if (const AttributeInfo* a = find_standard_attribute(sp.source_attributes[k])) width = component_count(a->type);
            for (const Op& op : sp.initialize_ops.ops) if (op.code == Opcode::LoadSource && op.imm == k) width = std::max<std::uint32_t>(width, op.type.width);
            for (const SystemProgram& parent : p.systems)
                for (const Op& op : parent.update_ops.ops) {
                    if (op.code != Opcode::TriggerEvent || op.imm >= parent.events.size() || parent.events[op.imm].child != i || op.args.size() < 2 + k + 1) continue;
                    width = std::max<std::uint32_t>(width, parent.update_ops.ops[op.args[2 + k]].type.width);
                }
            s.source.widths.push_back(std::max(width, 1u));
            s.source.offsets.push_back(s.source.words);
            s.source.words += std::max(width, 1u);
        }
        for (const SystemProgram& parent : p.systems)
            for (const EventOutput& e : parent.events) if (e.child == i) s.event_fed = true;
    }
    for (std::size_t level = 0; level < out.systems.size(); ++level) {
        bool changed = false;
        for (std::size_t i = 0; i < p.systems.size(); ++i) for (const auto& event : p.systems[i].events) {
            if (event.child >= out.systems.size() || out.systems[event.child].event_level > out.systems[i].event_level) continue;
            const auto depth = out.systems[i].event_level + 1;
            if (depth >= out.systems.size()) { error = "cycle in event graph"; return false; }
            out.systems[event.child].event_level = depth;
            out.event_depth = std::max(out.event_depth, depth);
            changed = true;
        }
        if (!changed) break;
    }
    out.max_lane_words = max_words;
    if (out.frame.lane_words != 0) { error = "the frame section reads a particle value"; return false; }
    // the property block's defaults, from the document's properties
    out.defaults.assign(static_cast<std::size_t>(p.properties.slots) * 4u, 0u);
    for (const PropertySlot& ps : p.properties.properties) {
        if (ps.width == 0) continue;
        const Property* prop = g.find_property(ps.id);
        if (prop == nullptr) continue;
        const Base base = property_base(ps.type);
        for (std::uint32_t c = 0; c < ps.width; ++c) {
            const double v = prop->value.numbers.empty() ? 0.0 : prop->value.numbers[std::min<std::size_t>(c, prop->value.numbers.size() - 1)];
            const std::size_t at = ps.slot * 4u + ps.lane + c;
            if (at < out.defaults.size()) out.defaults[at] = words_of(base, v);
        }
    }
    return true;
}

bool set_property(const RunPlan& plan, std::vector<std::uint32_t>& block, std::string_view id_or_name, std::span<const double> value) {
    const Program& p = *plan.program;
    const PropertySlot* ps = nullptr;
    for (const PropertySlot& s : p.properties.properties) if (s.id == id_or_name) ps = &s;
    if (ps == nullptr) for (const PropertySlot& s : p.properties.properties) if (s.name == id_or_name) ps = &s;
    if (ps == nullptr || ps->width == 0 || value.size() != ps->width) return false;
    if (block.size() < plan.defaults.size()) block.resize(plan.defaults.size(), 0u);
    for (std::uint32_t c = 0; c < ps->width; ++c) block[ps->slot * 4u + ps->lane + c] = words_of(property_base(ps->type), value[c]);
    return true;
}

void reset(const RunPlan& plan, GraphState& st) {
    st = GraphState{};
    st.systems.resize(plan.systems.size());
    st.frame_regs.assign(plan.frame.uniform_words, 0u);
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        s.words.assign(static_cast<std::size_t>(ps.components) * ps.capacity, 0u);
        s.columns.resize(ps.components);
        for (std::uint32_t c = 0; c < ps.components; ++c) s.columns[c] = s.words.data() + static_cast<std::size_t>(c) * ps.capacity;
        s.alive.assign(ps.capacity, 0);
        s.born.assign(ps.capacity, 0);
        s.serials.assign(ps.capacity, 0u);
        s.strip_heads.assign(ps.strips, 0u);
        s.strip_parents.assign(ps.strips, 0u);
        s.strip_start.assign(ps.strips && ps.event_fed ? ps.capacity : 0u, 0u);
        s.outputs.resize(ps.outputs.size());
        s.uniform_init.assign(ps.initialize.uniform_words, 0u);
        s.uniform_update.assign(ps.update.uniform_words, 0u);
        s.uniform_outputs.resize(ps.outputs.size());
        for (std::size_t o = 0; o < ps.outputs.size(); ++o) s.uniform_outputs[o].assign(ps.outputs[o].ops.uniform_words, 0u);
        s.stats.state_bytes = static_cast<std::uint64_t>(ps.capacity) * (ps.components * 4u + 6u);
    }
}

ExecFrame evaluate_frame(const RunPlan& plan, GraphState& st, const StepInput& in, double total) {
    const Program& p = *plan.program;
    if (st.frame_regs.size() != plan.frame.uniform_words) st.frame_regs.assign(plan.frame.uniform_words, 0u);
    ExecFrame base;
    base.dt = in.dt;
    base.total_time = static_cast<float>(total);
    base.effect_seed = in.seed;
    base.system_seed = in.seed;
    base.local_to_world = in.local_to_world;
    base.world_to_local = in.world_to_local;
    base.view = in.view;
    base.camera = in.camera;
    base.wind = in.wind;
    base.wind_exposure = in.wind_exposure;
    base.program = &p;
    base.asset_handles = in.asset_handles;
    base.tables = in.tables;
    base.table_offsets = in.table_offsets;
    base.world = in.world;
    base.mesh = in.mesh;
    base.mesh_user = in.mesh_user;
    // the property block, then the frame section and its values written into the block
    st.properties.assign(plan.defaults.begin(), plan.defaults.end());
    for (std::size_t i = 0; i < in.properties.size() && i < st.properties.size(); ++i) st.properties[i] = in.properties[i];
    base.properties = st.properties;
    {
        ExecBatch fb;
        fb.count = 1;
        fb.uniform = st.frame_regs.data();
        std::vector<std::uint32_t> none;
        fb.lanes = none.data();
        run_uniform(base, plan.frame, fb);
    }
    for (const FrameValue& fv : p.properties.frame_values)
        for (std::uint32_t c = 0; c < fv.width; ++c) {
            const std::size_t at = fv.slot * 4u + fv.lane + c;
            if (at < st.properties.size()) st.properties[at] = frame_word(plan, st, fv.reg, c);
        }
    base.properties = st.properties;
    return base;
}

std::uint32_t frame_word(const RunPlan& plan, const GraphState& st, std::uint32_t reg, std::uint32_t component) noexcept {
    if (reg >= plan.frame.offset.size()) return 0u;
    const std::size_t at = plan.frame.offset[reg] + static_cast<std::size_t>(component) * kLanes;
    return at < st.frame_regs.size() ? st.frame_regs[at] : 0u;
}

void reset_system(const RunPlan& plan, GraphState& st, std::size_t i) {
    if (i >= plan.systems.size() || i >= st.systems.size()) return;
    const RunPlan::System& ps = plan.systems[i];
    GraphState::System& s = st.systems[i];
    std::fill(s.words.begin(), s.words.end(), 0u);
    std::fill(s.alive.begin(), s.alive.end(), std::uint8_t{0});
    std::fill(s.serials.begin(), s.serials.end(), 0u);
    s.serial = 0;
    std::fill(s.strip_heads.begin(), s.strip_heads.end(), 0u);
    s.spawns.clear();
    s.window_first = s.window = 0;
    for (OutputRecords& o : s.outputs) { o.records.clear(); o.ids.clear(); }
    s.stats = SystemStats{};
    s.stats.state_bytes = static_cast<std::uint64_t>(ps.capacity) * (ps.components * 4u + 6u);
}

void step(const RunPlan& plan, GraphState& st, const StepInput& in) {
    JAGE_PROFILE_ZONE("vfx.graph", "vfx");
    const Program& p = *plan.program;
    if (st.systems.size() != plan.systems.size()) reset(plan, st);
    st.elapsed += static_cast<double>(in.dt);
    ++st.frames;
    ExecFrame base = evaluate_frame(plan, st, in, st.elapsed);
    auto frame_word = [&](std::uint32_t reg, std::uint32_t c) -> W { return graph::frame_word(plan, st, reg, c); };
    // a system another form simulates, or the row switched off, keeps its state and takes no spawn
    auto on = [&](std::size_t i) { return plan.systems[i].enabled && !(i < in.skip.size() && in.skip[i] != 0); };
    std::vector<ExecFrame> frames(plan.systems.size(), base);
    for (std::size_t i = 0; i < plan.systems.size(); ++i) frames[i].system_seed = hash2(in.seed, static_cast<W>(i));

    // rings: the CPU spawns take slots, the window of earlier frames
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        s.spawn_slot.clear(); s.spawn_serial.clear(); s.spawn_record.clear(); s.spawn_index.clear(); s.spawn_count.clear(); s.spawn_time.clear(); s.spawn_live.clear();
        s.source_words.clear();
        s.stats.spawned = s.stats.dropped = s.stats.events = s.stats.events_dropped = 0;
        if (!on(i)) { s.window = 0; continue; }
        if (ps.event_fed) { s.window_first = 0; s.window = ps.capacity; }
        else {
            const std::uint32_t oldest = s.spawns.empty() ? s.serial : s.spawns.front().first;
            std::size_t gone = 0;
            while (gone < s.spawns.size() && st.elapsed >= s.spawns[gone].until) ++gone;
            s.spawns.erase(s.spawns.begin(), s.spawns.begin() + static_cast<std::ptrdiff_t>(gone));
            const std::uint32_t old = std::min(ps.capacity, s.serial - oldest);
            s.window_first = (s.serial - old) % ps.capacity;
            s.window = old;
            std::uint32_t held = 0;
            for (const GraphState::Spawn& sp : s.spawns) held += sp.count;
            std::uint32_t room = ps.strips ? ps.capacity : ps.capacity > held ? ps.capacity - held : 0u;
            if (ps.strips) { s.window_first = 0; s.window = ps.capacity; }
            const std::uint32_t first = s.serial;
            if (i < in.spawns.size()) {
                const std::vector<SpawnRequest>& reqs = in.spawns[i];
                for (std::size_t r = 0; r < reqs.size(); ++r) {
                    const SpawnRequest& q = reqs[r];
                    const std::uint32_t take = std::min(q.count, room);
                    room -= take;
                    s.stats.dropped += q.count - take;
                    const auto record = static_cast<std::uint32_t>(s.source_words.size() / std::max(1u, ps.source.words));
                    for (std::uint32_t w = 0; w < ps.source.words; ++w) s.source_words.push_back(w < q.source.size() ? q.source[w] : 0u);
                    for (std::uint32_t k = 0; k < take; ++k) {
                        const std::uint32_t serial = s.serial++;
                        if (ps.strips) ++s.strip_heads[serial % ps.strips];
                        s.spawn_slot.push_back(serial % ps.capacity);
                        s.spawn_serial.push_back(serial);
                        s.spawn_record.push_back(ps.source.words == 0 ? 0u : record);
                        s.spawn_index.push_back(k);
                        s.spawn_count.push_back(0.0f);
                        s.spawn_time.push_back(0.0f);
                        s.spawn_live.push_back(1);
                    }
                }
            }
            if (!ps.strips && s.serial != first) s.spawns.push_back(GraphState::Spawn{ps.immortal ? std::numeric_limits<double>::infinity() : st.elapsed + ps.max_lifetime, first, s.serial - first});
        }
    }
    auto use_jobs = in.jobs;
    // the uniform registers of every section, once a frame
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        if (!on(i)) continue;
        ExecBatch ub;
        ub.world_space = ps.world;
        ub.uniform = s.uniform_update.data();
        run_uniform(frames[i], ps.update, ub);
        ub.uniform = s.uniform_init.data();
        ub.initialize = true;
        run_uniform(frames[i], ps.initialize, ub);
        ub.initialize = false;
        for (std::size_t o = 0; o < ps.outputs.size(); ++o) { ub.uniform = s.uniform_outputs[o].data(); ub.axes = ps.outputs[o].axes; run_uniform(frames[i], ps.outputs[o].ops, ub); }
    }
    const auto point_index = [](const RunPlan::System& ps, const GraphState::System& s, std::uint32_t slot) {
        const auto points = ps.capacity / ps.strips;
        const auto head = s.strip_heads[slot % ps.strips];
        return (slot / ps.strips + points - (head < points ? 0u : head % points)) % points;
    };
    auto lane_setup = [&](ExecBatch& b, std::size_t i, std::uint32_t first_slot, std::uint32_t n) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        b.count = n;
        b.first_slot = first_slot;
        if (ps.strips) for (std::uint32_t l = 0; l < n; ++l) {
            b.strip[l] = (first_slot + l) % ps.strips;
            b.strip_index[l] = point_index(ps, s, first_slot + l);
        }
        b.state = s.columns.data();
        b.component_base = ps.component_base;
        b.world_space = ps.world;
        b.source = s.source_words;
        b.source_offset = ps.source.offsets;
        b.source_words = ps.source.words;
    };

    // the frame's spawns as the GPU form numbers them: index k of `spawn`, at dt (k + 0.5) / spawn
    auto number_spawns = [&](GraphState::System& s, std::size_t from, std::uint32_t head) {
        const std::uint32_t total = s.serial - head;
        for (std::size_t e = from; e < s.spawn_slot.size(); ++e) {
            const std::uint32_t k = s.spawn_serial[e] - head;
            s.spawn_index[e] = static_cast<std::uint32_t>(k);
            s.spawn_count[e] = static_cast<float>(total);
            s.spawn_time[e] = in.dt * (static_cast<float>(k) + 0.5f) / static_cast<float>(total);
        }
    };
    for (GraphState::System& s : st.systems) if (!s.spawn_serial.empty()) number_spawns(s, 0, s.spawn_serial.front());

    // Hold earlier parents until the last parent of a child has updated.
    struct Pending { GraphState::Task task; std::size_t index; };
    std::vector<Pending> pending;
    std::size_t offset = 0;
    std::vector<std::size_t> done(plan.systems.size(), 0);
    for (std::uint32_t round = 0; round <= plan.event_depth; ++round) {
        st.tasks.clear();
        for (std::size_t i = 0; i < plan.systems.size(); ++i) {
            const GraphState::System& s = st.systems[i];
            if (plan.systems[i].event_level != round) continue;
            std::size_t k = done[i];
            while (k < s.spawn_slot.size()) {
                std::uint32_t n = 1;
                while (k + n < s.spawn_slot.size() && n < kLanes && s.spawn_slot[k + n] == s.spawn_slot[k] + n) ++n;
                st.tasks.push_back(GraphState::Task{static_cast<std::uint32_t>(i), 0, static_cast<std::uint32_t>(k), n, kInitTask});
                k += n;
            }
        }
        const std::size_t inits = st.tasks.size();
        run_tasks(st, plan, 0, inits, use_jobs, [&](std::size_t t, GraphState::Scratch& sc) {
            const GraphState::Task& task = st.tasks[t];
            const RunPlan::System& ps = plan.systems[task.system];
            GraphState::System& s = st.systems[task.system];
            ExecBatch b;
            lane_setup(b, task.system, s.spawn_slot[task.first], task.count);
            b.initialize = true;
            for (std::uint32_t l = 0; l < task.count; ++l) {
                const std::size_t e = task.first + l;
                b.active[l] = s.spawn_live[e];
                b.alive[l] = 1;
                b.visible[l] = 1;
                b.serial[l] = s.spawn_serial[e];
                b.seed[l] = hash2(frames[task.system].system_seed, b.serial[l]);
                b.spawn_index[l] = s.spawn_index[e];
                b.spawn_count[l] = s.spawn_count[e];
                b.spawn_time[l] = s.spawn_time[e];
                b.source_record[l] = s.spawn_record[e];
            }
            b.uniform = s.uniform_init.data();
            b.lanes = sc.lanes.data();
            run_lanes(frames[task.system], ps.initialize, b);
            for (std::uint32_t l = 0; l < task.count; ++l) {
                if (b.active[l] == 0) continue;
                s.alive[b.first_slot + l] = b.alive[l];
                s.serials[b.first_slot + l] = b.serial[l];
            }
        });
        // the update tasks: newborns and older particles of this level, in slot order
        std::vector<GraphState::Task> updates;
        for (std::size_t t = 0; t < inits; ++t) {
            const GraphState::Task& task = st.tasks[t];
            if (plan.systems[task.system].has_update) updates.push_back(GraphState::Task{task.system, 0, st.systems[task.system].spawn_slot[task.first], task.count, kUpdateTask});
        }
        for (std::size_t i = 0; i < plan.systems.size(); ++i) {
            const RunPlan::System& ps = plan.systems[i];
            GraphState::System& s = st.systems[i];
            if (ps.event_level != round || !on(i) || !ps.has_update || s.window == 0) continue;
            // a slot born this frame runs its own update after its initialize, never the window's
            for (std::size_t e = 0; e < s.spawn_slot.size(); ++e) s.born[s.spawn_slot[e]] = 1;
            ring_batches(s.window_first, s.window, ps.capacity, [&](std::uint32_t slot, std::uint32_t n) {
                std::uint32_t l = 0;
                while (l < n) {
                    while (l < n && s.born[slot + l] != 0) ++l;
                    std::uint32_t run = 0;
                    while (l + run < n && s.born[slot + l + run] == 0) ++run;
                    if (run > 0) updates.push_back(GraphState::Task{static_cast<std::uint32_t>(i), 0, slot + l, run, kUpdateTask});
                    l += run;
                }
            });
            for (std::size_t e = 0; e < s.spawn_slot.size(); ++e) s.born[s.spawn_slot[e]] = 0;
        }
        std::sort(updates.begin(), updates.end(), [](const GraphState::Task& x, const GraphState::Task& y) { return std::tie(x.system, x.first) < std::tie(y.system, y.first); });
        st.tasks.assign(updates.begin(), updates.end());
        const std::size_t count = st.tasks.size();
        if (st.task_events.size() < offset + count) { st.task_events.resize(offset + count); st.task_event_words.resize(offset + count); }
        run_tasks(st, plan, 0, count, use_jobs, [&](std::size_t t, GraphState::Scratch& sc) {
            const GraphState::Task& task = st.tasks[t];
            const RunPlan::System& ps = plan.systems[task.system];
            GraphState::System& s = st.systems[task.system];
            st.task_events[offset + t].clear();
            st.task_event_words[offset + t].clear();
            ExecBatch b;
            lane_setup(b, task.system, task.first, task.count);
            bool any = false;
            for (std::uint32_t l = 0; l < task.count; ++l) {
                const std::uint32_t slot = task.first + l;
                b.active[l] = b.alive[l] = s.alive[slot];
                b.visible[l] = 1;
                b.serial[l] = s.serials[slot];
                b.seed[l] = hash2(frames[task.system].system_seed, b.serial[l]);
                any = any || s.alive[slot] != 0;
            }
            if (!any) return;
            b.uniform = s.uniform_update.data();
            b.lanes = sc.lanes.data();
            b.events = &st.task_events[offset + t];
            b.event_words = &st.task_event_words[offset + t];
            run_lanes(frames[task.system], ps.update, b);
            for (std::uint32_t l = 0; l < task.count; ++l) if (b.active[l] != 0) s.alive[task.first + l] = b.alive[l];
        });
        for (std::size_t i = 0; i < plan.systems.size(); ++i) done[i] = st.systems[i].spawn_slot.size();
        std::vector<std::size_t> before(plan.systems.size());
        std::vector<std::uint32_t> round_head(plan.systems.size());
        for (std::size_t i = 0; i < plan.systems.size(); ++i) { before[i] = st.systems[i].spawn_slot.size(); round_head[i] = st.systems[i].serial; }
        for (std::size_t t = 0; t < count; ++t)
            if (!st.task_events[offset + t].empty()) pending.push_back({st.tasks[t], offset + t});
        offset += count;
        std::sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) {
            return std::tie(a.task.system, a.task.first) < std::tie(b.task.system, b.task.first);
        });
        for (const auto& [task, t] : pending) {
            const SystemProgram& sp = p.systems[task.system];
            std::vector<ExecBatch::Event>& evs = st.task_events[t];
            std::stable_sort(evs.begin(), evs.end(), [](const ExecBatch::Event& x, const ExecBatch::Event& y) { return std::tie(x.lane, x.event) < std::tie(y.lane, y.event); });
            for (const ExecBatch::Event& e : evs) {
                if (e.event >= sp.events.size()) continue;
                const EventOutput& eo = sp.events[e.event];
                if (eo.child >= plan.systems.size() || plan.systems[eo.child].event_level != round + 1) continue;
                const RunPlan::System& cps = plan.systems[eo.child];
                GraphState::System& child = st.systems[eo.child];
                SystemStats& parent = st.systems[task.system].stats;
                parent.events += e.count;
                if (!on(eo.child)) continue;
                const W per = eo.count_reg == kNoRegister ? 1u : frame_word(eo.count_reg, 0);
                // a round visits at most the child's capacity of serials, so no slot takes two spawns; the rest is counted as dropped
                const std::uint64_t spawns = static_cast<std::uint64_t>(e.count) * per;
                const std::uint32_t visited = child.serial - round_head[eo.child];
                const std::uint64_t take = std::min<std::uint64_t>(spawns, cps.capacity > visited ? cps.capacity - visited : 0u);
                const auto add_dropped = [&](std::uint64_t n) {
                    parent.events_dropped = static_cast<std::uint32_t>(std::min<std::uint64_t>(0xffffffffu, parent.events_dropped + n));
                    child.stats.dropped = static_cast<std::uint32_t>(std::min<std::uint64_t>(0xffffffffu, child.stats.dropped + n));
                };
                add_dropped(spawns - take);
                const auto record = static_cast<std::uint32_t>(child.source_words.size() / std::max(1u, cps.source.words));
                const std::vector<std::uint32_t>& ew = st.task_event_words[t];
                for (std::uint32_t w = 0; w < cps.source.words; ++w) child.source_words.push_back(e.first_word + w < ew.size() ? ew[e.first_word + w] : 0u);
                const std::uint32_t head = child.serial;
                const auto strip = cps.strips ? st.systems[task.system].serials[task.first + e.lane] % cps.strips : 0u;
                for (std::uint32_t k = 0; k < take; ++k) {
                    const std::uint32_t serial = head + k;
                    auto slot = serial % cps.capacity;
                    if (cps.strips) {
                        slot = strip + cps.strips * (child.strip_heads[strip] % (cps.capacity / cps.strips));
                        if (child.born[slot]) { add_dropped(1); continue; }
                        const auto parent_key = (static_cast<std::uint64_t>(task.system) << 32) | st.systems[task.system].serials[task.first + e.lane];
                        child.strip_start[slot] = child.strip_heads[strip] == 0 || child.strip_parents[strip] != parent_key;
                        child.strip_parents[strip] = parent_key;
                        ++child.strip_heads[strip];
                        child.born[slot] = 1;
                    } else if (child.alive[slot] != 0) { add_dropped(1); continue; }
                    child.spawn_slot.push_back(slot);
                    child.spawn_serial.push_back(serial);
                    child.spawn_record.push_back(cps.source.words == 0 ? 0u : record);
                    child.spawn_index.push_back(0u);
                    child.spawn_count.push_back(0.0f);
                    child.spawn_time.push_back(0.0f);
                    child.spawn_live.push_back(1);
                }
                child.serial = head + static_cast<std::uint32_t>(take);
            }
        }
        for (std::size_t i = 0; i < plan.systems.size(); ++i) {
            if (plan.systems[i].strips)
                for (std::size_t k = before[i]; k < st.systems[i].spawn_slot.size(); ++k) st.systems[i].born[st.systems[i].spawn_slot[k]] = 0;
            if (st.systems[i].spawn_slot.size() > before[i]) number_spawns(st.systems[i], before[i], round_head[i]);
        }
    }
    // spawns the rounds left uninitialised are dropped
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        GraphState::System& s = st.systems[i];
        for (std::size_t e = 0; e < s.spawn_live.size(); ++e) {
            if (e < done[i]) s.stats.spawned += s.spawn_live[e];
            else ++s.stats.dropped;
        }
    }

    // outputs: records of the live particles, oldest first, then the sort
    st.tasks.clear();
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        for (OutputRecords& o : s.outputs) { o.records.clear(); o.ids.clear(); }
        if (!in.records || !on(i)) continue;
        std::uint32_t first = 0, count = 0;
        if (ps.event_fed) { first = s.serial % ps.capacity; count = ps.capacity; }
        else {
            const std::uint32_t oldest = s.serial - std::min(ps.capacity, s.window + static_cast<std::uint32_t>(s.spawn_slot.size()));
            first = oldest % ps.capacity;
            count = s.serial - oldest;
        }
        for (std::size_t o = 0; o < ps.outputs.size(); ++o) {
            if (!ps.outputs[o].enabled) continue;
            if (ps.outputs[o].strip) {
                auto& rec = s.outputs[o];
                rec.strips = ps.strips;
                rec.repeat = ps.outputs[o].repeat;
                rec.strip_points.assign(ps.capacity, 0);
                rec.strip_start.assign(ps.capacity, 0);
            }
            ring_batches(first, count, ps.capacity, [&](std::uint32_t slot, std::uint32_t n) { st.tasks.push_back(GraphState::Task{static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(o), slot, n, kOutputTask}); });
        }
    }
    const std::size_t outs = st.tasks.size();
    if (st.task_records.size() < outs * kLanes * kRecordFloats) st.task_records.resize(outs * kLanes * kRecordFloats);
    if (st.task_visible.size() < outs * kLanes) { st.task_visible.resize(outs * kLanes); st.task_ids.resize(outs * kLanes); }
    run_tasks(st, plan, 0, outs, use_jobs, [&](std::size_t t, GraphState::Scratch& sc) {
        const GraphState::Task& task = st.tasks[t];
        const RunPlan::System& ps = plan.systems[task.system];
        GraphState::System& s = st.systems[task.system];
        std::uint8_t* vis = st.task_visible.data() + t * kLanes;
        ExecBatch b;
        lane_setup(b, task.system, task.first, task.count);
        bool any = false;
        for (std::uint32_t l = 0; l < task.count; ++l) {
            const std::uint32_t slot = task.first + l;
            b.active[l] = b.alive[l] = s.alive[slot];
            b.visible[l] = 1;
            b.serial[l] = s.serials[slot];
            b.seed[l] = hash2(frames[task.system].system_seed, b.serial[l]);
            any = any || s.alive[slot] != 0;
            vis[l] = 0;
        }
        if (!any) return;
        b.uniform = s.uniform_outputs[task.output].data();
        b.lanes = sc.lanes.data();
        b.records = st.task_records.data() + t * kLanes * kRecordFloats;
        b.axes = ps.outputs[task.output].axes;
        run_lanes(frames[task.system], ps.outputs[task.output].ops, b);
        for (std::uint32_t l = 0; l < task.count; ++l) {
            vis[l] = b.active[l] != 0 && b.visible[l] != 0 ? 1 : 0;
            st.task_ids[t * kLanes + l] = b.serial[l];
        }
    });
    for (std::size_t t = 0; t < outs; ++t) {
        const GraphState::Task& task = st.tasks[t];
        OutputRecords& o = st.systems[task.system].outputs[task.output];
        for (std::uint32_t l = 0; l < task.count; ++l) {
            if (st.task_visible[t * kLanes + l] == 0) continue;
            ExpandRecord rc;
            std::memcpy(&rc, st.task_records.data() + (t * kLanes + l) * kRecordFloats, sizeof rc);
            if (o.strips) {
                const auto& ps = plan.systems[task.system];
                const auto slot = task.first + l;
                const auto index = (slot % ps.strips) * (ps.capacity / ps.strips) + point_index(ps, st.systems[task.system], slot);
                o.strip_points[index] = static_cast<std::uint32_t>(o.records.size()) + 1u;
                if (ps.event_fed) o.strip_start[index] = st.systems[task.system].strip_start[slot];
            }
            o.records.push_back(rc);
            o.ids.push_back(st.task_ids[t * kLanes + l]);
        }
    }
    for (std::size_t i = 0; i < plan.systems.size(); ++i) {
        const RunPlan::System& ps = plan.systems[i];
        GraphState::System& s = st.systems[i];
        for (std::size_t oi = 0; oi < s.outputs.size(); ++oi) {
            OutputRecords& o = s.outputs[oi];
            const std::size_t n = o.records.size();
            o.lo = {0, 0, 0};
            o.hi = {0, 0, 0};
            o.size = 0;
            for (std::size_t k = 0; k < n; ++k) {
                const ExpandRecord& r = o.records[k];
                const std::array<float, 3> pv = unpack_pivot(std::bit_cast<W>(r.d[3]));
                const float reach = 0.866f + std::sqrt(pv[0] * pv[0] + pv[1] * pv[1] + pv[2] * pv[2]);
                const float size = std::max({std::fabs(r.b[0]), std::fabs(r.b[1]), std::fabs(r.b[2])});
                const float half = size * reach;
                o.size = k == 0 ? size : std::max(o.size, size);
                for (int c = 0; c < 3; ++c) {
                    const auto cu = static_cast<std::size_t>(c);
                    const float lo = r.a[c] - half, hi = r.a[c] + half;
                    o.lo[cu] = k == 0 ? lo : std::min(o.lo[cu], lo);
                    o.hi[cu] = k == 0 ? hi : std::max(o.hi[cu], hi);
                }
            }
            const RecordSort sort = ps.outputs[oi].sort;
            if (in.view_sort && sort == RecordSort::Distance) continue;
            if (n < 2 || sort == RecordSort::Off || sort == RecordSort::OldestFirst) continue;
            st.order.resize(n);
            for (std::size_t k = 0; k < n; ++k) st.order[k] = static_cast<std::uint32_t>(k);
            if (sort == RecordSort::YoungestFirst) std::reverse(st.order.begin(), st.order.end());
            else {
                // far to near, equal distances in ring order: a stable radix sort of the inverted bits of the squared distance
                st.sort_bits.resize(n);
                for (std::size_t k = 0; k < n; ++k) {
                    const float dx = o.records[k].a[0] - in.camera[0], dy = o.records[k].a[1] - in.camera[1], dz = o.records[k].a[2] - in.camera[2];
                    const float d = dx * dx + dy * dy + dz * dz;
                    st.sort_bits[k] = ~std::bit_cast<W>(d == d ? d : 0.0f);
                }
                radix_sort(st.sort_bits, st.order, st.sort_bits_tmp, st.order_tmp);
            }
            st.sorted.resize(n);
            st.sorted_ids.resize(n);
            for (std::size_t k = 0; k < n; ++k) { st.sorted[k] = o.records[st.order[k]]; st.sorted_ids[k] = o.ids[st.order[k]]; }
            std::copy(st.sorted.begin(), st.sorted.end(), o.records.begin());
            std::copy(st.sorted_ids.begin(), st.sorted_ids.end(), o.ids.begin());
        }
        std::uint32_t alive = 0;
        for (const std::uint8_t a : s.alive) alive += a;
        s.stats.alive = alive;
    }
}

std::uint64_t state_hash(const RunPlan& plan, const GraphState& st) {
    std::uint64_t h = 1469598103934665603ull;
    auto mix = [&](std::uint32_t w) { for (int k = 0; k < 4; ++k) { h ^= (w >> (8 * k)) & 0xffu; h *= 1099511628211ull; } };
    mix(static_cast<std::uint32_t>(st.systems.size()));
    for (std::size_t i = 0; i < st.systems.size() && i < plan.systems.size(); ++i) {
        const GraphState::System& s = st.systems[i];
        const RunPlan::System& ps = plan.systems[i];
        mix(s.serial);
        mix(ps.capacity);
        for (std::uint32_t slot = 0; slot < ps.capacity; ++slot) {
            if (s.alive[slot] == 0) continue;
            mix(slot);
            mix(s.serials[slot]);
            for (std::uint32_t c = 0; c < ps.components; ++c) mix(s.columns[c][slot]);
        }
    }
    return h;
}

bool read_attribute(const RunPlan& plan, const GraphState& st, std::uint32_t system, std::uint32_t slot, std::string_view name, std::vector<float>& out) {
    out.clear();
    if (system >= plan.systems.size() || system >= st.systems.size()) return false;
    const RunPlan::System& ps = plan.systems[system];
    const GraphState::System& s = st.systems[system];
    if (slot >= ps.capacity || s.alive[slot] == 0) return false;
    const Layout& layout = plan.program->systems[system].layout;
    for (std::size_t a = 0; a < layout.attributes.size(); ++a) {
        if (layout.attributes[a].name != name) continue;
        for (std::uint32_t c = 0; c < layout.attributes[a].type.width; ++c) {
            const W w = s.columns[ps.component_base[a] + c][slot];
            out.push_back(layout.attributes[a].type.base == Base::Float ? std::bit_cast<float>(w) : layout.attributes[a].type.base == Base::Int ? static_cast<float>(static_cast<std::int32_t>(w)) : static_cast<float>(w));
        }
        return true;
    }
    return false;
}

bool bench_cpu(const Graph& g, std::uint32_t particles, std::uint32_t frames, GraphBenchReport& out, std::string& error) {
    out = GraphBenchReport{};
    Program p;
    if (!compile(g, CompileOptions{}, p)) {
        error = "the graph does not compile";
        for (const Issue& i : p.issues) if (i.kind == IssueKind::Error || i.kind == IssueKind::Unsupported) { error += ": " + i.node + " " + i.message; break; }
        return false;
    }
    RunOptions ro;
    ro.capacity = std::max(1u, particles);
    RunPlan plan;
    if (!make_plan(p, g, ro, plan, error)) return false;
    jobs::ScopedStart started;
    GraphState st;
    reset(plan, st);
    const float dt = 1.0f / 60.0f;
    double longest = 0;
    for (const RunPlan::System& s : plan.systems) if (!s.event_fed && !s.immortal) longest = std::max(longest, s.max_lifetime);
    std::vector<std::vector<SpawnRequest>> spawns(plan.systems.size());
    auto requests = [&](bool first) {
        for (std::size_t i = 0; i < plan.systems.size(); ++i) {
            const RunPlan::System& s = plan.systems[i];
            spawns[i].clear();
            if (s.event_fed) continue;
            std::uint32_t n = s.capacity;
            if (!s.immortal) n = core::saturate_cast<std::uint32_t>(std::ceil(static_cast<double>(s.capacity) * static_cast<double>(dt) / std::max(s.max_lifetime, static_cast<double>(dt)))) + 1u;
            else if (!first) n = 0;
            spawns[i].push_back(SpawnRequest{n, {}});
        }
    };
    StepInput in;
    in.dt = dt;
    in.seed = 1234u;
    in.camera[2] = 10.0f;
    in.spawns = spawns;
    const auto warm = static_cast<std::uint32_t>(std::min(1800.0, std::ceil(longest / static_cast<double>(dt)) + 2.0));
    for (std::uint32_t f = 0; f < warm; ++f) { requests(f == 0); step(plan, st, in); }
    double total_ms = 0, live = 0;
    for (std::uint32_t f = 0; f < std::max(1u, frames); ++f) {
        requests(warm == 0 && f == 0);
        const auto t0 = std::chrono::steady_clock::now();
        step(plan, st, in);
        total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        for (const GraphState::System& s : st.systems) live += s.stats.alive;
    }
    // the same frames on the calling thread alone, in that thread's CPU time: the cost whatever else runs on the machine
    in.jobs = false;
    double cpu_ns = 0, cpu_live = 0;
    for (std::uint32_t f = 0; f < std::max(1u, frames); ++f) {
        requests(false);
        const std::int64_t t0 = platform::thread_cpu_ns();
        step(plan, st, in);
        cpu_ns += static_cast<double>(platform::thread_cpu_ns() - t0);
        for (const GraphState::System& s : st.systems) cpu_live += s.stats.alive;
    }
    out.one_thread_us_per_10k = cpu_live > 0 ? cpu_ns / 1000.0 * 10000.0 / cpu_live : 0;
    out.particles = particles;
    out.frames = std::max(1u, frames);
    out.workers = jobs::started() ? jobs::worker_count() : 1u;
    out.step_ms = total_ms / out.frames;
    const double mean_live = live / out.frames;
    out.particles_per_ms = out.step_ms > 0 ? mean_live / out.step_ms : 0;
    out.us_per_10k = mean_live > 0 ? out.step_ms * 1000.0 * 10000.0 / mean_live : 0;
    return true;
}

}  // namespace jage::vfx::graph
