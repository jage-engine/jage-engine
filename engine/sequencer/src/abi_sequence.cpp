#include "jage/sequencer/player.hpp"

#include <cmath>
#include <map>

#include "jage/scripting/managed_call.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/sequencer/registry.hpp"
#include "jage/sequencer/simulation.hpp"

namespace jage::sequencer {
namespace {

using Json = core::json::Value;

struct Receiver {
    std::uint64_t cookie;
    JageSequenceNotifyFn notify;

    void send(Handle handle, std::uint32_t kind, std::string_view name = {}, std::string_view payload = {}) const {
        scripting::managed_call(notify, cookie, handle.world, handle.serial, kind, name.data(),
                                static_cast<std::uint32_t>(name.size()), payload.data(), static_cast<std::uint32_t>(payload.size()));
    }
};

struct Listener : Receiver {
    Handle handle{};
    ~Listener() { if (handle.valid()) send(handle, 4); }
};

bool read(const char* bytes, std::uint32_t length, Json& data) {
    core::json::ParseError error;
    return bytes && length && length <= kMaxDocumentBytes && core::json::parse({bytes, length}, data, error);
}

const Json& field(const Json& value, std::string_view key) {
    static const Json empty;
    const auto* found = value.find(key);
    return found ? *found : empty;
}

std::uint64_t play(JageWorld* sw, std::uint64_t asset, std::uint64_t director, double rate, std::int64_t start_ns,
                   std::uint32_t wrap, const char* bytes, std::uint32_t length, std::uint64_t cookie,
                   JageSequenceNotifyFn notify, std::uint64_t* out_world) {
    if (!sw || !out_world || !cookie || !notify || ((asset == 0) == (director == 0)) || !std::isfinite(rate) ||
        start_ns < 0 || wrap > static_cast<unsigned>(Wrap::Hold)) return 0;
    Json data;
    if (!read(bytes, length, data) || data.type() != core::json::Type::Object) return 0;
    auto& world = scripting::world_of(sw);
    Settings settings;
    settings.wrap = static_cast<Wrap>(wrap);
    settings.start_ns = start_ns;
    settings.rate = rate;
    settings.hold_input = field(data, "hold_input").as_bool();
    const auto& hidden = field(data, "hide_documents").as_array();
    for (const auto& entry : hidden) {
        if (entry.as_string().empty()) return 0;
        settings.hide_documents.push_back(entry.as_string());
    }
    const auto& bindings = field(data, "bindings").as_object();
    for (const auto& [name, id] : bindings) {
        if (name.empty() || id.type() != core::json::Type::Int) return 0;
        settings.bindings.push_back({name, ecs::Entity::from_id(id.as_uint())});
    }
    const auto listener = std::make_shared<Listener>();
    listener->notify = notify;
    listener->cookie = cookie;
    settings.signal = [listener](Handle h, std::string_view name, std::string_view payload) {
        listener->send(h, 0, name, payload);
    };
    settings.finished = [listener](Handle h, Result result) { listener->send(h, 1 + static_cast<unsigned>(result)); };
    settings.drop_holds = [listener](Handle h) { listener->send(h, 5); };
    auto& stage = Stage::of(world);
    if (field(data, "prepare").as_bool()) {
        if (director) return 0;
        listener->handle = stage.prepare(SequenceRef{asset}, std::move(settings));
    } else listener->handle = director ? stage.play(ecs::Entity::from_id(director), std::move(settings))
                                : stage.play(SequenceRef{asset}, std::move(settings));
    *out_world = listener->handle.world;
    return listener->handle.serial;
}

std::int32_t control(std::uint64_t world, std::uint64_t serial, std::uint32_t op, double speed, std::int64_t ns) {
    auto* stage = Stage::find(world);
    if (!stage) return 0;
    const Handle h{world, serial};
    switch (op) {
        case 0: return stage->pause(h, true);
        case 1: return stage->pause(h, false);
        case 2: return stage->seek(h, ns);
        case 3: return stage->skip(h);
        case 4: return stage->stop(h);
        case 5: return stage->rate(h, speed);
        case 6: return stage->advance(h, ns);
        default: return 0;
    }
}

std::uint32_t status(std::uint64_t world, std::uint64_t serial, std::int64_t* time, std::int64_t* duration, double* rate) {
    const auto* stage = Stage::find(world);
    if (!stage) return 0;
    const Handle h{world, serial};
    if (time) *time = stage->time(h);
    if (duration) *duration = stage->duration(h);
    if (rate) *rate = stage->rate(h);
    return static_cast<unsigned>(stage->state(h));
}

struct ActionSink {
    std::uint64_t cookie;
    JageSequenceActionFn call;
};

void dispatch(const ActionCall& call, void* user) {
    const auto& sink = *static_cast<const ActionSink*>(user);
    auto* world = call.world ? scripting::handle(*call.world) : nullptr;
    scripting::managed_call(sink.call, sink.cookie, world, call.world ? call.world->id() : call.handle.world, call.handle.serial,
        call.director.id(), static_cast<std::uint32_t>(call.phase), call.skipped ? 1u : 0u, call.local_ns, call.scope, call.clip,
        call.name.data(), static_cast<std::uint32_t>(call.name.size()), call.encoded.data(), static_cast<std::uint32_t>(call.encoded.size()));
}

std::uint64_t binding(std::uint64_t world, std::uint64_t serial, std::uint64_t director, std::uint32_t scope, const char* bytes, std::uint32_t n) {
    if (!bytes || !n || n > kMaxDocumentBytes) return 0;
    const std::string_view name{bytes, n};
    if (!serial) return simulation_binding(world, ecs::Entity::from_id(director), scope, name).id();
    const auto* stage = Stage::find(world);
    return stage ? stage->binding({world, serial}, name, scope).id() : 0;
}

std::int32_t action_source(std::uint64_t cookie, const char* bytes, std::uint32_t length, JageSequenceActionFn notify) {
    static std::map<std::uint64_t, ActionSink> sources;
    if (!cookie) return 0;
    const auto name = "C# " + std::to_string(cookie);
    if (!notify) {
        if (!sources.contains(cookie) || !remove_action_source(name)) return 0;
        sources.erase(cookie);
        return 1;
    }
    Json data;
    if (sources.contains(cookie) || !read(bytes, length, data) || data.type() != core::json::Type::Array) return 0;
    std::vector<std::vector<Parameter>> arguments;
    std::vector<ActionDecl> declarations;
    for (const auto& row : data.as_array()) {
        auto& parameters = arguments.emplace_back();
        const auto& inputs = field(row, "parameters").as_array();
        for (const auto& input : inputs) {
            const auto& kind = field(input, "kind");
            if (kind.type() != core::json::Type::Int || kind.as_uint() > static_cast<unsigned>(schema::Kind::AssetRef)) return 0;
            auto& param = parameters.emplace_back();
            param.name = field(input, "name").as_string();
            param.kind = static_cast<schema::Kind>(kind.as_uint());
            param.fallback = field(input, "default");
            param.doc = field(input, "doc").as_string();
            const auto& choices = field(input, "choices").as_array();
            for (const auto& choice : choices) param.choices.push_back(choice.as_string());
        }
        auto& action = declarations.emplace_back();
        action.name = field(row, "name").as_string();
        action.parameters = parameters;
        action.shape = field(row, "span").as_bool() ? Shape::Span : Shape::Instant;
        action.tier = field(row, "simulation").as_bool() ? Tier::Simulation : Tier::Presentation;
        action.on_skip = field(row, "always").as_bool();
    }
    auto& receiver = sources.emplace(cookie, ActionSink{cookie, notify}).first->second;
    if (add_action_source(name, declarations, dispatch, &receiver, Source::Managed)) return 1;
    sources.erase(cookie);
    return 0;
}

void subtitles(std::int32_t enabled, float scale, JageSequenceNotifyFn notify) {
    SubtitleSettings settings;
    settings.enabled = enabled != 0;
    settings.scale = scale;
    if (notify) settings.changed = [notify](std::string_view text, std::string_view speaker) {
        Receiver{0, notify}.send({}, 0, text, speaker);
    };
    set_subtitles(std::move(settings));
}

void provide(JageApi& table) {
    table.sequence_subtitles = &subtitles;
    table.sequence_input_held = []() -> std::int32_t { return scripting::bindings::screen_input_held(); };
    table.sequence_ready = [](std::uint64_t world, std::uint64_t serial) -> std::int32_t {
        auto* stage = Stage::find(world);
        return stage && stage->ready({world, serial});
    };
    table.sequence_release = [](std::uint64_t world, std::uint64_t serial, const char* bytes, std::uint32_t n) -> std::int32_t {
        auto* stage = Stage::find(world);
        return stage && bytes && n && n <= kMaxDocumentBytes && stage->release({world, serial}, {bytes, n});
    };
    table.sequence_play = &play;
    table.sequence_control = &control;
    table.sequence_status = &status;
    table.sequence_actions = &action_source;
    table.sequence_binding = &binding;
}

const bool registered = [] { scripting::provide(&provide); return true; }();

}  // namespace
}  // namespace jage::sequencer
