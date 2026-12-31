// Effect chains in the editor (manual 14, "Effect chains in the editor"): mixer document versions, the effect, snapshot and chain
// commands, live parameters without a swap, impulse response facts, the role filter, the music's commands and the commands' channel classes.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/audio/effect_chain.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/asset_drop.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/mcp.hpp"
#include "jage/editor/session.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace ed = jage::editor;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace sc = jage::scene;
namespace au = jage::audio;

namespace {

j::Value parse(const std::string& text) {
    j::Value v;
    j::ParseError e;
    (void)j::parse(text, v, e);
    return v;
}
j::Value obj(std::initializer_list<std::pair<const char*, j::Value>> fields) { j::Object o; for (const auto& [k, v] : fields) o.emplace_back(k, v); return j::Value(std::move(o)); }
j::Value read(const std::string& full) {
    std::string text;
    return p::read_text(full, text) ? parse(text) : j::Value();
}

void start_audio() {
    au::Engine& e = au::engine();
    if (e.running()) return;
    au::EngineDesc d;
    d.device = "offline";
    std::string error;
    JAGE_CHECK(e.start(d, error));
}
void frames(int n) { for (int i = 0; i < n; ++i) au::engine().frame(1.0 / 60); }

// half a second of stereo noise decaying by 60 dB, the impulse response of a small room
jage::assets::AudioClip decaying_noise() {
    jage::assets::AudioClip c;
    c.sample_rate = 48000;
    c.channels = 2;
    c.samples.resize(24000 * 2);
    std::uint32_t x = 12345;
    for (std::size_t f = 0; f < 24000; ++f)
        for (std::size_t ch = 0; ch < 2; ++ch) {
            x = x * 1664525u + 1013904223u;
            const float noise = static_cast<float>(x >> 8) / 8388608.0f - 1.0f;
            c.samples[f * 2 + ch] = 0.5f * noise * std::exp(-13.8f * static_cast<float>(f) / 24000.0f);
        }
    return c;
}

// A project with a tone (no role) and an impulse response (role impulse_response) on the offline device.
struct Project {
    jage::test::TempDir dir_owner;
    std::string dir;
    ed::Session s;
    static constexpr const char* kTone = "00000000000000a1";
    static constexpr const char* kResponse = "00000000000000b2";
    explicit Project(const char* tag) : dir_owner(tag, false), dir(dir_owner.path()) {
        start_audio();
        std::string error;
        JAGE_CHECK(sc::Project::create(dir, "Effects", error));
        jage::assets::AudioClip tone;
        tone.sample_rate = 48000;
        tone.channels = 1;
        tone.samples.resize(48000);
        for (std::size_t i = 0; i < tone.samples.size(); ++i) tone.samples[i] = 0.3f * std::sin(static_cast<float>(i) * 0.06f);
        JAGE_CHECK(p::write_file(p::join(dir, "assets/tone.wav"), jage::assets::encode_wav(tone)));
        (void)p::create_directories(p::join(dir, "assets/ir"));
        JAGE_CHECK(p::write_file(p::join(dir, "assets/ir/small-room.wav"), jage::assets::encode_wav(decaying_noise())));
        JAGE_CHECK(p::write_text(p::join(dir, "assets.manifest.json"),
                                 R"({"version": 1, "default_licence": "proprietary", "entries": [{"id": "00000000000000a1", "path": "tone.wav", "licence": "proprietary", "settings": {}},)"
                                 R"( {"id": "00000000000000b2", "path": "ir/small-room.wav", "licence": "proprietary", "settings": {"role": "impulse_response"}}]})"));
        JAGE_CHECK(s.open_project(dir, error));
        s.autosave_enabled = false;
    }
    ~Project() {
        au::engine().reset();
        s.close_project();
    }
    std::string mixer() const { return p::join(dir, std::string(ed::kMixerDocument)); }
    ed::CommandResult run(std::string_view command, j::Value args) {
        const ed::CommandResult r = s.run(command, std::move(args));
        if (!r.ok) std::printf("    %.*s: %s\n", static_cast<int>(command.size()), command.data(), r.error.c_str());
        return r;
    }
    // the ids of a bus's chain in the mixer document, in order
    std::vector<std::string> chain(const std::string& bus) {
        std::vector<std::string> out;
        const j::Value doc = read(mixer());
        const j::Value* buses = doc.find("buses");
        if (buses == nullptr) return out;
        for (const j::Value& b : buses->as_array())
            if (b.find("id") != nullptr && b.find("id")->as_string() == bus && b.find("effects") != nullptr)
                for (const j::Value& e : b.find("effects")->as_array()) out.push_back(e.find("id")->as_string());
        return out;
    }
};

}  // namespace

