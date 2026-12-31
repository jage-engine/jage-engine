#include "playback.hpp"

#include <algorithm>
#include <cmath>

#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/text/localization.hpp"
#include "jage/ui/components.hpp"
#include "jage/ui/document.hpp"

namespace jage::sequencer {
namespace {
namespace panels = scripting::bindings;
using ui::PropertyId;
using detail::Time;
using detail::Json;

SubtitleSettings presenter;
std::uint64_t revision = 1;

const Json& field(const Json& item, std::string_view name) {
    static const Json empty;
    const auto* v = item.find(name);
    return v ? *v : empty;
}

std::uint64_t default_panel(const ecs::World& world) {
    for (const auto& a : world.archetypes()) {
        if (!a->has(ecs::type_id<ui::UiDocument>())) continue;
        for (std::uint32_t c = 0; c < a->chunk_count(); ++c) {
            for (std::uint32_t r = 0; r < a->chunk_rows(c); ++r) {
                const auto id = panels::ui_document_of(world, a->entity_at(c, r));
                auto* document = panels::ui_document(id);
                if (document && document->find("subtitle")) return id;
            }
        }
    }
    return 0;
}

struct Animation {
    std::uint64_t panel;
    std::string element;
    PropertyId property;
    Time begin, end;
    bool hold;
    tween::KeyTrack keys{};
    bool written = false;
    Time offset = 0;

    void clear() {
        if (!written) return;
        auto* document = panels::ui_document(panel);
        if (auto* target = document ? document->find(element) : nullptr) target->remove_inline_value(property, this);
        written = false;
    }

    void sample(Time position) {
        if (position < begin || (position > end && !hold)) { clear(); return; }
        auto* document = panels::ui_document(panel);
        auto* target = document ? document->find(element) : nullptr;
        if (!target) return;
        const auto v = tween::sample(keys, std::min(position, end) - begin + offset);
        float values[4]{};
        const auto lanes = property == PropertyId::Translate || property == PropertyId::Scale ? 2u :
            property == PropertyId::Color || property == PropertyId::Tint || property == PropertyId::BackgroundColor ? 4u : 1u;
        for (unsigned i = 0; i < lanes; ++i) values[i] = static_cast<float>(v.v[i]);
        written = target->set_inline_value(property, {values, lanes}, this);
    }
};

struct Cue {
    Time start, end;
    std::uint64_t panel;
    std::string term, speaker;
};

void label(ui::Document* document, std::string_view name, std::string_view text, const void* owner) {
    auto* target = document ? document->find(name) : nullptr;
    if (!target) return;
    target->set_text(text);
    if (text.empty()) target->remove_inline_value(PropertyId::Scale, owner);
    else {
        const float scale[]{presenter.scale, presenter.scale};
        (void)target->set_inline_value(PropertyId::Scale, scale, owner);
    }
}

bool ui_probe() {
    ui::Document document;
    auto& root = document.root();
    root.set_inline_property("opacity", "0.75");
    constexpr float alpha[]{0.25f};
    if (!root.set_inline_value(PropertyId::Opacity, alpha)) return false;
    document.update(0);
    if (root.style().opacity != alpha[0]) return false;
    root.remove_inline_value(PropertyId::Opacity);
    document.update(0);
    return root.style().opacity == 0.75f;
}
JAGE_TEST_SCENE_PROBE("ui", "sequencer", ui_probe);
}  // namespace

void set_subtitles(SubtitleSettings settings) {
    if (!std::isfinite(settings.scale) || settings.scale <= 0) return;
    presenter = std::move(settings);
    ++revision;
}

namespace detail {

struct UiPlayback {
    std::vector<Animation> animations;
    std::vector<std::uint64_t> hidden;
    std::vector<Cue> cues;
    const Cue* active = nullptr;
    std::uint64_t version = 0, style = 0, documents = 0;
    bool held = false, custom = false, ended = false;

    ~UiPlayback() {
        if (held) panels::hold_screen_input(this, false);
    }

    void clear_caption() {
        if (!active) return;
        auto* panel = panels::ui_document(active->panel);
        active = nullptr;
        if (!custom) {
            label(panel, "subtitle", {}, this);
            label(panel, "subtitle-speaker", {}, this);
        }
    }

