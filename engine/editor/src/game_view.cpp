#include "edit_step.hpp"
#include "jage/core/profile_stream.hpp"
#include "sequence_preview.hpp"
// The Game View: an embedded player::Host on the editor's device, its presets and choices, the Game tab and the game.* commands.
#include "jage/editor/game_view.hpp"
#include "jage/editor/volume_editor.hpp"
#include "jage/editor/preferences.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <utility>

#include "jage/animation/rewind.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/csg/body.hpp"
#include "jage/csg/brush.hpp"
#include "jage/csg/render.hpp"
#include "jage/water/water.hpp"
#include "jage/scene/asset_users.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/viewport.hpp"
#include "color_picker.hpp"
#include "id_pass.hpp"
#include "why_frame.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/inject.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/annotate_draft.hpp"
#include "jage/player/derive_ahead.hpp"
#include "jage/player/player.hpp"
#include "jage/rhi/pipeline_recording.hpp"
#include "jage/scripting/host.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/renderer/components.hpp"
#include "jage/renderer/impostors_beside.hpp"
#include "jage/renderer/quality_settings.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "jage/renderer/renderer_settings.hpp"
#include "jage/renderer/project_assets.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/ui/choices.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/window_host.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kStateKey = "editor.game_view";
constexpr std::uint32_t kProjectWidth = 1280, kProjectHeight = 720;  // the player's default size when project.json names none

Value number(double v) { return Value(v); }
Value number(float v) { return Value(static_cast<double>(v)); }
Value whole(std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); }

GamePreset make(std::string name, std::string kind, std::uint32_t w, std::uint32_t h, float dpi = 1, std::string orientation = {}) {
    GamePreset p;
    p.name = std::move(name);
    p.kind = std::move(kind);
    p.width = w;
    p.height = h;
    p.dpi_scale = dpi;
    p.orientation = std::move(orientation);
    p.builtin = true;
    return p;
}

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept { return (h ^ v) * 1099511628211ull; }
bool runs_code(std::string_view project) { return scripting::project_has_code(project) || !player::project_game_code(project).modules.empty(); }
// an enabled camera that draws to the screen, prefab instances included
bool any_screen_camera(ecs::World& world) {
    for (const renderer::CameraEntry& c : renderer::cameras_in_render_order(world)) if (c.camera.target_texture.id == 0) return true;
    return false;
}
std::uint64_t bits(float f) noexcept { std::uint32_t u = 0; std::memcpy(&u, &f, sizeof u); return u; }

// a scene UI document of the presented world that still animates
bool documents_animate(const ecs::World* world) {
    if (world == nullptr) return false;
    for (const scripting::bindings::UiDocumentInfo& d : scripting::bindings::ui_documents()) {
        if (d.world != world->id()) continue;
        if (const ui::Document* doc = scripting::bindings::ui_document(d.document); doc != nullptr && doc->has_active_transitions()) return true;
    }
    return false;
}
}  // namespace

void project_size(Session& s, std::uint32_t& w, std::uint32_t& h) {
    w = kProjectWidth;
    h = kProjectHeight;
    if (!s.has_project()) return;
    if (const Value* pl = s.project()->settings().find("player")) {
        if (const Value* v = pl->find("default_width"); v != nullptr && v->is_number() && v->as_int() > 0) w = static_cast<std::uint32_t>(v->as_int());
        if (const Value* v = pl->find("default_height"); v != nullptr && v->is_number() && v->as_int() > 0) h = static_cast<std::uint32_t>(v->as_int());
    }
}

const std::vector<GamePreset>& builtin_game_presets() {
    static const std::vector<GamePreset> list = [] {
        std::vector<GamePreset> l;
        l.push_back(make("Free", "free", 0, 0));
        l.push_back(make("16:9", "aspect", 16, 9));
        l.push_back(make("16:10", "aspect", 16, 10));
        l.push_back(make("4:3", "aspect", 4, 3));
        l.push_back(make("21:9", "aspect", 21, 9));
        l.push_back(make("9:16", "aspect", 9, 16, 1, "portrait"));
        l.push_back(make("3:4", "aspect", 3, 4, 1, "portrait"));
        l.push_back(make("Project", "resolution", 0, 0));
        l.push_back(make("1280x720", "resolution", 1280, 720));
        l.push_back(make("1920x1080", "resolution", 1920, 1080));
        l.push_back(make("2560x1440", "resolution", 2560, 1440));
        l.push_back(make("3840x2160", "resolution", 3840, 2160));
        GamePreset phone = make("Phone", "resolution", 1080, 2400, 2.625f, "portrait");
        phone.safe_insets = platform::SafeArea{0, 24, 0, 16};
        l.push_back(phone);
        l.push_back(make("Tablet", "resolution", 1600, 2560, 2, "portrait"));
        return l;
    }();
    return list;
}

Value preset_json(const GamePreset& p) {
    Object o;
    o.emplace_back("name", Value(p.name));
    o.emplace_back("kind", Value(p.kind));
    o.emplace_back("width", whole(p.width));
    o.emplace_back("height", whole(p.height));
    o.emplace_back("dpi_scale", number(p.dpi_scale));
    Object safe;
    safe.emplace_back("left", number(p.safe_insets.left));
    safe.emplace_back("top", number(p.safe_insets.top));
    safe.emplace_back("right", number(p.safe_insets.right));
    safe.emplace_back("bottom", number(p.safe_insets.bottom));
    o.emplace_back("safe_insets", Value(std::move(safe)));
    o.emplace_back("orientation", Value(p.orientation));
    o.emplace_back("builtin", Value(p.builtin));
    return Value(std::move(o));
}

bool preset_from_json(const Value& v, GamePreset& out, std::string& error) {
    if (v.type() != Type::Object) { error = "a preset is an object"; return false; }
    GamePreset p;
    if (const Value* n = v.find("name"); n != nullptr && n->type() == Type::String) p.name = n->as_string();
    if (p.name.empty() || p.name.size() > 64) { error = "a preset needs a name of 1 to 64 characters"; return false; }
    if (const Value* k = v.find("kind"); k != nullptr && k->type() == Type::String) p.kind = k->as_string();
    if (p.kind != "free" && p.kind != "aspect" && p.kind != "resolution") { error = "kind is free, aspect or resolution"; return false; }
    const auto read_whole = [&](const char* key, std::uint32_t& to) {
        const Value* x = v.find(key);
        if (x == nullptr) return true;
        if (!x->is_number() || x->as_double() < 1 || x->as_double() > 16384) { error = std::string(key) + " is a whole number from 1 to 16384"; return false; }
        to = static_cast<std::uint32_t>(x->as_double());
        return true;
    };
    if (!read_whole("width", p.width) || !read_whole("height", p.height)) return false;
    if (p.kind != "free" && (p.width == 0 || p.height == 0)) { error = "an aspect or resolution preset needs width and height"; return false; }
    if (p.kind == "resolution" && (p.width > 8192 || p.height > 8192)) { error = "a resolution preset is at most 8192 pixels a side"; return false; }
    if (const Value* d = v.find("dpi_scale"); d != nullptr) {
        if (!d->is_number() || !(d->as_double() >= 0.25 && d->as_double() <= 8)) { error = "dpi_scale is from 0.25 to 8"; return false; }
        p.dpi_scale = static_cast<float>(d->as_double());
    }
    if (const Value* safe = v.find("safe_insets"); safe != nullptr && safe->type() == Type::Object) {
        for (const auto& [key, to] : {std::pair<const char*, float*>{"left", &p.safe_insets.left}, {"top", &p.safe_insets.top}, {"right", &p.safe_insets.right}, {"bottom", &p.safe_insets.bottom}})
            if (const Value* x = safe->find(key); x != nullptr && x->is_number() && x->as_double() >= 0) *to = static_cast<float>(x->as_double());
    }
    if (const Value* o = v.find("orientation"); o != nullptr && o->type() == Type::String) p.orientation = o->as_string();
    if (!p.orientation.empty() && p.orientation != "portrait" && p.orientation != "landscape") { error = "orientation is portrait or landscape"; return false; }
    out = std::move(p);
    return true;
}

// ---- the view ---------------------------------------------------------------------------------

GameView::GameView(Session& session) : s_(session) {
    hook_ = s_.add_view_hook([this](Session::ViewEvent e) { on_view_event(e); });
    load_choices();
    choices_project_ = s_.project_revision();
}

GameView::~GameView() {
    end_recording(true);
    renderer::stop_stencil_scans();  // before the job pool stops, which waits for a scan job
    s_.remove_view_hook(hook_);
    release();
    renderer::ImpostorsBeside::finish_closed();
    if (gate_closed_) { scripting::bindings::set_input_closed(false); scripting::bindings::hold_cursor(false); gate_closed_ = false; }
    // the services keep no pointer to the session's database past the view that bound it
    if (s_.assets() != nullptr && scripting::bindings::bound_assets() == s_.assets() && !s_.playing()) scripting::bindings::bind_assets(nullptr);
    renderer_start_.reset();
    first_picture_.reset();
    own_device_.reset();
    if (started_jobs_ && jobs::started()) jobs::stop();
}

void GameView::own_open(void* user) {
    auto* v = static_cast<GameView*>(user);
    if (v->own_open_) return;
    v->device_->begin_frame();
    v->own_open_ = true;
}

void GameView::own_end(void* user) {
    auto* v = static_cast<GameView*>(user);
    if (!v->own_open_) return;
    v->device_->end_frame();
    v->own_open_ = false;
}

void GameView::use_device(rhi::Device* device, FrameOwner owner) {
    if (device == device_ && owner.open == owner_.open && owner.user == owner_.user) return;
    end_recording(true);
    release();
    renderer_start_.reset();
    first_picture_.reset();
    id_programs_.reset();  // release() keeps them without a host
    own_device_.reset();
    own_open_ = false;
    error_.clear();
    device_ = device;
    owner_ = owner;
}

void GameView::set_visible(bool visible) {
    if (visible == visible_) return;
    visible_ = visible;
    if (!visible_ && focused_) (void)set_focus(false);
    if (visible_) error_.clear();  // a tab shown again asks for its host again
}

void GameView::set_window(platform::WindowId window, float pixels_per_point) {
    if (window != window_) {
        if (focused_) (void)set_focus(false);
        window_ = window;
        if (host_) host_->set_window(window);
        bound_w_ = bound_h_ = 0;  // the services read the new window from the next apply_size
    }
    window_scale_ = pixels_per_point > 0 ? pixels_per_point : 1.0f;
}

void GameView::set_area(float x, float y, float width, float height) {
    area_x_ = x;
    area_y_ = y;
    area_w_ = std::max(0.0f, width);
    area_h_ = std::max(0.0f, height);
}

std::vector<GamePreset> GameView::presets() const {
    std::vector<GamePreset> all = builtin_game_presets();
    all.insert(all.end(), user_presets_.begin(), user_presets_.end());
    return all;
}

const GamePreset& GameView::preset() const {
    if (override_) return *override_;
    for (const GamePreset& p : user_presets_) if (p.name == chosen_) return p;
    for (const GamePreset& p : builtin_game_presets()) if (p.name == chosen_) return p;
    return builtin_game_presets().front();
}

void GameView::set_override(const GamePreset* preset) {
    if (preset != nullptr) override_ = *preset; else override_.reset();
    drawn_ = false;
}

bool GameView::cut_camera(std::string& error) {
    if (!host_ || host_->renderer() == nullptr) { error = "the Game View has drawn no frame: open the Game tab or run game.render first"; return false; }
    host_->renderer()->cut_camera();
    drawn_ = false;
    return true;
}

void GameView::pan(float dx, float dy) {
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    const float over_x = std::max(0.0f, static_cast<float>(tw) / window_scale_ - area_w_) / 2, over_y = std::max(0.0f, static_cast<float>(th) / window_scale_ - area_h_) / 2;
    const bool pans = one_to_one_ && preset().kind == "resolution" && has_area();
    pan_x_ = pans ? std::clamp(pan_x_ + dx, -over_x, over_x) : 0.0f;
    pan_y_ = pans ? std::clamp(pan_y_ + dy, -over_y, over_y) : 0.0f;
}

bool GameView::choose(std::string_view name, std::string& error) {
    sync_choices();
    for (const GamePreset& p : presets()) {
        if (p.name != name) continue;
        chosen_ = p.name;
        save_choices();
        return true;
    }
    error = "no preset named " + std::string(name) + ": game.presets lists them";
    return false;
}

bool GameView::add_preset(const GamePreset& preset, std::string& error) {
    sync_choices();
    for (const GamePreset& p : builtin_game_presets()) if (p.name == preset.name) { error = "a built-in preset is named " + preset.name; return false; }
    GamePreset p = preset;
    p.builtin = false;
    const auto it = std::find_if(user_presets_.begin(), user_presets_.end(), [&](const GamePreset& u) { return u.name == p.name; });
    if (it != user_presets_.end()) *it = std::move(p); else user_presets_.push_back(std::move(p));
    save_choices();
    return true;
}

bool GameView::remove_preset(std::string_view name, std::string& error) {
    sync_choices();
    const auto it = std::find_if(user_presets_.begin(), user_presets_.end(), [&](const GamePreset& u) { return u.name == name; });
    if (it == user_presets_.end()) { error = "no preset of the user is named " + std::string(name); return false; }
    user_presets_.erase(it);
    if (chosen_ == name) chosen_ = builtin_game_presets().front().name;
    save_choices();
    return true;
}

void GameView::set_user_presets(std::vector<GamePreset> presets, std::string_view chosen) {
    sync_choices();
    user_presets_ = std::move(presets);
    chosen_ = std::string(chosen);
    save_choices();
}

bool GameView::configure(const Value& params, std::string& error) {
    sync_choices();
    for (const char* key : {"preset", "source", "zoom", "profile", "tier"})
        if (const Value* v = params.find(key); v != nullptr && v->type() != Type::String) { error = std::string(key) + " is text"; return false; }
    for (const char* key : {"statistics", "show_on_play", "focus_on_play", "select", "interact"})
        if (const Value* v = params.find(key); v != nullptr && v->type() != Type::Bool) { error = std::string(key) + " is true or false"; return false; }
    for (const char* key : {"pan_x", "pan_y"})
        if (const Value* v = params.find(key); v != nullptr && !v->is_number()) { error = std::string(key) + " is a number of window points"; return false; }
    if (params.find("select") && params.find("select")->as_bool() && params.find("interact") && params.find("interact")->as_bool()) {
        error = "choose Select or Interact";
        return false;
    }
    if (const Value* v = params.find("preset"); v != nullptr && !choose(v->as_string(), error)) return false;
    if (const Value* v = params.find("source")) {
        if (v->as_string() != "game" && v->as_string() != "splash") { error = "source is game or splash"; return false; }
        source_ = v->as_string();
        if (source_ == "splash" && focused_) (void)set_focus(false);
    }
    if (const Value* v = params.find("zoom")) {
        if (v->as_string() != "fit" && v->as_string() != "1:1") { error = "zoom is fit or 1:1"; return false; }
        one_to_one_ = v->as_string() == "1:1";
        pan_x_ = pan_y_ = 0;
    }
    if (params.find("pan_x") != nullptr || params.find("pan_y") != nullptr) {
        pan_x_ = pan_y_ = 0;
        pan(params.find("pan_x") != nullptr ? static_cast<float>(params.find("pan_x")->as_double()) : 0.0f, params.find("pan_y") != nullptr ? static_cast<float>(params.find("pan_y")->as_double()) : 0.0f);
    }
    if (const Value* v = params.find("statistics")) statistics_ = v->as_bool();
    if (const Value* v = params.find("show_on_play")) show_on_play_ = v->as_bool();
    if (const Value* v = params.find("focus_on_play")) focus_on_play_ = v->as_bool();
    if (const Value* v = params.find("select")) {
        select_ = v->as_bool();
        if (select_) {
            set_interact(false);
            (void)set_focus(false);
        } else ids_.clear();
    }
    if (const Value* v = params.find("interact")) set_interact(v->as_bool());
    if (const Value* v = params.find("profile")) {
        const std::string profile = v->as_string();
        if (!profile.empty() && s_.has_project()) {
            bool known = profile == "desktop";
            for (const scene::Profile& p : s_.project()->profiles()) known = known || p.name == profile;
            if (!known) { error = "the project has no profile " + profile; return false; }
        }
        if (profile != profile_) { profile_ = profile; release(); }  // a profile is the host's from its start
    }
    if (const Value* v = params.find("tier")) {
        tier_ = v->as_string();
        if (host_ && !tier_.empty()) host_->request_quality(tier_);
    }
    drawn_ = false;
    save_choices();
    return true;
}

