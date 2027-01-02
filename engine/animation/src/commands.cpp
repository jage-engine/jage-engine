// `jage anim`: the CLI twin of the animation tools (manual chapter 32, "CLI").
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "jage/animation/animator.hpp"
#include "jage/animation/avatar.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/clip.hpp"
#include "jage/animation/graph.hpp"
#include "jage/animation/hands.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/movement.hpp"
#include "jage/animation/posture.hpp"
#include "jage/animation/tools.hpp"
#include "jage/core/command.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/rng.hpp"
#include "jage/platform/file.hpp"
#include "jage/scene/project.hpp"
#include "internal.hpp"

namespace jage::animation {

namespace detail {
bool is_fbx_source(std::span<const std::uint8_t> bytes) noexcept {
    return (bytes.size() > 20 && std::memcmp(bytes.data(), "Kaydara FBX Binary", 18) == 0) || (bytes.size() > 6 && std::memcmp(bytes.data(), "; FBX", 5) == 0);
}
}  // namespace detail

bool bake_lipsync(const assets::AudioClip& voice, std::span<const std::string_view> names, ClipSource& out, std::string& error) {
    JAGE_PROFILE_ZONE("animation.lipsync", "animation");
    constexpr std::string_view defaults[] = {"OH", "AA", "EE", "SS"};
    if (names.empty()) names = defaults;
    if (names.size() != 4) { error = "expected four viseme names"; return false; }
    if (!voice.frames() || voice.sample_rate < 60 || voice.seconds() * 60 > 65533) { error = "invalid or too long voice line"; return false; }
    out = {};
    out.name = "Visemes";
    out.sample_rate = 60;
    out.duration = static_cast<float>(voice.seconds());
    out.settings.loop = false;
    for (std::size_t k = 0; k < names.size(); ++k) {
        if (names[k].empty() || std::find(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(k), names[k]) != names.begin() + static_cast<std::ptrdiff_t>(k)) {
            error = "viseme names must be distinct and nonempty";
            return false;
        }
        out.properties.emplace_back().path = ":BlendShapes." + std::string(names[k]);
    }
    const float rate = static_cast<float>(voice.sample_rate);
    const float cut[] = {2700 / (rate + 2700), 7500 / (rate + 7500), 20000 / (rate + 20000)};
    float low[3]{};
    for (std::size_t frame = 0; ; ++frame) {
        const auto first = frame * voice.sample_rate / 60;
        if (first >= voice.frames()) break;
        const auto end = std::min(voice.frames(), (frame + 1) * voice.sample_rate / 60);
        float energy[4]{};
        float power = 0;
        for (auto i = first; i < end; ++i) {
            float x = 0;
            for (std::size_t c = 0; c < voice.channels; ++c) x += voice.samples[i * voice.channels + c];
            x /= voice.channels;
            power += x * x;
            float previous = 0;
            for (int k = 0; k < 3; ++k) {
                low[k] += cut[k] * (x - low[k]);
                const float band = low[k] - previous;
                energy[k] += band * band;
                previous = low[k];
            }
            energy[3] += (x - previous) * (x - previous);
        }
        const float total = energy[0] + energy[1] + energy[2] + energy[3];
        const float level = std::clamp((std::sqrt(power / static_cast<float>(end - first)) - 0.008f) * 10, 0.0f, 1.0f);
        for (std::size_t k = 0; k < 4; ++k) out.properties[k].curve.keys.push_back({static_cast<float>(frame) / 60, level * energy[k] / std::max(total, 1e-12f), 0, 0, false});
    }
    // a jaw needs about a tenth of a second: every shape under a raised cosine of nine frames
    constexpr float window[] = {0.2f, 0.1809f, 0.1309f, 0.0691f, 0.0191f};
    std::vector<float> raw;
    for (auto& pc : out.properties) {
        auto& keys = pc.curve.keys;
        raw.clear();
        for (const CurveKey& key : keys) raw.push_back(key.value);
        for (std::size_t i = 0; i < keys.size(); ++i) {
            float sum = window[0] * raw[i];
            for (std::size_t d = 1; d < std::size(window); ++d) sum += window[d] * ((i >= d ? raw[i - d] : 0.0f) + (i + d < raw.size() ? raw[i + d] : 0.0f));
            keys[i].value = sum;
        }
        keys.push_back({out.duration, 0, 0, 0, false});
    }
    return true;
}

bool load_model_file(std::string_view path, assets::Model& m, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return false; }
    return assets::load_model_source(bytes, path, m, error);
}

namespace {
// The project whose assets folder holds the file and the path below it; false for a file outside every project.
bool project_asset_of(std::string_view path, std::string& project, std::string& asset) {
    const std::string full = platform::absolute_path(path);
    for (std::string at(platform::parent_path(full));;) {
        const std::string up(platform::parent_path(at));
        if (up.empty() || up == at) return false;
        if (platform::file_name(at) == "assets" && platform::exists(platform::join(up, "project.json"))) {
            project = up;
            asset = full.substr(at.size() + 1);
            return true;
        }
        at = up;
    }
}
// a model as its import makes it, the space every anim command reads: a project's with its settings, any other with the default ones, which with `travels` keep a loop's way
bool load_imported_model(std::string_view path, assets::Model& m, std::string& error, bool travels = false) {
    if (std::string project, asset; project_asset_of(path, project, asset)) return project_model_of(project, asset, m, error);
    if (!load_model_file(path, m, error)) return false;
    assets::ModelImportSettings settings;
    if (travels) for (const assets::ClipData& c : m.clips) {
        assets::TakeImportSettings take;
        take.take = c.name;
        take.settings.root_motion = true;
        settings.takes.push_back(std::move(take));
    }
    assets::apply_model_import_settings(m, settings);
    return true;
}
}  // namespace

bool load_json_file(std::string_view path, core::json::Value& v, std::string& error) {
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + std::string(path); return false; }
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe)) { error = std::string(path) + ": " + pe.message; return false; }
    return true;
}

// the clips of a model file or a .clip.json, compressed against the model's skeleton
bool clips_of(std::string_view path, std::vector<Clip>& out, Skeleton* rig, std::string& error) {
    if (path.ends_with(".json")) {
        core::json::Value v;
        ClipSource src;
        if (!load_json_file(path, v, error) || !clip_from_json(v, src, error)) return false;
        out.push_back(compress(src));
        return true;
    }
    if (std::string project, asset; project_asset_of(path, project, asset)) return project_clips_of(project, asset, out, rig, error);
    assets::Model m;
    if (!load_imported_model(path, m, error)) return false;
    return clips_of_model(m, out, rig, error);
}

bool clips_of_model(const assets::Model& m, std::vector<Clip>& out, Skeleton* rig, std::string& error) {
    Skeleton sk;
    std::vector<int> joints;
    const bool has_rig = skeleton_from_model(m, m.skins.empty() ? -1 : 0, sk, joints, error);
    for (std::size_t i = 0; i < m.clips.size(); ++i) {
        ClipSource src;
        if (!clip_from_model(m, i, src, error)) return false;
        out.push_back(compress(src, Compression{}, has_rig ? &sk : nullptr));
    }
    if (rig != nullptr && has_rig) *rig = sk;
    error.clear();
    return true;
}