    void subtitle(Time time, bool preview) {
        if (ended || cues.empty()) return;
        const Cue* cue = nullptr;
        if (presenter.enabled)
            for (const auto& c : cues) if (time >= c.start && time < c.end) cue = &c;
        if (!cue) {
            if (active) {
                clear_caption();
                if (custom && presenter.changed) presenter.changed({}, {});
            }
            return;
        }
        auto* panel = panels::ui_document(cue->panel);
        auto* language = panel ? panel->localization() : nullptr;
        if (!language) language = &panels::current_localization();
        const auto layout = panels::ui_documents_revision();
        if (cue == active && language->version() == version && style == revision && layout == documents) return;
        clear_caption();
        active = cue;
        version = language->version();
        style = revision;
        documents = layout;
        const auto translate = [&](const std::string& term) {
            return !term.empty() ? language->localize(term) : term;
        };
        const auto text = translate(cue->term);
        const auto speaker = translate(cue->speaker);
        custom = !preview && static_cast<bool>(presenter.changed);
        if (custom) {
            const auto changed = presenter.changed;
            changed(text, speaker);
        } else {
            label(panel, "subtitle", text, this);
            label(panel, "subtitle-speaker", speaker, this);
        }
    }
};

bool Playback::bind_ui(const Json& item, Entity target, Time begin, Time end, Time skip) {
    if (!ui) ui = std::make_shared<UiPlayback>();
    const auto lock = panels::lock_services();
    const auto panel = target.valid() ? panels::ui_document_of(world, target) : default_panel(world);
    if (field(item, "type").as_string() == "subtitle") {
        const auto& cues = field(item, "cues").as_array();
        const auto limit = skip > INT64_MAX - (end - begin) ? INT64_MAX : skip + (end - begin);
        for (const auto& c : cues) {
            const auto start = std::max(field(c, "start_ns").as_int(), skip);
            const auto finish = std::min(field(c, "end_ns").as_int(), limit);
            if (start >= limit || finish <= start) continue;
            ui->cues.push_back({begin + (start - skip), begin + (finish - skip), panel, field(c, "term").as_string(), field(c, "speaker").as_string()});
        }
        return true;
    }
    auto* doc = panels::ui_document(panel);
    auto name = field(item, "element").as_string();
    if (name.starts_with('#')) name.erase(0, 1);
    if (!doc || !doc->find(name)) return false;
    const auto prop = jage::ui::parse_property_id(field(item, "property").as_string());
    Animation animation{panel, std::move(name), prop, begin, end, field(item, "after").as_string() == "hold"};
    animation.offset = skip;
    using schema::Kind;
    const auto kind = prop == PropertyId::Translate || prop == PropertyId::Scale ? Kind::Vec2 :
        prop == PropertyId::Color || prop == PropertyId::Tint || prop == PropertyId::BackgroundColor ? Kind::Color :
        prop == PropertyId::Visibility || prop == PropertyId::Display ? Kind::Bool : Kind::F32;
    auto keys = field(item, "keys");
    if (kind == Kind::Bool)
        for (auto& key : keys.as_array()) key.set("step", true);
    if (!read_keys(keys, kind, animation.keys)) return false;
    ui->animations.push_back(std::move(animation));
    return true;
}

void Playback::hold_ui(std::span<const Binding> bindings) {
    if (holds_applied || (!settings.hold_input && settings.hide_documents.empty())) return;
    holds_applied = true;
    const auto lock = panels::lock_services();
    if (!ui) ui = std::make_shared<UiPlayback>();
    if (settings.hold_input) {
        panels::hold_screen_input(ui.get(), true);
        ui->held = true;
    }
    constexpr float hidden[]{0};
    for (const auto& name : settings.hide_documents) {
        const auto it = std::ranges::find(bindings, name, &Binding::name);
        const auto panel = it == bindings.end() ? 0 : panels::ui_document_of(world, it->entity);
        auto* doc = panels::ui_document(panel);
        if (doc && doc->root().set_inline_value(PropertyId::Display, hidden, ui.get())) ui->hidden.push_back(panel);
        else if (it != bindings.end()) warn("cannot hide document " + name);
    }
}

void Playback::move_ui(Time time, Move mode) {
    JAGE_PROFILE_ZONE("sequencer.ui", "sequencer");
    const auto lock = panels::lock_services();
    for (auto& animation : ui->animations) animation.sample(time);
    ui->subtitle(time, mode == Move::Preview);
}

void Playback::refresh_subtitles() {
    if (ui->cues.empty()) return;
    const auto lock = panels::lock_services();
    ui->subtitle(position, settings.preview);
}

bool Playback::lingers() const {
    if (state == State::Held || std::ranges::any_of(poses, &PoseTrack::hold)) return true;
    if (std::ranges::any_of(tracks, [](const Track& track) { return track.active && track.after == After::Hold; })) return true;
    if (shots.skipped ? shots.since_skip < shots.skip_blend : std::ranges::any_of(shots.clips, &Shot::hold)) return true;
    return ui && std::ranges::any_of(ui->animations, [](const Animation& animation) { return animation.hold && animation.written; });
}

void Playback::drop_holds() {
    if (settings.drop_holds) settings.drop_holds(handle);
    if (!ui) return;
    const auto lock = panels::lock_services();
    if (ui->held) { panels::hold_screen_input(ui.get(), false); ui->held = false; }
    for (auto id : ui->hidden)
        if (auto* doc = panels::ui_document(id)) doc->root().remove_inline_value(PropertyId::Display, ui.get());
    ui->hidden.clear();
}

void Playback::release_ui(bool stop) {
    const auto lock = panels::lock_services();
    for (auto& animation : ui->animations) if (stop || !animation.hold) animation.clear();
    if (ui->ended) return;
    ui->ended = true;
    if (ui->held) { panels::hold_screen_input(ui.get(), false); ui->held = false; }
    for (auto id : ui->hidden)
        if (auto* doc = panels::ui_document(id)) doc->root().remove_inline_value(PropertyId::Display, ui.get());
    const bool notify = ui->active && ui->custom;
    ui->clear_caption();
    if (notify && presenter.changed) presenter.changed({}, {});
}

}  // namespace detail
}  // namespace jage::sequencer
