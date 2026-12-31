// splash.get, splash.set and splash.preview, the Game tab's splash source and its "splash:<time>:<W>x<H>" images.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>

#include "edit_step.hpp"
#include "jage/assets/image.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"
#include "jage/splash/splash.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

Value* profile_settings(scene::Project& p, std::string_view profile) {
    if (profile.empty()) return nullptr;
    for (scene::Profile& pr : p.profiles()) if (pr.name == profile) { if (pr.settings.type() != Type::Object) pr.settings = Value(Object{}); return &pr.settings; }
    return nullptr;
}
// the effective settings (project plus profile) with every default filled in
bool effective(scene::Project& p, std::string_view profile, splash::SplashSettings& out, std::vector<std::string>& issues) {
    const Value* prof = profile_settings(p, profile);
    return splash::settings_from_json(splash::project_splash_json(p.settings(), prof), out, issues);
}
bool parse_size(std::string_view s, std::uint32_t& w, std::uint32_t& h) {
    const std::size_t x = s.find('x');
    if (x == std::string_view::npos) return false;
    w = static_cast<std::uint32_t>(std::strtoul(std::string(s.substr(0, x)).c_str(), nullptr, 10));
    h = static_cast<std::uint32_t>(std::strtoul(std::string(s.substr(x + 1)).c_str(), nullptr, 10));
    return w > 0 && h > 0 && w <= 8192 && h <= 8192;
}

CommandResult splash_get(Session& s, const CommandArgs& a) {
    splash::SplashSettings st;
    std::vector<std::string> issues;
    const bool ok = effective(*s.project(), a.str("profile"), st, issues);
    Object o;
    o.emplace_back("splash", splash::settings_to_json(st));
    o.emplace_back("timeline", splash::timeline_to_json(splash::build_timeline(st)));
    Array iss;
    for (const std::string& i : issues) iss.emplace_back(i);
    o.emplace_back("issues", Value(std::move(iss)));
    o.emplace_back("valid", Value(ok));
    return CommandResult::success(Value(std::move(o)));
}

CommandResult splash_set(Session& s, const CommandArgs& a) {
    scene::Project& p = *s.project();
    const std::string field = a.str("field"), profile = a.str("profile");
    const Value* v = a.get("value");
    if (field.empty() || v == nullptr) return CommandResult::fail("splash.set needs field and value");
    EditStep step(s, "Set Splash " + field, "splash " + profile + " " + field);
    Value* settings = &step.project();
    if (!profile.empty()) { settings = profile_settings(p, profile); if (settings == nullptr) return CommandResult::fail("no profile " + profile); }
    if (settings->type() != Type::Object) *settings = Value(Object{});
    Value splash_json = settings->find("splash") != nullptr ? *settings->find("splash") : Value(Object{});
    std::string error;
    if (!splash::set_field(splash_json, field, *v, error)) return CommandResult::fail(error);
    settings->set("splash", splash_json);
    if (!step.done(error)) return CommandResult::fail(error);
    s.touch("splash");
    Object o;
    o.emplace_back("splash", splash_json);
    o.emplace_back("save", s.project_save_result());
    return CommandResult::success(Value(std::move(o)));
}

