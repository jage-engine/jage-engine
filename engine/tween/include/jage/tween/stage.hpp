#pragma once
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "jage/core/loop_time.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/tween/tween.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// Per-world presentation stage outside the ECS world (manual chapter 43): Frame and Late timing points on scaled or unscaled nanoseconds.
namespace jage::tween {

inline constexpr std::uint8_t kStageLane = static_cast<std::uint8_t>(Lane::Stage);
inline constexpr std::uint32_t kStageFloatChunkSize = 1024;
inline constexpr std::uint32_t kStageWideChunkSize = 256;

enum class Point : std::uint8_t { Frame = 0, Late = 1 };

enum class Writer : std::uint8_t {
    None = 0,
    EntityField = 1,
    PropertyBlock = 2,
    RuntimeMaterial = 3,
    AudioBus = 4,
    AudioParameter = 5,
    ManagedSetter = 6,
};

enum class PropertyKind : std::uint8_t { Float = 0, Color = 1, Vector = 2 };

struct StageSpec {
    Spec spec{};
    Point point = Point::Frame;
    bool unscaled = false;
};

struct StageEvent {
    std::uint64_t owner = 0;
    std::uint32_t serial = 0;
    std::int32_t loop = 0;
    TweenEventKind kind = TweenEventKind::Completed;
};

struct ManagedValue {
    std::uint64_t owner = 0;
    std::uint32_t serial = 0;
    std::uint8_t kind = 0;
    std::uint8_t components = 1;
    double v[4] = {};
};

// Pluggable hooks registered by jage_tween_present (omitted on the server profile).
struct PresentWriters {
    bool (*write_property_block)(ecs::World* world, std::uint64_t target, PropertyKind kind, std::string_view name, const float* values) = nullptr;
    bool (*read_property_block)(ecs::World* world, std::uint64_t target, PropertyKind kind, std::string_view name, float* out) = nullptr;
    bool (*write_material)(std::uint64_t target, PropertyKind kind, std::string_view name, const float* values) = nullptr;
    bool (*read_material)(std::uint64_t target, PropertyKind kind, std::string_view name, float* out) = nullptr;
    bool (*write_audio_bus)(std::uint32_t bus_id, float volume) = nullptr;
    bool (*read_audio_bus)(std::uint32_t bus_id, float* out) = nullptr;
    bool (*write_audio_param)(std::string_view name, float value) = nullptr;
    bool (*read_audio_param)(std::string_view name, float* out) = nullptr;
};

void register_present_writers(const PresentWriters& writers) noexcept;
[[nodiscard]] bool present_available() noexcept;
[[nodiscard]] bool is_stage_handle(Handle h) noexcept;

// Use with a component and binding of the same type.
[[nodiscard]] Value read_field(const void* component, const FieldBinding& binding) noexcept;
void write_field(void* component, const FieldBinding& binding, Value value) noexcept;

class Stage {
public:
    explicit Stage(ecs::World* world = nullptr);
    ~Stage();
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;

    // Per-world stage outside the ECS world (freed on world destruction).
    [[nodiscard]] static Stage& of(ecs::World& world);
    [[nodiscard]] static Stage* find(ecs::World& world) noexcept;

    [[nodiscard]] Handle start_float(Writer writer, std::uint64_t target, float from, float to, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_value(Writer writer, std::uint64_t target, schema::Kind kind, Value from, Value to, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_field(ecs::Entity e, const FieldBinding& binding, Value to, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_property_block(std::uint64_t target, PropertyKind kind, std::string_view property, Value from, Value to, bool has_from, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_material(std::uint64_t target, PropertyKind kind, std::string_view property, Value from, Value to, bool has_from, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_audio_bus(std::uint32_t bus_id, float from, float to, bool has_from, const StageSpec& s, std::uint32_t serial = 0);
    [[nodiscard]] Handle start_audio_parameter(std::string_view name, float from, float to, bool has_from, const StageSpec& s, std::uint32_t serial = 0);

    bool control(Handle h, Control c, double argument = 0);
    std::uint32_t control_all(Filter filter, Control c, double argument = 0);
    std::uint32_t kill_target(std::uint64_t target);
    std::uint32_t kill_target(Writer writer, std::uint64_t target);
    [[nodiscard]] bool alive(Handle h) const noexcept;
    [[nodiscard]] bool phase(Handle h, core::LoopTime& out) const noexcept;

    bool set_group_rate(std::uint16_t group, double rate);
    [[nodiscard]] double group_rate(std::uint16_t group) const noexcept;

    // Advances all rows at `point` by integer nanoseconds (scaled or unscaled per row), runs writers on the main thread.
    std::uint32_t step(Point point, std::int64_t scaled_ns, std::int64_t unscaled_ns, bool parallel = true);

    [[nodiscard]] std::uint32_t active_count() const noexcept;
    [[nodiscard]] bool has_work(Point point) const noexcept;
    void count_frame_write() noexcept;
    [[nodiscard]] std::uint64_t frame_writes() const noexcept;
    [[nodiscard]] std::span<const StageEvent> events() const noexcept;
    [[nodiscard]] std::span<const ManagedValue> managed_values() const noexcept;
    void take_events(std::vector<StageEvent>& out);
    void take_managed_values(std::vector<ManagedValue>& out);
    void push_event(const StageEvent& ev);
    [[nodiscard]] std::uint64_t last_frame_cycle() const noexcept;
    void set_last_frame_cycle(std::uint64_t cycle) noexcept;

    // True while a recorder or replication session is active on this stage's world (decision D2).
    [[nodiscard]] bool frame_writes_refused() const noexcept;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::tween

JAGE_FP_STRICT_END
