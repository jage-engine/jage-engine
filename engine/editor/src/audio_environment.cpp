// The audio environment in the editor: the audition on the edit mirror, the overlay and its commands, audio.zone.resolve.
#include "jage/editor/audio_environment.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>

#include "jage/audio/audio.hpp"
#include "jage/audio/soundscape.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/app.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/edit_mirror.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/physics/physics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/math.hpp"
#include "jage/scene/components.hpp"
#include "jage/ui/style.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kStateKey = "editor.audio_environment";
constexpr float kPi = 3.14159265f;
constexpr std::size_t kMaxColliderEdges = 4096;

struct AudioEnvironment;
// what the mirror's observer reaches: null once the state is gone
struct Holder { AudioEnvironment* state = nullptr; };

struct AudioEnvironment final : CommandState {
    explicit AudioEnvironment(Session& session) : s(session), holder(std::make_shared<Holder>(Holder{this})) {}
    ~AudioEnvironment() override;
    Session& s;
    std::shared_ptr<Holder> holder;
    // the audition
    bool running = false;
    bool follow_camera = true;
    audio::Listener listener;
    scene::LocalId listener_id;
    std::string listener_scene;
    std::vector<audio::VoiceHandle> voices;   // started by audio.audition source
    ecs::World* attached = nullptr;           // the mirror world the engine holds
    double sync_ms = -1;                      // the last physics::sync of a mirror world the audition took
    // the mirror's LocalToWorld and physics, brought up to date for the audition, the overlay and audio.zone.resolve
    scene::TransformSystem transforms;
    std::uint64_t composed_world = 0;
    const ecs::World* synced = nullptr;
    std::uint64_t synced_binding = 0, synced_transforms = 0;
    // the overlay
    bool overlay = false;
    std::vector<std::string> layers{std::begin(kAudioOverlayLayers), std::end(kAudioOverlayLayers)};
};

AudioEnvironment* find_state(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state(kStateKey);
    return static_cast<AudioEnvironment*>(st.get());
}
AudioEnvironment& state(Session& s) {
    std::unique_ptr<CommandState>& st = s.command_state(kStateKey);
    if (st == nullptr) st = std::make_unique<AudioEnvironment>(s);
    return static_cast<AudioEnvironment&>(*st);
}

// LocalToWorld composed and the bodies synced on the mirror world `w` when its components or transforms moved since the last time.
void bring_up(AudioEnvironment& st, const EditMirror& m, ecs::World& w) {
    if (st.composed_world != w.id()) { st.transforms.reset(); st.composed_world = w.id(); }
    (void)st.transforms.update(w);
    if (st.synced == &w && st.synced_binding == m.binding() && st.synced_transforms == m.transforms()) return;
    const std::int64_t t0 = platform::monotonic_ns();
    physics::sync(w);
    if (st.running) st.sync_ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    st.synced = &w;
    st.synced_binding = m.binding();
    st.synced_transforms = m.transforms();
}

void detach(AudioEnvironment& st, ecs::World& w) {
    audio::detach_world(w);
    physics::release(w);
    if (st.attached == &w) st.attached = nullptr;
    if (st.synced == &w) st.synced = nullptr;
}

void attach(AudioEnvironment& st, const EditMirror& m, ecs::World& w) {
    st.synced = nullptr;
    bring_up(st, m, w);
    audio::attach_world(w, st.s.resolved_root());
    st.attached = &w;
}

// The observer moves the audition from a mirror world that goes to the one that stands; without a state it only lets go of the old.
void observe(Session& s, EditMirror& m, const std::shared_ptr<Holder>& holder) {
    EditMirror* mirror = &m;
    m.set_world_observer([holder, mirror](ecs::World* before, ecs::World* after) {
        AudioEnvironment* st = holder->state;
        if (before != nullptr) {
            if (st != nullptr && st->synced == before) st->synced = nullptr;
            if (audio::attached(*before)) {
                if (st != nullptr) detach(*st, *before);
                else { audio::detach_world(*before); physics::release(*before); }
            }
        }
        if (after != nullptr && st != nullptr && st->running) attach(*st, *mirror, *after);
    });
    (void)s;
}

AudioEnvironment::~AudioEnvironment() {
    holder->state = nullptr;
    if (!running) return;
    audio::set_listener_override(nullptr);
    if (attached != nullptr) { audio::detach_world(*attached); physics::release(*attached); }
}

// The camera's pose as a listener: right +x, up +y, looking down -z.
void camera_listener(const Camera& c, audio::Listener& l) {
    float r[3], u[3], f[3], eye[3];
    camera_axes(c, r, u, f);
    camera_render_eye(c, eye);
    l.position = {eye[0], eye[1], eye[2]};
    scene::Mat4 basis = scene::Mat4::identity();
    for (int i = 0; i < 3; ++i) {
        basis.at(i, 0) = r[i];
        basis.at(i, 1) = u[i];
        basis.at(i, 2) = -f[i];
    }
    l.rotation = renderer::rotation_of(basis);
}

bool placed_listener(EditMirror& m, scene::LocalId id, audio::Listener& out) {
    ecs::World* w = m.world();
    const ecs::Entity e = m.entity(id);
    if (w == nullptr || !e.valid() || !w->enabled(e) || !w->component_enabled(e, ecs::type_id<audio::AudioListener>())) return false;
    const auto* listener = w->get_read<audio::AudioListener>(e);
    const auto* transform = w->get_read<scene::LocalToWorld>(e);
    if (listener == nullptr || transform == nullptr) return false;
    out.position = transform->position();
    out.rotation = renderer::rotation_of(transform->value);
    out.volume = listener->volume;
    return true;
}

bool numbers(const Value* v, std::size_t n, float* out) {
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != n) return false;
    for (std::size_t i = 0; i < n; ++i) {
        if (!v->as_array()[i].is_number() || !std::isfinite(v->as_array()[i].as_double())) return false;
        out[i] = static_cast<float>(v->as_array()[i].as_double());
        if (!std::isfinite(out[i])) return false;
    }
    return true;
}
Value array_of(std::initializer_list<float> values) { Array a; for (const float f : values) a.emplace_back(static_cast<double>(f)); return Value(std::move(a)); }

Value status(AudioEnvironment* st) {
    Object o;
    const bool on = st != nullptr && st->running;
    o.emplace_back("running", on);
    if (on) {
        o.emplace_back("follow_camera", st->follow_camera);
        if (st->listener_id.valid()) o.emplace_back("listener_id", st->listener_id.str());
        const audio::Listener& l = st->listener;
        o.emplace_back("listener", Value(Object{{"position", array_of({l.position.x, l.position.y, l.position.z})}, {"rotation", array_of({l.rotation.x, l.rotation.y, l.rotation.z, l.rotation.w})}, {"volume", Value(static_cast<double>(l.volume))}}));
        o.emplace_back("attached", st->attached != nullptr);
        std::int64_t sounding = 0;
        for (const audio::VoiceHandle v : st->voices) sounding += audio::engine().active(v) ? 1 : 0;
        o.emplace_back("sources", sounding);
        o.emplace_back("zones", static_cast<std::int64_t>(audio::engine().zones().size()));
    }
    if (st != nullptr && st->sync_ms >= 0) o.emplace_back("physics_sync_ms", st->sync_ms);
    return Value(std::move(o));
}

const scene::Document* edited(Session& s) {
    if (s.playing()) return s.play_document();
    const OpenDocument* d = s.active();
    return d != nullptr ? d->doc.get() : nullptr;
}

