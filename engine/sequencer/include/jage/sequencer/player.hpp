#pragma once
#include <memory>
#include <span>

#include "jage/ecs/ecs.hpp"
#include "jage/scene/mat4.hpp"
#include "jage/sequencer/director.hpp"
#include "jage/sequencer/evaluator.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::streaming { class Residency; }
namespace jage::renderer { struct ExtractedCamera; struct ViewOverride; }
namespace jage::sequencer {

enum class Result : std::uint8_t { Finished, Skipped, Stopped };
enum class State : std::uint8_t { Invalid, Playing, Paused, Held, Finished };
struct Binding {
    std::string name;
    ecs::Entity entity;
};

struct SubtitleSettings {
    bool enabled = true;
    float scale = 1;
    std::function<void(std::string_view text, std::string_view speaker)> changed;
};
void set_subtitles(SubtitleSettings settings);

struct Settings {
    std::vector<Binding> bindings;
    std::vector<std::string> hide_documents;
    bool hold_input = false;
    Wrap wrap = Wrap::Once;
    double rate = 1;
    std::int64_t start_ns = 0;
    std::function<bool()> ready;
    std::function<void(Handle, std::string_view, std::string_view)> signal;
    std::function<void(Handle, Result)> finished;
    std::function<void(Handle)> drop_holds;
    std::function<bool(SequenceRef, Document&, std::string&)> load;
    std::function<ecs::Entity(ecs::World&, std::uint64_t)> prefab;
    bool preview = false;
    bool simulation_view = false;
    ecs::Entity director{};
    std::function<bool()> renderer_ready;  // before requesting the first model binding
    bool preview_audio = false;
};

[[nodiscard]] bool frame_write_allowed(const ecs::World& world, ecs::Entity entity);
[[nodiscard]] bool read_keys(const core::json::Value& array, schema::Kind kind, tween::KeyTrack& keys);

// Main thread. A handle belongs to one world and never aliases another play.
class Stage {
public:
    static Stage& of(ecs::World& world);
    static Stage* find(const ecs::World& world);
    static Stage* find(std::uint64_t world_id);
    ~Stage();
    [[nodiscard]] Handle prepare(const Document& document, Settings settings = {});
    [[nodiscard]] Handle prepare(SequenceRef asset, Settings settings = {});
    [[nodiscard]] bool ready(Handle handle) const;
    // Waits for the takes its tracks name, which a job reads; for a caller no later frame helps.
    void finish_reading(Handle handle);
    [[nodiscard]] bool black() const;
    void bind_residency(const streaming::Residency* client);
    bool release(Handle handle, std::string_view name);
    [[nodiscard]] Handle play(const Document& document, Settings settings = {});
    [[nodiscard]] Handle play(SequenceRef asset, Settings settings = {});
    [[nodiscard]] Handle play(ecs::Entity director, Settings settings = {});
    [[nodiscard]] Handle playing_director(ecs::Entity entity) const noexcept;
    // The entity a binding name resolves to in the play's document (scope 0) or a nested scope, invalid when unbound or dead.
    [[nodiscard]] ecs::Entity binding(Handle handle, std::string_view name, std::uint32_t scope = 0) const;
    [[nodiscard]] core::json::Array actions(Handle handle) const;
    bool pause(Handle handle, bool paused);
    bool rate(Handle handle, double speed);
    [[nodiscard]] double rate(Handle handle) const noexcept;
    bool advance(Handle handle, std::int64_t delta_ns);
    bool sample(Handle handle, std::int64_t time_ns);
    bool seek(Handle handle, std::int64_t time_ns);
    bool skip(Handle handle);
    bool stop(Handle handle);
    [[nodiscard]] State state(Handle handle) const noexcept;
    [[nodiscard]] std::int64_t time(Handle handle) const noexcept;
    [[nodiscard]] std::int64_t duration(Handle handle) const noexcept;
    [[nodiscard]] bool hidden(ecs::Entity entity) const noexcept;
    [[nodiscard]] scene::Mat4 world_matrix(ecs::Entity entity) const;
    [[nodiscard]] renderer::ViewOverride view(const renderer::ExtractedCamera& gameplay, bool consume = true) const;
    void present_simulation(Handle h, std::int64_t time_ns, std::uint64_t cycle, bool finished);
    void queue_poses();
    [[nodiscard]] renderer::ViewOverride view(const renderer::ExtractedCamera& gameplay, float aspect,
                                              bool frame, bool consume) const;
    void set_camera_state(schema::StringId state);
    [[nodiscard]] schema::StringId camera_state() const noexcept;
    bool emit_camera_impulse(ecs::Entity camera, schema::Vec3 translation, schema::Vec3 rotation,
                             std::int64_t duration_ns, std::uint32_t seed);

    void advance(std::int64_t scaled_ns, std::int64_t real_ns);

    struct Impl;
private:
    explicit Stage(ecs::World& world);
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::sequencer
JAGE_FP_STRICT_END
