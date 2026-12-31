// source: own, manual 46 "Animated sprite sheets"
#include "jage/renderer/flipbook.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/probes.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/sim/sim.hpp"

using SpriteAnimator = jage::renderer::SpriteAnimator;
using SpriteFrame2D = jage::renderer::SpriteFrame2D;
using SpriteFrameEvent = jage::renderer::SpriteFrameEvent;
JAGE_COMPONENT_IMPL(SpriteFrame2D, 1) {
    b.doc("A sheet sprite on a child of the animator or its shared library");
    JAGE_FIELD(clip).doc("state name");
    JAGE_FIELD(index).doc("frame order within the state");
    JAGE_FIELD(ticks).min(1).doc("duration in fixed steps");
    JAGE_FIELD(sprite).doc("sprite sub-asset of the sheet");
    JAGE_FIELD(marker).doc("event name emitted on frame entry");
    JAGE_FIELD(next).doc("last frame only, state to enter after this frame");
    JAGE_FIELD(hold).doc("last frame only, stop here instead of looping");
}
JAGE_COMPONENT_IMPL(SpriteAnimator, 1) {
    JAGE_FIELD(library).doc("entity with SpriteFrame2D children, empty uses this entity");
    JAGE_FIELD(clip).doc("active state, empty starts the first named clip");
    JAGE_FIELD(request).doc("enter or restart this state on the next step");
    JAGE_FIELD(playing).doc("advance the clip each simulation step");
    JAGE_FIELD(cursor).read_only().doc("next tick in the current clip");
    JAGE_FIELD(frame).read_only().doc("displayed frame index");
    JAGE_FIELD(marker).read_only().doc("frame event for this step");
    JAGE_FIELD(serial).read_only().doc("event sequence number for this actor");
}
JAGE_EVENT_IMPL(SpriteFrameEvent, 1) {
    JAGE_FIELD(actor);
    JAGE_FIELD(clip);
    JAGE_FIELD(marker);
    JAGE_FIELD(frame);
    JAGE_FIELD(serial);
}
JAGE_SYSTEM("sprite.flipbooks", "renderer") {
    s.group(jage::schema::SystemGroup::LateSimulation).order(-500)
        .reads<SpriteFrame2D, jage::ecs::Children>().writes<SpriteAnimator, jage::renderer::SpriteRenderer>()
        .doc("Advance sprite frames and emit entry markers at fixed steps");
}

namespace jage::renderer {
void link_flipbooks() noexcept {}

const SpriteClip* Flipbook::find(schema::StringId name) const {
    for (const auto& clip : clips) if (name.empty() || clip.name == name) return &clip;
    return nullptr;
}

const SpriteFrame2D& SpriteClip::sample(std::uint32_t tick, bool& entered) const {
    for (const auto& frame : frames) {
        if (tick < frame.ticks) { entered = tick == 0; return frame; }
        tick -= frame.ticks;
    }
    entered = false;
    return frames.back();
}

bool derive_flipbook(const ecs::World& world, ecs::Entity library, Flipbook& book, std::string& error) {
    book = {};
    auto fail = [&](const char* reason) { error = reason; return false; };
    if (!world.alive(library)) return fail("sprite library is missing");
    std::vector<SpriteFrame2D> rows;
    for (auto child : ecs::children_of(world, library)) {
        const auto e = ecs::Entity::from_id(child.id);
        const auto* row = world.get_read<SpriteFrame2D>(e);
        if (!row || !world.enabled(e)) continue;
        if (row->clip.empty() || !row->ticks || !row->sprite.id) return fail("sprite frame needs a name, duration and sprite");
        rows.push_back(*row);
    }
    if (rows.empty()) return fail("sprite library has no enabled frames");
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
        if (a.clip == b.clip) return a.index < b.index;
        return schema::intern_text(a.clip) < schema::intern_text(b.clip);
    });
    Flipbook result;
    result.hash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) { result.hash = (result.hash ^ value) * 1099511628211ull; };
    for (const auto& row : rows) {
        if (result.clips.empty() || result.clips.back().name != row.clip) result.clips.push_back({row.clip, {}, 0});
        auto& clip = result.clips.back();
        if (!clip.frames.empty()) {
            const auto& previous = clip.frames.back();
            if (previous.index == row.index) return fail("duplicate frame index in sprite clip");
            if (previous.hold || !previous.next.empty()) return fail("only the final frame can hold or change state");
        }
        if (row.ticks > std::numeric_limits<std::uint32_t>::max() - clip.duration) return fail("sprite clip duration overflows");
        clip.frames.push_back(row);
        clip.duration += row.ticks;
        mix(row.clip.hash); mix(row.index); mix(row.ticks); mix(row.sprite.id); mix(row.marker.hash); mix(row.next.hash); mix(row.hold);
    }
    for (const auto& clip : result.clips) {
        const auto& last = clip.frames.back();
        if (!last.next.empty() && (last.hold || !result.find(last.next))) return fail("sprite clip has a conflicting or missing destination");
    }
    book = std::move(result);
    return true;
}

