#pragma once
// Shared between the director (game thread), the mixer (audio thread) and the streamer: clips, streams, commands, feedback.
#include <array>
#include <atomic>
#include <functional>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "jage/audio/audio.hpp"
#include "jage/audio/director_lock.hpp"
#include "jage/audio/layout.hpp"
#include "jage/audio/objects.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

struct OpusDecoder;

namespace jage::audio {

// assets/<relative> and the manifest of `project`, checked through the held project root when it is that folder's (manual 30).
[[nodiscard]] bool project_asset_file(std::string_view project, std::string_view relative, std::string& full, std::string& error);
[[nodiscard]] bool project_manifest_file(std::string_view project, std::string& full, std::string& error);
// The source file of a clip as a document names it, by asset id or by its path under assets/.
[[nodiscard]] bool clip_source_file(std::string_view project, std::string_view ref, std::string& file, std::string& error);

void prepare_source_cache(std::string_view project, std::string dir);
[[nodiscard]] std::shared_ptr<assets::DerivationCache> source_cache(std::string_view dir);
void clear_clip_prewarm();
[[nodiscard]] ClipRef find_prewarmed_clip(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy);
[[nodiscard]] bool find_prewarmed_group(std::string_view project, std::uint64_t asset_id, SoundGroupDesc& out);
[[nodiscard]] bool find_prewarmed_chain(std::string_view project, std::uint64_t asset_id, EffectChainDesc& out);
[[nodiscard]] std::string pending_clip_name(const Clip& clip);
[[nodiscard]] ClipRef load_script_asset_async(std::string_view project, std::uint64_t asset_id, bool resident = false);
[[nodiscard]] std::optional<ClipPolicy> loaded_clip_policy(std::string_view project);
[[nodiscard]] ClipRef queue_clip_read(std::string_view project, std::string_view path, std::function<ClipRef(std::string&)> read);

class ClipLoadBatch {
public:
    [[nodiscard]] ClipRef load(std::string_view project, std::uint64_t asset_id, const ClipPolicy& policy, std::string& error);
private:
    std::string project_;
    std::shared_ptr<const assets::Manifest> manifest_;
};

constexpr std::uint32_t kMaxBlock = 512;
constexpr std::uint32_t kMaxSlots = 256;
constexpr std::uint32_t kMaxPool = 1024;
constexpr std::uint32_t kWindow = 1024;        // decoded source frames a mixer voice keeps
constexpr std::uint32_t kAdpcmSeekStep = assets::kAdpcmSeekFrames; // frames between ADPCM decoder states
constexpr std::uint32_t kItdLine = 64;         // frames of the binaural delay lines
constexpr std::uint32_t kStopFade = 128;       // frames a stop fades over
constexpr std::uint32_t kMaxClipChannels = 2;   // a mixer voice's; a bed of 6 or 8 channels is as many mono clips (Clip::parts)
constexpr std::uint32_t kMaxBedParts = 8;
constexpr std::uint32_t kOpusMaxPacketFrames = 5760;  // the most frames one Opus packet decodes to, 120 ms at 48 kHz
constexpr std::int64_t kFirstCallbackNs = 2'000'000'000;  // a started device that has not mixed by then runs no I/O

struct ImaState { int predictor = 0, index = 0; };
int ima_decode(ImaState& s, std::uint8_t code) noexcept;

// A clip a worker still derives: `clip` (or `error`) once `done`; the director and the loads read it under `mutex`.
struct ClipPending {
    std::mutex mutex;
    std::condition_variable finished;
    bool done = false;
    ClipRef clip;
    std::string error;
    ClipInfo facts;       // the header's, once the job probed a source the caller did not read
    bool probed = false;
    std::string resolved_name;  // the manifest path's file name once resolved off-frame
};
// The clip's channels, rate and frames as a script reads them: the made clip's, or a deriving clip's header facts.
[[nodiscard]] ClipInfo clip_facts(const Clip& clip);

struct Stream;
class Clip {
public:
    Clip() = default;
    ~Clip();
    Clip(const Clip& other);
    Clip& operator=(const Clip&) = delete;
    std::uint64_t charged = 0;
    ClipInfo info;
    std::shared_ptr<Stream> live;
    std::shared_ptr<ClipPending> pending;      // set on a clip that is still deriving: its info is empty, the mixer never sees it
    std::vector<std::uint8_t> data;            // PCM16, IMA ADPCM nibbles, float, or Opus packets with 16-bit length prefixes
    std::vector<std::array<ImaState, 2>> seek; // ADPCM: the decoder state at every kAdpcmSeekStep frames
    std::vector<std::uint32_t> packets;        // Opus: offset of each packet's length prefix
    std::uint32_t preskip = 0;                 // Opus: frames to drop at the start
    std::shared_ptr<const platform::MappedFile> mapped;  // VorbisStream / WavStream: immutable mapped source file
    assets::WavLayout wav_layout{};            // WavStream: immutable parsed chunk layout
    std::int32_t channel = -1;                 // VorbisStream / WavStream: the one channel of the file it plays; -1: the file folded to info.channels
    std::vector<ClipRef> parts;                // a bed: one mono clip per channel in WAVE order, which hold its samples; `info` names them all
};

// A stream's decoded frames between the streamer (writer) and one mixer voice (reader).
struct Stream {
    ~Stream();
    ClipRef clip;
    OpusDecoder* decoder = nullptr;
    std::unique_ptr<assets::VorbisStream> vorbis;
    std::vector<float> ring;                   // capacity frames times channels
    std::uint32_t capacity = 0, channels = 0;
    std::atomic<std::uint64_t> written{0}, read{0};
    std::atomic<std::uint64_t> end{UINT64_MAX};// stream frames that exist: set when a non-looping stream reached its end
    std::atomic<bool> priming{false};
    bool generated = false;
    AudioGenerator fill;  // director: a generator whose voice has not started
    bool warned = false;  // director only
    std::atomic<std::uint64_t> dry_spells{0};
    void report_underrun();
    std::atomic<bool> closing{false};
    std::atomic<bool> released{false};         // the streamer let go of it
    bool loop = false;
    std::uint64_t next_frame = 0;              // streamer: the next clip frame it decodes
    std::uint32_t packet = 0, drop = 0;        // streamer: next packet, frames still to drop
    std::uint64_t pass_start = 0;              // streamer: `written` when the pass over the packets began
    bool whole_pass = false;                   // streamer: the pass began at the first packet
    std::uint32_t loop_frames = 0;             // streamer: a complete loop retained in the ring
    std::vector<std::int16_t> scratch;
    std::vector<float> float_scratch;
    [[nodiscard]] bool prepare();
    [[nodiscard]] bool decode_some(std::uint32_t max_frames);  // streamer thread
};

enum class CommandType : std::uint8_t { Start, Stop, WindowStop, Params, Bus, Topology, Slot, Master, Pause, Seek, Param, EffectParam, Chain, Fade };
class EffectChain;

// A sound group's curve as a mixer voice evaluates it each block: the parameter by index, trivial as a command's union member.
struct VoiceCurve {
    std::int8_t param;                   // -1: none
    std::uint8_t count;
    float x[kMaxCurvePoints], y[kMaxCurvePoints];
    [[nodiscard]] static VoiceCurve none() noexcept { VoiceCurve c{}; c.param = -1; return c; }
    [[nodiscard]] bool bound() const noexcept { return param >= 0 && count > 0; }
    [[nodiscard]] float evaluate(float v) const noexcept;
};

struct VoiceParams {
    float gains[2][kMaxOutputChannels];  // per source channel to every output channel
    double step;                         // source frames per output frame
    float lowpass_hz;                    // 0: off
    float send[kVoiceSends];             // gains into reverb slots
    std::uint8_t send_slot[kVoiceSends]; // the slot of each send
    float delay[2];                      // binaural: seconds per ear
    float shadow_hz[2];
    bool binaural;
    std::uint8_t object;                 // an object's place + 1, 0: none; then `delay` and `shadow_hz` are its x, y, z and level
    std::uint16_t return_ms;             // first parameters of a voice returning through the loudness window
};

// fade_in: a start that is not at the clip's first frame rises over kStopFade frames, the mirror of a stop
// part, parts: a bed's channel and their number, in as many neighbouring slots; 0 of 1 for any other voice; music: `at` is a frame of Mixer::ran
struct StartCommand { const Clip* clip; Stream* stream; std::uint64_t start_frame; std::uint8_t bus; bool loop; bool pausable; bool fade_in; std::uint8_t part; std::uint8_t parts; bool music; std::int64_t issued_ns; VoiceCurve volume, pitch; };
static_assert(sizeof(StartCommand) <= 176);  // the flags sit in the padding: the ring of 8192 commands keeps its size
struct BusCommand { std::uint8_t bus; bool snap; float gain, lowpass_hz, highpass_hz; };  // the gain reached at `at` (0: the block's end); snap: at once
struct ParamCommand { std::uint8_t index; bool jump; float value; };            // reached at `at`, ramped per block; `jump` sets it at once
struct TopologyCommand { std::int8_t parent[kMaxBuses]; std::uint8_t count; };
// A reverb slot: its parameters (set only when `set`), the return matrix from its stereo output to the outputs, and the return bus.
struct SlotCommand { std::uint8_t slot; std::uint8_t bus; bool set; bool reset; dsp::ReverbParams params; float ret[2][kMaxOutputChannels]; };
// A parameter of a bus's (target 0), a slot's (1) or a voice's (2, the command's slot and generation) chain: `effect` its place, reached at `at`.
struct EffectParamCommand { std::uint8_t target; std::uint8_t index; std::uint8_t effect; std::uint32_t param; float value; };
// A structural change: the new chain (null: none, a slot's FDN) swapped in at the block's start with a crossfade of one block; a voice's
// (target 2) first one comes before its Start. With `effect` 0 or more `chain` only carries that effect's loaded response to the running one.
struct ChainCommand { std::uint8_t target; std::uint8_t index; EffectChain* chain; std::int32_t effect; };
struct MasterCommand { float gain; };
struct PauseCommand { bool paused; };
struct SeekCommand { std::uint64_t frame; };
// An equal-power fade over `frames` from `at`, a frame of Mixer::ran, on; from below 0: from the level it finds there. A later one replaces
// one that has not begun. drop: only that, and a fade that has begun turns back to `to`.
struct FadeCommand { float from, to; std::uint32_t frames; bool drop; };

struct Command {
    CommandType type = CommandType::Params;
    std::uint16_t slot = 0;
    std::uint32_t generation = 0;
    std::uint64_t at = 0;                // mixer frame it takes effect at; 0: the next block
    union {
        StartCommand start;
        VoiceParams params;
        BusCommand bus;
        TopologyCommand topology;
        SlotCommand slot_cmd;
        MasterCommand master;
        PauseCommand pause;
        SeekCommand seek;
        ParamCommand param;
        EffectParamCommand effect;
        ChainCommand chain;
        FadeCommand fade;
    };
    Command() noexcept : params{} {}
};
static_assert(sizeof(Command) <= 192 && (sizeof(void*) != 8 || sizeof(Command) == 192));  // the ring of 8192 commands: at most 1.5 MiB

// Single producer, single consumer, fixed capacity: the director pushes, the audio thread pops.
template <typename T, std::uint32_t N>
class SpscRing {
public:
    bool push(const T& v) noexcept {
        const std::uint32_t h = head_.load(std::memory_order_relaxed);
        if (h - tail_.load(std::memory_order_acquire) == N) return false;
        items_[h % N] = v;
        head_.store(h + 1, std::memory_order_release);
        return true;
    }
    // All of them or none; the consumer sees them together, so what they start or change falls into one block.
    bool push_all(const T* v, std::uint32_t n) noexcept {
        const std::uint32_t h = head_.load(std::memory_order_relaxed);
        if (N - (h - tail_.load(std::memory_order_acquire)) < n) return false;
        for (std::uint32_t i = 0; i < n; ++i) items_[(h + i) % N] = v[i];
        head_.store(h + n, std::memory_order_release);
        return true;
    }
    bool pop(T& v) noexcept {
        const std::uint32_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;
        v = items_[t % N];
        tail_.store(t + 1, std::memory_order_release);
        return true;
    }
private:
    std::array<T, N> items_{};
    std::atomic<std::uint32_t> head_{0}, tail_{0};
};

// What the audio thread reports per mixer voice.
struct SlotFeedback {
    std::atomic<std::uint32_t> started{0};     // the generation whose first frame was rendered
    std::atomic<std::uint32_t> ended{0};       // the generation that finished or stopped
    std::atomic<std::uint64_t> position{0};    // clip frame at the end of the last block
    std::atomic<std::int64_t> end_output_ns{0};
    std::atomic<std::uint64_t> absolute_frame{0};
    std::atomic<std::uint32_t> clock_generation{0};
    std::atomic<std::int64_t> start_output_ns{0};
    std::atomic<std::int64_t> issued_ns{0};
    std::atomic<double> origin{0};             // music: the frame of Mixer::ran its clip's first frame falls on
};

struct BusFeedback {
    std::atomic<float> peak{0}, rms{0};
};
// A reverb slot's meters; busy: fed, or with sound still on its way through its delays.
struct ReverbFeedback : BusFeedback {
    std::atomic<bool> busy{false};
};
static_assert(sizeof(VoiceParams) <= 112);  // three sends: 16 bytes over the one send

// An object of the last block: where it was and how loud.
struct ObjectFeedback {
    std::atomic<float> x{0}, y{0}, z{0}, peak{0};
    std::atomic<bool> active{false};
};

// The audio thread's state; only it touches the members below `fb`.
class Mixer {
public:
    Mixer(std::uint32_t rate, std::uint32_t channels, std::uint32_t reverb_slots = 4);
    ~Mixer();
    Mixer(const Mixer&) = delete;
    Mixer& operator=(const Mixer&) = delete;
    void render(float* out, std::uint32_t frames, std::int64_t output_ns) noexcept;
    void place_for_test(std::uint32_t slot, std::uint64_t stream_frame) noexcept;  // a started voice reads on from this stream frame
    void set_objects(ObjectRenderer* renderer);  // before the first block: object voices go to it
    [[nodiscard]] ObjectRenderer* objects() const noexcept { return objects_; }

