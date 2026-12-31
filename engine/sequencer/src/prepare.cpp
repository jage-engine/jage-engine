#include "playback.hpp"

#include <algorithm>
#include <deque>

#include "jage/assets/assets.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/replication/components.hpp"
#include "jage/replication/replication.hpp"
#include "jage/scripting/bindings.hpp"

namespace jage::sequencer::detail {

void warn(std::string message) { core::emit(core::Severity::Warning, "sequencer", message); }
void fail(std::string message) { core::emit(core::Severity::Error, "sequencer", message); }

bool load(const Settings& settings, SequenceRef ref, Document& out) {
    std::string error;
    if (settings.load) {
        if (settings.load(ref, out, error)) return true;
    } else if (auto* database = scripting::bindings::bound_assets()) {
        if (load_asset(*database, ref, out, error)) return true;
    } else error = "no project bound";
    warn("sequence " + assets::AssetId{ref.id}.str() + ": " + error);
    return false;
}

namespace {
bool local_prefab(const World& world, Entity root) {
    std::vector<Entity> stack{root};
    while (!stack.empty()) {
        const auto child = stack.back();
        stack.pop_back();
        if (!world.alive(child) || world.has<replication::NetGhost>(child) || world.has<replication::NetGhostPrefab>(child)) return false;
        for (auto ref : ecs::children_of(world, child)) stack.push_back(Entity::from_id(ref.id));
    }
    return true;
}

struct Builder {
    Playback& play;
    std::vector<ActionClip> actions;
    std::vector<std::uint64_t> ancestors;
    std::size_t remaining = kMaxDocumentBytes;

    Entity prefab(std::uint64_t id, std::shared_ptr<const void>& keep) const {
        auto& world = play.world;
        const auto root = play.settings.prefab ? play.settings.prefab(world, id) : prefab_template(world, id, keep);
        return local_prefab(world, root) ? root : Entity{};
    }

    bool state(const Json& item, Track& track, std::span<const Binding> bindings) const {
        const auto type = text(item, "type"), after = text(item, "after");
        if (after == "restore") track.after = After::Restore;
        if (after == "hold" || (after.empty() && type == "property")) track.after = After::Hold;
        if (type == "transform") return bind_transform(play.world, item, track, bindings);
        if (type == "property") {
            track.mode = Mode::Property;
            std::string error;
            track.field_path = text(item, "path");
            return tween::bind_field(track.field_path, track.field, error) &&
                   track.field.type != ecs::type_id<scene::Transform>() && track.field.type != ecs::type_id<scene::LocalToWorld>() &&
                   play.world.has(track.target, track.field.type) &&
                   read_keys(get(item, "keys"), track.field.kind, track.keys);
        }
        const auto mode = text(item, "mode");
        if (mode == "enabled") {
            track.mode = Mode::Enabled;
            track.field_path = "enabled";
        }
        else if (mode == "spawn") track.mode = Mode::Spawn;
        else if (mode.empty() || mode == "visible") track.mode = Mode::Visible;
        else return false;
        const auto& clips = get(item, "clips").as_array();
        for (const auto& clip : clips) {
            Window window{get(clip, "start_ns").as_int(), clip.find("end_ns") ? get(clip, "end_ns").as_int() : INT64_MAX};
            if (track.mode == Mode::Spawn) {
                window.prefab = prefab(asset(clip, "prefab"), window.keep);
                if (!window.prefab.valid()) return false;
            }
            track.clips.push_back(window);
        }
        return true;
    }

