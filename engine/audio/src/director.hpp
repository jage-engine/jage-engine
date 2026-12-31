#pragma once
// The director's state on the game thread (Engine::Impl), shared by engine.cpp, music.cpp and the ECS systems.
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "chain.hpp"
#include "internal.hpp"
#include "jage/audio/voice_over.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/thread.hpp"

namespace jage::audio {

// The nearest static collider in the heard world: its listener's, without one the world attached last.
[[nodiscard]] bool world_ray(Vec3 origin, Vec3 direction, float max_distance, std::uint32_t mask, float& distance);

// The random numbers of sounds: the engine's Rng on streams of audio's own (manual 30, "Sound groups and voices").
inline constexpr std::uint64_t kRollSeed = 0x5EED;
inline constexpr std::uint64_t kRollStream = core::fnv1a64("audio.roll");
inline constexpr std::uint64_t kPlaylistStream = core::fnv1a64("audio.playlist");

// What a device's callback renders: the mixer once it is made, from the device's own thread, folded when the device's layout is another one.
struct CallbackTarget {
    std::atomic<Mixer*> mixer{nullptr};
    std::atomic<bool> inside{false};  // a callback is at work
    std::uint32_t speakers = 0;   // the device's channel mask, 0: the standard one of its count
    std::uint32_t folded_for = 0; // audio thread: the channel count `layout` was made for
    Fold layout{};
    std::vector<float> block;     // the mixer's frames before the fold
    dsp::Limiter limiter{};       // of a fold onto fewer speakers, which adds what the mixer's own limiter saw apart
};

// A device running with a mixer and a callback target of its own, made before the director takes them.
struct Output {
    std::unique_ptr<CallbackTarget> target;
    std::unique_ptr<Device> device;
    std::unique_ptr<ObjectRenderer> objects;  // one inside the callback; a device's own stays with it
    std::unique_ptr<Mixer> mixer;
    bool stands_in = false;  // the null device, which nobody asked for by name: the default output refused, ran no I/O or was lost
};

// How long an output has rendered nothing, in nanoseconds, how much of it outside a pause, and which such time of the engine it is.
struct Quiet { std::int64_t all = 0, ran = 0; std::uint32_t spell = 0; };

// A device that opens on a thread of its own while the director goes on without output (Engine::start_beside).
// Shared by the director and that thread: a stop leaves the thread to end alone and drop what it made.
struct BesideOpen {
    EngineDesc desc;
    Engine::OpenedFn opened;
    platform::ThreadHandle thread;
    std::mutex mutex;  // a cancel and the call of `opened` exclude each other
    std::atomic<bool> cancel{false}, done{false};
    bool ok = false, again = false;  // again: DeviceDesc::again
    bool stand_in = false;           // the null device in the place of a lost output
    bool look = false;               // DeviceDesc::look
    Output gone_output;              // that output, ended before the open: it may not stop soon, and an open may need its device
    Output out;
    std::string error;
};

// A parameter's value in a chain's entry, its mix and bypass by their indices.
[[nodiscard]] inline float effect_value(const EffectDesc& e, std::uint32_t param) {
    if (param == kEffectMix) return e.mix;
    if (param == kEffectBypass) return e.bypass ? 1.0f : 0.0f;
    return param < kMaxEffectParams ? e.values[param] : 0.0f;
}
// The same effects in the same places: a running chain takes the new values, nothing is built.
[[nodiscard]] bool same_structure(const std::vector<EffectDesc>& a, const std::vector<EffectDesc>& b);
// f(effect, parameter, value) for each value of `now` that differs from `before`, two chains of one structure.
template <class F>
void changed_values(const std::vector<EffectDesc>& before, const std::vector<EffectDesc>& now, F&& f) {
    for (std::uint32_t i = 0; i < now.size(); ++i)
        for (std::uint32_t p = 0; p < kMaxEffectParams + 2; ++p) {
            const std::uint32_t param = p < kMaxEffectParams ? p : (p == kMaxEffectParams ? kEffectMix : kEffectBypass);
            if (const float value = effect_value(now[i], param); effect_value(before[i], param) != value) f(i, param, value);
        }
}
inline constexpr double kFxRampSeconds = 0.05;  // an effect parameter set each frame spans the frame up to this long, as a bus volume

struct Engine::Impl {
    EngineDesc desc;
    std::unique_ptr<Device> device;
    std::unique_ptr<ObjectRenderer> objects;
    std::unique_ptr<Mixer> mixer;
    std::unique_ptr<Streamer> streamer;
    bool running = false;
    double time = 0;
    std::uint64_t pulled = 0;
    double pull_time = 0;
    std::uint32_t rate = 48000, channels = 2;
    std::uint64_t dropped_commands = 0;
    std::uint64_t clock_base = 0;    // the frames of the outputs before this one: the DSP clock goes on over a reopened device