// A version 1 mixer document loads in read_mixer and in the engine; above 2 both refuse; audio.mixer.save writes version 2 and keeps
// what the engine does not hold.
JAGE_TEST(audio_environment, mixer_documents_of_version_1_load_and_version_2_round_trips_through_mixer_save) {
    // one of its own: a save refuses to write over a newer document it has seen
    { Project newer("editor-effects-mixer-newer");
      const std::string v3 = R"({"format": "jage-audio-mixer", "version": 3, "buses": []})";
      (void)p::create_directories(p::parent_path(newer.mixer()));
      JAGE_CHECK(p::write_text(newer.mixer(), v3));
      j::Value doc;
      std::string error;
      JAGE_CHECK(!ed::read_mixer(newer.mixer(), doc, error) && error.find("version 1 or 2") != std::string::npos);
      JAGE_CHECK(!au::engine().load_mixer(parse(v3), error)); }
    Project pr("editor-effects-mixer");
    const std::string v1 = R"({"format": "jage-audio-mixer", "version": 1, "buses": [{"id": "music", "parent": "master", "volume": 0.8, "ducks": []}], "exposed": {"MusicVolume": "music"}})";
    (void)p::create_directories(p::parent_path(pr.mixer()));
    JAGE_CHECK(p::write_text(pr.mixer(), v1));
    j::Value doc;
    std::string error;
    JAGE_CHECK(ed::read_mixer(pr.mixer(), doc, error) && doc.find("version")->as_double() == 1);
    JAGE_CHECK(au::engine().load_mixer(parse(v1), error) && au::engine().find_bus("music") != 0xFFFFFFFFu);
    JAGE_CHECK(pr.run("audio.effect.define", obj({{"bus", j::Value("music")}, {"effect", j::Value("comp")}, {"type", j::Value("compressor")}, {"parameters", obj({{"threshold_db", j::Value(-24.0)}})}})).ok);
    const j::Value defined = read(pr.mixer());
    JAGE_CHECK(defined.find("version")->as_double() == 2 && defined.find("exposed") != nullptr);
    JAGE_CHECK(pr.run("audio.mixer.save", obj({})).ok);
    const j::Value saved = read(pr.mixer());
    JAGE_CHECK(saved.find("version") != nullptr && saved.find("version")->as_double() == 2);
    JAGE_CHECK(saved.find("exposed") != nullptr && saved.find("exposed")->find("MusicVolume") != nullptr);
    JAGE_CHECK(saved.find("environment") != nullptr && saved.find("environment")->find("diffraction") != nullptr);
    JAGE_CHECK(pr.chain("music") == std::vector<std::string>{"comp"});
    JAGE_CHECK(ed::read_mixer(pr.mixer(), doc, error));
    for (const j::Value& b : doc.find("buses")->as_array()) {
        if (b.find("id")->as_string() != "music") continue;
        std::vector<au::EffectDesc> chain;
        JAGE_CHECK(b.find("effects") != nullptr && au::effects_from_json(*b.find("effects"), chain, error) && chain.size() == 1 && chain[0].values[0] == -24.0f);
    }
}

