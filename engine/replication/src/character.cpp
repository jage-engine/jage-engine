// The predicted character: the character motor stepped on the replicated CharacterCommand in the Predicted group.
#include "jage/replication/character.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "jage/animation/components.hpp"
#include "jage/animation/traversal.hpp"
#include "jage/character/first_person.hpp"
#include "jage/character/pace.hpp"
#include "jage/character/top_down.hpp"
#include "jage/character/third_person.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/replication/replication.hpp"
#include "jage/replication/session.hpp"
#include "jage/scene/components.hpp"
#include "jage/scene/origin.hpp"
#include "jage/streaming/residency.hpp"

namespace jage::replication {

namespace {

constexpr std::size_t kMaxQueuedUseEvents = 256;

float finite_or(float v, float fallback) noexcept { return std::isfinite(v) ? v : fallback; }

float wrap_degrees(float deg) noexcept {
    if (!std::isfinite(deg)) return 0.0f;
    float r = std::fmod(deg, 360.0f);
    if (r < 0.0f) r += 360.0f;
    return r;
}

float apply_deadzone(float v, float dz) noexcept {
    if (!std::isfinite(v)) return 0.0f;
    const float a = std::abs(v);
    if (a <= dz) return 0.0f;
    const float scaled = (a - dz) / std::max(1e-4f, 1.0f - dz);
    return std::copysign(std::min(1.0f, scaled), v);
}

struct MotorRow {
    ecs::Entity entity{};
    scene::Transform* transform = nullptr;
    physics::CharacterMotor* motor = nullptr;
    physics::MotorInput input{};
    character::ThirdPerson* controller = nullptr;
    character::ThirdPersonInput stance{};
    character::FirstPerson* first_person = nullptr;
    bool has_fp_input = false;
    character::FirstPersonControl fp_input{};
    character::TopDown* top_down = nullptr;
    bool has_td_input = false;
    character::TopDownControl td_input{};
};

struct MotorSystem;

std::mutex& use_registry_mutex() {
    static std::mutex m;
    return m;
}
std::unordered_map<const ecs::World*, std::vector<MotorSystem*>>& use_registry() {
    static std::unordered_map<const ecs::World*, std::vector<MotorSystem*>> r;
    return r;
}

struct MotorSystem {
    const ecs::World* world = nullptr;
    const sim::Simulation* sim = nullptr;
    bool authoritative = true;
    std::unique_ptr<ecs::Query> query, volume_query, target_query, time_query;
    std::vector<MotorRow> rows, crossings;
    character::VolumeSet volumes;
    streaming::ResidencyLookup residency;
    std::vector<character::CharacterUse> use_events;

    void bind_world(const ecs::World& w, const sim::Simulation* s, bool auth) {
        unbind_world();
        world = &w;
        sim = s;
        authoritative = auth;
        std::lock_guard<std::mutex> lock(use_registry_mutex());
        use_registry()[world].push_back(this);
    }

    void unbind_world() {
        if (!world) return;
        std::lock_guard<std::mutex> lock(use_registry_mutex());
        auto& reg = use_registry();
        if (auto it = reg.find(world); it != reg.end()) {
            auto& list = it->second;
            list.erase(std::remove(list.begin(), list.end(), this), list.end());
            if (list.empty()) reg.erase(it);
        }
        world = nullptr;
        sim = nullptr;
    }

