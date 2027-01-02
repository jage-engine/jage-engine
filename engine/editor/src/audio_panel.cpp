// The Audio panel (buses with meters, volume, mute and solo, voices, CPU) and the audio.* commands it acts through.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <tuple>

#include "jage/audio/voice.hpp"
#include "edit_step.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/surfaces.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/asset_index.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/panels.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;

bool started(std::string& error) { return audio::ensure_started(error); }

CommandResult audio_stats(Session&, const CommandArgs&) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    return CommandResult::success(audio::stats_json());
}

CommandResult audio_bus_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    const std::string id = a.str("bus", "master");
    const audio::BusId bus = e.find_bus(id);
    if (bus == 0xFFFFFFFFu) return CommandResult::fail("no bus " + id);
    if (const Value* v = a.get("volume"); v != nullptr && v->is_number()) e.set_bus_volume(bus, static_cast<float>(v->as_double()));
    if (const Value* v = a.get("user_volume"); v != nullptr && v->is_number()) e.set_user_volume(id, static_cast<float>(v->as_double()));
    if (const Value* v = a.get("mute"); v != nullptr && v->type() == core::json::Type::Bool) e.set_bus_mute(bus, v->as_bool());
    if (const Value* v = a.get("solo"); v != nullptr && v->type() == core::json::Type::Bool) e.set_bus_solo(bus, v->as_bool());
    s.touch("audio");
    return CommandResult::success(audio::stats_json());
}

}  // namespace

namespace {
bool parse_mixer_text(const std::string& label, const std::string& text, bool existed, Value& doc, std::string& error) {
    if (!existed) {
        Object o;
        o.emplace_back("format", "jage-audio-mixer");
        o.emplace_back("version", 2);
        o.emplace_back("buses", Array{});
        doc = Value(std::move(o));
        return true;
    }
    core::json::ParseError pe;
    if (!core::json::parse(text, doc, pe)) { error = label + ":" + std::to_string(pe.line) + ": " + pe.message; return false; }
    const Value* format = doc.find("format");
    const Value* version = doc.find("version");
    if (doc.type() != core::json::Type::Object || format == nullptr || format->type() != core::json::Type::String || format->as_string() != "jage-audio-mixer" ||
        version == nullptr || !version->is_number() || (version->as_double() != 1 && version->as_double() != 2)) {
        error = label + " is not a jage-audio-mixer document of version 1 or 2";
        return false;
    }
    if (Value* buses = doc.find("buses"); buses == nullptr) doc.set("buses", Value(Array{}));
    else if (buses->type() != core::json::Type::Array) { error = label + ": buses is not a list"; return false; }
    return true;
}
bool read_mixer_impl(const Session& s, const std::string& path, Value& doc, std::string& error) {
    std::string text;
    std::optional<core::ContentHash> hash;
    if (!read_guarded_file(s, path, text, hash, error)) return false;
    return parse_mixer_text(path, text, hash.has_value(), doc, error);
}
}  // namespace

bool read_mixer(const std::string& full, Value& doc, std::string& error) {
    if (!platform::exists(full)) return parse_mixer_text(full, {}, false, doc, error);
    std::string text;
    if (!platform::read_text(full, text)) { error = "cannot read " + full; return false; }
    return parse_mixer_text(full, text, true, doc, error);
}
bool read_mixer(const Session& s, const std::string& path, Value& doc, std::string& error) {
    return read_mixer_impl(s, path, doc, error);
}

namespace {
const Value* named(const Value& doc, std::string_view list, std::string_view key, const std::string& name) {
    const Value* all = doc.find(list);
    if (all == nullptr || all->type() != core::json::Type::Array) return nullptr;
    for (const Value& v : all->as_array()) if (const Value* n = v.find(key); n != nullptr && n->type() == core::json::Type::String && n->as_string() == name) return &v;
    return nullptr;
}
// The running engine takes the buses and snapshots in which `to` differs from `from`; the others keep what the game set on them.
void engine_follow_mixer(Session& s, const Value& from, const Value& to) {
    if (!audio::engine().running()) return;
    const auto each = [&](std::string_view list, std::string_view key, const auto& take) {
        const Value* all = to.find(list);
        if (all == nullptr || all->type() != core::json::Type::Array) return;
        for (const Value& v : all->as_array()) {
            const Value* n = v.find(key);
            if (n == nullptr || n->type() != core::json::Type::String) continue;
            if (const Value* was = named(from, list, key, n->as_string()); was != nullptr && core::json::write(*was) == core::json::write(v)) continue;
            if (std::string error; !take(v, n->as_string(), error)) s.log(core::Severity::Warning, "audio", n->as_string() + ": " + error);
        }
    };
    const Value* before = from.find("loudness_window");
    const Value* after = to.find("loudness_window");
    if (before || after) {
        audio::LoudnessWindow w;
        std::string error;
        if (after && !audio::window_from_json(*after, w, error)) s.log(core::Severity::Warning, "audio", error);
        else if (!before || !after || core::json::write(*before) != core::json::write(*after)) (void)audio::engine().set_loudness_window(w);
    }
    each("buses", "id", [&](const Value&, const std::string& id, std::string& error) { return engine_take_bus(to.find("buses")->as_array(), id, error); });
    each("snapshots", "name", [&](const Value& v, const std::string&, std::string& error) {
        return audio::engine().load_mixer(Value(Object{{"format", Value("jage-audio-mixer")}, {"version", Value(2)}, {"snapshots", Value(Array{v})}}), error);
    });
}
}  // namespace

bool write_mixer(Session& s, const std::string& path, Value& doc, std::string& error) {
    doc.set("version", 2);
    std::string full, prev;
    std::optional<core::ContentHash> read_as;
    Value was;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, prev, read_as, error) || !parse_mixer_text(path, prev, read_as.has_value(), was, error)) return false;
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "mixer " + path);
    if (!step.write(path, core::json::write(doc), read_as, error)) return false;
    step.follow([full, was = std::move(was), is = doc](Session& at, bool redone) {
        Value now;
        std::string ignored;
        engine_follow_mixer(at, redone ? was : is, read_mixer(full, now, ignored) ? now : redone ? is : was);
        at.touch("audio");
    });
    return step.done(error);
}

bool engine_take_bus(const Array& buses, const std::string& id, std::string& error) {
    // the one bus, after the parents and duck targets the engine lacks: the other buses keep what the game set on them
    audio::Engine& e = audio::engine();
    const auto text = [](const Value& b, std::string_view key) { const Value* v = b.find(key); return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string(); };
    Array needed;
    std::vector<std::string> wanted{id};
    for (std::size_t k = 0; k < wanted.size(); ++k) {
        const auto it = std::find_if(buses.begin(), buses.end(), [&](const Value& b) { return text(b, "id") == wanted[k]; });
        if (it == buses.end()) continue;
        needed.insert(needed.begin(), *it);
        std::vector<std::string> names{text(*it, "parent")};
        if (const Value* rules = it->find("ducks"); rules != nullptr && rules->type() == core::json::Type::Array)
            for (const Value& r : rules->as_array()) names.push_back(text(r, "target"));
        for (const std::string& n : names)
            if (!n.empty() && n != "master" && e.find_bus(n) == 0xFFFFFFFFu && std::find(wanted.begin(), wanted.end(), n) == wanted.end()) wanted.push_back(n);
    }
    Object one;
    one.emplace_back("format", "jage-audio-mixer");
    one.emplace_back("version", 2);
    one.emplace_back("buses", Value(std::move(needed)));
    if (!e.load_mixer(Value(std::move(one)), error)) return false;
    if (id != "master" && e.find_bus(id) == 0xFFFFFFFFu) { error = "it holds at most 64 buses"; return false; }
    return true;
}