void GameView::save_choices() {
    sync_choices();
    Object o;
    o.emplace_back("preset", Value(chosen_));
    o.emplace_back("source", Value(source_));
    o.emplace_back("zoom", Value(one_to_one_ ? "1:1" : "fit"));
    o.emplace_back("statistics", Value(statistics_));
    o.emplace_back("show_on_play", Value(show_on_play_));
    o.emplace_back("focus_on_play", Value(focus_on_play_));
    if (!profile_.empty()) o.emplace_back("profile", Value(profile_));
    if (!tier_.empty()) o.emplace_back("tier", Value(tier_));
    Array user;
    for (const GamePreset& p : user_presets_) user.push_back(preset_json(p));
    o.emplace_back("presets", Value(std::move(user)));
    s_.game_view = Value(std::move(o));
    std::string error;
    if (s_.has_project() && !s_.save_preferences(error)) s_.log(core::Severity::Warning, "editor", error);
}

void GameView::reset_choices() {
    user_presets_.clear();
    chosen_ = builtin_game_presets().front().name;
    source_ = "game";
    select_ = interact_ = one_to_one_ = statistics_ = false;
    show_on_play_ = focus_on_play_ = true;
    profile_.clear();
    tier_.clear();
    pan_x_ = pan_y_ = 0;
}

// A view made before its project opened (EditorApp::init) never writes another project's choices over this one's.
void GameView::sync_choices() {
    if (choices_project_ == s_.project_revision()) return;
    reset_choices();
    load_choices();
    choices_project_ = s_.project_revision();
}

void GameView::load_choices() {
    const Value& g = s_.game_view;
    if (g.type() != Type::Object) return;
    if (const Value* v = g.find("presets"); v != nullptr && v->type() == Type::Array)
        for (const Value& p : v->as_array()) { GamePreset preset; std::string error; if (preset_from_json(p, preset, error)) user_presets_.push_back(std::move(preset)); }
    if (const Value* v = g.find("preset"); v != nullptr && v->type() == Type::String) {
        chosen_ = v->as_string();
        bool known = false;
        for (const GamePreset& p : presets()) known = known || p.name == chosen_;
        if (!known) chosen_ = builtin_game_presets().front().name;
    }
    if (const Value* v = g.find("source"); v != nullptr && (v->as_string() == "game" || v->as_string() == "splash")) source_ = v->as_string();
    if (const Value* v = g.find("zoom"); v != nullptr) one_to_one_ = v->as_string() == "1:1";
    if (const Value* v = g.find("statistics"); v != nullptr && v->type() == Type::Bool) statistics_ = v->as_bool();
    if (const Value* v = g.find("show_on_play"); v != nullptr && v->type() == Type::Bool) show_on_play_ = v->as_bool();
    if (const Value* v = g.find("focus_on_play"); v != nullptr && v->type() == Type::Bool) focus_on_play_ = v->as_bool();
    if (const Value* v = g.find("profile"); v != nullptr && v->type() == Type::String) profile_ = v->as_string();
    if (const Value* v = g.find("tier"); v != nullptr && v->type() == Type::String) tier_ = v->as_string();
}

void GameView::target_size(std::uint32_t& width, std::uint32_t& height, float& scale) const {
    const GamePreset& p = preset();
    if (p.kind == "resolution") {
        if (p.width == 0 || p.height == 0) { project_size(const_cast<Session&>(s_), width, height); scale = 1; return; }
        width = p.width;
        height = p.height;
        scale = p.dpi_scale > 0 ? p.dpi_scale : 1.0f;
        return;
    }
    // a tab never shown (headless, commands) takes the project's size
    float w = 0, h = 0;
    if (has_area()) { w = area_w_ * window_scale_; h = area_h_ * window_scale_; scale = window_scale_; }
    else { std::uint32_t pw = 0, ph = 0; project_size(const_cast<Session&>(s_), pw, ph); w = static_cast<float>(pw); h = static_cast<float>(ph); scale = 1; }
    if (p.kind == "aspect" && p.width > 0 && p.height > 0) {
        const float ratio = static_cast<float>(p.width) / static_cast<float>(p.height);
        if (w / std::max(1.0f, h) > ratio) w = h * ratio; else h = w / ratio;
    }
    width = std::clamp(core::saturate_cast<std::uint32_t>(std::round(w)), 8u, 8192u);
    height = std::clamp(core::saturate_cast<std::uint32_t>(std::round(h)), 8u, 8192u);
}

GameView::Placement GameView::placement() const {
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    if (!has_area()) return Placement{0, 0, static_cast<float>(tw) / scale, static_cast<float>(th) / scale};
    const float ws = window_scale_;
    float w = static_cast<float>(tw) / ws, h = static_cast<float>(th) / ws;  // one texel a pixel
    if (preset().kind == "resolution" && !one_to_one_) {
        const float fit = std::min(area_w_ / w, area_h_ / h);
        w *= fit;
        h *= fit;
    }
    // centred on whole pixels, so a 1:1 image samples one texel a pixel; a 1:1 image larger than the tab moves by its pan
    const float px = one_to_one_ ? pan_x_ : 0.0f, py = one_to_one_ ? pan_y_ : 0.0f;
    const float x = std::round((area_x_ + (area_w_ - w) / 2 + px) * ws) / ws, y = std::round((area_y_ + (area_h_ - h) / 2 + py) * ws) / ws;
    return Placement{x, y, w, h};
}

namespace {
renderer::ImpostorWork impostors_of(player::Host* host) {
    const renderer::Renderer* r = host != nullptr ? host->renderer() : nullptr;
    const renderer::ImpostorsBeside* beside = r != nullptr ? r->impostors_beside() : nullptr;
    return beside != nullptr ? beside->work() : renderer::ImpostorWork{};
}
}  // namespace

std::uint64_t GameView::edit_key() const {
    std::uint64_t h = 1469598103934665603ull;
    Session& s = const_cast<Session&>(s_);
    const OpenDocument* d = s.active();
    h = mix(h, reinterpret_cast<std::uintptr_t>(d != nullptr ? d->doc.get() : nullptr));
    h = mix(h, d != nullptr && d->undo != nullptr ? d->undo->sequence() : 0);
    h = mix(h, s.project_revision());
    const auto preview = sequence_preview(s);
    h = mix(mix(h, preview.revision), preview.time_ns);
    h = mix(h, s.asset_change_serial());
    h = mix(h, water::water_asset_revision());
    h = mix(h, s.assets_revision());
    h = mix(h, s.texts_revision());
    h = mix(h, s.volumes_revision());
    h = mix(h, s.particle_asset_change_serial());
    h = mix(h, s.shader_globals_revision());
    h = mix(h, s.renderer_features_revision());
    h = mix(h, impostors_of(host_.get()).bound);
    const renderer::QualitySettings& quality = s_.game_quality();
    h = mix(mix(h, quality.generation()), quality.change_pending() ? 1u : 0u);
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    h = mix(h, tw);
    h = mix(h, th);
    h = mix(h, bits(scale));
    return mix(h, world_key_);
}

// A changed asset is on its way: its index is being written or read, it is not bound yet, or no draw has shown it.
bool GameView::asset_changes() const {
    if (s_.writing_assets() || assets_seen_ != s_.assets_written()) return true;
    if (const renderer::Renderer* r = host_->renderer(); r != nullptr && r->tool_textures_seen() != renderer::tool_textures_version()) return true;
    const player::Host::ReplacedAssets a = host_->replaced_assets();
    return a.replacing != 0 || a.replaced != replaced_drawn_;
}

std::string_view GameView::awake() const {
    if (source_ != "game" || !visible_ || !s_.has_project() || waits_for_play()) return {};
    if (std::size_t done = 0, total = 0; !host_ && !s_.playing() && scene_view(s_).preparing(done, total)) return {};
    if (renderer_starts()) return {};  // its end wakes the window
    if (!host_) return error_.empty() || error_project_ != s_.project_revision() ? "it has no renderer yet" : "";  // a refused host is asked again for another project
    if (s_.playing()) return "a game plays";
    if (loading_ > 0 || impostors_of(host_.get()).loading > 0) return "assets load";
    if (s_.writing_assets() || assets_seen_ != s_.assets_written()) return "the asset index is written";
    if (asset_changes()) return "an asset changed";
    if (shader_wait_.waiting()) return "shaders are made beside it";
    if (levels_ > 0) return "mesh levels are derived";
    if (!drawn_) return "nothing is drawn yet";
    if (drawn_key_ != edit_key()) return "the content changed";
    if (s_.game_quality().live_change_pending()) return "its graphics settings change";
    if (converging_ > 0) return "the picture converges";
    return documents_animate(current_world()) ? "a document animates" : "";
}

// The hot reloads of the shown world's scene documents so far; all ones without a document (nothing to look at).
std::uint64_t GameView::scene_reloads(const ecs::World* world) {
    if (world == nullptr) return ~std::uint64_t{0};
    std::uint64_t sum = 0;
    bool any = false;
    for (const scripting::bindings::UiDocumentInfo& d : scripting::bindings::ui_documents())
        if (d.world == world->id()) { sum += d.reloads; any = true; }
    return any ? sum : ~std::uint64_t{0};
}

double GameView::look_wait() const {
    if (source_ != "game" || !visible_ || !host_ || s_.playing() || scene_reloads(current_world()) == ~std::uint64_t{0}) return 1e9;
    if (const auto look = scripting::bindings::ui_look_state(); look != scripting::bindings::UiLookState::None) return look == scripting::bindings::UiLookState::Out ? 1.0 / 60 : 0.0;
    return std::max(0.0, static_cast<double>(next_look_ns_ - platform::monotonic_ns()) / 1e9);
}

ecs::World* GameView::current_world() const {
    Session& s = const_cast<Session&>(s_);
    if (s.playing()) return s.world();
    if (waits_for_play()) return nullptr;
    return s.has_project() ? edit_mirror(s).world() : nullptr;
}

void GameView::bind_services() {
    if (!s_.has_project()) return;
    if (scripting::bindings::project_root() != s_.project()->resolved_root()) scripting::bindings::bind_project_root(s_.project()->resolved_root());
    if (s_.assets() != nullptr && scripting::bindings::bound_assets() != s_.assets()) s_.bind_script_assets();
}

bool GameView::preview_renderer_ready() {
    if (!device_ || waits_for_play()) return true;
    if (!renderer_ready()) return false;
    std::string error;
    Want w;
    if (!ensure_host(error) || !want(w, error) || !follow(w, error))
        s_.log(core::Severity::Warning, "sequencer", "the preview has no model renderer: " + error);
    return true;
}

std::uint64_t GameView::played_key() const { return mix(mix(1, s_.plays()), reinterpret_cast<std::uintptr_t>(s_.world())) | 1u; }

bool GameView::want(Want& out, std::string& error) {
    if (s_.playing() && s_.world() != nullptr) {
        out.world = s_.world();
        out.sim = s_.simulation();
        out.document = s_.play_document();
        out.persistent = s_.play_persistent();
        out.playing = true;
        out.key = played_key();
        return true;
    }
    EditMirror& m = edit_mirror(s_);
    if (!m.sync(error)) return false;
    out.world = m.world();
    out.document = m.expanded();
    out.key = m.world() != nullptr ? (m.structure() << 1) : 0;
    // Edit Mode has no clock: the derivations that make render state run once per change, as a player's first frame has them
    if (m.world() != nullptr) {
        const std::uint64_t derived = mix(m.revision(), m.structure());
        if (derived != derived_) {
            csg::update(*m.world(), true);           // carved bodies: their meshes
            csg::update_combines(*m.world(), true);  // greybox combines: their meshes with the slot materials
            derived_ = derived;
        }
    }
    return true;
}

bool GameView::follow(const Want& w, std::string& error) {
    // an import or a re-import while the editor is open: the host's streamer reads the written index
    if (s_.publish_assets(assets_seen_) && !host_->refresh_streamed_assets(error)) s_.log(core::Severity::Warning, "game", error);
    if (w.key != world_key_) {
        host_->set_stream_world(s_.play_streamed());
        if (w.world == nullptr) host_->release_world();
        else if (!host_->retarget(*w.world, w.sim, w.document, w.playing, error, w.persistent)) return false;
        world_key_ = w.key;
        ++stats_.retargets;
        drawn_ = false;
        binding_ = ~std::uint64_t{0};
        particle_changes_seen_ = s_.particle_asset_change_serial();
        greybox_ = {};
        // a scene that left the view: the view's scene assets no entity of the shown world names go at the renderer's next frame start
        const std::uint64_t doc = w.document != nullptr ? core::fnv1a64(w.document->name()) : 0;
        if (w.world != nullptr && document_ != 0 && doc != document_ && host_->renderer() != nullptr) {
            scene::AssetUsers users(host_->renderer()->scene_asset_ids());
            scene::count_asset_users(*w.world, users);
            host_->renderer()->release_unused_assets(users);
            ++stats_.releases;
        }
        document_ = doc;
    }
    const bool due = host_->renderer() != nullptr && host_->renderer()->documents_due() != documents_due_;
    // a rebound .particles.json is bound into the view's own renderer; a document asked for once more has its effects bound since the start
    if (w.playing && w.document != nullptr && s_.assets() != nullptr && host_->renderer() != nullptr && (due || s_.particle_asset_change_serial() != particle_changes_seen_)) {
        const bool changed = s_.particle_asset_change_serial() != particle_changes_seen_;
        std::string bind_error;
        documents_due_ = host_->renderer()->documents_due();
        {
            const auto lock = s_.asset_lock();
            (void)host_->bind_document(*s_.project(), *s_.assets(), *w.document, bind_error, changed);
            for (const auto& doc : w.persistent) (void)host_->bind_document(*s_.project(), *s_.assets(), *doc, bind_error, changed);
        }
        if (!bind_error.empty()) s_.log(core::Severity::Warning, "game", bind_error);
        particle_changes_seen_ = s_.particle_asset_change_serial();
        ++stats_.binds;
    }
    if (!w.playing && w.document != nullptr && s_.assets() != nullptr && host_->renderer() != nullptr) {
        const std::uint64_t binding = edit_mirror(s_).binding();
        if (binding != binding_ || s_.particle_asset_change_serial() != particle_changes_seen_ || due) {
            std::string bind_error;
            documents_due_ = host_->renderer()->documents_due();
            drawn_ = drawn_ && !due;
            {
                const auto lock = s_.asset_lock();
                (void)host_->bind_document(*s_.project(), *s_.assets(), *w.document, bind_error);
            }
            if (!bind_error.empty()) s_.log(core::Severity::Warning, "game", bind_error);
            binding_ = binding;
            particle_changes_seen_ = s_.particle_asset_change_serial();
            volumes_seen_ = s_.volumes_revision();
            volumes_wait_ = false;
            ++stats_.binds;
        }
        if (s_.volumes_revision() != volumes_seen_) {
            volumes_wait_ = !rebind_project_volumes(s_, *host_->renderer(), volumes_seen_);
        }
        bind_greybox_materials(s_, *host_->renderer(), *w.world, nullptr, true, greybox_);
        csg::sync_render(*host_->renderer(), *w.world);
    }
    return true;
}