    // buses: index is the BusId, 0 the master
    struct BusRec {
        BusDesc desc;
        std::int32_t parent = -1;
        float snapshot_db = 0, snapshot_lp = 0, snapshot_hp = 0;  // the transitions' state with the parameter layers over it
        float manual_db = 0, manual_lp = 0, manual_hp = 0;        // the transitions' state alone
        float from_db = 0, from_lp = 0, from_hp = 0, to_db = 0, to_lp = 0, to_hp = 0;
        bool mute = false, solo = false;
        float sent_gain = -1, sent_lp = -1, sent_hp = -1;
        float sent_game = -1;   // the gain's part outside the snapshots (volume, user volume, duck, mute, solo) last sent
        bool fresh = true;      // no gain sent since it was defined: the first one is reached within a block, not over a frame
        bool open = true;       // this frame: its own gain as the mixer gets it is above 0
        float duck_target = 1;  // the deepest envelope on this bus as a duck target
        float heard = 1;        // this frame: 0 when a bus of its chain is not open (muted, cut by a solo, at a silent snapshot, at volume 0)
        int voices = 0;
        float zone_db = 0, zone_lp = 0, zone_hp = 0;  // this frame: the listener's zones, folded (0 Hz: off)
        float send_chain = 1;   // this frame: the gains of its chain below the return bus, which a listener send carries
        // its effect chain (effects_director.cpp): the instance the mixer runs, built again when its structure changed
        EffectChain* chain = nullptr;
        bool chain_dirty = false;
        // an effect parameter a snapshot names: its own value (base), the transition over it as the snapshots' part and the share the own
        // value keeps, the value with the layers, what the mixer has
        struct FxBlend { float value = 0, own = 1; };
        struct FxParam { std::uint32_t effect = 0, param = 0; float base = 0; FxBlend from{}, to{}, manual{}; float value = 0, sent = 0; bool fresh = true; };
        std::vector<FxParam> fx;
    };
    struct BusGain { float game = 0, gain = 0; };  // the gain outside the snapshots, and the whole one the mixer gets
    std::vector<BusRec> buses;
    std::unordered_map<std::string, float> user_volumes;
    std::uint64_t user_serial = 0;
    bool topology_dirty = true;

    struct Envelope { BusId source = 0, target = 0; float duck_to = 0.3f, attack = 0, hold = 0, release = 0; float gain = 1, hold_left = 0; };
    std::vector<Envelope> envelopes;
    std::vector<std::uint8_t> active_buses;

    std::vector<Snapshot> snapshots;
    std::string active_snapshot;
    float transition = 0, transition_length = 0;

    // parameters by ParamId: the weather's first, then the game's
    struct ParamRec { ParameterDesc desc; float value = 0; bool weather = false; };
    std::vector<ParamRec> param_recs;
    std::vector<Engine::ParameterBlock> trace;
    double frame_dt = 0;                 // the last frame's seconds: the time a snapshot-driven bus change is ramped over, at most 50 ms
    bool snapshot_jump = false;          // a transition of 0 s this frame: its bus changes land within a block

    std::vector<SoundGroupDesc> groups;  // GroupId - 1
    std::vector<std::uint64_t> group_keys, group_plays;  // per group: its roll stream's key, its play calls since the start or reset
    std::map<std::string, GroupId, std::less<>> group_ids;
    std::unordered_map<GroupId, double> last_start;