// audio.effect.define adds and changes effects, a running engine runs the chain, move and remove edit it, a refused edit leaves the file.
JAGE_TEST(audio_environment, effect_define_writes_the_chain_the_running_engine_runs_it_and_move_and_remove_edit_it) {
    Project pr("editor-effects-define");
    JAGE_CHECK(pr.run("audio.bus.define", obj({{"bus", j::Value("fx")}})).ok);
    const auto define = [&](const char* id, const char* type, j::Value extra) {
        j::Value args = obj({{"bus", j::Value("fx")}, {"effect", j::Value(id)}});
        if (type[0] != '\0') args.set("type", j::Value(type));
        if (extra.type() == j::Type::Object) for (const auto& [k, v] : extra.as_object()) args.set(k, v);
        return pr.run("audio.effect.define", std::move(args));
    };
    JAGE_CHECK(define("comp", "compressor", obj({{"parameters", obj({{"ratio", j::Value(6.0)}})}})).ok);
    JAGE_CHECK(define("echo", "echo", j::Value()).ok);
    JAGE_CHECK(define("tone", "eq", obj({{"at", j::Value(0.0)}, {"parameters", obj({{"bands", j::Value(2.0)}, {"b1_hz", j::Value(4000.0)}})}})).ok);
    JAGE_CHECK(pr.chain("fx") == (std::vector<std::string>{"tone", "comp", "echo"}));
    // a change keeps what the call leaves out
    JAGE_CHECK(define("comp", "", obj({{"mix", j::Value(0.5)}})).ok);
    std::string error;
    j::Value doc;
    JAGE_CHECK(ed::read_mixer(pr.mixer(), doc, error));
    for (const j::Value& b : doc.find("buses")->as_array())
        if (b.find("id")->as_string() == "fx") {
            std::vector<au::EffectDesc> chain;
            JAGE_CHECK(b.find("effects") != nullptr && au::effects_from_json(*b.find("effects"), chain, error) && chain.size() == 3);
            if (chain.size() != 3) continue;
            JAGE_CHECK(chain[1].values[1] == 6.0f && chain[1].mix == 0.5f);
            JAGE_CHECK(chain[0].values[32] == 2.0f && chain[0].values[5] == 4000.0f);
        }
    // the running engine runs the three effects, in order
    frames(6);
    std::vector<std::string> running;
    const std::vector<au::BusState> buses = au::engine().buses();
    for (const au::BusState& b : buses)
        if (b.id == "fx") for (const au::EffectLevel& l : b.effects) running.push_back(l.id);
    if (running.size() != 3) std::printf("    fx runs %zu effects\n", running.size());
    JAGE_CHECK(running == (std::vector<std::string>{"tone", "comp", "echo"}));
    JAGE_CHECK(pr.run("audio.effect.move", obj({{"bus", j::Value("fx")}, {"effect", j::Value("echo")}, {"to", j::Value(0.0)}})).ok);
    JAGE_CHECK(pr.chain("fx") == (std::vector<std::string>{"echo", "tone", "comp"}));
    JAGE_CHECK(pr.run("audio.effect.remove", obj({{"bus", j::Value("fx")}, {"effect", j::Value("tone")}})).ok);
    JAGE_CHECK(pr.chain("fx") == (std::vector<std::string>{"echo", "comp"}));
    // refused whole, the file as it was: an unknown type, a value out of range, a ninth effect
    std::string before;
    JAGE_CHECK(p::read_text(pr.mixer(), before));
    JAGE_CHECK(!pr.s.run("audio.effect.define", obj({{"bus", j::Value("fx")}, {"effect", j::Value("x")}, {"type", j::Value("flanger")}})).ok);
    JAGE_CHECK(!pr.s.run("audio.effect.define", obj({{"bus", j::Value("fx")}, {"effect", j::Value("comp")}, {"parameters", obj({{"ratio", j::Value(500.0)}})}})).ok);
    for (int i = 0; i < 6; ++i) JAGE_CHECK(define(("d" + std::to_string(i)).c_str(), "distortion", j::Value()).ok);
    std::string full;
    JAGE_CHECK(p::read_text(pr.mixer(), full));
    const ed::CommandResult ninth = pr.s.run("audio.effect.define", obj({{"bus", j::Value("fx")}, {"effect", j::Value("d6")}, {"type", j::Value("distortion")}}));
    std::string after;
    JAGE_CHECK(!ninth.ok && ninth.error.find("at most 8") != std::string::npos && p::read_text(pr.mixer(), after) && after == full);
    JAGE_CHECK(before != full);
}