CommandResult splash_preview(Session& s, const CommandArgs& a) {
    scene::Project& p = *s.project();
    splash::SplashSettings st;
    std::vector<std::string> issues;
    if (!effective(p, a.str("profile"), st, issues)) return CommandResult::fail(issues.empty() ? "invalid splash settings" : issues.front());
    std::uint32_t w = 1280, h = 720;
    if (!a.str("size").empty() && !parse_size(a.str("size"), w, h)) return CommandResult::fail("size is WxH");
    splash::SplashImages images = splash::load_images(st, p.folder(), std::min(w, h), issues);
    std::string status_error;
    const bool in_play = a.flag("in_play");
    if (!splash::draw_status(st, p.folder(), a.str("status"), w, h, images, status_error, !in_play)) issues.push_back("splash: no status line: " + status_error);
    const std::vector<bool> present = images.present();
    const splash::Timeline tl = splash::build_timeline(st, &present);
    // the start's lines show while the frame waits past the logos for scene_ready; in_play: a scene load's loading screen
    splash::FrameParams f = in_play ? splash::play_loading_frame(tl, st, a.num("time", 0), w, h) : splash::evaluate(tl, st, images.sizes(), a.num("time", 0), a.num("scene_ready", 0), w, h);
    f.loading.progress = a.num("progress", -1);
    f.loading.text_width = images.status.width;
    f.loading.text_height = images.status.height;
    Object o;
    o.emplace_back("timeline", splash::timeline_to_json(tl));
    o.emplace_back("frame", splash::frame_to_json(f));
    const std::string given = a.str("out");
    if (!given.empty()) {
        std::string out, out_error, written;
        if (!caller_path(s, "out", given, Reach::Write, out, out_error)) return CommandResult::fail(out_error);
        splash::ReferenceCompositor ref(st, images);
        assets::Image img;
        img.width = w;
        img.height = h;
        ref.render(f, img.pixels);
        if (!write_guarded_output(s, "Write Splash Preview", out, assets::encode_png(img), written, out_error, true)) return CommandResult::fail("cannot write " + out + ": " + out_error);
        o.emplace_back("out", Value(written));
    }
    Array iss;
    for (const std::string& i : issues) iss.emplace_back(i);
    o.emplace_back("issues", Value(std::move(iss)));
    return CommandResult::success(Value(std::move(o)));
}

constexpr CommandParam kGet[] = {{"profile", "string", "platform profile whose overrides apply", false}};
constexpr CommandParam kSet[] = {{"field", "string", "dotted field path (style, logos.0.duration, background_color)", true}, {"value", "any", "the value", true}, {"profile", "string", "set the profile's override instead of the project setting", false}, {"merge", "bool", "a drag: merges with the previous edit", false}};
constexpr CommandParam kPreview[] = {{"time", "number", "seconds since the first frame", false}, {"size", "string", "screen WxH (default 1280x720)", false}, {"scene_ready", "number", "when the first scene is ready (default 0)", false}, {"progress", "number", "the start's thin line or the loading screen's bar, 0 to 1 (default: none)", false}, {"status", "string", "the start's or the loading screen's status line", false}, {"in_play", "bool", "the loading screen of a scene load in play (ring, bar, loading image) at time seconds into it", false}, {"out", "string", "PNG file to write the frame to", false}, {"profile", "string", "platform profile", false}};