void GameView::apply_size() {
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    if (tw == bound_w_ && th == bound_h_ && scale == bound_scale_) return;
    bound_w_ = tw;
    bound_h_ = th;
    bound_scale_ = scale;
    if (host_) host_->resize(tw, th, scale);
    scripting::bindings::bind_window(window_, tw, th, scale);
    const GamePreset& p = preset();
    if (p.safe_insets.left > 0 || p.safe_insets.top > 0 || p.safe_insets.right > 0 || p.safe_insets.bottom > 0 || !p.orientation.empty())
        scripting::bindings::set_screen_geometry(p.safe_insets, p.orientation == "portrait" ? platform::ScreenOrientation::Portrait : p.orientation == "landscape" ? platform::ScreenOrientation::LandscapeLeft : platform::ScreenOrientation::Unknown);
    else
        scripting::bindings::clear_screen_geometry();
    drawn_ = false;
    layout_due_ = true;
}

// The game reads the bound window through the view only with play focus; without it the services read nothing (manual 22).
void GameView::apply_input() {
    apply_gate();
    if (!host_) return;
    const bool open = s_.playing() ? focused_ : interact_;
    scripting::bindings::set_focus(open, true);
    if (has_area()) {
        const Placement pl = placement();
        std::uint32_t tw = 0, th = 0;
        float scale = 1;
        target_size(tw, th, scale);
        scripting::bindings::set_pointer_view(pl.x, pl.y, pl.width > 0 ? static_cast<float>(tw) / scale / pl.width : 0.0f);
    } else {
        scripting::bindings::set_pointer_view(0, 0, 0);
    }
}

// An editor (a frame loop) closes the gate in play without play focus whether a Game View host exists or not; a session without
// an editor (jage edit, the Python surface) leaves the bound window to the game.
void GameView::apply_gate() {
    const bool governs = host_ != nullptr || s_.frame_loop;
    if (!governs) {
        if (gate_closed_) { scripting::bindings::set_input_closed(false); scripting::bindings::hold_cursor(false); gate_closed_ = false; }
        return;
    }
    const bool open = host_ != nullptr && (s_.playing() ? focused_ : interact_);
    if (gate_closed_ == !open && scripting::bindings::input_closed() == !open) return;
    scripting::bindings::set_input_closed(!open);
    scripting::bindings::hold_cursor(!open);
    gate_closed_ = !open;
}

void GameView::set_interact(bool on) {
    if (on == interact_) return;
    if (on && select_) { select_ = false; ids_.clear(); }
    interact_ = on;
    if (!interact_) release_ui_states();
    drawn_ = false;
    apply_input();
}

// Interact ends: the shown world's documents drop their hover, focus and presses.
void GameView::release_ui_states() {
    const ecs::World* w = current_world();
    if (w == nullptr) return;
    const std::uint64_t world = w->id();
    const auto lock = scripting::bindings::lock_services();
    for (const scripting::bindings::UiDocumentInfo& d : scripting::bindings::ui_documents())
        if (ui::Document* doc = d.world == world ? scripting::bindings::ui_document(d.document) : nullptr) doc->release(&doc->root());
    drawn_ = false;
}

namespace {
constexpr std::string_view kPlayPipelines = "play-pipelines";
}

void GameView::record_pipelines(bool playing) {
    if (!pipelines_ && device_ && s_.has_project() && (s_.in_window() || s_.walk_in_background) && !s_.replaying())
        pipelines_ = std::make_shared<rhi::PipelineRecording>();
    if (pipelines_) pipelines_->playing(playing);
}

void GameView::renderer_progress() {
    const auto done = pipelines_ ? pipelines_->finished() : 0;
    const auto total = pipelines_ ? pipelines_->asked() : 0;
    if (total) (void)s_.start_step("making the Game view's pipelines", done, total);
    else (void)s_.start_step(Session::kShaders);
}

void GameView::store_pipelines() {
    if (!pipelines_) return;
    const auto done = pipelines_->revision();
    if (done == pipelines_sent_ || s_.background_running(kPlayPipelines)) return;
    std::string error;
    if (!s_.start_background(kPlayPipelines, "", [recording = pipelines_, folder = s_.project_folder(), device = device_] {
            player::store_play_pipelines(folder, *device, recording->list());
        }, {}, error, Session::JobPanels::Leave)) {
        s_.log(core::Severity::Warning, "game", error);
        return;
    }
    pipelines_sent_ = done;
}

void GameView::end_recording(bool device_leaves) {
    if (pipelines_) pipelines_->stop();
    pipelines_.reset();
    pipelines_sent_ = 0;
    if (device_leaves && s_.background_running(kPlayPipelines)) {
        const core::LoadWait wait("the Play pipeline writer before its device goes");
        s_.finish_background_job(kPlayPipelines);
    }
}

bool GameView::renderer_ready() {
    if (host_ || !(s_.in_window() || s_.walk_in_background)) return true;  // frames that show nothing and answer nobody make it in their own
    if (!s_.playing() && !scene_view(s_).shaders_ready()) return false;  // it compiles the same shaders; a play that runs does not wait for them
    if (device_ == nullptr || device_->capabilities().backend == rhi::Backend::Null) return true;
    if (!jobs::started()) { jobs::start(); started_jobs_ = true; }
    if (renderer_start_ == nullptr) {
        renderer_start_ = std::make_unique<renderer::RendererStart>(*device_);
        first_picture_ = std::make_shared<player::FirstPicture>();
        id_programs_ = std::make_shared<IdPrograms>(*device_);
        renderer_start_->also([made = first_picture_, ids = id_programs_, device = device_](renderer::Renderer& r) {
            made->make(r, *device);
            (void)r.make_stand_in_surfaces();
            std::string error;  // a pick that misses them says why
            (void)ids->make(error);
        });
        renderer_start_->begin("Prepare the game view");
    }
    return renderer_start_->done();
}

bool GameView::renderer_starts() const noexcept { return !host_ && renderer_start_ != nullptr && !renderer_start_->done(); }

std::string GameView::renderer_block() const {
    std::string out;
    const auto add = [&out](const Value& settings) {
        for (const char* key : {"renderer", "quality"})
            if (const Value* v = settings.type() == core::json::Type::Object ? settings.find(key) : nullptr) out += core::json::write(*v);
    };
    add(s_.project()->settings());
    for (const scene::Profile& p : s_.project()->profiles()) add(p.settings);
    return out;
}

void GameView::drop_outdated_host() {
    if (!host_ || !s_.has_project() || features_seen_ == s_.renderer_features_revision()) return;
    if (std::string holder; s_.has_unsaved_project(holder)) return;  // a new host would read the file from before
    features_seen_ = s_.renderer_features_revision();
    if (made_from_ != renderer_block()) release();
}

bool GameView::ensure_host(std::string& error) {
    if (!s_.has_project()) { error = "no project open"; return false; }
    if (host_ && project_ != s_.project_folder()) release();
    if (!s_.playing()) drop_outdated_host();
    if (host_) return true;
    JAGE_PROFILE_ZONE("editor.gameview.start", "editor");
    host_caller_ = caller_for_host();
    host_plays_ = s_.playing();
    const CallerMarksScope as_caller(host_caller_);
    if (device_ == nullptr) {
        rhi::DeviceDesc dd;
        dd.name = "jage-editor-game";
        own_device_ = rhi::create_device(dd);
        device_ = own_device_.get();
        owner_ = FrameOwner{&GameView::own_open, &GameView::own_end, this};
    }
    if (device_ == nullptr || device_->capabilities().backend == rhi::Backend::Null) { error = "the game view needs a native graphics backend"; return false; }
    if (!jobs::started()) { jobs::start(); started_jobs_ = true; }
    renderer::link_renderer_components();
    Want w;
    if (!want(w, error)) return false;
    bind_services();
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    player::Options o;
    o.project = s_.project_folder();
    o.width = tw;  // the exact pixels at scale 1; the resize below gives the preset's scale without a second target
    o.height = th;
    o.dpi_scale = 1;
    o.development = true;
    o.gpu_frame_times = true;
    if (!profile_.empty()) o.profile = profile_;
    o.tier = tier_;
    o.stream_world = s_.play_streamed();
    auto made = std::make_unique<player::Host>(o);
    made->set_on_annotate_saved([this](const std::string& folder) { viewport_annotate_state(s_).show_id = std::string(platform::file_name(folder)); s_.touch("annotate"); });
    player::EmbedDesc d;
    d.device = device_;
    d.open_frame = owner_.open;
    d.user = owner_.user;
    d.window = window_;
    d.world = w.world;
    d.sim = w.sim;
    d.project = o.project;
    d.document = w.document;
    d.persistent = w.persistent;
    d.playing = w.playing;
    d.waits = !s_.in_window();
    d.renderer = renderer_start_.get();
    d.picture = first_picture_.get();
    if (!w.playing) {  // Edit Mode shows the project's values, not the last play's
        s_.game_quality().begin_run();
        s_.game_quality().run_opened();
    }
    d.quality = &s_.game_quality();
    // The streamer opens the published index itself. Only a newer one needs a refresh.
    (void)s_.publish_assets(assets_seen_);
    core::ProfileStep game_view_step("Game view and textures", "Rendering");
    const bool embedded = made->embed(d, error);
    game_view_step.finish();
    renderer_start_.reset();
    first_picture_.reset();
    if (!embedded) { error = "the game view: " + error; return false; }
    if (s_.walk_in_background && !s_.in_window() && made->renderer()) made->renderer()->set_threaded_pipelines(true, 0);
    if (renderer::Renderer* drawing = made->renderer(); drawing != nullptr)
        drawing->set_entity_name_source([this, scripts = drawing->entity_name_source()](const ecs::World& world, ecs::Entity e) {
            std::string name = s_.object_name(world, e);
            return name.empty() && scripts ? scripts(world, e) : name;
        });
    host_ = std::move(made);
    s_.game_hosted = true;
    host_->give_annotate_draft(std::exchange(annotate_draft_, nullptr));
    if (w.playing) platform::mark_game_folder();
    made_from_ = renderer_block();
    features_seen_ = s_.renderer_features_revision();
    for (const std::string& i : host_->report().issues) s_.log(core::Severity::Warning, "game", i);
    project_ = s_.project_folder();
    world_key_ = w.key;
    document_ = w.document != nullptr ? core::fnv1a64(w.document->name()) : 0;
    binding_ = w.playing ? ~std::uint64_t{0} : edit_mirror(s_).binding();
    bound_w_ = bound_h_ = 0;
    bound_scale_ = 0;
    apply_size();
    services_due_ = w.playing;
    drawn_ = false;
    return true;
}

void GameView::release() {
    if (!host_) return;
    focused_ = false;
    scripting::bindings::set_pointer_view(0, 0, 0);
    scripting::bindings::clear_screen_geometry();
    ids_.clear();
    id_programs_.reset();
    if (host_->renderer() != nullptr && host_->renderer()->impostors_beside() != nullptr) host_->renderer()->impostors_beside()->close();
    if (std::shared_ptr<player::annotate::KeptDraft> draft = host_->take_annotate_draft()) annotate_draft_ = std::move(draft);
    host_.reset();
    load_watch_ = {};
    s_.game_hosted = false;
    apply_gate();  // a tab closed in an editor's play: the game reads nothing and the cursor stays free
    world_key_ = 0;
    derived_ = ~std::uint64_t{0};
    drawn_ = false;
    arriving_ = false;
    idle_released_ = false;
    binding_ = ~std::uint64_t{0};
    documents_due_ = 0;
    greybox_ = {};
    document_ = 0;
    converging_ = 0;
    asleep_ = false;
    unseen_ns_ = 0;
}

CallerMarks GameView::caller_for_host() const {
    if (s_.playing()) return s_.play_caller();
    CallerMarks here = CallerMarks::current();
    return here && host_ && !host_plays_ ? host_caller_ : here;
}

void GameView::begin_frame() {
    if (pipelines_ && pipelines_->revision() != pipelines_sent_ && !s_.play_ready() &&
        pipelines_->finished() == pipelines_->asked() && rhi::lazy_work().unfinished == 0) store_pipelines();
    if (host_ && !host_caller_.same_call(caller_for_host())) release();  // its threads keep the marks they started with
    if (!host_) return;
    const auto lock = scripting::bindings::lock_services();
    if (owner_.end != nullptr) owner_.end(owner_.user);
    host_->pump();
    rest_unseen();
}

void GameView::rest_unseen() {
    const bool seen = visible_ && source_ == "game" && !waits_for_play();
    if (host_->renderer() != nullptr) host_->renderer()->rest_documents(!seen);
    if (seen) { unseen_ns_ = 0; return; }
    const std::int64_t now = platform::monotonic_ns();
    if (unseen_ns_ == 0) unseen_ns_ = now;
    if (asleep_ || now - unseen_ns_ < kRestAfterNs) return;
    host_->rest();
    load_watch_ = {};
    asleep_ = true;
    drawn_ = false;
}