std::string text_of(const Value& o, std::string_view key) {
    const Value* v = o.find(key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}
float number_of(const Value& o, std::string_view key, float fallback) {
    const Value* v = o.find(key);
    return v != nullptr && v->is_number() ? static_cast<float>(v->as_double()) : fallback;
}

// A document entity's AudioZone as the drawings and the handles read it.
bool zone_of(Session& s, const scene::Document& doc, scene::LocalId id, ZoneShape& out) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const auto it = e->components.find("AudioZone");
    if (it == e->components.end()) return false;
    const Value& z = it->second;
    const std::string shape = text_of(z, "shape");
    out.id = id;
    out.shape = shape == "Sphere" ? 1 : shape == "Collider" ? 2 : 0;
    float size[3] = {10, 4, 10};
    (void)numbers(z.find("size"), 3, size);
    for (int i = 0; i < 3; ++i) out.size[i] = std::fabs(size[i]);
    out.radius = std::fabs(number_of(z, "radius", 5));
    out.blend = std::max(0.0f, number_of(z, "blend", 1));
    out.world = document_matrix(s, doc, id);
    return true;
}

struct P3 { float x = 0, y = 0, z = 0; };
P3 apply(const scene::Mat4& m, P3 p) { return {m.at(0, 0) * p.x + m.at(0, 1) * p.y + m.at(0, 2) * p.z + m.at(0, 3), m.at(1, 0) * p.x + m.at(1, 1) * p.y + m.at(1, 2) * p.z + m.at(1, 3), m.at(2, 0) * p.x + m.at(2, 1) * p.y + m.at(2, 2) * p.z + m.at(2, 3)}; }
float column_length(const scene::Mat4& m, int c) { return std::sqrt(m.at(0, c) * m.at(0, c) + m.at(1, c) * m.at(1, c) + m.at(2, c) * m.at(2, c)); }

void push(AudioOverlay& out, P3 a, P3 b, const ui::Color& c, float width) {
    AudioOverlayLine l;
    l.a[0] = a.x; l.a[1] = a.y; l.a[2] = a.z;
    l.b[0] = b.x; l.b[1] = b.y; l.b[2] = b.z;
    l.colour = c;
    l.width = width;
    out.lines.push_back(l);
}
void box(AudioOverlay& out, const scene::Mat4& m, const float half[3], const ui::Color& c, float width) {
    P3 corner[8];
    for (int k = 0; k < 8; ++k) corner[k] = apply(m, {(k & 1) != 0 ? half[0] : -half[0], (k & 2) != 0 ? half[1] : -half[1], (k & 4) != 0 ? half[2] : -half[2]});
    for (int k = 0; k < 8; ++k)
        for (int bit = 1; bit < 8; bit <<= 1)
            if ((k & bit) == 0) push(out, corner[k], corner[k | bit], c, width);
}
void sphere(AudioOverlay& out, const scene::Mat4& m, float radius, const ui::Color& c, float width) {
    constexpr int kSegments = 48;
    P3 axes[3];
    for (int a = 0; a < 3; ++a) {
        const float len = std::max(1e-8f, column_length(m, a));
        axes[a] = {m.at(0, a) / len, m.at(1, a) / len, m.at(2, a) / len};
    }
    const P3 o{m.at(0, 3), m.at(1, 3), m.at(2, 3)};
    for (int plane = 0; plane < 3; ++plane) {
        const P3 u = axes[(plane + 1) % 3], v = axes[(plane + 2) % 3];
        P3 last;
        for (int i = 0; i <= kSegments; ++i) {
            const float t = 2 * kPi * static_cast<float>(i) / kSegments, cu = std::cos(t) * radius, sv = std::sin(t) * radius;
            const P3 p{o.x + u.x * cu + v.x * sv, o.y + u.y * cu + v.y * sv, o.z + u.z * cu + v.z * sv};
            if (i > 0) push(out, last, p, c, width);
            last = p;
        }
    }
}

// One zone: its shape, the blend shell inside it, a Collider zone's collider, and its name above it.
void draw_zone(Session& s, AudioEnvironment& st, const scene::Document& doc, const ZoneShape& z, bool selected, AudioOverlay& out) {
    const std::size_t first_line = out.lines.size();
    ui::Color line = theme_colour("--audio-zone"), shell = theme_colour("--audio-zone-blend");
    if (!selected) { line.a *= 0.6f; shell.a *= 0.6f; }
    const float width = selected ? 2.0f : 1.0f;
    float top = 0;
    if (z.shape == 0) {
        const float half[3] = {z.size[0] / 2, z.size[1] / 2, z.size[2] / 2};
        box(out, z.world, half, line, width);
        float inner[3];
        bool any = true;
        for (int a = 0; a < 3; ++a) {
            const float len = std::max(1e-8f, column_length(z.world, a));
            inner[a] = std::max(0.0f, half[a] * len - z.blend) / len;
            any = any && inner[a] > 0;
        }
        if (any && z.blend > 0) box(out, z.world, inner, shell, 1);
        top = half[1] * column_length(z.world, 1);
    } else if (z.shape == 1) {
        const float scale = std::max({column_length(z.world, 0), column_length(z.world, 1), column_length(z.world, 2)});
        sphere(out, z.world, z.radius * scale, line, width);
        if (z.blend > 0 && z.radius * scale > z.blend) sphere(out, z.world, z.radius * scale - z.blend, shell, 1);
        top = z.radius * scale;
    } else {
        // the collider's outline, from the bodies of the world the view shows
        ecs::World* w = nullptr;
        ecs::Entity e{};
        if (s.playing()) { w = s.world(); e = s.play_entity(z.id); }
        else {
            EditMirror& m = edit_mirror(s);
            std::string error;
            (void)m.sync(error);
            w = m.world();
            if (w != nullptr) { bring_up(st, m, *w); e = m.entity(z.id); }
        }
        std::vector<physics::Vec3> tris;
        if (w != nullptr && e.valid() && physics::shape_triangles(*w, e, tris)) {
            std::size_t edges = 0;
            float high = -1e30f;
            for (std::size_t t = 0; t + 2 < tris.size() && edges < kMaxColliderEdges; t += 3)
                for (std::size_t k = 0; k < 3; ++k, ++edges) {
                    const physics::Vec3& a = tris[t + k];
                    const physics::Vec3& b = tris[t + (k + 1) % 3];
                    push(out, {a.x, a.y, a.z}, {b.x, b.y, b.z}, line, width);
                    high = std::max(high, a.y);
                }
            top = high > -1e29f ? high - z.world.at(1, 3) : 0;
        }
    }
    const scene::Entity* ent = doc.find(z.id);
    AudioOverlayLabel label;
    label.text = ent != nullptr && !ent->name.empty() ? ent->name : z.id.str();
    label.layer = "zones";
    label.at[0] = z.world.at(0, 3);
    label.at[1] = z.world.at(1, 3) + top;
    label.at[2] = z.world.at(2, 3);
    label.owner = z.id;
    label.component = "AudioZone";
    for (std::size_t i = first_line; i < out.lines.size(); ++i) {
        out.lines[i].owner = label.owner;
        out.lines[i].component = label.component;
    }
    out.labels.push_back(std::move(label));
}

// A document entity's AudioPortal as the drawings and the handles read it.
bool portal_of(Session& s, const scene::Document& doc, scene::LocalId id, PortalShape& out) {
    const scene::Entity* e = doc.find(id);
    if (e == nullptr) return false;
    const auto it = e->components.find("AudioPortal");
    if (it == e->components.end()) return false;
    const Value& p = it->second;
    out.id = id;
    float size[2] = {1, 2};
    (void)numbers(p.find("size"), 2, size);
    out.size[0] = std::fabs(size[0]);
    out.size[1] = std::fabs(size[1]);
    out.open = std::clamp(number_of(p, "open", 1), 0.0f, 1.0f);
    out.world = document_matrix(s, doc, id);
    return true;
}

std::string entity_name(const scene::Document& doc, scene::LocalId id) {
    const scene::Entity* ent = doc.find(id);
    return ent != nullptr && !ent->name.empty() ? ent->name : id.str();
}