    ~MotorSystem() { unbind_world(); }
    scene::GridFrame grid;
};

bool is_resimulating(const MotorSystem& s) {
    if (s.sim != nullptr && s.sim->predicting()) return true;
    bool resim = false;
    if (s.time_query) {
        s.time_query->each_chunk([&](ecs::ChunkView& v) {
            if (v.count != 0 && v.get_read<NetTime>()[0].resimulating != 0) resim = true;
        });
    }
    return resim;
}

void push_use_event(MotorSystem& s, const character::CharacterUse& ev) {
    if (ev.actor.id == 0) return;
    std::lock_guard<std::mutex> lock(use_registry_mutex());
    if (s.use_events.size() >= kMaxQueuedUseEvents) s.use_events.erase(s.use_events.begin());
    s.use_events.push_back(ev);
}

void step_motors(ecs::World& w, const sim::Tick& tick, void* user) {
    auto& s = *static_cast<MotorSystem*>(user);
    const auto dt = static_cast<float>(tick.dt);
    const auto input_of = [](const CharacterCommand& c, const CharacterBonus* bonus) {
        physics::MotorInput in;
        in.x = std::clamp(c.x, -1.0f, 1.0f);
        in.y = std::clamp(c.y, -1.0f, 1.0f);
        in.yaw = c.yaw;
        in.gait = static_cast<physics::Gait>(std::min<std::uint8_t>(c.gait, 3));
        in.jump = c.jump.count != 0;
        if (bonus != nullptr) {
            in.speed_bonus = bonus->speed;
            in.jump_bonus = bonus->jump;
        }
        return in;
    };
    // crossings by clips start before the walk: a start adds components and moves rows
    s.crossings.clear();
    s.query->each_chunk([&](ecs::ChunkView& v) {
        const auto* controllers = static_cast<const character::ThirdPerson*>(v.column_read(ecs::type_id<character::ThirdPerson>()));
        if (!controllers || !v.column_read(ecs::type_id<animation::Traversal>())) return;
        const auto commands = v.get_read<CharacterCommand>();
        const auto motors = v.get_read<physics::CharacterMotor>();
        const auto* bonuses = static_cast<const CharacterBonus*>(v.column_read(ecs::type_id<CharacterBonus>()));
        const auto* stances = static_cast<const character::ThirdPersonInput*>(v.column_read(ecs::type_id<character::ThirdPersonInput>()));
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            MotorRow row;
            row.entity = v.entities()[i];
            row.input = input_of(commands[i], bonuses ? &bonuses[i] : nullptr);
            if (stances) row.stance = stances[i];
            if (character::wants_crossing(motors[i], controllers[i], row.stance, row.input)) s.crossings.push_back(row);
        }
    });
    for (const MotorRow& row : s.crossings) (void)character::start_crossing(w, row.entity, row.stance, row.input);
    s.rows.clear();
    // the inputs and rows from the chunks, no lookup per character
    s.query->each_chunk([&](ecs::ChunkView& v) {
        const auto commands = v.get_read<CharacterCommand>();
        const auto* bonuses = static_cast<const CharacterBonus*>(v.column_read(ecs::type_id<CharacterBonus>()));
        const auto* stances = static_cast<const character::ThirdPersonInput*>(v.column_read(ecs::type_id<character::ThirdPersonInput>()));
        auto* controllers = static_cast<character::ThirdPerson*>(v.column(ecs::type_id<character::ThirdPerson>()));
        const auto* fp_inputs = static_cast<const FirstPersonInput*>(v.column_read(ecs::type_id<FirstPersonInput>()));
        auto* first_persons = static_cast<character::FirstPerson*>(v.column(ecs::type_id<character::FirstPerson>()));
        const auto* td_inputs = static_cast<const TopDownInput*>(v.column_read(ecs::type_id<TopDownInput>()));
        auto* top_downs = static_cast<character::TopDown*>(v.column(ecs::type_id<character::TopDown>()));
        const auto transforms = v.get<scene::Transform>();
        const auto motors = v.get<physics::CharacterMotor>();
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (!v.enabled(i)) continue;
            MotorRow& row = s.rows.emplace_back();
            row.entity = v.entities()[i];
            if (controllers) row.controller = &controllers[i];
            if (stances) row.stance = stances[i];
            if (first_persons) row.first_person = &first_persons[i];
            if (fp_inputs) {
                row.has_fp_input = true;
                row.fp_input.yaw = fp_inputs[i].yaw;
                row.fp_input.pitch = fp_inputs[i].pitch;
                row.fp_input.view_distance = fp_inputs[i].view_distance;
                row.fp_input.crouch = fp_inputs[i].crouch;
                row.fp_input.use = fp_inputs[i].use.count != 0;
                row.fp_input.toggle_view = fp_inputs[i].toggle_view.count != 0;
            }
            if (top_downs) row.top_down = &top_downs[i];
            if (td_inputs) {
                row.has_td_input = true;
                row.td_input.camera_yaw = td_inputs[i].camera_yaw;
                row.td_input.camera_distance = td_inputs[i].camera_distance;
                row.td_input.move_to = td_inputs[i].move_to.count != 0;
                row.td_input.use = td_inputs[i].use.count != 0;
                row.td_input.cancel = td_inputs[i].cancel.count != 0;
                row.td_input.target_requested = td_inputs[i].target_requested;
                row.td_input.target_point = td_inputs[i].target_point;
                row.td_input.selected_target = td_inputs[i].selected_target;
            }
            row.transform = &transforms[i];
            row.motor = &motors[i];
            row.input = input_of(commands[i], bonuses ? &bonuses[i] : nullptr);
        }
    });
    // a motor step reads the world's colliders and writes its own row: outside the chunk walk
    if (s.rows.empty()) return;
    if (s.volume_query) s.volumes.read(w, *s.volume_query);
    const bool resim = is_resimulating(s);
    const auto* residency = streaming::residency_of(w, s.residency);
    s.grid.update(w);
    const auto ready = [&](ecs::Entity e) {
        schema::Vec3d at;
        if (!scene::place_of(w, e, at)) return true;
        at = s.grid.from_world(at);
        const auto chunk = residency->index()->locate(at.x, at.y, at.z);
        return chunk == streaming::kNoChunk || residency->activated(chunk);
    };
    thread_local std::vector<std::pair<ecs::Entity, character::LandReaction>> landed;
    landed.clear();
    for (MotorRow& row : s.rows) {
        const std::uint8_t landings = row.controller ? row.controller->landings : std::uint8_t{0};
        const auto lands = [&] {
            character::LandReaction reaction;
            if (row.controller && row.controller->landings != landings && character::land_reaction(*row.controller, *row.motor, reaction)) landed.emplace_back(row.entity, reaction);
        };
        character::CharacterUse use_ev{};
        const auto move = [&] {
            if (row.first_person)
                character::step_first_person(w, row.entity, *row.transform, *row.motor, *row.first_person,
                                             row.has_fp_input ? &row.fp_input : nullptr, row.input, dt, &use_ev,
                                             s.authoritative, s.target_query.get());
            else if (row.top_down)
                character::step_top_down(w, row.entity, *row.transform, *row.motor, *row.top_down,
                                         row.has_td_input ? &row.td_input : nullptr, row.input, dt, &use_ev,
                                         s.authoritative, s.target_query.get());
            else if (row.controller)
                character::step(w, row.entity, *row.transform, *row.motor, *row.controller, row.stance, row.input, dt, s.volumes);
            else {
                const character::Paced paced(w, row.entity, *row.motor, row.input);
                row.input.jump = row.input.jump && paced.can(animation::MoveAbility::Jump);
                (void)physics::motor_step(w, row.entity, *row.transform, *row.motor, row.input, dt);
            }
        };
        if (residency == nullptr) {
            move();
            lands();
            if (!resim && use_ev.actor.id != 0) push_use_event(s, use_ev);
            continue;
        }
        if (!ready(row.entity)) continue;
        const auto before = *row.transform;
        const scene::WorldPosition* wp = w.get_read<scene::WorldPosition>(row.entity);
        const scene::WorldPosition stood = wp != nullptr ? *wp : scene::WorldPosition{};
        const auto motor = *row.motor;
        const auto state = row.controller ? *row.controller : character::ThirdPerson{};
        const auto fp_state = row.first_person ? *row.first_person : character::FirstPerson{};
        const auto td_state = row.top_down ? *row.top_down : character::TopDown{};
        move();
        if (!ready(row.entity)) {
            if (row.controller) *row.controller = state;
            if (row.first_person) *row.first_person = fp_state;
            if (row.top_down) *row.top_down = td_state;
            *row.transform = before;
            if (wp != nullptr) *w.get<scene::WorldPosition>(row.entity) = stood;
            *row.motor = motor;
            row.motor->planar_velocity = {};
            row.motor->vertical_velocity = 0;
            row.motor->carrier = {};
            row.motor->carried_velocity = {};
        } else if (!resim && use_ev.actor.id != 0) {
            push_use_event(s, use_ev);
        }
        lands();
    }
    // a figure without modifiers gets the component, which moves its rows
    for (const auto& [figure, reaction] : landed) (void)animation::react(w, figure, reaction.modifier, reaction.way, {.strength = reaction.strength});
}