core::json::Value clip_summary(const Clip& c) {
    core::json::Object o;
    o.emplace_back("name", core::json::Value(c.name));
    o.emplace_back("duration", core::json::Value(static_cast<double>(c.duration)));
    o.emplace_back("sample_rate", core::json::Value(static_cast<double>(c.sample_rate)));
    o.emplace_back("sample_rate_source", core::json::Value(sample_rate_source_name(c.sample_rate_source)));
    o.emplace_back("frames", core::json::Value(static_cast<std::int64_t>(c.frames)));
    o.emplace_back("bones", core::json::Value(static_cast<std::int64_t>(c.bones.size())));
    o.emplace_back("tracks", core::json::Value(static_cast<std::int64_t>(c.tracks.size())));
    o.emplace_back("source_keys", core::json::Value(static_cast<std::int64_t>(c.source_keys)));
    o.emplace_back("kept_keys", core::json::Value(static_cast<std::int64_t>(c.kept_keys())));
    o.emplace_back("bytes", core::json::Value(static_cast<std::int64_t>(c.bytes())));
    o.emplace_back("raw_bytes", core::json::Value(static_cast<std::int64_t>(c.source_keys) * 16));
    o.emplace_back("events", core::json::Value(static_cast<std::int64_t>(c.events.size())));
    o.emplace_back("root_bone", core::json::Value(c.root_bone));
    o.emplace_back("loop", core::json::Value(c.settings.loop));
    core::json::Array ev, mk, props;
    for (const ClipEvent& e : c.events) { core::json::Object x; x.emplace_back("time", core::json::Value(static_cast<double>(e.time))); x.emplace_back("name", core::json::Value(e.name)); ev.emplace_back(std::move(x)); }
    for (const ClipMarker& m : c.markers) { core::json::Object x; x.emplace_back("time", core::json::Value(static_cast<double>(m.time))); x.emplace_back("name", core::json::Value(m.name)); mk.emplace_back(std::move(x)); }
    for (const PropertyTrack& p : c.properties) props.emplace_back(p.path);
    o.emplace_back("event_list", core::json::Value(std::move(ev)));
    o.emplace_back("markers", core::json::Value(std::move(mk)));
    o.emplace_back("contacts", contacts_to_json(contacts_of(c.markers, c.duration, c.settings.loop)));
    o.emplace_back("properties", core::json::Value(std::move(props)));
    o.emplace_back("warp", assets::warp_windows_to_json(c.warp));
    core::json::Array curves;
    for (const auto mode : distance_modes) {
        std::string error;
        const auto curve = distance_curve(c, mode, error);
        core::json::Object row;
        row.emplace_back("mode", core::json::Value(std::string(mode)));
        if (!error.empty()) row.emplace_back("error", core::json::Value(error));
        else row.emplace_back("marker_seconds", core::json::Value(static_cast<double>(curve.marker)));
        core::json::Array samples;
        for (const auto& k : curve.keys)
            samples.emplace_back(core::json::Array{core::json::Value(static_cast<double>(k.seconds)), core::json::Value(static_cast<double>(k.metres))});
        row.emplace_back("samples", core::json::Value(std::move(samples)));
        curves.emplace_back(std::move(row));
    }
    o.emplace_back("distance_curves", core::json::Value(std::move(curves)));
    return core::json::Value(std::move(o));
}

namespace {

std::string_view option(std::span<const std::string_view> args, std::string_view name, std::string_view fallback = {}) {
    for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == name) return args[i + 1];
    return fallback;
}
bool has_flag(std::span<const std::string_view> args, std::string_view name) { return std::find(args.begin(), args.end(), name) != args.end(); }

