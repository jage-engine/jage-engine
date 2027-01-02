// The start's timeline (manual 26, "Startup").
#include "startup.hpp"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::player::startup {
namespace {

struct Timeline {
    std::mutex mutex;
    std::vector<StartupEvent> events;  // in the order they were marked
    std::vector<std::pair<std::string, std::function<void()>>> listeners;
    std::function<core::json::Value()> sampler;
    std::function<ContentChecks()> check_counter;
    core::json::Object samples;
    std::size_t logged = 0;
    bool logging = false, ended = false;
};

Timeline& timeline() {
    static Timeline t;
    return t;
}

double ms(std::int64_t ns) { return static_cast<double>(ns) / 1e6; }

// under the mutex: the lines of the marks not logged yet
std::vector<std::string> take_lines(Timeline& t) {
    std::vector<std::string> lines;
    for (; t.logged < t.events.size(); ++t.logged) {
        char text[96];
        std::snprintf(text, sizeof text, " at %.1f ms", ms(t.events[t.logged].ns));
        lines.push_back(t.events[t.logged].name + text);
    }
    return lines;
}

void emit_lines(const std::vector<std::string>& lines) {
    for (const std::string& l : lines) core::emit(core::Severity::Info, "startup", l);
}

const StartupEvent* find(const std::vector<StartupEvent>& events, std::string_view name) {
    for (const StartupEvent& e : events)
        if (e.name == name) return &e;
    return nullptr;
}

// what a cover waited for the programs of its frames, and what the first shown frame lacked
void add_programs(core::json::Object& o, const Report& report) {
    o.emplace_back("program_held_frames", core::json::Value(static_cast<std::int64_t>(report.program_held_frames)));
    o.emplace_back("program_held_ms", core::json::Value(report.program_held_ms));
    o.emplace_back("program_hold_timed_out", core::json::Value(report.program_hold_timed_out));
    o.emplace_back("programs_at_release", core::json::Value(static_cast<std::int64_t>(report.programs_at_release)));
    o.emplace_back("programs_late_ms", core::json::Value(report.programs_late_ms));
    o.emplace_back("programs_made_by_frames", core::json::Value(static_cast<std::int64_t>(report.programs_made_by_frames)));
}

}  // namespace

void mark(std::string_view event, std::int64_t at) {
    if (platform::progress_steps_on()) platform::progress_step("start " + std::string(event));
    const std::int64_t ns = (at != 0 ? at : platform::monotonic_ns()) - platform::process_start_ns();
    Timeline& t = timeline();
    std::vector<std::string> lines;
    std::vector<std::function<void()>> due;
    {
        const std::lock_guard lock(t.mutex);
        if (find(t.events, event) != nullptr) return;
        t.events.push_back(StartupEvent{std::string(event), ns});
        if (t.logging) lines = take_lines(t);
        for (auto it = t.listeners.begin(); it != t.listeners.end();) {
            if (it->first != event) { ++it; continue; }
            due.push_back(std::move(it->second));
            it = t.listeners.erase(it);
        }
    }
    emit_lines(lines);
    if (event == "device_created" || event == "first_frame_presented" || event == "ready") sample(event);
    for (const std::function<void()>& fn : due) fn();
}

void on_mark(std::string_view event, std::function<void()> fn) {
    Timeline& t = timeline();
    {
        const std::lock_guard lock(t.mutex);
        if (find(t.events, event) == nullptr) { t.listeners.emplace_back(std::string(event), std::move(fn)); return; }
    }
    fn();
}

void set_sampler(std::function<core::json::Value()> sampler) {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    t.sampler = std::move(sampler);
}

void set_check_counter(std::function<ContentChecks()> counter) {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    t.check_counter = std::move(counter);
}

ContentChecks content_checks() {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    return t.check_counter ? t.check_counter() : ContentChecks{};
}

void sample(std::string_view at) {
    Timeline& t = timeline();
    std::function<core::json::Value()> sampler;
    {
        const std::lock_guard lock(t.mutex);
        sampler = t.sampler;
    }
    if (!sampler) return;
    core::json::Value v = sampler();
    const std::lock_guard lock(t.mutex);
    for (const auto& [k, x] : t.samples) if (k == at) return;
    t.samples.emplace_back(std::string(at), std::move(v));
}

core::json::Value samples() {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    return core::json::Value(t.samples);
}

bool marked(std::string_view event) {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    return find(t.events, event) != nullptr;
}

std::vector<StartupEvent> events() {
    Timeline& t = timeline();
    std::vector<StartupEvent> out;
    {
        const std::lock_guard lock(t.mutex);
        out = t.events;
    }
    std::stable_sort(out.begin(), out.end(), [](const StartupEvent& a, const StartupEvent& b) { return a.ns < b.ns; });
    return out;
}