void setup_motor_queries(ecs::World& w, MotorSystem& s) {
    s.volume_query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<character::CharacterVolume>(), ecs::type_id<scene::Transform>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    s.target_query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<scene::Transform>(), ecs::type_id<character::UseTarget>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    s.time_query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{{ecs::type_id<NetTime>()}, {}, {}, {}, false});
}

struct Locomotion {
    std::unique_ptr<ecs::Query> query;
    character::GraphParameters parameters;
};
struct LocalSystems {
    MotorSystem motor;
    MotorSystem first_person;
    MotorSystem top_down;
    Locomotion poses;
};

std::shared_ptr<void> attach_character(sim::Simulation& sim) {
    auto state = std::make_shared<LocalSystems>();
    auto& w = sim.world();
    state->motor.bind_world(w, &sim, true);
    state->first_person.bind_world(w, &sim, true);
    state->top_down.bind_world(w, &sim, true);
    state->motor.query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<character::ThirdPerson>(), ecs::type_id<physics::CharacterMotor>(), ecs::type_id<CharacterCommand>(), ecs::type_id<scene::Transform>()},
        {ecs::type_id<NetGhost>(), ecs::type_id<NetGhostPrefab>(), ecs::type_id<Simulated>()}, {}, {}, false});
    setup_motor_queries(w, state->motor);
    state->first_person.query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<character::FirstPerson>(), ecs::type_id<physics::CharacterMotor>(), ecs::type_id<CharacterCommand>(), ecs::type_id<scene::Transform>()},
        {ecs::type_id<NetGhost>(), ecs::type_id<NetGhostPrefab>(), ecs::type_id<Simulated>(), ecs::type_id<character::ThirdPerson>()}, {}, {}, false});
    setup_motor_queries(w, state->first_person);
    state->top_down.query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<character::TopDown>(), ecs::type_id<physics::CharacterMotor>(), ecs::type_id<CharacterCommand>(), ecs::type_id<scene::Transform>()},
        {ecs::type_id<NetGhost>(), ecs::type_id<NetGhostPrefab>(), ecs::type_id<Simulated>(), ecs::type_id<character::ThirdPerson>(), ecs::type_id<character::FirstPerson>()}, {}, {}, false});
    setup_motor_queries(w, state->top_down);
    state->poses.query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{
        {ecs::type_id<character::ThirdPerson>()}, {ecs::type_id<NetGhostPrefab>()}, {}, {}, false});
    sim::System motor = sim::declared("character.local");
    motor.main = &step_motors;
    motor.user = &state->motor;
    sim::System root = sim::declared("character.root");
    root.user = state->poses.query.get();
    root.main = [](ecs::World&, const sim::Tick&, void* user) { character::expose_root_motion(*static_cast<ecs::Query*>(user)); };
    sim::System poses = sim::declared("character.locomotion");
    poses.user = &state->poses;
    poses.main = [](ecs::World& world, const sim::Tick& tick, void* user) {
        auto& locomotion = *static_cast<Locomotion*>(user);
        const auto dt = static_cast<float>(tick.dt);
        for (auto& chunk : locomotion.query->chunks()) {
            const auto controllers = chunk.get_read<character::ThirdPerson>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i)) continue;
                (void)character::follow_crossing(world, chunk.entities()[i], dt);
                character::drive_animation(world, chunk.entities()[i], controllers[i], dt, locomotion.parameters);
            }
        }
    };
    std::string error;
    sim::System fp_motor = sim::declared("character.first_person");
    fp_motor.main = &step_motors;
    fp_motor.user = &state->first_person;
    sim::System td_motor = sim::declared("character.top_down");
    td_motor.main = &step_motors;
    td_motor.user = &state->top_down;
    if (sim.add(std::move(root), &error) == sim::kNoSystem || sim.add(std::move(motor), &error) == sim::kNoSystem ||
        sim.add(std::move(fp_motor), &error) == sim::kNoSystem || sim.add(std::move(td_motor), &error) == sim::kNoSystem ||
        sim.add(std::move(poses), &error) == sim::kNoSystem)
        core::emit(core::Severity::Error, "character", error);
    return state;
}
const schema::Registration character_systems{[] { sim::register_world_systems(&attach_character); }};

}  // namespace