bool GameView::present(float dt, std::string& error) {
    const StateMarksScope as_player(s_.playing() ? s_.play_caller() : CallerMarks{}, s_.playing());
    if (device_ != nullptr && !device_->takes_work()) { drawn_ = false; return true; }  // the pause after a hang: the picture before it stays
    if (source_ != "game" || !visible_) {
        if (host_ && sequence_preview(s_).waiting) host_->upload_without_picture();
        return true;
    }
    if (waits_for_play()) {
        // after a play one black frame, so the tab does not keep the play's last picture
        if (host_ && drawn_) { host_->release_world(); world_key_ = 0; host_->present_in_frame(0.0f); drawn_ = asleep_ = false; }
        return true;
    }
    // the picture that makes the renderer keeps the thread: the step's name is on the screen before
    const bool first_picture = s_.playing() && s_.play_start_step() == Session::kFirstPicture;
    if (first_picture && !s_.start_step(Session::kFirstPicture, picture_most_ - picture_left_, picture_most_) && !host_) return true;
    if (opens_) return true;
    if (!s_.playing()) drop_outdated_host();  // ahead of the start beside the frame, which makes the next host
    if (!renderer_ready()) return true;
    if (!ensure_host(error)) {
        if (!error_.empty() && error_project_ == s_.project_revision()) { error.clear(); return true; }  // said once
        error_ = error;
        error_project_ = s_.project_revision();
        return false;
    }
    error_.clear();
    if (host_->renderer() != nullptr) host_->renderer()->rest_documents(false);
    Want w;
    if (!want(w, error) || !follow(w, error)) return false;
    // in play the tick laid the documents out at the old size: a new size lays them out before this draw
    apply_size();
    // in play the tick synced and laid out the world before this host or this size: catch up before the draw
    if (w.playing && std::exchange(services_due_, false)) {
        bind_services();
        scripting::bindings::frame(0.0f);
        layout_due_ = false;
    } else if (std::exchange(layout_due_, false) && w.playing) scripting::bindings::layout_screen_documents();
    take_pending_focus();
    apply_input();
    bool changed = false;
    if (!w.playing) {
        const std::uint64_t key = edit_key();
        const std::int64_t now = platform::monotonic_ns();
        if (drawn_ && key == drawn_key_ && converging_ == 0 && loading_ == 0 && assets_loading() == 0 && levels_ == 0 && !asset_changes() && !shader_wait_.waiting() && !documents_animate(w.world)) {
            if (sequence_preview(s_).waiting) host_->upload_without_picture();
            if (!idle_released_) { host_->release_idle_transients(); idle_released_ = true; }
            // hot reload (manual 13): with scene documents shown the services frame looks at their files every 0.25 s without a draw
            if (scene_reloads(w.world) == ~std::uint64_t{0}) return true;
            if (now < next_look_ns_ && scripting::bindings::ui_look_state() != scripting::bindings::UiLookState::Answered) return true;
            next_look_ns_ = now + kLookNs;
            bind_services();
            scripting::bindings::frame(dt);
            if (scene_reloads(w.world) == reloads_seen_) return true;  // nothing reloaded: nothing to draw
        }
        JAGE_PROFILE_ZONE("editor.gameview.sync", "editor");
        bind_services();
        scripting::bindings::frame(dt);  // Edit Mode's services frame: the documents and their transitions on the editor's time, no clock
        next_look_ns_ = now + kLookNs;
        reloads_seen_ = scene_reloads(w.world);
        changed = !drawn_ || key != drawn_key_;
        drawn_key_ = key;
    }
    JAGE_PROFILE_ZONE("editor.gameview.render", "editor");
    idle_released_ = false;
    const std::int64_t start = platform::monotonic_ns();
    host_->set_picture_waits((first_picture && s_.in_window()) || picture_hidden() || programs_follow_);
    host_->set_stand_in_surfaces(s_.in_window() && !reads_back_ && !waited_for_);  // a picture read back waits for the programs instead
    exposure_clock_ += std::clamp(static_cast<double>(start - std::exchange(exposed_ns_, start)) / 1e9, 0.0, 0.1);
    if (changed) exposure_since_ = exposure_clock_;
    host_->set_exposure_seconds(s_.in_window() && !reads_back_ ? exposure_clock_ : -1.0, exposure_since_);
    // a play begins where the edited picture was; its own cuts meter for themselves
    const bool begins = s_.in_window() && (!w.playing || s_.play_starting());
    host_->set_exposure_start(begins ? s_.known_exposure(Session::ExposedView::Game) : renderer::MeteredExposure{}, begins && !reads_back_);
    host_->set_environment_beside(s_.in_window() && !platform::batch_mode() && !waited_for_);
    const std::uint64_t replaced = host_->replaced_assets().replaced;
    const float present_dt = w.playing && !picture_waits() ? dt : 0.0f;
    if (why_wants(s_, true) && host_->renderer()) present_observed(present_dt);
    else host_->present_in_frame(present_dt, s_.paused() || reads_back_ || whole_);
    asleep_ = false;
    unseen_ns_ = 0;
    stats_.cpu_ms = static_cast<double>(platform::monotonic_ns() - start) / 1e6;
    // a feature names the frames its history needs once it drew: read after the draw, at least one more
    if (!w.playing && sequence_preview(s_).active) converging_ = 0;
    else if (!w.playing) converging_ = changed ? std::max(2u, host_->renderer() != nullptr ? host_->renderer()->still_frames() : 1u) - 1 : (converging_ > 0 ? converging_ - 1 : 0);
    renderer::Renderer* drawing = host_->renderer();
    const bool shows_replaced = std::exchange(replaced_drawn_, replaced) != replaced;
    if (const bool waited = shader_wait_.waiting(); drawing != nullptr && ((!shader_wait_.frame(*drawing) && waited) || shows_replaced) && !w.playing) converging_ = std::max(converging_, drawing->still_frames() - 1);
    // a changed sky lights the picture frames later, and the scene clipmap builds over frames: the view draws on until then, and its histories converge on that
    if (const bool came = std::exchange(environment_comes_, drawing != nullptr && (drawing->environment_comes() || drawing->environment_behind() || !drawing->sky_light_settled())); !w.playing && environment_comes_) converging_ = std::max(converging_, 1u);
    else if (came && !w.playing) converging_ = std::max(converging_, drawing != nullptr ? drawing->still_frames() - 1 : 0u);
    // what a source makes off the frame arrives in a later one: the view draws on, and past it until the histories converged
    const bool arriving = drawing != nullptr && drawing->unsettled();
    if (!w.playing && (arriving || arriving_) && !sequence_preview(s_).active) converging_ = std::max(converging_, drawing != nullptr ? drawing->still_frames() : 1u);
    arriving_ = arriving;
    empty_ = !w.playing && s_.active() != nullptr && w.world != nullptr && scene_reloads(w.world) == ~std::uint64_t{0} &&
             (!any_screen_camera(*w.world) || (drawing != nullptr && drawing->nothing_to_draw(*w.world, renderer::RenderSettings{}))) && runs_code(s_.project_folder());
    // the frame after the last awaited asset bound draws again
    const ViewLoads work = loads();
    const std::size_t loading = work.total();
    if (const std::string slow = load_watch_.slow(work, start); !slow.empty())
        ViewLoadWatch::warn("game", slow, drawing, host_->pending_names(), w.document != nullptr ? w.document->name() : std::string_view{});
    const std::size_t levels = drawing != nullptr ? drawing->levels_left() : 0;
    const bool preparing = !w.playing && !empty_ && drawing != nullptr && drawing->upscaler_status().preparing;
    const bool unlit = drawing != nullptr && drawing->environment_comes();
    const bool probes_come = drawing != nullptr && (drawing->reflection_probes_come() || drawing->reflection_probes_lack() || drawing->reflection_probes_due());
    drawn_ = !preparing && !unlit && !probes_come && !((loading_ > 0 && loading == 0) || levels_ > levels);
    loading_ = loading;
    levels_ = levels;
    // the exposure goes on after the picture stands, until it is at rest
    if (w.playing || converging_ > 0 || shows_replaced || !drawn_ || loading_ > 0 || levels_ > 0 || shader_wait_.waiting() || documents_animate(w.world)) exposure_since_ = exposure_clock_;
    else if (!sequence_preview(s_).active && drawing != nullptr && (drawing->stats().exposure_settles || host_->exposure_waits())) converging_ = 1;
    if (!w.playing && drawing != nullptr) {
        if (!drawn_ || loading_ > 0 || shader_wait_.waiting()) drawing->note_partial_picture();
        s_.note_exposure(Session::ExposedView::Game, drawing->stats().exposure_place);
    }
    ++stats_.renders;
    if (programs_follow_ && (drawing == nullptr || drawing->off_frame_work().unfinished == 0)) programs_follow_ = false;
    if (first_picture) {
        const std::int64_t now = platform::monotonic_ns();
        if (picture_since_ns_ == 0) picture_since_ns_ = now;
        // what stands near the camera and in its view belongs to the picture as the ground does
        const std::size_t standing = drawing != nullptr ? drawing->await_counts().in_picture : 0;
        const bool ground_comes = !host_->start_drawn();  // the first step waited for the colliders alone
        // the passes' programs belong to the picture; a surface's comes later, with a plain one in its place
        const bool surfaces_come = drawing != nullptr && drawing->stand_in_surfaces() && drawing->stats().stand_in_waiting == 0 &&
                                   rhi::lazy_work().unfinished == 0 && now - picture_since_ns_ >= kSurfaceWaitNs;
        const bool lacks = (shader_wait_.waiting() && !surfaces_come) || standing != 0 || ground_comes || unlit || probes_come;
        if (lacks && drawing != nullptr) drawing->note_partial_picture();
        const bool dark = host_->exposure_waits() && !drawing->stats().exposure_known;  // its brightness is not metered yet
        picture_left_ = (drawing != nullptr ? drawing->off_frame_work().unfinished : 0) + standing + (ground_comes ? 1 : 0) + (dark ? 1 : 0);
        picture_most_ = std::max(picture_most_, picture_left_);
        if (!s_.in_window() || (!lacks && !dark) || now - picture_since_ns_ > kPictureWaitNs) {
            const std::size_t follow = s_.in_window() && surfaces_come && drawing != nullptr ? static_cast<std::size_t>(drawing->off_frame_work().unfinished) : 0;
            end_picture_wait();
            programs_follow_ = follow != 0;
            if (programs_follow_) s_.log(core::Severity::Info, "play", std::to_string(follow) + " programs of the first picture are still being made: their objects stand in plain surfaces until then");
            s_.end_play_start();
        }
    }
    if (w.playing && s_.play_starting()) own_screen_ = scene_reloads(w.world) != ~std::uint64_t{0} || scripting::bindings::ui_texts().painted != 0;
    if (!w.playing && converging_ == 0 && loading_ == 0 && levels_ == 0 && !shader_wait_.waiting() && drawn_ && !documents_animate(w.world)) {
        host_->release_idle_transients();
        idle_released_ = true;
    }
    return true;
}

bool GameView::picture_waits() const noexcept { return picture_since_ns_ != 0 && visible_ && source_ == "game" && s_.play_start_step() == Session::kFirstPicture; }

bool GameView::picture_hidden() const {
    if (!s_.playing() || !s_.play_starting() || !s_.in_window() || own_screen_) return false;
    return picture_waits() || !streamed_world().empty();
}

bool GameView::first_picture_comes() const {
    const renderer::Renderer* r = !s_.playing() && host_ != nullptr ? host_->renderer() : nullptr;
    return r != nullptr && r->first_environment_comes();
}

void GameView::end_picture_wait() noexcept {
    picture_since_ns_ = 0;
    picture_left_ = picture_most_ = 0;
    programs_follow_ = false;
    if (host_) host_->set_picture_waits(false);
}

bool GameView::render_whole(std::string& error, std::vector<std::uint8_t>& capture, std::uint32_t& width, std::uint32_t& height) {
    if (!render_now(error, &capture, &width, &height)) return false;
    if (s_.in_window()) return true;
    // without a window no later frame takes a picture out of a fade: it ends here, and the histories converge on its end
    const auto end_fade = [&] {
        std::uint32_t left = 0;
        for (std::uint32_t fading = 0;;) {
            const renderer::Renderer* r = host_ != nullptr ? host_->renderer() : nullptr;
            left = r != nullptr && r->sky_light_fades() && fading++ < 4 * renderer::kClipmapFadeFrames ? r->still_frames() : left > 0 ? left - 1 : 0;
            if (left == 0) break;
            if (!render_now(error, &capture, &width, &height, false)) return false;
        }
        return true;
    };
    if (!shader_wait_.waiting()) return end_fade();
    const core::LoadWait held("the Game view's shaders, for a picture a command writes");
    const std::int64_t until = platform::monotonic_ns() + ShaderWait::kPictureNs;
    while (shader_wait_.waiting() && platform::monotonic_ns() < until) {
        platform::sleep_ns(1'000'000);
        if (!render_now(error, &capture, &width, &height, false)) return false;
    }
    if (shader_wait_.waiting()) s_.log(core::Severity::Warning, "game", "shaders are still being made: the picture may lack objects");
    return end_fade();
}

std::size_t GameView::impostors_left() const { return impostors_of(host_.get()).left; }
ViewLacks GameView::lacks() {
    ViewLacks out;
    if (host_ == nullptr) {
        out.first = out.starts = s_.has_project() && !waits_for_play() && s_.in_window() && !renderer_ready();
        if (out.first) out.add("the view's first picture");
        return out;  // else whoever draws it is told why
    }
    // the tab holds back what is drawn before its first metering and without its first light
    if (const renderer::Renderer* r = host_->renderer(); s_.in_window() && !s_.playing() && r != nullptr)
        out.first = first_picture_comes() || (host_->exposure_waits() && !r->stats().exposure_known);
    if (out.first) out.add("the view's first picture");
    if (s_.play_starting()) out.add("the game, which starts");
    if (const std::string chunks = host_->late_chunks(); !chunks.empty()) out.add("chunks " + chunks);
    if (const std::size_t n = assets_loading(); n != 0) {
        const std::string names = host_->pending_names();
        out.add(std::to_string(n) + (n == 1 ? " asset" : " assets") + (names.empty() ? std::string() : " (" + names + ")"));
    }
    if (shader_wait_.waiting()) out.add("shaders");
    if (const renderer::Renderer* r = host_->renderer(); s_.in_window() && r != nullptr && r->unsettled()) out.add("what the sky still makes");
    if (const renderer::Renderer* r = host_->renderer(); r != nullptr && r->sky_light_comes()) out.add("the sky's light around the camera");
    return out;
}

std::size_t GameView::assets_loading() const { return loads().total(); }

ViewLoads GameView::loads() const {
    player::Host* host = host_.get();
    renderer::Renderer* r = host != nullptr ? host->renderer() : nullptr;
    return {.pending = r != nullptr ? r->await_counts().pending : 0,
            .prefabs = host != nullptr ? host->prefabs_pending() : 0,
            .stencil = host != nullptr && host->stencil_pending(),
            .index = host != nullptr && host->index_under_way(),
            .volumes = volumes_wait_,
            .effects = s_.reads_changed_effects(),
            .texts = s_.view_texts_loading(),
            .impostors = impostors_of(host).loading};
}

bool GameView::render_whole(std::string& error) {
    whole_ = true;
    const bool ok = render_now(error);
    whole_ = false;
    return ok;
}