// audio.effect.set moves a running effect's parameter without a structural swap; a value-only define neither; a structural edit swaps.
JAGE_TEST(audio_environment, effect_set_changes_the_live_value_without_a_chain_swap) {
    Project pr("editor-effects-set");
    JAGE_CHECK(pr.run("audio.bus.define", obj({{"bus", j::Value("live")}})).ok);
    JAGE_CHECK(pr.run("audio.effect.define", obj({{"bus", j::Value("live")}, {"effect", j::Value("comp")}, {"type", j::Value("compressor")}})).ok);
    frames(6);
    au::Engine& e = au::engine();
    const au::BusId bus = e.find_bus("live");
    const std::uint64_t swaps = e.chain_swaps();
    JAGE_CHECK(pr.run("audio.effect.set", obj({{"bus", j::Value("live")}, {"effect", j::Value("comp")}, {"param", j::Value("ratio")}, {"value", j::Value(8.0)}, {"seconds", j::Value(0.05)}})).ok);
    frames(6);
    std::printf("    ratio %.3f, swaps %llu before, %llu after\n", static_cast<double>(e.effect(bus, "comp", "ratio")), static_cast<unsigned long long>(swaps), static_cast<unsigned long long>(e.chain_swaps()));
    JAGE_CHECK(e.effect(bus, "comp", "ratio") == 8.0f && e.chain_swaps() == swaps);
    JAGE_CHECK(pr.run("audio.effect.define", obj({{"bus", j::Value("live")}, {"effect", j::Value("comp")}, {"parameters", obj({{"threshold_db", j::Value(-30.0)}})}})).ok);
    frames(6);
    JAGE_CHECK(e.effect(bus, "comp", "threshold_db") == -30.0f && e.chain_swaps() == swaps);
    JAGE_CHECK(!pr.s.run("audio.effect.set", obj({{"bus", j::Value("live")}, {"effect", j::Value("comp")}, {"param", j::Value("depth")}, {"value", j::Value(1.0)}})).ok);
    JAGE_CHECK(std::isnan(e.effect(bus, "nothing", "ratio")));
    JAGE_CHECK(pr.run("audio.effect.define", obj({{"bus", j::Value("live")}, {"effect", j::Value("echo")}, {"type", j::Value("echo")}})).ok);
    frames(6);
    JAGE_CHECK(e.chain_swaps() > swaps);
}