StarterDeviceInput sample_starter_devices(platform::WindowId window, float dt, TouchTracker& touch,
                                          const StarterInputConfig& config) noexcept {
    StarterDeviceInput out{};
    const float safe_dt = std::clamp(finite_or(dt, 0.0f), 0.0f, 0.25f);
    const float dz = std::clamp(finite_or(config.stick_deadzone, 0.15f), 0.0f, 0.9f);

    // Keyboard: WASD planar move (+X left at yaw 0), Space jump, Shift sprint, Alt walk, C/Ctrl crouch, E use, V view toggle.
    if (platform::key_down(platform::Key::W)) out.move_y += 1.0f;
    if (platform::key_down(platform::Key::S)) out.move_y -= 1.0f;
    if (platform::key_down(platform::Key::A)) out.move_x += 1.0f;
    if (platform::key_down(platform::Key::D)) out.move_x -= 1.0f;
    out.jump = platform::key_pressed(platform::Key::Space);
    out.sprint = platform::key_down(platform::Key::LeftShift) || platform::key_down(platform::Key::RightShift);
    out.walk = platform::key_down(platform::Key::LeftAlt) || platform::key_down(platform::Key::RightAlt);
    out.crouch = platform::key_down(platform::Key::LeftControl) || platform::key_down(platform::Key::C);
    out.use = platform::key_pressed(platform::Key::E);
    out.toggle_view = platform::key_pressed(platform::Key::V);

    // Mouse: pointer delta turns look, wheel zooms, clicks expose pointer position for picking.
    float mdx = 0, mdy = 0, sx = 0, sy = 0;
    platform::frame_motion(mdx, mdy);
    platform::frame_scroll(sx, sy);
    const float mouse_sens = finite_or(config.mouse_sensitivity, 0.15f);
    out.look_dx -= finite_or(mdx, 0.0f) * mouse_sens;
    out.look_dy -= finite_or(mdy, 0.0f) * mouse_sens;
    out.zoom += finite_or(sy, 0.0f);
    if (platform::mouse_pressed(platform::MouseButton::Left)) out.pointer_primary = true;
    if (platform::mouse_pressed(platform::MouseButton::Right)) out.pointer_secondary = true;
    float px = 0, py = 0;
    if (window != 0 && platform::pointer_position(window, px, py)) {
        out.has_pointer = true;
        out.pointer_x = px;
        out.pointer_y = py;
    }

    // Gamepad: left stick moves, right stick looks, face/bumper buttons drive actions and zoom.
    const std::uint32_t pad = platform::active_gamepad();
    if (pad != platform::kNoGamepad) {
        const platform::GamepadState gs = platform::gamepad_snapshot(pad);
        if (gs.connected) {
            const float lx = apply_deadzone(gs.axes[static_cast<int>(platform::GamepadAxis::LeftX)], dz);
            const float ly = apply_deadzone(gs.axes[static_cast<int>(platform::GamepadAxis::LeftY)], dz);
            const float rx = apply_deadzone(gs.axes[static_cast<int>(platform::GamepadAxis::RightX)], dz);
            const float ry = apply_deadzone(gs.axes[static_cast<int>(platform::GamepadAxis::RightY)], dz);
            out.move_x -= lx;
            out.move_y += ly;
            const float pad_speed = finite_or(config.gamepad_look_speed, 160.0f);
            out.look_dx -= rx * pad_speed * safe_dt;
            out.look_dy += ry * pad_speed * safe_dt;
            out.jump |= platform::gamepad_pressed(pad, platform::GamepadButton::A);
            out.crouch |= gs.buttons[static_cast<int>(platform::GamepadButton::B)];
            out.use |= platform::gamepad_pressed(pad, platform::GamepadButton::X);
            out.toggle_view |= platform::gamepad_pressed(pad, platform::GamepadButton::RightStick);
            out.sprint |= gs.buttons[static_cast<int>(platform::GamepadButton::LeftStick)];
            if (platform::gamepad_pressed(pad, platform::GamepadButton::RightBumper)) out.zoom += 1.0f;
            if (platform::gamepad_pressed(pad, platform::GamepadButton::LeftBumper)) out.zoom -= 1.0f;
        }
    }

    // Touch: left half drives virtual stick, right half drives look drag and tap pointer.
    const auto active_touches = platform::touches();
    const float mid_x = std::max(1.0f, finite_or(config.viewport_width, 1280.0f)) * 0.5f;
    const float stick_radius = std::max(32.0f, std::min(mid_x * 0.25f, 120.0f));
    const float touch_sens = finite_or(config.touch_look_sensitivity, 0.25f);
    bool move_seen = false, look_seen = false;
    for (const platform::TouchPoint& t : active_touches) {
        if (t.indirect) continue;
        if (window != 0 && t.window != 0 && t.window != window) continue;
        if (touch.has_move && t.id == touch.move_id) {
            move_seen = true;
            out.move_x -= std::clamp((t.x - touch.move_origin_x) / stick_radius, -1.0f, 1.0f);
            out.move_y -= std::clamp((t.y - touch.move_origin_y) / stick_radius, -1.0f, 1.0f);
        } else if (touch.has_look && t.id == touch.look_id) {
            look_seen = true;
            out.look_dx -= (t.x - touch.look_last_x) * touch_sens;
            out.look_dy -= (t.y - touch.look_last_y) * touch_sens;
            touch.look_last_x = t.x;
            touch.look_last_y = t.y;
            out.has_pointer = true;
            out.pointer_x = t.x;
            out.pointer_y = t.y;
        } else if (!touch.has_move && t.x < mid_x) {
            touch.has_move = true;
            touch.move_id = t.id;
            touch.move_origin_x = t.x;
            touch.move_origin_y = t.y;
            move_seen = true;
        } else if (!touch.has_look && t.x >= mid_x) {
            touch.has_look = true;
            touch.look_id = t.id;
            touch.look_last_x = t.x;
            touch.look_last_y = t.y;
            look_seen = true;
            out.pointer_primary = true;
            out.has_pointer = true;
            out.pointer_x = t.x;
            out.pointer_y = t.y;
        }
    }
    if (!move_seen) touch.has_move = false;
    if (!look_seen) touch.has_look = false;

    const float len = std::sqrt(out.move_x * out.move_x + out.move_y * out.move_y);
    if (len > 1.0f) {
        out.move_x /= len;
        out.move_y /= len;
    }
    return out;
}