namespace {

std::string bus_text(const Value& b, std::string_view key) {
    const Value* v = b.find(key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

// A number of the call inside [low, high]; absent: true with `out` unchanged.
bool bus_number(const Value* v, std::string_view key, double low, double high, double& out, std::string& error) {
    if (v == nullptr) return true;
    if (!v->is_number() || !std::isfinite(v->as_double()) || v->as_double() < low || v->as_double() > high) {
        error = std::string(key) + " is a number from " + core::json::write(Value(low)) + " to " + core::json::write(Value(high));
        return false;
    }
    out = v->as_double();
    return true;
}


CommandResult audio_window(Session& s, const CommandArgs& a) {
    std::string error;
    Value doc;
    const std::string path(kMixerDocument);
    std::string full;
    if (!project_path(s, "path", path, full, error) || !read_mixer(s, path, doc, error)) return CommandResult::fail(error);
    Value value = doc.find("loudness_window") ? *doc.find("loudness_window") : Value(Object{});
    if (value.type() != core::json::Type::Object) return CommandResult::fail("loudness_window must be an object");
    for (const char* key : {"enabled", "height_db", "rise", "fall"})
        if (const Value* v = a.get(key)) value.set(key, *v);
    audio::LoudnessWindow w;
    if (!audio::window_from_json(value, w, error)) return CommandResult::fail(error);
    doc.set("loudness_window", audio::window_to_json(w));
    if (!write_mixer(s, path, doc, error)) return CommandResult::fail(error);
    if (audio::engine().running()) (void)audio::engine().set_loudness_window(w);
    s.touch("audio");
    return CommandResult::success(audio::window_to_json(w));
}

// Defines a bus in the project's mixer document, or redefines one keeping every key the call leaves out; a running engine takes it at once.
CommandResult audio_bus_define(Session& s, const CommandArgs& a) {
    const std::string id = a.str("bus");
    if (id.empty()) return CommandResult::fail("audio.bus.define needs bus (the bus id)");
    const bool master = id == "master";
    if (master && a.get("parent") != nullptr) return CommandResult::fail("the master bus has no parent");
    const std::string path = a.str("path", "assets/audio/main.mixer.json");
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    Value doc;
    if (!read_mixer(s, path, doc, error)) return CommandResult::fail(error);
    Array& buses = doc.find("buses")->as_array();
    std::size_t at = buses.size();
    for (std::size_t i = 0; i < buses.size(); ++i) if (bus_text(buses[i], "id") == id) at = i;
    const bool created = at == buses.size();
    std::size_t defined = 0;
    for (const Value& b : buses) defined += bus_text(b, "id") == "master" ? 0 : 1;
    if (created && !master && defined + 1 >= audio::kMaxBuses) return CommandResult::fail("a mixer holds at most 64 buses, the master included");
    Value bus = created ? Value(Object{}) : buses[at];
    if (bus.type() != core::json::Type::Object) return CommandResult::fail(full + ": bus " + id + " is not an object");
    bus.set("id", id);
    if (const Value* bypass = a.get("bypass_window")) {
        if (bypass->type() != core::json::Type::Bool) return CommandResult::fail("bypass_window must be a boolean");
        bus.set("bypass_window", *bypass);
    }
    // an entry without a parent, as a hand-written document may hold, sits under master
    if (!master) bus.set("parent", a.get("parent") != nullptr ? a.str("parent") : created || bus_text(bus, "parent").empty() ? std::string("master") : bus_text(bus, "parent"));
    for (const auto& [key, low, high, fallback] : {std::tuple{"volume", 0.0, 1.0, 1.0}, std::tuple{"lowpass_hz", 0.0, 96000.0, 0.0}, std::tuple{"highpass_hz", 0.0, 96000.0, 0.0}}) {
        double value = fallback;
        if (const Value* kept = bus.find(key); kept != nullptr && kept->is_number()) value = kept->as_double();
        if (!bus_number(a.get(key), key, low, high, value, error)) return CommandResult::fail(error);
        bus.set(key, value);
    }
    if (const Value* ducks = a.get("ducks"); ducks != nullptr) {
        if (ducks->type() != core::json::Type::Array) return CommandResult::fail("ducks is a list of {target, duck_to, attack, hold, release}");
        Array rules;
        for (const Value& r : ducks->as_array()) {
            if (r.type() != core::json::Type::Object || bus_text(r, "target").empty()) return CommandResult::fail("a duck rule needs target (a bus id)");
            double duck_to = 0.3, attack = 0.08, hold = 0.2, release = 0.6;
            if (!bus_number(r.find("duck_to"), "duck_to", 0, 1, duck_to, error) || !bus_number(r.find("attack"), "attack", 0, 60, attack, error) ||
                !bus_number(r.find("hold"), "hold", 0, 60, hold, error) || !bus_number(r.find("release"), "release", 0, 60, release, error))
                return CommandResult::fail(error);
            Object o;
            o.emplace_back("target", bus_text(r, "target"));
            o.emplace_back("duck_to", duck_to);
            o.emplace_back("attack", attack);
            o.emplace_back("hold", hold);
            o.emplace_back("release", release);
            rules.emplace_back(std::move(o));
        }
        bus.set("ducks", Value(std::move(rules)));
    } else if (bus.find("ducks") == nullptr) {
        bus.set("ducks", Value(Array{}));
    }
    if (created) buses.push_back(bus);
    else buses[at] = bus;
    // every name a bus points at exists, and no chain of parents comes back to where it began
    auto known = [&](const std::string& name) { return name == "master" || std::any_of(buses.begin(), buses.end(), [&](const Value& b) { return bus_text(b, "id") == name; }); };
    const std::string parent = bus_text(bus, "parent");
    if (!master && !known(parent)) return CommandResult::fail("parent " + parent + " is neither master nor a bus of " + path);
    if (const Value* rules = bus.find("ducks"); rules != nullptr && rules->type() == core::json::Type::Array)
        for (const Value& r : rules->as_array())
            if (!known(bus_text(r, "target"))) return CommandResult::fail("duck target " + bus_text(r, "target") + " is neither master nor a bus of " + path);
    std::string walk = master ? std::string("master") : parent;
    for (std::size_t n = 0; walk != "master" && !walk.empty(); ++n) {
        if (walk == id || n > buses.size()) return CommandResult::fail("bus " + id + " under " + parent + " makes a parent loop");
        std::string next;
        for (const Value& b : buses) if (bus_text(b, "id") == walk) next = bus_text(b, "parent");
        walk = next;
    }
    if (!write_mixer(s, path, doc, error)) return CommandResult::fail(error);
    if (audio::engine().running() && !engine_take_bus(buses, id, error))
        return CommandResult::fail(path + " holds bus " + id + ", but the running engine did not take it: " + error);
    s.touch("audio");
    Object o;
    o.emplace_back("path", path);
    o.emplace_back("created", created);
    o.emplace_back("bus", std::move(bus));
    return CommandResult::success(Value(std::move(o)));
}

// Removes a leaf bus nothing names from the project's mixer document; the running engine keeps it until its next reset.
CommandResult audio_bus_remove(Session& s, const CommandArgs& a) {
    const std::string id = a.str("bus");
    if (id.empty()) return CommandResult::fail("audio.bus.remove needs bus (the bus id)");
    if (id == "master") return CommandResult::fail("the master bus cannot be removed");
    const std::string path = a.str("path", "assets/audio/main.mixer.json");
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    std::string text;
    std::optional<core::ContentHash> read_as;
    if (!read_guarded_file(s, path, text, read_as, error)) return CommandResult::fail(error);
    if (!read_as.has_value()) return CommandResult::fail("no mixer document " + path);
    Value doc;
    if (!parse_mixer_text(path, text, true, doc, error)) return CommandResult::fail(error);
    Array& buses = doc.find("buses")->as_array();
    const auto it = std::find_if(buses.begin(), buses.end(), [&](const Value& b) { return bus_text(b, "id") == id; });
    if (it == buses.end()) return CommandResult::fail("no bus " + id + " in " + path);
    std::vector<std::string> users;
    for (const Value& b : buses) {
        if (bus_text(b, "parent") == id) users.push_back("bus " + bus_text(b, "id") + " (parent)");
        if (const Value* rules = b.find("ducks"); rules != nullptr && rules->type() == core::json::Type::Array)
            for (const Value& r : rules->as_array()) if (bus_text(r, "target") == id) users.push_back("bus " + bus_text(b, "id") + " (duck target)");
    }
    if (const Value* snaps = doc.find("snapshots"); snaps != nullptr && snaps->type() == core::json::Type::Array)
        for (const Value& sn : snaps->as_array())
            if (const Value* bs = sn.find("buses"); bs != nullptr && bs->type() == core::json::Type::Array)
                for (const Value& b : bs->as_array()) if (bus_text(b, "bus") == id) users.push_back("snapshot " + bus_text(sn, "name"));
    if (const Value* exposed = doc.find("exposed"); exposed != nullptr && exposed->type() == core::json::Type::Object)
        for (const auto& [name, bus] : exposed->as_object()) if (bus.type() == core::json::Type::String && bus.as_string() == id) users.push_back("exposed " + name);
    if (!users.empty()) {
        std::string list;
        for (const std::string& u : users) list += (list.empty() ? "" : ", ") + u;
        return CommandResult::fail("bus " + id + " is named by " + list);
    }
    buses.erase(it);
    if (!write_mixer(s, path, doc, error)) return CommandResult::fail(error);
    s.touch("audio");
    Object o;
    o.emplace_back("path", path);
    o.emplace_back("removed", id);
    return CommandResult::success(Value(std::move(o)));
}

CommandResult audio_snapshot(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    const std::string name = a.str("name");
    if (!audio::engine().transition_to(name, static_cast<float>(a.num("seconds", 0)))) return CommandResult::fail("no snapshot " + name);
    s.touch("audio");
    Object o;
    o.emplace_back("snapshot", name);
    return CommandResult::success(Value(std::move(o)));
}

// a sound group by id, a project clip by asset id or path, or a tone
CommandResult audio_play(Session& s, const CommandArgs& a) {
    std::string error;
    const std::string clip = a.str("clip");
    std::string file = clip;
    const bool by_path = a.str("group").empty() && !clip.empty() && assets::AssetId::parse(clip).value == 0;
    if (by_path && s.has_project() && !assets_path(s, "clip", clip, file, error)) return CommandResult::fail(error);
    if (!started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    audio::VoiceHandle v;
    if (const std::string group = a.str("group"); !group.empty()) {
        const audio::GroupId g = e.find_group(group);
        if (g == 0) return CommandResult::fail("no sound group " + group);
        if (const audio::SoundGroupDesc* desc = e.group(g); desc != nullptr) {
            for (const audio::Variation& var : desc->variations) {
                audio::ClipRef vc = var.clip;
                if (vc != nullptr && !audio::wait_clip(vc, error))
                    return CommandResult::fail(error.empty() ? "no clip" : error);
            }
        }
        v = e.play(g);
    } else {
        audio::ClipRef c;
        if (clip.empty()) {
            assets::AudioClip t;
            t.sample_rate = 48000;
            t.channels = 1;
            t.samples.resize(24000);
            for (std::size_t i = 0; i < t.samples.size(); ++i) t.samples[i] = 0.25f * std::sin(static_cast<float>(i) * 2 * 3.14159265f * 440 / 48000);
            c = audio::make_clip(t, audio::ClipFormat::Float32, "tone", error);
        } else if (assets::AssetId::parse(clip).value != 0) {
            c = s.has_project() ? audio::load_clip_asset(s.project_folder(), assets::AssetId::parse(clip).value, e.desc().clips, error) : nullptr;
        } else {
            c = audio::load_clip_file(file, e.desc().clips, error);
        }
        if (c == nullptr || !audio::wait_clip(c, error)) return CommandResult::fail(error.empty() ? "no clip" : error);
        audio::PlaybackParams p;
        p.spatial = audio::SpatialMode::TwoD;
        p.bus = a.str("bus");
        v = e.play(c, p);
    }
    if (!v.valid()) return CommandResult::fail("the play was refused (limit, retrigger or no variation)");
    Object o;
    o.emplace_back("voice", v.packed());
    return CommandResult::success(Value(std::move(o)));
}

// the parameters: lists them, defines a game's (min, max or default given), sets one (value, reached over seconds)
CommandResult audio_parameters(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    const std::string name = a.str("name");
    const Value* value = a.get("value");
    const bool define = a.get("min") != nullptr || a.get("max") != nullptr || a.get("default") != nullptr;
    if ((define || value != nullptr) && name.empty()) return CommandResult::fail("audio.parameters needs name to define or set a parameter");
    if (define) {
        const audio::ParamId known = e.find_parameter(name);
        audio::ParameterDesc d{name, 0, 1, 0};
        if (known != audio::kNoParameter) {
            const audio::ParameterState st = e.parameter_state(known);
            if (st.weather) return CommandResult::fail("parameter " + name + " is the weather's: its range is the engine's");
            d = audio::ParameterDesc{name, st.min, st.max, st.default_value};
        }
        // what the call leaves out keeps its value: a known parameter's, else the ABI's range 0 to 1 and default 0
        d.min = static_cast<float>(a.num("min", static_cast<double>(d.min)));
        d.max = static_cast<float>(a.num("max", static_cast<double>(d.max)));
        d.value = static_cast<float>(a.num("default", static_cast<double>(d.value)));
        if (e.define_parameter(d) == audio::kNoParameter) return CommandResult::fail("parameter " + name + " was refused (a finite range, at most 64 parameters)");
    }
    if (value != nullptr) {
        if (!value->is_number()) return CommandResult::fail("value is a number");
        if (!e.set_parameter(name, static_cast<float>(value->as_double()), a.num("seconds", 0))) return CommandResult::fail("no parameter " + name);
    }
    if (define || value != nullptr) s.touch("audio");
    Object o;
    o.emplace_back("parameters", audio::parameters_json());
    return CommandResult::success(Value(std::move(o)));
}

CommandResult audio_stop(Session& s, const CommandArgs&) {
    if (audition_running(s)) stop_audition(s);
    audio::engine().stop_all();
    audio::engine().music().stop_immediate();
    return CommandResult::success();
}

CommandResult audio_capture(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    if (a.flag("stop")) { e.stop_capture(); return CommandResult::success(); }
    const std::string given = a.str("out");
    if (given.empty()) return CommandResult::fail("audio.capture needs out (a WAV path) or stop");
    std::string out;
    if (!caller_path(s, "out", given, Reach::Write, out, error)) return CommandResult::fail(error);
    if (!e.start_capture(out, error)) return CommandResult::fail(error);
    return CommandResult::success();
}

// the engine's mixer over the document's members, so what the engine does not hold (exposed volumes, a hand-written note) stays
CommandResult audio_mixer_save(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path", "assets/audio/main.mixer.json");
    std::string full, error;
    if (!project_path(s, "path", path, full, error)) return CommandResult::fail(error);
    Value doc;
    if (!read_mixer(s, path, doc, error)) return CommandResult::fail(error);
    Value now = audio::engine().mixer_json();
    if (!now.find("loudness_window")) doc.erase("loudness_window");
    for (auto& [key, value] : now.as_object()) doc.set(key, std::move(value));
    if (!write_mixer(s, path, doc, error)) return CommandResult::fail(error);
    s.touch("audio");
    Object o;
    o.emplace_back("path", path);
    return CommandResult::success(Value(std::move(o)));
}

bool read_group_fields(Session& s, const std::string& path, Value& doc, std::optional<core::ContentHash>& hash, std::string& error) {
    std::string full, text;
    if (!path.starts_with("assets/") || !path.ends_with(".soundgroup.json")) {
        error = "choose a .soundgroup.json under assets/";
        return false;
    }
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, text, hash, error)) return false;
    core::json::ParseError pe;
    if (!hash || !core::json::parse(text, doc, pe) || bus_text(doc, "id").empty()) {
        error = "cannot read sound group " + path;
        return false;
    }
    return true;
}

void follow_loudness(const std::string& id, const Value& doc) {
    auto& e = audio::engine();
    if (const auto* group = e.group(e.find_group(id))) {
        audio::SoundGroupDesc copy = *group;
        copy.loudness_db.reset();
        if (const auto* db = doc.find("loudness_db"); db && db->is_number()) copy.loudness_db = static_cast<float>(db->as_double());
        (void)e.define_group(copy);
    }
}

CommandResult edit_loudness(Session& s, const CommandArgs& a) {
    const std::string path = a.str("path");
    Value was;
    std::optional<core::ContentHash> hash;
    std::string error;
    if (!read_group_fields(s, path, was, hash, error)) return CommandResult::fail(error);
    const std::string id = bus_text(was, "id");
    Value is = was;
    if (a.flag("clear_loudness")) is.erase("loudness_db");
    else {
        double db = 0;
        if (!bus_number(a.get("loudness_db"), "loudness_db", -160, 160, db, error)) return CommandResult::fail(error);
        is.set("loudness_db", db);
    }
    EditStep step(s, "Edit loudness", "sound group " + path);
    if (!step.write(path, core::json::write(is), hash, error)) return CommandResult::fail(error);
    step.follow([id, was, is](Session& at, bool redone) {
        follow_loudness(id, redone ? is : was);
        at.touch("audio");
    });
    if (!step.done(error)) return CommandResult::fail(error);
    follow_loudness(id, is);
    s.touch("audio");
    return CommandResult::success(std::move(is));
}

// a sound group document defined in the engine and written under the project's assets: the sound designer's edit loop
CommandResult audio_group_save(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    const Value* doc = a.get("document");
    if (a.get("loudness_db") || a.flag("clear_loudness")) {
        if (doc || (a.get("loudness_db") && a.flag("clear_loudness"))) return CommandResult::fail("choose document, loudness_db or clear_loudness");
        return edit_loudness(s, a);
    }
    if (doc == nullptr || doc->type() != core::json::Type::Object) return CommandResult::fail("audio.group.save needs document (a sound group object)");
    audio::SoundGroupDesc g;
    if (!audio::group_from_json(*doc, s.project_folder(), audio::engine().desc().clips, g, error)) return CommandResult::fail(error);
    (void)audio::engine().define_group(g);
    std::string path = a.str("path");
    if (path.empty()) {
        path = "assets/audio/" + g.id + ".soundgroup.json";
        std::replace(path.begin() + 13, path.end(), '/', '-');
    }
    std::string full, was_text;
    std::optional<core::ContentHash> read_as;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, was_text, read_as, error)) return CommandResult::fail(error);
    Value was;
    core::json::ParseError pe;
    if (read_as.has_value() && (!core::json::parse(was_text, was, pe) || was.type() != core::json::Type::Object))
        return CommandResult::fail(path + " already exists and is not valid JSON: not written over");
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "sound group " + path);
    if (!step.write(path, core::json::write(audio::group_to_json(g)), read_as, error)) return CommandResult::fail(error);
    step.follow([was = std::move(was), is = audio::group_to_json(g)](Session& at, bool redone) {
        audio::SoundGroupDesc back;
        std::string ignored;
        if (audio::engine().running() && audio::group_from_json(redone ? is : was, at.project_folder(), audio::engine().desc().clips, back, ignored)) (void)audio::engine().define_group(back);
        at.touch("audio");
    });
    if (!step.done(error)) return CommandResult::fail(error);
    s.touch("audio");
    Object o;
    o.emplace_back("id", g.id);
    o.emplace_back("path", path);
    return CommandResult::success(Value(std::move(o)));
}