int cmd_clip(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim clip <model|clip.json> [--clip <name>] [--json]\n"); return 2; }
    std::vector<Clip> clips;
    std::string error;
    if (!clips_of(a[0], clips, nullptr, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const std::string_view only = option(a, "--clip");
    core::json::Array rows;
    for (const Clip& c : clips) {
        if (!only.empty() && c.name != only) continue;
        rows.emplace_back(clip_summary(c));
    }
    if (has_flag(a, "--json")) { std::printf("%s\n", core::json::write(core::json::Value(std::move(rows))).c_str()); return 0; }
    for (const core::json::Value& r : rows)
        std::printf("clip %s: %.3f s, %.6g Hz (%s), %lld frames, %lld bones, %lld of %lld keys kept, %lld bytes (raw %lld), %lld events, root %s\n", r.find("name")->as_string().c_str(), r.find("duration")->as_double(),
                    r.find("sample_rate")->as_double(), r.find("sample_rate_source")->as_string().c_str(),
                    static_cast<long long>(r.find("frames")->as_int()), static_cast<long long>(r.find("bones")->as_int()), static_cast<long long>(r.find("kept_keys")->as_int()), static_cast<long long>(r.find("source_keys")->as_int()),
                    static_cast<long long>(r.find("bytes")->as_int()), static_cast<long long>(r.find("raw_bytes")->as_int()), static_cast<long long>(r.find("events")->as_int()), r.find("root_bone")->as_string().c_str());
    for (const core::json::Value& r : rows) for (const core::json::Value& w : r.find("warp")->as_array()) {
        const core::json::Array& lo = w.find("min_scale")->as_array();
        const core::json::Array& hi = w.find("max_scale")->as_array();
        std::printf("  warp %s %.3f-%.3f s: scale x %g-%g y %g-%g z %g-%g, offset %g m, turn %g deg%s%s\n", w.find("target")->as_string().c_str(), w.find("start")->as_double(), w.find("end")->as_double(),
                    lo[0].as_double(), hi[0].as_double(), lo[1].as_double(), hi[1].as_double(), lo[2].as_double(), hi[2].as_double(), w.find("max_offset")->as_double(), w.find("max_turn")->as_double(),
                    w.find("pin") != nullptr ? ", pin " : "", w.find("pin") != nullptr ? w.find("pin")->as_string().c_str() : "");
    }
    return 0;
}

core::json::Value rig_json(const RigCheck& c) {
    core::json::Array problems;
    for (const std::string& p : c.problems) problems.emplace_back(p);
    return core::json::Value(core::json::Object{{"ok", core::json::Value(c.ok)}, {"slots", core::json::Value(static_cast<std::int64_t>(c.slots))}, {"line", core::json::Value(c.line)}, {"problems", core::json::Value(std::move(problems))}});
}

int cmd_avatar(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim avatar <model> [--profile humanoid] [--keep <old.avatar.json>] [--out <file.avatar.json>] [--json]\n"); return 2; }
    assets::Model m;
    std::string error;
    if (!load_imported_model(a[0], m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    const Profile* profile = builtin_profile(option(a, "--profile", "humanoid"));
    if (profile == nullptr) { std::printf("unknown profile %s\n", std::string(option(a, "--profile")).c_str()); return 2; }
    const bool json = has_flag(a, "--json");
    Skeleton rig;
    std::vector<int> joints;
    if (!skeleton_from_model(m, m.skins.empty() ? -1 : 0, rig, joints, error)) {
        const RigCheck check = check_model_rig(m, *profile);
        // no rig to map: the check's answer is still the answer under --json
        if (!json) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("%s\n", core::json::write(core::json::Value(core::json::Object{{"model", core::json::Value(std::string(platform::file_name(a[0])))}, {"profile", core::json::Value(profile->name)}, {"bones", core::json::Value(0)}, {"rig", rig_json(check)}})).c_str());
        return 0;
    }
    Avatar keep;
    const bool has_keep = !option(a, "--keep").empty();
    if (has_keep) { core::json::Value v; if (!load_json_file(option(a, "--keep"), v, error) || !avatar_from_json(v, keep, error)) { std::printf("%s\n", error.c_str()); return 1; } }
    const RigCheck check = check_rig(rig, *profile, has_keep ? &keep : nullptr);
    Avatar av = auto_map(rig, *profile, has_keep ? &keep : nullptr);
    av.name = std::string(platform::file_name(a[0]));
    measure_skin(skin_of_model(m, rig), av);
    if (const std::string_view out = option(a, "--out"); !out.empty() && !platform::write_text(out, core::json::write(avatar_to_json(av)))) { std::printf("cannot write %s\n", std::string(out).c_str()); return 1; }
    if (json) {
        core::json::Array map, issues;
        for (const SlotBinding& b : av.map) map.emplace_back(core::json::Object{{"slot", core::json::Value(b.slot)}, {"bone", core::json::Value(b.bone)}, {"locked", core::json::Value(b.locked)}});
        core::json::Array twists;
        for (const TwistBinding& t : av.twists)
            twists.emplace_back(core::json::Object{{"bone", core::json::Value(t.bone)}, {"slot", core::json::Value(t.slot)}, {"child", core::json::Value(static_cast<double>(t.child))}, {"undo", core::json::Value(static_cast<double>(t.undo))}, {"locked", core::json::Value(t.locked)}});
        core::json::Array skins;
        for (const SkinPlace& s : av.skin)
            skins.emplace_back(core::json::Object{{"place", core::json::Value(s.place)}, {"left", core::json::Value(static_cast<double>(s.left))}, {"right", core::json::Value(static_cast<double>(s.right))}, {"bone", core::json::Value(s.bone)}});
        for (const std::string& i : av.issues) issues.emplace_back(i);
        std::printf("%s\n", core::json::write(core::json::Value(core::json::Object{{"model", core::json::Value(av.name)}, {"profile", core::json::Value(profile->name)}, {"bones", core::json::Value(static_cast<std::int64_t>(av.skeleton.size()))},
            {"height", core::json::Value(static_cast<double>(av.height))}, {"map", core::json::Value(std::move(map))}, {"twist", core::json::Value(std::move(twists))}, {"skin", core::json::Value(std::move(skins))}, {"issues", core::json::Value(std::move(issues))}, {"rig", rig_json(check)}})).c_str());
        return 0;
    }
    for (const SlotBinding& b : av.map) std::printf("  %-26s %s%s\n", b.slot.c_str(), b.bone.c_str(), b.locked ? " (locked)" : "");
    for (const TwistBinding& t : av.twists) std::printf("  twist %-20s on %-14s child %.3f undo %.3f%s\n", t.bone.c_str(), t.slot.c_str(), static_cast<double>(t.child), static_cast<double>(t.undo), t.locked ? " (locked)" : "");
    for (const SkinPlace& s : av.skin) std::printf("  skin %-20s left %.3f right %.3f m%s%s\n", s.place.c_str(), static_cast<double>(s.left), static_cast<double>(s.right), s.bone.empty() ? "" : " on ", s.bone.c_str());
    for (const std::string& i : av.issues) std::printf("  issue: %s\n", i.c_str());
    std::printf("avatar %s: %zu bones, %zu of %zu slots mapped, height %.3f m\n", av.name.c_str(), av.skeleton.size(), av.map.size(), profile->slots.size(), static_cast<double>(av.height));
    std::printf("%s\n", check.line.c_str());
    return av.issues.empty() && check.ok ? 0 : 3;
}

int cmd_rig(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim rig <model>\n"); return 2; }
    assets::Model m;
    std::string error;
    if (!load_imported_model(a[0], m, error)) { std::printf("%s\n", error.c_str()); return 1; }
    Skeleton rig;
    std::vector<int> joints;
    if (!skeleton_from_model(m, m.skins.empty() ? -1 : 0, rig, joints, error)) { std::printf("%s\n", error.c_str()); return 1; }
    Pose model;
    rig.to_model(rig.rest, model);
    for (std::size_t i = 0; i < rig.size(); ++i) {
        const Bone& b = rig.rest[i];
        std::printf("%3zu %-24s parent %3d  t %.4f %.4f %.4f  r %.4f %.4f %.4f %.4f  s %.3f  model t %.4f %.4f %.4f\n", i, rig.names[i].c_str(), rig.parents[i], static_cast<double>(b.t.x), static_cast<double>(b.t.y), static_cast<double>(b.t.z),
                    static_cast<double>(b.r.x), static_cast<double>(b.r.y), static_cast<double>(b.r.z), static_cast<double>(b.r.w), static_cast<double>(b.s.x), static_cast<double>(model[i].t.x), static_cast<double>(model[i].t.y), static_cast<double>(model[i].t.z));
    }
    return 0;
}

// a rig's avatar: an .avatar.json as written, or a model's rig through the mapper with a profile
bool avatar_for(std::string_view path, std::string_view profile_name, Avatar& out, std::string& error) {
    if (path.ends_with(".avatar.json")) {
        core::json::Value v;
        return load_json_file(path, v, error) && avatar_from_json(v, out, error);
    }
    assets::Model m;
    if (!load_imported_model(path, m, error)) return false;
    Skeleton rig;
    std::vector<int> joints;
    if (!skeleton_from_model(m, m.skins.empty() ? -1 : 0, rig, joints, error)) return false;
    const Profile* profile = builtin_profile(profile_name);
    if (profile == nullptr) { error = "unknown profile " + std::string(profile_name); return false; }
    out = auto_map(rig, *profile);
    return true;
}

// three numbers with commas between them
bool read_vector(std::string_view text, Vec3& out) {
    float v[3] = {0, 0, 0};
    for (int i = 0; i < 3; ++i) {
        const std::size_t comma = text.find(',');
        if ((comma == std::string_view::npos) != (i == 2)) return false;
        const std::string part(text.substr(0, comma));
        char* end = nullptr;
        v[i] = std::strtof(part.c_str(), &end);
        if (part.empty() || end != part.c_str() + part.size() || !std::isfinite(v[i])) return false;
        if (i < 2) text.remove_prefix(comma + 1);
    }
    out = {v[0], v[1], v[2]};
    return true;
}
bool read_number(std::string_view text, float& out) {
    const std::string part(text);
    char* end = nullptr;
    out = std::strtof(part.c_str(), &end);
    return !part.empty() && end == part.c_str() + part.size() && std::isfinite(out);
}

void print_check(const char* what, const ClipCheck& c) {
    std::printf("  %-7s feet slip %.2f mm, %.2f mm into and %.2f mm above the floor, hands %.2f mm off their grip", what, static_cast<double>(c.slip) * 1000, static_cast<double>(c.below) * 1000, static_cast<double>(c.above) * 1000, static_cast<double>(c.off) * 1000);
    if (!c.turn_slot.empty()) std::printf(", %s turns %.2f times as fast as in the source", c.turn_slot.c_str(), static_cast<double>(c.turn));
    std::printf("\n");
    for (const FootCheck& f : c.feet)
        std::printf("    foot.%s lowest ankle %.2f mm, %sball %.2f mm above floor\n", f.limb.c_str(), static_cast<double>(f.ankle_low) * 1000, f.mapped_ball ? "" : "estimated ", static_cast<double>(f.ball_low) * 1000);
}
void print_contacts(const ClipCheck& c) {
    for (const ContactCheck& r : c.contacts) std::printf("  %-22s %.3f to %.3f s  slip %.2f mm  height %.2f to %.2f mm\n", contact_name(r.contact).c_str(), static_cast<double>(r.contact.from), static_cast<double>(r.contact.to), static_cast<double>(r.slip) * 1000, static_cast<double>(r.low) * 1000, static_cast<double>(r.high) * 1000);
    for (const JointCheck& j : c.joints) if (j.turn > 1) std::printf("  %-22s fastest %.0f degrees a second at %.2f s%s\n", j.slot.c_str(), static_cast<double>(j.turn), static_cast<double>(j.at), j.source > 0 ? (", " + std::to_string(static_cast<int>(j.source + 0.5f)) + " in the source").c_str() : "");
}

// writes --out and answers 0, or 1 when it cannot or, under --strict, when the solve left something out
int written(std::span<const std::string_view> a, const ClipSource& out, const SolveReport& r, std::string& error) {
    if (const std::string_view file = option(a, "--out"); !file.empty() && !platform::write_text(file, core::json::write(clip_to_json(out)))) { error = "cannot write " + std::string(file); return 1; }
    return !r.met() && has_flag(a, "--strict") ? 1 : 0;
}
void print_report(const SolveReport& r) {
    print_check("before", r.before);
    print_check("after", r.after);
    for (const SolveRemark& m : r.remarks) std::printf("  not kept: %s\n", m.text.c_str());
}

bool solve_settings(std::span<const std::string_view> a, const std::vector<Contact>& contacts, SolveSettings& out, std::string& error) {
    const std::string_view places = option(a, "--places", "moved");
    if (places != "moved" && places != "kept") { error = "--places is moved or kept"; return false; }
    out.places = places == "kept" ? Places::Kept : Places::Moved;
    if (const std::string_view end = option(a, "--end"); !end.empty() && !read_vector(end, out.end)) { error = "--end takes x,y,z in metres"; return false; }
    if (const std::string_view turn = option(a, "--end-turn"); !turn.empty() && !read_number(turn, out.end_turn)) { error = "--end-turn takes degrees"; return false; }
    for (std::size_t i = 0; i + 1 < a.size(); ++i) {
        if (a[i] != "--move") continue;
        const std::string_view m = a[i + 1];
        const std::size_t at = m.find(':'), is = m.find('=');
        float time = 0;
        Vec3 by;
        if (at == std::string_view::npos || is == std::string_view::npos || is < at || !read_number(m.substr(at + 1, is - at - 1), time) || !read_vector(m.substr(is + 1), by)) { error = "--move takes <foot.L|foot.R|hand.L|hand.R>:<seconds>=<x,y,z>"; return false; }
        const std::vector<std::size_t> found = contacts_named(contacts, m.substr(0, at), time);
        if (found.empty()) { error = "no contact of " + std::string(m.substr(0, at)) + " at that time"; return false; }
        for (const std::size_t c : found) out.moves.push_back(ContactMove{c, by});
    }
    return true;
}

// the takes a command works on: a project's as its import makes them, those of any other model with their root motion
bool takes_of(std::string_view path, assets::Model& model, std::vector<Clip>& out, Skeleton& rig, std::string& error) {
    if (path.ends_with(".json")) return clips_of(path, out, &rig, error);
    if (!load_imported_model(path, model, error, true)) return false;
    std::string project, asset;
    return project_asset_of(path, project, asset) ? project_clips_of(project, asset, out, &rig, error) : clips_of_model(model, out, &rig, error);
}

// the takes of a model or a clip document that --clip names, one of them
struct Carried { Clip clip; Avatar source, target; ClipSource out; SolveReport report; std::string decided; };
int do_retarget(std::span<const std::string_view> a, Carried& c, std::string& error) {
    SolveSettings settings;
    const std::string_view contacts = option(a, "--contacts", "solve");
    if (contacts != "solve" && contacts != "off") { error = "--contacts is solve or off"; return 2; }
    if (!solve_settings(a, {}, settings, error)) return 2;
    settings.solve = contacts == "solve";
    std::vector<Clip> clips;
    Skeleton srig;
    assets::Model model;
    if (!takes_of(a[0], model, clips, srig, error)) return 1;
    const std::string_view profile = option(a, "--profile", "humanoid"), source_avatar = option(a, "--source-avatar"), name = option(a, "--clip");
    if (!avatar_for(source_avatar.empty() ? a[0] : source_avatar, option(a, "--source-profile", profile), c.source, error) || !avatar_for(a[1], option(a, "--target-profile", profile), c.target, error)) return 1;
    for (std::size_t i = 0; i < clips.size(); ++i) {
        if (!name.empty() && clips[i].name != name) continue;
        if (i < model.clips.size()) c.decided = model.clips[i].decision.reason;
        c.clip = std::move(clips[i]);
        c.out = carry_clip(c.clip, c.source, c.target, settings, c.report);
        return written(a, c.out, c.report, error);
    }
    error = "no clip " + std::string(name) + " in " + std::string(a[0]);
    return 1;
}
int cmd_retarget(std::span<const std::string_view> a) {
    if (a.size() < 3) { std::printf("usage: jage anim retarget <source model> <target model or .avatar.json> --clip <name> [--contacts solve|off] [--places moved|kept] [--strict] [--profile humanoid] [--source-profile <p>] [--source-avatar <file>] [--target-profile <p>] [--out <file.clip.json>] [--json]\n"); return 2; }
    Carried c;
    std::string error;
    const int code = do_retarget(a, c, error);
    if (!error.empty()) { std::printf("%s\n", error.c_str()); return code; }
    if (has_flag(a, "--json")) { std::printf("%s\n", core::json::write(report_to_json(c.report)).c_str()); return code; }
    const Retarget r = make_retarget(c.source, c.target);
    for (const std::string& issue : r.issues) std::printf("  issue: %s\n", issue.c_str());
    if (!c.decided.empty()) std::printf("  %s\n", c.decided.c_str());
    std::printf("retargeted %s: %zu bones onto %zu, scale %.3f\n", c.clip.name.c_str(), c.clip.bones.size(), c.out.bones.size(), static_cast<double>(r.scale));
    if (option(a, "--contacts", "solve") == "off") print_check("clip", c.report.after); else print_report(c.report);
    return code;
}

// a clip and the avatar of the rig it is for: the model's own, or the file named second
bool clip_and_avatar(std::span<const std::string_view> a, Clip& clip, Avatar& avatar, std::string& error) {
    std::vector<Clip> clips;
    Skeleton rig;
    assets::Model model;
    const bool document = a[0].ends_with(".json");
    if (!takes_of(a[0], model, clips, rig, error)) return false;
    const bool named = a.size() > 1 && !a[1].starts_with("--");
    if (document && !named) { error = "a clip document needs its rig: name the model or the .avatar.json after it"; return false; }
    if (!avatar_for(named ? a[1] : a[0], option(a, "--profile", "humanoid"), avatar, error)) return false;
    const std::string_view name = option(a, "--clip");
    for (Clip& c : clips) if (name.empty() || c.name == name) { clip = std::move(c); return true; }
    error = "no clip " + std::string(name) + " in " + std::string(a[0]);
    return false;
}

int do_check(std::span<const std::string_view> a, Clip& clip, ClipCheck& out, std::string& error) {
    Clip from;
    Avatar avatar, source;
    if (!clip_and_avatar(a, clip, avatar, error)) return 1;
    ClipSide against;
    if (const std::string_view model = option(a, "--source"); !model.empty()) {
        const std::string_view args[] = {model, option(a, "--source-avatar", model), "--clip", option(a, "--source-clip", clip.name), "--profile", option(a, "--source-profile", option(a, "--profile", "humanoid"))};
        if (!clip_and_avatar(args, from, source, error)) return 1;
        against = {&from, &source};
    }
    out = check_clip({&clip, &avatar}, clip_contacts(clip, avatar), against);
    return 0;
}
int cmd_check(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim check <model|clip.json> [<model or .avatar.json of its rig>] [--clip <name>] [--profile humanoid] [--source <model> --source-clip <name> [--source-avatar <file>] [--source-profile <p>]] [--json]\n"); return 2; }
    Clip clip;
    ClipCheck c;
    std::string error;
    if (const int code = do_check(a, clip, c, error); code != 0) { std::printf("%s\n", error.c_str()); return code; }
    if (has_flag(a, "--json")) { std::printf("%s\n", core::json::write(check_to_json(c)).c_str()); return 0; }
    std::printf("%s: %.3f s, %u frames, %zu bytes\n", clip.name.c_str(), static_cast<double>(clip.duration), clip.frames, clip.bytes());
    print_check("clip", c);
    print_contacts(c);
    return 0;
}

int do_solve(std::span<const std::string_view> a, Clip& clip, SolveReport& report, std::string& error) {
    Avatar avatar;
    if (!clip_and_avatar(a, clip, avatar, error)) return 1;
    SolveSettings settings;
    if (!solve_settings(a, clip_contacts(clip, avatar), settings, error)) return 2;
    const ClipSource out = solve_clip(clip, avatar, settings, report);
    return written(a, out, report, error);
}
int cmd_solve(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim solve <model|clip.json> [<model or .avatar.json of its rig>] [--clip <name>] [--profile humanoid] [--move <foot.L|foot.R|hand.L|hand.R>:<seconds>=<x,y,z>]... [--end <x,y,z>] [--end-turn <degrees>] [--strict] [--out <file.clip.json>] [--json]\n"); return 2; }
    Clip clip;
    SolveReport report;
    std::string error;
    const int code = do_solve(a, clip, report, error);
    if (!error.empty()) { std::printf("%s\n", error.c_str()); return code; }
    if (has_flag(a, "--json")) { std::printf("%s\n", core::json::write(report_to_json(report)).c_str()); return code; }
    std::printf("solved %s: %zu contacts, %.0f samples a second\n", clip.name.c_str(), report.after.contacts.size(), static_cast<double>(report.rate));
    print_report(report);
    return code;
}

// `jage anim hands`: a hand library's catalog, and its takes retargeted onto a rig as clip documents
int cmd_hands(std::span<const std::string_view> a) {
    const char* usage = "usage: jage anim hands catalog <library folder> [--take <id>] [--group <group>] [--json] | hands import <library folder> <target model or .avatar.json> --out <folder> [--take <id,...>] [--side l|r|both] [--wrist] [--prop <entity>] [--project <folder>]\n";
    if (a.size() < 2 || (a[0] != "catalog" && a[0] != "import")) { std::fputs(usage, stdout); return 2; }
    std::string error;
    if (a[0] == "catalog") {
        HandLibrary library;
        assets::Model bank;
        if (!load_hand_library(a[1], library, bank, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string_view take = option(a, "--take"), group = option(a, "--group");
        if (!take.empty() && library.find(take) == nullptr) { std::printf("the library has no take %s\n", std::string(take).c_str()); return 1; }
        core::json::Array rows;
        for (const HandTake& t : library.takes) {
            if ((!take.empty() && t.id != take) || (!group.empty() && t.group != group)) continue;
            if (!has_flag(a, "--json")) std::printf("%-12s %-12s %4u frames %s%s%s\n", t.id.c_str(), t.group.c_str(), t.frames, t.loop ? "loop " : "", t.prop ? "prop " : "", t.label.c_str());
            rows.emplace_back(hand_take_to_json(t, !take.empty()));
        }
        if (has_flag(a, "--json")) {
            core::json::Object o;
            o.emplace_back("rate", core::json::Value(static_cast<double>(library.rate)));
            o.emplace_back("takes", core::json::Value(std::move(rows)));
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        }
        return 0;
    }
    if (a.size() < 3 || option(a, "--out").empty()) { std::fputs(usage, stdout); return 2; }
    Avatar avatar;
    if (!avatar_for(a[2], "humanoid", avatar, error)) { std::printf("%s\n", error.c_str()); return 1; }
    HandImport req;
    req.library = std::string(a[1]);
    req.out_folder = std::string(option(a, "--out"));
    req.avatar = &avatar;
    req.target = avatar.skeleton;
    req.wrist = has_flag(a, "--wrist");
    req.prop = std::string(option(a, "--prop"));
    const std::string_view side = option(a, "--side", "both");
    if (side != "l" && side != "r" && side != "both") { std::printf("--side is l, r or both\n"); return 2; }
    req.left = side != "r";
    req.right = side != "l";
    for (std::string_view takes = option(a, "--take"); !takes.empty();) {
        const std::size_t comma = takes.find(',');
        if (const std::string_view id = takes.substr(0, comma); !id.empty()) req.takes.emplace_back(id);
        takes = comma == std::string_view::npos ? std::string_view() : takes.substr(comma + 1);
    }
    // the project whose build.loose lists the notice: --project, else the nearest folder above --out with a project.json
    const std::string out_abs = platform::absolute_path(req.out_folder);
    std::string project = option(a, "--project").empty() ? std::string() : platform::absolute_path(option(a, "--project"));
    for (std::string at(platform::parent_path(out_abs)); project.empty() && !at.empty();) {
        if (platform::exists(platform::join(at, "project.json"))) project = at;
        const std::string up(platform::parent_path(at));
        if (up == at) break;
        at = up;
    }
    if (!project.empty() && !out_abs.starts_with(project + "/")) { std::printf("--out %s is not below the project %s\n", req.out_folder.c_str(), project.c_str()); return 2; }
    HandImportResult r;
    if (!import_hand_library(req, r, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("imported %zu clips into %s, hands %s and %s, notice %s\n", r.clips, req.out_folder.c_str(), r.hands[0].c_str(), r.hands[1].c_str(), r.notice.c_str());
    if (project.empty()) std::printf("  no project.json above %s: a game ships the notice only when its project.json build.loose lists it\n", req.out_folder.c_str());
    else {
        scene::Project pr;
        const std::string entry = out_abs.substr(project.size() + 1) + "/" + r.notice;
        if (!pr.open(project, error)) { std::printf("%s\n", error.c_str()); return 1; }
        if (list_loose_file(pr.settings(), entry) && !pr.save(error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("  build.loose of %s lists %s\n", project.c_str(), entry.c_str());
    }
    for (const std::string& m : r.missing) std::printf("  missing: %s\n", m.c_str());
    std::printf("  bank %s\n  target %s\n", r.bank_rig.c_str(), r.target_rig.c_str());
    return 0;
}

int cmd_graph(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim graph <file.animgraph.json>\n"); return 2; }
    core::json::Value v;
    std::string error;
    if (!load_json_file(a[0], v, error)) { std::printf("%s\n", error.c_str()); return 1; }
    Graph g;
    std::vector<std::string> issues;
    if (!graph_from_json(v, g, issues)) { for (const std::string& i : issues) std::printf("%s\n", i.c_str()); return 1; }
    std::printf("graph %s: %zu parameters, %zu motions, %zu layers\n", g.name.c_str(), g.parameters.size(), g.motions.size(), g.layers.size());
    for (const Layer& l : g.layers) {
        std::printf("  layer %s (%s, weight %.2f): %zu machines, %zu states\n", l.name.c_str(), l.blending == LayerBlending::Additive ? "additive" : "override", static_cast<double>(l.weight), l.machines.size(), l.states.size());
        for (const State& s : l.states) std::printf("    %s -> %zu transitions\n", s.path.c_str(), s.transitions.size());
    }
    for (const std::string& i : issues) std::printf("  issue: %s\n", i.c_str());
    return issues.empty() ? 0 : 3;
}

int cmd_modifier(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim modifier <file.movemod.json>\n"); return 2; }
    core::json::Value v;
    std::string error;
    if (!load_json_file(a[0], v, error)) { std::printf("%s\n", error.c_str()); return 1; }
    MoveModifier m;
    std::vector<std::string> issues;
    if (!modifier_from_json(v, m, issues)) { for (const std::string& i : issues) std::printf("%s\n", i.c_str()); return 1; }
    std::printf("modifier %s: rank %d, in %.2f s, out %.2f s, %zu parts%s%s\n", m.name.c_str(), m.rank, static_cast<double>(m.in), static_cast<double>(m.out), m.parts.size(), m.group.empty() ? "" : ", group ", m.group.c_str());
    if (!m.strength_from.empty()) std::printf("  strength from %s.%s, %g to %g\n", m.strength_from.component.c_str(), m.strength_from.field.c_str(), static_cast<double>(m.strength_from.from), static_cast<double>(m.strength_from.to));
    for (const MovePart& p : m.parts) std::printf("  %s\n", core::json::write(part_to_json(p)).c_str());
    for (const std::string& i : issues) std::printf("  issue: %s\n", i.c_str());
    return issues.empty() ? 0 : 3;
}

// evaluation cost per character: N animators of one rig through a two-layer graph, the median frame
int cmd_bench(std::span<const std::string_view> a) {
    if (a.empty()) { std::printf("usage: jage anim bench <model with clips> [--characters 200] [--frames 240]\n"); return 2; }
    std::vector<Clip> clips;
    Skeleton rig;
    std::string error;
    if (!clips_of(a[0], clips, &rig, error) || clips.empty() || rig.size() == 0) { std::printf("%s\n", error.empty() ? "the model needs a skeleton and clips" : error.c_str()); return 1; }
    const int characters = std::max(1, std::atoi(std::string(option(a, "--characters", "200")).c_str()));
    const int frames = std::max(2, std::atoi(std::string(option(a, "--frames", "240")).c_str()));
    Graph g;
    g.name = "bench";
    g.parameters.push_back(Parameter{"Speed", ParameterType::Float, 0.5f});
    Motion tree;
    tree.name = "Blend";
    tree.blend = BlendType::Simple1D;
    tree.parameter = "Speed";
    for (std::size_t i = 0; i < clips.size(); ++i) {
        Motion m;
        m.name = clips[i].name;
        m.clip = std::to_string(i + 1);
        g.motions.push_back(m);
        BlendChild child;
        child.motion = static_cast<std::uint32_t>(i);
        child.threshold = static_cast<float>(i) / static_cast<float>(std::max<std::size_t>(1, clips.size() - 1));
        tree.children.push_back(child);
    }
    g.motions.push_back(tree);
    Layer base;
    base.name = "Base Layer";
    Machine root;
    root.name = base.name;
    root.path = base.name;
    State s;
    s.name = "Move";
    s.path = base.name + ".Move";
    s.motion = static_cast<int>(g.motions.size() - 1);
    base.states.push_back(s);
    root.states.push_back(0);
    root.default_state = 0;
    base.machines.push_back(root);
    g.layers.push_back(base);
    std::vector<std::string> issues;
    const core::json::Value gj = graph_to_json(g);
    if (!graph_from_json(gj, g, issues)) { std::printf("bench graph invalid\n"); return 1; }
    std::vector<const Clip*> by_motion(g.motions.size(), nullptr);
    for (std::size_t i = 0; i < clips.size(); ++i) by_motion[i] = &clips[i];
    const auto def = build_definition(g, 1, rig, by_motion, {});
    std::vector<AnimatorState> states(static_cast<std::size_t>(characters));
    for (std::size_t i = 0; i < states.size(); ++i) { reset(*def, states[i]); states[i].parameters[0] = static_cast<float>(i % 11) / 10.0f; }
    Pose pose;
    std::vector<core::Nanoseconds> tick_ns, pose_ns;
    TickResult r;
    for (int f = 0; f < frames; ++f) {
        const core::Nanoseconds t0 = core::now();
        for (AnimatorState& st : states) { r.events.clear(); tick(*def, st, 1.0 / 30.0, false, r); }
        const core::Nanoseconds t1 = core::now();
        for (const AnimatorState& st : states) evaluate(*def, st, 0.5f, false, pose);
        const core::Nanoseconds t2 = core::now();
        tick_ns.push_back(t1 - t0);
        pose_ns.push_back(t2 - t1);
    }
    std::sort(tick_ns.begin(), tick_ns.end());
    std::sort(pose_ns.begin(), pose_ns.end());
    const double tick_us = static_cast<double>(tick_ns[tick_ns.size() / 2]) / 1000.0 / characters, pose_us = static_cast<double>(pose_ns[pose_ns.size() / 2]) / 1000.0 / characters;
    std::printf("bench %s: %d characters, %zu bones, %zu clips blended, one thread: tick %.2f us, pose %.2f us per character (median of %d frames)\n", std::string(platform::file_name(a[0])).c_str(), characters, rig.size(), clips.size(), tick_us, pose_us, frames);
    return 0;
}

int cmd_profiles(std::span<const std::string_view> a) {
    for (const Profile& p : builtin_profiles()) {
        std::printf("profile %s: %zu slots\n", p.name.c_str(), p.slots.size());
        if (const std::string_view out = option(a, "--out"); !out.empty()) {
            const std::string path = platform::join(out, p.name + ".profile.json");
            if (!platform::write_text(path, core::json::write(profile_to_json(p)))) { std::printf("cannot write %s\n", path.c_str()); return 1; }
        }
    }
    return 0;
}

int cmd_posedb(std::span<const std::string_view> a) {
    if (a.size() < 2) {
        std::printf("usage: jage anim posedb <build|inspect|bench> <file.posedb.json|file.posedb> [--project <dir>] [--out <file.posedb>] [--characters 200] [--ticks 300] [--json]\n");
        return 2;
    }
    const std::string_view op = a[0];
    const std::string_view target = a[1];
    const bool json = has_flag(a, "--json");
    const std::string_view project = option(a, "--project");
    std::string error;

    auto load_db = [&](PoseDatabase& db, std::vector<std::string>& warnings) -> bool {
        if (target.ends_with(".posedb")) {
            std::vector<std::uint8_t> bytes;
            if (!platform::read_file(target, bytes)) { error = "cannot read " + std::string(target); return false; }
            return deserialize_pose_database(bytes, db, error);
        }
        core::json::Value v;
        if (!load_json_file(target, v, error)) return false;
        PoseDbDocument doc;
        if (!pose_database_from_json(v, doc, error)) return false;
        if (project.empty()) { error = "building from .posedb.json requires --project <dir>"; return false; }
        detail::ProjectAssets pa{std::string(project)};
        if (!pa.opened()) { error = "cannot open project " + std::string(project); return false; }
        Avatar av;
        bool has_av = false;
        Skeleton sk;
        if (!doc.avatar.empty()) {
            const std::uint64_t aid = std::strtoull(doc.avatar.c_str(), nullptr, 16);
            core::json::Value av_json;
            if (!pa.json(aid, av_json, error) || !avatar_from_json(av_json, av, error)) return false;
            has_av = true;
            sk = av.skeleton;
        }
        const detail::ProjectAssets::Ask ask(&pa);
        std::vector<Clip> loaded(doc.clips.size());
        std::vector<const Clip*> ptrs(doc.clips.size(), nullptr);
        for (std::size_t i = 0; i < doc.clips.size(); ++i) {
            const std::uint64_t cid = std::strtoull(doc.clips[i].clip.c_str(), nullptr, 16);
            if (!pa.clip(cid, loaded[i], error)) return false;
            ptrs[i] = &loaded[i];
            if (sk.size() == 0) { std::string ignored; (void)pa.clip_rig(cid, sk, ignored); }
        }
        if (sk.size() == 0) { error = "pose database needs an avatar or rigged clip"; return false; }
        return build_pose_database(doc, sk, has_av ? &av : nullptr, ptrs, db, warnings, error);
    };

    PoseDatabase db;
    std::vector<std::string> warnings;
    if (!load_db(db, warnings)) { std::printf("%s\n", error.c_str()); return 1; }

    if (op == "build") {
        const std::vector<std::uint8_t> bytes = serialize_pose_database(db);
        const std::string_view out_path = option(a, "--out");
        if (!out_path.empty() && !platform::write_file(out_path, bytes)) { std::printf("cannot write %s\n", std::string(out_path).c_str()); return 1; }
        if (json) {
            core::json::Array ws;
            for (const std::string& w : warnings) ws.emplace_back(w);
            core::json::Object o{
                {"name", core::json::Value(db.name)},
                {"clips", core::json::Value(static_cast<std::int64_t>(db.clip_infos.size()))},
                {"frames", core::json::Value(static_cast<std::int64_t>(db.frames.size()))},
                {"blocks", core::json::Value(static_cast<std::int64_t>(db.blocks.size()))},
                {"bytes", core::json::Value(static_cast<std::int64_t>(bytes.size()))},
                {"warnings", core::json::Value(std::move(ws))},
            };
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            std::printf("posedb %s: %zu clips, %zu frames, %zu blocks, %zu bytes (%zu warnings)\n",
                        db.name.c_str(), db.clip_infos.size(), db.frames.size(), db.blocks.size(), bytes.size(), warnings.size());
        }
        return 0;
    }
    if (op == "inspect") {
        std::size_t selectable = 0;
        for (const PoseDbFrame& fr : db.frames) if (fr.selectable != 0) ++selectable;
        if (json) {
            core::json::Object o{
                {"name", core::json::Value(db.name)},
                {"sample_rate", core::json::Value(static_cast<double>(db.sample_rate))},
                {"clips", core::json::Value(static_cast<std::int64_t>(db.clip_infos.size()))},
                {"frames", core::json::Value(static_cast<std::int64_t>(db.frames.size()))},
                {"selectable", core::json::Value(static_cast<std::int64_t>(selectable))},
                {"blocks", core::json::Value(static_cast<std::int64_t>(db.blocks.size()))},
            };
            core::json::Array tags;
            for (const std::string& tag : db.tags) tags.emplace_back(tag);
            o.emplace_back("tags", core::json::Value(std::move(tags)));
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            std::printf("posedb %s: %.1f Hz, %zu clips, %zu frames (%zu selectable), %zu blocks\n",
                        db.name.c_str(), static_cast<double>(db.sample_rate), db.clip_infos.size(), db.frames.size(), selectable, db.blocks.size());
            for (std::size_t i = 0; i < db.tags.size(); ++i) std::printf("  tag %u: %s\n", 1u << i, db.tags[i].c_str());
        }
        return 0;
    }
    if (op == "bench") {
        const int characters = std::max(1, std::atoi(std::string(option(a, "--characters", "200")).c_str()));
        const int ticks = std::max(1, std::atoi(std::string(option(a, "--ticks", "100")).c_str()));
        core::Rng rng = core::Rng::stream(0x1811u, "animation");
        std::vector<std::array<float, kFeatureDim>> queries(static_cast<std::size_t>(characters));
        for (int c = 0; c < characters; ++c) {
            const std::int32_t fi = db.frames.empty() ? -1 : static_cast<std::int32_t>(rng.next_u64() % db.frames.size());
            const float vx = static_cast<float>(rng.uniform() * 8.0 - 4.0);
            const float vz = static_cast<float>(rng.uniform() * 8.0 - 4.0);
            const float yaw = static_cast<float>(rng.uniform() * 180.0 - 90.0);
            const TrajectoryPoint traj[3] = {
                {db.horizons[0], {vx * db.horizons[0], vz * db.horizons[0]}, yaw * 0.33f},
                {db.horizons[1], {vx * db.horizons[1], vz * db.horizons[1]}, yaw * 0.66f},
                {db.horizons[2], {vx * db.horizons[2], vz * db.horizons[2]}, yaw},
            };
            build_pose_query(db, fi, traj, queries[static_cast<std::size_t>(c)]);
        }
        std::vector<std::int64_t> times_ns;
        times_ns.reserve(static_cast<std::size_t>(ticks));
        std::uint64_t pruned = 0, scanned = 0;
        PoseSearchParams sp;
        for (int t = 0; t < ticks; ++t) {
            const core::Nanoseconds t0 = core::now();
            for (int c = 0; c < characters; ++c) {
                const PoseSearchResult r = search_pose_database(db, queries[static_cast<std::size_t>(c)], sp);
                pruned += r.blocks_pruned;
                scanned += r.blocks_scanned;
            }
            times_ns.push_back(core::now() - t0);
        }
        std::sort(times_ns.begin(), times_ns.end());
        const double us_per_char = static_cast<double>(times_ns[times_ns.size() / 2]) / 1000.0 / static_cast<double>(characters);
        const double prune_pct = (pruned + scanned) > 0 ? (100.0 * static_cast<double>(pruned) / static_cast<double>(pruned + scanned)) : 0.0;
        if (json) {
            core::json::Object o{
                {"frames", core::json::Value(static_cast<std::int64_t>(db.frames.size()))},
                {"blocks", core::json::Value(static_cast<std::int64_t>(db.blocks.size()))},
                {"characters", core::json::Value(static_cast<std::int64_t>(characters))},
                {"us_per_character", core::json::Value(us_per_char)},
                {"pruned_percent", core::json::Value(prune_pct)},
            };
            std::printf("%s\n", core::json::write(core::json::Value(std::move(o))).c_str());
        } else {
            std::printf("posedb bench: %zu frames (%zu blocks), %d characters: %.2f us/char median (%.1f%% blocks pruned)\n",
                        db.frames.size(), db.blocks.size(), characters, us_per_char, prune_pct);
        }
        return 0;
    }
    std::printf("unknown posedb command %s\n", std::string(op).c_str());
    return 2;
}

int cmd_anim(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("anim")).c_str(), stdout); return 2; }
    const std::string_view sub = args[0];
    const std::span<const std::string_view> rest = args.subspan(1);
    if (sub == "lipsync") {
        if (rest.size() < 2 || rest[0] != "bake") return 2;
        std::vector<std::string_view> names;
        std::string_view list = option(rest, "--shapes");
        while (!list.empty()) {
            const auto comma = list.find(',');
            names.push_back(list.substr(0, comma));
            if (comma == list.npos) break;
            list.remove_prefix(comma + 1);
        }
        assets::AudioClip voice;
        std::vector<std::uint8_t> bytes;
        ClipSource track;
        std::string error;
        if (!platform::read_file(rest[1], bytes) || !assets::decode_audio(bytes, voice, error) || !bake_lipsync(voice, names, track, error)) {
            std::printf("cannot bake %s: %s\n", std::string(rest[1]).c_str(), error.c_str());
            return 1;
        }
        const auto path = option(rest, "--out");
        const auto text = core::json::write(clip_to_json(track));
        if (path.empty()) std::puts(text.c_str());
        else if (!platform::write_text(path, text)) { std::puts("cannot write lip clip"); return 1; }
        return 0;
    }
    if (sub == "clip") return cmd_clip(rest);
    if (sub == "avatar") return cmd_avatar(rest);
    if (sub == "rig") return cmd_rig(rest);
    if (sub == "retarget") return cmd_retarget(rest);
    if (sub == "check") return cmd_check(rest);
    if (sub == "solve") return cmd_solve(rest);
    if (sub == "graph") return cmd_graph(rest);
    if (sub == "posedb") return cmd_posedb(rest);
    if (sub == "modifier") return cmd_modifier(rest);
    if (sub == "bench") return cmd_bench(rest);
    if (sub == "profiles") return cmd_profiles(rest);
    if (sub == "hands") return cmd_hands(rest);
    std::printf("unknown anim command %s\n", std::string(sub).c_str());
    return 2;
}

}  // namespace
core::json::Value clip_request(const core::json::Value& request) {
    const auto refused = [](const std::string& why) { core::json::Object o; o.emplace_back("error", core::json::Value(why)); return core::json::Value(std::move(o)); };
    std::vector<std::string_view> all;
    if (request.type() == core::json::Type::Array) for (const core::json::Value& v : request.as_array()) if (v.type() == core::json::Type::String) all.push_back(v.as_string());
    if (all.size() < 2) return refused("a request names check, solve or retarget and a clip");
    const std::span<const std::string_view> rest(all.data() + 1, all.size() - 1);
    std::string error;
    core::json::Value answer;
    if (all[0] == "check") { Clip clip; ClipCheck c; (void)do_check(rest, clip, c, error); answer = check_to_json(c); }
    else if (all[0] == "solve") { Clip clip; SolveReport r; (void)do_solve(rest, clip, r, error); answer = report_to_json(r); }
    else if (all[0] == "retarget" && rest.size() > 1) { Carried c; (void)do_retarget(rest, c, error); answer = report_to_json(c.report); }
    else return refused("a request names check, solve or retarget and a clip");
    return error.empty() ? answer : refused(error);
}

}  // namespace jage::animation

JAGE_COMMAND("anim", "animation", "clips (compression statistics and distance curves), avatars (the mapper's proposal), retargeting bakes that keep their contacts, contact checks and edits, hand libraries, graph checks, movement modifiers, pose databases, the evaluation bench and the skeleton profiles",
             "clip <model|clip.json> [--clip <name>] [--json] | avatar <model> [--profile humanoid] [--keep <old.avatar.json>] [--out <file.avatar.json>] [--json] | rig <model> | "
             "retarget <source model> <target model or .avatar.json> --clip <name> [--contacts solve|off] [--places moved|kept] [--strict] [--profile humanoid] [--source-profile <p>] [--source-avatar <file>] [--target-profile <p>] [--out <file.clip.json>] [--json] | "
             "check <model|clip.json> [<model or .avatar.json of its rig>] [--clip <name>] [--profile humanoid] [--source <model> --source-clip <name> [--source-avatar <file>] [--source-profile <p>]] [--json] | "
             "solve <model|clip.json> [<model or .avatar.json of its rig>] [--clip <name>] [--profile humanoid] [--move <foot.L|foot.R|hand.L|hand.R>:<seconds>=<x,y,z>]... [--end <x,y,z>] [--end-turn <degrees>] [--strict] [--out <file.clip.json>] [--json] | "
             "graph <file.animgraph.json> | modifier <file.movemod.json> | posedb <build|inspect|bench> <file.posedb.json|file.posedb> [--project <dir>] [--out <file.posedb>] [--characters 200] [--ticks 300] [--json] | "
             "hands catalog <library folder> [--take <id>] [--group <group>] [--json] | hands import <library folder> <target model or .avatar.json> --out <folder> [--take <id,...>] [--side l|r|both] [--wrist] [--prop <entity>] [--project <folder>] | "
             "lipsync bake <voice> [--shapes OH,AA,EE,SS] [--out <file.clip.json>] | bench <model with clips> [--characters 200] [--frames 240] | profiles [--out <dir>]", &jage::animation::cmd_anim, None,
             {.values = "clip profile contacts places source-profile target-profile source-clip move end end-turn characters ticks take group side prop shapes frames",
              .paths = "keep out source-avatar source project",
              .flags = "json strict wrist",
              .start = [](auto a) -> std::size_t { return a[0] == "hands" && a.size() > 1 && a[1] == "import" ? 4 : a[0] == "hands" || a[0] == "posedb" || a[0] == "lipsync" || a[0] == "retarget" ? 3 : 2; }});