    // why a voice holds no mixer voice: beyond its distance, beyond the real voice budget, at gain 0 (independent bits)
    static constexpr std::uint8_t kParkedDistance = 1, kParkedBudget = 2, kParkedSilent = 4, kParkedPending = 8, kParkedWindow = 16;  // pending: its clip is still deriving
    struct Voice {
        std::uint32_t generation = 0;
        void finish() {
            active = false;
            if (clip && clip->live && clip->live->generated) {
                clip->live->closing.store(true, std::memory_order_release);
                clip->live->fill = nullptr;
                clip->live->report_underrun();
            }
        }
        bool active = false;
        std::uint8_t parked = 0;
        float window_gain = 1;
        std::optional<float> arrival_db;
        std::uint16_t return_ms = 0;
        float silent_for = -1;  // seconds a real voice has been at gain 0 since the frame it fell there; -1: it is not
        GroupId group = 0;
        PlaybackParams params;
        BusId bus = 0;
        ClipRef clip;
        float variation_volume = 1, rolled_pitch = 1, volume_scale = 1, pitch_scale = 1;
        double started_at = 0, clock = 0;  // clock: seconds into the clip while virtual
        double passed = 0;                 // seconds of the whole loops before `clock` or before the slot's first frame
        Vec3 position{}, velocity{};
        float duck = 1, clarity = 1, clarity_target = 1;
        float current_gain = 0, lowpass = 0, distance_gain = 1, pitch = 1, audibility = 0;
        float own_lowpass = 0;          // PlayOptions::lowpass_hz; 0: off
        std::vector<EffectDesc> effects;  // its own chain
        bool effects_unsent = false;    // the ring was full: the chain is built again next frame
        int slot = -1;
        bool lifted = false;            // its output went: its clock is where the next one starts it, in the same frame
        double delay = 0;
        double pending_budget = 0;
        std::int64_t asked_ns = 0;      // the play call: a frame takes no more off the budget than has passed since
        bool held = false;              // played with PlayOptions::hold, not started yet
        double held_time = 0;           // the director's time of the held call
        bool fade_in = false;           // played with PlayOptions::fade_in, rises over kStopFade frames
        std::uint64_t at = 0;           // a held voice's mixer start frame from its call (0: the next block)
        std::int64_t issued_ns = 0;     // a held voice's call time, for the start latency
        bool music = false;
        VoiceCurve volume_curve = VoiceCurve::none(), pitch_curve = VoiceCurve::none();
        float param_gain = 1, param_pitch = 1;  // the curves at the director's values
        int object = -1;                // its place among the object renderer's, -1: it plays into its bus
        // rooms and portals (rooms.cpp)
        PathResult path{};              // its rooms and, in another room than the listener's, its path
        Vec3 member_at{}, path_at{};    // where its rooms and its path were last looked at
        std::uint64_t member_serial = 0, path_serial = 0;  // the room set and the tree they were looked at under
        std::uint64_t member_openings = 0;  // where the portals stood then
        double path_time = 0;           // the director's time of its last path: the oldest wait first
        bool path_valid = false;
        float room_audibility = 0;      // its own-room sends by their rooms' returns: heard through a room's reverb
    };
    LoudnessState window;
    void tick_window(double dt);
    void window_start(Voice& v);
    void measure_arrival(Voice& v, bool playing) const;
    void place_in_window(Voice& v);
    std::vector<Voice> pool;
    std::vector<std::uint32_t> order;  // the real voice budget's ranking, kept between frames
    std::uint32_t generation = 0;
    int max_voices = 32, real_voices = 64;

    struct SlotRec {
        bool used = false, stopping = false, stop_pending = false, measured = false;  // stop_pending: the ring was full, resent next frame
        bool music = false, window_stop = false;
        BusId bus = kMasterBus;
        std::uint32_t generation = 0;
        ClipRef clip;                 // a bed's part's own
        Stream* stream = nullptr;
        std::int64_t issued_ns = 0;
        std::uint8_t part = 0, parts = 1;  // a bed's parts lie in neighbouring slots; the first one stands for them all
        std::uint64_t at = 0;         // the mixer frame it was asked to start at, 0: the next block
        Quiet quiet{};                // the output's when it was asked for
        double start = 0;             // the clip's seconds at its first frame
        FadeCommand fade{};           // the last one asked for; fade_pending: the ring was full, resent next frame
        std::uint64_t fade_at = 0;
        bool fade_pending = false;
    };
    std::array<SlotRec, kMaxSlots> slots{};
    std::uint32_t slot_generation = 0;
    std::int64_t last_latency_ns = 0;

    Listener listener{};             // the one heard: `body` with the head pose on it
    Listener body{};                 // as set_listener gave it
    HeadPose head{};
    bool head_tracked = false;
    float listener_volume = 1.0f;
    bool has_listener = false, paused = false, binaural = false;
    std::uint8_t holds = 0;  // HoldReason bits
    float sent_master = -1;

