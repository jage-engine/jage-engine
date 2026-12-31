// Effect chains in the editor (manual 14, "Effect chains in the editor"): a bus's chain and the snapshots' effect parameters in the
// mixer document, live parameters, zone chain documents and the facts of an impulse response.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "edit_step.hpp"
#include "jage/assets/assets.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/effect_chain.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/editor/session_files.hpp"
#include "jage/platform/file.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}

// The project's mixer document read for an edit, and the bus entry the call names.
struct MixerEdit {
    std::string path, full, bus;
    Value doc;
    std::size_t at = 0;  // the bus's place in buses; buses.size() when the document lacks it
    Array& buses() { return doc.find("buses")->as_array(); }
};

bool open_mixer(Session& s, const CommandArgs& a, std::string_view command, MixerEdit& m, std::string& error) {
    m.bus = a.str("bus");
    if (m.bus.empty()) { error = std::string(command) + " needs bus (the bus id)"; return false; }
    m.path = a.str("path", kMixerDocument);
    if (!project_path(s, "path", m.path, m.full, error) || !read_mixer(s, m.path, m.doc, error)) return false;
    Array& buses = m.buses();
    m.at = buses.size();
    for (std::size_t i = 0; i < buses.size(); ++i) if (text_of(buses[i], "id") == m.bus) m.at = i;
    return true;
}

// A bus's chain as the document holds it; a bus the document lacks (master before any edit) has none.
bool bus_chain(MixerEdit& m, std::vector<audio::EffectDesc>& out, std::string& error) {
    out.clear();
    if (m.at == m.buses().size()) return true;
    const Value* fx = m.buses()[m.at].find("effects");
    if (fx == nullptr) return true;
    if (!audio::effects_from_json(*fx, out, error)) { error = m.path + ": bus " + m.bus + ": " + error; return false; }
    return true;
}

// An effect parameter of a snapshot: the chain has the effect, the effect the parameter, the value is finite and in range.
bool check_snapshot_value(const std::vector<audio::EffectDesc>& chain, const std::string& effect, const std::string& param, const Value& value, std::string& error) {
    const auto it = std::find_if(chain.begin(), chain.end(), [&](const audio::EffectDesc& e) { return e.id == effect; });
    if (it == chain.end()) { error = "the bus has no effect " + effect; return false; }
    std::uint32_t index = 0;
    if (!audio::effect_param_named(it->type, param, index)) { error = "effect " + effect + " (" + std::string(audio::dsp::effect_type_name(it->type)) + ") has no parameter " + param; return false; }
    if (!value.is_number() || !std::isfinite(value.as_double())) { error = "effect " + effect + " parameter " + param + " is no finite number"; return false; }
    const double v = value.as_double();
    double low = 0, high = 1;
    if (index != audio::kEffectMix && index != audio::kEffectBypass) {
        const auto params = audio::dsp::effect_params(it->type);
        low = static_cast<double>(params[index].min);
        high = static_cast<double>(params[index].max);
    }
    if (v < low || v > high) {
        char range[64];
        std::snprintf(range, sizeof range, " %g to %g", low, high);
        error = "effect " + effect + " parameter " + param + " is a number from" + range;
        return false;
    }
    return true;
}

// The document checked whole as the engine reads it: every bus's chain and every snapshot's effect parameters.
bool check_mixer(MixerEdit& m, std::string& error) {
    for (const Value& b : m.buses()) {
        std::vector<audio::EffectDesc> chain;
        if (const Value* fx = b.find("effects"); fx != nullptr && !audio::effects_from_json(*fx, chain, error)) { error = "bus " + text_of(b, "id") + ": " + error; return false; }
    }
    const Value* snaps = m.doc.find("snapshots");
    if (snaps == nullptr || snaps->type() != Type::Array) return true;
    for (const Value& sn : snaps->as_array()) {
        const Value* bs = sn.find("buses");
        if (bs == nullptr || bs->type() != Type::Array) continue;
        for (const Value& b : bs->as_array()) {
            const Value* fx = b.find("effects");
            if (fx == nullptr) continue;
            const std::string bus = text_of(b, "bus");
            std::vector<audio::EffectDesc> chain;
            for (const Value& d : m.buses())
                if (text_of(d, "id") == bus) if (const Value* list = d.find("effects"); list != nullptr) (void)audio::effects_from_json(*list, chain, error);
            if (fx->type() != Type::Object) { error = "snapshot " + text_of(sn, "name") + " bus " + bus + ": effects map effect ids to their parameters"; return false; }
            for (const auto& [effect, params] : fx->as_object()) {
                if (params.type() != Type::Object) { error = "snapshot " + text_of(sn, "name") + " bus " + bus + ": effect " + effect + " maps parameter names to values"; return false; }
                for (const auto& [param, value] : params.as_object())
                    if (!check_snapshot_value(chain, effect, param, value, error)) { error = "snapshot " + text_of(sn, "name") + " bus " + bus + ": " + error; return false; }
            }
        }
    }
    return true;
}