// A room: its zone drawn as the zones are, a second outline in its slot's colour and the room's name with its slot.
void draw_room(Session& s, AudioEnvironment& st, const scene::Document& doc, const ZoneShape& z, bool selected, AudioOverlay& out) {
    const std::size_t before = out.lines.size();
    draw_zone(s, st, doc, z, selected, out);
    const ui::Color c = theme_colour("--audio-room");
    for (std::size_t i = before; i < out.lines.size(); ++i) { out.lines[i].component = "AudioRoom"; out.lines[i].colour = c; out.lines[i].width += 0.5f; }
    if (!out.labels.empty()) {
        out.labels.back().component = "AudioRoom";
        out.labels.back().layer = "rooms";
        int slot = -1;
        const auto* mirror = find_edit_mirror(s);
        const auto& env = audio::engine().environment();
        for (const auto& r : env.rooms)
            if (s.playing() ? s.play_entity(z.id).id() == r.entity : mirror && mirror->owner_of(r.entity) == z.id) slot = r.slot;
        out.labels.back().text = "room " + entity_name(doc, z.id) + (slot >= 0 ? ", slot " + std::to_string(slot) : std::string());
    }
}

// A portal: its rectangle, an arrow to its front, a bar across it as open as it is, and its name with its openness.
void draw_portal(const scene::Document& doc, const PortalShape& p, bool selected, AudioOverlay& out) {
    const std::size_t first_line = out.lines.size();
    ui::Color c = theme_colour("--audio-portal");
    if (!selected) c.a *= 0.7f;
    const float w = selected ? 2.0f : 1.5f;
    const float hx = p.size[0] / 2, hy = p.size[1] / 2;
    const P3 a = apply(p.world, {-hx, -hy, 0}), b = apply(p.world, {hx, -hy, 0}), cc = apply(p.world, {hx, hy, 0}), d = apply(p.world, {-hx, hy, 0});
    push(out, a, b, c, w);
    push(out, b, cc, c, w);
    push(out, cc, d, c, w);
    push(out, d, a, c, w);
    const P3 o = apply(p.world, {0, 0, 0}), front = apply(p.world, {0, 0, 0.6f}), tip_l = apply(p.world, {-0.12f, 0, 0.45f}), tip_r = apply(p.world, {0.12f, 0, 0.45f});
    push(out, o, front, c, w);
    push(out, front, tip_l, c, w);
    push(out, front, tip_r, c, w);
    push(out, apply(p.world, {-hx, -hy + 2 * hy * p.open, 0}), apply(p.world, {hx, -hy + 2 * hy * p.open, 0}), c, 1);
    AudioOverlayLabel label;
    char open[32];
    std::snprintf(open, sizeof open, ", open %.2f", static_cast<double>(p.open));
    label.text = "portal " + entity_name(doc, p.id) + open;
    label.layer = "portals";
    const P3 top = apply(p.world, {0, hy, 0});
    label.at[0] = top.x;
    label.at[1] = top.y;
    label.at[2] = top.z;
    label.owner = p.id;
    label.component = "AudioPortal";
    for (std::size_t i = first_line; i < out.lines.size(); ++i) {
        out.lines[i].owner = label.owner;
        out.lines[i].component = label.component;
    }
    out.labels.push_back(std::move(label));
}

// The audition sources' paths to the listener: through each crossing point, or straight in the listener's room.
void draw_paths(const AudioEnvironment& st, AudioOverlay& out) {
    const ui::Color c = theme_colour("--audio-path");
    audio::Engine& e = audio::engine();
    for (const audio::VoiceHandle v : st.voices) {
        if (!e.active(v)) continue;
        const audio::VoiceState vs = e.voice(v);
        audio::PathResult path;
        e.path_to(vs.position, path);
        P3 last{vs.position.x, vs.position.y, vs.position.z};
        for (std::uint32_t k = path.portals; k-- > 0;) {
            const P3 at{path.points[k].x, path.points[k].y, path.points[k].z};
            push(out, last, at, c, 2);
            last = at;
        }
        push(out, last, {st.listener.position.x, st.listener.position.y, st.listener.position.z}, c, 2);
        AudioOverlayLabel label;
        char text[96];
        std::snprintf(text, sizeof text, path.through_walls ? "path through walls %.1f m" : "path %.1f m, %u portals, diffraction %.2f", static_cast<double>(path.length), path.portals, static_cast<double>(path.diffraction));
        label.text = text;
        label.layer = "paths";
        label.at[0] = vs.position.x;
        label.at[1] = vs.position.y + 0.3f;
        label.at[2] = vs.position.z;
        out.labels.push_back(std::move(label));
    }
}

// The last second's surface events: a cross at each, its size by the event's volume, labelled with its kind and surface.
void draw_events(AudioOverlay& out) {
    const ui::Color c = theme_colour("--audio-surface-event");
    for (const audio::SurfaceEventRecord& r : audio::recent_surface_events(1.0)) {
        const float h = 0.15f + 0.35f * std::clamp(r.volume, 0.0f, 1.0f);
        const P3 p{r.position.x, r.position.y, r.position.z};
        push(out, {p.x - h, p.y, p.z}, {p.x + h, p.y, p.z}, c, 2);
        push(out, {p.x, p.y, p.z - h}, {p.x, p.y, p.z + h}, c, 2);
        push(out, {p.x, p.y, p.z}, {p.x, p.y + h, p.z}, c, 2);
        AudioOverlayLabel label;
        label.text = std::string(audio::surface_kind_name(r.kind)) + " " + (r.contact.count > 0 && !r.contact.surface[0].empty() ? std::string(schema::intern_text(r.contact.surface[0])) : std::string("(default)"));
        label.layer = "events";
        label.at[0] = p.x;
        label.at[1] = p.y + h;
        label.at[2] = p.z;
        out.labels.push_back(std::move(label));
    }
}

std::string amount(float value) {
    char text[48];
    std::snprintf(text, sizeof text, "%.2f", static_cast<double>(value));
    return text;
}

std::string decibels(float level) {
    return level > 1e-6f ? amount(20 * std::log10(level)) + " dB" : "silent";
}

void effect_rows(std::vector<std::string>& rows, const std::vector<audio::EffectLevel>& levels) {
    for (const auto& l : levels) {
        std::string text = "  " + l.id + " (" + std::string(audio::dsp::effect_type_name(l.type)) + ")  " + decibels(l.rms);
        if (l.bypass) text += "  bypassed";
        else if (l.type == audio::dsp::EffectType::Compressor) text += "  reduction " + amount(l.reduction_db) + " dB";
        rows.push_back(std::move(text));
    }
}

