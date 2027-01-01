#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "jage/renderer/frame_time.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::sim { class Simulation; }
namespace jage::renderer { class StreamedAssets; }
namespace jage::streaming { class WorldIndex; class Residency; }

// A streamed world in the player (manual 26, "Streamed worlds"): the client residency around the camera or the sources, the chunks'
// assets finished by the loader threads and handed over by the render thread in the time its frame has left.
namespace jage::player {

struct FrameUploads {
    bool unbounded;  // a cover hides the game: the instance store and the UI upload whole
    bool whole;      // and nothing moves in the frame, or nobody sees it: the step may last
    [[nodiscard]] renderer::FrameTime time(std::int64_t period_ns, std::int64_t elapsed_ns) const;
};
[[nodiscard]] FrameUploads frame_uploads(bool screen, bool picture_waits, bool moving = false);

// Where a built game's content releases come from (manual 26, "Content patches"): the origin, the manifest's folder, its key, the cache.
struct ContentSource {
    std::string origin, base, key, cache;
    sim::Simulation* steps = nullptr;  // the zone's announcements are read every step of it
};

// The game's code asks for the world's name from here on (streaming::streamed_world_of), before a chunk of it is read.
[[nodiscard]] bool tell_streamed(const scene::Project& project, const ecs::World& home, std::string_view world_name, std::string& error);
// Before `assets` starts, in an embedded host: a model imported again takes the running animators over with its mesh (manual 32).
void follow_models(renderer::StreamedAssets& assets);

class ClientStreaming {
public:
    ClientStreaming();
    ~ClientStreaming();  // the I/O and asset threads stop; what was committed stays in the world
    ClientStreaming(const ClientStreaming&) = delete;
    ClientStreaming& operator=(const ClientStreaming&) = delete;

    // Whether the frame thread may wait for the world (manual 41, "Late chunks"): runs whose pictures are compared by frame number. A change of
    // world and a jump end inside their frame then. Without it `start` returns at once and `frame` draws on while the start's ground comes in.
    void set_waits(bool waits);
    // `built`: the index and packages are a built game's, else the world is packed into the project's cache first. `gate` waits for
    // the render thread, before the frame thread binds a late chunk's assets itself.
    [[nodiscard]] bool start(ecs::World& world, renderer::Renderer& renderer, scene::Project& project, std::string_view world_name, std::string_view profile, bool built,
                             const ContentSource& content, std::function<void()> gate, std::string& error);
    // The frame thread, before the simulation: the chunks follow the presented world (`home` is the host's own), then the sources' cells,
    // the transitions, the commit of the chunk due. False: a chunk did not load, or the start's not in time, and the run ends (exit 3).
    [[nodiscard]] bool frame(ecs::World& home, ecs::World* presented, std::uint64_t tick, std::string& error);
    // A world is gone or going, on the frame thread: nothing of it is touched from here on.
    void world_ends(std::uint64_t id);
    // The host's own simulation holds this frame: its world is not in yet, or the ground under a source or a body that needs it. Never for a
    // client of a server, whose clock is the server's: its prediction holds instead.
    [[nodiscard]] bool holds_steps() const noexcept;
    // What a body stands on is not in yet, so it takes no step: the simulation holds, or a joined world's prediction. Application.WaitsForGround.
    [[nodiscard]] bool waits_for_ground() const noexcept;
    [[nodiscard]] bool loading(ecs::World* presented);  // the first rings of the start, of a changed world or of a jump come in, asked now
    [[nodiscard]] bool started() const noexcept;      // the ground of the first step is in, the first rings in a run that waits
    [[nodiscard]] bool ground_late() const noexcept;
    [[nodiscard]] float progress() const noexcept;    // of the ground of the first step, 0 to 1
    // The first half of the end, without a wait, on the frame thread behind the gate; destroyed once `closed`, it waits for nothing.
    void close();
    [[nodiscard]] bool closed() const noexcept;
    // The render thread after recording its frame: what is finished goes in, what no chunk names is released.
    void upload(const renderer::FrameTime& time = {});
    [[nodiscard]] renderer::StreamedAssets* assets() noexcept;
    // The asset bytes the last upload() sent (the render thread's; read it there or after the render thread is idle).
    [[nodiscard]] std::uint64_t last_asset_bytes() const;
    void report(StreamingReport& out) const;
    // After the first frame's spawn hold every read waits this long first (the slow reader of `--stream-read-delay-ms`).
    void set_read_delay_ns(std::int64_t ns);
    // The spawn hold's limit of the run (--spawn-hold), which wins over streaming.client.spawn_hold_seconds; 0: the setting's.
    void set_spawn_hold_seconds(double seconds);
    // How long the start waits for another process's pack of the world; an editor's embedded host waits 0.
    void set_pack_wait_seconds(double seconds);
    void set_follows_models(bool follows) noexcept;
    void set_watches_project(bool watches) noexcept;
    // Before start(), without waits: someone sees the start and can say start_anyway, so no time ends it and a start that stands still
    // names what is missing (manual 26, "The ground of the first step").
    void set_asks(bool asks);
    // The same for a change of the presented world, now: over ground that stands still it waits for start_anyway instead of going on.
    void set_change_asks(bool asks);
    [[nodiscard]] StreamStart start_state() const;
    [[nodiscard]] bool start_drawn() const;  // the chunks around the start are drawn, or never come
    void start_anyway();  // the first step no longer waits for the ground
    // A host whose shaders are made beside its frames drew a picture, `lacks` with a draw left out: the first step waits for a whole one.
    void picture_drawn(bool lacks);
    [[nodiscard]] const streaming::WorldIndex* index() const noexcept;
    [[nodiscard]] const streaming::Residency* residency() const noexcept;
    [[nodiscard]] bool settled() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// StreamingSource ring defaults from project.json streaming.client and active profile (activate_radius=1, load_radius=2, linger_s=0).
[[nodiscard]] streaming::StreamingSource client_streaming_source_defaults(const scene::Project& project, std::string_view profile);

}  // namespace jage::player