// Checked, written, and the bus taken by a running engine, whose chain swaps; the file stays as it was when the check fails.
CommandResult commit_bus(Session& s, MixerEdit& m, const std::vector<audio::EffectDesc>& chain, Value answer) {
    Array& buses = m.buses();
    if (m.at == buses.size()) {
        if (m.bus != "master") return CommandResult::fail("no bus " + m.bus + " in " + m.path + ": define it with audio.bus.define");
        buses.push_back(Value(Object{{"id", Value("master")}, {"volume", Value(1.0)}, {"lowpass_hz", Value(0.0)}, {"highpass_hz", Value(0.0)}, {"ducks", Value(Array{})}}));
    }
    if (chain.empty()) buses[m.at].erase("effects");
    else buses[m.at].set("effects", audio::effects_to_json(chain));
    std::string error;
    if (!check_mixer(m, error)) return CommandResult::fail(m.path + ": " + error);
    if (!write_mixer(s, m.path, m.doc, error)) return CommandResult::fail(error);
    if (audio::engine().running() && !engine_take_bus(m.buses(), m.bus, error))
        return CommandResult::fail(m.path + " holds the chain of bus " + m.bus + ", but the running engine did not take it: " + error);
    s.touch("audio");
    answer.set("path", Value(m.path));
    answer.set("bus", Value(m.bus));
    answer.set("effects", audio::effects_to_json(chain));
    return CommandResult::success(std::move(answer));
}

std::size_t effect_at(const std::vector<audio::EffectDesc>& chain, const std::string& id) {
    for (std::size_t i = 0; i < chain.size(); ++i) if (chain[i].id == id) return i;
    return chain.size();
}