// audio.snapshot.define writes a snapshot's effect parameters and keeps what the call leaves out; null removes one; a wrong name is refused.
JAGE_TEST(audio_environment, snapshot_define_writes_effect_parameters_keeping_what_the_call_leaves_out) {
    Project pr("editor-effects-snapshot");
    JAGE_CHECK(pr.run("audio.bus.define", obj({{"bus", j::Value("sfx")}})).ok);
    JAGE_CHECK(pr.run("audio.effect.define", obj({{"bus", j::Value("sfx")}, {"effect", j::Value("comp")}, {"type", j::Value("compressor")}})).ok);
    const auto bus_entry = [&](j::Value effects, double volume) {
        j::Value b = obj({{"bus", j::Value("sfx")}, {"effects", std::move(effects)}});
        if (volume <= 0) b.set("volume_db", j::Value(volume));
        j::Array list;
        list.push_back(std::move(b));
        return obj({{"name", j::Value("Combat")}, {"buses", j::Value(std::move(list))}});
    };
    JAGE_CHECK(pr.run("audio.snapshot.define", bus_entry(obj({{"comp", obj({{"threshold_db", j::Value(-30.0)}})}}), -6)).ok);
    JAGE_CHECK(pr.run("audio.snapshot.define", bus_entry(obj({{"comp", obj({{"ratio", j::Value(10.0)}})}}), 1)).ok);
    const auto entry = [&]() {
        const j::Value doc = read(pr.mixer());
        const j::Value* snaps = doc.find("snapshots");
        if (snaps != nullptr)
            for (const j::Value& sn : snaps->as_array())
                if (sn.find("name")->as_string() == "Combat" && !sn.find("buses")->as_array().empty()) return sn.find("buses")->as_array()[0];
        return j::Value();
    };
    j::Value e = entry();
    JAGE_CHECK(e.find("volume_db") != nullptr && e.find("volume_db")->as_double() == -6);
    JAGE_CHECK(e.find("effects") != nullptr && e.find("effects")->find("comp") != nullptr);
    if (const j::Value* first = e.find("effects") != nullptr ? e.find("effects")->find("comp") : nullptr)
        JAGE_CHECK(first->find("threshold_db") != nullptr && first->find("threshold_db")->as_double() == -30 && first->find("ratio") != nullptr && first->find("ratio")->as_double() == 10);
    JAGE_CHECK(pr.run("audio.snapshot.define", bus_entry(obj({{"comp", obj({{"threshold_db", j::Value()}})}}), 1)).ok);
    e = entry();
    const j::Value* comp = e.find("effects") != nullptr ? e.find("effects")->find("comp") : nullptr;
    JAGE_CHECK(comp != nullptr && comp->find("threshold_db") == nullptr && comp->find("ratio") != nullptr);
    JAGE_CHECK(!pr.s.run("audio.snapshot.define", bus_entry(obj({{"echo", obj({{"feedback", j::Value(0.5)}})}}), 1)).ok);
    JAGE_CHECK(!pr.s.run("audio.snapshot.define", bus_entry(obj({{"comp", obj({{"ratio", j::Value(1000.0)}})}}), 1)).ok);
    JAGE_CHECK(au::engine().transition_to("Combat", 0));
}

// audio.chain.save writes a chain document chain_from_json reads, defines it in the running engine and gives the asset AudioZone.chain takes.
JAGE_TEST(audio_environment, chain_save_writes_a_document_the_engine_and_the_inspector_take) {
    Project pr("editor-effects-chain");
    const j::Value effects = parse(R"([{"id": "tone", "type": "eq", "bands": [{"type": "high_shelf", "hz": 4000, "gain_db": -6, "q": 0.7}]}, {"id": "verb", "type": "reverb", "decay": 2.5}])");
    const ed::CommandResult r = pr.run("audio.chain.save", obj({{"id", j::Value("env/metal-room")}, {"effects", effects}}));
    JAGE_CHECK(r.ok);
    if (!r.ok) return;
    JAGE_CHECK(r.value.find("path")->as_string() == "assets/audio/env-metal-room.effectchain.json");
    au::EffectChainDesc chain;
    std::string error;
    JAGE_CHECK(au::chain_from_json(read(p::join(pr.dir, "assets/audio/env-metal-room.effectchain.json")), chain, error));
    JAGE_CHECK(chain.id == "env/metal-room" && chain.effects.size() == 2 && chain.effects[1].values[0] == 2.5f);
    JAGE_CHECK(au::engine().find_chain("env/metal-room") != 0);
    const std::string asset = r.value.find("asset")->as_string();
    JAGE_CHECK(asset.size() == 16);
    JAGE_CHECK(ed::field_asset(pr.s, "audio/env-metal-room.effectchain.json", jage::core::fnv1a64("effect_chain")) == asset);
    JAGE_CHECK(!pr.s.run("audio.chain.save", obj({{"id", j::Value("x")}, {"effects", effects}, {"path", j::Value("../x.effectchain.json")}})).ok);
    JAGE_CHECK(!pr.s.run("audio.chain.save", obj({{"id", j::Value("x")}, {"effects", parse(R"([{"id": "a", "type": "wah"}])")}})).ok);
}