void apply_first_person_input(const StarterDeviceInput& device, const character::FirstPerson& state,
                              CharacterCommand& cmd, FirstPersonInput& fp_in) noexcept {
    const float pitch_limit = std::clamp(finite_or(state.pitch_limit, 85.0f), 1.0f, 89.0f);
    const float min_d = std::max(0.0f, finite_or(state.min_distance, 0.0f));
    const float max_d = std::max(min_d, finite_or(state.max_distance, 12.0f));
    const float zoom_step = std::max(0.0f, finite_or(state.zoom_speed, 0.5f));
    const float carrier_off = finite_or(state.carrier_yaw_offset, 0.0f);
    const float cur_yaw = std::isfinite(fp_in.yaw) ? fp_in.yaw : wrap_degrees(state.yaw - carrier_off);
    const float cur_pitch = std::isfinite(fp_in.pitch) ? fp_in.pitch : finite_or(state.pitch, 0.0f);

    fp_in.yaw = wrap_degrees(cur_yaw + finite_or(device.look_dx, 0.0f));
    fp_in.pitch = std::clamp(cur_pitch + finite_or(device.look_dy, 0.0f), -pitch_limit, pitch_limit);
    const float zoom = finite_or(device.zoom, 0.0f);
    if (device.toggle_view) {
        fp_in.view_distance = -1.0f;
    } else if (zoom != 0.0f && zoom_step > 0.0f) {
        const float cur_d = (std::isfinite(fp_in.view_distance) && fp_in.view_distance >= 0.0f)
                                ? fp_in.view_distance
                                : finite_or(state.view_distance, 0.0f);
        fp_in.view_distance = std::clamp(cur_d - zoom * zoom_step, min_d, max_d);
    }
    fp_in.crouch = device.crouch;
    fp_in.use.count = device.use ? 1u : 0u;
    fp_in.toggle_view.count = device.toggle_view ? 1u : 0u;

    cmd.x = std::clamp(finite_or(device.move_x, 0.0f), -1.0f, 1.0f);
    cmd.y = std::clamp(finite_or(device.move_y, 0.0f), -1.0f, 1.0f);
    cmd.yaw = wrap_degrees(fp_in.yaw + carrier_off);
    if (std::abs(cmd.x) <= 1e-4f && std::abs(cmd.y) <= 1e-4f) cmd.gait = 0;
    else if (device.sprint) cmd.gait = 3;
    else if (device.walk) cmd.gait = 1;
    else cmd.gait = 2;
    cmd.jump.count = device.jump ? 1u : 0u;
}