bool GameView::render_now(std::string& error, std::vector<std::uint8_t>* capture, std::uint32_t* width, std::uint32_t* height, bool settle) {
    const StateMarksScope as_player(s_.playing() ? s_.play_caller() : CallerMarks{}, s_.playing());
    if (waits_for_play()) { error = "the streamed world " + s_.world_editing()->world + " shows in the Scene view; the Game view shows it in Play Mode"; return false; }
    if (!host_ && s_.in_window() && !scene_view(s_).shaders_ready()) { error = "the shaders are still being prepared: the Game view shows no picture yet"; return false; }
    if (!ensure_host(error)) return false;
    if (!s_.in_window()) rhi::wait_for_pause(*device_);
    else if (!device_->takes_work()) { error = "the graphics card does not answer after a hang: the Game view draws again within seconds"; return false; }
    // a capture in play mode settles in-flight greybox combines before the draw, as SceneView::render_now does
    if (settle && s_.playing() && s_.world() != nullptr) (void)csg::update_combines(*s_.world(), true);
    const auto frame = [&](bool steps = true) {
        begin_frame();
        if (!ensure_host(error)) return false;  // another caller's host went with the frame's begin
        if (capture != nullptr) host_->capture_next_frame();
        const bool was = visible_;
        const std::string source = source_;
        visible_ = true;
        source_ = "game";
        drawn_ = false;
        reads_back_ = capture != nullptr;
        waited_for_ = true;
        const bool drew = present(settle && steps && s_.playing() ? 1.0f / 60.0f : 0.0f, error);
        reads_back_ = false;
        waited_for_ = false;
        visible_ = was;
        source_ = source;
        {
            const auto lock = scripting::bindings::lock_services();
            if (owner_.end != nullptr) owner_.end(owner_.user);
        }
        device_->wait_idle();
        return drew;
    };
    const std::uint64_t impostors = impostors_of(host_.get()).bound;
    // a picture shows what the sources still make off the frame, in edit mode with their histories converged
    const bool picture = whole_ || (capture != nullptr && settle);
    const auto set_whole = [&](bool on) { if (renderer::Renderer* r = host_ ? host_->renderer() : nullptr; r != nullptr) r->set_whole_frames(on); };
    struct Live { const decltype(set_whole)& set; ~Live() { set(false); } } live{set_whole};
    set_whole(picture);
    bool made_late = arriving_;
    bool ok = frame();
    // what the frame awaited binds first: the frame read back shows the picture a synchronous binding drew
    const auto waits = [this] {
        if (loading_ > 0 || host_ == nullptr) return loading_ > 0;
        const player::Host::ReplacedAssets a = host_->replaced_assets();
        return a.replacing != 0 || a.replaced != replaced_drawn_;
    };
    if (ok && settle && !s_.in_window() && (waits() || impostors_of(host_.get()).bound != impostors)) {
        const std::int64_t until = platform::monotonic_ns() + kSettleNs;
        // the frame after the last one that waited draws what arrived, and may name assets of its own
        for (bool waited = true; ok && waited && platform::monotonic_ns() < until;) { waited = waits(); ok = frame(); waited = waited || waits(); }
        if (ok && loading_ > 0) s_.log(core::Severity::Warning, "game", std::to_string(loading_) + " assets still loading after " + std::to_string(kSettleNs / 1'000'000'000) + " s: the frame shows them missing");
    }
    // and the picture stands at the brightness it is metered at; the game's clock waits
    const auto dark = [&] { return !s_.in_window() && host_->exposure_waits() && (host_->renderer()->stats().exposure_unmetered || (loading_ == 0 && drawn_)); };
    for (const std::int64_t until = platform::monotonic_ns() + kSettleNs; ok && settle && dark() && platform::monotonic_ns() < until;) ok = frame(false);
    if (ok && picture && arriving_) {  // the first frame made the renderer
        made_late = true;
        set_whole(true);
        ok = frame();
    }
    if (ok && picture && made_late && !s_.playing()) for (std::uint32_t k = host_->renderer() != nullptr ? host_->renderer()->still_frames() : 0u; ok && converging_ > 0 && k > 0; --k) ok = frame();
    if (!ok) return false;
    if (capture != nullptr) {
        std::uint32_t w = 0, h = 0;
        if (!host_->captured(*capture, w, h)) { error = "the game view's frame could not be read"; return false; }
        if (const std::size_t left = impostors_left(); left > 0) s_.log(core::Severity::Warning, "game", impostors_left_text(left));
        if (width != nullptr) *width = w;
        if (height != nullptr) *height = h;
    }
    return true;
}

namespace {
// One pass per screen camera at its display rect; the frame camera records last and is on top.
class GamePickFeature final : public renderer::RendererFeature {
public:
    struct Target { std::uint64_t camera = 0; IdPass* pass = nullptr; renderer::PixelRect rect; std::string error; bool recorded = false; };
    GamePickFeature(std::map<std::uint64_t, std::unique_ptr<IdPass>>& passes, std::shared_ptr<IdPrograms> programs, rhi::Device& device, renderer::Renderer& renderer, std::uint32_t width, std::uint32_t height)
        : passes_(passes), programs_(std::move(programs)), device_(device), renderer_(renderer), width_(width), height_(height) {}
    std::string_view name() const noexcept override { return "jage-game-ids"; }
    renderer::RenderPassEvent event() const noexcept override { return renderer::RenderPassEvent::AfterRendering; }
    bool writes_camera_color() const noexcept override { return false; }
    void record(renderer::FeatureFrame& frame) override {
        if (frame.camera.camera.target_texture.id != 0) return;
        const std::uint64_t camera = frame.camera.entity;
        std::erase_if(targets, [camera](const Target& t) { return t.camera == camera; });
        auto& pass = passes_[camera];
        if (!pass) pass = std::make_unique<IdPass>(device_, renderer_, programs_);
        Target& t = targets.emplace_back(Target{camera, pass.get(), renderer::camera_pixel_rect(frame.camera.camera, width_, height_), {}, false});
        if (!t.rect.width || !t.rect.height) t.rect = {0, 0, width_, height_};
        if (!pass->resize(t.rect.width, t.rect.height, t.error)) return;
        const float scale[2] = {1, 1};
        ViewportStats stats;
        pass->record(frame, {}, {}, false, false, {}, scale, stats, t.error, observe);
        if (!pass->ids_id_.valid()) return;
        frame.graph.export_resource(pass->ids_id_, rhi::ResourceState::CopySource);
        frame.graph.export_resource(pass->depth_, rhi::ResourceState::CopySource);
        pass->ids_state_ = pass->depth_state_ = rhi::ResourceState::CopySource;
        t.recorded = true;
    }

    Session* observe = nullptr;
    std::vector<Target> targets;  // in record order: the lower cameras as they compose, then the frame camera

private:
    std::map<std::uint64_t, std::unique_ptr<IdPass>>& passes_;
    std::shared_ptr<IdPrograms> programs_;
    rhi::Device& device_;
    renderer::Renderer& renderer_;
    std::uint32_t width_, height_;
};

scene::LocalId game_owner(Session& s, ecs::World& world, std::uint64_t entity) {
    auto live = ecs::Entity::from_id(entity);
    const auto* play = s.play_document();
    if (s.playing() && (!play || !s.active())) return {};
    for (int hops = 0; hops < 64 && live.valid() && world.alive(live); ++hops) {
        if (play) {
            for (const auto id : play->all())
                if (s.play_entity(id) == live) return document_owner(*s.active()->doc, *play, id);
        } else if (const auto id = edit_mirror(s).owner_of(live.id()); id.valid()) return id;
        live = ecs::parent_of(world, live);
    }
    return {};
}
}  // namespace

void GameView::present_observed(float dt) {
    std::uint32_t width = 0, height = 0;
    float scale = 1;
    target_size(width, height, scale);
    auto& renderer = *host_->renderer();
    if (!id_programs_) id_programs_ = std::make_shared<IdPrograms>(*device_);
    auto feature = std::make_unique<GamePickFeature>(ids_, id_programs_, *device_, renderer, width, height);
    feature->observe = &s_;
    renderer.add_feature(std::move(feature));
    host_->present_in_frame(dt, s_.paused() || reads_back_ || whole_);
    (void)renderer.remove_feature("jage-game-ids");
}

CommandResult GameView::pick(std::uint32_t x, std::uint32_t y, std::string_view mode) {
    JAGE_PROFILE_ZONE("editor.gameview.pick", "editor");
    if (mode != "replace" && mode != "add" && mode != "toggle" && mode != "none") return CommandResult::fail("mode is replace, add, toggle or none");
    if (source_ != "game" || waits_for_play()) return CommandResult::fail("Select needs the game image");
    std::uint32_t w = 0, h = 0;
    float scale = 1;
    target_size(w, h, scale);
    if (x >= w || y >= h) return CommandResult::fail("pixel outside the Game view target");
    std::string error;
    if (!ensure_host(error)) return CommandResult::fail(error);
    auto* renderer = host_->renderer();
    if (!renderer) return CommandResult::fail("no game renderer");
    std::map<std::uint64_t, std::unique_ptr<IdPass>> once;
    auto& passes = select_ ? ids_ : once;
    if (id_programs_ == nullptr) id_programs_ = std::make_shared<IdPrograms>(*device_);
    auto feature = std::make_unique<GamePickFeature>(passes, id_programs_, *device_, *renderer, w, h);
    auto* recorded = feature.get();
    renderer->add_feature(std::move(feature));
    bool drawn = render_now(error);
    if (drawn && std::ranges::any_of(recorded->targets, [](const auto& t) { return t.pass->waits_; })) {
        const core::LoadWait held("the id pass's pipelines, for a pick in the Game view");
        id_programs_->finish();
        drawn = render_now(error);
    }
    const std::vector<GamePickFeature::Target> targets = std::move(recorded->targets);
    (void)renderer->remove_feature("jage-game-ids");
    std::erase_if(passes, [&](const auto& kv) { return std::ranges::none_of(targets, [&](const auto& t) { return t.camera == kv.first; }); });
    ecs::World* world = current_world();
    if (!drawn || !world) return CommandResult::fail(error.empty() ? "no world in the Game view" : error);
    const auto under = std::ranges::find_if(targets.rbegin(), targets.rend(), [&](const GamePickFeature::Target& t) {
        return x >= t.rect.x && y >= t.rect.y && x - t.rect.x < t.rect.width && y - t.rect.y < t.rect.height;
    });
    std::uint64_t entity = 0;
    scripting::bindings::UiPickInfo hit;
    const bool ui = scripting::bindings::pick_screen_ui(static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f, hit);
    if (ui) {
        for (const auto& doc : scripting::bindings::ui_documents())
            if (doc.world == world->id() && doc.document == hit.document_id) entity = doc.entity;
    } else if (under != targets.rend() && !under->error.empty()) return CommandResult::fail(under->error);
    else if (under != targets.rend() && under->recorded) {
        std::uint32_t rw = 1, rh = 1;
        std::vector<std::uint32_t> words;
        if (!under->pass->read(x - under->rect.x, y - under->rect.y, rw, rh, words, error)) return CommandResult::fail(error);
        if (words.front() != 0) entity = renderer->store_entity(words.front() - 1);
    }
    const auto owner = entity ? game_owner(s_, *world, entity) : scene::LocalId{};
    const bool editable = owner.valid() && !s_.net_play() && !s_.replay();
    std::vector<scene::LocalId> hits;
    if (owner.valid()) hits.push_back(owner);
    const bool read_only = s_.net_play() || s_.replay() || ((ui || entity) && !editable);
    auto result = apply_pick(s_, hits, read_only ? "none" : mode);
    result.value.set("world_entity", whole(entity));
    result.value.set("editable", Value(editable));
    if (ui) {
        Array bounds;
        for (const float v : hit.bounds_px) bounds.push_back(number(v));
        result.value.set("ui", Value(Object{{"document", Value(hit.document)}, {"id", whole(hit.element_id)}, {"name", Value(hit.element_name)},
                                            {"type", Value(hit.element_type)}, {"selector", Value(hit.selector)}, {"bounds_px", Value(std::move(bounds))}}));
    }
    return result;
}

rhi::TextureHandle GameView::target() const noexcept { return host_ ? host_->target() : rhi::TextureHandle{}; }

bool GameView::annotate_overlay_open() const noexcept { return host_ && host_->annotate_overlay_open(); }

std::function<std::string()> GameView::annotate_draft_keeper(std::uint64_t& state) {
    if (host_) return host_->annotate_draft_keeper(state);
    if (!annotate_draft_ || annotate_draft_->desk.draft.empty()) return {};
    std::unique_ptr<player::annotate::DraftCopy>& copy = annotate_draft_->copy;
    if (std::string root, error; copy == nullptr) {  // its host found no place for one
        if (!s_.cache_file(player::annotate::kGameDrafts, root, error)) return [error] { return error; };
        copy = std::make_unique<player::annotate::DraftCopy>(root);
    }
    copy->follow(annotate_draft_->desk);
    return copy->keeper(state);
}

bool GameView::discard_annotate_draft() {
    if (host_) {
        if (!host_->discard_annotate_draft()) return false;
    } else {
        if (!annotate_draft_ || !annotate_draft_->desk.discard()) return false;
        annotate_draft_->desk.begun();
        if (annotate_draft_->copy != nullptr) annotate_draft_->copy->follow(annotate_draft_->desk);
    }
    s_.log(core::Severity::Info, "annotate", "the annotation's draft in the Game view is discarded");
    s_.touch("annotate");
    return true;
}

std::string_view GameView::annotate_cursor_style() const noexcept {
    if (!annotate_overlay_open()) return "auto";
    switch (host_->annotate_cursor()) {
        case platform::CursorShape::Text: return "text";
        case platform::CursorShape::Hand: return "pointer";
        case platform::CursorShape::Crosshair: return "crosshair";
        case platform::CursorShape::Pen: return "pen";
        case platform::CursorShape::Pin: return "pin";
        default: return "default";
    }
}

bool GameView::set_focus(bool on) {
    if (on && (!host_ || !s_.playing() || source_ != "game" || !visible_)) return false;
    if (on && select_) { select_ = false; ids_.clear(); }
    focus_pending_ = false;
    if (!std::exchange(focused_, on) && on) platform::restart_pointer_motion();  // what moved over the editor turns no camera
    apply_input();
    return true;
}

// Focus Game view on Play: the focus Play asked for, once the tab shows the play with its host.
void GameView::take_pending_focus() {
    if (!focus_pending_) return;
    if (!s_.playing()) { focus_pending_ = false; return; }
    (void)set_focus(true);
}

// The Play group's shortcuts stay the editor's while the game has focus, and those of the look back while a play is recorded.
bool GameView::editor_chord(const platform::Event& e) const {
    ui::Shortcut pressed;
    if (!ui::shortcut_of(e, pressed)) return false;
    for (const char* name : {"play.start", "play.stop", "play.pause", "play.step", "view.screenshot", "anim.rewind.back", "anim.rewind.forward", "anim.rewind.cut_back", "anim.rewind.cut_forward"}) {
        if (std::string_view(name).starts_with("anim.rewind.") && (s_.world() == nullptr || !animation::rewind::recording(s_.world()->id()))) continue;
        const EditorCommand* c = find_editor_command(name);
        ui::Shortcut bound;
        const std::string bound_text = c != nullptr ? command_shortcut(s_, c->name) : std::string();
        if (!bound_text.empty() && ui::parse_shortcut(bound_text, bound) && bound == pressed) return true;
    }
    return false;
}

platform::Event GameView::to_target(const platform::Event& in) const {
    platform::Event e = in;
    if (!has_area()) return e;
    switch (e.type) {
        case platform::EventType::MouseMove: case platform::EventType::MouseDown: case platform::EventType::MouseUp:
        case platform::EventType::TouchBegan: case platform::EventType::TouchMoved: case platform::EventType::TouchEnded: case platform::EventType::TouchCancelled:
        case platform::EventType::PenHover: {
            const Placement pl = placement();
            std::uint32_t tw = 0, th = 0;
            float scale = 1;
            target_size(tw, th, scale);
            const float k = pl.width > 0 ? static_cast<float>(tw) / scale / pl.width : 1.0f;  // target points per window point
            e.x = (e.relative ? e.x : e.x - pl.x) * k;
            e.y = (e.relative ? e.y : e.y - pl.y) * k;
            e.radius *= k;
            break;
        }
        default: break;
    }
    return e;
}

bool GameView::take_event(const platform::Event& e) {
    const StateMarksScope as_player(s_.playing() ? s_.play_caller() : CallerMarks{}, s_.playing());
    if (interact_ && host_ && !s_.playing()) return take_interact_event(e);
    if (!focused_ || !host_) return false;
    if (e.type == platform::EventType::WindowBlur && e.window == window_) { (void)set_focus(false); return false; }
    if (e.window != window_) {
        if (e.type == platform::EventType::MouseDown) (void)set_focus(false);  // a click into another window
        return false;
    }
    // the host and its annotation overlay read the event in target points
    switch (e.type) {
        case platform::EventType::KeyDown:
            if (e.key == platform::Key::Escape && e.mods.shift) { (void)set_focus(false); return true; }
            if (editor_chord(e)) return false;
            host_->handle_event(e);
            return true;
        case platform::EventType::KeyUp: case platform::EventType::Text:
            host_->handle_event(e);
            return true;
        case platform::EventType::MouseDown: {
            const Placement pl = placement();
            // a captured cursor reports its clicks where the platform holds it (the client area's centre on Windows): never a click outside
            const bool captured = platform::cursor_captured(window_);
            if (!captured && has_area() && (e.x < pl.x || e.y < pl.y || e.x >= pl.x + pl.width || e.y >= pl.y + pl.height)) { (void)set_focus(false); return false; }
            host_->handle_event(to_target(e));
            return true;
        }
        case platform::EventType::MouseUp:
            host_->handle_event(to_target(e));
            if (std::exchange(pass_next_up_, false)) return false;  // the press that started the focus was the editor's
            return true;
        case platform::EventType::MouseMove: case platform::EventType::MouseScroll:
            host_->handle_event(to_target(e));
            return true;
        default: return false;
    }
}

// Interact: keys and text are the documents' alone, Escape ends it; the pointer inside the image is theirs, outside it the editor's.
bool GameView::take_interact_event(const platform::Event& e) {
    if (e.window != window_) return false;
    switch (e.type) {
        case platform::EventType::KeyDown:
            if (e.key == platform::Key::Escape) { set_interact(false); return true; }
            drawn_ = false;
            return true;
        case platform::EventType::KeyUp: case platform::EventType::Text:
            drawn_ = false;
            return true;
        case platform::EventType::MouseDown: case platform::EventType::MouseUp: case platform::EventType::MouseMove: case platform::EventType::MouseScroll: {
            const Placement pl = placement();
            if (!has_area() || e.x < pl.x || e.y < pl.y || e.x >= pl.x + pl.width || e.y >= pl.y + pl.height) return false;
            drawn_ = false;
            return true;
        }
        default: return false;
    }
}

void GameView::to_window(float target_x, float target_y, float& window_x, float& window_y) const {
    if (!has_area()) { window_x = target_x; window_y = target_y; return; }
    const Placement pl = placement();
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    const float k = pl.width > 0 ? static_cast<float>(tw) / scale / pl.width : 1.0f;  // target points per window point
    window_x = pl.x + target_x / k;
    window_y = pl.y + target_y / k;
}

std::string GameView::streamed_world() const {
    if (!s_.playing() || s_.world() == nullptr || s_.project() == nullptr) return {};
    return player::streamed_world(*s_.project(), s_.play_streamed());
}

bool GameView::streams() const noexcept { return host_ != nullptr && !streamed_world().empty(); }

// What the game's code makes as it loads needs the renderer: it is made before, in a frame of its own, for a play this view will draw.
void GameView::start_before_code() {
    if (host_ != nullptr || tried_for_ == s_.plays() || !s_.frame_loop || device_ == nullptr || device_->capabilities().backend == rhi::Backend::Null) return;
    if (!visible_ && !show_on_play_ && streamed_world().empty()) return;
    if ((s_.play_starting() || (s_.walk_in_background && !s_.replaying())) && !renderer_ready()) { opens_ = true; renderer_progress(); s_.hold_play_start(); return; }
    if (!s_.start_step("loading the game's textures")) { opens_ = true; s_.hold_play_start(); return; }
    opens_ = false;
    tried_for_ = s_.plays();
    std::string error;  // said by the frame that shows the view, which tries again
    Want w;
    if (ensure_host(error) && want(w, error) && follow(w, error)) services_due_ = false;  // the first tick lays the documents out with this host
}

// The chunks around the play world's sources before the tick steps it, also while the tab is hidden: the ground has to be there.
void GameView::step_streaming() {
    if (streamed_world().empty() || stream_refused_ == played_key()) return;
    stream_refused_ = 0;
    std::string error;
    Want w;
    if (opens_ && !s_.start_step("loading the game's textures")) { s_.hold_play_start(); return; }
    opens_ = false;
    sim::Simulation* clock = s_.simulation();
    if (!ensure_host(error) || !want(w, error) || !follow(w, error)) {
        stream_refused_ = played_key();
        if (clock != nullptr) clock->set_hold(false);
        s_.log(core::Severity::Warning, "play", "the streamed world does not stream: " + error);
        return;
    }
    if (s_.take_start_anyway()) host_->start_anyway();
    host_->set_change_asks(s_.play_starting());
    if (!host_->step_streaming(error)) { stream_fault(error); return; }
    const bool loading = host_->stream_loading();
    if (clock != nullptr) clock->set_hold(loading);
    if (loading || !(s_.in_window() || host_->streaming_settled())) {
        if (!loading || host_->stream_start().stage == player::StreamStage::Ground) s_.trace_stream_wait();
        s_.hold_play_start();
    }
    const player::StreamStart start = host_->stream_start();
    const bool comes = start.stage != player::StreamStage::Running;
    if (!loading && !(comes && s_.hold_view_start())) return;  // a client's clock is the play's, only its own body waits for the ground
    if (!s_.play_starting() && comes) s_.begin_view_start();  // a client left: the server's world is shown
    if (!s_.play_starting()) return;
    switch (start.stage) {
        case player::StreamStage::Reading: (void)s_.start_step("checking the world's files"); break;
        case player::StreamStage::Opening: (void)s_.start_step(s_.play_start_cancels() ? "opening the streamed world" : Session::kViewedWorld); break;
        case player::StreamStage::Ground: (void)s_.start_step("waiting for the ground", start.active, start.needed); break;
        case player::StreamStage::Running: break;
    }
    s_.play_start_stuck(start.missing);
}

// A networked play goes on: only the view of this world loses its chunks, until another world was shown.
void GameView::stream_fault(const std::string& why) {
    if (s_.net_play() == nullptr) { s_.fail_play(why); return; }
    stream_refused_ = played_key();
    if (host_ != nullptr) host_->end_stream();
    if (sim::Simulation* clock = s_.simulation()) clock->set_hold(false);
    s_.log(core::Severity::Error, "play", "the viewed world is shown without its streamed chunks: " + why);
    s_.note_in_view("The viewed world is shown without its streamed chunks: " + why.substr(0, why.find('\n')));
}

void GameView::on_view_event(Session::ViewEvent e) {
    switch (e) {
        case Session::ViewEvent::PlayPressed: record_pipelines(true); break;
        case Session::ViewEvent::PlayStarted: {
            store_pipelines();
            end_picture_wait();
            own_screen_ = false;
            const bool bound = host_ != nullptr;
            opens_ = !bound && s_.play_starting() && !streamed_world().empty();
            drop_outdated_host();  // the last moment for a play
            if (host_ == nullptr && (bound || !profile_.empty() || !tier_.empty())) s_.open_game_quality(profile_, tier_);
            // Setup reads the view's size: the window binds before the game's code loads
            std::uint32_t tw = 0, th = 0;
            float scale = 1;
            target_size(tw, th, scale);
            scripting::bindings::bind_window(window_, tw, th, scale);
            bound_w_ = bound_h_ = 0;
            bound_scale_ = 0;
            apply_size();
            if (bound) {  // a dropped host is made anew here, so the game's Start finds a renderer
                Want w;
                std::string error;
                if (!ensure_host(error) || !want(w, error) || !follow(w, error)) s_.log(core::Severity::Warning, "game", error);
            }
            apply_gate();  // the game's code loads next: the gate is closed before it reads anything
            if (show_on_play_ && s_.frame_loop && s_.window_request.empty()) s_.window_request = "show:game";
            focus_pending_ = focus_on_play_ && s_.frame_loop && !select_;
            take_pending_focus();
            break;
        }
        case Session::ViewEvent::PlayCode: start_before_code(); break;
        case Session::ViewEvent::PlayStep:
            step_streaming();
            if (picture_waits()) s_.hold_play_start();  // the game does not run on behind a picture nobody sees
            break;
        case Session::ViewEvent::PlayFrame:
            if (host_ && host_->renderer() != nullptr) {
                const auto lock = scripting::bindings::lock_services();
                host_->renderer()->clear_draws();  // of a frame whose picture this view did not draw
            }
            break;
        case Session::ViewEvent::PlayStopping:
            if (pipelines_) pipelines_->playing(false);
            store_pipelines();
            end_picture_wait();
            opens_ = false;
            focus_pending_ = false;
            if (focused_) (void)set_focus(false);
            if (host_) host_->release_world();
            world_key_ = 0;
            break;
        case Session::ViewEvent::ProjectClosing:
            end_recording(false);
            release();
            annotate_draft_.reset();  // it waits in its project's cache
            if (s_.assets() != nullptr && scripting::bindings::bound_assets() == s_.assets()) scripting::bindings::bind_assets(nullptr);
            break;
        case Session::ViewEvent::ProjectOpened:
            sync_choices();
            break;
    }
}

Value GameView::status() const {
    Session& s = const_cast<Session&>(s_);
    Object o;
    o.emplace_back("mode", Value(s.playing() ? "play" : "edit"));
    o.emplace_back("source", Value(source_));
    o.emplace_back("preset", preset_json(preset()));
    std::uint32_t tw = 0, th = 0;
    float scale = 1;
    target_size(tw, th, scale);
    o.emplace_back("width", whole(tw));
    o.emplace_back("height", whole(th));
    o.emplace_back("scale", number(scale));
    o.emplace_back("zoom", Value(one_to_one_ ? "1:1" : "fit"));
    o.emplace_back("statistics", Value(statistics_));
    o.emplace_back("show_on_play", Value(show_on_play_));
    o.emplace_back("focus_on_play", Value(focus_on_play_));
    o.emplace_back("profile", Value(profile_.empty() ? std::string("desktop") : profile_));
    o.emplace_back("tier", Value(tier_));
    o.emplace_back("visible", Value(visible_));
    o.emplace_back("focused", Value(focused_));
    o.emplace_back("interact", Value(interact_));
    o.emplace_back("select", Value(select_));
    o.emplace_back("host", Value(host_ != nullptr));
    o.emplace_back("renders", whole(stats_.renders));
    o.emplace_back("cpu_ms", number(stats_.cpu_ms));
    std::int64_t camera = 0, documents = 0;
    if (ecs::World* world = current_world(); world != nullptr) {
        for (const renderer::CameraEntry& c : renderer::cameras_in_render_order(*world)) if (c.camera.target_texture.id == 0) camera = static_cast<std::int64_t>(c.entity.id());
        for (const scripting::bindings::UiDocumentInfo& d : scripting::bindings::ui_documents()) documents += d.world == world->id() ? 1 : 0;
    }
    o.emplace_back("frame_camera", Value(camera));
    o.emplace_back("documents", Value(documents));
    o.emplace_back("assets_loading", whole(loading_));
    o.emplace_back("impostors_left", whole(impostors_left()));
    if (host_ && host_->renderer() != nullptr && stats_.renders > 0) {
        o.emplace_back("ev100", number(host_->renderer()->stats().exposure_ev100));
        o.emplace_back("gpu_ms", number(host_->last_gpu_frame_ms()));
        o.emplace_back("camera_cuts", whole(host_->renderer()->stats().camera_cuts));
        renderer::append_occlusion_counts(o, host_->renderer()->stats());
    }
    Array issues;
    if (!error_.empty()) issues.emplace_back(error_);
    if (host_) for (const std::string& i : host_->report().issues) issues.emplace_back(i);
    o.emplace_back("issues", Value(std::move(issues)));
    return Value(std::move(o));
}

GameView& game_view(Session& s) {
    std::unique_ptr<CommandState>& state = s.command_state(kStateKey);
    if (state == nullptr) state = std::make_unique<GameView>(s);
    return static_cast<GameView&>(*state);
}

void release_game_view(Session& s) { s.command_state(kStateKey).reset(); }

std::function<std::string()> game_view_draft_keeper(Session& s, std::uint64_t& state) {
    const std::unique_ptr<CommandState>& view = s.command_state(kStateKey);
    return view != nullptr ? static_cast<GameView&>(*view).annotate_draft_keeper(state) : std::function<std::string()>();
}

bool discard_game_view_draft(Session& s) {
    const std::unique_ptr<CommandState>& view = s.command_state(kStateKey);
    return view != nullptr && static_cast<GameView&>(*view).discard_annotate_draft();
}

// ---- the Game tab -----------------------------------------------------------------------------

std::unique_ptr<Panel> make_splash_preview();  // splash_panel.cpp

namespace {
// The Game tab: the game's frame at a preset in Edit and Play Mode, or the splash preview as its second source.
class GamePanel : public Panel {
public:
    static constexpr const char* kNoteOff = "jage-viewport-note jage-viewport-note--off";
    std::string_view id() const noexcept override { return "game"; }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        GameView& v = game_view(s);
        ui::Element& bar = add_child(root, "VisualElement", "game-bar", "jage-panelbar");
        ui::Element& source = add_child(bar, "Dropdown", "game-source", "");
        source.set_attribute("choices", "Game,Splash");
        source.set_selected_index(v.source() == "splash" ? 1 : 0);
        source.on_change = [&s](ui::Element& e) { (void)s.run("game.configure", Value(Object{{"source", Value(e.selected_index() == 1 ? "splash" : "game")}})); };
        if (v.source() == "splash") {
            if (!splash_) splash_ = make_splash_preview();
            splash_->build(s, root);
            return;
        }
        const std::vector<GamePreset> list = v.presets();
        std::string choices;
        std::size_t chosen = 0;
        for (std::size_t i = 0; i < list.size(); ++i) { ui::append_choice(choices, list[i].name); if (list[i].name == v.preset().name) chosen = i; }
        ui::Element& preset = add_child(bar, "Dropdown", "game-preset", "");
        preset.set_attribute("choices", choices);
        preset.set_selected_index(chosen);
        std::vector<std::string> names;
        for (const GamePreset& p : list) names.push_back(p.name);
        preset.on_change = [&s, names](ui::Element& e) { if (e.selected_index() < names.size()) (void)s.run("game.configure", Value(Object{{"preset", Value(names[e.selected_index()])}})); };
        ui::Element& toggles = add_child(bar, "VisualElement", "game-toggles", "jage-segment");
        if (v.preset().kind == "resolution") {
            ui::Element& zoom = add_child(toggles, "Button", "game-zoom", v.one_to_one() ? "jage-seg jage-seg--on" : "jage-seg", "1:1");
            zoom.on_click = [&s, one = v.one_to_one()](ui::Element&) { (void)s.run("game.configure", Value(Object{{"zoom", Value(one ? "fit" : "1:1")}})); };
        }
        ui::Element& select = add_child(toggles, "Button", "game-select", v.selecting() ? "jage-seg jage-seg--on" : "jage-seg", "Select");
        select.set_attribute("tooltip", "Pick a UI document or scene entity in the game image. Edit its transform in the Inspector.");
        select.on_click = [&s, on = v.selecting()](ui::Element&) { (void)s.run("game.configure", Value(Object{{"select", Value(!on)}})); };
        if (!s.playing()) {
            ui::Element& interact = add_child(toggles, "Button", "game-interact", v.interact() ? "jage-seg jage-seg--on" : "jage-seg", "Interact");
            interact.set_attribute("tooltip", "Keys, text and the pointer in the image reach the UI documents in Edit Mode; Escape ends it");
            interact.on_click = [&s, on = v.interact()](ui::Element&) { (void)s.run("game.configure", Value(Object{{"interact", Value(!on)}})); };
        }
        ui::Element& focus = add_child(toggles, "Button", "game-focus-on-play", v.focus_on_play() ? "jage-seg jage-seg--on" : "jage-seg", "Focus on Play");
        focus.set_attribute("tooltip", "Focus Game view on Play: the game takes keys and clicks as soon as Play starts; Shift+Esc gives them back to the editor");
        focus.on_click = [&s, on = v.focus_on_play()](ui::Element&) { (void)s.run("game.configure", Value(Object{{"focus_on_play", Value(!on)}})); };
        ui::Element& stats = add_child(toggles, "Button", "game-stats", v.statistics() ? "jage-seg jage-seg--on" : "jage-seg", "Stats");
        stats.on_click = [&s, on = v.statistics()](ui::Element&) { (void)s.run("game.configure", Value(Object{{"statistics", Value(!on)}})); };
        segment_ends(toggles);
        add_picture_buttons(s, bar, "game");
        // a scene without a camera draws black with its documents, as a player does; one button makes a camera
        if (s.active() != nullptr && lacks_camera(s, v)) {
            ui::Element& line = add_child(root, "VisualElement", "game-no-camera", "jage-panelbar");
            add_child(line, "Label", "", "jage-hint jage-grow", "No camera renders this scene: the game draws black with its UI documents.");
            ui::Element& add = add_child(line, "Button", "game-add-camera", "", s.playing() ? "Stop and Add Camera" : "Add Camera");
            if (s.playing()) add.set_attribute("tooltip", "What is made in Play goes with Stop, so the game stops first and the camera stays in the scene");
            add.on_click = [&s](ui::Element&) {
                if (s.playing() && !s.run("play.stop").ok) return;
                (void)s.run("object.create", Value(Object{{"kind", Value("camera")}}));  // the menu's camera, at the Scene view's place
            };
        }
        if (v.waits_for_play()) add_child(root, "Label", "game-streamed", "jage-hint", "World " + s.world_editing()->world + " is streamed: the Scene view shows it while you edit, this tab shows it from the game's camera in Play Mode.");
        if (!v.last_error().empty()) add_child(root, "Label", "game-error", "jage-console--warning", v.last_error());
        const std::string note = s.play_note();
        add_child(root, "Label", "game-play-note", note.empty() ? kNoteOff : "jage-hint", note);
        ui::Element& canvas = add_child(root, "Canvas", "game-canvas", "jage-viewport jage-game-canvas jage-grow");
        canvas.set_picking(true);
        canvas.set_focusable(true);
        canvas.on_paint = [&s](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint(s, out, r); };
        if (v.empty()) add_child(add_child(canvas, "VisualElement", "", "jage-game-empty"), "Label", "game-empty", "jage-game-empty__text", "Press Play to see the app");
        canvas.set_takes_wheel(true);
        canvas.on_pointer = [&s](ui::Element& e, const ui::PointerEventRef& ev) {
            GameView& view = game_view(s);
            if (ev.kind == "wheel" && view.one_to_one()) { view.pan(-ev.wheel_x, -ev.wheel_y); e.mark_paint_dirty(); return; }  // 1:1 larger than the tab
            const GameView::Placement pl = view.placement();
            if (ev.kind == "down" && ev.button == 1 && pl.width > 0 && pl.height > 0) {
                std::uint32_t tw = 0, th = 0;
                float scale = 1;
                view.target_size(tw, th, scale);
                const double x = static_cast<double>(ev.x - pl.x) / static_cast<double>(pl.width) * tw;
                const double y = static_cast<double>(ev.y - pl.y) / static_cast<double>(pl.height) * th;
                if (x < 0 || y < 0 || x >= tw || y >= th || eyedropper_click(s, "game", x, y)) return;
                if (view.selecting()) {
                    const auto picked = s.run("game.pick", Value(Object{{"x", number(std::floor(x))}, {"y", number(std::floor(y))}, {"mode", Value(ev.ctrl ? "toggle" : ev.shift ? "add" : "replace")}}));
                    if (!picked.ok) s.log(core::Severity::Warning, "game", picked.error);
                    return;
                }
            }
            if (ev.kind != "down" || !s.playing() || view.selecting()) return;
            if (ev.x >= pl.x && ev.y >= pl.y && ev.x < pl.x + pl.width && ev.y < pl.y + pl.height && s.run("game.focus", Value(Object{{"on", Value(true)}})).ok) view.pass_next_release();
        };
        ui::Element& info = s.playing() ? add_child(root, "VisualElement", "game-clock", "jage-toolbar") : bar;
        if (s.playing()) clock_controls(s, info);
        ui::Element& status = add_child(info, "Label", "game-status", "jage-meta jage-grow jage-game-status");
        if (v.statistics()) add_child(root, "Label", "game-occlusion", "jage-meta jage-game-status");
        update_status(s, v, root, status);
        built_key_ = key(s, v);
    }
    void tick(Session& s, ui::Element& root, float dt) override {
        GameView& v = game_view(s);
        if (v.source() == "splash" && splash_) { splash_->tick(s, root, dt); if (splash_->dirty) { splash_->dirty = false; dirty = true; } return; }
        if (key(s, v) != built_key_) { dirty = true; return; }
        if (ui::Element* label = root.find("game-play-note"); label != nullptr) {
            std::string note = s.play_note();
            if (note != label->text()) { label->set_attribute("class", note.empty() ? kNoteOff : "jage-hint"); label->set_text(std::move(note)); }
        }
        if (ui::Element* canvas = root.find("game-canvas")) canvas->set_inline_property("cursor", v.annotate_cursor_style());
        // the numbers and the assets still reading move without a rebuild
        if (ui::Element* label = root.find("game-status"); label != nullptr) update_status(s, v, root, *label);
    }

private:
    static std::string pace(Session& s) {
        const auto* sim = s.simulation();
        if (!sim) return {};
        if (sim->pace() == sim::Pace::Unbounded) return "Max";
        return std::to_string(sim->scale_num()) + (sim->scale_den() == 1 ? "" : "/" + std::to_string(sim->scale_den())) + "x";
    }
    static void clock_controls(Session& s, ui::Element& row) {
        auto& pause = add_child(row, "Button", "game-pause", "", s.paused() ? "Resume" : "Pause");
        pause.on_click = [&s](ui::Element&) { (void)s.run("play.pause"); };
        auto& step = add_child(row, "Button", "game-step", "", "Step");
        step.set_attribute("tooltip", "Pause and advance one simulation step");
        step.on_click = [&s](ui::Element&) { (void)s.run("play.step"); };
        auto& speed = add_child(row, "Dropdown", "game-speed", "");
        speed.set_attribute("tooltip", "Simulation speed");
        static constexpr std::string_view scales[] = {"1/4", "1/2", "1", "2", "4", "10"};
        std::string choices;
        const std::string current = pace(s);
        std::size_t active = std::size(scales);
        for (std::size_t i = 0; i < std::size(scales); ++i) {
            const std::string label = std::string(scales[i]) + "x";
            if (label == current) active = i;
            ui::append_choice(choices, label);
        }
        if (active == std::size(scales)) ui::append_choice(choices, current);
        speed.set_attribute("choices", choices);
        speed.set_selected_index(active);
        speed.set_enabled(s.net_play() == nullptr);
        speed.on_change = [&s](ui::Element& menu) {
            const auto index = menu.selected_index();
            if (index < std::size(scales)) (void)s.run("sim.speed", Value(Object{{"scale", Value(std::string(scales[index]))}, {"pace", Value("realtime")}}));
        };
    }
    // the frame has a camera: an enabled screen camera of the shown world, prefab instances included
    static bool has_camera(const GameView& v) {
        ecs::World* world = v.current_world();
        return world == nullptr || any_screen_camera(*world);
    }
    static bool lacks_camera(const Session& s, const GameView& v) { return (!s.playing() || s.play_camera_checked()) && !has_camera(v); }
    static void update_status(Session& s, GameView& v, ui::Element& root, ui::Element& status) {
        std::uint32_t w = 0, h = 0;
        float scale = 1;
        v.target_size(w, h, scale);
        char buf[160];
        std::snprintf(buf, sizeof buf, "%s  %ux%u @%.4gx", v.selecting() ? (s.playing() ? "Play Mode, selecting" : "Edit Mode, selecting") : s.playing() ? (v.focused() ? "Play Mode, focused (Shift+Esc)" : "Play Mode, click to focus") : v.interact() ? "Edit Mode, interacting" : "Edit Mode", w, h, static_cast<double>(scale));
        std::string text = buf;
        if (v.statistics()) {
            std::snprintf(buf, sizeof buf, "  %.2f ms CPU, %llu frames", v.stats().cpu_ms, static_cast<unsigned long long>(v.stats().renders));
            text += buf;
            if (ui::Element* label = root.find("game-occlusion"); label != nullptr) {
                const renderer::Renderer* r = v.host() != nullptr ? v.host()->renderer() : nullptr;
                std::string counts = r != nullptr && v.stats().renders > 0 ? renderer::occlusion_counts_text(r->stats()) : "Occlusion: no frame";
                if (counts != label->text()) label->set_text(std::move(counts));
            }
        }
        if (std::size_t done = 0, total = 0; scene_view(s).preparing(done, total)) text += "  preparing shaders, " + std::to_string(done) + " of " + std::to_string(total);
        if (const std::size_t loading = v.assets_loading(); loading > 0) { std::snprintf(buf, sizeof buf, "  reading %zu assets", loading); text += buf; }
        if (text != status.text()) status.set_text(std::move(text));
    }
    // what the bar shows: a change rebuilds it
    static std::string key(Session& s, const GameView& v) {
        std::uint32_t w = 0, h = 0;
        float scale = 1;
        v.target_size(w, h, scale);
        std::string k = v.source() + "|" + v.preset().name + "|" + std::to_string(w) + "x" + std::to_string(h) + "|" + (s.playing() ? "p" : "e") + (v.focused() ? "f" : "") + (v.interact() ? "i" : "") + (v.one_to_one() ? "1" : "") +
                        (v.waits_for_play() ? "w" : "") + (lacks_camera(s, v) ? "" : "c") + (v.empty() ? "n" : "") + (v.statistics() ? "s" : "") + (v.focus_on_play() ? "F" : "") + v.last_error();
        if (v.selecting()) k += "|select";
        if (s.playing()) k += (s.paused() ? "|paused" : "|running") + pace(s);
        return k;
    }
    static void paint(Session& s, ui::DrawList& out, const ui::Rect& r) {
        GameView& v = game_view(s);  // the letterbox is the canvas's own background (--bg-input)
        v.set_area(r.x, r.y, r.width, r.height);
        const rhi::TextureHandle target = v.target();
        if (!target.valid() || v.picture_hidden() || v.first_picture_comes()) return;
        std::uint32_t w = 0, h = 0;
        float scale = 1;
        v.target_size(w, h, scale);
        const GameView::Placement pl = v.placement();
        out.push_clip(r);
        out.image(ui::Rect{pl.x, pl.y, pl.width, pl.height}, ui::TextureRef{kGameViewImageKey, w, h}, ui::Color::rgba(1, 1, 1, 1));
        if (v.selecting() && s.primary().valid()) {
            const auto lock = scripting::bindings::lock_services();
            const auto* world = v.current_world();
            const auto entity = s.playing() ? s.play_entity(s.primary()) : edit_mirror(s).entity(s.primary());
            for (const auto& info : scripting::bindings::ui_documents()) {
                if (!world || info.world != world->id() || info.entity != entity.id() || !info.visible) continue;
                const auto* doc = scripting::bindings::ui_document(info.document);
                if (!doc || doc->width() <= 0 || doc->height() <= 0) continue;
                const auto& box = doc->root().box().world;
                const float sx = pl.width / doc->width(), sy = pl.height / doc->height();
                const float edge[4] = {1, 1, 1, 1};
                out.border({pl.x + box.x * sx, pl.y + box.y * sy, box.width * sx, box.height * sy}, ui::Color::rgba(0.45f, 0.65f, 1, 1), edge, nullptr);
            }
        }
        out.pop_clip();
    }
    std::unique_ptr<Panel> splash_;
    std::string built_key_;
};

constexpr CommandParam kNoParams[] = {{"", "", "", false}};
constexpr CommandParam kConfigure[] = {{"preset", "string", "the preset by name (game.presets)", false}, {"zoom", "string", "a resolution preset scaled to fit the tab (fit) or one texel a pixel (1:1)", false},
    {"source", "string", "what the tab shows: game or splash (the splash preview)", false}, {"statistics", "bool", "show CPU time, frame count and occlusion counts in the tab", false},
    {"select", "bool", "pick UI and entities from the image instead of sending input to the game", false},
    {"interact", "bool", "Edit Mode: keys and text reach only the UI documents, the pointer inside the image too (hover, focus, pressed styles); Escape or off ends it and releases those states", false},
    {"profile", "string", "the project profile the game renders with (the host starts again)", false}, {"tier", "string", "a quality tier of that profile, as Quality.SetTier asks it", false},
    {"show_on_play", "bool", "play.start shows the Game tab (on by default)", false},
    {"focus_on_play", "bool", "play.start gives the Game view play focus, so the game takes keys and clicks at once (on by default)", false},
    {"pan_x", "number", "zoom 1:1 on a target larger than the tab: the image's offset from the centre in window points", false}, {"pan_y", "number", "the same downwards", false}};
constexpr CommandParam kPresetAdd[] = {{"name", "string", "the preset's name", true}, {"kind", "string", "free, aspect (width:height inside the tab) or resolution (that many pixels)", true},
    {"width", "number", "aspect: the ratio's width; resolution: pixels", false}, {"height", "number", "aspect: the ratio's height; resolution: pixels", false},
    {"dpi_scale", "number", "resolution: pixels per point (1)", false}, {"safe_insets", "object", "left, top, right, bottom in points", false}, {"orientation", "string", "portrait or landscape", false}};
constexpr CommandParam kPresetRemove[] = {{"name", "string", "a preset the user added", true}};
constexpr CommandParam kRender[] = {{"frames", "number", "frames rendered back to back (1)", false}, {"preset", "string", "the preset to render at (the chosen one stays chosen)", false},
    {"width", "number", "target width in pixels, with height: a resolution of its own for this render", false}, {"height", "number", "target height in pixels", false},
    {"out", "string", "a PNG of the last frame, relative to the project", false}};
constexpr CommandParam kPick[] = {{"x", "number", "pixel from the left of the target", true}, {"y", "number", "pixel from the top of the target", true},
    {"mode", "string", "replace (default), add, toggle or none (query only)", false}};
constexpr CommandParam kFocus[] = {{"on", "bool", "true: the game takes the window's keys and pointer (play mode); false: they go back to the editor", false}};
constexpr CommandParam kPointer[] = {{"x", "number", "target points from the left", true}, {"y", "number", "target points from the top", true},
    {"button", "string", "left, right, middle or none (a move)", false}, {"state", "string", "down, up or move (move)", false}};
constexpr CommandParam kKey[] = {{"key", "string", "a key by name (Space, Escape, A, F5) or character", true, true}, {"down", "bool", "pressed (true) or released", false}};
constexpr CommandParam kText[] = {{"text", "string", "typed text", true}};

Value with_status(Session& s) { return game_view(s).status(); }

CommandResult game_status(Session& s, const CommandArgs&) { return CommandResult::success(with_status(s)); }

CommandResult game_configure(Session& s, const CommandArgs& a) {
    std::string error;
    if (!game_view(s).configure(a.params, error)) return CommandResult::fail(error);
    s.touch("game");
    return CommandResult::success(with_status(s));
}

CommandResult game_cut_camera(Session& s, const CommandArgs&) {
    std::string error;
    if (!game_view(s).cut_camera(error)) return CommandResult::fail(error);
    s.touch("game");
    return CommandResult::success(with_status(s));
}

CommandResult game_presets(Session& s, const CommandArgs&) {
    Array list;
    const std::vector<GamePreset> all = game_view(s).presets();
    for (const GamePreset& p : all) list.push_back(preset_json(p));
    Object o;
    o.emplace_back("presets", Value(std::move(list)));
    o.emplace_back("chosen", Value(game_view(s).preset().name));
    return CommandResult::success(Value(std::move(o)));
}

// The one preset a command changed, by its name: the others and a later change of it stay.
std::optional<GamePreset> named_preset(Session& s, std::string_view name) {
    const std::vector<GamePreset>& all = game_view(s).user_presets();
    for (const GamePreset& p : all) if (p.name == name) return p;
    return {};
}

void step_preset(Session& s, std::string title, const std::string& name, std::optional<GamePreset> before, std::size_t place, std::string chosen) {
    const auto text = [](const std::optional<GamePreset>& p) { return p ? core::json::write(preset_json(*p)) : std::string(); };
    step_by(s, std::move(title), [text, name, before = std::move(before), after = named_preset(s, name), place, chosen = std::move(chosen), now = std::string(game_view(s).preset().name)](Session& at, bool redone) {
        GameView& v = game_view(at);
        if (text(named_preset(at, name)) != text(redone ? before : after)) {
            at.log(core::Severity::Warning, "game", "the Game View preset " + name + " was changed since and stays");
            return;
        }
        std::vector<GamePreset> all = v.user_presets();
        const auto it = std::find_if(all.begin(), all.end(), [&](const GamePreset& p) { return p.name == name; });
        const std::optional<GamePreset>& to = redone ? after : before;
        if (!to) all.erase(it);
        else if (it != all.end()) *it = *to;
        else all.insert(all.begin() + static_cast<std::ptrdiff_t>(std::min(place, all.size())), *to);
        const std::string stands = v.preset().name;
        v.set_user_presets(std::move(all), stands == (redone ? chosen : now) ? (redone ? now : chosen) : stands);
        at.touch("game");
    });
}

std::size_t preset_place(Session& s, std::string_view name) {
    const std::vector<GamePreset>& all = game_view(s).user_presets();
    return static_cast<std::size_t>(std::find_if(all.begin(), all.end(), [&](const GamePreset& p) { return p.name == name; }) - all.begin());
}

CommandResult game_preset_add(Session& s, const CommandArgs& a) {
    GamePreset p;
    std::string error;
    if (!preset_from_json(a.params, p, error)) return CommandResult::fail(error);
    std::optional<GamePreset> before = named_preset(s, p.name);
    const std::size_t place = preset_place(s, p.name);
    std::string chosen(game_view(s).preset().name);
    if (!game_view(s).add_preset(p, error)) return CommandResult::fail(error);
    step_preset(s, "Add Game View Preset " + p.name, p.name, std::move(before), place, std::move(chosen));
    s.touch("game");
    return CommandResult::success(preset_json(p));
}

CommandResult game_preset_remove(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string name = a.str("name");
    std::optional<GamePreset> before = named_preset(s, name);
    const std::size_t place = preset_place(s, name);
    std::string chosen(game_view(s).preset().name);
    if (!game_view(s).remove_preset(name, error)) return CommandResult::fail(error);
    step_preset(s, "Remove Game View Preset " + name, name, std::move(before), place, std::move(chosen));
    s.touch("game");
    return game_presets(s, a);
}

CommandResult game_render(Session& s, const CommandArgs& a) {
    GameView& v = game_view(s);
    std::string error;
    std::uint64_t frames = 1;
    if (!a.whole("frames", 1, 1, 100000, frames, error)) return CommandResult::fail(error);
    // a size for this render only: nothing is chosen, added or saved
    std::optional<GamePreset> once;
    if (const std::string name = a.str("preset"); !name.empty()) {
        for (const GamePreset& p : v.presets()) if (p.name == name) once = p;
        if (!once) return CommandResult::fail("no preset named " + name + ": game.presets lists them");
    }
    if (a.get("width") != nullptr || a.get("height") != nullptr) {
        std::uint64_t w = 0, h = 0;
        if (!a.whole("width", 0, 8, 8192, w, error) || !a.whole("height", 0, 8, 8192, h, error)) return CommandResult::fail(error);
        if (w == 0 || h == 0) return CommandResult::fail("width and height name the size together");
        GamePreset p;
        p.name = "game.render";
        p.kind = "resolution";
        p.width = static_cast<std::uint32_t>(w);
        p.height = static_cast<std::uint32_t>(h);
        once = p;
    }
    if (once) v.set_override(&*once);
    const auto restore = [&] { if (once) v.set_override(nullptr); };
    std::vector<double> times;
    std::vector<std::uint8_t> rgba;
    std::uint32_t width = 0, height = 0;
    const bool out = !a.str("out").empty();
    // a still renders as a deterministic run does: the panels' uploads whole, so no frame waits for one
    scripting::bindings::set_ui_unbounded_uploads(true);
    for (std::uint64_t i = 0; i < frames; ++i) {
        const std::int64_t start = platform::monotonic_ns();
        const bool last = i + 1 == frames;
        if (last && out && s.in_window() && v.render_now(error, nullptr, nullptr, nullptr, false)) {
            if (std::optional<CommandResult> later = picture_later(s, "game", a, &game_render)) { scripting::bindings::set_ui_unbounded_uploads(false); restore(); return std::move(*later); }
        }
        if (!(last && out ? v.render_whole(error, rgba, width, height) : v.render_now(error, nullptr, &width, &height))) { scripting::bindings::set_ui_unbounded_uploads(false); restore(); return CommandResult::fail(error); }
        times.push_back(static_cast<double>(platform::monotonic_ns() - start) / 1e6);
    }
    scripting::bindings::set_ui_unbounded_uploads(false);
    Value status = v.status();
    std::sort(times.begin(), times.end());
    status.set("frames", whole(frames));
    status.set("frame_ms_median", number(times[times.size() / 2]));
    if (out) {
        assets::Image img;
        img.width = width;
        img.height = height;
        img.pixels = std::move(rgba);
        std::string file;
        if (!write_project_output(s, a.str("out"), assets::encode_png(img), file, error)) { restore(); return CommandResult::fail(error); }
        status.set("out", Value(file));
        Object missing;
        say_lacks(s, "game", missing);
        for (auto& [key, value] : missing) status.set(key, std::move(value));
    }
    restore();
    return CommandResult::success(std::move(status));
}

CommandResult game_pick(Session& s, const CommandArgs& a) {
    std::string error;
    std::uint64_t x = 0, y = 0;
    if (!a.get("x") || !a.get("y")) return CommandResult::fail("x and y name the pixel");
    if (a.get("mode") && a.get("mode")->type() != Type::String) return CommandResult::fail("mode is text");
    if (!a.whole("x", 0, 0, 8191, x, error) || !a.whole("y", 0, 0, 8191, y, error)) return CommandResult::fail(error);
    return game_view(s).pick(static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), a.str("mode", "replace"));
}

CommandResult game_focus(Session& s, const CommandArgs& a) {
    GameView& v = game_view(s);
    const bool on = a.flag("on", true);
    if (on && !s.playing()) return CommandResult::fail("play focus holds in play mode only: play.start first");
    if (on && (v.host() == nullptr || !v.visible())) return CommandResult::fail("the Game tab is not shown: window.show panel=game first");
    if (!v.set_focus(on)) return CommandResult::fail("the game view does not take play focus while it shows the splash");
    s.touch("game");
    return CommandResult::success(with_status(s));
}

// Input into the bound window, at the window point of a target point; it reaches the game at the next poll and only with play focus.
CommandResult injected(Session& s) {
    Object o;
    o.emplace_back("applies", Value("next poll"));
    o.emplace_back("focused", Value(game_view(s).focused()));
    o.emplace_back("window", whole(game_view(s).window()));
    return CommandResult::success(Value(std::move(o)));
}

// The editor's own shortcuts and buttons start plays and builds: a caller without project code reaches the game alone.
std::string input_refusal(Session& s, std::string_view tool) {
    const GameView& v = game_view(s);
    return v.focused() || v.interact() ? std::string() : mcp_code_refusal(tool, "needs play focus (game.focus): the editor's own keys and buttons run project code");
}

CommandResult game_pointer(Session& s, const CommandArgs& a) {
    if (std::string why = input_refusal(s, "game.pointer"); !why.empty()) return CommandResult::refusal(std::move(why));
    if (a.get("x") == nullptr || a.get("y") == nullptr) return CommandResult::fail("x and y name the target point");
    const std::string button = a.str("button", "left"), state = a.str("state", "move");
    platform::MouseButton b = platform::MouseButton::Left;
    if (button == "right") b = platform::MouseButton::Right;
    else if (button == "middle") b = platform::MouseButton::Middle;
    else if (button != "left" && button != "none") return CommandResult::fail("button is left, right, middle or none");
    if (state != "down" && state != "up" && state != "move") return CommandResult::fail("state is down, up or move");
    GameView& v = game_view(s);
    float wx = 0, wy = 0;
    v.to_window(static_cast<float>(a.num("x")), static_cast<float>(a.num("y")), wx, wy);
    const platform::ContainedInput contained(!s.project_code_open());
    platform::inject_pointer_place(v.window(), wx, wy);
    if (state != "move" && button != "none") platform::inject_mouse_button(v.window(), b, state == "down");
    return injected(s);
}

CommandResult game_key(Session& s, const CommandArgs& a) {
    const std::string name = a.str("key");
    const std::uint32_t k = scripting::api().input_key_named(name.data(), static_cast<std::uint32_t>(name.size()));
    if (k == 0) return CommandResult::fail("no key is named " + name);
    if (std::string why = input_refusal(s, "game.key"); !why.empty()) return CommandResult::refusal(std::move(why));
    const platform::ContainedInput contained(!s.project_code_open());
    platform::inject_key(game_view(s).window(), static_cast<platform::Key>(k), a.flag("down", true));
    return injected(s);
}

CommandResult game_text(Session& s, const CommandArgs& a) {
    const std::string text = a.str("text");
    if (text.empty()) return CommandResult::fail("text names what is typed");
    if (std::string why = input_refusal(s, "game.text"); !why.empty()) return CommandResult::refusal(std::move(why));
    const platform::ContainedInput contained(!s.project_code_open());
    platform::inject_text(game_view(s).window(), text);
    return injected(s);
}
}  // namespace