    bool append(const Document& doc, std::span<const Binding> supplied, Time begin, Time end, Time skip) {
        for (const auto& issue : doc.issues) warn(issue);
        const auto limit = skip > INT64_MAX - (end - begin) ? INT64_MAX : skip + (end - begin);
        const auto at = [&](Time local) { return begin + (local - skip); };
        std::vector<Binding> bindings;
        const auto& declarations = get(doc.root, "bindings").as_array();
        for (const auto& entry : declarations) {
            const auto name = text(entry, "name");
            auto entity = find(supplied, name);
            if (text(entry, "kind") == "spawn") {
                std::shared_ptr<const void> keep;
                const auto root = prefab(asset(entry, "prefab"), keep);
                entity = root.valid() ? ecs::instantiate_subtree(play.world, root) : Entity{};
                if (entity.valid()) play.owned.push_back(entity);
            }
            if (!play.world.alive(entity)) warn("unresolved binding " + std::string(name));
            else bindings.push_back({std::string(name), entity});
        }
        play.preload(bindings);
        if (ancestors.empty() && !play.settings.hide_documents.empty()) play.panels = bindings;
        const auto scope = static_cast<std::uint32_t>(play.scopes.size());
        play.scopes.push_back(bindings);
        const auto& items = get(doc.root, "tracks").as_array();
        for (const auto index : doc.tracks) {
            if (index >= items.size() || remaining < sizeof(Track)) return false;
            remaining -= sizeof(Track);
            const auto& item = items[index];
            const auto id = get(item, "id").as_uint();
            const auto type = text(item, "type");
            const auto target = find(bindings, text(item, "target"));
            if (item.find("target") && !target.valid()) continue;
            if (play.settings.simulation_view && (type == "transform" || type == "property" ||
                (type == "activation" && (text(item, "mode") == "enabled" || text(item, "mode") == "spawn")))) continue;
            if (type == "wait") {
                const auto& clips = get(item, "clips").as_array();
                for (const auto& clip : clips) {
                    Wait wait;
                    const auto from = get(clip, "start_ns").as_int();
                    if (from < skip || from > limit) continue;
                    wait.at = at(from);
                    wait.timeout = get(clip, "timeout_ns").as_int();
                    const auto condition = text(clip, "condition");
                    if (condition == "chunks_resident") {
                        wait.condition = Wait::Condition::Chunks;
                        wait.name = text(clip, "binding");
                        wait.entity = find(bindings, wait.name);
                    } else {
                        if (condition == "scene_loaded") wait.condition = Wait::Condition::Scene;
                        wait.name = text(clip, "name");
                    }
                    play.waits.push_back(std::move(wait));
                }
            } else if (type == "ui" || type == "subtitle") {
                if (!play.bind_ui(item, target, begin, end, skip)) warn("cannot bind " + std::string(type) + " track " + std::to_string(id));
            } else if (type == "camera") {
                const auto& clips = get(item, "clips").as_array();
                for (const auto& clip : clips) {
                    const auto from = get(clip, "start_ns").as_int(), to = get(clip, "end_ns").as_int();
                    const auto lo = std::max(from, skip);
                    if (lo >= limit || to <= lo) continue;
                    Shot shot;
                    shot.entity = find(bindings, text(clip, "camera"));
                    if (!shot.entity.valid()) continue;
                    if (!play.world.has<VirtualCamera>(shot.entity)) {
                        warn("missing VirtualCamera for shot " + std::string(text(clip, "camera")));
                        continue;
                    }
                    shot.begin = at(lo);
                    shot.end = at(std::min(limit, to));
                    shot.offset = lo - from;
                    shot.hold = text(item, "after") == "hold";
                    if (clip.find("ease")) (void)tween::parse_ease(text(clip, "ease"), shot.ease);
                    if ((clip.find("fov") && !read_keys(get(clip, "fov"), schema::Kind::F32, shot.fov)) ||
                        (clip.find("focus_distance") && !read_keys(get(clip, "focus_distance"), schema::Kind::F32, shot.focus)) ||
                        (clip.find("roll") && !read_keys(get(clip, "roll"), schema::Kind::F32, shot.roll))) {
                        warn("invalid lens keys on camera track " + std::to_string(id));
                        continue;
                    }
                    play.shots.clips.push_back(std::move(shot));
                }
            } else if (type == "animation") {
                PoseTrack track;
                track.entity = target;
                track.id = id;
                track.end = end;
                track.hold = text(item, "after") == "hold";
                const auto& pose_clips = get(item, "clips").as_array();
                for (const auto& clip : pose_clips) {
                    const auto from = get(clip, "start_ns").as_int();
                    const auto to = clip.find("end_ns") ? get(clip, "end_ns").as_int() : INT64_MAX;
                    const auto lo = std::max(from, skip);
                    if (lo >= limit || to <= lo) continue;
                    if (!play.settings.simulation_view && text(clip, "root_motion") == "world") {
                        warn("world root motion needs a simulation clock on track " + std::to_string(id));
                        continue;
                    }
                    Take take;
                    take.begin = at(lo);
                    take.end = clip.find("end_ns") ? at(std::min(limit, to)) : end;
                    take.offset = clip_offset(clip, lo - from);
                    take.sample.clip = asset(clip, "clip");
                    take.sample.mirror = get(clip, "mirror").as_bool();
                    take.sample.presented_root = text(clip, "root_motion") == "presented";
                    take.sample.world_root = text(clip, "root_motion") == "world";
                    if (clip.find("ease")) (void)tween::parse_ease(text(clip, "ease"), take.ease);
                    track.clips.push_back(take);
                }
                std::stable_sort(track.clips.begin(), track.clips.end(), [](const Take& a, const Take& b) { return a.begin < b.begin; });
                track.samples.reserve(track.clips.size());
                play.poses.push_back(std::move(track));
            } else if (type == "action" || type == "sequence") {
                const auto& clips = get(item, "clips").as_array();
                for (const auto& clip : clips) {
                    const auto start = get(clip, "start_ns").as_int();
                    const bool bounded = clip.find("end_ns") != nullptr;
                    const auto lo = std::max(start, skip);
                    const auto stop = bounded ? std::min(limit, get(clip, "end_ns").as_int()) : limit;
                    if (lo > limit || (type == "action" && bounded && start == limit) || (start < skip && ((type == "action" && !bounded) || stop <= skip))) continue;
                    if (type == "action") {
                        ActionClip action{id, at(lo), at(bounded ? stop : lo), text(clip, "action")};
                        action.scope = scope;
                        if (clip.find("args")) action.args = get(clip, "args");
                        action.on_seek = text(clip, "on_seek") == "fire";
                        if (clip.find("on_skip")) action.on_skip = text(clip, "on_skip") == "always";
                        names.emplace_back(action.action);
                        action.action = names.back();
                        actions.push_back(std::move(action));
                        continue;
                    }
                    const auto child = asset(clip, "sequence");
                    if (ancestors.size() + 1 >= kMaxSequenceDepth || std::find(ancestors.begin(), ancestors.end(), child) != ancestors.end()) {
                        warn("cycle or depth limit at sequence " + assets::AssetId{child}.str());
                        continue;
                    }
                    Document nested;
                    if (!load(play.settings, SequenceRef{child}, nested)) continue;
                    std::vector<Binding> mapped;
                    const auto& mapping = get(clip, "bindings").as_object();
                    for (const auto& [from, to] : mapping)
                        mapped.push_back({from, find(bindings, to.as_string())});
                    const auto offset = clip_offset(clip, lo - start);
                    if (offset > nested.duration_ns()) {
                        warn("offset past the end of sequence " + assets::AssetId{child}.str());
                        continue;
                    }
                    ancestors.push_back(child);
                    const auto span = std::min(nested.duration_ns() - offset, stop - lo);
                    if (!append(nested, mapped, at(lo), at(lo) + span, offset)) return false;
                    ancestors.pop_back();
                }
            } else if (type == "audio") {
                if (audio::run_without_audio() || (play.settings.preview && !play.settings.preview_audio)) continue;
                Track track;
                track.id = id;
                track.mode = Mode::Audio;
                track.target = target;
                track.begin = begin;
                track.end = end;
                track.offset = skip;
                track.sound = std::make_shared<AudioTrack>();
                std::string error;
                auto& engine = audio::engine();
                if (!track.sound->prepare_document(engine, scripting::bindings::bound_assets(), item, play.audio_clock && ancestors.empty(), error)) {
                    warn("audio track " + std::to_string(id) + ": " + error);
                    continue;
                }
                if (item.find("keys")) {
                    tween::KeyTrack volume;
                    if (!read_keys(get(item, "keys"), schema::Kind::F32, volume) || !track.sound->automate(text(item, "bus"), std::move(volume))) {
                        warn("invalid bus or volume keys in audio track " + std::to_string(id));
                        continue;
                    }
                }
                if (track.sound->has_master()) {
                    if (play.master) { warn("duplicate master in audio track " + std::to_string(id)); continue; }
                    play.master = track.sound.get();
                }
                play.tracks.push_back(std::move(track));
            } else if (type == "transform" || type == "activation" || type == "property") {
                Track track;
                track.id = id;
                track.target = target;
                track.begin = begin;
                track.end = end;
                track.offset = skip;
                if (state(item, track, bindings)) {
                    if ((track.mode == Mode::Property || track.mode == Mode::Enabled) && !allow_write(play, track)) continue;
                    play.tracks.push_back(std::move(track));
                }
                else warn("cannot bind " + std::string(type) + " track " + std::to_string(id));
            }
        }
        return true;
    }