void apply_top_down_input(const StarterDeviceInput& device, const character::TopDown& state,
                          CharacterCommand& cmd, TopDownInput& td_in,
                          const character::TopDownPick* pick) noexcept {
    const float min_d = std::max(1.0f, finite_or(state.min_distance, 4.0f));
    const float max_d = std::max(min_d, finite_or(state.max_distance, 24.0f));
    const float zoom_step = std::max(0.0f, finite_or(state.zoom_speed, 1.0f));
    td_in.camera_yaw = wrap_degrees(finite_or(state.camera_yaw, 0.0f));
    const float zoom = finite_or(device.zoom, 0.0f);
    if (zoom != 0.0f && zoom_step > 0.0f) {
        const float cur_d = (std::isfinite(td_in.camera_distance) && td_in.camera_distance >= 0.0f)
                                ? td_in.camera_distance
                                : finite_or(state.camera_distance, 12.0f);
        td_in.camera_distance = std::clamp(cur_d - zoom * zoom_step, min_d, max_d);
    }
    td_in.move_to.count = 0;
    td_in.use.count = 0;
    td_in.cancel.count = device.pointer_secondary ? 1u : 0u;
    td_in.target_requested = false;
    td_in.selected_target = {};
    if (device.pointer_primary && pick != nullptr) {
        if (pick->target.valid()) {
            td_in.use.count = 1u;
            td_in.target_requested = true;
            td_in.selected_target = {pick->target.id()};
        } else if (pick->has_ground) {
            td_in.move_to.count = 1u;
            td_in.target_point = pick->world_point;
        }
    } else if (device.use) {
        td_in.use.count = 1u;
    }

    cmd.x = std::clamp(finite_or(device.move_x, 0.0f), -1.0f, 1.0f);
    cmd.y = std::clamp(finite_or(device.move_y, 0.0f), -1.0f, 1.0f);
    cmd.yaw = td_in.camera_yaw;
    if (std::abs(cmd.x) <= 1e-4f && std::abs(cmd.y) <= 1e-4f) cmd.gait = device.sprint ? 3 : (device.walk ? 1 : 0);
    else if (device.sprint) cmd.gait = 3;
    else if (device.walk) cmd.gait = 1;
    else cmd.gait = 2;
    cmd.jump.count = device.jump ? 1u : 0u;
}