std::vector<std::string> mix_rows(Session& s) {
    const auto* st = find_state(s);
    if (!s.playing() && (st == nullptr || !st->running)) return {"Audio idle"};
    const auto& engine = audio::engine();
    if (!engine.running()) return {"Audio idle"};
    const auto buses = engine.buses();
    const auto& env = engine.environment();
    std::vector<std::string> rows;
    std::string listener = "Play";
    if (st != nullptr && st->running) {
        listener = st->follow_camera ? "Scene camera" : "Free listener";
        if (st->listener_id.valid() && s.active()) listener = entity_name(*s.active()->doc, st->listener_id);
    }
    const auto& p = engine.listener().position;
    rows.push_back(listener + "  " + amount(p.x) + ", " + amount(p.y) + ", " + amount(p.z));
    const auto zones = engine.zones();
    for (const auto& z : env.listener.zones) {
        std::string text = "Zone " + audio_entity_name(s, z.entity) + " " + amount(z.weight);
        if (z.zone < zones.size()) {
            const auto& zone = zones[z.zone];
            if (zone.behaviours & audio::kZoneReverb) text += "  reverb " + amount(z.reverb);
            if (zone.behaviours & audio::kZoneFilter) text += "  filter " + amount(z.filter);
            if (zone.behaviours & audio::kZoneSnapshot) text += "  snapshot " + amount(z.snapshot);
            if (zone.behaviours & audio::kZoneAmbience) text += "  ambience " + amount(z.ambience);
            if (zone.behaviours & audio::kZoneSurfaces) text += "  surfaces " + amount(z.surfaces);
            if (zone.behaviours & audio::kZoneBusVolumes)
                for (std::size_t k = 0; k < zone.bus_volume_count && k < z.bus_volumes.size(); ++k)
                    text += "  " + std::string(schema::intern_text(zone.bus_volumes[k].bus)) + " " + amount(z.bus_volumes[k]);
        }
        rows.push_back(std::move(text));
    }
    std::vector<bool> reached(env.portals.size());
    for (const auto& node : env.chains)
        for (std::uint32_t i = 0; i < node.count; ++i)
            for (std::uint32_t k = 0; k < node.chain[i].count; ++k) reached[node.chain[i].portals[k]] = true;
    for (std::size_t i = 0; i < env.rooms.size(); ++i) {
        const auto& room = env.rooms[i];
        const bool here = i + 1 == env.listener_room;
        if (!here && room.listener_share == 0 && room.return_gain == 0 && room.slot < 0) continue;
        rows.push_back("Room " + audio_entity_name(s, room.entity) + (here ? " (listener)" : "") +
                       "  share " + amount(room.listener_share) + "  return " + amount(room.return_gain));
    }
    for (std::size_t i = 0; i < env.portals.size(); ++i) {
        if (!reached[i]) continue;
        const auto& portal = env.portals[i];
        std::string text = "Portal " + audio_entity_name(s, portal.entity) + "  gain " + amount(portal.gain);
        if (portal.lowpass_hz > 0) text += "  low-pass " + amount(portal.lowpass_hz) + " Hz";
        rows.push_back(std::move(text));
    }
    for (std::size_t i = 0; i < env.slots.size(); ++i) {
        const auto& slot = env.slots[i];
        if (slot.owner == audio::SlotOwner::Free) continue;
        const auto* chain = slot.chain ? engine.chain(slot.chain) : nullptr;
        const std::string owner = slot.owner == audio::SlotOwner::Probe ? "probe" : audio_entity_name(s, slot.entity);
        rows.push_back("Slot " + std::to_string(i) + "  " + owner + "  send " + amount(slot.send) + (slot.releasing ? "  releasing" : ""));
        rows.push_back((chain ? chain->id : std::string("Reverb")) + "  peak " + decibels(slot.peak));
        effect_rows(rows, slot.levels);
    }
    for (const auto& b : buses) {
        if (b.effects.empty()) continue;
        rows.push_back("Bus " + b.id);
        effect_rows(rows, b.effects);
    }
    return rows;
}

Value mix_value(const std::vector<std::string>& rows) {
    Array result;
    for (const auto& text : rows) result.emplace_back(text);
    return Value(std::move(result));
}

bool layer_on(const AudioEnvironment& st, std::string_view layer) {
    return st.overlay && std::find(st.layers.begin(), st.layers.end(), layer) != st.layers.end();
}

}  // namespace

std::string audio_entity_name(Session& s, std::uint64_t entity) {
    if (s.playing() && s.world() != nullptr) {
        if (const auto* n = s.world()->get_read<scene::EntityName>(ecs::Entity::from_id(entity)); n != nullptr && n->name.hash != 0) return std::string(schema::intern_text(n->name));
    } else if (EditMirror* m = find_edit_mirror(s); m != nullptr && s.active() != nullptr) {
        if (const scene::Entity* e = s.active()->doc->find(m->owner_of(entity)); e != nullptr && !e->name.empty()) return e->name;
    }
    char id[24];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(entity));
    return id;
}

void refresh_audio_inspector(Session& s, ui::Element& root) {
    auto* box = root.find("audio-inspector-mix");
    if (box == nullptr) return;
    const auto rows = mix_rows(s);
    if (box->child_count() != rows.size()) {
        box->clear_children();
        for (const auto& text : rows) add_child(*box, "Label", "", "jage-audio-readout", text);
    } else {
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (box->child(i)->text() != rows[i]) box->child(i)->set_text(rows[i]);
    }
}

void build_audio_controls(Session& s, ui::Element& root, bool inspector) {
    if (s.active() == nullptr) return;
    const auto* selected = s.active()->doc->find(s.primary());
    const bool listener = selected && selected->components.contains("AudioListener");
    const bool running = audition_running(s);
    if (inspector && selected && !running && !listener && !selected->components.contains("AudioZone") &&
        !selected->components.contains("AudioPortal") && !selected->components.contains("AudioRoom") && !selected->components.contains("AudioSource")) return;
    auto& box = add_child(root, "VisualElement", "audio-controls", "jage-struct");
    add_child(box, "Label", "", "jage-struct__title", "Audio environment");
    const auto run = [&s](const char* command, Object args) {
        const auto result = s.run(command, Value(std::move(args)));
        if (!result.ok) s.log(core::Severity::Warning, "audio", result.error);
    };
    if (!s.playing()) {
        auto& listen = add_child(box, "VisualElement", "", "jage-toolbar");
        auto& camera = add_child(listen, "Button", "audio-hear-camera", "", "Hear camera");
        camera.set_attribute("tooltip", "Audition from the Scene camera as it moves");
        camera.on_click = [run](ui::Element&) { run("audio.audition", {{"action", Value("start")}, {"follow_camera", Value(true)}}); };
        auto& place = add_child(listen, "Button", "audio-place-listener", "", "Place listener");
        place.set_attribute("tooltip", "Place a draggable listener at the Scene camera's focus");
        place.on_click = [&s, run](ui::Element&) {
            const auto& c = s.camera;
            audio::Listener pose;
            camera_listener(c, pose);
            float r[3], u[3], f[3];
            camera_axes(c, r, u, f);
            const auto& q = pose.rotation;
            run("audio.audition", {{"action", Value("start")}, {"rotation", array_of({q.x, q.y, q.z, q.w})},
                                   {"position", array_of({c.x + c.focus * f[0], c.y + c.focus * f[1], c.z + c.focus * f[2]})}});
        };
    }
    auto& bar = add_child(box, "VisualElement", "", "jage-toolbar");
    if (!s.playing() && listener) {
        auto& hear = add_child(bar, "Button", "audio-hear-listener", "", "Hear listener");
        hear.set_attribute("tooltip", "Follow the selected AudioListener");
        hear.on_click = [run](ui::Element&) { run("audio.audition", {{"action", Value("start")}, {"listener_id", Value("primary")}}); };
    }
    if (running) {
        auto& stop = add_child(bar, "Button", "audio-end-audition", "", "Stop audition");
        stop.on_click = [run](ui::Element&) { run("audio.audition", {{"action", Value("stop")}}); };
    }
    auto& toggle = add_child(bar, "Button", "audio-toggle-overlay", "", state(s).overlay ? "Hide overlay" : "Show overlay");
    toggle.on_click = [&s, run](ui::Element&) { run("audio.environment.overlay", {{"on", Value(!state(s).overlay)}}); };
    if (inspector) {
        add_child(box, "VisualElement", "audio-inspector-mix");
        refresh_audio_inspector(s, box);
    }
}