// audio.ir.info answers for the generated half second response; the role filter takes it and not the tone, and the role field writes it.
JAGE_TEST(audio_environment, ir_info_answers_for_an_impulse_response_and_the_role_filters_the_picker) {
    Project pr("editor-effects-ir");
    const ed::CommandResult by_id = pr.run("audio.ir.info", obj({{"ir", j::Value(Project::kResponse)}}));
    JAGE_CHECK(by_id.ok);
    if (by_id.ok) {
        std::printf("    %s\n", j::write_line(by_id.value).c_str());
        JAGE_CHECK(by_id.value.find("channels")->as_double() == 2 && std::fabs(by_id.value.find("frames")->as_double() - 24000) <= 480);
        JAGE_CHECK(by_id.value.find("head_partitions") != nullptr && by_id.value.find("head_partitions")->as_double() > 0 && by_id.value.find("bytes")->as_double() > 0);
        JAGE_CHECK(by_id.value.find("role")->as_string() == "impulse_response" && by_id.value.find("decay") != nullptr);
    }
    const ed::CommandResult by_path = pr.run("audio.ir.info", obj({{"ir", j::Value("ir/small-room.wav")}}));
    JAGE_CHECK(by_path.ok && by_path.value.find("asset")->as_string() == Project::kResponse);
    JAGE_CHECK(pr.run("asset.scan", obj({})).ok);
    const std::uint64_t tag = jage::core::fnv1a64("impulse_response");
    JAGE_CHECK(ed::field_asset(pr.s, "ir/small-room.wav", tag) == Project::kResponse);
    JAGE_CHECK(ed::field_asset(pr.s, "tone.wav", tag).empty());
    JAGE_CHECK(pr.run("asset.settings.set", obj({{"path", j::Value("ir/small-room.wav")}, {"field", j::Value("role")}, {"value", j::Value("none")}})).ok);
    JAGE_CHECK(ed::field_asset(pr.s, "ir/small-room.wav", tag).empty());
    JAGE_CHECK(pr.run("asset.settings.set", obj({{"path", j::Value("tone.wav")}, {"field", j::Value("role")}, {"value", j::Value("impulse_response")}})).ok);
    JAGE_CHECK(ed::field_asset(pr.s, "tone.wav", tag) == Project::kTone);
    JAGE_CHECK(!pr.s.run("asset.settings.set", obj({{"path", j::Value("tone.wav")}, {"field", j::Value("role")}, {"value", j::Value("music")}})).ok);
}