std::vector<character::CharacterUse> take_character_use_events(const ecs::World& world) {
    std::vector<character::CharacterUse> out;
    std::lock_guard<std::mutex> lock(use_registry_mutex());
    auto& reg = use_registry();
    const auto it = reg.find(&world);
    if (it == reg.end()) return out;
    for (MotorSystem* sys : it->second) {
        out.insert(out.end(), sys->use_events.begin(), sys->use_events.end());
        sys->use_events.clear();
    }
    return out;
}

void install_character_motor(Session& session) {
    if (!register_input(ecs::type_id<CharacterCommand>()) || !register_input(ecs::type_id<character::ThirdPersonInput>()) ||
        !register_input(ecs::type_id<FirstPersonInput>()) || !register_input(ecs::type_id<TopDownInput>())) return;  // the refusal names the type
    ecs::World& w = session.world();
    auto state = std::make_shared<MotorSystem>();
    state->bind_world(w, &session.simulation(), session.client() == nullptr);
    // a client steps its own character alone: the motor's state reaches only the owner
    std::vector<ecs::TypeId> all{ecs::type_id<physics::CharacterMotor>(), ecs::type_id<CharacterCommand>(), ecs::type_id<scene::Transform>(), ecs::type_id<Simulated>()};
    if (session.client() != nullptr) all.push_back(ecs::type_id<NetOwnedLocally>());
    state->query = std::make_unique<ecs::Query>(w, ecs::QueryDesc{std::move(all), {}, {}, {}, false});
    setup_motor_queries(w, *state);
    sim::System m = sim::declared("net.character.motor");
    m.main = &step_motors;
    m.user = state.get();
    (void)session.simulation().add(std::move(m));
    session.attach(std::move(state));
}

}  // namespace jage::replication

using jage::character::CharacterVolume;
using jage::character::FirstPerson;
using jage::character::TopDown;
using jage::character::ThirdPerson;
using jage::character::ThirdPersonInput;
using jage::character::UseTarget;
using CharacterCommand = jage::replication::CharacterCommand;
using CharacterBonus = jage::replication::CharacterBonus;
using FirstPersonInput = jage::replication::FirstPersonInput;
using TopDownInput = jage::replication::TopDownInput;
using NetTime = jage::replication::NetTime;