// the ids of a project's *.music.json, in the order of their paths
std::vector<std::string> project_tracks(Session& s) {
    std::vector<std::string> ids;
    if (!s.has_project()) return ids;
    for (const std::string& path : asset_files_ending(s, ".music.json")) {
        std::string text;
        Value doc;
        core::json::ParseError wrong;
        if (platform::read_text(path, text) && core::json::parse(text, doc, wrong))
            if (const Value* id = doc.find("id"); id != nullptr && id->type() == core::json::Type::String && !id->as_string().empty()) ids.push_back(id->as_string());
    }
    return ids;
}

Value music_report(Session& s) {
    Value out = audio::music_value(audio::engine());
    Array tracks;
    for (const std::string& id : project_tracks(s)) tracks.emplace_back(id);
    out.set("tracks", Value(std::move(tracks)));
    return out;
}

// the music: a track at once or on a place of the one that plays, a stinger, its end, and what plays now
CommandResult audio_music(Session& s, const CommandArgs& a) {
    std::string error;
    audio::MusicTransition how;
    how.marker = a.str("marker");
    how.fade_out = static_cast<float>(std::max(0.0, a.num("fade_out", 0)));
    how.fade_in = static_cast<float>(std::max(0.0, a.num("fade_in", 0)));
    if (!how.marker.empty()) how.sync = audio::MusicSync::Marker;
    const std::string sync = a.str("sync"), stinger = a.str("stinger");
    if (!sync.empty() && !audio::parse_music_sync(sync, how.sync)) return CommandResult::fail("sync is now, beat, bar, marker or end");
    const bool by_path = !stinger.empty() && assets::AssetId::parse(stinger).value == 0;
    std::string file = stinger;
    if (by_path && s.has_project() && !assets_path(s, "stinger", stinger, file, error)) return CommandResult::fail(error);
    if (!started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    audio::Music& m = e.music();
    if (const std::string track = a.str("track"); !track.empty()) {
        if (e.find_track(track) == 0 && s.has_project()) {
            std::vector<std::string> issues;
            (void)audio::load_project_audio(s.project_folder(), issues);
            for (const std::string& i : issues) error += (error.empty() ? ": " : "; ") + i;
        }
        const audio::TrackId id = e.find_track(track);
        if (id == 0) return CommandResult::fail("no music track " + track + error);
        if (sync.empty() && how.marker.empty()) m.play(id, how.fade_out);
        else (void)m.transition(id, how);
    }
    if (!stinger.empty()) {
        audio::ClipRef clip = !by_path ? (s.has_project() ? audio::load_clip_asset(s.project_folder(), assets::AssetId::parse(stinger).value, e.desc().clips, error) : nullptr)
                                       : audio::load_clip_file(file, e.desc().clips, error);
        if (clip == nullptr || !audio::wait_clip(clip, error)) return CommandResult::fail(error.empty() ? "no clip" : error);
        if (!m.stinger({clip, a.str("bus"), static_cast<float>(a.num("volume", 1)), sync.empty() && how.marker.empty() ? audio::MusicSync::Beat : how.sync, how.marker})) return CommandResult::fail("the stinger was refused");
    }
    if (a.flag("cancel")) m.cancel_transition();
    if (a.flag("stop")) {
        if (sync.empty() && how.marker.empty()) m.stop(how.fade_out);
        else (void)m.transition(0, how);
    }
    return CommandResult::success(music_report(s));
}

// a music track document defined in the engine and written under the project's assets
CommandResult audio_track_save(Session& s, const CommandArgs& a) {
    std::string error;
    if (!started(error)) return CommandResult::fail("audio: " + error);
    const Value* doc = a.get("document");
    if (doc == nullptr || doc->type() != core::json::Type::Object) return CommandResult::fail("audio.track.save needs document (a music track object)");
    audio::MusicTrackDesc t;
    if (!audio::track_from_json(*doc, s.project_folder(), audio::engine().desc().clips, t, error)) return CommandResult::fail(error);
    if (t.id.empty()) return CommandResult::fail("a music track needs an id");
    std::string path = a.str("path");
    if (path.empty()) {
        path = "assets/audio/" + t.id + ".music.json";
        std::replace(path.begin() + 13, path.end(), '/', '-');
    }
    std::string full, was_text;
    std::optional<core::ContentHash> read_as;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, was_text, read_as, error)) return CommandResult::fail(error);
    Value was;
    core::json::ParseError pe;
    if (read_as.has_value() && (!core::json::parse(was_text, was, pe) || was.type() != core::json::Type::Object))
        return CommandResult::fail(path + " already exists and is not valid JSON: not written over");
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "music track " + path);
    if (!step.write(path, core::json::write(audio::track_to_json(t)), read_as, error)) return CommandResult::fail(error);
    step.follow([was = std::move(was), is = audio::track_to_json(t)](Session& at, bool redone) {
        audio::MusicTrackDesc back;
        std::string ignored;
        if (audio::engine().running() && audio::track_from_json(redone ? is : was, at.project_folder(), audio::engine().desc().clips, back, ignored)) (void)audio::engine().define_track(back);
        at.touch("audio");
    });
    if (!step.done(error)) return CommandResult::fail(error);
    (void)audio::engine().define_track(t);
    s.touch("audio");
    return CommandResult::success(Value(Object{{"id", Value(t.id)}, {"path", Value(path)}}));
}

constexpr CommandParam kMusic[] = {{"track", "string", "the id of a music track (chapter 30); none: what plays now", false},
                                   {"sync", "string", "where the change or the stinger falls in the track that plays: now, beat, bar, marker or end (none: at once, a stinger on the beat)", false},
                                   {"marker", "string", "the marker's name; alone it stands for sync marker", false},
                                   {"fade_out", "number", "seconds the old track fades from there", false}, {"fade_in", "number", "seconds the new one fades in", false},
                                   {"stinger", "string", "a clip once over the music: an audio asset id or a path under assets/", false}, {"bus", "string", "the stinger's bus (default the track's)", false},
                                   {"volume", "number", "the stinger's volume (default 1)", false}, {"cancel", "bool", "ends a change that waits", false},
                                   {"stop", "bool", "ends the music, with sync or marker on that place", false}};
constexpr CommandParam kTrackSave[] = {{"document", "object", "the music track (chapter 30)", true}, {"path", "string", "under the project (default assets/audio/<id>.music.json)", false}};
constexpr CommandParam kNone[] = {{"", "", "", false}};
constexpr CommandParam kWindow[] = {{"enabled", "bool", "follow the loudest group at the listener", false},
                                     {"height_db", "number", "height in dB, 1 to 160", false},
                                     {"rise", "number", "seconds per height up, 0 to 60", false}, {"fall", "number", "seconds per height down, 0 to 60", false}};
constexpr CommandParam kGroupSave[] = {{"document", "object", "the sound group including optional loudness_db (chapter 30)", false},
                                       {"loudness_db", "number", "change only the loudness of the existing group at path, -160 to 160", false},
                                       {"clear_loudness", "bool", "leave the existing group outside the window", false}, {"path", "string", "under the project (default assets/audio/<id>.soundgroup.json)", false}};