// Adds an effect to a bus's chain or changes one, keeping what the call leaves out.
CommandResult effect_define(Session& s, const CommandArgs& a) {
    MixerEdit m;
    std::string error;
    if (!open_mixer(s, a, "audio.effect.define", m, error)) return CommandResult::fail(error);
    const std::string id = a.str("effect");
    if (id.empty()) return CommandResult::fail("audio.effect.define needs effect (the effect's id in its chain)");
    std::vector<audio::EffectDesc> chain;
    if (!bus_chain(m, chain, error)) return CommandResult::fail(error);
    const std::size_t found = effect_at(chain, id);
    const bool created = found == chain.size();
    const std::string type = a.str("type");
    audio::dsp::EffectType t{};
    if (!type.empty() && !audio::dsp::effect_type_from_name(type, t)) return CommandResult::fail("type is eq, compressor, echo, distortion, chorus, phaser, reverb or convolution");
    if (created && type.empty()) return CommandResult::fail("a new effect needs type (eq, compressor, echo, distortion, chorus, phaser, reverb or convolution)");
    // the entry as the document holds it; another type starts from that type's defaults
    Value entry = !created && (type.empty() || t == chain[found].type) ? audio::effect_to_json(chain[found]) : Value(Object{{"id", Value(id)}, {"type", Value(type)}});
    if (const Value* params = a.get("parameters"); params != nullptr) {
        if (params->type() != Type::Object) return CommandResult::fail("parameters map parameter names to values (an eq's bands as \"bands\": [{type, hz, gain_db, q}])");
        // an eq's band count as a number keeps the bands it has and adds default ones
        if (const Value* count = params->find("bands"); count != nullptr && count->is_number()) {
            audio::EffectDesc now;
            const int at = audio::dsp::effect_param_index(audio::dsp::EffectType::Eq, "bands");
            if (!audio::effect_from_json(entry, now, error)) return CommandResult::fail(error);
            if (now.type != audio::dsp::EffectType::Eq || at < 0) return CommandResult::fail("a " + std::string(audio::dsp::effect_type_name(now.type)) + " has no bands");
            if (!std::isfinite(count->as_double()) || count->as_double() < 0 || count->as_double() > 8) return CommandResult::fail("bands is a count from 0 to 8");
            now.values[static_cast<std::size_t>(at)] = std::floor(static_cast<float>(count->as_double()));
            entry = audio::effect_to_json(now);
        }
        for (const auto& [key, value] : params->as_object()) {
            if (key == "id" || key == "type") return CommandResult::fail("parameters hold no " + key);
            if (key == "bands" && value.is_number()) continue;
            entry.set(key, value);
        }
    }
    if (const Value* mix = a.get("mix")) entry.set("mix", *mix);
    if (const Value* bypass = a.get("bypass")) entry.set("bypass", *bypass);
    if (const Value* ir = a.get("ir")) entry.set("ir", *ir);
    audio::EffectDesc e;
    if (!audio::effect_from_json(entry, e, error)) return CommandResult::fail(error);
    std::size_t place = created ? chain.size() : found;
    if (const Value* at = a.get("at"); at != nullptr) {
        if (!at->is_number() || at->as_double() < 0 || at->as_double() != std::floor(at->as_double())) return CommandResult::fail("at is a position in the chain from 0");
        place = static_cast<std::size_t>(at->as_double());
    }
    if (!created) chain.erase(chain.begin() + static_cast<std::ptrdiff_t>(found));
    place = std::min(place, chain.size());
    chain.insert(chain.begin() + static_cast<std::ptrdiff_t>(place), e);
    if (chain.size() > audio::kMaxChainEffects) return CommandResult::fail("a chain holds at most 8 effects");
    Object o;
    o.emplace_back("created", Value(created));
    o.emplace_back("effect", audio::effect_to_json(e));
    o.emplace_back("at", Value(static_cast<std::int64_t>(place)));
    return commit_bus(s, m, chain, Value(std::move(o)));
}

// Removes an effect from a bus's chain and the snapshots' parameters of it.
CommandResult effect_remove(Session& s, const CommandArgs& a) {
    MixerEdit m;
    std::string error;
    if (!open_mixer(s, a, "audio.effect.remove", m, error)) return CommandResult::fail(error);
    const std::string id = a.str("effect");
    std::vector<audio::EffectDesc> chain;
    if (!bus_chain(m, chain, error)) return CommandResult::fail(error);
    const std::size_t found = effect_at(chain, id);
    if (found == chain.size()) return CommandResult::fail("bus " + m.bus + " of " + m.path + " has no effect " + id);
    chain.erase(chain.begin() + static_cast<std::ptrdiff_t>(found));
    Array cleared;
    if (Value* snaps = m.doc.find("snapshots"); snaps != nullptr && snaps->type() == Type::Array)
        for (Value& sn : snaps->as_array())
            if (Value* bs = sn.find("buses"); bs != nullptr && bs->type() == Type::Array)
                for (Value& b : bs->as_array()) {
                    Value* fx = b.find("effects");
                    if (text_of(b, "bus") != m.bus || fx == nullptr || fx->type() != Type::Object || fx->find(id) == nullptr) continue;
                    fx->erase(id);
                    if (fx->as_object().empty()) b.erase("effects");
                    cleared.emplace_back(text_of(sn, "name"));
                }
    Object o;
    o.emplace_back("removed", Value(id));
    o.emplace_back("snapshots", Value(std::move(cleared)));
    return commit_bus(s, m, chain, Value(std::move(o)));
}

// Moves an effect to another place in its bus's chain.
CommandResult effect_move(Session& s, const CommandArgs& a) {
    MixerEdit m;
    std::string error;
    if (!open_mixer(s, a, "audio.effect.move", m, error)) return CommandResult::fail(error);
    const std::string id = a.str("effect");
    std::vector<audio::EffectDesc> chain;
    if (!bus_chain(m, chain, error)) return CommandResult::fail(error);
    const std::size_t found = effect_at(chain, id);
    if (found == chain.size()) return CommandResult::fail("bus " + m.bus + " of " + m.path + " has no effect " + id);
    std::uint64_t to = 0;
    if (!a.whole("to", found, 0, chain.size() - 1, to, error)) return CommandResult::fail(error);
    const audio::EffectDesc e = chain[found];
    chain.erase(chain.begin() + static_cast<std::ptrdiff_t>(found));
    chain.insert(chain.begin() + static_cast<std::ptrdiff_t>(to), e);
    Object o;
    o.emplace_back("moved", Value(id));
    o.emplace_back("to", Value(static_cast<std::int64_t>(to)));
    return commit_bus(s, m, chain, Value(std::move(o)));
}