JAGE_COMPONENT_IMPL(CharacterCommand, 1) {
    b.doc("the input a client samples for its character every tick and the server applies before the Predicted group (manual 27, \"Predicted characters\")");
    JAGE_FIELD(x).range(-1, 1).doc("towards the heading's left: +1 moves along +X at yaw 0, so a stick pushed right sends -1 (manual 35)");
    JAGE_FIELD(y).range(-1, 1).doc("stick forward");
    JAGE_FIELD(yaw).doc("the camera's yaw the stick is relative to, degrees");
    JAGE_FIELD(gait).range(0, 3).doc("0 idle, 1 walk, 2 run, 3 sprint");
    JAGE_FIELD(jump).doc("jump when grounded");
}
JAGE_COMPONENT_IMPL(CharacterBonus, 1) {
    b.doc("the server's speed and jump bonuses of a predicted character (buffs, stamina), never part of the client's command (manual 27, \"Server authority\")");
    JAGE_FIELD(speed).range(-1, 99).predicted().owner_only().doc("speed times (1 + speed)");
    JAGE_FIELD(jump).range(-1, 99).predicted().owner_only().doc("jump velocity times sqrt(1 + jump)");
}
JAGE_COMPONENT_IMPL(FirstPersonInput, 1) {
    b.doc("absolute first-person look, hybrid distance, crouch, view toggle and use inputs sampled alongside CharacterCommand (manual 35)");
    JAGE_FIELD(yaw).doc("absolute world look heading in degrees about +Y, 0 along +Z");
    JAGE_FIELD(pitch).range(-89, 89).doc("absolute vertical look angle in degrees, positive looks up");
    JAGE_FIELD(view_distance).doc("desired hybrid camera distance in metres, negative keeps current distance");
    JAGE_FIELD(crouch).doc("request the crouched capsule and lowered eye height");
    JAGE_FIELD(use).doc("activate the focused UseTarget");
    JAGE_FIELD(toggle_view).doc("toggle hybrid camera distance between first-person and follow");
}
JAGE_COMPONENT_IMPL(TopDownInput, 1) {
    b.doc("top-down ground-relative camera heading, distance, click-to-move and target use inputs (manual 35)");
    JAGE_FIELD(camera_yaw).doc("overhead camera azimuth in degrees for ground-relative stick movement");
    JAGE_FIELD(camera_distance).doc("desired overhead camera distance in metres, negative keeps current distance");
    JAGE_FIELD(move_to).doc("start click-to-move towards target_point");
    JAGE_FIELD(use).doc("activate selected_target or the nearest in-range UseTarget");
    JAGE_FIELD(cancel).doc("cancel active click-to-move and pending approach interaction");
    JAGE_FIELD(target_requested).doc("true when the caller explicitly picked a target, refusing nearest fallback");
    JAGE_FIELD(target_point).doc("ground point picked from the overhead camera, in the world's coordinates (as WorldPosition.ecef): scene::to_world, C# FloatingOrigins.ToWorld, of a Transform's");
    JAGE_FIELD(selected_target).doc("UseTarget entity picked from the overhead camera");
}
JAGE_SYSTEM("net.character.motor", "net") {
    s.group(jage::schema::SystemGroup::Predicted)
        .writes<jage::physics::CharacterMotor, jage::scene::Transform, jage::scene::WorldPosition, ThirdPerson, FirstPerson, TopDown, UseTarget, jage::physics::Collider, jage::animation::MoveModifiers>()
        .reads<jage::scene::SceneOrigin, CharacterCommand, CharacterBonus, ThirdPersonInput, FirstPersonInput, TopDownInput, CharacterVolume, jage::physics::RigidBody, NetTime>()
        .doc("one character motor step per tick on the replicated CharacterCommand, on the server and on the predicting owner (manual 27)");
}

JAGE_SYSTEM("character.root", "character") {
    s.group(jage::schema::SystemGroup::Predicted).order(-1001).reads<ThirdPerson>().writes<jage::animation::Animator>()
        .doc("select Expose where root motion is applied in another mode, before animation ticks, leaving displacement to the capsule");
}
JAGE_SYSTEM("character.local", "character") {
    s.group(jage::schema::SystemGroup::Predicted).writes<jage::physics::CharacterMotor, jage::scene::Transform, jage::scene::WorldPosition, ThirdPerson, jage::physics::Collider, jage::animation::MoveModifiers>()
        .reads<jage::scene::SceneOrigin, CharacterCommand, CharacterBonus, ThirdPersonInput, CharacterVolume, jage::physics::RigidBody, NetTime>()
        .doc("step third-person characters outside ghost prediction; one with clips for it starts its crossing here");
}
JAGE_SYSTEM("character.first_person", "character") {
    s.group(jage::schema::SystemGroup::Predicted)
        .writes<jage::physics::CharacterMotor, jage::scene::Transform, jage::scene::WorldPosition, FirstPerson, UseTarget, jage::physics::Collider>()
        .reads<jage::scene::SceneOrigin, CharacterCommand, CharacterBonus, FirstPersonInput, CharacterVolume, jage::physics::RigidBody, NetTime>()
        .doc("step first-person characters outside ghost prediction");
}
JAGE_SYSTEM("character.top_down", "character") {
    s.group(jage::schema::SystemGroup::Predicted)
        .writes<jage::physics::CharacterMotor, jage::scene::Transform, jage::scene::WorldPosition, TopDown, UseTarget, jage::physics::Collider>()
        .reads<jage::scene::SceneOrigin, CharacterCommand, CharacterBonus, TopDownInput, CharacterVolume, jage::physics::RigidBody, NetTime>()
        .doc("step top-down characters outside ghost prediction");
}
JAGE_SYSTEM("character.locomotion", "character") {
    using namespace jage::animation;
    s.group(jage::schema::SystemGroup::Predicted).order(1).reads<jage::scene::Transform, jage::scene::SceneOrigin, jage::physics::CharacterMotor, Animator, TraversalState, RootMotion>()
        .writes<ThirdPerson, CapsuleMotion, MotionMatcher, AnimatorState, FootPlacement, FootLock, DistanceMatch>()
        .doc("drive local and remote locomotion, clip contacts, distance matching and the next animation tick's trajectory");
}