// audio.track.save writes a track; audio.music plays it from the documents alone, changes it on its bar, takes the change back, plays a stinger, ends it.
JAGE_TEST(audio_environment, music_commands_write_a_track_and_change_it_on_its_bar) {
    Project pr("editor-music");
    const auto track = [](const std::string& id, int first_bar) {
        return parse(R"({"id": ")" + id + R"(", "tempo": [{"bar": )" + std::to_string(first_bar) + R"(, "bpm": 240}], "stems": [{"id": "all", "clip": "00000000000000a1"}]})");
    };
    const auto text = [](const j::Value& v, const char* key) { const j::Value* x = v.find(key); return x != nullptr && x->type() == j::Type::String ? x->as_string() : std::string("-"); };
    const ed::CommandResult saved = pr.run("audio.track.save", obj({{"document", track("calm", 1)}}));
    JAGE_CHECK(saved.ok && text(saved.value, "path") == "assets/audio/calm.music.json" && pr.run("audio.track.save", obj({{"document", track("fight", 1)}})).ok);
    const j::Value doc = read(p::join(pr.dir, "assets/audio/calm.music.json"));
    JAGE_CHECK(text(doc, "format") == "jage-music-track" && doc.find("tempo")->as_array().size() == 1 && text(doc.find("stems")->as_array()[0], "clip") == Project::kTone);
    JAGE_CHECK(!pr.s.run("audio.track.save", obj({{"document", track("wrong", 2)}})).ok && !p::exists(p::join(pr.dir, "assets/audio/wrong.music.json")));
    const std::string fight = p::join(pr.dir, "assets/audio/fight.music.json");
    JAGE_CHECK(pr.run("edit.undo", obj({})).ok && !p::exists(fight) && pr.run("edit.redo", obj({})).ok && p::exists(fight));
    au::engine().reset();
    JAGE_CHECK(au::engine().find_track("calm") == 0 && pr.run("audio.music", obj({{"track", j::Value("calm")}})).ok);
    for (const jage::test::HangDeadline made; au::engine().music().state().bar == 0 && made.open();) { frames(1); p::sleep_ns(1'000'000); }  // its clip is made beside
    const ed::CommandResult now = pr.run("audio.music", obj({}));
    JAGE_CHECK(text(now.value, "track") == "calm" && now.value.find("bar")->as_double() == 1 && now.value.find("tracks")->as_array().size() == 2 && now.value.find("transition")->is_null());
    const auto change = [&] { return pr.run("audio.music", obj({{"track", j::Value("fight")}, {"sync", j::Value("bar")}, {"fade_in", j::Value(0.1)}})); };
    const ed::CommandResult asked = change();
    const j::Value* waits = asked.value.find("transition");
    JAGE_CHECK(waits != nullptr && !waits->is_null() && text(*waits, "to") == "fight" && waits->find("in")->as_double() > 0 && waits->find("in")->as_double() < 1.06 && text(asked.value, "track") == "calm");
    JAGE_CHECK(pr.run("audio.music", obj({{"cancel", j::Value(true)}})).value.find("transition")->is_null());
    frames(90);
    JAGE_CHECK(text(pr.run("audio.music", obj({})).value, "track") == "calm" && change().ok);
    frames(90);
    JAGE_CHECK(text(pr.run("audio.music", obj({{"stinger", j::Value("tone.wav")}})).value, "track") == "fight");
    JAGE_CHECK(!pr.s.run("audio.music", obj({{"track", j::Value("none")}})).ok && !pr.s.run("audio.music", obj({{"track", j::Value("calm")}, {"sync", j::Value("soon")}})).ok);
    JAGE_CHECK(pr.run("audio.music", obj({{"stop", j::Value(true)}, {"sync", j::Value("beat")}})).ok);
    frames(90);
    JAGE_CHECK(text(pr.run("audio.music", obj({})).value, "track").empty() && au::engine().music().active_stems() == 0);
    JAGE_CHECK(ed::channel_class("audio.music") == ed::ChannelClass::Open && ed::channel_class("audio.track.save") == ed::ChannelClass::Checked);
}

// Every command of the effect chains has its class on the debug channel: document writes Checked, live state and reads Open.
JAGE_TEST(audio_environment, every_effect_command_has_its_channel_class) {
    for (const char* checked : {"audio.effect.define", "audio.effect.remove", "audio.effect.move", "audio.snapshot.define", "audio.chain.save"})
        JAGE_CHECK(ed::channel_class(checked) == ed::ChannelClass::Checked);
    for (const char* open : {"audio.effect.set", "audio.ir.info"}) JAGE_CHECK(ed::channel_class(open) == ed::ChannelClass::Open);
}