    RayQueryFn ray_fn = nullptr;
    void* ray_user = nullptr;
    std::vector<OccluderBox> occluders;
    double next_occlusion = 0;
    std::uint32_t occlusion_cursor = 0;

    ProbeDesc probe{};
    std::vector<Vec3> fan;
    std::vector<ProbeRay> rays;
    std::uint32_t probe_cursor = 0;
    EnvironmentEstimate estimate{};
    std::uint64_t estimates = 0;
    bool has_estimate = false;
    float smoothed_decay = 0.2f, smoothed_level = -10000;
    // audio zones and reverb slots (zones.cpp; manual 30, "Audio zones", "Reverb slots")
    std::vector<ZoneState> zone_states;
    ZoneDepthFn zone_depth = nullptr;
    void* zone_depth_user = nullptr;
    std::uint64_t zone_world = 0;
    EnvironmentState env;
    struct ReverbSlot {
        SlotOwner owner = SlotOwner::Free;
        std::uint64_t entity = 0;
        bool releasing = false;
        bool fresh = true;              // owned since the last command: the mixer resets it before it runs
        dsp::ReverbParams params{}, sent{};
        bool sent_any = false;
        float send = 0;
        bool room = false;              // its owner is a room: the return carries the listener's share and the room's chain
        float ret[2][kMaxOutputChannels]{}, sent_ret[2][kMaxOutputChannels]{};
    };
    std::vector<ReverbSlot> reverb_slots;
    struct Send { std::uint8_t slot = 0; float weight = 0; };
    std::array<Send, kVoiceSends> listener_sends{};
    std::uint32_t listener_send_count = 0;
    struct Wanted { SlotOwner owner = SlotOwner::Free; std::uint64_t entity = 0; dsp::ReverbParams params{}; float weight = 0; std::uint32_t order = 0; int slot = -1; std::uint8_t tier = 0; };  // tier 1: a room away from the listener
    std::vector<Wanted> wanted;         // kept between frames
    std::vector<std::uint64_t> refused, refused_before;  // owners refused a slot this frame and the last
    struct ZoneLayer { std::uint32_t snapshot = 0; float weight = 0; };
    std::vector<ZoneLayer> zone_layers;  // this frame: the listener's zone snapshots as layers
    std::vector<float> layer_weights;    // this frame: each snapshot's weight from its curve and the zones
    struct Ambience { std::uint64_t entity = 0; GroupId group = 0; VoiceHandle voice{}; float silent_for = 0; bool seen = false; };
    std::vector<Ambience> ambiences;
    std::vector<std::uint64_t> zone_warned;  // hashes of (zone, issue) said once
    // rooms and portals (rooms.cpp; manual 30, "Rooms and portals")
    std::vector<PortalState> portal_states;
    std::vector<PortalSides> portal_sides;  // kept between frames: a portal's rooms looked up again only when it or a room moved
    std::uint64_t room_set_hash = 0, room_serial = 1, tree_serial = 1, tree_room_serial = 0, portal_edge_hash = 0, openings_hash = 0;
    bool tree_valid = false;
    Vec3 tree_listener_at{};
    std::uint32_t tree_listener_room = 0;
    struct RoomReturn { float gain = 0; Vec3 pan{}; float spread = 0; };
    std::vector<RoomReturn> room_returns;  // per room this frame: its best chain to the listener
    struct RoomDemand { std::uint64_t entity = 0; float value = 0; };
    std::vector<RoomDemand> room_demand, room_demand_next;  // last frame's and this frame's own-room sends by return
    std::vector<std::uint32_t> stale_paths;  // this frame: voices whose path waits, kept between frames

