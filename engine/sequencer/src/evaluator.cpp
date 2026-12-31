#include "jage/sequencer/evaluator.hpp"

#include <algorithm>
#include <set>
#include <tuple>

#include "jage/core/diagnostics.hpp"
#include "jage/core/probes.hpp"

namespace jage::sequencer {
namespace {

bool fail(std::string message) {
    core::emit(core::Severity::Error, "sequencer", message);
    return false;
}

bool shaped(const Action& action, std::int64_t start, std::int64_t end) {
    return start >= 0 && (action.shape == Shape::Span ? end > start : end == start);
}

bool registry_probe() {
    Evaluator evaluator;
    const ActionClip clips[] = {{1, 0, 0, "signal", core::json::Object{{"name", "cue"}}}};
    if (!track_types.find("action") || !evaluator.prepare({}, clips)) return false;
    int count = 0;
    const Context context{&count, [](void* user, std::string_view name, std::string_view) {
        if (name == "cue") ++*static_cast<int*>(user);
    }};
    evaluator.evaluate({-1, 0}, context);
    evaluator.evaluate({0, 1}, context);
    return count == 1;
}
JAGE_TEST_SCENE_PROBE("registry", "sequencer", registry_probe);

}  // namespace

bool Evaluator::prepare(std::span<const StateTrack> states, std::span<const ActionClip> clips) {
    Evaluator next;
    for (const auto& state : states) {
        const auto* type = track_types.find(state.type);
        if (!type || !type->evaluate) return fail("unknown track type " + std::string(state.type));
        if (state.keys && state.keys->keys().empty()) return fail("empty key track " + std::to_string(state.id));
        next.states_.push_back({state.id, type, state.keys ? std::optional(*state.keys) : std::nullopt});
    }
    std::stable_sort(next.states_.begin(), next.states_.end(), [](const State& a, const State& b) { return a.id < b.id; });
    std::set<std::string_view> warned;
    for (const auto& clip : clips) {
        const ActionRef action = find_action(clip.action);
        if (!action) {
            if (warned.insert(clip.action).second)
                core::emit(core::Severity::Warning, "sequencer", "unknown action " + std::string(clip.action) +
                           " on track " + std::to_string(clip.track));
            continue;
        }
        const bool span = action->shape == Shape::Span;
        core::json::Value args;
        std::string error;
        if (!shaped(*action, clip.start_ns, clip.end_ns)) error = "invalid interval for action " + action->name;
        else (void)bind_arguments(*action, clip.args, args, error);
        if (!error.empty()) {
            core::emit(core::Severity::Warning, "sequencer", error + " on track " + std::to_string(clip.track) + ", clip skipped");
            continue;
        }
        const auto index = next.clips_.size();
        auto encoded = core::json::write_line(args);
        next.clips_.push_back({clip.track, clip.start_ns, clip.end_ns, action, std::move(args), std::move(encoded), clip.args,
                               clip.on_seek, clip.on_skip.value_or(action->on_skip), clip.scope});
        next.edges_.push_back({clip.start_ns, index, span ? Phase::Enter : Phase::Fire});
        if (span) {
            next.edges_.push_back({clip.end_ns, index, Phase::Exit});
            next.spans_.push_back(index);
        }
    }
    std::sort(next.edges_.begin(), next.edges_.end(), [&](const Edge& a, const Edge& b) {
        return std::tie(a.time, next.clips_[a.clip].track, a.clip) < std::tie(b.time, next.clips_[b.clip].track, b.clip);
    });
    *this = std::move(next);
    return true;
}

bool Evaluator::rebind(const Clip& clip) const {
    auto fresh = find_action(clip.action->name);
    if (!fresh || !fresh->dispatch || fresh.get() == clip.refused) return false;
    core::json::Value args;
    std::string error;
    if (fresh->shape != clip.action->shape || fresh->tier != clip.action->tier || !bind_arguments(*fresh, clip.raw, args, error)) {
        clip.refused = fresh.get();
        core::emit(core::Severity::Warning, "sequencer", "reloaded action " + fresh->name + " no longer fits track " +
                   std::to_string(clip.track) + (error.empty() ? "" : ": " + error));
        return false;
    }
    clip.encoded = core::json::write_line(args);
    clip.args = std::move(args);
    clip.action = std::move(fresh);
    return true;
}

ecs::Entity ActionCall::binding(std::string_view binding_name) const {
    return context.resolve ? context.resolve(context.user, scope, binding_name) : ecs::Entity{};
}

std::vector<std::string> action_issues(const Document& document) {
    std::vector<std::string> issues;
    const auto* items = document.root.find("tracks");
    if (!items || items->type() != core::json::Type::Array) return issues;
    for (const auto index : document.tracks) {
        if (index >= items->as_array().size()) continue;
        const auto& item = items->as_array()[index];
        const auto* type = item.find("type");
        const auto* clips = item.find("clips");
        if (!type || type->as_string() != "action" || !clips || clips->type() != core::json::Type::Array) continue;
        const auto id = item.find("id") ? item.find("id")->as_int() : 0;
        std::size_t i = 0;
        for (const auto& clip : clips->as_array()) {
            const auto* name = clip.find("action");
            const auto action = name ? find_action(name->as_string()) : nullptr;
            const auto where = "track " + std::to_string(id) + " clip " + std::to_string(i++) + ": ";
            if (!action) continue;
            const auto* start = clip.find("start_ns");
            const auto* end = clip.find("end_ns");
            const auto from = start ? start->as_int() : 0;
            std::string error;
            core::json::Value args;
            static const core::json::Value none = core::json::Object{};
            if (!shaped(*action, from, end ? end->as_int() : from)) error = "invalid interval for action " + action->name;
            else (void)bind_arguments(*action, clip.find("args") ? *clip.find("args") : none, args, error);
            if (!error.empty()) issues.push_back(where + error);
        }
    }
    return issues;
}

core::json::Array Evaluator::actions() const {
    core::json::Array out;
    out.reserve(clips_.size());
    for (const auto& clip : clips_)
        out.emplace_back(core::json::Object{{"track", clip.track}, {"action", clip.action->name},
            {"start_ns", clip.start_ns}, {"end_ns", clip.end_ns}, {"args", clip.args}});
    return out;
}

void Evaluator::evaluate(Interval move, const Context& context) const {
    const auto [from, to, mode] = move;
    const bool skip = mode == Move::Skip;
    if (mode != Move::Stop) {
        for (const auto& state : states_)
            state.type->evaluate({state.id, context, move, state.keys ? &*state.keys : nullptr});
    }
    auto invoke = [&](const Clip& clip, Phase phase, std::int64_t time) {
        if (!clip.action->dispatch && !rebind(clip)) return;
        const auto& action = *clip.action;
        if ((context.preview || mode == Move::Preview) && !action.preview) return;
        if (action.tier != context.tier && action.name != "signal") return;
        const auto local = std::clamp(time, clip.start_ns, clip.end_ns) - clip.start_ns;
        const ActionCall call{context, action.name, clip.args, phase, local, skip, context.world, context.handle, context.director,
                              clip.scope, static_cast<std::uint32_t>(&clip - clips_.data()), clip.encoded};
        if (context.event && action.name != "signal") context.event(call);
        action.dispatch(call, action.user);
    };
    const auto contains = [](const Clip& clip, std::int64_t time) { return time >= clip.start_ns && time < clip.end_ns; };
    if (mode != Move::Stop && to > from) {
        auto edge = std::upper_bound(edges_.begin(), edges_.end(), from,
            [](std::int64_t t, const Edge& item) { return t < item.time; });
        for (; edge != edges_.end() && edge->time <= to; ++edge) {
            const Clip& clip = clips_[edge->clip];
            if (edge->phase == Phase::Fire) {
                if (skip ? !clip.on_skip : mode == Move::Seek && !clip.on_seek) continue;
            } else if (skip) {
                if (!clip.on_skip && !(edge->phase == Phase::Exit && contains(clip, from))) continue;
            } else if (mode == Move::Seek && !clip.on_seek) {
                if (edge->phase == Phase::Enter ? !contains(clip, to) : !contains(clip, from)) continue;
            }
            invoke(clip, edge->phase, edge->time);
        }
    }
    for (const auto index : spans_) {
        const auto& clip = clips_[index];
        const bool was = contains(clip, from), now = contains(clip, to);
        if (mode == Move::Stop || skip) {
            if ((mode == Move::Stop && was) || (skip && now && (was || (clip.on_skip && to > from))))
                invoke(clip, Phase::Exit, to);
            continue;
        }
        if (to < from && was != now) invoke(clip, now ? Phase::Enter : Phase::Exit, to);
        if (now) invoke(clip, Phase::Update, to);
    }
}

}  // namespace jage::sequencer