    SpscRing<Command, 8192> commands;
    std::array<SlotFeedback, kMaxSlots> fb{};
    std::array<BusFeedback, kMaxBuses> bus_fb{};
    std::array<ReverbFeedback, kMaxReverbSlots> slot_fb{};  // each slot's output meters
    BusFeedback master_fb{};
    std::array<ObjectFeedback, kMaxObjects> object_fb{};
    std::atomic<std::uint64_t> clock{0};       // frames rendered
    std::atomic<std::uint64_t> ran{0};         // the frames of them outside a pause: the music's clock
    std::atomic<std::uint64_t> callbacks{0}, stream_underruns{0};
    // the last callback's first frame and when it began (now_ns), under a sequence count the director reads them by
    std::atomic<std::uint32_t> block_seq{0};
    std::atomic<std::uint64_t> block_frame{0};
    std::atomic<std::int64_t> block_ns{0};
    std::atomic<std::int64_t> mix_ns{0}, mix_total_ns{0};
    std::atomic<std::uint32_t> load_permille{0};
    // capture of the master output: the audio thread writes, the director drains
    std::vector<float> capture_ring;
    std::atomic<std::uint64_t> capture_written{0}, capture_read{0};
    std::atomic<std::uint64_t> capture_dropped{0};  // samples a full ring left out: the drain gives them back as silence
    std::atomic<std::uint32_t> speaker_channels{0};
    std::atomic<bool> capture_on{false};
    // the parameters at the end of the last block, and every block's while tracing (the director drains the ring)
    std::array<std::atomic<float>, kMaxParameters> param_fb{};
    std::vector<Engine::ParameterBlock> trace_ring;
    std::atomic<std::uint64_t> trace_written{0}, trace_read{0};
    std::atomic<bool> trace_on{false};
    // chains the mixer swapped out, handed back for the director to free; the structural swaps since the start
    SpscRing<EffectChain*, 256> retired;
    std::atomic<std::uint64_t> chain_swaps{0};
    std::uint32_t rate, channels, reverb_slots;

private:
    struct Voice;
    struct Bus;
    struct Slot;
    struct Param { float value = 0, target = 0; std::uint64_t at = 0; };
    void apply(const Command& c) noexcept;
    void advance_params(std::uint32_t frames) noexcept;
    void render_block(float* out, std::uint32_t frames, std::int64_t output_ns) noexcept;
    void render_voice(Voice& v, std::uint32_t slot, std::uint32_t frames, std::int64_t output_ns) noexcept;
    void render_slots(std::uint32_t bus, std::uint32_t frames) noexcept;
    void hold_bed(std::uint32_t slot) noexcept;  // a streamed bed's parts read no further in this block than the shortest of their rings
    void begin_objects(std::uint32_t frames) noexcept;
    void finish_objects(float* master, std::uint32_t frames) noexcept;
    [[nodiscard]] const float* with_objects(const float* master, std::uint32_t frames) noexcept;  // the master with the external objects panned in
    // the buffer of an object in this block, silent until its first voice adds to it
    [[nodiscard]] float* object_samples(std::uint32_t object, std::uint32_t frames) noexcept;
    void retire(EffectChain* chain) noexcept;
    void take_chain(Voice& v, std::uint32_t generation, EffectChain* chain) noexcept;
    void drop_chain(Voice& v) noexcept;
    // the voice's block in fx_dry_ through its chain, in place; what its reverbs hear of it, stereo (`heard`: some reverb does)
    [[nodiscard]] const float* run_chain(Voice& v, std::uint32_t frames, bool heard, std::uint64_t frame) noexcept;
    EffectChain* retire_list_ = nullptr;  // retired chains waiting for a place in the ring, linked by EffectChain::next
    bool refill(Voice& v) noexcept;
    std::vector<Voice> voices_;
    std::vector<Bus> buses_;
    std::array<std::uint8_t, kMaxBuses> order_{};
    std::uint32_t bus_count_ = 1;
    std::vector<Slot> slots_;
    dsp::Limiter limiter_{};
    float master_gain_ = 1, master_target_ = 1;
    bool silent_ = true;  // the last block held no sound before the master's gain
    bool paused_ = false;
    std::uint32_t pause_left_ = 0;  // frames a pause still fades over, the whole fade once sound ran that long
    std::uint64_t frame_ = 0, ran_ = 0;
    std::array<Param, kMaxParameters> params_{};
    std::array<float, kMaxBlock * 2> fx_dry_{}, fx_old_{}, fx_send_{}, fx_send_old_{};  // a chained voice's block, and its swap's old side
    Fold choice_{};                   // the player's speaker choice, folded in the master stage
    std::uint32_t choice_for_ = 0;
    ObjectRenderer* objects_ = nullptr;
    bool objects_external_ = false;
    std::vector<float> object_samples_, object_capture_;
    dsp::Limiter capture_limiter_{};  // of a capture that gets the external objects panned in
    std::uint32_t object_used_ = 0;   // bits: the objects with a buffer in this block
    std::array<Vec3, kMaxObjects> object_from_{}, object_to_{};
    std::array<float, kMaxBuses> chain_from_{}, chain_to_{};  // each bus's gain down to the output at the block's two ends
    ObjectBlock object_block_{};
};

// The generators of one streamer and the thread that runs them (procedural.cpp); it outlives the streamer while a callback runs.
struct GeneratorFeed;
[[nodiscard]] std::shared_ptr<GeneratorFeed> make_generator_feed();
void stop_generators(GeneratorFeed& feed) noexcept;  // waits for no callback
[[nodiscard]] std::size_t generators_running(const GeneratorFeed& feed) noexcept;
// The clip a generator's voice plays: its stream at the mixer's rate.
[[nodiscard]] ClipRef generator_clip(std::shared_ptr<Stream> stream, std::uint32_t rate);

// The streamer: one thread that keeps every Opus stream's ring filled.
class Streamer {
public:
    Streamer();
    ~Streamer();
    Stream* open(ClipRef clip, std::uint64_t start_frame, bool loop) JAGE_LIFETIMEBOUND;
    void generate(const std::shared_ptr<Stream>& stream, std::uint32_t rate);  // a voice starts: its generator, unless it runs already
    void close(Stream* s);                                                 // the mixer voice already let go
    std::atomic<bool> hold_for_test{false};
    void collect();                                                        // frees closed streams the streamer released
    void wait_offline();
    void stop();
    [[nodiscard]] std::size_t count() const;
private:
    static void main(void* self);
    void run();
    std::mutex mutex_;
    std::condition_variable wake_, filled_;
    bool refill_ = false, stopped_ = false;
    std::shared_ptr<GeneratorFeed> feed_;
    std::vector<std::unique_ptr<Stream>> streams_;
    std::atomic<std::size_t> count_{0};
    std::atomic<bool> quit_{false};
    platform::ThreadHandle thread_{};
};

// A job for the clip worker's thread, run in the order asked for (an impulse response's load).
void post_clip_job(std::function<void()> job);
// Tests: a new clip worker for the loads after it, whose thread does not start when `fail_start`.
void restart_clip_worker_for_test(bool fail_start);
// Tests: hold the clip worker before running queued jobs until released, so a pending derive is deterministic.
void hold_clip_worker_for_test(bool hold);
// Tests: the clip worker sleeps this long before each job, a slow loader; 0 ends it.
void delay_clip_worker_for_test(std::int64_t ns);

// Seeks a clip's ADPCM, PCM or float data: fills `out` with `frames` frames from `frame` (wrapping when `loop`); returns frames that existed.
std::uint32_t read_memory(const Clip& clip, std::uint64_t& frame, ImaState* ima, bool& ima_valid, float* out, std::uint32_t frames, bool loop) noexcept;

// Writes the master output into a WAV file in chunks the director drains.
class WavWriter {
public:
    bool open(const std::string& path, std::uint32_t rate, std::uint32_t channels, std::string& error);
    void write(const float* data, std::size_t samples);
    void close();
    [[nodiscard]] bool is_open() const noexcept { return file_.is_open(); }
private:
    platform::OutputFile file_;
    std::uint64_t samples_ = 0;
    std::uint32_t rate_ = 0, channels_ = 0;
};

[[nodiscard]] std::int64_t now_ns() noexcept;

// Clip handles of the script ABI; documents name them "handle:<n>". A clip without an asset id gets a runtime id here.
std::uint64_t add_clip_handle(ClipRef clip);
[[nodiscard]] ClipRef clip_handle(std::uint64_t handle);
void release_clip_handle(std::uint64_t handle);
void replace_clip_handle(std::uint64_t handle, ClipRef clip);  // SetData: the handle names the new data, playing voices keep the old
// The clip a runtime asset id names while its handle lives; null for a project id or a released clip.
[[nodiscard]] ClipRef runtime_clip(std::uint64_t id);
// The engine's stats and buses as the CLI, the MCP tools and the ABI print them.
void stop_voice_chat();
[[nodiscard]] core::json::Value microphone_list();
[[nodiscard]] core::json::Value stats_value();
[[nodiscard]] core::json::Value parameters_value();
void link_abi() noexcept;
struct AudioSource;
struct AudioSourceEffects;
// The component's effects as a voice's chain takes them, values clamped to their ranges.
void source_effects(const AudioSourceEffects& component, std::vector<EffectDesc>& out);
// An AudioSource entity's voice, and whether its play request (playing, play_serial or its wake) waits for the next host frame.
[[nodiscard]] bool source_pending(ecs::World& world, std::uint64_t entity, const AudioSource& source);
// A held one-shot of an attached world's source: its next read places and starts it; false when the world is not attached.
bool source_shot(ecs::World& world, std::uint64_t entity, VoiceHandle voice);
// Whether a one-shot of the source still sounds (or waits for its read or its delay): AudioSource.isPlaying holds until the last one ends.
[[nodiscard]] bool source_shot_playing(ecs::World& world, std::uint64_t entity);
// A one-shot's warnings in an attached world: no clip at all (once per source state), a bus that does not exist (once per name).
void source_shot_check(ecs::World& world, std::uint64_t entity, const AudioSource& source, bool has_clip);
// The clip an AudioSource's asset id names: a clip made in code, else the project asset (an attached world's cache).
[[nodiscard]] ClipRef source_clip(ecs::World& world, std::uint64_t asset);
// Pause (1) keeps a playing source's position for its next start, UnPause (0) reports whether one is kept, Stop (2) drops it; 1 and 2 end the wake.
std::int32_t source_hold(ecs::World& world, std::uint64_t entity, std::uint32_t op);
// The project folder clips load from when a caller names none: the host's, else the data path.
void set_project(std::string_view folder);
[[nodiscard]] std::string project_folder();
// Only the explicitly bound project folder (empty when none was bound; never falls back to data_path()).
[[nodiscard]] std::string bound_project_folder();
bool water_steps(ecs::World& world, ecs::Entity entity, std::uint32_t count);
void soundscape_clock(ecs::World& world, std::uint64_t step, std::uint32_t hz);
// The surface events' counters into the engine's stats (surfaces.cpp).
void surface_stats(Stats& s);
void link_surfaces() noexcept;
// A surface the loaded surface table names; true while no table is loaded (a zone's override is judged at its events then).
[[nodiscard]] bool surface_known(schema::StringId surface);
// Counts the hosts' set_run_without_audio calls: a start failure is reported once per run.
[[nodiscard]] std::uint32_t audio_run_serial();
// A device that did not open beside its start: the run goes on without audio, until ensure_started_beside tries again.
void output_did_not_open(const std::string& why);
// The groups a surface table's stops name by file or asset id, for ProjectAudio::surface_groups.
struct SurfaceTable;
void read_surface_groups(const SurfaceTable& table, std::string_view project, const ClipPolicy& policy, std::vector<std::pair<std::uint64_t, SoundGroupDesc>>& out);
void define_surface_groups(const std::vector<std::pair<std::uint64_t, SoundGroupDesc>>& groups);

}  // namespace jage::audio

JAGE_FP_STRICT_END