void begin_run() {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    t.listeners.clear();
    t.sampler = nullptr;
    t.check_counter = nullptr;
    t.samples.clear();
    if (!t.ended) return;
    t.events.clear();
    t.logged = 0;
    t.ended = false;
}

void end_run() {
    Timeline& t = timeline();
    const std::lock_guard lock(t.mutex);
    t.ended = true;
    t.listeners.clear();
    t.sampler = nullptr;
    t.check_counter = nullptr;
}

void set_logging(bool on) {
    Timeline& t = timeline();
    std::vector<std::string> lines;
    {
        const std::lock_guard lock(t.mutex);
        t.logging = on;
        if (on) lines = take_lines(t);
    }
    emit_lines(lines);
}

std::string key_hex(std::uint64_t key) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(key));
    return text;
}

core::json::Value report_json(const Report& report) {
    using core::json::Value;
    core::json::Object o;
    o.emplace_back("format", Value("jage-startup-1"));
    o.emplace_back("product", Value(report.product));
    if (report.async_loads) o.emplace_back("loads", Value("as in play"));
    if (!report.build.empty()) o.emplace_back("build", Value(report.build));
    if (!report.failure.empty()) o.emplace_back("failure", Value(report.failure));
    o.emplace_back("backend", Value(report.backend));
    if (!report.adapter.empty()) o.emplace_back("adapter", Value(core::json::Object{{"name", Value(report.adapter)}, {"driver", Value(report.adapter_driver)}}));
    if (!report.first_start.is_null()) o.emplace_back("first_start", report.first_start);
    o.emplace_back("audio", Value(report.audio));
    o.emplace_back("texture_profile", Value(report.texture_profile));
    o.emplace_back("texture_pack", Value(report.texture_pack));
    o.emplace_back("window", Value(report.windowed));
    o.emplace_back("fullscreen", Value(report.fullscreen));
    o.emplace_back("vsync", Value(static_cast<std::int64_t>(report.vsync)));
    o.emplace_back("splash", Value(report.splash));
    o.emplace_back("splash_held_frames", Value(static_cast<std::int64_t>(report.splash_held_frames)));
    o.emplace_back("glyph_clock", Value(report.glyph_clock_wall ? "wall" : "fixed"));
    o.emplace_back("job_workers", Value(static_cast<std::int64_t>(report.job_workers)));
    if (!report.scene_loads.empty()) o.emplace_back("scene_loads", Value(report.scene_loads));
    core::json::Object prelude_creates;
    for (const auto& [name, count] : report.prelude_creates) prelude_creates.emplace_back(name, Value(static_cast<std::int64_t>(count)));
    core::json::Object glyph_faces;
    for (const auto& [family, bytes] : report.glyph_face_bytes) glyph_faces.emplace_back(family, Value(static_cast<std::int64_t>(bytes)));
    o.emplace_back("glyphs", Value(core::json::Object{{"from_sets", Value(static_cast<std::int64_t>(report.glyphs_from_sets))}, {"on_jobs", Value(static_cast<std::int64_t>(report.glyphs_on_jobs))},
                                                     {"inline", Value(static_cast<std::int64_t>(report.glyphs_inline))}, {"faces_on_jobs", Value(static_cast<std::int64_t>(report.faces_on_jobs))},
                                                     {"faces_inline", Value(static_cast<std::int64_t>(report.faces_inline))},
                                                     {"page_bytes", Value(static_cast<std::int64_t>(report.glyph_page_bytes))},
                                                     {"face_budget", Value(static_cast<std::int64_t>(report.glyph_page_face_budget))},
                                                     {"process_budget", Value(static_cast<std::int64_t>(report.glyph_page_process_budget))},
                                                     {"refused_budget", Value(static_cast<std::int64_t>(report.glyphs_refused_budget))},
                                                     {"faces", Value(std::move(glyph_faces))},
                                                     {"faces_at_load", Value(static_cast<std::int64_t>(report.faces_at_load))},
                                                     {"glyphs_at_load", Value(static_cast<std::int64_t>(report.glyphs_at_load))},
                                                     {"text_at_load_documents", Value(static_cast<std::int64_t>(report.text_at_load_documents))},
                                                     {"text_at_load_ms", Value(report.text_at_load_ms)},
                                                     {"pages_at_load", Value(static_cast<std::int64_t>(report.glyph_pages_at_load))},
                                                     {"pages_unseen", Value(static_cast<std::int64_t>(report.glyph_pages_unseen))},
                                                     {"page_bands", Value(static_cast<std::int64_t>(report.glyph_page_bands))},
                                                     {"prelude_creates_with_data", Value(static_cast<std::int64_t>(report.prelude_creates_with_data))},
                                                     {"prelude_creates", Value(std::move(prelude_creates))}}));
    o.emplace_back("first_shown", Value(core::json::Object{{"frame", Value(static_cast<std::int64_t>(report.first_shown_frame))}, {"texts", Value(static_cast<std::int64_t>(report.first_shown_texts))},
                                                          {"texts_waiting", Value(static_cast<std::int64_t>(report.first_shown_texts_waiting))},
                                                          {"glyphs", Value(static_cast<std::int64_t>(report.first_shown_glyphs))},
                                                          {"levels_later", Value(static_cast<std::int64_t>(report.first_shown_levels_later))},
                                                          {"texts_whole_frame", Value(static_cast<std::int64_t>(report.texts_whole_frame))},
                                                          {"frames_without_light", Value(static_cast<std::int64_t>(report.frames_without_light))}}));
    if (!report.splash) {
        core::json::Object hd;
        hd.emplace_back("frames", Value(static_cast<std::int64_t>(report.hold_frames)));
        hd.emplace_back("released_frame", Value(static_cast<std::int64_t>(report.hold_released_frame)));
        hd.emplace_back("timed_out", Value(report.hold_timed_out));
        hd.emplace_back("images_pending_at_release", Value(static_cast<std::int64_t>(report.images_pending_at_release)));
        hd.emplace_back("image_held_frames", Value(static_cast<std::int64_t>(report.image_held_frames)));
        hd.emplace_back("image_held_ms", Value(report.image_held_ms));
        hd.emplace_back("glyphs_pending_at_release", Value(static_cast<std::int64_t>(report.glyphs_pending_at_release)));
        hd.emplace_back("texts_waiting_at_release", Value(static_cast<std::int64_t>(report.texts_waiting_at_release)));
        hd.emplace_back("glyph_held_frames", Value(static_cast<std::int64_t>(report.glyph_held_frames)));
        hd.emplace_back("glyph_held_ms", Value(report.glyph_held_ms));
        hd.emplace_back("prefabs_pending_at_release", Value(static_cast<std::int64_t>(report.prefabs_pending_at_release)));
        hd.emplace_back("prefab_held_frames", Value(static_cast<std::int64_t>(report.prefab_held_frames)));
        hd.emplace_back("environment_held_frames", Value(static_cast<std::int64_t>(report.environment_held_frames)));
        add_programs(hd, report);
        o.emplace_back("hold", Value(std::move(hd)));
    }
    if (report.splash) {
        o.emplace_back("splash_settle_frames", Value(static_cast<std::int64_t>(report.splash_settle_frames)));
        core::json::Object h;
        h.emplace_back("frames", Value(static_cast<std::int64_t>(report.hidden_frames)));
        h.emplace_back("released_frame", Value(static_cast<std::int64_t>(report.released_frame)));
        h.emplace_back("ui_released_frame", Value(static_cast<std::int64_t>(report.ui_released_frame)));
        h.emplace_back("logos_frame", Value(static_cast<std::int64_t>(report.logos_frame)));
        h.emplace_back("audio_paused", Value(report.hidden_audio_paused));
        h.emplace_back("built_before_ready", Value(static_cast<std::int64_t>(report.built_before_ready)));
        add_programs(h, report);
        h.emplace_back("images_pending_at_release", Value(static_cast<std::int64_t>(report.images_pending_at_release)));
        h.emplace_back("image_held_frames", Value(static_cast<std::int64_t>(report.image_held_frames)));
        h.emplace_back("image_held_ms", Value(report.image_held_ms));
        core::json::Array pending_names;
        for (const std::string& n : report.images_pending_names) pending_names.emplace_back(n);
        h.emplace_back("images_pending_names", Value(std::move(pending_names)));
        h.emplace_back("image_decodes_at_release", Value(static_cast<std::int64_t>(report.image_decodes_at_release)));
        h.emplace_back("glyphs_pending_at_release", Value(static_cast<std::int64_t>(report.glyphs_pending_at_release)));
        h.emplace_back("texts_waiting_at_release", Value(static_cast<std::int64_t>(report.texts_waiting_at_release)));
        h.emplace_back("glyph_held_frames", Value(static_cast<std::int64_t>(report.glyph_held_frames)));
        h.emplace_back("glyph_held_ms", Value(report.glyph_held_ms));
        h.emplace_back("prefabs_pending_at_release", Value(static_cast<std::int64_t>(report.prefabs_pending_at_release)));
        h.emplace_back("prefab_held_frames", Value(static_cast<std::int64_t>(report.prefab_held_frames)));
        h.emplace_back("environment_held_frames", Value(static_cast<std::int64_t>(report.environment_held_frames)));
        h.emplace_back("splash_resizes", Value(static_cast<std::int64_t>(report.splash_resizes)));
        h.emplace_back("splash_pictures", Value(static_cast<std::int64_t>(report.splash_pictures)));
        h.emplace_back("longest_frame_ms", Value(ms(report.hidden_longest_frame_ns)));
        h.emplace_back("longest_frame_pictures", Value(static_cast<std::int64_t>(report.hidden_longest_frame_pictures)));
        h.emplace_back("waited_ms", Value(report.hidden_waited_ms));
        h.emplace_back("pass_held_frames", Value(static_cast<std::int64_t>(report.pass_held_frames)));
        o.emplace_back("hidden", Value(std::move(h)));
        o.emplace_back("frame", Value(core::json::Object{{"width", Value(static_cast<std::int64_t>(report.width))}, {"height", Value(static_cast<std::int64_t>(report.height))}}));
        core::json::Object l;
        l.emplace_back("shown", Value(report.loading_shown));
        l.emplace_back("frames", Value(static_cast<std::int64_t>(report.loading_frames)));
        l.emplace_back("static_frames", Value(static_cast<std::int64_t>(report.loading_static_frames)));
        l.emplace_back("longest_still_ms", Value(ms(report.loading_longest_still_ns)));
        l.emplace_back("longest_still_words", Value(report.loading_longest_still_words));
        l.emplace_back("play_frames", Value(static_cast<std::int64_t>(report.loading_play_frames)));
        l.emplace_back("status_lines", Value(static_cast<std::int64_t>(report.loading_status_lines)));
        l.emplace_back("shader_objects", Value(static_cast<std::int64_t>(report.objects_shaders)));
        l.emplace_back("warm_objects", Value(static_cast<std::int64_t>(report.objects_warm)));
        l.emplace_back("warm_frames", Value(static_cast<std::int64_t>(report.warm_frames)));
        l.emplace_back("warm_placed", Value(static_cast<std::int64_t>(report.warm_placed)));
        l.emplace_back("listed_tier", Value(report.listed_tier));
        l.emplace_back("listed_pipelines", Value(static_cast<std::int64_t>(report.listed_pipelines)));
        l.emplace_back("replayed_pipelines", Value(static_cast<std::int64_t>(report.replayed_pipelines)));
        l.emplace_back("skipped_pipelines", Value(static_cast<std::int64_t>(report.skipped_pipelines)));
        l.emplace_back("unmade_pipelines", Value(static_cast<std::int64_t>(report.unmade_pipelines)));
        l.emplace_back("left_pipelines", Value(static_cast<std::int64_t>(report.left_pipelines)));
        l.emplace_back("glyph_user_start", Value(static_cast<std::int64_t>(report.glyph_user_start)));
        l.emplace_back("glyph_user_records", Value(static_cast<std::int64_t>(report.glyph_user_records)));
        l.emplace_back("glyphs_drawn", Value(static_cast<std::int64_t>(report.glyphs_drawn)));
        l.emplace_back("glyphs_on_demand", Value(static_cast<std::int64_t>(report.glyphs_on_demand)));
        core::json::Array steps;
        for (const std::string& w : report.loading_engine_steps) steps.emplace_back(w);
        l.emplace_back("engine_steps", Value(std::move(steps)));
        o.emplace_back("loading", Value(std::move(l)));
        core::json::Object f;
        f.emplace_back("frames", Value(static_cast<std::int64_t>(report.fade_frames)));
        f.emplace_back("longest_frame_ms", Value(ms(report.fade_longest_frame_ns)));
        f.emplace_back("restarts", Value(static_cast<std::int64_t>(report.fade_restarts)));
        f.emplace_back("held_frames", Value(static_cast<std::int64_t>(report.fade_held_frames)));
        f.emplace_back("environment_bake_frames", Value(static_cast<std::int64_t>(report.fade_environment_bake_frames)));
        f.emplace_back("largest_weight_step", Value(report.fade_largest_weight_step));
        o.emplace_back("fade", Value(std::move(f)));
        core::json::Object a;
        a.emplace_back("frames", Value(static_cast<std::int64_t>(report.after_fade_frames)));
        a.emplace_back("longest_frame_ms", Value(ms(report.after_fade_longest_frame_ns)));
        a.emplace_back("late_objects", Value(static_cast<std::int64_t>(report.objects_late)));
        a.emplace_back("late_first_frame", Value(static_cast<std::int64_t>(report.late_first_frame)));
        const auto counts = [](const auto& kinds) {
            core::json::Object result;
            for (const auto& [kind, count] : kinds) result.emplace_back(kind, Value(static_cast<std::int64_t>(count)));
            return Value(std::move(result));
        };
        a.emplace_back("late_counts", counts(report.late_counts));
        a.emplace_back("intended", counts(report.intended_streaming));
        core::json::Array late;
        for (const LateObject& lo : report.late) {
            core::json::Array keys;
            for (const std::uint64_t k : lo.keys) keys.emplace_back(key_hex(k));
            late.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(lo.frame))}, {"kind", Value(lo.kind)}, {"name", Value(lo.name)}, {"cause", Value(lo.cause)},
                                                 {"thread", Value(static_cast<std::int64_t>(lo.thread))}, {"on_frame_thread", Value(lo.on_frame_thread)}, {"keys", Value(std::move(keys))}});
        }
        a.emplace_back("late", Value(std::move(late)));
        o.emplace_back("after_fade", Value(std::move(a)));
    }
    core::json::Object st;
    st.emplace_back("frames", Value(static_cast<std::int64_t>(report.stood_frames)));
    core::json::Array longest;
    for (const StoodFrame& f : report.stood) {
        core::json::Object built;
        for (const auto& [kind, count] : f.built) built.emplace_back(kind, Value(static_cast<std::int64_t>(count)));
        longest.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(f.frame))}, {"ms", Value(ms(f.took_ns))}, {"draw_wait_ms", Value(ms(f.draw_wait_ns))}, {"card_wait_ms", Value(ms(f.card_wait_ns))},
                                                  {"built", Value(std::move(built))}, {"made_itself", Value(static_cast<std::int64_t>(f.made_itself))},
                                                  {"load_waits", Value(static_cast<std::int64_t>(f.load_waits))}});
    }
    st.emplace_back("longest", Value(std::move(longest)));
    o.emplace_back("stood", Value(std::move(st)));
    core::json::Object sh;
    sh.emplace_back("from_source", Value(static_cast<std::int64_t>(report.shaders_from_source)));
    sh.emplace_back("from_library", Value(static_cast<std::int64_t>(report.shaders_from_library)));
    sh.emplace_back("shader_ms", Value(ms(report.shader_ns)));
    sh.emplace_back("pipelines", Value(static_cast<std::int64_t>(report.pipelines_made)));
    sh.emplace_back("pipeline_ms", Value(ms(report.pipeline_ns)));
    sh.emplace_back("replay_ms", Value(ms(report.replay_ns)));
    sh.emplace_back("listed_tier", Value(report.listed_tier));
    sh.emplace_back("listed_pipelines", Value(static_cast<std::int64_t>(report.listed_pipelines)));
    sh.emplace_back("skipped_pipelines", Value(static_cast<std::int64_t>(report.skipped_pipelines)));
    sh.emplace_back("replayed_pipelines", Value(static_cast<std::int64_t>(report.replayed_pipelines)));
    sh.emplace_back("unmade_pipelines", Value(static_cast<std::int64_t>(report.unmade_pipelines)));
    sh.emplace_back("left_pipelines", Value(static_cast<std::int64_t>(report.left_pipelines)));
    sh.emplace_back("replay_in_play", Value(report.replay_in_play));
    sh.emplace_back("replay_pauses", Value(static_cast<std::int64_t>(report.replay_pauses)));
    sh.emplace_back("replay_lanes", Value(static_cast<std::int64_t>(report.replay_lanes)));
    sh.emplace_back("other_tier_pipelines", Value(static_cast<std::int64_t>(report.other_tier_pipelines)));
    sh.emplace_back("pack_misses", Value(static_cast<std::int64_t>(report.pack_misses)));
    sh.emplace_back("threaded_pipelines", Value(static_cast<std::int64_t>(report.threaded_pipelines)));
    sh.emplace_back("threaded_pipelines_late", Value(static_cast<std::int64_t>(report.threaded_pipelines_late)));
    sh.emplace_back("threaded_stages", Value(static_cast<std::int64_t>(report.threaded_stages)));
    sh.emplace_back("switched_pipelines", Value(static_cast<std::int64_t>(report.switched_pipelines)));
    o.emplace_back("shaders", Value(std::move(sh)));
    o.emplace_back("clips", Value(core::json::Object{{"derived_at_load", Value(static_cast<std::int64_t>(report.clips_derived_at_load))}}));
    o.emplace_back("assets", Value(core::json::Object{{"opened_beside", Value(report.assets_opened_beside)}, {"lists_read", Value(static_cast<std::int64_t>(report.asset_lists_read))}}));
    o.emplace_back("content", Value(core::json::Object{{"manifests_read", Value(static_cast<std::int64_t>(report.manifests_read))}}));
    if (const Report::DerivedUse& d = report.derived; d.counted)
        o.emplace_back("derived", Value(core::json::Object{{"made", Value(static_cast<std::int64_t>(d.made))}, {"made_ms", Value(d.made_ms)}, {"thrown_before", Value(static_cast<std::int64_t>(d.thrown_before))},
                                                          {"used", Value(static_cast<std::int64_t>(d.used))}, {"used_bytes", Value(static_cast<std::int64_t>(d.used_bytes))},
                                                          {"kept_bytes", Value(static_cast<std::int64_t>(d.kept_bytes))}, {"limit_bytes", Value(static_cast<std::int64_t>(d.limit))},
                                                          {"over_limit", Value(d.limit != 0 && d.kept_bytes > d.limit)}}));
    core::json::Object up;
    up.emplace_back("batches", Value(static_cast<std::int64_t>(report.upload_batches)));
    up.emplace_back("in_flight_peak_bytes", Value(static_cast<std::int64_t>(report.upload_in_flight_peak)));
    up.emplace_back("cap_waits", Value(static_cast<std::int64_t>(report.upload_cap_waits)));
    up.emplace_back("creates_with_data", Value(static_cast<std::int64_t>(report.upload_creates)));
    up.emplace_back("dropped_bytes", Value(static_cast<std::int64_t>(report.upload_dropped)));
    up.emplace_back("store_staging_peak_bytes", Value(static_cast<std::int64_t>(report.store_staging_peak)));
    up.emplace_back("store_staging_waits", Value(static_cast<std::int64_t>(report.store_staging_waits)));
    up.emplace_back("store_staging_uploads", Value(static_cast<std::int64_t>(report.store_staging_uploads)));
    o.emplace_back("uploads", Value(std::move(up)));
    core::json::Object pl;
    pl.emplace_back("frames", Value(static_cast<std::int64_t>(report.play_frames)));
    pl.emplace_back("longest_frame_ms", Value(ms(report.play_longest_frame_ns)));
    pl.emplace_back("longest_frame", Value(static_cast<std::int64_t>(report.play_longest_frame)));
    pl.emplace_back("frame_budget_ms", Value(report.play_frame_budget_ms));
    pl.emplace_back("frames_over_budget", Value(static_cast<std::int64_t>(report.play_frames_over_budget)));
    pl.emplace_back("mips_built", Value(static_cast<std::int64_t>(report.play_mips_built)));
    pl.emplace_back("mips_built_runtime", Value(static_cast<std::int64_t>(report.play_mips_built_runtime)));
    pl.emplace_back("mips_built_by_cause", Value(core::json::Object{
        {"asset_bind", Value(static_cast<std::int64_t>(report.play_mips_asset_bind))},
        {"derivation", Value(static_cast<std::int64_t>(report.play_mips_derivation))},
        {"terrain", Value(static_cast<std::int64_t>(report.play_mips_terrain))},
        {"water", Value(static_cast<std::int64_t>(report.play_mips_water))},
        {"other", Value(static_cast<std::int64_t>(report.play_mips_other))},
        {"runtime_texture", Value(static_cast<std::int64_t>(report.play_mips_built_runtime))}}));
    pl.emplace_back("textures_derived", Value(static_cast<std::int64_t>(report.play_textures_derived)));
    pl.emplace_back("textures_decoded", Value(static_cast<std::int64_t>(report.play_textures_decoded)));
    pl.emplace_back("prefab_binds_async", Value(static_cast<std::int64_t>(report.play_prefab_binds_async)));
    pl.emplace_back("impostors_bound", Value(static_cast<std::int64_t>(report.play_impostors_bound)));
    pl.emplace_back("impostors_made", Value(static_cast<std::int64_t>(report.play_impostors_made)));
    pl.emplace_back("impostors_left", Value(static_cast<std::int64_t>(report.play_impostors_left)));
    pl.emplace_back("prefab_upload_frames", Value(static_cast<std::int64_t>(report.play_prefab_upload_frames)));
    pl.emplace_back("first_frame", Value(static_cast<std::int64_t>(report.play_first_frame)));
    pl.emplace_back("prefab_shown_frame", Value(static_cast<std::int64_t>(report.play_prefab_shown_frame)));
    pl.emplace_back("prefab_hurries", Value(static_cast<std::int64_t>(report.play_prefab_hurries)));
    pl.emplace_back("prefab_hurry_ms", Value(report.play_prefab_hurry_ms));
    pl.emplace_back("prefab_prepared_peak_bytes", Value(static_cast<std::int64_t>(report.play_prefab_prepared_peak_bytes)));
    pl.emplace_back("screen_prefab_held_frames", Value(static_cast<std::int64_t>(report.screen_prefab_held_frames)));
    pl.emplace_back("screen_environment_held_frames", Value(static_cast<std::int64_t>(report.screen_environment_held_frames)));
    pl.emplace_back("worker_jobs", Value(static_cast<std::int64_t>(report.play_worker_jobs)));
    pl.emplace_back("worker_jobs_unfinished", Value(static_cast<std::int64_t>(report.play_worker_jobs_unfinished)));
    pl.emplace_back("rebound_assets", Value(static_cast<std::int64_t>(report.play_rebound_assets)));
    pl.emplace_back("awaited_assets", Value(static_cast<std::int64_t>(report.play_awaited_assets)));
    pl.emplace_back("awaited_frames_peak", Value(static_cast<std::int64_t>(report.play_awaited_frames_peak)));
    pl.emplace_back("bound_ahead_bytes", Value(static_cast<std::int64_t>(report.play_bound_ahead_bytes)));
    pl.emplace_back("upscaler", Value(report.play_upscaler));
    pl.emplace_back("store_waiting_peak", Value(static_cast<std::int64_t>(report.play_store_waiting_peak)));
    pl.emplace_back("environment_bake_frames", Value(static_cast<std::int64_t>(report.play_environment_bake_frames)));
    pl.emplace_back("environment_bake_work_peak", Value(static_cast<std::int64_t>(report.play_environment_bake_work_peak)));
    pl.emplace_back("environment_bake_work_budget", Value(static_cast<std::int64_t>(report.play_environment_bake_work_budget)));
    pl.emplace_back("environment_bakes", Value(static_cast<std::int64_t>(report.play_environment_bakes)));
    pl.emplace_back("store_waiting_frames", Value(static_cast<std::int64_t>(report.play_store_waiting_frames)));
    pl.emplace_back("built_objects", Value(static_cast<std::int64_t>(report.play_built_objects)));
    pl.emplace_back("built_on_frame", Value(static_cast<std::int64_t>(report.play_built_on_frame)));
    pl.emplace_back("build_frames", Value(static_cast<std::int64_t>(report.play_build_frames)));
    pl.emplace_back("hitches", Value(static_cast<std::int64_t>(report.play_hitches)));
    core::json::Array built;
    for (const LateObject& lo : report.play_built)
        built.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(lo.frame))}, {"kind", Value(lo.kind)}, {"name", Value(lo.name)}, {"cause", Value(lo.cause)},
                                              {"thread", Value(static_cast<std::int64_t>(lo.thread))}, {"on_frame_thread", Value(lo.on_frame_thread)}});
    pl.emplace_back("built", Value(std::move(built)));
    pl.emplace_back("gpu_waits", Value(static_cast<std::int64_t>(report.play_gpu_waits)));
    pl.emplace_back("readback_waits", Value(static_cast<std::int64_t>(report.play_readback_waits)));
    pl.emplace_back("screen_image_held_frames", Value(static_cast<std::int64_t>(report.screen_image_held_frames)));
    pl.emplace_back("screen_image_held_ms", Value(report.screen_image_held_ms));
    core::json::Array waited;
    for (const auto& [frame, waits] : report.play_gpu_wait_frames) waited.emplace_back(core::json::Object{{"frame", Value(static_cast<std::int64_t>(frame))}, {"waits", Value(static_cast<std::int64_t>(waits))}});
    pl.emplace_back("gpu_wait_frames", Value(std::move(waited)));
    pl.emplace_back("creates_with_data", Value(static_cast<std::int64_t>(report.play_creates_with_data)));
    pl.emplace_back("ui_images_uploaded", Value(static_cast<std::int64_t>(report.play_ui_images_uploaded)));
    pl.emplace_back("ui_image_copies", Value(static_cast<std::int64_t>(report.play_ui_image_copies)));
    pl.emplace_back("ui_image_repaints_skipped", Value(static_cast<std::int64_t>(report.play_ui_image_repaints_skipped)));
    pl.emplace_back("ui_image_copy_bytes_per_frame", Value(static_cast<std::int64_t>(report.ui_image_copy_bytes_per_frame)));
    pl.emplace_back("ui_image_staging_bytes", Value(static_cast<std::int64_t>(report.ui_image_staging_bytes)));
    pl.emplace_back("glyphs_rasterised_on_frame", Value(static_cast<std::int64_t>(report.play_glyphs_rasterised_on_frame)));
    pl.emplace_back("font_files_read_on_frame", Value(static_cast<std::int64_t>(report.play_font_files_read_on_frame)));
    pl.emplace_back("picture_glyphs_rasterised", Value(static_cast<std::int64_t>(report.play_picture_glyphs_rasterised)));
    pl.emplace_back("picture_font_files_read", Value(static_cast<std::int64_t>(report.play_picture_font_files_read)));
    pl.emplace_back("text_wait_frames", Value(static_cast<std::int64_t>(report.play_text_wait_frames)));
    pl.emplace_back("text_wait_first", Value(static_cast<std::int64_t>(report.play_text_wait_first)));
    pl.emplace_back("text_wait_last", Value(static_cast<std::int64_t>(report.play_text_wait_last)));
    pl.emplace_back("glyphs_rasterised_on_jobs", Value(static_cast<std::int64_t>(report.play_glyphs_rasterised_on_jobs)));
    pl.emplace_back("font_files_read_on_jobs", Value(static_cast<std::int64_t>(report.play_font_files_read_on_jobs)));
    pl.emplace_back("screen_glyph_held_frames", Value(static_cast<std::int64_t>(report.screen_glyph_held_frames)));
    pl.emplace_back("screen_glyph_held_ms", Value(report.screen_glyph_held_ms));
    o.emplace_back("play", Value(std::move(pl)));
    core::json::Object pc;
    pc.emplace_back("folder", Value(report.pipeline_cache));
    pc.emplace_back("archives", Value(static_cast<std::int64_t>(report.pipeline_archives)));
    pc.emplace_back("ignored", Value(static_cast<std::int64_t>(report.pipeline_archives_ignored)));
    pc.emplace_back("keys", Value(static_cast<std::int64_t>(report.pipeline_archive_keys)));
    pc.emplace_back("hits", Value(static_cast<std::int64_t>(report.pipeline_hits)));
    pc.emplace_back("misses", Value(static_cast<std::int64_t>(report.pipeline_misses)));
    o.emplace_back("pipeline_cache", Value(std::move(pc)));
    char utc[21];
    platform::format_utc(platform::wall_ns() - (platform::monotonic_ns() - platform::process_start_ns()), utc);
    o.emplace_back("process_start_utc", Value(std::string(utc)));
    core::json::Array events;
    for (const StartupEvent& e : report.startup) events.emplace_back(core::json::Object{{"name", Value(e.name)}, {"ms", Value(ms(e.ns))}});
    o.emplace_back("events", Value(std::move(events)));
    // a built game: what its check had hashed at the marks that matter for the start (manual 28, "Verified as read")
    if (report.verification.type() == core::json::Type::Object && !report.verification.as_object().empty()) o.emplace_back("verification", report.verification);
    // the first pixel: the window shown with its first frame presented, else the first frame of a run without a window
    const StartupEvent* pixel = find(report.startup, "window_shown");
    const char* source = pixel != nullptr ? "window" : "render";
    // a window shown before it has a surface (Android) has its first pixel with the first frame
    if (const StartupEvent* frame = find(report.startup, "first_frame_presented"); frame != nullptr && (pixel == nullptr || frame->ns > pixel->ns)) pixel = frame;
    if (pixel != nullptr) {
        o.emplace_back("first_pixel_ms", Value(ms(pixel->ns)));
        o.emplace_back("first_pixel_source", Value(source));
        if (const StartupEvent* logo = find(report.startup, "logos_drawn"); logo != nullptr) o.emplace_back("first_logo_ms", Value(ms(std::max(logo->ns, pixel->ns))));
    }
    if (report.window_known) {
        // what the window system said of the window when its first input was handled
        core::json::Object w;
        w.emplace_back("visible", Value(report.window.visible));
        w.emplace_back("key", Value(report.window.key));
        w.emplace_back("active", Value(report.window.app_active));
        w.emplace_back("occluded", Value(report.window.occluded));
        w.emplace_back("width", Value(static_cast<std::int64_t>(report.window.width)));
        w.emplace_back("height", Value(static_cast<std::int64_t>(report.window.height)));
        w.emplace_back("scale", Value(static_cast<double>(report.window.scale)));
        w.emplace_back("display", Value(report.window.display));
        core::json::Array safe;
        for (const float v : {report.window.safe_area.left, report.window.safe_area.top, report.window.safe_area.right, report.window.safe_area.bottom}) safe.emplace_back(static_cast<double>(v));
        w.emplace_back("safe_area", Value(std::move(safe)));
        w.emplace_back("orientation", Value(static_cast<std::int64_t>(report.window.orientation)));
        o.emplace_back("window_state", Value(std::move(w)));
    }
    if (report.simulated_safe_area) {
        // --safe-insets: what Screen.SafeArea took off the window, left, top, right, bottom in points
        const platform::SafeArea& a = *report.simulated_safe_area;
        core::json::Array safe;
        for (const float v : {a.left, a.top, a.right, a.bottom}) safe.emplace_back(static_cast<double>(v));
        o.emplace_back("simulated_safe_area", Value(std::move(safe)));
    }
    if (report.drawable_width != 0) {
        // the game window's drawable when it was shown or the offscreen target: pixels, pixels per point, the drawable scale asked for
        core::json::Object d{{"width", Value(static_cast<std::int64_t>(report.drawable_width))}, {"height", Value(static_cast<std::int64_t>(report.drawable_height))},
                             {"pixels_per_point", Value(static_cast<double>(report.drawable_pixels_per_point))}, {"drawable_scale", Value(static_cast<double>(report.drawable_scale))}};
        if (report.screen_scale > 0) {
            d.emplace_back("screen_scale", Value(report.screen_scale));
            d.emplace_back("screen_native_scale", Value(report.screen_native_scale));
        }
        o.emplace_back("drawable", Value(std::move(d)));
    }
    core::json::Object t;
    t.emplace_back("drawables_first", Value(static_cast<std::int64_t>(report.drawables_first)));
    t.emplace_back("drawables_last", Value(static_cast<std::int64_t>(report.drawables_last)));
    t.emplace_back("system_shared_events_first", Value(static_cast<std::int64_t>(report.system_shared_events_first)));
    t.emplace_back("system_shared_events_last", Value(static_cast<std::int64_t>(report.system_shared_events_last)));
    o.emplace_back("timeline", Value(std::move(t)));
    return Value(std::move(o));
}

}  // namespace jage::player::startup
