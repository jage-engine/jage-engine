#include "playback.hpp"

#include <algorithm>
#include <cmath>

#include "jage/ecs/hierarchy.hpp"

namespace jage::sequencer::detail {
namespace {

void write(Playback& play, Track& track, tween::Value value) {
    World& world = play.world;
    if (!allow_write(play, track)) return;
    if (track.mode == Mode::Enabled) {
        if (!track.captured) track.original = tween::value(world.enabled(track.target) ? 1 : 0);
        world.set_enabled(track.target, value.v[0] != 0);
    } else {
        void* component = world.get(track.target, track.field.type);
        if (!component) return;
        if (!track.captured) track.original = tween::read_field(component, track.field);
        tween::write_field(component, track.field, value);
    }
    track.captured = true;
    track.written = true;
    ++play.writes;
    tween::Stage::of(world).count_frame_write();
}

void signal(void* user, std::string_view name, std::string_view payload) {
    const auto& play = *static_cast<Playback*>(user);
    if (play.settings.signal) play.settings.signal(play.handle, name, payload);
}

void evaluate_state(const TrackFrame& frame, tween::Value) {
    auto& play = *static_cast<Playback*>(frame.context.user);
    play.evaluate(play.tracks[static_cast<std::size_t>(frame.id)], frame.move);
}

Entity resolve(void* user, std::uint32_t scope, std::string_view name) {
    const auto& play = *static_cast<const Playback*>(user);
    if (scope >= play.scopes.size()) return {};
    const auto entity = find(play.scopes[scope], name);
    return play.world.alive(entity) ? entity : Entity{};
}

}  // namespace

void Playback::release(Track& track) {
    track.active = false;
    if (track.sound) {
        if (settings.preview_audio) track.sound->pause_preview();
        else track.sound->stop();
    }
    if (track.written && track.after == After::Restore && world.alive(track.target)) write(*this, track, track.original);
    track.captured = track.written = false;
    for (auto& clip : track.clips) {
        if (world.alive(clip.instance)) ecs::destroy_subtree(world, clip.instance);
        clip.instance = {};
    }
}

void Playback::evaluate(Track& track, Interval interval) {
    auto time = interval.to_ns;
    if (track.sound) {
        if (settings.preview_audio) {
            if (!preview_step || !audio::engine().running()) { track.sound->pause_preview(); return; }
            interval.mode = Move::Play;
        }
        if ((track.target.valid() && !world.alive(track.target)) || time < track.begin || time > track.end) {
            if (track.active) release(track);
            return;
        }
        track.active = true;
        ++evaluated;
        const bool entering = interval.from_ns < track.begin;
        const auto start = entering ? track.offset - 1 : interval.from_ns - track.begin + track.offset;
        const auto mode = entering && track.offset > 0 && interval.mode == Move::Play ? Move::Seek : interval.mode;
        const auto pose = track.target.valid() ? Stage::of(world).world_matrix(track.target) : scene::Mat4{};
        const audio::Vec3 position_m{pose.m[12], pose.m[13], pose.m[14]};
        track.sound->evaluate({start, time - track.begin + track.offset, mode}, state == State::Paused ? 0 : settings.rate, position_m);
        return;
    }
    if (!world.alive(track.target) || time < track.begin || (time > track.end && track.after != After::Hold)) {
        if (track.active) release(track);
        return;
    }
    time = std::min(time, track.end) - track.begin + track.offset;
    track.active = true;
    ++evaluated;
    if (track.mode == Mode::Transform) {
        if (const auto* transform = world.get_read<scene::Transform>(track.target)) transform_at(track, world, *transform, time);
        else track.active = false;
    } else if (track.mode == Mode::Property) {
        write(*this, track, tween::sample(track.keys, time));
    } else {
        bool inside = false;
        for (auto& clip : track.clips) {
            const bool active = time >= clip.start && time < clip.end;
            inside |= active;
            if (track.mode != Mode::Spawn) continue;
            if (world.alive(clip.instance) && !active) {
                ecs::destroy_subtree(world, clip.instance);
                clip.instance = {};
            }
            if (active && interval.mode == Move::Play && interval.to_ns > interval.from_ns &&
                interval.from_ns - track.begin + track.offset < clip.start && world.alive(clip.prefab)) {
                clip.instance = ecs::instantiate_subtree(world, clip.prefab);
                if (clip.instance.valid()) (void)ecs::set_parent(world, clip.instance, track.target);
            }
        }
        if (track.mode == Mode::Enabled) write(*this, track, tween::value(inside ? 1 : 0));
        else track.visible = inside;
    }
}

void Playback::move(Time to, Move mode) {
    preview_step = settings.preview_audio && mode == Move::Play && position >= 0 && to > position;
    if (settings.preview && mode != Move::Stop) mode = Move::Preview;
    const Interval interval{position, to, mode};
    position = to;
    if (ui && mode != Move::Stop) move_ui(to, mode);
    if (mode == Move::Stop || state != State::Invalid)
        evaluator.evaluate(interval, Context{this, signal, evaluate_state, Tier::Presentation, settings.preview, nullptr,
                                             &world, handle, settings.director, resolve});
}

void Playback::destroy() {
    unpin();
    if (ui) release_ui(true);
    for (auto& track : tracks) release(track);
    for (auto entity : owned) if (world.alive(entity)) ecs::destroy_subtree(world, entity);
    owned.clear();
}

void Playback::finish(Result result) {
    const bool stop = result == Result::Stopped;
    const bool hold = result == Result::Finished && settings.wrap == Wrap::Hold;
    state = stop ? State::Invalid : hold ? State::Held : State::Finished;
    if (stop) {
        if (!notified && started && !sampling) move(position, Move::Stop);
        destroy();
    } else if (!hold) {
        unpin();
        for (auto& track : tracks) if (track.after != After::Hold) release(track);
    }
    if (ui && !stop) release_ui(false);
    if (notified) return;
    notified = true;
    if (settings.finished) settings.finished(handle, result);
}

void Playback::suspend_audio() {
    for (auto& track : tracks) if (track.sound) {
        if (settings.preview_audio) track.sound->pause_preview();
        else track.sound->suspend();
    }
}

void Playback::advance(Time delta, Time real) {
    if (state != State::Playing) return;
    if (!started) { begin(); return; }
    if (settings.rate > 0 && waiting && blocked(position, std::max<Time>(delta, 0), real)) return;
    if (delta <= 0 || settings.rate == 0) return;
    const double exact = static_cast<double>(delta) * settings.rate + remainder;
    if (std::abs(exact) >= static_cast<double>(INT64_MAX)) {
        fail("playback interval exceeds the time domain");
        finish(Result::Stopped);
        return;
    }
    auto left = static_cast<Time>(exact);
    remainder = exact - static_cast<double>(left);
    if (master && settings.rate > 0) {
        if (const auto time = master->master_time()) {
            left = std::clamp(*time, position, duration) - position;
            remainder = 0;
        }
    }
    const bool forward = left > 0;
    while (left && state == State::Playing) {
        const Time distance = forward ? duration - position : -position;
        if (forward && blocked(position + std::min(left, distance), 0)) { remainder = 0; break; }
        if (!forward && !waits.empty()) rewind_waits(position + std::max(left, distance));
        if (forward ? left < distance : left > distance) {
            move(position + left, Move::Play);
            break;
        }
        move(forward ? duration : 0, Move::Play);
        if (state != State::Playing) break;
        if (settings.preview) { state = State::Paused; suspend_audio(); break; }
        if (settings.wrap != Wrap::Loop) {
            finish(Result::Finished);
            break;
        }
        left -= distance;
        position = forward ? -1 : duration;
        rewind_waits(forward ? 0 : duration);
        move(forward ? 0 : duration, Move::Play);
        if (duration == 0) break;
    }
}

}  // namespace jage::sequencer::detail