std::unique_ptr<Panel> make_game_panel() { return std::make_unique<GamePanel>(); }

void link_game_view_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("game.status", "Game View Status", "View", "", "the Game View: Edit or Play Mode, source, preset, target size and scale, frame camera, EV100, documents drawn, assets still loading, the last frame's times, issues", kNoParams, &game_status, true, false, false, None);
JAGE_EDITOR_COMMAND("game.configure", "Configure Game View", "View", "", "sets the Game View's preset, zoom, source, statistics, Select, Interact (Edit Mode: keys, text and the pointer in the image reach the UI documents; Escape ends it), profile, tier and whether Play shows it and gives it play focus; returns game.status", kConfigure, &game_configure, true, false, false, None);
JAGE_EDITOR_COMMAND("game.presets", "Game View Presets", "View", "", "the Game View's presets: free, the aspects, the resolutions and the user's own, and the chosen one", kNoParams, &game_presets, true, false, false, None);
JAGE_EDITOR_COMMAND("game.preset.add", "Add Game View Preset", "View", "", "adds or replaces a preset of the user (kept in the project's preferences)", kPresetAdd, &game_preset_add, true, false, false, None);
JAGE_EDITOR_COMMAND("game.preset.remove", "Remove Game View Preset", "View", "", "removes a preset of the user", kPresetRemove, &game_preset_remove, true, false, false, None);
JAGE_EDITOR_COMMAND("game.render", "Render Game View", "View", "", "renders the Game View's frame offscreen as the game draws it (Edit or Play Mode): frame times, the status and an optional PNG", kRender, &game_render, true, true, false, None);
JAGE_EDITOR_COMMAND("game.cut_camera", "Cut Game Camera", "View", "", "draws the Game View's next frame as a camera cut: it takes nothing from the frame before (temporal anti-aliasing, occlusion culling)", kNoParams, &game_cut_camera, true, false, false, None);
JAGE_EDITOR_COMMAND("game.pick", "Pick in Game View", "View", "", "selects the front screen UI element's document or the visible scene entity at a target pixel, returning hits, primary, selection, world_entity, editable and the UI hit", kPick, &game_pick, true, true, false, None);
JAGE_EDITOR_COMMAND("game.focus", "Game View Play Focus", "Play", "", "gives the game the editor window's keys and pointer in play mode, as Play does with Focus on Play (Shift+Esc, a click outside, blur or Stop end it)", kFocus, &game_focus, true, false, false, None);
JAGE_EDITOR_COMMAND("game.pointer", "Game View Pointer", "Play", "", "moves, presses or releases the pointer at a target point of the Game View; it reaches the game at the next poll, with play focus", kPointer, &game_pointer, true, false, false, None);
JAGE_EDITOR_COMMAND("game.key", "Game View Key", "Play", "", "presses or releases a key in the Game View's window; it reaches the game at the next poll, with play focus", kKey, &game_key, true, false, false, None);
JAGE_EDITOR_COMMAND("game.text", "Game View Text", "Play", "", "types text into the Game View's window; it reaches the game at the next poll, with play focus", kText, &game_text, true, false, false, None);