ui::Color theme_colour(std::string_view token) {
    static std::once_flag once;
    static std::map<std::string, ui::Color, std::less<>>* tokens = nullptr;
    std::call_once(once, [] {
        tokens = new std::map<std::string, ui::Color, std::less<>>();
        std::string text;
        const std::string path = editor_theme_path();
        if (path.empty() || !platform::read_text(path, text)) return;
        const std::size_t root = text.find(":root");
        const std::size_t open = root == std::string::npos ? std::string::npos : text.find('{', root);
        const std::size_t close = open == std::string::npos ? std::string::npos : text.find('}', open);
        if (close == std::string::npos) return;
        const std::string_view block(text.data() + open + 1, close - open - 1);
        for (std::size_t at = block.find("--"); at != std::string_view::npos; at = block.find("--", at + 2)) {
            const std::size_t colon = block.find(':', at), semi = block.find(';', at);
            if (colon == std::string_view::npos || semi == std::string_view::npos || colon > semi) continue;
            std::string_view value = block.substr(colon + 1, semi - colon - 1);
            while (!value.empty() && value.front() == ' ') value.remove_prefix(1);
            while (!value.empty() && value.back() == ' ') value.remove_suffix(1);
            ui::Color c;
            if (ui::parse_color(value, c)) tokens->emplace(std::string(block.substr(at, colon - at)), c);
        }
    });
    const auto it = tokens->find(token);
    return it != tokens->end() ? it->second : ui::Color::rgba(0.85f, 0.85f, 0.85f, 1);
}

bool audition_running(Session& s) {
    const AudioEnvironment* st = find_state(s);
    return st != nullptr && st->running;
}

void stop_audition(Session& s) {
    AudioEnvironment* st = find_state(s);
    if (st == nullptr || !st->running) return;
    st->running = false;
    audio::set_listener_override(nullptr);
    for (const audio::VoiceHandle v : st->voices) audio::engine().stop(v);
    st->voices.clear();
    if (st->attached != nullptr) detach(*st, *st->attached);
    if (EditMirror* m = find_edit_mirror(s); m != nullptr) m->set_world_observer({});
    audio::engine().reset();
    s.touch("audio");
}

void audition_frame(Session& s, double dt) {
    AudioEnvironment* st = find_state(s);
    if (st == nullptr || !st->running) return;
    if (s.playing() || s.active() == nullptr || (st->listener_id.valid() && st->listener_scene != s.active()->name)) { stop_audition(s); return; }
    JAGE_PROFILE_ZONE("editor.audition", "audio");
    EditMirror& m = edit_mirror(s);
    if (!m.observed()) { st->attached = nullptr; observe(s, m, st->holder); }
    std::string error;
    (void)m.sync(error);
    ecs::World* w = m.world();
    if (w == nullptr) return;
    if (st->attached != w) attach(*st, m, *w);
    else bring_up(*st, m, *w);
    if (st->listener_id.valid() && !placed_listener(m, st->listener_id, st->listener)) {
        s.log(core::Severity::Warning, "audio", "Audition stopped because the selected AudioListener is gone or disabled");
        stop_audition(s);
        return;
    }
    if (st->follow_camera) camera_listener(s.camera, st->listener);
    std::erase_if(st->voices, [](audio::VoiceHandle v) { return !audio::engine().active(v); });
    audio::set_listener_override(&st->listener);
    audio::host_frame(dt);
}

bool audition_listener(Session& s, float out[3], bool movable_only) {
    const AudioEnvironment* st = find_state(s);
    if (st == nullptr || !st->running || (movable_only && (st->follow_camera || st->listener_id.valid()))) return false;
    out[0] = st->listener.position.x;
    out[1] = st->listener.position.y;
    out[2] = st->listener.position.z;
    return true;
}

bool selected_portal(Session& s, PortalShape& out) {
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return false;
    int found = 0;
    for (const scene::LocalId id : s.selection()) {
        PortalShape p;
        ZoneShape z;
        if (zone_of(s, *doc, id, z) || !portal_of(s, *doc, id, p)) continue;
        if (++found == 1) out = p;
    }
    return found == 1;
}

bool selected_zone(Session& s, ZoneShape& out) {
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return false;
    int found = 0;
    for (const scene::LocalId id : s.selection()) {
        ZoneShape z;
        if (!zone_of(s, *doc, id, z)) continue;
        if (++found == 1) out = z;
    }
    return found == 1;
}

void audio_overlay(Session& s, AudioOverlay& out) {
    JAGE_PROFILE_ZONE("editor.audio_overlay", "editor");
    out.lines.clear();
    out.labels.clear();
    out.mix.clear();
    const scene::Document* doc = edited(s);
    if (doc == nullptr) return;
    AudioEnvironment& st = state(s);
    ZoneShape picked;
    const bool one = selected_zone(s, picked);
    const bool zones = layer_on(st, "zones"), rooms = layer_on(st, "rooms");
    bool picked_drawn = false;
    if (zones || rooms) {
        for (const scene::LocalId id : doc->all()) {
            ZoneShape z;
            if (!zone_of(s, *doc, id, z)) continue;
            const scene::Entity* ent = doc->find(id);
            const bool room = ent != nullptr && ent->components.find("AudioRoom") != ent->components.end();
            const bool sel = one && id == picked.id;
            if (room && rooms) draw_room(s, st, *doc, z, sel, out);
            else if (zones) draw_zone(s, st, *doc, z, sel, out);
            else continue;
            picked_drawn = picked_drawn || sel;
        }
    }
    if (one && !picked_drawn) draw_zone(s, st, *doc, picked, true, out);
    PortalShape portal;
    const bool one_portal = selected_portal(s, portal);
    if (layer_on(st, "portals")) {
        for (const scene::LocalId id : doc->all()) {
            PortalShape p;
            if (portal_of(s, *doc, id, p)) draw_portal(*doc, p, one_portal && id == portal.id, out);
        }
    } else if (one_portal) {
        draw_portal(*doc, portal, true, out);
    }
    if (layer_on(st, "paths")) draw_paths(st, out);
    if (layer_on(st, "events")) draw_events(out);
    if (layer_on(st, "mix")) out.mix = mix_rows(s);
}

void paint_audio_overlay(Session& s, const AudioOverlay& overlay, ui::DrawList& out, const ui::Rect& r, std::vector<PlacedLabel>* placed) {
    for (const AudioOverlayLine& l : overlay.lines) {
        float ax = 0, ay = 0, bx = 0, by = 0, d = 0;
        if (!world_to_view(s.camera, r.width, r.height, l.a, ax, ay, d) || !world_to_view(s.camera, r.width, r.height, l.b, bx, by, d)) continue;
        out.line(r.x + ax, r.y + ay, r.x + bx, r.y + by, l.width, l.colour);
    }
    if (placed == nullptr) return;
    placed->clear();
    constexpr float line_height = 18;
    const auto capacity = static_cast<std::size_t>(std::clamp(r.height / line_height, 0.0f, static_cast<float>(overlay.mix.size())));
    for (std::size_t i = 0; i < overlay.mix.size() && i < capacity; ++i) {
        const bool clipped = i + 1 == capacity && overlay.mix.size() > capacity;
        placed->push_back({clipped ? "More in Inspector" : overlay.mix[i], 0, line_height * static_cast<float>(i + 1), true});
    }
    for (const AudioOverlayLabel& l : overlay.labels) {
        float x = 0, y = 0, d = 0;
        if (!world_to_view(s.camera, r.width, r.height, l.at, x, y, d) || x < 0 || y < 0 || x > r.width || y > r.height) continue;
        placed->push_back(PlacedLabel{l.text, x, y});
    }
}

