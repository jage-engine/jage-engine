#pragma once
#include "world_tracks.hpp"
#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/animation/override.hpp"
#include "jage/animation/tools.hpp"
#include "jage/scene/transform.hpp"
#include "jage/sequencer/audio.hpp"
#include "jage/renderer/camera.hpp"
#include "jage/sequencer/camera.hpp"

namespace jage::sequencer::detail {

struct Shot {
    Entity entity{};
    Time begin = 0, end = 0, offset = 0;
    tween::Ease ease = tween::Ease::Linear;
    tween::KeyTrack fov, focus, roll;
    bool hold = false;
};

struct Shots {
    std::vector<Shot> clips;
    Time blend_in = 0, blend_out = 0, skip_blend = 0, fade_in = 0, fade_out = 0;
    tween::Ease ease = tween::Ease::Linear;
    float aspect = 0;
    bool listener = false, skipped = false;
    Time skipped_ns = 0, since_skip = 0;
    renderer::ViewOverride outgoing{};
};

struct Take {
    Time begin = 0, end = 0, offset = 0;
    animation::PoseClip sample;
    tween::Ease ease = tween::Ease::Linear;
};

struct PoseTrack {
    Entity entity{};
    Time end = 0;
    std::uint64_t id = 0;
    std::vector<Take> clips;
    std::vector<animation::PoseClip> samples;
    bool hold = false, warned = false, checked = false;
};

// The takes a sequence names, read by a job; `done` hands them to the thread that plays.
struct ClipReads {
    std::vector<std::uint64_t> ids;
    std::vector<animation::ProjectTake> takes;
    std::vector<animation::Clip> clips;
    std::vector<std::string> failures;
    std::atomic<bool> done{false}, stop{false};
};

struct UiPlayback;
inline constexpr Time kDefaultWaitNs = 30'000'000'000;
struct Wait {
    enum class Condition { Custom, Scene, Chunks } condition = Condition::Custom;
    Time at = 0, timeout = 0;
    std::string name;
    Entity entity{};
    bool released = false, warned = false;
};

struct Playback {
    World& world;
    Handle handle;
    Settings settings;
    std::shared_ptr<UiPlayback> ui;
    Evaluator evaluator;
    Shots shots;
    std::vector<Track> tracks;
    std::vector<PoseTrack> poses;
    std::vector<Entity> owned;
    State state = State::Playing;
    Time position = -1, duration = 0;
    std::vector<Wait> waits;
    std::vector<Binding> panels;
    std::vector<std::vector<Binding>> scopes;
    std::vector<std::uint64_t> models;
    std::shared_ptr<ClipReads> reads;
    const streaming::Residency* residency = nullptr;
    std::uint64_t group = 0;
    std::size_t cursor = 0;
    Time elapsed = 0;
    bool holds_applied = false;
    bool started = false, sampling = false, bound = false, cover = false, waiting = false;
    void preload(std::span<const Binding> bindings);
    ~Playback() { if (reads) reads->stop.store(true, std::memory_order_relaxed); unpin(); }
    void preload_clips();
    bool clips_read();
    void unpin();
    bool ready();
    void begin();
    void rewind_waits(Time time);
    bool blocked(Time to, Time delta, Time real = 0);
    bool release_wait(std::string_view name);
    void drop_holds();
    std::vector<std::string> latched;
    Time waited = 0;
    std::uint64_t cycle = 0;
    double remainder = 0;
    bool scaled = true, notified = false, audio_clock = false, preview_step = false;
    AudioTrack* master = nullptr;
    std::int64_t writes = 0, evaluated = 0;
    const std::uint64_t* gate = nullptr;
    [[nodiscard]] bool lingers() const;

    Playback(World& w, Handle h, Settings s) : world(w), handle(h), settings(std::move(s)) {}
    bool prepare(const Document& doc);
    void move(Time to, Move mode);
    void evaluate(Track& track, Interval interval);
    void release(Track& track);
    bool bind_ui(const Json& item, Entity target, Time begin, Time end, Time skip);
    void hold_ui(std::span<const Binding> bindings);
    void move_ui(Time time, Move mode);
    void refresh_subtitles();
    void release_ui(bool stop);
    void finish(Result result);
    void destroy();
    void suspend_audio();
    void advance(Time delta, Time real);
};

struct Brain {
    explicit Brain(World& world);
    ecs::Query cameras;
    Time elapsed = 0;
    schema::StringId camera_state{};
    struct Output {
        std::uint64_t last_camera = 0, last_handle = 0;
        Time last_begin = -1;
        renderer::ViewOverride displayed{};
        renderer::ViewOverride blend_from{};
        renderer::ViewOverride damped{};
        Time blend_at = 0, blend_duration = 0;
        Time damp_at = 0;
        std::uint64_t damp_camera = 0;
        std::uint64_t blend_from_camera = 0;
        bool returning = false;
    };
    std::unordered_map<std::uint64_t, Output> outputs;
    struct Impact {
        Entity camera{};
        schema::Vec3 translation{}, rotation{};
        Time begin = 0, duration = 0;
        std::uint32_t seed = 0;
    };
    std::vector<Impact> impacts;
    renderer::ViewOverride view(World& world, const Stage& stage, const renderer::ExtractedCamera& gameplay,
                                float aspect, bool frame, std::span<const std::shared_ptr<Playback>> plays, bool consume);
};

bool allow_write(const Playback& play, Track& track);
bool load(const Settings& settings, SequenceRef ref, Document& out);
Entity prefab_template(World& world, std::uint64_t id, std::shared_ptr<const void>& keep);
void warn(std::string message);
void fail(std::string message);

}  // namespace jage::sequencer::detail