constexpr CommandParam kBusSet[] = {{"bus", "string", "bus id (default master)", false}, {"volume", "number", "authored volume 0..1", false}, {"user_volume", "number", "the player's volume 0..1", false}, {"mute", "bool", "", false}, {"solo", "bool", "", false}};
constexpr CommandParam kBusDefine[] = {{"bus", "string", "the bus id", true}, {"parent", "string", "its parent bus (a new bus: master)", false}, {"volume", "number", "authored volume 0..1 (a new bus: 1)", false},
                                       {"lowpass_hz", "number", "0: off", false}, {"highpass_hz", "number", "0: off", false},
                                       {"bypass_window", "bool", "keep this bus and its descendants out of the loudness window", false},
                                       {"ducks", "array", "the duck rules on this bus: {target, duck_to, attack, hold, release}", false},
                                       {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kBusRemove[] = {{"bus", "string", "the bus id", true}, {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kSnapshot[] = {{"name", "string", "the snapshot", true}, {"seconds", "number", "transition time", false}};
constexpr CommandParam kPlay[] = {{"group", "string", "a sound group id", false}, {"clip", "string", "an audio asset id or a path under assets/ (none: a tone)", false}, {"bus", "string", "the bus a clip plays on", false}};
constexpr CommandParam kCapture[] = {{"out", "string", "WAV file the master output is written to", false}, {"stop", "bool", "ends the capture", false}};
constexpr CommandParam kMixerSave[] = {{"path", "string", "under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kParameters[] = {{"name", "string", "the parameter to define or set (none: the list)", false}, {"value", "number", "its target, clamped to its range", false},
                                        {"seconds", "number", "the time the mixer takes to reach the target (default 0: the next block)", false},
                                        {"min", "number", "defines or redefines a game parameter's range", false}, {"max", "number", "", false}, {"default", "number", "", false}};

// meters and faders of every bus; the strip follows the engine each frame
class AudioPanel : public Panel {
public:
    std::string_view id() const noexcept override { return "audio"; }
    void build(Session& s, ui::Element& panel) override {
        build_audio_controls(s, panel, false);
        ui::Element& root = add_child(panel, "ScrollView", "audio-scroll", "jage-grow");
        std::string error;
        if (!audio::ensure_started(error)) { add_child(root, "Label", "", "jage-hint", "No audio output: " + error); return; }
        ui::Element& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        ui::Element& tone = add_child(bar, "Button", "audio-tone", "", "Test tone");
        tone.on_click = [&s](ui::Element&) { (void)s.run("audio.play"); };
        ui::Element& stop = add_child(bar, "Button", "audio-stop", "", "Stop all");
        stop.on_click = [&s](ui::Element&) { (void)s.run("audio.stop"); };
        add_child(bar, "Label", "audio-summary", "jage-dim", summary());
        auto& listen = add_child(root, "VisualElement", "audio-soundscape", "jage-toolbar");
        auto& start = add_child(listen, "Button", "audio-soundscape-start", "", "Hear soundscape");
        start.on_click = [this, &s](ui::Element&) { note(s.run("audio.soundscape"), "Listening from the Scene camera"); };
        auto& event = add_child(listen, "TextField", "audio-character-event", "jage-grow", "");
        event.set_attribute("placeholder", "Event name");
        event.set_attribute("tooltip", "Event on the selected character");
        auto& play = add_child(listen, "Button", "audio-character-play", "", "Hear event");
        play.on_click = [this, &s, &event](ui::Element&) {
            const std::string name = event.text();
            note(s.run("audio.soundscape", Value(Object{{"event", Value(name)}})), "Played " + name);
        };
        auto& end = add_child(listen, "Button", "audio-soundscape-stop", "", "Stop preview");
        end.on_click = [this, &s](ui::Element&) { note(s.run("audio.soundscape", Value(Object{{"stop", Value(true)}})), "Preview stopped"); };
        if (s.has_project()) build_window(s, root);
        // a bus into the project's mixer document; the answer of the last bus command beside it
        ui::Element& adding = add_child(root, "VisualElement", "audio-bus-add", "jage-toolbar");
        ui::Element& bus_name = add_child(adding, "TextField", "audio-bus-name", "jage-grow", "");
        bus_name.set_attribute("placeholder", "bus id");
        ui::Element& add = add_child(adding, "Button", "audio-bus-define", "", "Add bus");
        add.on_click = [this, &s, &bus_name](ui::Element&) {
            const std::string name = bus_name.text();
            Object o;
            o.emplace_back("bus", name);
            note(s.run("audio.bus.define", Value(std::move(o))), "defined " + name);
        };
        add_child(adding, "Label", "audio-bus-status", "jage-dim", status_);
        buses_ = audio::engine().buses();
        read_chains(s);
        for (std::size_t i = 0; i < buses_.size(); ++i) {
            const audio::BusState& b = buses_[i];
            ui::Element& row = add_child(root, "VisualElement", "audio-bus-" + b.id, "jage-row");
            add_child(row, "Label", "", "jage-field__label", b.parent.empty() ? b.id : b.id + " (" + b.parent + ")");
            ui::Element& meter = add_child(row, "Canvas", "audio-meter-" + b.id, "jage-grow jage-audio-meter");
            meter.on_paint = [this, i](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_meter(out, r, i); };
            ui::Element& fader = add_child(row, "Slider", "audio-volume-" + b.id, "jage-field__slider");
            fader.set_attribute("low", "0");
            fader.set_attribute("high", "1");
            fader.set_value(static_cast<double>(b.volume));
            const std::string id = b.id;
            fader.on_change = [&s, id](ui::Element& e) {
                Object o;
                o.emplace_back("bus", id);
                o.emplace_back("volume", e.value());
                (void)s.run("audio.bus.set", Value(std::move(o)));
            };
            ui::Element& mute = add_child(row, "Toggle", "audio-mute-" + b.id, "", "M");
            mute.set_checked(b.mute);
            mute.on_change = [&s, id](ui::Element& e) {
                Object o;
                o.emplace_back("bus", id);
                o.emplace_back("mute", e.checked());
                (void)s.run("audio.bus.set", Value(std::move(o)));
            };
            ui::Element& solo = add_child(row, "Toggle", "audio-solo-" + b.id, "", "S");
            solo.set_checked(b.solo);
            solo.on_change = [&s, id](ui::Element& e) {
                Object o;
                o.emplace_back("bus", id);
                o.emplace_back("solo", e.checked());
                (void)s.run("audio.bus.set", Value(std::move(o)));
            };
            if (s.has_project()) {
                auto& bypass = add_child(row, "Toggle", "audio-bypass-" + id, "", "Bypass");
                bypass.set_checked(b.bypass_window);
                bypass.set_attribute("tooltip", "Exclude this bus and its children from the loudness window");
                bypass.on_change = [this, &s, id](ui::Element& el) {
                    note(s.run("audio.bus.define", Value(Object{{"bus", Value(id)}, {"bypass_window", Value(el.checked())}})), "Updated " + id);
                };
            }
            build_effects(s, root, i);
            if (i == 0) continue;
            ui::Element& remove = add_child(row, "Button", "audio-bus-remove-" + b.id, "", "Remove");
            remove.on_click = [this, &s, id](ui::Element&) {
                Object o;
                o.emplace_back("bus", id);
                note(s.run("audio.bus.remove", Value(std::move(o))), "removed " + id + " from the mixer document (the engine keeps it until play starts again)");
            };
        }
        build_snapshot_effects(s, root);
        build_music(s, root);
        build_environment(s, root);
        build_surfaces(s, root);
        // the parameters: the mixer's value in its range as a bar; a game parameter's slider sets its target
        params_ = audio::engine().parameters();
        for (std::size_t i = 0; i < params_.size(); ++i) {
            const audio::ParameterState& p = params_[i];
            ui::Element& row = add_child(root, "VisualElement", "audio-param-" + p.name, "jage-row");
            add_child(row, "Label", "", "jage-field__label", readable_label(p.name)).set_attribute("tooltip", p.name);
            ui::Element& meter = add_child(row, "Canvas", "audio-param-bar-" + p.name, "jage-grow jage-audio-meter");
            meter.on_paint = [this, i](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_parameter(out, r, i); };
            if (p.weather) continue;
            ui::Element& slider = add_child(row, "Slider", "audio-param-set-" + p.name, "jage-field__slider");
            slider.set_attribute("low", std::to_string(p.min));
            slider.set_attribute("high", std::to_string(p.max));
            slider.set_value(static_cast<double>(p.value));
            const std::string name = p.name;
            slider.on_change = [&s, name](ui::Element& e) {
                Object o;
                o.emplace_back("name", name);
                o.emplace_back("value", e.value());
                (void)s.run("audio.parameters", Value(std::move(o)));
            };
        }
    }
    void tick(Session& s, ui::Element& root, float) override {
        if (!audio::engine().running()) return;
        if (tick_environment(s, root)) return;
        if (auto* meter = root.find("audio-window-meter")) meter->mark_layout_dirty();
        if (auto* label = root.find("audio-window-level")) label->set_text(window_label());
        tick_events(root);
        const std::vector<audio::BusState> now = audio::engine().buses();
        if (now.size() != buses_.size()) { dirty = true; return; }
        buses_ = now;
        if (ui::Element* l = root.find("audio-summary")) l->set_text(summary());
        if (ui::Element* l = root.find("audio-music-now")) l->set_text(music_now());
        for (const audio::BusState& b : buses_)
            if (ui::Element* m = root.find("audio-meter-" + b.id)) m->mark_layout_dirty();
        for (const EffectRow& f : fx_rows_) {
            if (ui::Element* m = root.find("audio-fx-meter-" + f.bus + "-" + f.effect)) m->mark_layout_dirty();
            if (ui::Element* m = root.find("audio-fx-reduction-" + f.bus + "-" + f.effect)) m->mark_layout_dirty();
        }
        std::vector<audio::ParameterState> params = audio::engine().parameters();
        if (params.size() != params_.size()) { dirty = true; return; }
        params_ = std::move(params);
        for (const audio::ParameterState& p : params_)
            if (ui::Element* m = root.find("audio-param-bar-" + p.name)) m->mark_layout_dirty();
    }

private:
    std::string group_path_;
    static std::string window_label() {
        const auto w = audio::engine().loudness_window();
        if (!w.settings.enabled) return "Off";
        if (!w.top_db) return "Waiting for a group with loudness";
        char text[96];
        std::snprintf(text, sizeof text, "%.1f to %.1f dB, %d hidden", static_cast<double>(*w.top_db - w.settings.height_db),
                      static_cast<double>(*w.top_db), w.hidden);
        return text;
    }
    void build_window(Session& s, ui::Element& root) {
        auto& box = add_child(root, "VisualElement", "audio-window", "jage-struct");
        auto& row = add_child(box, "VisualElement", "", "jage-toolbar");
        auto& enable = add_child(row, "Toggle", "audio-window-enabled", "", "Loudness window");
        audio::LoudnessWindow w;
        std::string error;
        Value mixer;
        std::string full;
        if (!project_path(s, "path", kMixerDocument, full, error) || !read_mixer(s, std::string(kMixerDocument), mixer, error) ||
            (mixer.find("loudness_window") && !audio::window_from_json(*mixer.find("loudness_window"), w, error))) {
            add_child(box, "Label", "", "jage-hint", error);
            return;
        }
        enable.set_checked(w.enabled);
        enable.on_change = [this, &s](ui::Element& el) {
            note(s.run("audio.window", Value(Object{{"enabled", Value(el.checked())}})), "Updated loudness window");
        };
        auto& meter = add_child(row, "Canvas", "audio-window-meter", "jage-grow jage-audio-meter");
        meter.on_paint = [](ui::Element&, ui::DrawList& out, const ui::Rect& r) {
            out.rect(r, theme_colour("--bg-input"));
            const auto live = audio::engine().loudness_window();
            if (!live.top_db) return;
            const float floor = *live.top_db - live.settings.height_db;
            const float left = std::min(-20.0f, floor - 5);
            const float scale = r.width / (std::max(140.0f, *live.top_db + 5) - left);
            const float x = r.x + (floor - left) * scale, top = r.x + (*live.top_db - left) * scale;
            out.rect(ui::Rect{x, r.y + 2, top - x, r.height - 4}, theme_colour("--audio-zone"));
            out.line(top, r.y, top, r.y + r.height, 2, theme_colour("--audio-room"));
        };
        add_child(row, "Label", "audio-window-level", "jage-dim", window_label());
        auto& settings = add_child(box, "VisualElement", "", "jage-toolbar");
        const auto number = [this, &s, &settings](const std::string& key, const char* label, float value) {
            ui::Element& pair = add_child(settings, "VisualElement", "", "jage-attr-row jage-grow");  // a label never stands on another line than its field
            add_child(pair, "Label", "", "jage-dim", label);
            char text[32];
            std::snprintf(text, sizeof text, "%g", static_cast<double>(value));
            auto& field = add_child(pair, "TextField", "audio-window-" + key, "jage-grow", text);
            field.set_attribute("is-delayed", "true");
            field.set_attribute("tooltip", "Rise and fall are seconds per height. A rise of 0 follows a blast immediately.");
            field.on_change = [this, &s, key](ui::Element& el) {
                Value v;
                core::json::ParseError pe;
                if (!core::json::parse(el.text(), v, pe) || !v.is_number()) { status_ = key + " needs a number"; dirty = true; return; }
                note(s.run("audio.window", Value(Object{{key, v}})), "Updated loudness window");
            };
        };
        number("height_db", "Height (dB)", w.height_db);
        number("rise", "Rise (s)", w.rise);
        number("fall", "Fall (s)", w.fall);
        const auto paths = assets_ending(s, ".soundgroup.json");
        if (paths.empty()) return;
        auto& pick = add_child(box, "Dropdown", "audio-window-group", "jage-grow");
        std::string choices = "Inspect sound group";
        for (const auto& path : paths) choices += "," + path;
        pick.set_attribute("choices", choices);
        const auto it = std::find(paths.begin(), paths.end(), group_path_);
        pick.set_selected_index(it == paths.end() ? 0 : static_cast<std::size_t>(it - paths.begin()) + 1);
        pick.on_change = [this, paths](ui::Element& el) {
            const auto i = el.selected_index();
            group_path_ = i > 0 && i <= paths.size() ? paths[i - 1] : std::string{};
            dirty = true;
        };
        if (it != paths.end()) build_group_loudness(s, box, "assets/" + *it);
    }

    // Music: the project's tracks, each to play at once or from the next bar of the one that plays, and the bar and beat that sound.
    void build_music(Session& s, ui::Element& root) {
        ui::Element& box = add_child(root, "VisualElement", "audio-music", "jage-struct");
        add_child(box, "Label", "", "jage-struct__title", "Music");
        ui::Element& bar = add_child(box, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "audio-music-now", "jage-dim jage-grow", music_now());
        const auto button = [this, &s](ui::Element& row, const std::string& name, const char* text, Object args, std::string done) {
            ui::Element& b = add_child(row, "Button", name, "", text);
            b.on_click = [this, &s, args, done](ui::Element&) { note(s.run("audio.music", Value(args)), done); };
        };
        button(bar, "audio-music-cancel", "Stay", {{"cancel", Value(true)}}, "the change is off");
        button(bar, "audio-music-stop", "Stop music", {{"stop", Value(true)}, {"fade_out", Value(0.5)}}, "music stopped");
        const std::vector<std::string> tracks = project_tracks(s);
        if (tracks.empty()) { add_child(box, "Label", "", "jage-hint", "No music track: a *.music.json under assets/ or audio.track.save makes one"); return; }
        for (const std::string& id : tracks) {
            ui::Element& row = add_child(box, "VisualElement", "audio-track-" + id, "jage-row");
            add_child(row, "Label", "", "jage-field__label", id);
            button(row, "audio-track-play-" + id, "Play", {{"track", Value(id)}}, "playing " + id);
            button(row, "audio-track-bar-" + id, "On next bar", {{"track", Value(id)}, {"sync", Value("bar")}}, id + " from the next bar");
        }
    }
    static std::string music_now() {
        const audio::MusicState m = audio::engine().music().state();
        const auto name = [](audio::TrackId id) { const audio::MusicTrackDesc* t = audio::engine().track(id); return t != nullptr ? t->id : std::string("silence"); };
        if (m.track == 0 && !m.transition) return "no music";
        std::string text = name(m.track);
        if (m.bar > 0) text += ", bar " + std::to_string(m.bar) + " beat " + std::to_string(m.beat);
        if (!m.transition) return text;
        char in[48] = "";
        if (m.until >= 0) std::snprintf(in, sizeof in, " in %.1f s", m.until);
        return text + ", then " + name(m.next) + in;
    }

    // Environment: the zones at the listener with their weights, the reverb slots with owner, send and peak meter, the counters.
    void build_environment(Session& s, ui::Element& root) {
        const audio::EnvironmentState& env = audio::engine().environment();
        zone_weights_.clear();
        for (const audio::ZoneWeight& z : env.listener.zones) zone_weights_.push_back(z.weight);
        slots_ = env.slots;
        ui::Element& box = add_child(root, "VisualElement", "audio-environment", "jage-struct");
        add_child(box, "Label", "", "jage-struct__title", "Environment");
        add_child(box, "Label", "audio-env-counters", "jage-dim", environment_counters(s));
        for (std::size_t i = 0; i < env.listener.zones.size(); ++i) {
            ui::Element& row = add_child(box, "VisualElement", "audio-env-zone-" + std::to_string(i), "jage-row");
            add_child(row, "Label", "audio-env-zone-name-" + std::to_string(i), "jage-field__label", audio_entity_name(s, env.listener.zones[i].entity));
            ui::Element& bar = add_child(row, "Canvas", "audio-env-weight-" + std::to_string(i), "jage-grow jage-audio-meter");
            bar.on_paint = [this, i](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_weight(out, r, i); };
        }
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            ui::Element& row = add_child(box, "VisualElement", "audio-env-slot-" + std::to_string(i), "jage-row");
            add_child(row, "Label", "audio-env-slot-label-" + std::to_string(i), "jage-field__label", slot_text(s, i));
            ui::Element& meter = add_child(row, "Canvas", "audio-env-slot-meter-" + std::to_string(i), "jage-grow jage-audio-meter");
            meter.on_paint = [this, i](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_slot(out, r, i); };
            add_child(box, "Label", "audio-env-slot-chain-" + std::to_string(i), "jage-dim", slot_chain_text(i));
        }
        // the listener's room and its portal tree: a chain per row, the nearest first
        add_child(box, "Label", "audio-env-rooms", "jage-dim", "");
        for (std::size_t i = 0; i < kTreeRows; ++i) add_child(box, "Label", "audio-env-tree-" + std::to_string(i), "jage-dim", "");
        tick_tree(s, box);
        // the last second's surface events, newest first, in a fixed set of rows
        add_child(box, "Label", "audio-env-events-title", "jage-dim", "Surface events (last second)");
        for (std::size_t i = 0; i < kEventRows; ++i) add_child(box, "Label", "audio-env-event-" + std::to_string(i), "jage-dim", "");
        tick_events(box);
    }
    static constexpr std::size_t kTreeRows = 8;
    static void tick_tree(Session& s, ui::Element& root) {
        const audio::EnvironmentState& env = audio::engine().environment();
        const auto node_name = [&](std::uint32_t node) { return node == 0 || node - 1 >= env.rooms.size() ? std::string("outside") : audio_entity_name(s, env.rooms[node - 1].entity); };
        if (ui::Element* l = root.find("audio-env-rooms")) {
            char text[200];
            std::snprintf(text, sizeof text, "Listener in %s: %zu rooms, %zu portals, %llu tree builds, %u path updates this frame", node_name(env.listener_room).c_str(), env.rooms.size(), env.portals.size(),
                          static_cast<unsigned long long>(env.tree_builds), env.path_updates);
            l->set_text(text);
        }
        std::size_t row = 0;
        for (std::uint32_t n = 0; n < env.chains.size() && row < kTreeRows; ++n)
            for (std::uint32_t c = 0; c < env.chains[n].count && c < 2 && row < kTreeRows; ++c, ++row) {
                const audio::PortalChain& chain = env.chains[n].chain[c];
                std::string text = node_name(n) + " via";
                for (std::uint32_t k = 0; k < chain.count; ++k) text += (k == 0 ? " " : " > ") + audio_entity_name(s, env.portals[chain.portals[k]].entity);
                char cost[32];
                std::snprintf(cost, sizeof cost, ", %.1f m", static_cast<double>(chain.cost));
                if (ui::Element* l = root.find("audio-env-tree-" + std::to_string(row))) l->set_text(text + cost);
            }
        for (; row < kTreeRows; ++row)
            if (ui::Element* l = root.find("audio-env-tree-" + std::to_string(row))) l->set_text("");
    }
    static constexpr std::size_t kEventRows = 8;
    void tick_events(ui::Element& root) {
        const std::vector<audio::SurfaceEventRecord> events = audio::recent_surface_events(1.0);
        for (std::size_t i = 0; i < kEventRows; ++i) {
            ui::Element* l = root.find("audio-env-event-" + std::to_string(i));
            if (l == nullptr) continue;
            if (i >= events.size()) { l->set_text(i == 0 ? "none" : ""); continue; }
            const audio::SurfaceEventRecord& r = events[events.size() - 1 - i];
            std::string surfaces;
            for (std::uint32_t k = 0; k < r.contact.count; ++k) {
                const std::string_view n = schema::intern_text(r.contact.surface[k]);
                surfaces += (surfaces.empty() ? "" : "+") + std::string(n.empty() ? std::string_view("default") : n);
            }
            char text[160];
            std::snprintf(text, sizeof text, "%s on %s%s, volume %.2f, %u voices", std::string(audio::surface_kind_name(r.kind)).c_str(), surfaces.c_str(), r.overridden ? " (zone)" : "", static_cast<double>(r.volume), r.voices);
            l->set_text(text);
        }
    }
    // Surfaces: the project's surface table, a row per surface and a column per kind, each cell its three stops (group, gain, play).
    void build_surfaces(Session& s, ui::Element& root) {
        ui::Element& box = add_child(root, "VisualElement", "audio-surfaces", "jage-struct");
        add_child(box, "Label", "", "jage-struct__title", "Surfaces");
        ui::Element& adding = add_child(box, "VisualElement", "audio-surface-add", "jage-toolbar");
        ui::Element& name = add_child(adding, "TextField", "audio-surface-name", "jage-grow", "");
        name.set_attribute("placeholder", "surface id");
        ui::Element& add = add_child(adding, "Button", "audio-surface-define", "", "Add surface");
        add.on_click = [this, &s, &name](ui::Element&) {
            const std::string id = name.text();
            note(s.run("audio.surface.define", Value(Object{{"surface", Value(id)}})), "defined surface " + id);
        };
        ui::Element& bundled = add_child(adding, "Button", "audio-content-add", "", "Add bundled content");
        bundled.on_click = [this, &s](ui::Element&) { when_answered(s, s.run("audio.content.add"), [this](Session&, const CommandResult& r) { note(r, "added the bundled surface content"); }); };
        Value doc;
        audio::SurfaceTable table;
        std::string full, error;
        if (!project_path(s, "path", audio::kSurfaceTableDocument, full, error)) { add_child(box, "Label", "", "jage-hint", error); return; }
        std::optional<core::ContentHash> read_as;
        if (!read_surface_table(s, std::string(audio::kSurfaceTableDocument), doc, &read_as, error)) { add_child(box, "Label", "", "jage-hint", error); return; }
        if (!read_as.has_value()) { add_child(box, "Label", "", "jage-hint", "No surface table: add a surface or the bundled content"); return; }
        if (!audio::surface_table_from_json(doc, table, error)) { add_child(box, "Label", "", "jage-hint", error); return; }
        std::vector<std::string> groups{""};
        for (std::string& g : assets_ending(s, ".soundgroup.json")) groups.push_back(std::move(g));
        ui::Element& head = add_child(box, "VisualElement", "audio-surface-head", "jage-row");
        add_child(head, "Label", "", "jage-field__label", "");
        for (std::size_t k = 0; k < audio::kSurfaceKinds; ++k) add_child(head, "Label", "", "jage-audio-surface-cell jage-dim", std::string(audio::surface_kind_name(static_cast<audio::SurfaceKind>(k))));
        static constexpr const char* kStops[3] = {"dry", "damp", "wet"};
        for (const audio::SurfaceDesc& sd : table.surfaces) {
            ui::Element& row = add_child(box, "VisualElement", "audio-surface-" + sd.id, "jage-row");
            add_child(row, "Label", "", "jage-field__label", sd.id == table.default_surface ? sd.id + " (default)" : sd.id);
            for (std::size_t k = 0; k < audio::kSurfaceKinds; ++k) {
                const std::string kind(audio::surface_kind_name(static_cast<audio::SurfaceKind>(k)));
                ui::Element& cell = add_child(row, "VisualElement", "audio-surface-" + sd.id + "-" + kind, "jage-audio-surface-cell");
                for (std::size_t st = 0; st < 3; ++st) {
                    const audio::SurfaceStop& stop = sd.kinds[k].stops[st];
                    const std::string key = sd.id + "-" + kind + "-" + kStops[st];
                    ui::Element& line = add_child(cell, "VisualElement", "", "jage-audio-surface-stop");
                    std::vector<std::string> choices = groups;
                    if (std::find(choices.begin(), choices.end(), stop.group) == choices.end()) choices.push_back(stop.group);
                    std::string list;
                    for (const std::string& c : choices) list += (list.empty() ? "" : ",") + (c.empty() ? std::string("(none)") : c);
                    ui::Element& pick = add_child(line, "Dropdown", "audio-surface-group-" + key, "jage-grow");
                    pick.set_attribute("choices", list);
                    pick.set_attribute("tooltip", std::string(kStops[st]) + ": the sound group");
                    pick.set_selected_index(static_cast<std::size_t>(std::find(choices.begin(), choices.end(), stop.group) - choices.begin()));
                    const std::string surface = sd.id, stop_name = kStops[st];
                    pick.on_change = [this, &s, surface, kind, stop_name, choices](ui::Element& e) {
                        if (e.selected_index() >= choices.size()) return;
                        note(s.run("audio.surface.define", Value(Object{{"surface", Value(surface)}, {"kind", Value(kind)}, {"stop", Value(stop_name)}, {"group", Value(choices[e.selected_index()])}})), "set " + surface + " " + kind + " " + stop_name);
                    };
                    char gain[32];
                    std::snprintf(gain, sizeof gain, "%.2f", static_cast<double>(stop.gain));
                    ui::Element& g = add_child(line, "TextField", "audio-surface-gain-" + key, "jage-audio-surface-gain", gain);
                    g.set_attribute("tooltip", std::string(kStops[st]) + ": the linear gain");
                    g.on_change = [this, &s, surface, kind, stop_name](ui::Element& e) {
                        const double v = std::strtod(e.text().c_str(), nullptr);
                        note(s.run("audio.surface.define", Value(Object{{"surface", Value(surface)}, {"kind", Value(kind)}, {"stop", Value(stop_name)}, {"gain", Value(v)}})), "set " + surface + " " + kind + " " + stop_name + " gain");
                    };
                    ui::Element& play = add_child(line, "Button", "audio-surface-play-" + key, "", "Play");
                    const double moisture = static_cast<double>(st) * 0.5;
                    const double strength = table.kinds[k].set ? static_cast<double>(table.kinds[k].speed_high) : 1.0;
                    play.on_click = [this, &s, surface, kind, moisture, strength](ui::Element&) {
                        note(s.run("audio.surface.play", Value(Object{{"surface", Value(surface)}, {"kind", Value(kind)}, {"moisture", Value(moisture)}, {"strength", Value(strength)}})), "played " + surface + " " + kind);
                    };
                }
            }
        }
    }
    // true when the rows changed in number: the panel builds again
    bool tick_environment(Session& s, ui::Element& root) {
        const audio::EnvironmentState& env = audio::engine().environment();
        if (env.listener.zones.size() != zone_weights_.size() || env.slots.size() != slots_.size()) { dirty = true; return true; }
        for (std::size_t i = 0; i < zone_weights_.size(); ++i) {
            zone_weights_[i] = env.listener.zones[i].weight;
            if (auto* label = root.find("audio-env-zone-name-" + std::to_string(i))) label->set_text(audio_entity_name(s, env.listener.zones[i].entity));
        }
        slots_ = env.slots;
        if (ui::Element* l = root.find("audio-env-counters")) l->set_text(environment_counters(s));
        tick_tree(s, root);
        for (std::size_t i = 0; i < slots_.size(); ++i) {
            if (ui::Element* l = root.find("audio-env-slot-label-" + std::to_string(i))) l->set_text(slot_text(s, i));
            if (ui::Element* m = root.find("audio-env-slot-meter-" + std::to_string(i))) m->mark_layout_dirty();
            if (ui::Element* l = root.find("audio-env-slot-chain-" + std::to_string(i))) l->set_text(slot_chain_text(i));
        }
        for (std::size_t i = 0; i < zone_weights_.size(); ++i)
            if (ui::Element* m = root.find("audio-env-weight-" + std::to_string(i))) m->mark_layout_dirty();
        return false;
    }
    static std::string environment_counters(Session& s) {
        const audio::EnvironmentState& env = audio::engine().environment();
        std::size_t used = 0;
        for (const audio::SlotState& st : env.slots) used += st.owner != audio::SlotOwner::Free ? 1 : 0;
        char text[160];
        std::snprintf(text, sizeof text, "%s, %u zones, %zu of %zu slots, %u sends, %llu slots refused", audition_running(s) ? "audition" : s.playing() ? "play" : "idle", env.zones, used, env.slots.size(), env.sends, static_cast<unsigned long long>(env.slots_refused));
        return text;
    }
    std::string slot_text(Session& s, std::size_t i) const {
        if (i >= slots_.size()) return {};
        const audio::SlotState& st = slots_[i];
        const char* owner = st.owner == audio::SlotOwner::Zone ? "zone" : st.owner == audio::SlotOwner::Probe ? "probe" : "free";
        std::string text = "Slot " + std::to_string(i) + ": " + owner;
        if (st.owner == audio::SlotOwner::Zone) text += " " + audio_entity_name(s, st.entity);
        char send[48];
        std::snprintf(send, sizeof send, ", send %.2f%s", static_cast<double>(st.send), st.releasing ? ", releasing" : "");
        return text + send;
    }
    void paint_weight(ui::DrawList& out, const ui::Rect& r, std::size_t i) const {
        out.rect(r, theme_colour("--bg-input"));
        if (i >= zone_weights_.size()) return;
        out.rect(ui::Rect{r.x, r.y + 2, r.width * std::clamp(zone_weights_[i], 0.0f, 1.0f), r.height - 4}, theme_colour("--audio-zone"));
    }
    void paint_slot(ui::DrawList& out, const ui::Rect& r, std::size_t i) const {
        out.rect(r, theme_colour("--bg-input"));
        if (i >= slots_.size()) return;
        // the send as the bar, the slot's output peak on a dB scale from -60 to 0 as the line
        out.rect(ui::Rect{r.x, r.y + 2, r.width * std::clamp(slots_[i].send, 0.0f, 1.0f), r.height - 4}, theme_colour("--audio-zone-blend"));
        const float db = slots_[i].peak > 0 ? 20 * std::log10(slots_[i].peak) : -60.0f;
        const float x = r.x + r.width * std::clamp((db + 60) / 60, 0.0f, 1.0f);
        out.line(x, r.y + 1, x, r.y + r.height - 1, 2, theme_colour(slots_[i].peak > 0.98f ? "--error" : "--ok"));
    }
    // a slot's chain and the level after each of its effects, in dB
    std::string slot_chain_text(std::size_t i) const {
        if (i >= slots_.size() || slots_[i].chain == 0) return {};
        const audio::EffectChainDesc* chain = audio::engine().chain(slots_[i].chain);
        std::string text = "  chain " + (chain != nullptr ? chain->id : std::to_string(slots_[i].chain)) + ":";
        for (const audio::EffectLevel& l : slots_[i].levels) {
            char one[96];
            std::snprintf(one, sizeof one, " %s %.0f dB%s", l.id.c_str(), static_cast<double>(level_db(l.rms)), l.bypass ? " (bypassed)" : "");
            text += one;
        }
        return text;
    }
    static float level_db(float level) { return level > 1e-6f ? 20 * std::log10(level) : -120.0f; }

    // ---- effect chains: the mixer document's chains, a strip of effects under each bus ----
    struct EffectRow { std::size_t bus_index; std::string bus, effect; };
    void read_chains(Session& s) {
        chains_.clear();
        snapshots_.clear();
        fx_rows_.clear();
        if (!s.has_project()) return;
        Value doc;
        std::string full, error;
        if (!project_path(s, "path", kMixerDocument, full, error) || !read_mixer(s, std::string(kMixerDocument), doc, error)) { chain_error_ = error; return; }
        chain_error_.clear();
        for (const Value& b : doc.find("buses")->as_array()) {
            std::vector<audio::EffectDesc> chain;
            const Value* fx = b.find("effects");
            if (fx != nullptr && !audio::effects_from_json(*fx, chain, error)) { chain_error_ = bus_text(b, "id") + ": " + error; continue; }
            chains_.emplace_back(bus_text(b, "id"), std::move(chain));
        }
        if (const Value* snaps = doc.find("snapshots"); snaps != nullptr && snaps->type() == core::json::Type::Array) snapshots_ = snaps->as_array();
    }
    const std::vector<audio::EffectDesc>* chain_of(const std::string& bus) const {
        for (const auto& [id, chain] : chains_) if (id == bus) return &chain;
        return nullptr;
    }
    // runs a command whose answer changes the strips: the panel builds again
    void fx_run(Session& s, std::string_view command, Value args, std::string done) { note(s.run(command, std::move(args)), std::move(done)); }
    // a parameter's change keeps the panel as it is while a slider moves; a refusal shows
    void fx_value(Session& s, const std::string& bus, const std::string& effect, const std::string& param, Value value) {
        Value params(Object{});
        params.set(param, std::move(value));
        const CommandResult r = s.run("audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(effect)}, {"parameters", std::move(params)}}));
        if (!r.ok) { status_ = r.error; dirty = true; }
    }
    void build_effects(Session& s, ui::Element& root, std::size_t bus_index) {
        if (!s.has_project()) return;
        const std::string bus = buses_[bus_index].id;
        ui::Element& box = add_child(root, "VisualElement", "audio-fx-" + bus, "jage-audio-effects");
        ui::Element& adding = add_child(box, "VisualElement", "", "jage-toolbar");
        static constexpr const char* kTypes = "eq,compressor,echo,distortion,chorus,phaser,reverb,convolution";
        ui::Element& type = add_child(adding, "Dropdown", "audio-fx-type-" + bus, "");
        type.set_attribute("choices", kTypes);
        type.set_attribute("tooltip", "the effect's type");
        ui::Element& add = add_child(adding, "Button", "audio-fx-add-" + bus, "", "Add effect");
        const std::vector<audio::EffectDesc>* chain = chain_of(bus);
        add.on_click = [this, &s, &type, bus](ui::Element&) {
            const std::string name(audio::dsp::effect_type_name(static_cast<audio::dsp::EffectType>(std::min<std::size_t>(type.selected_index(), 7))));
            // the first free id of the type: compressor, compressor-2, ...
            std::string id = name;
            const std::vector<audio::EffectDesc>* now = chain_of(bus);
            for (int n = 2; now != nullptr && std::any_of(now->begin(), now->end(), [&](const audio::EffectDesc& e) { return e.id == id; }); ++n) id = name + "-" + std::to_string(n);
            fx_run(s, "audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"type", Value(name)}}), "added " + id + " to " + bus);
        };
        if (chain == nullptr) return;
        for (std::size_t k = 0; k < chain->size(); ++k) build_effect(s, box, bus_index, bus, (*chain)[k], k, chain->size());
    }
    void build_effect(Session& s, ui::Element& box, std::size_t bus_index, const std::string& bus, const audio::EffectDesc& e, std::size_t k, std::size_t count) {
        const std::string key = bus + "-" + e.id;
        fx_rows_.push_back(EffectRow{bus_index, bus, e.id});
        const std::size_t row_index = fx_rows_.size() - 1;
        ui::Element& card = add_child(box, "VisualElement", "audio-fx-effect-" + key, e.bypass ? "jage-audio-effect jage-audio-effect--bypass" : "jage-audio-effect");
        ui::Element& head = add_child(card, "VisualElement", "", "jage-row");
        add_child(head, "Label", "", "jage-field__label", e.id + " (" + std::string(audio::dsp::effect_type_name(e.type)) + ")");
        ui::Element& meter = add_child(head, "Canvas", "audio-fx-meter-" + key, "jage-audio-effect__meter");
        meter.set_attribute("tooltip", "the level after the effect: RMS as the bar, the peak as the line");
        meter.on_paint = [this, row_index](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_effect(out, r, row_index, false); };
        if (e.type == audio::dsp::EffectType::Compressor) {
            ui::Element& gr = add_child(head, "Canvas", "audio-fx-reduction-" + key, "jage-audio-effect__meter");
            gr.set_attribute("tooltip", "the compressor's gain reduction, 0 to 24 dB");
            gr.on_paint = [this, row_index](ui::Element&, ui::DrawList& out, const ui::Rect& r) { paint_effect(out, r, row_index, true); };
        }
        ui::Element& bypass = add_child(head, "Toggle", "audio-fx-bypass-" + key, "", "Bypass");
        bypass.set_checked(e.bypass);
        const std::string id = e.id;
        bypass.on_change = [this, &s, bus, id](ui::Element& t) { fx_run(s, "audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"bypass", Value(t.checked())}}), (t.checked() ? "bypassed " : "enabled ") + id); };
        if (k > 0) {
            ui::Element& up = add_child(head, "Button", "audio-fx-up-" + key, "", "Up");
            up.on_click = [this, &s, bus, id, k](ui::Element&) { fx_run(s, "audio.effect.move", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"to", Value(static_cast<std::int64_t>(k - 1))}}), "moved " + id + " up"); };
        }
        if (k + 1 < count) {
            ui::Element& down = add_child(head, "Button", "audio-fx-down-" + key, "", "Down");
            down.on_click = [this, &s, bus, id, k](ui::Element&) { fx_run(s, "audio.effect.move", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"to", Value(static_cast<std::int64_t>(k + 1))}}), "moved " + id + " down"); };
        }
        ui::Element& remove = add_child(head, "Button", "audio-fx-remove-" + key, "", "Remove");
        remove.on_click = [this, &s, bus, id](ui::Element&) { fx_run(s, "audio.effect.remove", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}}), "removed " + id + " from " + bus); };
        // the parameters within their ranges; an eq shows its band count and the bands in use
        const auto params = audio::dsp::effect_params(e.type);
        std::size_t shown_bands = 0;
        if (e.type == audio::dsp::EffectType::Eq) {
            const int at = audio::dsp::effect_param_index(e.type, "bands");
            shown_bands = at >= 0 ? static_cast<std::size_t>(std::clamp(e.values[static_cast<std::size_t>(at)], 0.0f, 8.0f)) : 0;
        }
        for (std::size_t p = 0; p < params.size(); ++p) {
            const std::string name(params[p].name);
            if (e.type == audio::dsp::EffectType::Eq && name != "bands" && p / 4 >= shown_bands) continue;
            ui::Element& row = add_child(card, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-field__label", readable_label(name)).set_attribute("tooltip", name);
            if (e.type == audio::dsp::EffectType::Eq && name.ends_with("_type")) {
                ui::Element& band = add_child(row, "Dropdown", "audio-fx-param-" + key + "-" + name, "jage-grow");
                band.set_attribute("choices", "peak,low_shelf,high_shelf,lowpass,highpass,notch");
                band.set_selected_index(static_cast<std::size_t>(std::clamp(e.values[p], 0.0f, 5.0f)));
                band.on_change = [this, &s, bus, id, name](ui::Element& d) { fx_value(s, bus, id, name, Value(static_cast<double>(d.selected_index()))); };
                continue;
            }
            add_slider(s, row, key, bus, id, name, params[p].min, params[p].max, e.values[p], name == "bands");
        }
        ui::Element& mix = add_child(card, "VisualElement", "", "jage-row");
        add_child(mix, "Label", "", "jage-field__label", "Mix");
        add_slider(s, mix, key, bus, id, "mix", 0, 1, e.mix, false);
        if (e.type == audio::dsp::EffectType::Convolution) {
            ui::Element& row = add_child(card, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-field__label", "Impulse response");
            char hex[24];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(e.ir));
            ui::Element& ir = add_child(row, "TextField", "audio-fx-ir-" + key, "jage-grow", !e.ir_path.empty() ? e.ir_path : e.ir != 0 ? std::string(hex) : std::string());
            ir.set_attribute("placeholder", "asset id or path under assets/");
            ir.set_attribute("is-delayed", "true");
            ir.on_change = [this, &s, bus, id](ui::Element& t) { fx_run(s, "audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"ir", Value(t.text())}}), "set the impulse response of " + id); };
        }
    }
    // a slider and its value field: the slider writes while it moves, the field on confirm; a whole-number parameter builds again
    void add_slider(Session& s, ui::Element& row, const std::string& key, const std::string& bus, const std::string& id, const std::string& name, float low, float high, float value, bool rebuild) {
        ui::Element& slider = add_child(row, "Slider", "audio-fx-param-" + key + "-" + name, "jage-grow");
        slider.set_attribute("low", std::to_string(low));
        slider.set_attribute("high", std::to_string(high));
        slider.set_value(static_cast<double>(value));
        char text[32];
        std::snprintf(text, sizeof text, "%g", static_cast<double>(value));
        ui::Element& field = add_child(row, "TextField", "audio-fx-value-" + key + "-" + name, "jage-audio-effect__value", text);
        field.set_attribute("is-delayed", "true");
        slider.on_change = [this, &s, &field, bus, id, name, rebuild](ui::Element& e) {
            char t[32];
            std::snprintf(t, sizeof t, "%g", e.value());
            field.set_text(t);
            if (rebuild) fx_run(s, "audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"parameters", Value(Object{{name, Value(std::round(e.value()))}})}}), "set " + id + " " + name);
            else fx_value(s, bus, id, name, Value(e.value()));
        };
        field.on_change = [this, &s, bus, id, name](ui::Element& f) {
            char* end = nullptr;
            const double v = std::strtod(f.text().c_str(), &end);
            if (end == f.text().c_str()) { status_ = name + " is a number"; dirty = true; return; }
            fx_run(s, "audio.effect.define", Value(Object{{"bus", Value(bus)}, {"effect", Value(id)}, {"parameters", Value(Object{{name, Value(v)}})}}), "set " + id + " " + name);
        };
    }
    void paint_effect(ui::DrawList& out, const ui::Rect& r, std::size_t row, bool reduction) const {
        out.rect(r, theme_colour("--bg-input"));
        if (row >= fx_rows_.size() || fx_rows_[row].bus_index >= buses_.size()) return;
        const std::vector<audio::EffectLevel>& levels = buses_[fx_rows_[row].bus_index].effects;
        const auto it = std::find_if(levels.begin(), levels.end(), [&](const audio::EffectLevel& l) { return l.id == fx_rows_[row].effect; });
        if (it == levels.end()) return;
        if (reduction) {
            // the reduction grows from the right, 0 to 24 dB
            const float w = r.width * std::clamp(it->reduction_db / 24.0f, 0.0f, 1.0f);
            out.rect(ui::Rect{r.x + r.width - w, r.y + 2, w, r.height - 4}, theme_colour("--warning"));
            return;
        }
        auto x_of = [&](float level) { return r.x + r.width * std::clamp((level_db(level) + 60) / 60, 0.0f, 1.0f); };
        out.rect(ui::Rect{r.x, r.y + 2, x_of(it->rms) - r.x, r.height - 4}, theme_colour(it->peak > 0.98f ? "--error" : "--ok"));
        const float peak = x_of(it->peak);
        out.line(peak, r.y + 1, peak, r.y + r.height - 1, 2, theme_colour("--audio-handle-hot"));
    }
    // Snapshot effects: a snapshot's effect parameters, each set or cleared through audio.snapshot.define
    void build_snapshot_effects(Session& s, ui::Element& root) {
        if (!s.has_project()) return;
        ui::Element& box = add_child(root, "VisualElement", "audio-snapshot-effects", "jage-struct");
        add_child(box, "Label", "", "jage-struct__title", "Snapshot effects");
        if (!chain_error_.empty()) add_child(box, "Label", "audio-fx-error", "jage-hint", chain_error_);
        std::vector<std::string> names;
        for (const Value& sn : snapshots_) if (!bus_text(sn, "name").empty()) names.push_back(bus_text(sn, "name"));
        std::vector<std::string> targets;  // bus/effect/param
        for (const auto& [bus, chain] : chains_)
            for (const audio::EffectDesc& e : chain) {
                for (const audio::dsp::EffectParamInfo& p : audio::dsp::effect_params(e.type))
                    if (e.type != audio::dsp::EffectType::Eq || !std::string_view(p.name).ends_with("_type")) targets.push_back(bus + "/" + e.id + "/" + std::string(p.name));
                targets.push_back(bus + "/" + e.id + "/mix");
            }
        if (targets.empty()) { add_child(box, "Label", "", "jage-hint", "No effects on the buses: add one to a bus first"); return; }
        ui::Element& line = add_child(box, "VisualElement", "", "jage-toolbar");
        ui::Element& snap = add_child(line, "TextField", "audio-snapfx-name", "jage-grow", snapshot_pick_.empty() && !names.empty() ? names[0] : snapshot_pick_);
        snap.set_attribute("placeholder", "snapshot name");
        std::string list;
        for (const std::string& t : targets) list += (list.empty() ? "" : ",") + t;
        ui::Element& target = add_child(line, "Dropdown", "audio-snapfx-target", "jage-grow");
        target.set_attribute("choices", list);
        target.set_attribute("tooltip", "bus / effect / parameter");
        ui::Element& value = add_child(line, "TextField", "audio-snapfx-value", "jage-audio-effect__value", "");
        value.set_attribute("placeholder", "value");
        ui::Element& set = add_child(line, "Button", "audio-snapfx-set", "", "Set");
        set.on_click = [this, &s, &snap, &target, &value, targets](ui::Element&) {
            if (target.selected_index() >= targets.size()) return;
            char* end = nullptr;
            const double v = std::strtod(value.text().c_str(), &end);
            if (end == value.text().c_str()) { status_ = "the value is a number"; dirty = true; return; }
            snapshot_pick_ = snap.text();
            const std::string& t = targets[target.selected_index()];
            const std::size_t a = t.find('/'), b = t.rfind('/');
            snapshot_value(s, snapshot_pick_, t.substr(0, a), t.substr(a + 1, b - a - 1), t.substr(b + 1), Value(v));
        };
        // what each snapshot sets now, a row per parameter with a clear button
        std::size_t n = 0;
        for (const Value& sn : snapshots_) {
            const Value* bs = sn.find("buses");
            if (bs == nullptr || bs->type() != core::json::Type::Array) continue;
            for (const Value& b : bs->as_array()) {
                const Value* fx = b.find("effects");
                if (fx == nullptr || fx->type() != core::json::Type::Object) continue;
                for (const auto& [effect, params] : fx->as_object()) {
                    if (params.type() != core::json::Type::Object) continue;
                    for (const auto& [param, v] : params.as_object()) {
                        ui::Element& row = add_child(box, "VisualElement", "audio-snapfx-" + std::to_string(n++), "jage-row");
                        char text[200];
                        std::snprintf(text, sizeof text, "%s: %s / %s / %s = %g", bus_text(sn, "name").c_str(), bus_text(b, "bus").c_str(), effect.c_str(), param.c_str(), v.is_number() ? v.as_double() : 0.0);
                        add_child(row, "Label", "", "jage-grow", text);
                        ui::Element& clear = add_child(row, "Button", "", "", "Clear");
                        const std::string sname = bus_text(sn, "name"), bus = bus_text(b, "bus"), eff = effect, par = param;
                        clear.on_click = [this, &s, sname, bus, eff, par](ui::Element&) { snapshot_value(s, sname, bus, eff, par, Value()); };
                    }
                }
            }
        }
    }
    void snapshot_value(Session& s, const std::string& snapshot, const std::string& bus, const std::string& effect, const std::string& param, Value value) {
        Value params(Object{});
        params.set(param, std::move(value));
        Value fx(Object{});
        fx.set(effect, std::move(params));
        Array buses;
        buses.emplace_back(Value(Object{{"bus", Value(bus)}, {"effects", std::move(fx)}}));
        fx_run(s, "audio.snapshot.define", Value(Object{{"name", Value(snapshot)}, {"buses", Value(std::move(buses))}}), "snapshot " + snapshot + ": " + bus + " " + effect + " " + param);
    }
    std::vector<std::pair<std::string, std::vector<audio::EffectDesc>>> chains_;
    Array snapshots_;
    std::vector<EffectRow> fx_rows_;
    std::string chain_error_, snapshot_pick_;

    std::vector<float> zone_weights_;
    std::vector<audio::SlotState> slots_;
    void note(const CommandResult& r, std::string done) {
        status_ = r.ok ? std::move(done) : r.error;
        dirty = true;
    }
    static std::string summary() {
        const audio::Stats st = audio::engine().stats();
        char text[256];
        std::snprintf(text, sizeof text, "%s %u Hz, %.1f ms out, %d voices (%d real, %d virtual), %d music, CPU %.1f %%", st.backend.c_str(), st.rate, st.output_latency * 1000, st.voices, st.real, st.virtualized, st.music, st.cpu * 100);
        std::string result = text;
        for (const auto& row : jage::audio::voice_report())
            if (row.stats.speaking) result += row.local ? " | Speaking: you" : " | Speaking: player " + std::to_string(row.player);
        return result;
    }
    void paint_meter(ui::DrawList& out, const ui::Rect& r, std::size_t i) const {
        out.rect(r, ui::Color::rgba(0.11f, 0.12f, 0.13f, 1));
        if (i >= buses_.size()) return;
        // a dB scale from -60 to 0: RMS as the bar, the peak as a line
        auto x_of = [&](float level) { const float db = level > 0 ? 20 * std::log10(level) : -60.0f; return r.x + r.width * std::clamp((db + 60) / 60, 0.0f, 1.0f); };
        const float rms = x_of(buses_[i].meter.rms), peak = x_of(buses_[i].meter.peak);
        out.rect(ui::Rect{r.x, r.y + 2, rms - r.x, r.height - 4}, buses_[i].meter.peak > 0.98f ? ui::Color::rgba(0.9f, 0.3f, 0.2f, 1) : ui::Color::rgba(0.3f, 0.75f, 0.4f, 1));
        out.line(peak, r.y + 1, peak, r.y + r.height - 1, 2, ui::Color::rgba(0.95f, 0.85f, 0.4f, 1));
    }
    void paint_parameter(ui::DrawList& out, const ui::Rect& r, std::size_t i) const {
        out.rect(r, ui::Color::rgba(0.11f, 0.12f, 0.13f, 1));
        if (i >= params_.size()) return;
        // the mixer's value as the bar, the director's target as a line
        const audio::ParameterState& p = params_[i];
        auto x_of = [&](float v) { return r.x + r.width * (p.max > p.min ? std::clamp((v - p.min) / (p.max - p.min), 0.0f, 1.0f) : 0.0f); };
        out.rect(ui::Rect{r.x, r.y + 2, x_of(p.mixer) - r.x, r.height - 4}, ui::Color::rgba(0.35f, 0.55f, 0.85f, 1));
        const float target = x_of(p.value);
        out.line(target, r.y + 1, target, r.y + r.height - 1, 2, ui::Color::rgba(0.95f, 0.85f, 0.4f, 1));
    }
    std::vector<audio::BusState> buses_;
    std::vector<audio::ParameterState> params_;
    std::string status_;
};

}  // namespace

void build_group_loudness(Session& s, ui::Element& root, const std::string& path) {
    auto& box = add_child(root, "VisualElement", "audio-group-loudness", "jage-struct");
    Value doc;
    std::string error;
    std::optional<core::ContentHash> hash;
    if (!read_group_fields(s, path, doc, hash, error)) { add_child(box, "Label", "", "jage-hint", error); return; }
    add_child(box, "Label", "", "jage-struct__title", bus_text(doc, "id"));
    auto& row = add_child(box, "VisualElement", "", "jage-row");
    auto& title = add_child(row, "Label", "", "jage-field__label", "Loudness (dB)");
    title.set_attribute("tooltip", "For the player's own weapon or a special moment, try a lower value or a bus with Bypass.");
    const auto* db = doc.find("loudness_db");
    auto& field = add_child(row, "TextField", "audio-group-db", "jage-grow", db ? core::json::write(*db) : "");
    field.set_attribute("is-delayed", "true");
    field.set_attribute("placeholder", "Unset");
    auto& presets = add_child(row, "Dropdown", "audio-group-presets", "jage-grow");
    presets.set_attribute("choices", "Custom,Unset,Whisper 30,Steps 45,Speech 60,Engine 80,Shot 110,Blast 120");
    static constexpr int levels[] = {30, 45, 60, 80, 110, 120};
    std::size_t index = db ? 0 : 1;
    for (std::size_t i = 0; i < std::size(levels); ++i) if (db && db->is_number() && db->as_double() == levels[i]) index = i + 2;
    presets.set_selected_index(index);
    auto& hint = add_child(box, "Label", "audio-group-help", "jage-hint", db ? "" : "No loudness set. This group bypasses the window.");
    const auto save = [&s, path, &hint, &field](std::string text) {
        Object args{{"path", Value(path)}};
        if (text.empty()) args.emplace_back("clear_loudness", true);
        else {
            Value value;
            core::json::ParseError pe;
            if (!core::json::parse(text, value, pe) || !value.is_number()) { hint.set_text("Enter a number in dB or clear the field"); return; }
            args.emplace_back("loudness_db", value);
        }
        const auto result = s.run("audio.group.save", Value(std::move(args)));
        if (!result.ok) { hint.set_text(result.error); return; }
        field.set_text(text);
        hint.set_text(text.empty() ? "No loudness set. This group bypasses the window." : "");
    };
    field.on_change = [save](ui::Element& el) { save(el.text()); };
    presets.on_change = [save](ui::Element& el) {
        const auto i = el.selected_index();
        if (i == 1) save("");
        else if (i >= 2 && i - 2 < std::size(levels)) save(std::to_string(levels[i - 2]));
    };
}

std::unique_ptr<Panel> make_audio_panel() { return std::make_unique<AudioPanel>(); }
void link_audio_effect_commands() noexcept;  // audio_effects.cpp: audio.effect.*, audio.snapshot.define, audio.chain.save, audio.ir.info
void link_audio_editor_commands() noexcept { link_audio_effect_commands(); }

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("audio.window", "Loudness Window", "Audio", "", "edit the loudness window in the project mixer and the live mix", kWindow, &audio_window, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.stats", "Audio Stats", "Audio", "", "the audio engine: device, latency, voices, CPU, buses with meters, sound groups", kNone, &audio_stats, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.bus.set", "Set Audio Bus", "Audio", "", "a bus's authored volume, the player's volume, mute or solo", kBusSet, &audio_bus_set, false, false, true, None);
JAGE_EDITOR_COMMAND("audio.bus.define", "Define Audio Bus", "Audio", "", "defines a bus in the project's mixer document (parent, volume, filters, duck rules, window bypass), or redefines one keeping what the call leaves out; a running engine takes it at once", kBusDefine, &audio_bus_define, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.bus.remove", "Remove Audio Bus", "Audio", "", "removes a bus from the project's mixer document unless a bus, duck rule, snapshot or exposed volume names it", kBusRemove, &audio_bus_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.snapshot", "Audio Snapshot", "Audio", "", "transitions the mixer to a snapshot", kSnapshot, &audio_snapshot, false, false, true, None);
JAGE_EDITOR_COMMAND("audio.play", "Play Sound", "Audio", "", "plays a sound group, a project clip or a test tone", kPlay, &audio_play, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.stop", "Stop All Sounds", "Audio", "", "stops every voice and the music", kNone, &audio_stop, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.parameters", "Audio Parameters", "Audio", "", "the audio parameters (the weather's at the listener and the game's) with ranges, targets and the mixer's values; defines a game parameter or sets a target", kParameters, &audio_parameters, false, false, true, None);
JAGE_EDITOR_COMMAND("audio.capture", "Capture Audio", "Audio", "", "writes the master output to a WAV file until stopped", kCapture, &audio_capture, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.group.save", "Save Sound Group", "Audio", "", "defines a sound group and writes its document under the project", kGroupSave, &audio_group_save, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.music", "Music", "Audio", "", "plays a music track at once or from a beat, a bar, a marker or the loop's end of the one that plays, plays a stinger over it, ends it; reports the track, bar, beat, a waiting change, the stems and the project's tracks", kMusic, &audio_music, false, false, false, None);
JAGE_EDITOR_COMMAND("audio.track.save", "Save Music Track", "Audio", "", "defines a music track (stems, tempo, markers) and writes its document under the project", kTrackSave, &audio_track_save, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.mixer.save", "Save Mixer", "Audio", "", "writes the buses, duck rules and snapshots as a mixer document", kMixerSave, &audio_mixer_save, true, false, true, None);