namespace {

CommandResult audio_audition(Session& s, const CommandArgs& a) {
    const std::string action = a.str("action");
    AudioEnvironment* existing = find_state(s);
    if (action.empty()) return CommandResult::success(status(existing));
    if (action == "stop") {
        stop_audition(s);
        return CommandResult::success(status(find_state(s)));
    }
    float position[3] = {0, 0, 0}, rotation[4] = {0, 0, 0, 1};
    const bool posed = a.get("position") != nullptr;
    if (posed && !numbers(a.get("position"), 3, position)) return CommandResult::fail("position is [x, y, z] in metres");
    if (a.get("rotation") != nullptr && !numbers(a.get("rotation"), 4, rotation)) return CommandResult::fail("rotation is a quaternion [x, y, z, w]");
    if (action == "start" || action == "listener") {
        if (s.playing()) return CommandResult::fail("stop play before auditioning the scene");
        if (s.active() == nullptr) return CommandResult::fail("no active scene");
        if (action == "listener" && (existing == nullptr || !existing->running)) return CommandResult::fail("start the audition first");
        const bool camera = a.flag("follow_camera");
        const bool placed = a.get("listener_id") != nullptr;
        if ((placed && (posed || camera)) || (camera && posed) || (!posed && a.get("rotation")))
            return CommandResult::fail("choose one listener: listener_id, position or follow_camera");
        if (!posed && !placed && !camera && action == "listener") return CommandResult::fail("listener needs listener_id, position or follow_camera");
        std::string error;
        scene::LocalId id;
        audio::Listener listener;
        if (placed) {
            const std::string key = a.str("listener_id");
            id = key == "primary" ? s.primary() : scene::LocalId::parse(key);
            EditMirror& m = edit_mirror(s);
            if (!id.valid() || !m.sync(error) || !placed_listener(m, id, listener))
                return CommandResult::fail("listener_id needs an enabled AudioListener with a transform");
        } else if (posed) {
            listener.position = {position[0], position[1], position[2]};
            listener.rotation = {rotation[0], rotation[1], rotation[2], rotation[3]};
            if (action == "listener" && !a.get("rotation")) listener.rotation = existing->listener.rotation;
        }
        if (!audio::ensure_started(error)) return CommandResult::fail("audio: " + error);
        AudioEnvironment& st = state(s);
        if (!st.running) {
            audio::set_project_root(s.resolved_root());
            std::vector<std::string> issues;
            (void)audio::load_project_audio(s.project_folder(), issues);
            for (const std::string& i : issues) s.log(core::Severity::Warning, "audio", i);
            st.sync_ms = -1;
        }
        if (!st.running || posed || placed || camera) {
            st.listener_id = id;
            st.listener_scene = s.active()->name;
            st.follow_camera = !posed && !placed;
            st.listener = listener;
        }
        st.running = true;
        audition_frame(s, 0);
        s.touch("audio");
        return CommandResult::success(status(&st));
    }
    if (existing == nullptr || !existing->running) return CommandResult::fail("the audition is not running: audio.audition action=start");
    AudioEnvironment& st = *existing;
    if (action == "source") {
        audio::Engine& e = audio::engine();
        audio::PlayOptions o;
        const audio::Vec3 at = posed ? audio::Vec3{position[0], position[1], position[2]} : st.listener.position;
        o.position = at;
        o.loop = a.flag("loop");
        audio::VoiceHandle v;
        const std::string group = a.str("group"), clip = a.str("clip");
        std::string error;
        if (!group.empty()) {
            const audio::GroupId g = e.find_group(group);
            if (g == 0) return CommandResult::fail("no sound group " + group + " in the project");
            v = e.play(g, o);
        } else if (!clip.empty()) {
            const std::uint64_t asset = assets::AssetId::parse(clip).value;
            std::string file;
            if (asset == 0 && !assets_path(s, "clip", clip, file, error)) return CommandResult::fail(error);
            audio::ClipRef c = asset != 0 ? audio::load_clip_asset(s.project_folder(), asset, e.desc().clips, error) : audio::load_clip_file(file, e.desc().clips, error);
            if (c == nullptr) return CommandResult::fail(error.empty() ? "no clip " + clip : error);
            audio::PlaybackParams p;
            p.loop = o.loop;
            v = e.play(c, p, o);
        } else {
            return CommandResult::fail("source needs group (a sound group id) or clip (an audio asset id or a path under assets/)");
        }
        if (!v.valid()) return CommandResult::fail("the play was refused (limit, retrigger or no variation)");
        st.voices.push_back(v);
        Value out = status(&st);
        out.set("voice", Value(v.packed()));
        return CommandResult::success(std::move(out));
    }
    return CommandResult::fail("action is start, stop, listener or source (none: the audition's state)");
}

Value levels_value(const std::vector<audio::EffectLevel>& levels) {
    Array a;
    for (const audio::EffectLevel& l : levels) {
        Object o;
        o.emplace_back("id", Value(l.id));
        o.emplace_back("type", Value(std::string(audio::dsp::effect_type_name(l.type))));
        o.emplace_back("peak", Value(static_cast<double>(l.peak)));
        o.emplace_back("rms", Value(static_cast<double>(l.rms)));
        if (l.type == audio::dsp::EffectType::Compressor) o.emplace_back("reduction_db", Value(static_cast<double>(l.reduction_db)));
        o.emplace_back("bypass", Value(l.bypass));
        a.emplace_back(Value(std::move(o)));
    }
    return Value(std::move(a));
}

CommandResult audio_environment(Session& s, const CommandArgs&) {
    audio::Engine& e = audio::engine();
    Value v = audio::environment_value(e);
    // each slot's chain with the level after each effect, and each bus's chain levels
    const audio::EnvironmentState& env = e.environment();
    if (Value* slots = v.find("slots"); slots != nullptr && slots->type() == core::json::Type::Array)
        for (std::size_t i = 0; i < slots->as_array().size() && i < env.slots.size(); ++i) {
            Value& slot = slots->as_array()[i];
            const audio::SlotState& st = env.slots[i];
            if (slot.find("chain") == nullptr) {
                const audio::EffectChainDesc* chain = st.chain != 0 ? e.chain(st.chain) : nullptr;
                slot.set("chain", Value(chain != nullptr ? chain->id : std::string()));
            }
            if (slot.find("levels") == nullptr) slot.set("levels", levels_value(st.levels));
        }
    Array buses;
    const auto bus_states = e.buses();
    v.set("mix", mix_value(mix_rows(s)));
    for (const audio::BusState& b : bus_states) {
        if (b.effects.empty()) continue;
        Object o;
        o.emplace_back("bus", Value(b.id));
        o.emplace_back("effects", levels_value(b.effects));
        buses.emplace_back(Value(std::move(o)));
    }
    v.set("bus_effects", Value(std::move(buses)));
    v.set("chain_swaps", Value(static_cast<std::int64_t>(e.chain_swaps())));
    v.set("audition", Value(audition_running(s)));
    v.set("playing", Value(s.playing()));
    return CommandResult::success(std::move(v));
}

CommandResult audio_zone_resolve(Session& s, const CommandArgs& a) {
    float p[3];
    for (int i = 0; i < 3; ++i) {
        const char* key = i == 0 ? "x" : i == 1 ? "y" : "z";
        const Value* v = a.get(key);
        if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double())) return CommandResult::fail("x, y and z name the point in metres");
        p[i] = static_cast<float>(v->as_double());
    }
    EditMirror& m = edit_mirror(s);
    std::string error;
    (void)m.sync(error);
    ecs::World* w = m.world();
    if (w == nullptr) return CommandResult::fail("no active scene");
    AudioEnvironment& st = state(s);
    bring_up(st, m, *w);
    audio::ZoneFold fold;
    std::vector<audio::ZoneState> zones;
    audio::fold_world_zones(*w, s.project_folder(), audio::Vec3{p[0], p[1], p[2]}, fold, zones);
    return CommandResult::success(audio::fold_value(fold, zones));
}

bool point_named(const CommandArgs& a, std::string_view key, float p[3]) {
    const Value* v = a.get(key);
    if (v == nullptr || v->type() != core::json::Type::Array || v->as_array().size() != 3) return false;
    for (int i = 0; i < 3; ++i) {
        const Value& c = v->as_array()[static_cast<std::size_t>(i)];
        if (!c.is_number() || !std::isfinite(c.as_double())) return false;
        p[i] = static_cast<float>(c.as_double());
    }
    return true;
}