// A live parameter of a running bus effect, ramped over seconds; the document stays as it is and no chain is built.
CommandResult effect_set(Session& s, const CommandArgs& a) {
    std::string error;
    if (!audio::ensure_started(error)) return CommandResult::fail("audio: " + error);
    audio::Engine& e = audio::engine();
    const std::string bus = a.str("bus", "master"), effect = a.str("effect"), param = a.str("param");
    if (effect.empty() || param.empty()) return CommandResult::fail("audio.effect.set needs effect and param");
    const audio::BusId b = e.find_bus(bus);
    if (b == 0xFFFFFFFFu) return CommandResult::fail("no bus " + bus);
    const Value* value = a.get("value");
    if (value == nullptr || !value->is_number() || !std::isfinite(value->as_double())) return CommandResult::fail("value is a finite number");
    const double seconds = a.num("seconds", 0);
    if (!std::isfinite(seconds) || seconds < 0) return CommandResult::fail("seconds is 0 or more");
    if (!e.set_effect(b, effect, param, static_cast<float>(value->as_double()), seconds)) return CommandResult::fail("bus " + bus + " has no effect " + effect + " with a parameter " + param);
    s.touch("audio");
    Object o;
    o.emplace_back("bus", Value(bus));
    o.emplace_back("effect", Value(effect));
    o.emplace_back("param", Value(param));
    o.emplace_back("value", Value(static_cast<double>(e.effect(b, effect, param))));
    o.emplace_back("seconds", Value(seconds));
    return CommandResult::success(Value(std::move(o)));
}

// A number of a snapshot's bus entry: absent keeps the entry's, else finite inside [low, high].
bool snapshot_number(const Value& from, Value& entry, std::string_view key, double low, double high, std::string& error) {
    const Value* v = from.find(key);
    if (v == nullptr) return true;
    if (!v->is_number() || !std::isfinite(v->as_double()) || v->as_double() < low || v->as_double() > high) {
        char range[64];
        std::snprintf(range, sizeof range, " %g to %g", low, high);
        error = std::string(key) + " is a number from" + range;
        return false;
    }
    entry.set(key, v->as_double());
    return true;
}