namespace {
void advance(SpriteAnimator& anim, schema::AssetRef<SpriteAssetTag>& sprite, const Flipbook& book) {
    anim.marker = {};
    if (!anim.request.empty()) {
        if (book.find(anim.request)) {
            anim.clip = anim.request;
            anim.cursor = 0;
            anim.playing = true;
        }
        anim.request = {};
    }
    if (!anim.playing) return;
    const auto* clip = book.find(anim.clip);
    if (!clip) return;
    if (anim.cursor >= clip->duration) {
        const auto& last = clip->frames.back();
        if (last.hold) { anim.playing = false; return; }
        if (!last.next.empty()) clip = book.find(last.next);
        anim.cursor = 0;
    }
    anim.clip = clip->name;
    bool entered = false;
    const auto& frame = clip->sample(anim.cursor++, entered);
    sprite = frame.sprite;
    anim.frame = frame.index;
    if (entered && !frame.marker.empty()) {
        anim.marker = frame.marker;
        ++anim.serial;
    }
}
}  // namespace

void step_flipbooks(ecs::World& world, FlipbookIssues& issues) {
    ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<SpriteAnimator>(), ecs::type_id<SpriteRenderer>()}, {}, {}, {}, false});
    const auto chunks = query.chunks();
    if (chunks.empty()) return;
    JAGE_PROFILE_ZONE("sprite.flipbooks", "renderer");
    std::map<std::uint64_t, Flipbook> books;
    for (auto chunk : chunks) {
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            if (!chunk.enabled(i)) {
                if (!chunk.get_read<SpriteAnimator>()[i].marker.empty()) chunk.get<SpriteAnimator>()[i].marker = {};
                continue;
            }
            SpriteAnimator anim = chunk.get_read<SpriteAnimator>()[i];
            // a paused animator's columns stay unwritten: a write re-extracts its chunk
            if (!anim.playing && anim.request.empty() && anim.marker.empty()) continue;
            const auto id = anim.library.id ? anim.library.id : chunk.entities()[i].id();
            auto [it, fresh] = books.try_emplace(id);
            if (fresh) {
                std::string error;
                if (derive_flipbook(world, ecs::Entity::from_id(id), it->second, error)) issues.erase(id);
                else if (auto& reported = issues[id]; reported != error) core::emit(core::Severity::Warning, "renderer", reported = error);
            }
            if (it->second.clips.empty()) {
                if (!anim.marker.empty()) chunk.get<SpriteAnimator>()[i].marker = {};
                continue;
            }
            const auto shown = chunk.get_read<SpriteRenderer>()[i].sprite;
            auto sprite = shown;
            advance(anim, sprite, it->second);
            chunk.get<SpriteAnimator>()[i] = anim;
            if (sprite.id != shown.id) chunk.get<SpriteRenderer>()[i].sprite = sprite;
        }
    }
}

std::vector<SpriteFrameEvent> sprite_events(ecs::World& world) {
    std::vector<SpriteFrameEvent> events;
    ecs::Query query(world, ecs::QueryDesc{{ecs::type_id<SpriteAnimator>(), ecs::type_id<SpriteRenderer>()}, {}, {}, {}, false});
    for (auto chunk : query.chunks()) {
        const auto anims = chunk.get_read<SpriteAnimator>();
        for (std::uint32_t i = 0; i < chunk.count; ++i) {
            const auto& a = anims[i];
            if (chunk.enabled(i) && !a.marker.empty()) events.push_back({{chunk.entities()[i].id()}, a.clip, a.marker, a.frame, a.serial});
        }
    }
    std::sort(events.begin(), events.end(), [](const auto& a, const auto& b) { return a.actor.id < b.actor.id; });
    return events;
}

namespace {
std::shared_ptr<void> attach_flipbooks(sim::Simulation& sim) {
    auto system = sim::declared("sprite.flipbooks");
    auto issues = std::make_shared<FlipbookIssues>();
    system.user = issues.get();
    system.main = [](ecs::World& w, const sim::Tick&, void* user) { step_flipbooks(w, *static_cast<FlipbookIssues*>(user)); };
    std::string error;
    if (sim.add(std::move(system), &error) == sim::kNoSystem) core::emit(core::Severity::Error, "renderer", error);
    return issues;
}
const schema::Registration registered{[] { sim::register_world_systems(&attach_flipbooks); }};

bool probe_flipbooks() {
    ecs::World w;
    const auto actor = w.create<SpriteAnimator, SpriteRenderer>();
    const auto key = w.create<SpriteFrame2D>();
    if (!ecs::set_parent(w, key, actor)) return false;
    auto& frame = *w.get<SpriteFrame2D>(key);
    frame.clip = schema::intern("idle");
    frame.marker = schema::intern("start");
    frame.sprite.id = 42;
    FlipbookIssues issues;
    step_flipbooks(w, issues);
    return w.get_read<SpriteRenderer>(actor)->sprite.id == 42 && sprite_events(w).size() == 1;
}
}  // namespace
}  // namespace jage::renderer
JAGE_TEST_SCENE_PROBE("flipbook", "renderer", &jage::renderer::probe_flipbooks);