// the Game tab's second source: the splash preview with play, a time slider and the screen shape
class SplashPreview : public Panel {
public:
    std::string_view id() const noexcept override { return "game"; }
    void build(Session& s, ui::Element& root) override {
        if (!s.has_project()) { add_child(root, "Label", "", "jage-hint", "No project"); return; }
        splash::SplashSettings st;
        std::vector<std::string> issues;
        (void)effective(*s.project(), "", st, issues);
        total_ = splash::build_timeline(st).total + splash::kFinalFadeSeconds;
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& play = add_child(bar, "Button", "game-play", "", playing_ ? "Pause" : "Play Splash");
        play.on_click = [this](ui::Element&) { if (!playing_ && time_ >= total_) time_ = 0; playing_ = !playing_; dirty = true; };
        ui::Element& slider = add_child(bar, "Slider", "game-time", "jage-grow");
        slider.set_attribute("low", "0");
        char high[32];
        std::snprintf(high, sizeof high, "%.3f", total_);
        slider.set_attribute("high", high);
        slider.set_value(time_);
        slider.on_change = [this](ui::Element& e) { time_ = std::clamp(e.value(), 0.0, total_); playing_ = false; dirty = true; };
        char label[48];
        std::snprintf(label, sizeof label, "%.2f s of %.2f s", time_, total_);
        add_child(bar, "Label", "game-time-label", "jage-dim", label);
        ui::Element& shape = add_child(bar, "Dropdown", "game-shape", "");
        shape.set_attribute("choices", "16:9 landscape,9:16 portrait,1:1 square");
        shape.set_selected_index(shape_);
        shape.on_change = [this](ui::Element& e) { shape_ = std::min<std::size_t>(e.selected_index(), 2); dirty = true; };
        static constexpr const char* kClasses[] = {"jage-game-view jage-game-view--landscape", "jage-game-view jage-game-view--portrait", "jage-game-view jage-game-view--square"};
        static constexpr std::uint32_t kSizes[][2] = {{480, 270}, {270, 480}, {270, 270}};
        ui::Element& view = add_child(root, "Image", "game-view", kClasses[shape_]);
        char src[64];
        std::snprintf(src, sizeof src, "splash:%.3f:%ux%u", time_, kSizes[shape_][0], kSizes[shape_][1]);
        view.set_attribute("src", src);
        for (const std::string& i : issues) add_child(root, "Label", "", "jage-console--warning", i);
    }
    void tick(Session&, ui::Element&, float dt) override {
        if (!playing_) return;
        time_ = std::min(total_, time_ + static_cast<double>(dt));
        if (time_ >= total_) playing_ = false;
        dirty = true;
    }
private:
    double time_ = 0, total_ = 0;
    bool playing_ = false;
    std::size_t shape_ = 0;
};
}  // namespace

std::unique_ptr<Panel> make_splash_preview() { return std::make_unique<SplashPreview>(); }

bool render_splash_preview(Session& session, std::string_view source, std::uint64_t& key, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    // "splash:<time>:<W>x<H>"
    if (!source.starts_with("splash:") || !session.has_project()) return false;
    const std::string rest(source.substr(7));
    const std::size_t colon = rest.find(':');
    if (colon == std::string::npos || !parse_size(std::string_view(rest).substr(colon + 1), width, height)) return false;
    const double t = std::strtod(rest.substr(0, colon).c_str(), nullptr);
    scene::Project& p = *session.project();
    splash::SplashSettings st;
    std::vector<std::string> issues;
    if (!effective(p, "", st, issues)) return false;
    // images decode once per settings revision
    struct Cache { std::string settings; splash::SplashSettings st; splash::SplashImages images; std::unique_ptr<splash::ReferenceCompositor> ref; };
    static std::map<std::string, Cache> caches;
    const std::string folder(p.folder());
    Cache& c = caches[folder];
    // the images follow the settings and the preview's pixel size (the engine logo resolution)
    const std::string text = core::json::write(splash::settings_to_json(st)) + std::to_string(std::min(width, height));
    if (c.settings != text || c.ref == nullptr) {
        c.settings = text;
        c.st = st;
        c.images = splash::load_images(st, folder, std::min(width, height), issues);
        c.ref = std::make_unique<splash::ReferenceCompositor>(c.st, c.images);  // keeps the blurred background between frames
    }
    const std::vector<bool> present = c.images.present();
    const splash::Timeline tl = splash::build_timeline(c.st, &present);
    const splash::FrameParams f = splash::evaluate(tl, c.st, c.images.sizes(), t, 0.0, width, height);
    c.ref->render(f, rgba);
    key = core::fnv1a64("splash-preview") | 1u;
    return true;
}

void link_splash_editor_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("splash.get", "Splash Settings", "Project", "", "the project's splash setting (with a profile's overrides) and its timeline", kGet, &splash_get, true, false, false, None);
JAGE_EDITOR_COMMAND("splash.set", "Set Splash Setting", "Project", "", "sets one field of the splash setting by dotted path and saves project.json", kSet, &splash_set, true, false, true, None);
JAGE_EDITOR_COMMAND("splash.preview", "Preview Splash", "Project", "", "the splash frame at a time: layout, fades and zoom as JSON, optionally the image as PNG", kPreview, &splash_preview, true, false, false, None);