// Defines a snapshot or edits its bus entries, effect parameters included, keeping what the call leaves out; null removes a parameter.
CommandResult snapshot_define(Session& s, const CommandArgs& a) {
    const std::string name = a.str("name");
    if (name.empty()) return CommandResult::fail("audio.snapshot.define needs name (the snapshot)");
    MixerEdit m;
    m.path = a.str("path", kMixerDocument);
    std::string error;
    if (!project_path(s, "path", m.path, m.full, error) || !read_mixer(s, m.path, m.doc, error)) return CommandResult::fail(error);
    if (m.doc.find("snapshots") == nullptr || m.doc.find("snapshots")->type() != Type::Array) m.doc.set("snapshots", Value(Array{}));
    Array& snaps = m.doc.find("snapshots")->as_array();
    std::size_t at = snaps.size();
    for (std::size_t i = 0; i < snaps.size(); ++i) if (text_of(snaps[i], "name") == name) at = i;
    const bool created = at == snaps.size();
    Value snap = created ? Value(Object{{"name", Value(name)}, {"buses", Value(Array{})}}) : snaps[at];
    if (snap.find("buses") == nullptr || snap.find("buses")->type() != Type::Array) snap.set("buses", Value(Array{}));
    const Value* buses = a.get("buses");
    if (buses != nullptr && buses->type() != Type::Array) return CommandResult::fail("buses is a list of {bus, volume_db, lowpass_hz, highpass_hz, effects: {effect: {param: value}}}");
    Array& entries = snap.find("buses")->as_array();
    for (const Value& b : buses != nullptr ? buses->as_array() : Array{}) {
        const std::string bus = b.type() == Type::Object ? text_of(b, "bus") : std::string();
        if (bus.empty()) return CommandResult::fail("a snapshot's bus entry needs bus (a bus id)");
        const bool known = bus == "master" || std::any_of(m.buses().begin(), m.buses().end(), [&](const Value& d) { return text_of(d, "id") == bus; });
        if (!known) return CommandResult::fail("bus " + bus + " is neither master nor a bus of " + m.path);
        std::size_t k = entries.size();
        for (std::size_t i = 0; i < entries.size(); ++i) if (text_of(entries[i], "bus") == bus) k = i;
        Value entry = k < entries.size() ? entries[k] : Value(Object{{"bus", Value(bus)}, {"volume_db", Value(0.0)}, {"lowpass_hz", Value(0.0)}, {"highpass_hz", Value(0.0)}});
        if (!snapshot_number(b, entry, "volume_db", -80, 24, error) || !snapshot_number(b, entry, "lowpass_hz", 0, 96000, error) || !snapshot_number(b, entry, "highpass_hz", 0, 96000, error))
            return CommandResult::fail("snapshot " + name + " bus " + bus + ": " + error);
        if (const Value* fx = b.find("effects"); fx != nullptr) {
            if (fx->type() != Type::Object) return CommandResult::fail("snapshot " + name + " bus " + bus + ": effects map effect ids to {param: value}");
            Value kept = entry.find("effects") != nullptr && entry.find("effects")->type() == Type::Object ? *entry.find("effects") : Value(Object{});
            for (const auto& [effect, params] : fx->as_object()) {
                if (params.type() != Type::Object) return CommandResult::fail("snapshot " + name + " bus " + bus + ": effect " + effect + " maps parameter names to values");
                Value one = kept.find(effect) != nullptr && kept.find(effect)->type() == Type::Object ? *kept.find(effect) : Value(Object{});
                for (const auto& [param, value] : params.as_object()) {
                    if (value.type() == Type::Null) one.erase(param);
                    else one.set(param, value);
                }
                if (one.as_object().empty()) kept.erase(effect);
                else kept.set(effect, std::move(one));
            }
            if (kept.as_object().empty()) entry.erase("effects");
            else entry.set("effects", std::move(kept));
        }
        if (k < entries.size()) entries[k] = std::move(entry);
        else entries.push_back(std::move(entry));
    }
    if (created) snaps.push_back(snap);
    else snaps[at] = snap;
    if (!check_mixer(m, error)) return CommandResult::fail(m.path + ": " + error);
    if (!write_mixer(s, m.path, m.doc, error)) return CommandResult::fail(error);
    if (audio::engine().running()) {
        Object one;
        one.emplace_back("format", "jage-audio-mixer");
        one.emplace_back("version", 2);
        one.emplace_back("snapshots", Value(Array{snap}));
        if (!audio::engine().load_mixer(Value(std::move(one)), error)) return CommandResult::fail(m.path + " holds snapshot " + name + ", but the running engine did not take it: " + error);
    }
    s.touch("audio");
    Object o;
    o.emplace_back("path", Value(m.path));
    o.emplace_back("created", Value(created));
    o.emplace_back("snapshot", std::move(snap));
    return CommandResult::success(Value(std::move(o)));
}

// A path under the project's assets folder that names a chain document.
bool chain_path(std::string& path, const std::string& id, std::string& error) {
    if (path.empty()) {
        std::string stem = id;
        std::replace(stem.begin(), stem.end(), '/', '-');
        path = "assets/audio/" + stem + ".effectchain.json";
    }
    if (!path.starts_with("assets/") || path.find("..") != std::string::npos || path.find('\\') != std::string::npos) { error = "path is under the project's assets/ folder"; return false; }
    if (!path.ends_with(".effectchain.json")) { error = "an effect chain document's name ends in .effectchain.json"; return false; }
    return true;
}