// For a source and a listener point of the edit mirror: both rooms, the portal chain with its crossings, the length, diffraction and gains.
CommandResult audio_room_resolve(Session& s, const CommandArgs& a) {
    float src[3], ears[3];
    if (!point_named(a, "source", src)) return CommandResult::fail("source is the sound's [x, y, z] in metres");
    if (!point_named(a, "listener", ears)) {
        if (!audition_listener(s, ears)) return CommandResult::fail("listener is the listener's [x, y, z] in metres (default: the audition's listener)");
    }
    EditMirror& m = edit_mirror(s);
    std::string error;
    (void)m.sync(error);
    ecs::World* w = m.world();
    if (w == nullptr) return CommandResult::fail("no active scene");
    bring_up(state(s), m, *w);
    audio::PathResult path;
    audio::EnvironmentState env;
    std::vector<audio::ZoneState> zones;
    audio::world_path(*w, s.project_folder(), audio::Vec3{ears[0], ears[1], ears[2]}, audio::Vec3{src[0], src[1], src[2]}, path, env, zones);
    Value out = audio::path_value(env, path);
    out.set("rooms", audio::rooms_value(env));
    // the dry gain and low-pass as a voice with the group defaults hears them, and the sends it makes
    out.set("dry_gain", Value(static_cast<double>(path.gain)));
    out.set("dry_lowpass_hz", Value(static_cast<double>(path.portal_lowpass_hz)));
    Array sends;
    const std::uint32_t nodes[2] = {path.room, path.second_room};
    const float weights[2] = {path.weight, 1 - path.weight};
    for (int k = 0; k < 2; ++k) {
        if (nodes[k] == 0 || nodes[k] - 1 >= env.rooms.size() || !(weights[k] > 0)) continue;
        Object o;
        char room[24];
        std::snprintf(room, sizeof room, "%016llx", static_cast<unsigned long long>(env.rooms[nodes[k] - 1].entity));
        o.emplace_back("room", Value(std::string(room)));
        o.emplace_back("kind", Value("own-room"));
        o.emplace_back("level", Value(static_cast<double>(weights[k])));
        sends.emplace_back(Value(std::move(o)));
    }
    if (path.listener_room != 0 && path.listener_room - 1 < env.rooms.size()) {
        Object o;
        o.emplace_back("kind", Value("listener"));
        o.emplace_back("level", Value(static_cast<double>(path.gain * (path.same_room ? 1.0f : env.rooms[path.listener_room - 1].arrival_send))));
        sends.emplace_back(Value(std::move(o)));
    }
    out.set("sends", Value(std::move(sends)));
    return CommandResult::success(std::move(out));
}

bool point_of(const CommandArgs& a, float p[3]) {
    for (int i = 0; i < 3; ++i) {
        const char* key = i == 0 ? "x" : i == 1 ? "y" : "z";
        const Value* v = a.get(key);
        if (v == nullptr || !v->is_number() || !std::isfinite(v->as_double())) return false;
        p[i] = static_cast<float>(v->as_double());
    }
    return true;
}

// The surfaces under a point of the edit mirror (or the play world while playing): a ray down and the terrain's blend.
CommandResult audio_surface_at(Session& s, const CommandArgs& a) {
    float p[3];
    if (!point_of(a, p)) return CommandResult::fail("x, y and z name the point in metres");
    ecs::World* w = nullptr;
    if (s.playing()) {
        w = s.world();
    } else {
        EditMirror& m = edit_mirror(s);
        std::string error;
        (void)m.sync(error);
        w = m.world();
        if (w != nullptr) bring_up(state(s), m, *w);
    }
    if (w == nullptr) return CommandResult::fail("no active scene");
    const audio::SurfaceContact c = audio::surface_contact_at(*w, audio::Vec3{p[0], p[1], p[2]});
    Array contact;
    for (std::uint32_t i = 0; i < c.count; ++i)
        contact.emplace_back(Value(Object{{"surface", Value(std::string(schema::intern_text(c.surface[i])))}, {"weight", Value(static_cast<double>(c.weight[i]))}}));
    Object o;
    o.emplace_back("at", array_of({p[0], p[1], p[2]}));
    o.emplace_back("contact", Value(std::move(contact)));
    o.emplace_back("hit", c.count > 0);
    return CommandResult::success(Value(std::move(o)));
}

// One surface event now: through the audition's engine with the mirror's zones while it runs, else the engine as it stands.
CommandResult audio_surface_play(Session& s, const CommandArgs& a) {
    audio::SurfaceEventDesc d;
    if (!audio::surface_kind_from_name(a.str("kind", "footstep_walk"), d.kind)) return CommandResult::fail("kind is footstep_walk, footstep_run, land, impact or slide");
    float p[3] = {0, 0, 0};
    if (a.get("x") != nullptr || a.get("y") != nullptr || a.get("z") != nullptr) {
        if (!point_of(a, p)) return CommandResult::fail("x, y and z name the point in metres");
    } else if (!audition_listener(s, p)) {
        p[0] = p[1] = p[2] = 0;
    }
    std::string error;
    if (!audio::ensure_started(error)) return CommandResult::fail("audio: " + error);
    audio::SurfaceTable table;
    if (!audio::surface_table(0, table)) {
        if (!audio::load_surface_table(s.project_folder(), 0, error)) return CommandResult::fail("no surface table: " + error);
        (void)audio::surface_table(0, table);
    }
    const std::string surface = a.str("surface");
    if (!surface.empty() && table.find(surface) == nullptr) return CommandResult::fail("no surface " + surface + " in the surface table");
    d.contact.include(surface.empty() ? schema::StringId{} : schema::intern(surface), 1);
    d.position = audio::Vec3{p[0], p[1], p[2]};
    d.strength = static_cast<float>(a.num("strength", 1));
    d.moisture = static_cast<float>(a.num("moisture", -1));
    const std::uint32_t voices = audio::play_surface_event(d);
    Object o;
    o.emplace_back("voices", static_cast<std::int64_t>(voices));
    o.emplace_back("audition", audition_running(s));
    const std::vector<audio::SurfaceEventRecord> recent = audio::recent_surface_events(0.0);
    if (!recent.empty()) o.emplace_back("event", audio::surface_event_value(recent.back()));
    s.touch("audio");
    return CommandResult::success(Value(std::move(o)));
}

CommandResult audio_environment_overlay(Session& s, const CommandArgs& a) {
    AudioEnvironment& st = state(s);
    const Value* on = a.get("on");
    if (on != nullptr && on->type() != core::json::Type::Bool) return CommandResult::fail("on is true or false");
    if (const Value* layers = a.get("layers"); layers != nullptr) {
        if (layers->type() != core::json::Type::Array) return CommandResult::fail("layers is a list of layer names");
        std::vector<std::string> wanted;
        for (const Value& l : layers->as_array()) {
            const std::string name = l.type() == core::json::Type::String ? l.as_string() : core::json::write_line(l);
            if (std::find(std::begin(kAudioOverlayLayers), std::end(kAudioOverlayLayers), name) == std::end(kAudioOverlayLayers)) {
                std::string known;
                for (const std::string_view k : kAudioOverlayLayers) known += (known.empty() ? "" : ", ") + std::string(k);
                return CommandResult::fail("no overlay layer " + name + "; the layers are " + known);
            }
            if (std::find(wanted.begin(), wanted.end(), name) == wanted.end()) wanted.push_back(name);
        }
        st.layers = std::move(wanted);
    }
    if (on != nullptr) st.overlay = on->as_bool();
    // one viewport frame of it: the draw list built and drawn at the view's size
    const float width = static_cast<float>(a.num("width", 800)), height = static_cast<float>(a.num("height", 600));
    const std::int64_t t0 = platform::monotonic_ns();
    AudioOverlay overlay;
    audio_overlay(s, overlay);
    ui::DrawList list;
    std::vector<PlacedLabel> placed;
    paint_audio_overlay(s, overlay, list, ui::Rect{0, 0, width, height}, &placed);
    const double ms = static_cast<double>(platform::monotonic_ns() - t0) / 1e6;
    Object o;
    o.emplace_back("on", st.overlay);
    Array layers, known, labels;
    for (const std::string& l : st.layers) layers.emplace_back(l);
    for (const std::string_view k : kAudioOverlayLayers) known.emplace_back(std::string(k));
    for (const AudioOverlayLabel& l : overlay.labels) labels.emplace_back(Value(Object{{"text", Value(l.text)}, {"layer", Value(l.layer)}, {"at", array_of({l.at[0], l.at[1], l.at[2]})}}));
    o.emplace_back("layers", Value(std::move(layers)));
    o.emplace_back("known", Value(std::move(known)));
    o.emplace_back("labels", Value(std::move(labels)));
    o.emplace_back("mix", mix_value(overlay.mix));
    o.emplace_back("lines", static_cast<std::int64_t>(overlay.lines.size()));
    o.emplace_back("in_view", static_cast<std::int64_t>(placed.size()));
    o.emplace_back("draw_ms", ms);
    if (on || a.get("layers")) s.touch("audio");
    return CommandResult::success(Value(std::move(o)));
}