    std::deque<std::string> names;
};
}  // namespace

bool Playback::prepare(const Document& doc) {
    duration = doc.duration_ns();
    audio_clock = text(doc.root, "time") == "audio";
    scaled = !audio_clock && text(doc.root, "time") != "unscaled";
    if (duration < 0) return false;
    if ((text(doc.root, "clock") == "simulation") != settings.simulation_view) {
        fail(std::string("sequence clock mismatch: the document's clock is ") + (settings.simulation_view ? "presentation" : "simulation") +
             ", the play's is " + (settings.simulation_view ? "simulation" : "presentation"));
        return false;
    }
    Builder builder{*this, {}, {}, kMaxDocumentBytes, {}};
    if (!builder.append(doc, settings.bindings, 0, duration, 0)) return false;
    preload_clips();
    cover = text(doc.root, "hold_frame") == "black";
    std::stable_sort(waits.begin(), waits.end(), [](const Wait& a, const Wait& b) { return a.at < b.at; });
    if (settings.preview) waits.clear();
    const auto& camera = get(doc.root, "camera");
    shots.blend_in = get(camera, "blend_in_ns").as_int();
    shots.blend_out = get(camera, "blend_out_ns").as_int();
    shots.skip_blend = get(camera, "skip_blend_ns").as_int();
    shots.listener = text(camera, "listener") == "camera";
    if (camera.find("ease")) (void)tween::parse_ease(text(camera, "ease"), shots.ease);
    const auto& bars = get(doc.root, "letterbox");
    shots.aspect = static_cast<float>(get(bars, "aspect").as_double());
    shots.fade_in = get(bars, "fade_in_ns").as_int();
    shots.fade_out = get(bars, "fade_out_ns").as_int();
    std::stable_sort(shots.clips.begin(), shots.clips.end(), [](const Shot& a, const Shot& b) { return a.begin < b.begin; });
    std::vector<StateTrack> states;
    for (std::size_t i = 0; i < tracks.size(); ++i) {
        const auto mode = tracks[i].mode;
        states.push_back({i, mode == Mode::Audio ? "audio" : mode == Mode::Property ? "property" : mode == Mode::Transform ? "transform" : "activation"});
    }
    return evaluator.prepare(states, builder.actions);
}
}  // namespace jage::sequencer::detail