// Writes a zone chain document under the project and defines it in a running engine; the asset id is the one AudioZone.chain takes.
CommandResult chain_save(Session& s, const CommandArgs& a) {
    const std::string id = a.str("id");
    if (id.empty()) return CommandResult::fail("audio.chain.save needs id (the chain's id)");
    const Value* effects = a.get("effects");
    if (effects == nullptr) return CommandResult::fail("audio.chain.save needs effects (a list of effect entries)");
    std::string path = a.str("path"), error;
    if (!chain_path(path, id, error)) return CommandResult::fail(error);
    Object doc;
    doc.emplace_back("format", Value("jage-audio-effects"));
    doc.emplace_back("version", Value(static_cast<std::int64_t>(1)));
    doc.emplace_back("id", Value(id));
    doc.emplace_back("effects", *effects);
    audio::EffectChainDesc chain;
    if (!audio::chain_from_json(Value(std::move(doc)), chain, error)) return CommandResult::fail(error);
    std::string full, was_text;
    std::optional<core::ContentHash> read_as;
    if (!project_path(s, "path", path, full, error) || !read_guarded_file(s, path, was_text, read_as, error)) return CommandResult::fail(error);
    Value was;
    core::json::ParseError pe;
    if (read_as.has_value() && (!core::json::parse(was_text, was, pe) || was.type() != Type::Object))
        return CommandResult::fail(path + " already exists and is not valid JSON: not written over");
    EditStep step(s, "Edit " + std::string(platform::file_name(path)), "effect chain " + path);
    if (!step.write(path, core::json::write(audio::chain_to_json(chain)), read_as, error)) return CommandResult::fail(error);
    step.follow([full, was = std::move(was), is = audio::chain_to_json(chain)](Session& at, bool redone) {
        audio::EffectChainDesc back;
        std::string ignored, text;
        Value now;
        core::json::ParseError broken;
        const bool stands = platform::read_text(full, text) && core::json::parse(text, now, broken);
        if (audio::engine().running() && audio::chain_from_json(stands ? now : redone ? is : was, back, ignored)) (void)audio::engine().define_chain(back);
        at.touch("audio");
    });
    if (!step.done(error)) return CommandResult::fail(error);
    std::uint32_t defined = 0;
    if (audio::engine().running()) defined = audio::engine().define_chain(chain);
    std::string asset;
    if (s.assets() != nullptr) {
        if (!take_in(s, {path.substr(7)}, error)) return CommandResult::fail(path + " is written, but the asset manifest was not");
        if (const auto r = s.assets()->find_path(path.substr(7)); r != nullptr) asset = r->id.str();
    }
    s.touch("audio");
    Object o;
    o.emplace_back("path", Value(path));
    o.emplace_back("asset", Value(asset));
    o.emplace_back("chain", audio::chain_to_json(chain));
    o.emplace_back("engine_chain", Value(static_cast<std::int64_t>(defined)));
    return CommandResult::success(Value(std::move(o)));
}

// An impulse response asset's facts, made as a convolution loads it: length, channels, lead and latency, decay per band, memory, partitions.
CommandResult ir_info(Session& s, const CommandArgs& a) {
    const std::string ir = a.str("ir");
    if (ir.empty()) return CommandResult::fail("audio.ir.info needs ir (an impulse response asset id or its path under assets/)");
    std::uint64_t asset = 0;
    std::string path;
    std::string role;
    if (const assets::AssetId parsed = assets::AssetId::parse(ir); parsed.valid()) asset = parsed.value;
    else path = ir.starts_with("assets/") ? ir.substr(7) : ir;
    if (path.find("..") != std::string::npos || path.starts_with("/")) return CommandResult::fail("ir names an asset under the project's assets/ folder");
    if (assets::Database* db = s.assets()) {
        const auto hold = s.asset_lock();
        const auto manifest = db->manifest_snapshot();
        const assets::ManifestEntry* me = manifest == nullptr ? nullptr : asset != 0 ? manifest->find(assets::AssetId{asset}) : manifest->find_path(path);
        if (me != nullptr) {
            asset = me->id.value;
            path = me->path;
            if (const Value* r = me->settings.find("role"); r != nullptr && r->type() == Type::String) role = r->as_string();
        }
    }
    const std::uint32_t rate = audio::engine().running() ? audio::engine().stats().rate : 48000;
    const std::shared_ptr<const audio::ImpulseResponse> response = audio::load_impulse_response(s.project_folder(), asset, path, rate);
    if (response == nullptr || response->spectra == nullptr) return CommandResult::fail(response != nullptr && !response->error.empty() ? response->error : "the impulse response does not load");
    Value v = audio::impulse_response_value(*response);
    v.set("asset", Value(asset != 0 ? assets::AssetId{asset}.str() : std::string()));
    v.set("path", Value(path));
    v.set("role", Value(role.empty() ? std::string("none") : role));
    v.set("rate", Value(static_cast<std::int64_t>(rate)));
    v.set("length_seconds", Value(rate > 0 ? static_cast<double>(response->frames) / rate : 0.0));
    return CommandResult::success(std::move(v));
}

