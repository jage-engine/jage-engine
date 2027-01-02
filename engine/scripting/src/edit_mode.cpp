// Edit Mode's side of the script host: the engine table that refuses writes, the systems of a setup, and the values they may change.
#include "jage/scripting/edit_mode.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include "clr.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/time.hpp"
#include "jage/schema/schema.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/scripting.hpp"

namespace jage::scripting {
namespace {

// What the running call of a system may write, and the first thing it asked for that Edit Mode has not.
struct Call {
    const std::vector<ecs::TypeId>* writes = nullptr;  // null: a setup or an end, which write nothing
    EditedValues* values = nullptr;
    std::string refused;
};
constinit thread_local Call* t_call = nullptr;

std::function<void(ecs::World&)>& physics_hook() {
    static std::function<void(ecs::World&)> f;
    return f;
}

// The first engine call of a thread the game started, while a system's call runs; null: none.
std::atomic<const char*> g_thread_call{nullptr};

void refuse(std::string_view what) {
    if (t_call->refused.empty()) t_call->refused = what;
}
// No system's call and no engine job: a thread of the game, or a finalizer.
bool own_thread() { return t_call == nullptr && jobs::current_worker() == ~0u; }
bool gives_back(std::string_view row) {
    return std::ranges::any_of(std::array<std::string_view, 5>{"destroy", "release", "free", "dispose", "detach"}, [&](std::string_view w) { return row.find(w) != std::string_view::npos; });
}
void refuse_thread(const char* what) {
    const char* none = nullptr;
    (void)g_thread_call.compare_exchange_strong(none, what);
}

// The engine's functions a system may call as they are.
constexpr std::string_view kAllowed[] = {
    "ui_world_text_measure",
    "abi_version", "world_entity_count", "world_tick", "world_live_slot", "entity_alive", "entity_enabled", "entity_types", "component_has", "component_read", "singleton", "buffer_data",
    "hierarchy_parent", "hierarchy_children", "hierarchy_depth", "query_create", "query_create_filtered", "query_destroy", "query_chunk_count", "query_chunk", "query_rows_changed", "query_entity_count", "query_any",
    "query_set_shared_filter", "chunk_count", "chunk_entities", "chunk_column_read", "chunk_enabled", "chunk_change_version", "chunk_component_enabled", "chunk_row_word", "chunk_shared_value",
    "chunk_entity_enabled", "entity_component_enabled", "entity_shared_value", "type_size", "type_align", "type_layout", "intern", "intern_text", "managed_alloc", "jobs_worker_count", "jobs_current_worker",
    "memory_alloc", "memory_free", "diag_emit", "profile_name", "profile_begin", "profile_end", "profile_counter", "time_ns", "realtime_ns", "entropy_fill", "managed_report", "script_fault_emit",
    "service_available", "app_get", "app_text", "app_text_snapshot", "app_arguments", "app_arguments_snapshot", "app_resolutions", "app_resolutions_snapshot", "prefs_get", "prefs_get_snapshot",
    "scene_state", "scene_active", "scene_streamed_world", "scene_name", "scene_name_snapshot", "scene_list", "scene_list_snapshot", "scene_load_assets_snapshot", "prefab_name", "prefab_name_snapshot", "entity_name", "entity_name_snapshot",
    "asset_find", "asset_size", "asset_read", "asset_read_snapshot", "asset_path", "asset_path_snapshot", "asset_name_snapshot", "asset_bound", "assets_bind", "assets_bind_state", "load_ready", "assets_bind_release",
    "mesh_create", "mesh_destroy", "mesh_set", "mesh_get", "mesh_get_snapshot", "mesh_info", "mesh_configure", "mesh_recalculate", "mesh_clear", "mesh_set_lod_count", "mesh_set_lods", "mesh_lods",
    "mesh_lods_snapshot", "mesh_set_lod_curve", "mesh_set_vertex_stream", "mesh_release", "mesh_submesh", "voxel_mesh", "draw_mesh", "draw_mesh_indirect", "draw_buffer_create", "draw_buffer_set",
    "draw_buffer_destroy", "texture_create", "render_texture_create", "render_texture_create_format", "texture_info_gpu_format", "texture_destroy", "texture_info", "texture_set_sampler", "texture_pixels", "texture_resize", "texture_apply", "texture_apply_block",
    "texture_upload_done", "texture_load_image", "texture_encode_png", "texture_encode_png_snapshot", "texture_encode_file_snapshot", "texture_encode_jpg_snapshot", "texture_read_render", "texture_readback", "texture_readback_request",
    "texture_readback_poll", "texture_blit", "texture_blit_material", "texture_draw", "texture_draw_mesh", "render_texture_resize", "render_texture_release", "render_set_object_name", "camera_main",
    "reflection_probe_status", "camera_math", "camera_state", "renderer_bounds", "entity_visual_ready", "material_create", "material_destroy", "material_asset_bind", "material_set", "material_get", "material_set_texture",
    "material_keyword", "material_set_queue", "material_get_queue", "material_set_string", "material_get_string", "material_shader", "material_is_skybox", "material_programs", "programs_in_making", "shader_find", "shader_error",
    "renderer_property_block_begin", "renderer_property_block_set", "renderer_property_block_snapshot", "renderer_lod_choice", "render_set_global", "render_set_global_vectors", "render_set_global_texture", "render_stats", "render_refresh_lighting",
    "volume_profile_bind", "diffusion_profile_bind", "sprite_info", "sprite_create", "sprite_destroy", "sorting_layer_count", "sorting_layer_at", "sorting_layer_rank", "vegetation_get_cells",
    "vegetation_stats", "vegetation_plant_levels", "terrain_contact", "terrain_layer_mask", "terrain_layer_depth", "terrain_relief", "quality_get", "quality_count", "quality_feature", "quality_generation", "quality_tier", "quality_tiers", "quality_change_pending", "spline_length",
    "spline_evaluate", "spline_frames", "water_sample", "water_falls", "water_flow_drops", "ocean_wave_height", "weather_resolve", "weather_resolve_at", "weather_wind", "weather_fog_layer", "weather_cloud_type", "weather_cloud_heights", "weather_cloud_over", "weather_cloud_land", "sky_state", "sky_daylight", "particles_state", "graph_alive",
    "content_hash_compute", "content_hash_create", "content_hash_append", "content_hash_finish", "content_hash_reset", "content_hash_destroy", "app_content_id_snapshot", "app_build_id_snapshot",
    "app_code_id_snapshot", "move_share", "move_signals", "profile_value", "profile_names", "profile_names_snapshot",
    "jage_buffer_version", "jage_math_sin", "jage_math_cos", "jage_math_tan", "jage_math_asin", "jage_math_acos", "jage_math_atan", "jage_math_atan2", "jage_math_pow", "jage_math_exp",
    "jage_math_log", "jage_math_log2", "text_format_integer", "text_format_unsigned", "text_format_double", "text_format_single", "text_format_date", "text_format_language",
    "loc_resolve_asset_snapshot",
    "geo_origin_to_world", "geo_origin_to_local", "geo_origin_pose_to_world",
};
// Questions about colliders and the ground: the world's bodies follow its components before the first one is answered.
constexpr std::string_view kPhysics[] = {
    "physics_raycast", "physics_sweep", "physics_overlap", "physics_overlap_snapshot", "physics_raycast_batch", "physics_raycast_any_batch", "physics_raycast_all_batch", "physics_sweep_batch", "weather_gust_at",
    "physics_overlap_batch", "physics_raycast_body_batch", "physics_closest_points_batch", "physics_closest_points_body", "physics_shape_triangles", "physics_state", "physics_velocity_at",
    "physics_material_of", "physics_ground_material", "physics_terrain_materials", "physics_gravity", "physics_joint_state", "weather_wind_at",
    "physics_raycast_world", "physics_sweep_world", "physics_overlap_world_snapshot", "physics_velocity_at_world",
};
// The rows Edit Mode answers itself: a write goes through when the system declares it (edit_table).
constexpr std::string_view kReplaced[] = {
    "component_get", "component_set", "chunk_column", "entity_set_component_enabled", "chunk_set_component_enabled", "query_set_component_enabled", "jobs_parallel_for",
};
// The rows after kOlderRows no system may call: they change the world, a file or the run, play sound, or belong to a server or a module's service.
constexpr std::string_view kRefused[] = {
    "ui_panel_raycast", "ui_panel_pointer", "ui_panel_focus",
    "ui_label_document", "ui_label_element", "ui_label_text", "ui_label_attach", "ui_label_move", "ui_label_detach", "ui_label_state", "ui_label_keep", "ui_label_release", "ui_label_settle",
    "ui_world_text_set",
    "ui_font_release", "net_draw_between_steps",
    "voice_replay_pieces", "voice_replay", "net_connect_endpoint", "app_refuse_start", "net_relay_exchange",
    "input_joystick", "input_add_joystick", "input_remove_joystick", "input_inject_joystick", "input_touch_at_slot", "input_primary_touch", "input_tablet_snapshot",
    "session_capture_world", "session_hold_admission", "session_patch", "module_request", "module_request_snapshot",
    "audio_play_stream", "audio_stream_underruns",
    "audio_head_pose",
    "audio_music_transition", "audio_music_stinger", "audio_music_events",
    "audio_say", "audio_line", "audio_lines",
    "water_set_flow_field", "water_clear_flow_field", "water_write_flow_file",
    "anim_traversal_find", "anim_traversal_cancel", "anim_traversal_events",
    "ui_element_custom_style", "ui_element_custom_style_snapshot", "ui_document_replace_style", "ui_document_remove_style",
    "ui_document_all_text_drawn",
    "loc_reload_sources",
    "loc_load_table", "loc_load_table_status", "loc_load_table_cancel", "loc_load_table_release",
    "physics_motor_step_turn",
    "anim_clip_contacts",
    "move_put", "move_strength", "move_take", "move_react", "move_break_off",
    "anim_layer_enabled",
    "net_switch_server_from",
    "net_lag_raycast_world", "net_lag_overlap_world", "net_lag_position_world", "net_server_set_world_space",
    "geo_origin_attach", "geo_origin_set_focus", "geo_origin_request", "geo_origin_sync_transforms", "physics_force_at_world",
    "net_connect_token_simulated",
    "net_lan_search", "net_lan_search_state", "net_lan_search_games", "net_lan_search_end", "net_lan_join_code", "net_lan_join", "net_lan_join_state",
    "quality_set",
    "reflection_probe_render",
    "audio_clip_load_memory",
};

// The table's first rows are older than kRefused: one that stands in no list is refused. Every later one stands in exactly one (manual 22, "A new row and Edit Mode").
constexpr std::size_t kOlderRows = 859;
constexpr std::size_t lists_with(std::string_view row) {
    std::size_t n = 0;
    for (const std::span<const std::string_view> list : {std::span<const std::string_view>(kAllowed), std::span<const std::string_view>(kPhysics), std::span<const std::string_view>(kReplaced), std::span<const std::string_view>(kRefused)})
        for (const std::string_view name : list) n += name == row ? 1 : 0;
    return n;
}
enum class RowAt : std::size_t {
#define JAGE_EDIT_ROW_AT(ret, row, params, doc) row,
    JAGE_ABI_FUNCTIONS(JAGE_EDIT_ROW_AT)
#undef JAGE_EDIT_ROW_AT
};
#define JAGE_EDIT_ROW_LISTED(ret, row, params, doc)                                                                                                 \
    static_assert(static_cast<std::size_t>(RowAt::row) < kOlderRows || lists_with(#row) != 0,                                                          \
                  "the function table's new row " #row " has no answer for Edit Mode: name it in engine/scripting/src/edit_mode.cpp, in kAllowed "      \
                  "when a system may call it as it is, in kPhysics when it asks about colliders, else in kRefused (manual 22, A new row and Edit Mode)"); \
    static_assert(static_cast<std::size_t>(RowAt::row) < kOlderRows || lists_with(#row) < 2,                                                           \
                  "the function table's row " #row " stands in more than one of Edit Mode's lists in engine/scripting/src/edit_mode.cpp: keep one");
JAGE_ABI_FUNCTIONS(JAGE_EDIT_ROW_LISTED)
#undef JAGE_EDIT_ROW_LISTED

template <auto Row, typename F> struct Gate;
template <auto Row, typename R, typename... A> struct Gate<Row, R (*)(A...)> {
    static inline std::string_view name;
    static R refused(A... a) {
        if (t_call == nullptr && (!own_thread() || gives_back(name))) return (api().*Row)(a...);
        if (t_call == nullptr) refuse_thread(name.data());
        else refuse(name);
        if constexpr (!std::is_void_v<R>) return R{};
    }
    static R physics(A... a) {
        if constexpr (std::is_same_v<std::tuple_element_t<0, std::tuple<A..., int>>, JageWorld*>) {
            JageWorld* world = std::get<0>(std::forward_as_tuple(a...));
            if (t_call != nullptr && world != nullptr && physics_hook()) physics_hook()(*reinterpret_cast<ecs::World*>(world));
        }
        return (api().*Row)(a...);
    }
};

bool may_write(std::uint64_t type) {
    if (own_thread()) { refuse_thread("a component write"); return false; }
    if (t_call == nullptr) return true;
    if (t_call->writes != nullptr && std::find(t_call->writes->begin(), t_call->writes->end(), type) != t_call->writes->end()) return true;
    const schema::Type* t = schema::find_type(type);
    refuse("a write of " + (t != nullptr ? std::string(t->name) : std::string("a component")) + ", which its Declare does not name");
    return false;
}
ecs::ChunkView& view_of(JageChunk* c) { return *reinterpret_cast<ecs::ChunkView*>(c); }
bool may_write(JageWorld* w, std::uint64_t e, std::uint64_t t) {
    if (!may_write(t)) return false;
    if (t_call != nullptr) t_call->values->hold(*reinterpret_cast<ecs::World*>(w), ecs::Entity::from_id(e), t);
    return true;
}
bool may_write(JageChunk* c, std::uint64_t t) {
    if (!may_write(t)) return false;
    if (t_call != nullptr) t_call->values->hold(view_of(c), t);
    return true;
}
void* component_get(JageWorld* w, std::uint64_t e, std::uint64_t t) { return may_write(w, e, t) ? api().component_get(w, e, t) : nullptr; }
std::int32_t component_set(JageWorld* w, std::uint64_t e, std::uint64_t t, const void* v, std::uint32_t n) {
    if (t_call != nullptr && api().component_has(w, e, t) == 0) { refuse("component_add"); return 0; }
    return may_write(w, e, t) ? api().component_set(w, e, t, v, n) : 0;
}
void* chunk_column(JageChunk* c, std::uint64_t t) { return may_write(c, t) ? api().chunk_column(c, t) : nullptr; }
void entity_set_bit(JageWorld* w, std::uint64_t e, std::uint64_t t, std::int32_t on) { if (may_write(w, e, t)) api().entity_set_component_enabled(w, e, t, on); }
std::int32_t chunk_set_bit(JageChunk* c, std::uint32_t row, std::uint64_t t, std::int32_t on) { return may_write(c, t) ? api().chunk_set_component_enabled(c, row, t, on) : 0; }
std::uint64_t query_set_bit(JageQuery* q, std::uint64_t t, std::int32_t on) {
    if (!may_write(t)) return 0;
    if (t_call != nullptr)
        for (std::uint32_t i = 0, n = api().query_chunk_count(q); i < n; ++i) t_call->values->hold(view_of(api().query_chunk(q, i)), t);
    return api().query_set_component_enabled(q, t, on);
}
// on the calling thread, where the system's rules hold
void parallel_for(const char* name, std::uint64_t count, std::uint64_t batch, JageRangeFn fn, void* user) {
    if (t_call == nullptr && !own_thread()) { api().jobs_parallel_for(name, count, batch, fn, user); return; }
    if (count != 0) managed_call(fn, user, std::uint64_t{0}, count);
}

const JageApi& edit_table() {
    static const JageApi table = [] {
        JageApi t = api();
        const auto in = [](std::span<const std::string_view> list, std::string_view name) { return std::find(list.begin(), list.end(), name) != list.end(); };
#define JAGE_EDIT_ROW(ret, row, params, doc)                                       \
    {                                                                              \
        using G = Gate<&JageApi::row, decltype(JageApi::row)>;                     \
        G::name = #row;                                                            \
        if (in(kPhysics, #row)) t.row = &G::physics;                               \
        else if (!in(kAllowed, #row)) t.row = &G::refused;                         \
    }
        JAGE_ABI_FUNCTIONS(JAGE_EDIT_ROW)
#undef JAGE_EDIT_ROW
        t.component_get = &component_get;
        t.component_set = &component_set;
        t.chunk_column = &chunk_column;
        t.entity_set_component_enabled = &entity_set_bit;
        t.chunk_set_component_enabled = &chunk_set_bit;
        t.query_set_component_enabled = &query_set_bit;
        t.jobs_parallel_for = &parallel_for;
        return t;
    }();
    return table;
}

struct CallScope {
    Call call;
    Call* before = std::exchange(t_call, &call);
    ~CallScope() { t_call = before; }
};

std::string read_name(std::string_view row) { return "the engine call " + std::string(row) + ", which Edit Mode does not have"; }
std::string refused_text(const std::string& what) { return what.starts_with("a write") ? what : read_name(what); }

}  // namespace

void set_edit_physics(std::function<void(ecs::World&)> prepare) { physics_hook() = std::move(prepare); }

bool check_edit_setup(std::string_view assembly, bool& marked, std::string& reason) {
    marked = false;
    const int r = clr_edit_check(assembly, reason);
    marked = r != 0;
    return r >= 0;
}

bool EditSystems::start(const SchemaUnit& unit, ecs::World& world, std::string& error) {
    stop();
    if (unit.clr <= 0) return true;
    std::string text;
    CallScope scope;
    const std::int32_t handle = clr_edit_setup(unit.clr, &edit_table(), reinterpret_cast<JageWorld*>(&world), text);
    if (handle < 0 || !scope.call.refused.empty()) {
        if (handle > 0) { std::string ignored; (void)clr_edit_stop(handle, -1, &edit_table(), ignored); }
        error = scope.call.refused.empty() ? text : refused_text(scope.call.refused);
        return false;
    }
    if (handle == 0) return true;
    handle_ = handle;
    world_ = &world;
    settle_frames_ = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
    for (std::size_t at = std::min(text.find('\n'), text.size() - 1) + 1; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view line = std::string_view(text).substr(at, end - at);
        at = end + 1;
        std::array<std::string_view, 4> part{};
        std::size_t from = 0;
        for (std::string_view& p : part) { const std::size_t tab = std::min(line.find('\t', from), line.size()); p = line.substr(std::min(from, line.size()), tab - std::min(from, line.size())); from = tab + 1; }
        EditSystem s;
        s.name = part[0];
        s.group = static_cast<std::uint32_t>(std::strtoul(std::string(part[1]).c_str(), nullptr, 10));
        s.order = static_cast<std::int32_t>(std::strtol(std::string(part[2]).c_str(), nullptr, 10));
        const std::string writes(part[3]);
        for (const char* p = writes.c_str(); *p != '\0';) {
            char* next = nullptr;
            const ecs::TypeId type = std::strtoull(p, &next, 10);
            if (next == p) break;
            s.writes.push_back(type);
            p = *next == ',' ? next + 1 : next;
        }
        s.index = static_cast<std::uint32_t>(systems_.size());
        systems_.push_back(std::move(s));
    }
    std::stable_sort(systems_.begin(), systems_.end(), [](const EditSystem& a, const EditSystem& b) { return a.group != b.group ? a.group < b.group : a.order < b.order; });
    for (EditSystem& s : systems_)
        for (const ecs::TypeId type : s.writes) {
            const schema::Type* t = schema::find_type(type);
            const bool lists = t != nullptr && !t->relocatable;
            if (t == nullptr || lists) { s.reason = "it writes " + (t != nullptr ? std::string(t->name) + ", whose lists Edit Mode cannot put back" : std::string("a component the editor does not know")); s.failed = true; s.on = false; }
            else if (std::find(writes_.begin(), writes_.end(), type) == writes_.end()) writes_.push_back(type);
        }
    return true;
}

void EditSystems::stop() {
    if (handle_ > 0) {
        CallScope scope;
        std::string ignored;
        (void)clr_edit_stop(handle_, -1, &edit_table(), ignored);
    }
    handle_ = 0;
    world_ = nullptr;
    systems_.clear();
    writes_.clear();
}

bool EditSystems::run(EditSystem& system, const EditFrame& frame, EditedValues& edited, bool create) {
    if (!running() || !system.on) return true;
    CallScope scope;
    scope.call.writes = &system.writes;
    scope.call.values = &edited;
    std::array<double, 10> values{};
    std::copy(std::begin(frame.view), std::end(frame.view), values.begin());
    values[8] = frame.elapsed;
    values[9] = frame.delta;
    const std::array<std::uint64_t, 3> counts{frame.frame, frame.colliders, create ? 1u : 0u};
    std::string text;
    g_thread_call.store(nullptr);
    const std::int64_t start = platform::monotonic_ns();
    const bool ok = clr_edit_update(handle_, static_cast<std::int32_t>(system.index), &edit_table(), reinterpret_cast<JageWorld*>(world_), values.data(), counts.data(), text) >= 0;
    system.cpu_ms = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
    if (const char* other = g_thread_call.exchange(nullptr); other != nullptr && scope.call.refused.empty()) {
        system.reason = std::string(other) + " from a thread of its own: Edit Mode's systems call the engine on the editor's thread";
        system.failed = true;
        system.on = false;
        return false;
    }
    if (ok && scope.call.refused.empty()) return true;
    system.reason = scope.call.refused.empty() ? text : refused_text(scope.call.refused);
    system.failed = true;
    system.on = false;
    return false;
}

namespace {
// The place of an object: what derives from it follows its write stamp, between frames too.
bool placement(ecs::TypeId type) {
    static const ecs::TypeId kTypes[] = {core::fnv1a64("Transform"), core::fnv1a64("AffineTransform")};
    return type == kTypes[0] || type == kTypes[1];
}
std::uint8_t* raw_column(const ecs::ChunkView& v, ecs::TypeId type) { return static_cast<std::uint8_t*>(const_cast<void*>(v.column_read(type))); }

// Of what the value says: a list by its elements, no address, padding or unused inline place, which a move of the row changes.
std::uint64_t value_hash(const schema::Type& t, const void* value) {
    if (t.trivial) return core::xxh64(value, t.size);
    std::uint64_t h = 0;
    for (const schema::Field& f : t.fields) {
        void* field = static_cast<std::uint8_t*>(const_cast<void*>(value)) + f.offset;
        if (f.kind != schema::Kind::Buffer) { h = core::xxh64(field, std::size_t{f.size} * f.count, h); continue; }
        if (f.buffer_size == nullptr || f.buffer_data == nullptr) continue;
        const std::size_t n = f.buffer_size(field);
        h = core::xxh64(&n, sizeof n, h);
        if (n != 0) h = core::xxh64(f.buffer_data(field), n * f.element_size, h);
    }
    return h;
}

template <typename Fn> void each_chunk_of(ecs::World& world, ecs::TypeId type, Fn&& take) {
    ecs::QueryDesc d;
    d.present = {type};
    d.include_disabled = true;
    ecs::Query query(world, std::move(d));
    for (ecs::ChunkView& v : query.chunks()) if (!take(v)) return;
}
}  // namespace

// One component of one chunk: in a frame `values` and `bits` are the edited ones, between frames the systems'.
struct EditedValues::Block {
    const schema::Type* type;
    std::vector<ecs::Entity> rows;
    std::vector<std::uint64_t> hashes;       // of the edited values
    std::vector<std::uint64_t> bits, edited_bits;
    std::vector<std::max_align_t> storage;
    std::uint64_t stamp = 0, rows_stamp = 0;
    std::uint32_t seen = 0;

    Block(const schema::Type& t, const ecs::ChunkView& v) : type(&t), rows(v.entities().begin(), v.entities().end()), bits((v.count + 63) / 64, 0) {
        storage.resize((std::size_t{t.size} * v.count + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        const std::uint8_t* from = raw_column(v, t.hash);
        hashes.reserve(v.count);
        for (std::uint32_t row = 0; row < v.count; ++row, from += t.size) {
            if (!t.trivial) t.copy(value(row), from);
            hashes.push_back(value_hash(t, from));
            if (v.component_enabled(row, t.hash)) bits[row / 64] |= std::uint64_t{1} << (row % 64);
        }
        if (t.trivial && v.count != 0) std::memcpy(storage.data(), raw_column(v, t.hash), std::size_t{t.size} * v.count);
        edited_bits = bits;
    }
    ~Block() { if (!type->trivial) for (std::size_t row = 0; row < rows.size(); ++row) type->destroy(value(row)); }
    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;

    std::uint8_t* value(std::size_t row) { return reinterpret_cast<std::uint8_t*>(storage.data()) + row * type->size; }
    static bool bit(const std::vector<std::uint64_t>& of, std::size_t row) { return ((of[row / 64] >> (row % 64)) & 1u) != 0; }
    [[nodiscard]] bool same_rows(const ecs::ChunkView& v) const { return v.count == rows.size() && v.enabled_stamp() == rows_stamp; }

    // The world's values and the block's change places; true when they differed.
    bool swap(ecs::ChunkView& v) {
        std::uint8_t* world = raw_column(v, type->hash);
        const std::size_t bytes = rows.size() * type->size;
        bool differs = std::memcmp(world, storage.data(), bytes) != 0;
        if (differs) std::swap_ranges(world, world + bytes, value(0));
        for (std::uint32_t row = 0; row < v.count; ++row) {
            const bool on = v.component_enabled(row, type->hash), want = bit(bits, row);
            if (on == want) continue;
            differs = true;
            bits[row / 64] ^= std::uint64_t{1} << (row % 64);
            (void)v.set_component_enabled(row, type->hash, want);
        }
        return differs;
    }
    void remember(const ecs::ChunkView& v) { stamp = v.write_stamp(type->hash); rows_stamp = v.enabled_stamp(); }
};

EditedValues::EditedValues() = default;
EditedValues::~EditedValues() = default;

std::vector<ecs::TypeId> EditedValues::types() const {
    std::vector<ecs::TypeId> out;
    for (const auto& [key, block] : blocks_) if (std::find(out.begin(), out.end(), key.type) == out.end()) out.push_back(key.type);
    return out;
}

void EditedValues::hold(ecs::ChunkView& chunk, ecs::TypeId type) {
    const Key key{chunk.chunk_serial(), type};
    if (blocks_.contains(key)) return;
    const schema::Type* t = schema::find_type(type);
    if (t == nullptr || chunk.count == 0 || chunk.column_read(type) == nullptr) return;
    auto block = std::make_unique<Block>(*t, chunk);
    block->seen = round_;
    block->remember(chunk);
    blocks_.emplace(key, std::move(block));
}

void EditedValues::hold(ecs::World& world, ecs::Entity entity, ecs::TypeId type) {
    const auto* at = static_cast<const std::uint8_t*>(world.get_read(entity, type));
    const schema::Type* t = schema::find_type(type);
    if (at == nullptr || t == nullptr) return;
    each_chunk_of(world, type, [&](ecs::ChunkView& v) {
        const std::uint8_t* from = raw_column(v, type);
        if (std::less<>{}(at, from) || !std::less<>{}(at, from + std::size_t{t->size} * v.count)) return true;
        hold(v, type);
        return false;
    });
}

bool EditedValues::show(ecs::World& world) {
    JAGE_PROFILE_ZONE("editor.systems.show", "editor");
    if (world_ != world.id()) { forget(); world_ = world.id(); }
    if (std::exchange(shown_, true) || blocks_.empty()) return false;
    ++round_;
    bool placed = false;
    std::vector<std::unique_ptr<Block>> moved;  // their chunk changed since: row by row, by entity
    for (const ecs::TypeId type : types())
        each_chunk_of(world, type, [&](ecs::ChunkView& v) {
            const auto it = blocks_.find(Key{v.chunk_serial(), type});
            if (it == blocks_.end()) return true;
            Block& b = *it->second;
            if (!b.same_rows(v) || b.stamp != v.write_stamp(type)) return true;
            b.seen = round_;
            if (b.swap(v) && placement(type)) { v.mark_changed(type); placed = true; }
            return true;
        });
    for (auto it = blocks_.begin(); it != blocks_.end();) {
        if (it->second->seen == round_) { ++it; continue; }
        moved.push_back(std::move(it->second));
        it = blocks_.erase(it);
    }
    for (const std::unique_ptr<Block>& b : moved) {
        const schema::Type& t = *b->type;
        for (std::size_t row = 0; row < b->rows.size(); ++row) {
            const ecs::Entity e = b->rows[row];
            const auto* now = static_cast<const std::uint8_t*>(world.get_read(e, t.hash));
            if (now == nullptr || value_hash(t, now) != b->hashes[row] || world.component_enabled(e, t.hash) != Block::bit(b->edited_bits, row)) continue;
            const bool on = Block::bit(b->bits, row), was = Block::bit(b->edited_bits, row);
            if (on == was && std::memcmp(now, b->value(row), t.size) == 0) continue;
            hold(world, e, t.hash);
            auto* to = static_cast<std::uint8_t*>(world.get(e, t.hash));
            std::swap_ranges(to, to + t.size, b->value(row));
            if (on != was) world.set_component_enabled(e, t.hash, on);
            placed = placed || placement(t.hash);
        }
    }
    return placed;
}

bool EditedValues::hide(ecs::World& world) {
    if (world_ != world.id() || !std::exchange(shown_, false)) return false;
    JAGE_PROFILE_ZONE("editor.systems.hide", "editor");
    bool placed = false;
    for (const ecs::TypeId type : types())
        each_chunk_of(world, type, [&](ecs::ChunkView& v) {
            const auto it = blocks_.find(Key{v.chunk_serial(), type});
            if (it == blocks_.end()) return true;
            if (it->second->swap(v) && placement(type)) { v.mark_changed(type); placed = true; }
            it->second->remember(v);
            return true;
        });
    return placed;
}

bool EditedValues::restore(ecs::World& world) {
    const bool placed = hide(world);
    if (world_ == world.id())
        for (const ecs::TypeId type : types())
            each_chunk_of(world, type, [&](ecs::ChunkView& v) {
                if (blocks_.contains(Key{v.chunk_serial(), type})) v.mark_changed(type);  // drawn with the systems' values last
                return true;
            });
    forget();
    return placed;
}

void EditedValues::forget() {
    blocks_.clear();
    world_ = 0;
    shown_ = false;
}

std::size_t EditedValues::rows() const noexcept {
    std::size_t n = 0;
    for (const auto& [key, b] : blocks_) n += b->rows.size();
    return n;
}

}  // namespace jage::scripting