    // effect chains and impulse responses (effects_director.cpp)
    std::vector<EffectChainDesc> chain_descs;  // ChainId - 1
    std::vector<std::uint64_t> chain_serials;  // per chain: bumped by each define_chain
    struct SlotChain { std::uint32_t chain = 0; std::uint64_t serial = 0; EffectChain* live = nullptr; };
    std::array<SlotChain, kMaxReverbSlots> slot_chains{};
    struct IrLoad { std::mutex mutex; bool done = false; std::shared_ptr<const ImpulseResponse> result; };
    struct IrEntry { std::uint64_t asset = 0; std::string path; std::uint32_t rate = 0; std::shared_ptr<const ImpulseResponse> ir; std::shared_ptr<IrLoad> pending; std::uint32_t repeats = 0; std::int64_t repeat_ns = 0; };
    std::vector<IrEntry> irs;
    std::string project;             // the folder impulse responses load from (load_project_audio sets it)
    bool convolution = true;
    std::uint32_t slot_limit = kMaxReverbSlots;  // a quality tier's audio.reverb_slots
    BusId return_bus = 0;
    bool fx_dirty = true;            // the snapshots' effect parameters are gathered again
    void post_response_load(IrEntry& entry);  // on the clip worker
    [[nodiscard]] EffectChain* build_chain(const EffectChainDesc& desc, bool slot);
    [[nodiscard]] std::shared_ptr<const ImpulseResponse> impulse_response(const EffectDesc& e);  // null while it loads, and when it failed
    void give_response(const IrEntry& loaded);  // to every running chain that names it and runs the fallback
    [[nodiscard]] bool give_response(const IrEntry& loaded, const EffectChain& chain, std::uint8_t target, std::uint8_t index);
    [[nodiscard]] std::unique_ptr<EffectChain> make_voice_chain(const std::vector<EffectDesc>& effects, std::uint32_t width);  // null: none, or it could not be built
    [[nodiscard]] bool push_voice_chain(int slot, const std::vector<EffectDesc>& effects);  // built and sent, one per part; false when the ring is full
    void voice_effects(Voice& v, const std::vector<EffectDesc>& effects);                   // the new values, or the new chain, to its mixer voice
    void tick_chains();              // retired chains freed, dirty bus chains and slot chains built and sent
    void gather_fx();                // each bus's effect parameters some snapshot names
    void fx_transition(const std::vector<const Snapshot*>& chosen, const std::vector<float>& weights, float total);
    void tick_fx();                  // the transitions' and layers' values of those parameters
    [[nodiscard]] float fx_value(const BusRec& b, const BusRec::FxParam& f) const;
    void push_fx();                  // the moved ones to the mixer, ramped over the frame as bus volumes
    std::unique_ptr<Music> music;
    std::unique_ptr<VoiceOver> voice_over;
    std::vector<MusicTrackDesc> tracks;
    std::unordered_map<std::string, TrackId> track_ids;

    WavWriter capture;
    Engine::TapSink tap;
    std::vector<float> capture_scratch;
    std::function<float()> roll;  // a test's source of the three rolls; empty: the group's stream

    // object audio (manual 30, "Object audio"): which voice has which of the renderer's places
    struct ObjectRec { std::uint32_t voice = 0, generation = 0; double free_at = 0; };  // voice: the pool's index + 1; free_at: its last sound is out
    std::array<ObjectRec, kMaxObjects> object_recs{};
    std::uint32_t object_count = 0;  // the running renderer's places, 0: no renderer
    std::uint32_t object_places = 0;  // those it has at this moment
    bool own_head = false;           // object audio was asked for on a stereo output for headphones, or no renderer took it: the head model
    std::uint32_t speaker_choice = 0;  // the player's (set_speaker_channels), 0: all of the mixer's

    std::unique_ptr<CallbackTarget> callback_target;  // the running device's, freed after it stops
    std::shared_ptr<BesideOpen> reopen;               // the output that follows a changed, a missing or a lost endpoint
    double reopen_at = 0;                             // the director's time of the next try
    bool reopen_refused = false;                      // the last try was
    bool reopen_misfit = false;                       // it found another format than the running recording's
    bool stands_in = false;                           // the running output is the null device in an output's place (Output::stands_in)
    Quiet quiet{};                                    // the running output's
    std::uint64_t watched_callbacks = 0;              // its callbacks and the time when `quiet` was last counted
    std::int64_t watched_at = 0;
    Output gone_output;                               // the output the null device stands in for, until the next open ends it
    std::shared_ptr<BesideOpen> beside;
    std::atomic<bool> opening{false};