CommandResult soundscape_command(Session& s, const CommandArgs& args) {
    if (s.playing()) return CommandResult::fail("Stop Play before auditioning a soundscape");
    if (args.flag("stop")) {
        stop_audition(s);
        return CommandResult::success(status(find_state(s)));
    }
    const auto* time = args.get("hour");
    if (time && (!time->is_number() || !std::isfinite(time->as_double()) || time->as_double() < 0 || time->as_double() >= 24))
        return CommandResult::fail("hour must be in [0,24)");
    const float hour = static_cast<float>(args.num("hour", -1));
    std::string error;
    auto& mirror = edit_mirror(s);
    if (!mirror.sync(error) || !mirror.world()) return CommandResult::fail(error.empty() ? "No edit world" : error);
    const auto event = args.str("event");
    ecs::Entity character{};
    if (args.get("event")) {
        character = mirror.entity(args.get("id") ? scene::LocalId::parse(args.str("id")) : s.primary());
        const auto* profile = mirror.world()->get_read<audio::CharacterSoundProfile>(character);
        bool found = false;
        if (profile && mirror.world()->enabled(character)) {
            for (const auto& cue : profile->cues) if (schema::intern_text(cue.event) == event) found = true;
        }
        if (!found || event.empty()) return CommandResult::fail("Select a character with a matching event in CharacterSoundProfile");
    }
    if (!audition_running(s)) {
        auto start = s.run("audio.audition", Value(Object{{"action", Value("start")}, {"follow_camera", Value(true)}}));
        if (!start.ok) return start;
    } else audition_frame(s, 0);
    if (!audition_running(s)) return CommandResult::fail("No active audition listener");
    const auto stats = audio::preview_soundscape(*mirror.world(), hour, character, event);
    if (!event.empty() && !stats.triggered) return CommandResult::fail("No playable sound group for this event");
    Object result;
    result.emplace_back("running", true);
    result.emplace_back("hour", static_cast<double>(stats.hour));
    result.emplace_back("emitters", static_cast<int>(stats.emitters));
    result.emplace_back("beds", static_cast<int>(stats.beds));
    result.emplace_back("shots", static_cast<int>(stats.shots));
    result.emplace_back("characters", static_cast<int>(stats.characters));
    result.emplace_back("triggered", static_cast<int>(stats.triggered));
    result.emplace_back("missing", static_cast<int>(stats.missing));
    return CommandResult::success(Value(std::move(result)));
}

constexpr CommandParam kSoundscape[] = {
    {"hour", "number", "override the sky hour in [0,24)", false},
    {"event", "string", "audition this character cue", false},
    {"id", "string", "character entity id, defaults to the current selection", false},
    {"stop", "bool", "end the edit audition", false}
};

constexpr CommandParam kAudition[] = {{"action", "string", "start, stop, listener or source (none: the state)", false},
                                      {"listener_id", "string", "start, listener: follow an enabled AudioListener by scene id or primary", false},
                                      {"position", "array", "start, listener: the listener's [x, y, z]; source: where it plays (default: the listener)", false},
                                      {"rotation", "array", "start, listener: the listener's quaternion [x, y, z, w]", false},
                                      {"follow_camera", "bool", "start, listener: the listener follows the Scene view's camera (start's default without position)", false},
                                      {"group", "string", "source: a sound group id", false}, {"clip", "string", "source: an audio asset id or a path under assets/", false},
                                      {"loop", "bool", "source: loops instead of playing once", false}};
constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kSurfacePlay[] = {{"kind", "string", "footstep_walk (default), footstep_run, land, impact or slide", false},
                                         {"surface", "string", "a surface of the project's table (default: its default surface)", false},
                                         {"strength", "number", "a speed in m/s for a kind with a range in the table's kinds, else the volume (default 1)", false},
                                         {"moisture", "number", "0 dry to 1 wet (default: SurfaceSounds.Moisture)", false},
                                         {"x", "number", "metres (default: the audition's listener)", false}, {"y", "number", "metres", false}, {"z", "number", "metres", false}};
constexpr CommandParam kPoint[] = {{"x", "number", "metres", true}, {"y", "number", "metres", true}, {"z", "number", "metres", true}};
constexpr CommandParam kRoomResolve[] = {{"source", "array", "the sound's [x, y, z] in metres", true}, {"listener", "array", "the listener's [x, y, z] (default: the audition's listener)", false}};
constexpr CommandParam kOverlay[] = {{"on", "bool", "the overlay on or off", false}, {"layers", "array", "the layers it draws: zones, events (the last second's surface events), rooms, portals, paths (the audition sources'), mix (live weights and chain levels)", false},
                                     {"width", "number", "the viewport's width in points the answer's frame is drawn at (800)", false}, {"height", "number", "its height (600)", false}};

}  // namespace
}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("audio.soundscape", "Audition Soundscape", "Audio", "", "hear ambient layers and character sounds in the edit scene", kSoundscape, &soundscape_command, true, true, false, None);
JAGE_EDITOR_COMMAND("audio.audition", "Audition", "Audio", "", "hears the scene without play mode through the edit mirror: start, stop, the listener (a placed AudioListener, pose or Scene camera) and a source at a point", kAudition, &audio_audition, true, true, false, None);
JAGE_EDITOR_COMMAND("audio.environment", "Audio Environment", "Audio", "", "the engine's environment: the zones at the listener with their weights, rooms, portals, slots, sends, chain levels, live mix, counters and issues", kNone, &audio_environment, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.environment.overlay", "Audio Overlay", "Audio", "", "the viewport overlay of the audio environment on or off, with its layers (zones, events, rooms, portals, paths, mix), and its draw list", kOverlay, &audio_environment_overlay, true, true, false, None);
JAGE_EDITOR_COMMAND("audio.room.resolve", "Resolve Audio Rooms", "Audio", "", "for a source and a listener point of the edit mirror: both rooms, the portal chain with its crossings, the path's length, diffraction, the dry gain and low-pass, and the sends", kRoomResolve, &audio_room_resolve, true, true, false, None);
JAGE_EDITOR_COMMAND("audio.surface.at", "Surface At", "Audio", "", "the surfaces under a point of the scene with their weights: a ray down and the terrain's blend of layer materials", kPoint, &audio_surface_at, true, true, false, None);
JAGE_EDITOR_COMMAND("audio.surface.play", "Play Surface Event", "Audio", "", "plays a surface event of a kind on a surface with a strength and a moisture at a point, through the audition while it runs", kSurfacePlay, &audio_surface_play, true, false, false, None);
JAGE_EDITOR_COMMAND("audio.zone.resolve", "Resolve Audio Zones", "Audio", "", "the fold of the edit mirror's audio zones at a point: each zone's weight and effective weights, the filters and the bus volumes", kPoint, &audio_zone_resolve, true, true, false, None);