constexpr CommandParam kEffectDefine[] = {{"bus", "string", "the bus id (master included)", true},
                                          {"effect", "string", "the effect's id in the bus's chain", true},
                                          {"type", "string", "eq, compressor, echo, distortion, chorus, phaser, reverb or convolution (a new effect needs it)", false},
                                          {"parameters", "object", "parameters by name (an eq's bands as \"bands\": [{type, hz, gain_db, q}])", false},
                                          {"mix", "number", "0 dry to 1 wet", false},
                                          {"bypass", "bool", "", false},
                                          {"ir", "string", "a convolution's impulse response: its asset id or its path under assets/", false},
                                          {"at", "number", "its place in the chain from 0 (default: a new effect at the end, an old one where it is)", false},
                                          {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kEffectRemove[] = {{"bus", "string", "the bus id", true}, {"effect", "string", "the effect's id", true},
                                          {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kEffectMove[] = {{"bus", "string", "the bus id", true}, {"effect", "string", "the effect's id", true}, {"to", "number", "its new place in the chain from 0", true},
                                        {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kEffectSet[] = {{"bus", "string", "the bus id (default master)", false}, {"effect", "string", "the effect's id", true},
                                       {"param", "string", "the parameter's name, mix and bypass included", true}, {"value", "number", "its target, clamped to its range", true},
                                       {"seconds", "number", "the ramp to the target (default 0: the next block)", false}};
constexpr CommandParam kSnapshotDefine[] = {{"name", "string", "the snapshot", true},
                                            {"buses", "array", "bus entries {bus, volume_db, lowpass_hz, highpass_hz, effects: {effect: {param: value or null}}}, merged into the snapshot's", false},
                                            {"path", "string", "the mixer document under the project (default assets/audio/main.mixer.json)", false}};
constexpr CommandParam kChainSave[] = {{"id", "string", "the chain's id, as a zone's chain names it", true},
                                       {"effects", "array", "the effect entries, at most 8", true},
                                       {"path", "string", "under assets/, ending in .effectchain.json (default assets/audio/<id>.effectchain.json)", false}};
constexpr CommandParam kIrInfo[] = {{"ir", "string", "an impulse response asset id or its path under assets/", true}};

}  // namespace

void link_audio_effect_commands() noexcept {}

}  // namespace jage::editor

using namespace jage::editor;
JAGE_EDITOR_COMMAND("audio.effect.define", "Define Audio Effect", "Audio", "", "adds an effect to a bus's chain in the project's mixer document or changes one, keeping what the call leaves out; a running engine swaps the chain", kEffectDefine, &effect_define, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.effect.remove", "Remove Audio Effect", "Audio", "", "removes an effect from a bus's chain and the snapshots' parameters of it; a running engine swaps the chain", kEffectRemove, &effect_remove, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.effect.move", "Move Audio Effect", "Audio", "", "moves an effect to another place in its bus's chain; a running engine swaps the chain", kEffectMove, &effect_move, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.effect.set", "Set Audio Effect", "Audio", "", "a live parameter of a running bus effect with a ramp time, as audio.bus.set sets a volume; no chain is built and the document stays", kEffectSet, &effect_set, false, false, true, None);
JAGE_EDITOR_COMMAND("audio.snapshot.define", "Define Audio Snapshot", "Audio", "", "writes a snapshot's bus entries, effect parameters included, keeping what the call leaves out; a running engine takes it", kSnapshotDefine, &snapshot_define, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.chain.save", "Save Effect Chain", "Audio", "", "writes a zone effect chain document under the project's assets and defines it in a running engine", kChainSave, &chain_save, true, false, true, None);
JAGE_EDITOR_COMMAND("audio.ir.info", "Impulse Response Info", "Audio", "", "an impulse response asset's length, channels, lead and latency, decay per band, memory, head and tail partitions and load time", kIrInfo, &ir_info, true, false, false, None);