    Impl();
    ~Impl();
    void configure(const EngineDesc& d);
    void take_output(Output&& out);
    void take_beside();    // under the director's lock: a beside open that ended, its device taken or its failure said
    void cancel_beside();  // under the director's lock: a finished open is dropped, one in flight left to its thread
    void watch_output();   // counts `quiet`
    void tick_output();    // the output for a changed, a missing or a lost endpoint opened beside the running one and taken once it runs
    void open_again(bool stand_in);
    // Every voice and stem goes on where it was, after an output that went quiet where it would be by now. `left`: that output is lost and may
    // not stop soon; false when it renders again after all.
    bool move_output(Output&& out, bool left);
    void end_quiet() noexcept { quiet = {0, 0, quiet.spell + 1}; }
    [[nodiscard]] Quiet waited(const SlotRec& s) const noexcept;  // the part of it before the voice was asked for
    [[nodiscard]] double missed(int slot, bool pausable) const noexcept;  // seconds of that quiet a mixer voice has waited through
    static void run_clock(Voice& v, double seconds, double output_rate) noexcept;  // of a voice without a mixer voice; a one-shot ends with its clip
    void hear();           // `listener` from `body` and the head pose
    bool push(const Command& c);
    bool push_all(const Command* c, std::uint32_t n);  // all of them in one block, or none
    std::vector<Command>* gathered = nullptr;  // where push_all puts them while several starts are to fall into one block
    [[nodiscard]] std::uint64_t clock() const noexcept;
    [[nodiscard]] std::uint64_t frame_at(double delay) const noexcept;  // the mixer frame `delay` seconds from now
    [[nodiscard]] std::uint64_t ran() const noexcept;  // the music's clock: the frames rendered outside a pause
    // parameters
    void define_weather_parameters();
    void push_param(std::uint32_t index, bool jump, double seconds);
    [[nodiscard]] VoiceCurve voice_curve(const ParameterCurve& curve);  // defines an unknown parameter over the curve's x range
    [[nodiscard]] float curve_value(const VoiceCurve& c) const noexcept;
    [[nodiscard]] float parameter_value(std::string_view name) const noexcept;  // the director's value, 0 when unknown
    void tick_layers();                  // the parameter-weighted snapshots over the transitions' state
    void drain_trace();
    // mixer voices
    int start_slot(const ClipRef& clip, BusId bus, bool loop, bool pausable, std::uint64_t start_frame, std::uint64_t at, const VoiceParams& params, std::int64_t issued_ns,
                   const VoiceCurve& volume = VoiceCurve::none(), const VoiceCurve& pitch = VoiceCurve::none(), bool fade_in = false, bool is_music = false,
                   const std::vector<EffectDesc>* effects = nullptr);
    int give_back(int slot, std::uint32_t parts);  // slots whose start never left, their streams closed; -1
    void stop_slot(int slot, bool window_stop = false);
    [[nodiscard]] bool push_stop(int slot);
    void slot_params(int slot, const VoiceParams& params);
    void slot_fade(int slot, std::uint64_t at, float from, float to, std::uint32_t frames, bool drop = false);  // a music slot's (FadeCommand)
    bool push_fade(int slot);
    [[nodiscard]] double slot_origin(int slot) const noexcept;
    // The music's clock as an event names it goes on over the outputs, a mixer's own begins at 0.
    std::int64_t music_base = 0;
    [[nodiscard]] std::uint64_t music_frame(std::uint64_t mixer_frame) const noexcept { return mixer_frame + static_cast<std::uint64_t>(music_base); }
    [[nodiscard]] std::uint64_t music_mixer_frame(std::uint64_t frame) const noexcept { return static_cast<std::uint64_t>(std::max<std::int64_t>(0, static_cast<std::int64_t>(frame) - music_base)); }
    // a bed's common values (voice_params, stem_params) for one of its channels: gains[0] holds the levels of its left, right and centre
    // speakers, gains[1] the share of the clip heard from one place, per output
    [[nodiscard]] VoiceParams part_params(const VoiceParams& p, std::uint32_t parts, std::uint32_t part) const;
    [[nodiscard]] bool head_model() const noexcept { return binaural || own_head; }
    // objects
    [[nodiscard]] bool takes_object(const Voice& v) const;  // a 3D voice whose buses change nothing but its level
    void give_object(Voice& v, std::uint32_t index);        // the first free place, if there is one
    void drop_object(Voice& v) noexcept;                    // its place is free once its last sound is out
    void tick_objects();
    [[nodiscard]] bool slot_playing(int slot) const noexcept;
    [[nodiscard]] double slot_seconds(int slot) const noexcept;
    void poll_slots();
    // buses
    [[nodiscard]] float chain_authored(BusId b) const noexcept;
    [[nodiscard]] float chain_user(BusId b) const noexcept;
    [[nodiscard]] float chain_duck(BusId b) const noexcept;
    [[nodiscard]] float chain_snapshot(BusId b) const noexcept;
    [[nodiscard]] bool any_solo() const noexcept;
    [[nodiscard]] BusGain bus_gain(std::size_t bus, bool solo) const noexcept;  // one bus's share as push_buses sends it
    [[nodiscard]] float chain_heard(BusId b) const noexcept;                    // the chain open now, without the frame's tick_heard
    void tick_heard();
    void tick_ducking(double dt);
    void tick_snapshots(double dt);
    void push_buses();
    void push_master();
    // voices
    void start_voice(std::uint32_t index, double start_time);
    void hold_voice(Voice& v, const PlayOptions& options);
    [[nodiscard]] bool release_hold(std::uint32_t index);  // a held voice placed: false when it ended without a mixer voice
    void keep_clock(Voice& v) noexcept;  // the slot's position into the voice, before its release
    void release_voice(Voice& v, bool window_stop = false);
    void update_voice(Voice& v, std::uint32_t index, double dt, bool occlusion_round);
    // false while the voice's clip derives (the voice waits parked, its clock standing) or after it failed (the voice ends)
    std::set<std::string, std::less<>> dropped_shots;
    void drop_shot(const Clip& clip);
    bool settle_clip(Voice& v, double dt, bool& just_settled);
    void tick_silence(Voice& v, double dt);  // gain 0 for the hold parks a real voice; above 0 it may return
    // the nearest hit of the occluder boxes and the registered ray query
    [[nodiscard]] bool cast(Vec3 origin, Vec3 direction, float max_distance, std::uint32_t mask, float& distance) const;
    [[nodiscard]] VoiceParams voice_params(const Voice& v) const;
    [[nodiscard]] bool reserve(const SoundGroupDesc* group, int priority, std::uint32_t& index);
    [[nodiscard]] bool full(const SoundGroupDesc* group) const noexcept;  // a reserve would have to steal: the pool's cap or the group's limit
    void tick_environment(double dt);   // the probe's estimate and its reverb
    void tick_zones();                  // the listener's fold: bus filters and volumes, snapshot layers
    void tick_slots();                  // reverb slots: owners, parameters, the listener's sends
    void zone_issue(std::uint64_t entity, std::string_view what);  // a Warning once per zone and issue, kept in env.issues
    void check_zone_names(ZoneState& z, bool report);  // turns off a behaviour whose bus, snapshot or group resolves to nothing; `report`: zone_issue
    [[nodiscard]] BusId bus_by_hash(schema::StringId id) const noexcept;  // empty: master; 0xFFFFFFFF when unknown
    void tick_rooms();                  // rooms, portals, the listener's room, the portal tree, the rooms' returns
    void build_tree();                  // the two shortest chains per room from the listener's room within portal_depth
    void tick_paths();                  // the budgeted path updates of voices whose path is stale, the oldest first
    void portal_issue(std::uint64_t entity, std::string_view what);
    void voice_membership(Voice& v);
    void voice_path(Voice& v);
    // a voice's sends: its own rooms' and the listener's reverbs, the three largest, ties to the lower slot
    std::uint32_t voice_sends(const Voice& v, float base, float spatial_gain, std::array<Send, kVoiceSends>& out) const;
    [[nodiscard]] bool room_slot(std::size_t slot) const noexcept;  // the slot's owner is a room
    [[nodiscard]] bool in_away_room(Vec3 point) const;  // a room other than the listener's holds the point: its reverb may carry a far sound
    void map_kept(Vec3 (*map)(void* user, Vec3 point), void* user);  // a floating origin moved: the kept positions into the frame of now
    void drain_capture();
};

// Each room's share at the listener: its reverb's weight in the fold there, or an opening's shares of its two sides.
void share_listener_rooms(EnvironmentState& env);
// The zones' ambience loops at the listener's fold: started, followed by their weight, stopped kSilentHold after it reached 0.
void tick_ambience(Engine& e, double dt);
// Re-applies the active quality tier's audio limits, or the loaded project's defaults when none stands, to the singleton engine.
void apply_active_audio_limits(const EngineDesc& base);

}  // namespace jage::audio
