# 43 - Tweens: the simulation tier, the presentation stage, the 31 eases, lanes, loops, control, events, the keep window, the C# surface, the bench

## Game guide - Animate a property over time

A tween changes a value over a set duration. Use one for a short motion such as lifting a door or growing a badge without authoring an animation clip.

### Lift a door and bring it back

In a C# game, start the motion once when the player activates the door. Here `door` is the entity to move. The names come from `using Jage.Tweens;` at the top of the script.

```csharp
Tween.Move(door, new Vec3(0, 2.5f, 0), 0.5f)
    .Ease(Ease.OutBack)
    .Loops(2, Loop.Yoyo);
```

1. Set the destination and duration in seconds.
2. Pick the curve that controls how quickly the door moves.
3. Use a return loop to bring the door back to its starting point.

### Choose a curve

```sh
jage tween eases --samples 9
```

| Curve | Motion |
|---|---|
| `Linear` | Steady speed |
| `InOutQuad` | A gentle start and stop |
| `OutBack` | Goes beyond the destination and settles back |

Leave clearance for overshoot. For a door with a hard stop, try `InOutQuad` and compare the highest position.

## Engine reference

`engine/tween` (`jage::tween`, headers `jage/tween/tween.hpp`, `components.hpp`, `ease.hpp`, `stage.hpp`, `present.hpp`) holds both tiers of the engine's tween package. The simulation tier stores each tween as an enableable component on the entity it moves (or a delay track in `TweenDelays` on the world's `TweenSettings` entity), advanced by chunk systems in the `Predicted` group by an exact 64.64 clock, so tweens, delays and the world tween time scale are part of the world's hashed state, take part in snapshots and rollback, and give the same bits on every machine and every worker count (the watched event list read by `tw::take_events` is process state rather than world state; opt-in `TweenEvents` is the rollback-exact world component). The presentation tier (`tween::Stage`) lives outside the ECS world in chunked SoA pools (`FloatChunk` of 1,024 rows and `WideChunk` of 256 rows), runs at `Frame` and `Late` timing points on scaled or unscaled nanosecond clocks, drives material property blocks, runtime materials, audio buses and parameters, managed setters and counted entity-field frame writes, and never changes the world hash for non-field writers. `jage_tween_present` is the presentation writer twin that the `server` profile leaves out. `Jage.Tweens` (`csharp/Jage.Runtime/Tweens.cs`) exposes both tiers to C# over shared native start queues with 16-byte struct handles, typed `FieldRef<T>` field lanes, pooled zero-allocation callbacks, batched managed setters and `await`.

## Starting a tween

```cpp
#include "jage/tween/tween.hpp"
namespace tw = jage::tween;

tw::Spec s;
s.duration = 0.5;               // seconds per loop
s.ease = tw::Ease::OutBack;
s.loop = tw::Loop::Yoyo;
s.loops = -1;                   // endless
const tw::Handle h = tw::move(world, door, {0, 2.5f, 0}, s);
(void)tw::rotate_euler(world, wheel, {0, 0, 720}, s);                  // two turns, degrees
(void)tw::field(world, lamp, tw::bind(&Lamp::intensity), tw::value(4), s);
```

- Lanes: `move` and `scale` write `Transform.position` and `Transform.scale`; `rotate` writes `Transform.rotation` along the shortest path at constant angular speed and ends on the quaternion that path arrives at (the target or its negation, the same rotation); `rotate_euler` takes Euler degrees in the engine's order (Z, then X, then Y), any number of turns, so 450 degrees turns one and a quarter times; `field` writes one reflected component field.
- `Spec`: `duration` (seconds per loop), `delay`, `loop_delay` (seconds held at a loop's end before the next loop begins), `end_delay` (seconds held at the final end value before `Completed` fires), `ease`, `loop` (`Restart`, `Yoyo`, `Incremental`), `loops` (at least 1, or -1 endless), `axis_mask` (subset of `kAxisX`, `kAxisY`, `kAxisZ`, default `kAxisXYZ`, for transform lanes), `space` (`Space::Local` or `Space::World` for transform lanes), `relative` (the target is an offset from the value at the start; a relative rotation turns the start rotation in its local frame), `from` (the target is where the tween starts, it ends at the value at the start), `from_to` (start from `from_value` instead of reading the current value; cannot combine with `from`), `by_speed` (`duration` is a speed in units, or degrees, per second, the duration is the span over it, measured over the masked axes), `snap` (written values rounded to whole numbers), `watched` (record events into the world's ordered event list, read via `tw::take_events`), `record_events` (opt in to `TweenEvents` on the entity for `EventReader` and replication), `time_scale` (the tween's own time scale; a negative time scale starts the play at its end and plays it back, which needs a finite loop count and no delay, loop delay or end delay), `tag`, `group`, `from_value`.
- Single-axis and explicit-start shorthands: `move_x`, `move_y`, `move_z`, `scale_x`, `scale_y`, `scale_z`, `move_from_to`, `scale_from_to`, `rotate_from_to`, `rotate_euler_from_to`, `field_from_to` (plus `move_x`/`y`/`z` overloads for `ecs::CommandBuffer`).
- Axis masks and overlap: unmasked axes are never written, so two tweens on disjoint axes of one entity (such as `move_x` and `move_y`, or `scale_x` and `scale_y`, or `rotate_euler` on X and Y) run concurrently and land on both targets (`tween.channels`: `axis_mask_composes_move_x_and_move_y_and_leaves_unmasked_axes_untouched`). A start whose axis mask overlaps any running or paused track on the same lane ends every overlapping track as `Killed` while keeping disjoint tracks running. A rotation track and an Euler track share the Rotation lane; a partial axis mask on `rotate` routes through Euler degrees in Z, X, Y order, writing the masked axes and keeping the unmasked axes read back from the rotation using whichever equivalent branch `(x, y, z)` or `(180 - x, y + 180, z + 180)` is nearest modulo 360 to the track's prior masked angles (`tween.channels`: `a_masked_euler_rotation_past_ninety_degrees_follows_its_axis`; at X = plus or minus 90 degrees the unmasked Y and Z axes are not unique). When a primary lane track is already running or paused with a disjoint mask, the concurrent track is placed in `TweenChannels` + `TweenChannelSpecs` (two inline overflow slots, zero cost on single-track entities).
- Space (`Space::Local` vs `Space::World`): local tracks write `Transform` directly in `tween.transform`. World-space tracks resolve against the parent chain's current-step `Transform` along `ecs::Parent` inside `tween.world` (order -888, strictly after `tween.transform`, ordered top-down by hierarchy depth so moving, rotating or scaled parents and multi-level world-space hierarchies are race-free and deterministic across every worker count; `tween.channels`: `world_space_move_under_moving_parent_reaches_exact_world_target`). World scale is the per-axis product of the parent chain's scales (lossy under a rotated, non-uniformly scaled parent), and world rotation ignores scale shear. A world-space track whose parent is destroyed or reparented resolves against the new parent chain from the next step (`tween.channels`: `world_space_track_reparented_resolves_against_new_parent`). Under a rotated parent, a world-space masked track modifies local components on its unmasked axes, so it does not compose with a local track on another axis. `Space::World` is valid only on transform lanes and is refused on field tracks with one Error (`tween.channels`: `world_space_on_field_track_is_refused`). When no world-space track exists in the world, `tween.world` holds zero chunks and costs nothing.
- Roots with a `WorldPosition` and floating origins (chapter 18): a position or rotation track of a root, a field track of its `Transform` included, starts where the `WorldPosition` stands and takes it along in every write, also in the write of a start or of a control between two steps; what the track does not write (the rotation under a position track, the places of other rows) keeps its bits. A chunk without the component pays one column lookup a step. Targets are `Transform` coordinates at the start of the tween; when the origin moves, running, paused and kept tracks of roots and every world-space track are mapped with it, so the tween ends at the place in the world it was given, whatever the origin did since. In a `Geodetic` world an Euler track keeps its whole turns and an `Incremental` one its step a loop; the axes it does not write lean by the angle between the two level frames: 0.009 degrees per kilometre the origin moved north or south, 0.009 / cos(latitude) east or west. A position track of one or two axes (`move_x`, a field track of `position.y`) goes on along the axes of the new frame, so it leaves its old line by that angle times the way still to go: 2.2 mm in 10 m after a move of 985 m at 54.5 degrees north. A track of all three ends at its place (`tween.origin`). A frame-rate row of the stage on a `Transform` field writes what is drawn alone: move a root with a `WorldPosition` by the simulation tier. A track saved in a record and read under another origin is mapped by the same row code (`scene::add_place_mapper`; chapter 33, "Places in a record").
- Explicit start (`FromTo`): with `from_to = true` (or `*_from_to`), the track starts at `from_value` instead of reading the entity's current transform or field (`relative` with `from_to` targets `from_value + to`, and `by_speed` measures the span over the masked axes); when `delay == 0` and `time_scale >= 0`, `from_value` is written immediately at the start call (respecting `axis_mask` and `space`), and when `delay > 0` it is written when the delay ends (`tween.channels`: `from_to_starts_from_explicit_value_on_every_lane`).
- The first tween on an entity adds the hot track and its cold spec companion (`TweenPositionSpec`, `TweenRotationSpec`, `TweenScaleSpec`, `TweenChannelSpecs` or `TweenFieldSpecs`) in one structural move (`ecs::imply_component`); `TweenEvents` is added only when `Spec::record_events` is set (or via `tw::record_events`). Every further start, also after the track ended, only rewrites the row and sets its enable bit while the track is still on the entity (see "The keep window").
- Calls are main-thread calls between steps or from a main-thread system, as every structural change of a world (chapter 06).

## Starts from chunk jobs

Every start has an overload that takes the job's `ecs::CommandBuffer&` and the world, and `control`, `control_all`, `watch` and `retarget` have overloads that take the buffer:

```cpp
void push(ecs::World& w, ecs::ChunkView& v, void*) {
    ecs::CommandBuffer& cmd = w.commands();
    for (std::uint32_t r = 0; r < v.count; ++r) {
        const tw::Handle h = tw::move(cmd, w, v.entities()[r], {0, 1, 0}, spec);
        if (stunned[r]) tw::control(cmd, h, tw::Control::Pause);
    }
}
```

- A start or control from a job is recorded as an entity of its own (`TweenRequest`, internal) through the job's command scope. The world creates these entities when it plays its records back, in key order (chapter 06), and the tween package's playback hook (`ecs::on_world_playback`) then applies them in that order, after the playback's other records, each as the main-thread call it stands for, and destroys them. A request whose target is gone by then (another record of the playback destroyed it) is dropped without an Error, matching `ecs::CommandBuffer::set` and `add` so a job queuing a start on an entity destroyed in the same playback does not raise a spurious Error (unlike a direct main-thread call on a dead entity); a target the same scope creates (`cmd.create`) is resolved at the playback, so a job can spawn and tween in one call; the handle's owner is then the placeholder and names no track, so such a tween is steered by tag, group or entity after the playback. So the result does not depend on the worker count or on which worker ran which chunk: two chunks that start a tween on the same track in one step leave the one with the later key, as two main-thread starts leave the second (`tween.determinism`: `chunk_job_starts_give_one_hash_on_every_worker_count`, the scenario `tween-jobs`, final hash pinned).
- A job's records apply at the playback after its group, a host's records (the main thread's buffer between steps) at the start of the next step. A start applied at a group's playback runs from the next step on, as a start a main-thread system of that group makes; its events, as every start's and control's, belong to the step after the apply (`tween.control`: `starts_and_kills_from_a_chunk_job`, which compares 50 starts from a job with the same starts made on the main thread, bit for bit, for 20 steps).
- The handle is returned at once. Its serial is fixed at the record, a hash of the tick and every number of the request, so it does not depend on the worker either; the same request recorded twice in one step is one start (no `Killed` for the track that keeps running). A field track's slot is chosen at the apply; every handle finds its track by serial (section "Handles"). Inside the job the handle is valid for control through the same buffer, which applies after the start; a direct call on the main thread finds the track once the playback has applied it.
- The record checks what needs no world: finite numbers, non-negative durations, delays and speeds, the loop count, the ease, the loop mode, a tweenable field kind; a failure returns an invalid handle and one Error. The rest (no `Transform`, a field the schema does not hold) is checked at the apply, with one Error and nothing written, as a main-thread start.
- A playback without request entities costs the hook a cached query's chunk check.

## The start queue

`tw::enqueue(world, record)` takes a start as one record (`tw::StartRecord`: entity, `StartOp` `Move`, `Scale`, `Rotate`, `RotateEuler` or `Field`, the target as a `Value`, the field binding, the `Spec`) and returns its handle at once; the start applies at the world's next drain. This is the entry the C# start queue writes into, so a C# `Tween` value is valid before anything was applied.

- The serial is fixed when the record is queued (a hash of the tick and every number of the record, as a job's), so a handle is valid for control and queries from the moment `enqueue` returns: every control, query and settings call of `tween.hpp` (`control`, `control_all`, `alive`, `phase`, the group time scales, the keep steps) and every direct start drains the queue first, in queue order, so a start queued and then paused behaves as a start applied and then paused: the track holds at phase 0 (`tween.control`: `a_start_queued_and_controlled_before_its_apply_behaves_as_one_applied_first`).
- Without such a call the world's next playback drains it, after the playback's records and before the job requests: `enqueue` asks for that playback (`ecs::World::request_playback`, chapter 06), so the start-of-step playback runs and the start applies before the step's first system, as a start made between steps. `tw::drain(world)` drains at once. Starts queued before a `sim::Simulation` attaches move into the Simulation's queue when it attaches and apply at its first step, and starts still queued when a Simulation is destroyed move back to the process-wide loose queue so a later `tw::drain` or a new Simulation applies them (`tween.control`: `a_start_queued_before_the_simulation_attaches_applies_at_its_first_step`). A world destroyed while it still holds undrained loose records leaves those records until process end.
- `enqueue` checks what a job's record checks and that the entity is alive; the rest is checked at the drain with one Error, as a direct start. A target destroyed before the drain is dropped without an Error.
- Queued serials are content hashes independent of worker order: the scenario `tween-queue` runs queued starts across all five `StartOp`s with pre-drain controls and playback-drained starts to the same world hash on 1, 2, 4, 8, all workers and inline (`tween.determinism`: `queued_starts_give_one_hash_on_every_worker_count`, final hash pinned).
- A start queued between steps is a host write as `World::set` is (chapter 17, "Host records"): a recording records the starts the systems make inside the steps; a host start that a recording must replay goes through the host's command buffer (`tw::move(world.commands(), world, ...)`).

## Handles

`tw::Handle` is 16 bytes: the entity, the serial of the start, the lane, and the slot and epoch of the world that issued it (`tw::world_slot_of(world)`: distinct unless their world ids differ by a multiple of 16,776,960 (65,535 slots times 256 epochs)). Every handle names its track by serial, the field tracks too: the serials of an entity's running field tracks are distinct for main-thread starts (a main-thread start that would repeat one takes the next number), and up to a 32-bit hash collision for recorded job and queued starts.

- A handle of another world is refused with one Error naming both worlds' slots: by `control`, `alive` and `phase`, and by a control recorded through a command buffer when it applies (`tween.control`: `a_handle_used_on_a_second_world_is_refused`). An invalid handle (serial 0) answers false without an Error.
- The world slot lives only in handles, never in a track: two worlds of one process that run the same script end with the same world hash (`tween.determinism`: `two_worlds_in_one_process_run_one_script_to_equal_hashes`). A handle kept across a snapshot restored into another world belongs to the world that issued it; the restored world's tracks are addressed by entity, tag or group, or by a handle that world issues.

## Fields

`field` tweens one field of any registered component. `tw::bind(&T::member)` binds a member, `tw::bind_field("Lamp.color.g", binding, error)` binds a path: nested structs by dot, and `x y z w` or `r g b a` pick one float of a vector or colour; a quaternion is tweened whole. `field` checks a binding against the component's schema (a field of that kind at that offset, a float of a vector or colour, or a field of a nested struct), and the Fields system ends a track as `Killed` without writing when its row does not fit its component (a save or snapshot from another layout).

| Kind | Interpolated | Written |
|---|---|---|
| `f32`, `vec2`, `vec3`, `vec4`, `color` | per component in float, as the position lane | the float bits |
| `f64` | in double | the double |
| `i8`, `i16`, `i32`, `u8`, `u16`, `u32` | in double | rounded to the nearest, saturated to the type |
| `bool` | none (`Incremental` acts as `Restart`) | the start value below an eased share of 0.5, the target from 0.5 on |
| `quat` | slerp through `detmath`; the target is normalised at the start (including relative targets and products), a zero quaternion refused (`Incremental` acts as `Restart`) | normalised |

Every other kind (`i64`, `u64`, strings, references, buffers, structs as a whole) is refused with an invalid handle and one Error that names the type and the kind. An entity holds two field tracks inline and more in its buffer, at most 255.

The Fields system writes a fixed set of component types, the superset of every registered component with a tweenable field, taken when the tween systems attach to a Simulation, so the system's access is known before any tween starts and the job scheduler orders it once. A component type registered after that is refused by `field` with an Error that names the type and the reason. A game that registers component types at run time (a module loaded later, types from C#) registers them before it builds its `sim::Simulation`; a world whose Simulation already exists builds a new one after the registration. `tw::field_type_writable(world, type)` answers whether a type is in the set. `jage tween info` prints the current write-set count (`fields write set: N component types`), and `jage tween bench --load write-set` measures the cost of the superset against the one type load A writes (below).

## The clock

A track's phase is a `core::LoopTime`: whole loops in an int64 and the fraction of a loop in 2^-64 (`jage/core/loop_time.hpp`, shared with the animation clocks of chapter 32). Each base step adds `per_step`, the loops per step at the track's time scale, derived once from the duration and the base rate and again only when a time scale changes; no clock accumulates in float.

- The step is rounded up, and a duration within 1e-6 of a whole number of base steps counts as that number: a 1 s tween at 30 Hz ends on its 30th step, 0.1 s on its 3rd, 0.5 s on its 15th (`tween.clock`: `a_whole_number_of_steps_ends_on_its_last_step`).
- A delay of a whole number of steps starts the phase at exactly minus that many steps, so the first loop starts on its step; any other delay starts at minus the delay over the duration.
- Time scales are signed 32.32; a track's time scale is its own times its group's. A change rederives `per_step`; a time scale of 0 freezes the track.
- A one-second endless loop after 30 days of 30 Hz steps stands at exactly n times the step (`tween.clock`: `a_one_second_loop_after_thirty_days_stands_at_n_steps_exactly`).
- Zero duration: without a delay the end value is written at the start call and its `Completed` record belongs to the step that runs next, the first step after the call; with a delay the end value lands when the delay ends.

## Loops and ends

- `Restart`: every loop runs from the start value to the target. `Yoyo`: odd loops run back. `Incremental`: every loop adds the span again, so loop k ends at start plus (k + 1) times the span.
- The last step writes the end value exactly: the target (`Restart`), the start for an even `Yoyo` count, start plus loops times the span (`Incremental`); the eases end at exactly 1 (`tween.eases`, `tween.lanes`: `a_move_lands_exactly_and_passes_through_the_eased_path`).
- Per-loop delay (`Spec::loop_delay`): when a loop finishes and another loop follows, the track writes the finished loop's end value, emits `LoopDone` and holds for `loop_delay` seconds (counted in exact 32.32 base steps inside `TweenClock::phase.fraction`, scaled by `time_scale`) before starting the next loop.
- End delay (`Spec::end_delay`): when the final loop finishes, the track writes the exact end value immediately and stays alive for `end_delay` seconds before disabling itself and firing `Completed`. With `duration == 0` and `end_delay > 0`, the end value lands immediately at the start call and `Completed` fires after `end_delay` (`tween.channels`: `end_delay_and_loop_delay_follow_closed_form_step_counts`).
- A backward play (negative time scale) that reaches phase 0 writes the start value, fires `Rewound` and pauses the track; as a paused track it stays until it is resumed, restarted or killed (`tween.control`: `a_negative_time_scale_plays_from_the_end`).

## The 31 eases

`Linear` and `In`, `Out`, `InOut` of `Sine`, `Quad`, `Cubic`, `Quart`, `Quint`, `Expo`, `Circ`, `Back`, `Elastic`, `Bounce`. Every ease is exactly 0 at or below 0 and exactly 1 at or above 1, NaN reads 0.

- 25 eases evaluate a table: 257 samples of value and slope per ease (2,056 B, 63,736 B for all), built at first use from the closed forms and their analytic slopes through `detmath` only, read by one cubic Hermite per evaluation. The table's bytes are one digest on every platform: `6a4a93237b5cf90a`.
- `Circ` and `Bounce` (6 eases) evaluate their closed form with `sqrt` and IEEE arithmetic only: Circ has infinite slopes at its ends and Bounce has kinks, so a table would miss by 0.0325 and 0.004.
- Linear is the identity.
- The digest of 1,000,000 evaluations per ease is pinned in `engine/tween/src/pinned.hpp` (`tween.eases`, the probe `tween/eases-pinned`); `jage tween eases` prints path, error and digest per ease.

Measured by `jage tween eases` on a Mac mini (arm64 macOS, 2026-11-18); the errors are float rounding (2.98e-08 is half a float step at 1):

| Ease | Path | Largest error against the closed form in double | Digest of 1,000,000 evaluations |
|---|---|---|---|
| `Linear` | identity | 2.98e-08 | `72bd67b0e18208bd` |
| `InSine` | table | 1.03e-07 | `29a84a0e6148903e` |
| `OutSine` | table | 8.58e-08 | `3f3b7846f21ddf82` |
| `InOutSine` | table | 1.02e-07 | `5bafc0f0261ff3cc` |
| `InQuad` | table | 8.83e-08 | `76002400718e3449` |
| `OutQuad` | table | 5.88e-08 | `193a9a16ee7098e2` |
| `InOutQuad` | table | 8.84e-08 | `152a2f58bc1ff70d` |
| `InCubic` | table | 1.18e-07 | `e09f358ab227c33c` |
| `OutCubic` | table | 5.45e-08 | `fd1ec09239fead68` |
| `InOutCubic` | table | 1.17e-07 | `a246be4a9041fc6e` |
| `InQuart` | table | 1.65e-07 | `98b0544d366b19fb` |
| `OutQuart` | table | 7.75e-08 | `2ebc3a52d59ce44d` |
| `InOutQuart` | table | 1.67e-07 | `131c15c450cd5995` |
| `InQuint` | table | 1.91e-07 | `38d847456c46032c` |
| `OutQuint` | table | 7.74e-08 | `9360a613df7775a0` |
| `InOutQuint` | table | 1.95e-07 | `af89398db129d337` |
| `InExpo` | table | 2.40e-07 | `4b3bb592ee63e67e` |
| `OutExpo` | table | 7.96e-08 | `b39c791fe1d59052` |
| `InOutExpo` | table | 2.40e-07 | `62c5bb70de6b3960` |
| `InCirc` | closed form | 2.98e-08 | `c2e92290447a98c3` |
| `OutCirc` | closed form | 2.98e-08 | `5e0f88e402dbddaf` |
| `InOutCirc` | closed form | 2.98e-08 | `fd55a85ae98f058d` |
| `InBack` | table | 1.93e-07 | `212c0be049b70167` |
| `OutBack` | table | 1.30e-07 | `2d7e203ff46bc1f7` |
| `InOutBack` | table | 2.08e-07 | `cea838a931e4172b` |
| `InElastic` | table | 5.53e-07 | `ab26d988b1b22231` |
| `OutElastic` | table | 1.90e-07 | `3b37321c99ffdb97` |
| `InOutElastic` | table | 4.98e-07 | `3438923c98fe80f4` |
| `InBounce` | closed form | 2.98e-08 | `ad9850a02b652dfb` |
| `OutBounce` | closed form | 2.98e-08 | `f460fd3a13cf8f82` |
| `InOutBounce` | closed form | 2.98e-08 | `27d03cceda8b7e3d` |

## Control

`tw::control(world, handle, c, argument)` and `tw::control_all(world, filter, c, argument)` with `Filter{By::Entity | Tag | Group | All, value}`:

| Control | Effect |
|---|---|
| `Pause`, `Resume` | the track stops and goes on at its phase |
| `Rewind` | the start of the play (the start of the delay when there is one), the start value written, paused |
| `Restart` | the start of the play again (delay included; the end for a negative time scale), the start value written at once, running |
| `Complete` | the end value of the loop mode now (`Yoyo` with an even count: the start; `Incremental`: start plus loops times the span), `Completed` |
| `Kill` | the track ends where it stands, `Killed` |
| `Seek` | the phase at `argument` seconds of the play, the delay included, written at once; a negative or non-finite time is refused with one Error; past the end it completes the track, or holds it at its end for a negative time scale |
| `TimeScale` | the track's own time scale to `argument`; a negative combined time scale on an endless or delayed track is refused with one Error |

A handle of a killed, ended or replaced track answers false and changes nothing; a handle of another world is refused with one Error (section "Handles"). `alive` and `phase` read a track. `tw::retarget(world, handle, new_to, restart_clock)` (with `schema::Vec3`, `schema::Quat` and `tw::Value` overloads, and `CommandBuffer` twins for chunk jobs) updates the end value of a running or paused forward track while keeping the value continuous within `1e-6` at the step of the call (retargeting a reversed track is refused with one Error; retargeting an ended or killed handle answers false and changes nothing). With `restart_clock = false` (default), `from` is solved analytically on the unchanged clock only for a forward, single-loop `Restart` track that is not in a hold and has `1 - alpha > 1e-4` (and total angle below pi for a field quaternion); in every other case (multi-loop `Restart`, `Yoyo`, `Incremental`, near the end with `1 - alpha <= 1e-4`, field quaternion past pi, inside a loop or end delay hold, or when `restart_clock = true`), `retarget` takes the restart path: `from = cur`, `to = new_to`, phase reset to 0 and holds cleared (continuity holds by `eased(0) == 0`, so single-loop and multi-loop `Restart` end at `new_to`, `Yoyo` with an even loop count ends at `cur`, `Yoyo` with an odd count ends at `new_to`, and `Incremental` ends at `cur + loops * (new_to - cur)`; retargeting during a loop or end delay cancels the hold and starts smoothly from `cur` toward `new_to`; `tween.channels`: `retarget_keeps_value_continuous_within_1e_6_with_and_without_clock_restart`, `retarget_near_the_end_stays_continuous`, `retarget_on_loops_ends_where_the_manual_says`). `set_group_time_scale(world, group, time_scale)` applies at once to the group's running tracks and to the starts that follow, refusing a negative time scale with one Error while the group holds an endless or delayed track. Control by filter visits tracks in query chunk order; an invalid argument emits one Error per track it visits.

## Events

Kernels record events only for watched tracks (into the per-world ordered event list) or tracks that opted in to `TweenEvents` (`Spec::record_events = true` or `tw::record_events(world, handle)`). An unwatched track without `record_events` writes nothing in the hot loop, skips cold spec reads on loop boundaries and adds no `TweenEvents` component to its entity (`tween.events`: `one_hundred_thousand_unwatched_tracks_write_no_events`).

- **Per-world ordered event list (`tw::EventEntry`, `tw::take_events`)**: a track is watched when started with `Spec::watched = true` or when `tw::watch(world, handle)` (or `tw::watch(cmd, handle)` from a chunk job) attaches a watch later; attaching a watch after the start reports only subsequent events and none before (`tween.events`: `watch_attached_after_start_reports_next_event_and_none_before`, `watch_from_chunk_job_and_late_record_events`). Pool workers push watched events into their own per-worker slot (`jobs::kMaxWorkers` slots) without locks, foreign threads push into a mutex-guarded overflow slot, and main-thread calls (kills, replacements, immediate zero-duration completions) push into the world's main-thread buffer; entries recorded without a `Simulation` carry over when a `Simulation` attaches, entries pending in a `Simulation` return to the loose list when it detaches, and destroying the world drops any uncollected loose entries (`tween.events`: `watched_events_survive_a_simulation_attaching_and_leaving`). The watched event list is process state, not world state: entries are suppressed only while `Simulation::predict()` runs (resimulation adds no duplicates), while every other step, including steps after a snapshot restore for save load, editor scrubbing or replay, records them; `TweenEvents` on the entity is the rollback-exact form (`tween.events`: `a_save_load_and_a_scrub_fire_their_watched_entries`, `a_prediction_adds_no_duplicate_watched_entries`, `a_resimulated_step_adds_no_list_entries`). `tw::take_events(world, out)` drains the start queue, gathers all slots, sorts by total order `(step, entity, lane, slot, kind)` (equal across 1, 2, 4, 8, 72, all workers and inline; `tween.events`: `ordered_list_is_equal_on_every_worker_count`) and clears the per-world list while retaining `out`'s capacity; consumers must call `tw::take_events` each step to bound buffer growth and keep allocations at zero after warm-up. A loop boundary at offset 0 fires `LoopDone` once per loop over 100 loops (`tween.events`: `loop_event_at_offset_zero_fires_once_per_loop_over_one_hundred_loops`), and a kill reports `Killed` once (`tween.events`: `kill_reports_on_kill_once`).
- **Opt-in `TweenEvents` on the entity (`Spec::record_events`, `tw::EventReader`)**: when requested per tween for gameplay readers or replication, `TweenEvents` holds the entity's records of the last two steps, each with its step: `Started` (fires when a delayed tween's delay ends; a tween without a delay starts immediately and does not emit `Started`), `LoopDone` (with the loop), `Completed`, `Killed`, `Rewound`, each with the track's serial, lane and slot (`Event::slot`). A control or start between steps records into the step that runs next, so the records of the step just run stay readable until that step. `tw::EventReader` (kept by the caller, so reading allocates nothing after warm-up) gathers the records of the current tick in query order, after the Predicted group, and then calls `fn(const tw::Event&)` per record; `fn` may start and control tweens (`tween.control`: `records_survive_controls_between_steps_and_inside_the_reader`).

## Errors

A start with a non-finite or negative duration, delay or speed, a non-finite time scale, a negative time scale with an endless loop count or a delay, a loop count of 0 or below -1, an endless tween of duration 0, a non-finite target, a zero quaternion, an entity that is not alive or has no `Transform`, or a field that cannot be bound returns an invalid handle and emits one Error through `core::emit` that names the cause; it writes nothing into the world (`tween.errors`: `bad_input_gives_an_invalid_handle_and_one_error`). Control with an invalid argument (non-finite, negative `Seek`, or negative `TimeScale` on an endless or delayed track) returns false with one Error.

## The keep window

A track that completes or is killed switches its enable bit off; it stays on the entity for a number of base steps (64 by default, `tw::set_keep_steps(world, n)` up to 65,535, stored in the world's `TweenSettings` and in each track's cold spec) and is then removed together with its cold spec companion through the world's command buffer by the kernel of its lane (`tween.transform` or `tween.fields`, after it stepped the chunk), on the first step divisible by 8 (`kSweepEvery`) at or after the window's end; the step that removes an entity's last track leaves its `TweenEvents`, which `tween.events` removes on a later such step once its records are stale. The step count makes the removal deterministic and part of the hashed state. A paused track, a rewound one among them, is never removed; it stays until it is resumed, restarted or killed (`tween.lifetime`: `an_ended_track_stays_for_its_window_then_goes`).

- A tween started again inside the window only rewrites the row and sets the bit: 1,000 entities tweened every 10 steps over 1,000 steps make no structural move after the first start (`tween.lifetime`: `a_tween_started_again_and_again_moves_no_row`).
- During the window the lane kernels skip a chunk whose enable words are all zero without touching a row, and check the rows that are off on every eighth step; `tween.events` has a query only over entities that lost their last track (`ecs::QueryDesc::absent`, chapter 06), so it holds no chunk, starts no job and costs no dispatch while tweens run or after they went; after the window the tracks are gone, the queries have no chunks, and the tween systems run no chunk, start no job and open no profiler zone (`tween.lifetime`: `nothing_tweening_costs_no_chunk_no_zone_no_counter`, which also sees the zones and counters while tracks run).
- A transform track whose entity loses its `Transform` ends as `Killed` without writing and is swept after its keep window (`tween.lifetime`: `a_removed_transform_ends_its_tracks_as_killed`).
- Removing a track component directly outside the sweep (`World::remove` on `TweenPosition`, `TweenRotation`, `TweenScale` or `TweenFields`) removes its orphaned cold spec companion on the next step (`tween.lifetime`: `removing_a_track_outside_the_sweep_removes_its_cold_companion`).
- A destroyed entity takes its tracks with it.

## Systems, zones and counters

| System | Group and order | Writes |
|---|---|---|
| `tween.drain` | `Predicted`, -895 | drains the world's managed start queue into ECS tracks when pending records exist; skipped without opening a zone otherwise |
| `tween.transform` | `Predicted`, -890 | the three hot transform tracks (`TweenPosition`, `TweenRotation`, `TweenScale`), `TweenChannels`, their four cold spec companions (`TweenPositionSpec`, `TweenRotationSpec`, `TweenScaleSpec`, `TweenChannelSpecs`), `Transform`, a root's `WorldPosition` with it, `TweenEvents`; removals of ended tracks and specs through the command buffer |
| `tween.fields` | `Predicted`, -889 | `TweenFields`, `TweenFieldSpecs`, `TweenEvents`, a root's `WorldPosition` with a field of its `Transform`, and the write set above |
| `tween.world` | `Predicted`, -888 | reads `ecs::Parent` and internal world-space markers (`TweenWorldDriver` is an extra singleton entity created when the first world-space track starts, counting in entity totals, saves and hashes as `TweenSettings` does); steps world-space transform tracks top-down by hierarchy depth after `tween.transform` and writes `Transform`, a root's `WorldPosition` with it, tracks, specs and `TweenEvents`; holds no chunk when no world-space track exists |
| `tween.delays` | `Predicted`, -887 | `TweenDelays` on the `TweenSettings` singleton; steps standalone delay tracks in world state and removes ended tracks after their keep window; holds no chunk when no delay exists |
| `tween.events` | `Predicted`, -880 | reads `TweenEvents` of entities without a track; removals through the command buffer |
| `tween.dispatch` | `Predicted`, -879 | delivers this step's watched events (`tw::take_events`) and entity-destruction notices to C# in one batch when callbacks or awaits are active; skipped without opening a zone otherwise (and suppressed during `Simulation::predict` resimulation) |
| `tween.present.frame` | `Presentation`, 0 | drains pending stage starts and steps `Point::Frame` rows when stage work exists (guarded by frame cycle so a frame already stepped from `Behaviours.Tick` is not stepped twice); skipped without opening a zone otherwise |
| `tween.present.late` | `Presentation`, 100 | drains pending stage starts and steps `Point::Late` rows when stage work exists; skipped without opening a zone otherwise |

The Simulation opens one profiler zone per system that runs. The systems count per step `tween-position-rows`, `tween-rotation-rows`, `tween-scale-rows`, `tween-field-rows`, `tween-completions`, `tween-removals`, `tween-starts` and `tween-frame-writes` (subsystem `tween`). The first tween kernel of a step emits the step before; the counts of a step after which no tween kernel ran are emitted, unmerged, with the next step a tween kernel runs. Each worker counts into its own cache line.

## Presentation tier (`tween::Stage` and `jage_tween_present`)

The sequencer uses `read_field` and `write_field` with a resolved component pointer and its matching `FieldBinding`. Each successful property or enable write adds one to the same stage counter via `count_frame_write`. Chapter 54 describes its per-entity network check. A field tween still uses the world-wide check below.

`tween::Stage` (`jage/tween/stage.hpp`) is a per-world presentation container held outside the ECS world (`Stage::of(world)` / `Stage::find(world)`), torn down automatically when the world is destroyed (`ecs::on_world_destroy`). Starting, stepping or killing any number of non-ECS stage rows leaves `ecs::world_hash(world)` unchanged.

- **Chunked SoA pools and zero allocations:** Scalar float rows sit in 1,024-row `FloatChunk` arrays and multi-component values (`Vec2`, `Vec3`, `Vec4`, `Color`, `Quat`, `double`, integer kinds, `bool`) sit in 256-row `WideChunk` arrays. Serial lookup (`SerialMap`) and intrusive per-target lists (`TargetHeads`, keyed by `(TargetKind, target)` so entity, material, audio-bus and audio-parameter domains never collide on equal numeric ids) use open addressing with backward-shift deletion so steady-state starts, steps, completions and kills allocate zero native bytes after warm-up (`tween.stage`: `zero_native_allocations_after_warm_up`). Stage handles carry `Lane::Stage` (`0x80`) and the owning world's `(world_slot, world_epoch)` from `world_slot_of(world)`, refusing cross-world handles with one `Error` diagnostic (`tween.stage`: `cross_world_stage_handle_is_refused`). When a stage holds at least 4,096 active float rows across multiple chunks and the job pool is running, `Stage::step` dispatches float chunks via `jobs::parallel_for` and applies writers, events and row frees on the main thread in deterministic chunk and row order.
- **Timing points, clocks and group time scales:** Each row runs at `Point::Frame` (between `Update` and `LateUpdate` in C# behaviours via the shared native `tween_stage_frame` seam, and in `tween.present.frame` order 0, guarded by `last_frame_cycle` so a cycle stepped from behaviours is never stepped twice) or `Point::Late` (`tween.present.late` order 100), using either the simulation-scaled frame delta (`scaled_ns`, 0 while the simulation is paused or held) or the unscaled frame delta (`unscaled_ns`). Phase uses 64.64 `core::LoopTime` with nanosecond increments derived once from duration and rate, so long presentation loops do not drift in float. `tw::set_group_time_scale` (and C# `Tweens.SetGroupTimeScale`) forwards to the world's `Stage` as well as simulation tracks, and a newly created `Stage::of(world)` seeds its group rates from `TweenSettings::groups`. `From` (`Spec::from`) swaps start and target and writes the starting value immediately at the start call (`tween.stage`: `from_flag_writes_start_value_immediately`). `Stage::step` and C# `Tweens.StepStage` also allow explicit manual stepping in tests and custom loops.
- **Property-slot replacement rule:** Starting a second stage tween on the same `(writer, target, property)` kills any prior live row on that property with one `Killed` event before inserting the new row, regardless of whether the new row reuses a lower or higher chunk row index (`tween.present`: `second_tween_on_same_property_kills_previous_even_at_lower_row_index`). Both absolute and relative starts replace the prior row on that property: a from-less absolute or relative start reads the property's current live value first (picking up the prior row's last written value) and then kills the prior row so two rows never fight over the same property. `Writer::None` and `Writer::ManagedSetter` do not carry a shared property slot and can run concurrently on the same target.
- **Presentation writers and `jage_tween_present`:**
  - `Writer::PropertyBlock`: reads (`renderer_property_block_snapshot`) and writes (`renderer_property_block_set`) `renderer::PropertyBlock` float, colour or vector properties via direct bindings (`tween::present::bind_property_block` / `unbind_property_block`) or the scripting surface. A from-less start refuses with one `Error` diagnostic if the current property value cannot be read.
  - `Writer::RuntimeMaterial`: reads (`material_get`) and writes (`material_set`) `renderer::RuntimeMaterial` float, colour or vector properties via direct bindings (`tween::present::bind_material` / `unbind_material`) or the scripting surface, refusing a from-less start with one `Error` if unreadable.
  - `Writer::AudioBus` and `Writer::AudioParameter`: reads (`audio_bus_get`, `audio_parameter_get`) and writes (`audio_bus_set`, `audio_parameter_set`) `audio::Engine` bus volume and named parameter targets via `tween::present::bind_audio` or the scripting audio surface, refusing a from-less start with one `Error` if unreadable. Audio-parameter targets are hashed by UTF-8 FNV-1a 64 on both C++ and C# sides so events, `await` and `Tweens.KillAudioParameter(name)` match the native row.
  - `Writer::ManagedSetter`: collects stepped values per point and delivers them to C# in one batched callback (`JageTweenManagedFn`) with zero managed allocations after warm-up; re-entrant `StepStage` or dispatch calls are refused with one `Error`.
  - `Writer::EntityField` (decision D2): writes a reflected ECS component field at frame rate when explicitly opted in (`Stage::start_field` or C# `Tween.Field(...).Frame()` / `.Late()`). Each write increments `Stage::frame_writes()` (`Tweens.FrameWrites`) and emits the `tween-frame-writes` profiler counter. `Stage::step` caches the refusal check once per step; while a `sim::Recorder` (`Simulation::recording()`, chapter 17) or a replication session (`NetTime` component present in the world) is active, entity-field frame writes are refused with one `Error` diagnostic and an invalid handle, and any in-flight row is refused and killed on step without mutating the component (`tween.stage`: `frame_writes_are_counted_and_refused_under_recorder`, probe `tween/frame-writes-flagged`).
  - `Writer::None`: evaluates the SoA float chunk directly (used by Load A-stage benchmarking).
- **Server profile omission:** `jage_tween_present` links `jage::renderer`, `jage::audio` and `jage::scripting`, is RELAXED (chapter 02, "Floating point"), and is excluded when `JAGE_PROFILE STREQUAL "server"`. Without `jage_tween_present`, `tween::present_available()` returns false and presentation target starts (`PropertyBlock`, `RuntimeMaterial`, `AudioBus`, `AudioParameter`) emit one `Warning` diagnostic and return an invalid handle (`tween.stage`: `server_profile_without_present_twin_warns_and_refuses_presentation_targets`).
- **Target cleanup:** `Stage::control_all(Filter{Filter::By::Entity, id}, ...)` (C# `Tweens.Kill(entity)`) affects only entity-domain rows (`EntityField` and `PropertyBlock`) and never kills material or audio-bus rows sharing the same numeric id (`tween.stage`: `entity_filter_does_not_kill_material_or_bus_with_same_numeric_id`). `Stage::kill_target(writer, target)` (used by `unbind_property_block`, `unbind_material` and `Tweens.KillAudioParameter`) kills one target domain, and `Stage::kill_target(target)` (C# `Tweens.KillTarget`) kills across all domains in O(rows-on-target) time.

## Components and layout

Each track splits into a hot clock (`TweenClock`, 48 B) held inside the lane component and a cold spec (`TweenSpec`, 48 B) held in a companion column implied by the lane component. While a forward local clock stays inside its loop (`inside_loop`), the per-step kernels read and write only the hot column and leave the cold spec column untouched (neither read nor change-version stamped, sweep steps included when every row in the chunk is running; `tween.layout`: `hot_clock_is_48_bytes_or_fewer_and_lanes_match_split_sizes` and `cold_spec_columns_stay_untouched_while_forward_clocks_stay_inside_loop`). On a loop boundary, delay end or loop/end delay hold the slow path reads the cold spec without stamping it; only completion, rewind or kill stamps and writes `off_since`.

| Component | Fields |
|---|---|
| `TweenClock` (struct, 48 B, version 2) | `phase`, `per_step` (`LoopTime`), `loops`, `step_hz`, `ease`, `loop`, `flags` (`kFlagReverse`, `kFlagWatched`, `kFlagRecordEvents`), `axis_mask`, `channel_flags` (`kChanHasLoopDelay`, `kChanHasEndDelay`, `kChanHoldingLoop`, `kChanHoldingEnd`, `kChanWorld`) |
| `TweenSpec` (struct, 48 B) | `time_scale`, `own_time_scale` (32.32), `duration`, `delay`, `loop_delay`, `end_delay`, `serial`, `tag`, `off_since`, `group`, `keep` |
| `TweenPosition`, `TweenScale` (72 B) | `clock`, `from`, `to` |
| `TweenPositionSpec`, `TweenScaleSpec` (48 B) | `spec` (`TweenSpec`), implied by `TweenPosition` / `TweenScale` |
| `TweenRotation` (96 B) | `clock`, `from`, `to`, `axis`, `angle` (Euler: degrees in `from` and `to`) |
| `TweenRotationSpec` (48 B) | `spec` (`TweenSpec`), implied by `TweenRotation` |
| `TweenChannels` (224 B) | `tracks`: `TweenChannelTrack` (104 B: `clock`, `from`, `to`, `axis`, `angle`, `lane`), two inline, added only when concurrent disjoint-axis tracks share a lane |
| `TweenChannelSpecs` (112 B) | `specs`: `TweenSpec` (48 B), two inline, parallel to `TweenChannels.tracks` |
| `TweenFields` (272 B) | `tracks`: `TweenFieldTrack` (128 B: `clock`, `type`, `offset`, `kind`, `components`, `from[4]`, `to[4]` in double), two inline |
| `TweenFieldSpecs` (112 B) | `specs`: `TweenSpec` (48 B), two inline, parallel to `TweenFields.tracks` |
| `TweenEvents` (88 B) | `events` (`TweenEventRecord`: `tick`, `serial`, `loop`, `lane`, `slot`, `kind`; four inline), `tick` (the newest record's step) |
| `TweenDelays` (400 B) | `tracks`: `TweenDelayTrack` (96 B: `clock`, `spec`), four inline, enableable component on the `TweenSettings` entity holding standalone `tw::delay` / `Tweens.Delay` tracks in world state |
| `TweenSettings` (singleton, version 2) | `keep_steps`, `world_time_scale` (32.32 world-wide tween time scale, `tw::set_world_time_scale` / `tw::world_time_scale`), `groups` (`TweenGroupTimeScale`: the group time scales) |

Bytes per row per lane before and after the hot/cold split (with R4's channel fields in `TweenClock`'s existing 48 B footprint and `loop_delay`/`end_delay` in `TweenSpec`):

| Lane / struct | Before (hot row) | After hot row | After cold companion | Hot delta |
|---|---|---|---|---|
| `TweenClock` | 88 B | 48 B | 48 B (`TweenSpec`) | -40 B (-45.5 %) |
| `TweenPosition` | 112 B | 72 B | 48 B (`TweenPositionSpec`) | -40 B (-35.7 %) |
| `TweenRotation` | 136 B | 96 B | 48 B (`TweenRotationSpec`) | -40 B (-29.4 %) |
| `TweenScale` | 112 B | 72 B | 48 B (`TweenScaleSpec`) | -40 B (-35.7 %) |
| `TweenChannelTrack` | n/a | 104 B | 48 B (`TweenSpec` slot) | overflow only |
| `TweenFieldTrack` | 168 B | 128 B | 48 B (`TweenSpec` slot) | -40 B (-23.8 %) |
| `TweenFields` (2 inline slots) | 352 B | 272 B | 112 B (`TweenFieldSpecs`) | -80 B (-22.7 %) |

## Determinism

- Every derivation of `jage_tween` is STRICT (chapter 02, "Floating point"): no contraction, no fast math, `detmath` for every transcendental.
- The scenarios `tween-mix`, `tween-jobs`, `tween-queue` and `tween-channels` (`jage world determinism --scenario <name>`) cover every lane, ease, loop mode, control, lifetime path, chunk-job request, queued start and R4 channel capability (axis mask composition, world space under moving parent hierarchies, `FromTo`, `retarget`, `loop_delay` and `end_delay`): each produces the exact same world hash with 1, 2, 4, 8 and all workers and inline (`tween.determinism`, `tween.world_determinism`, probe `tween/determinism-workers`).
- Snapshots at step 400 restored into a new world continue identically (`tween.determinism`: `a_snapshot_at_step_four_hundred_continues_identically`; `tween.channels`: `snapshot_with_channels_continues_identically`).
- The digests of the ease table and of the evaluations and the final hashes of `tween-mix` (`0xc910829d29b418a7`), `tween-jobs` (`0x9a29cf355c68b6c2`), `tween-queue` (`0x93cfa0d045aaeb0f`) and `tween-channels` (`0xdf970941e9d7d09c`) are pinned from macOS arm64; the same tests run on Linux and Windows in the nightly, and a platform that differs fails them.

## Allocations

After warm-up the tween code allocates nothing: kernels on every chunk, starts, concurrent disjoint-axis `move_x`/`move_y` tracks, `retarget`, restarts, pauses, kills, seeks, watched-event `take_events` reads, `EventReader` reads, more records than the four inline ones, and tracks removed after their window and started again, over 500 steps of 2,000 entities (`tween.allocations`: `none_after_warm_up`). The test verifies two channels: `operator new` allocations via `jage::test_alloc` (chapter 02, "Allocation watch") and `schema::Buffer` heap growth (which uses `std::malloc` outside `operator new`) by watching `TweenEvents.events.capacity()`, `TweenFields.tracks.capacity()`, `TweenFieldSpecs.specs.capacity()`, `TweenChannels.tracks.capacity()` and `TweenChannelSpecs.specs.capacity()` before and after each step for every entity that keeps the component and asserting zero capacity growth. The engine allocates around it, counted apart and printed by the test (Mac mini, 2026-11-18): `ecs::World::add` in a start that adds the track (2,610 for 200 such starts: its type list), `ecs::World::playback` (3,820 over the 500 steps) and `ecs::run_systems` (2.0 per step for the tween systems); these are the ECS's own. A `TweenEvents`, `TweenChannels`, `TweenChannelSpecs`, `TweenFields` or `TweenFieldSpecs` buffer keeps its block when it shrinks; `TweenSettings.groups` is not mutated inside the measured window.

## `jage tween`

- `jage tween info`: the systems with their order and access, the components and their sizes, the Fields write set, the table, the keep default.
- `jage tween eases [--samples N]`: per ease the path (identity, table, closed form), the largest error against the closed form in double, and the digest of N evaluations (default 1,000,000).
- `jage tween bench [--load A|A-stage|B|C|D|idle|window|write-set|all] [--entities N] [--workers N] [--steps N] [--rounds N]`: median milliseconds per step or frame. A: 100,000 Fields tracks on a float field (simulation tier). A-stage: 100,000 float rows in `tween::Stage` (presentation tier, plan bound 0.40 ms 1-thread and 0.12 ms 8-workers). B: 100,000 `TweenPosition`. C: 100,000 entities with position, rotation and scale. D: 1,000 tweens of every lane, ease and loop mode, inline. idle: the tween systems' cost per step (`Simulation::run`) and per frame (`Simulation::frame` with nothing on stage), one attach against eight more. window: 100,000 ended tracks inside the keep window, the kernel's skip per chunk and its check of an off row on a sweep step. write-set: load A with the superset against the one written type. Exits non-zero if any requested load fails.

## Measured

Apple M5 Pro (15 cores), macos-clang, 2026-11-28. Simulation-tier loads A, B, C, D, idle-step and window were measured interleaved with the commit before (the base below; 1-minute load 2.43 to 2.88). Presentation-tier Load A-stage and frame-based idle were measured on the same machine (2026-11-28, 1-minute load 1.20 to 1.25) with three rounds of `jage tween bench --steps 200 --rounds 3`:

| Load | One thread (median / 3-round range) | Base beside it | Plan bound | T1 finished bound | 8 workers (median / 3-round range) | Base beside it | Plan bound | T1 finished bound |
|---|---|---|---|---|---|---|---|---|
| A-stage: 100,000 stage float rows | 0.265 ms (0.262 to 0.269 ms) | | 0.40 ms | | 0.091 ms (0.088 to 0.097 ms) | | 0.12 ms | |
| A: 100,000 Fields tracks (simulation) | 0.711 ms (0.708 to 0.716 ms) | 0.701 ms (0.697 to 0.706 ms) | 0.40 ms | 0.81 to 1.00 ms | 0.299 ms (0.296 to 0.318 ms) | 0.292 ms (0.289 to 0.313 ms) | 0.12 ms | 0.39 to 0.51 ms |
| B: 100,000 `TweenPosition` | 0.510 ms (0.490 to 0.514 ms) | 0.442 ms (0.441 to 0.449 ms) | 0.60 ms | 0.47 to 0.58 ms | 0.174 ms (0.171 to 0.183 ms) | 0.166 ms (0.160 to 0.173 ms) | 0.15 ms | 0.25 ms |
| C: 100,000 entities, three lanes | 2.372 ms (2.356 to 2.397 ms) | 2.274 ms (2.259 to 2.394 ms) | 4.0 ms | 2.25 to 3.08 ms | 0.514 ms (0.501 to 0.534 ms) | 0.511 ms (0.505 to 0.528 ms) | 0.8 ms | 0.61 to 0.80 ms |
| D: 1,000 mixed, inline | 15.0 us (15.0 to 15.0 us) | 15.0 us (15.0 to 15.0 us) | 15 us | 19 us | | | | |

- Plan bound miss: A one thread 0.711 ms above plan bound 0.40 ms (below T1 finished bound 0.81 to 1.00 ms).
- Plan bound miss: A 8 workers 0.299 ms above plan bound 0.12 ms (below T1 finished bound 0.39 to 0.51 ms).
- Plan bound miss: B 8 workers 0.174 ms above plan bound 0.15 ms (below T1 finished bound 0.25 ms).
- Plan bound miss: Load C scaling 4.66 times below plan bound 5 times (above T1 finished bound 2.7 to 4.1 times).
- Load C scaling between one thread and 8 workers: 4.44 to 4.70 times (median 4.66 times; base beside it: 4.28 to 4.74 times, median 4.45 times; plan bound 5 times; T1 finished bound 2.7 to 4.1 times), above what `jage jobs bench` reaches on this machine (2.8 to 3.8 times; a profile of load B on 8 workers spends as many samples in the pool's condition wait as in the kernel).
- Load D: 15.0 us (meets plan bound 15 us and T1 finished bound 19 us); 43 % of its samples are `detmath::sincos` with its range reduction (35 % `sincos` alone) for the rotation rows (a rotation one per row and step, an Euler rotation three).
- Nothing tweening: 21.33 ns per step (3-round range 10.88 to 25.90 ns; R4 r3 run 18.00 ns, plan bound 100 ns; T1 finished bound 15.0 to 26.3 ns) and 13.46 ns per `Simulation::frame()` with nothing on stage (3-round range 13.17 to 13.50 ns; plan bound 100 ns), the difference of 1 and 9 attaches over 100,000 entities.
- Inside the keep window: 100,000 ended unwatched tracks fit in 1,389 chunks (base: 1,334 chunks; +8 B in cold `TweenSpec` for `loop_delay` and `end_delay`) and cost 43.8 us per step (range 43.6 to 45.3 us; base beside it 39.4 us, range 37.5 to 40.1 us); the transform kernel skips a chunk in 13.02 to 13.76 ns (base 10.83 to 10.96 ns) and checks an off row in 1.28 to 1.30 ns every eighth step (base 1.18 to 1.31 ns).
- What moved in R4: `TweenClock` stays 48 B (schema version 2) by placing `axis_mask` and `channel_flags` in its existing tail padding and storing loop/end delay countdowns in `phase.fraction` while holding; `TweenSpec` adds `loop_delay` and `end_delay` (40 B to 48 B); `tween.world` holds 0 chunks on local loads. Because `TweenClock` and `TweenSpec` gained reflected fields in the world schema, the pinned final hashes of `tween-mix` (`0xb8c9ebad73a84699`), `tween-jobs` (`0x1c25e8b80ef92952`) and `tween-queue` (`0x9d8934c124707ccc`) changed alongside the new `tween-channels` scenario (`0xd7e8b9209933723e`, updated from `0xc7330f24876bef76` after fixing masked Euler branch selection and retarget loop/near-end restart rules); every worker count (1, 2, 4, 8, all) and inline match identically.
- The Fields write superset against the types load A writes: -3 to 2 us per step (T1), within the noise of the step.
- These loads were not measured on a phone.

## C# surface

`Jage.Tweens` (`csharp/Jage.Runtime/Tweens.cs`) exposes both tiers over `JAGE_ABI_TWEEN`, 20 functions appended to `JageApi` after `JAGE_ABI_ASSETS_BIND` (`tween_queue`, `tween_drain`, `tween_control`, `tween_control_all`, `tween_state`, `tween_events`, `tween_ease_sample`, `tween_set_group_rate`, `tween_group_rate`, `tween_set_keep_steps`, `tween_keep_steps`, `tween_is_tweening`, `tween_set_dispatch`, `tween_start_commands`, `tween_control_commands`, `tween_control_all_commands`, `tween_set_queue_capacity`, `tween_set_world_rate`, `tween_world_rate`, `tween_watch`; rows 639 to 658), and `JAGE_ABI_TWEEN_STAGE`, 9 functions appended after `JAGE_ABI_TWEEN` (`tween_stage_queue`, `tween_stage_drain`, `tween_stage_control`, `tween_stage_control_all`, `tween_stage_state`, `tween_stage_point`, `tween_stage_frame_writes`, `tween_stage_set_dispatch`, `tween_stage_frame`; rows 659 to 667). From-less stage audio-bus starts read live bus volume through `audio_bus_get` in its own appended audio group `JAGE_ABI_AUDIO_APPENDED` (row 668, chapter 30). `engine/tween` provides the rows through `scripting::provide`; a build without it (the editor and scripting test binaries) reports each row once with "this build carries no tweens", except the two dispatcher installers `tween_set_dispatch` and `tween_stage_set_dispatch`, which every start of `Jage.Runtime` calls and which do nothing there without a word, since no step of such a build calls a dispatcher (`scripting.types` `a_runtime_start_without_tweens_logs_no_error`).

```csharp
using Jage;
using Jage.Components;
using Jage.Tweens;

Tween.Move(door, new Vec3(0, 2.5f, 0), 0.5f)
    .Ease(Ease.OutBack)
    .Loops(2, Loop.Yoyo)
    .Tag(77u)
    .OnComplete(state, static s => s.Opened++);

Tween.Field(lamp, Lamp.intensityField, 4f, 0.25f).Ease(Ease.Linear);
Tweens.Delay(0.5f, state, static s => s.Armed = true);
TweenEnd end = await Tween.Scale(badge, new Vec3(1.2f, 1.2f, 1.2f), 0.2f).WithCancellation(ct);

// Presentation stage: material, property block, audio, managed setter, and opted-in frame field write
Tween.MaterialFloat(mat, "_Smoothness", 0.9f, 0.3f).Unscaled();
Tween.PropertyBlockColor(entity, "_BaseColor", Color.White, 0.2f).Late();
Tween.BusVolume(sfxBus, 0.25f, 0.4f).Unscaled();
Tween.AudioParameter("tension", 1.0f, 0.5f);
Tween.Value(uiState, static (s, v) => s.Alpha = v, 0f, 1f, 0.2f).Unscaled();
Tween.Field(entity, Health.hpField, 100f, 0.2f).Frame();
```

- **16-byte handle and shared start queues:** `Tween` is a 16-byte sequential struct (`owner`, `serial`, `lane`, `worldEpoch`, `worldSlot`), matching `jage::tween::Handle` byte for byte, with `lane == 0x80` (`Lane::Stage`) identifying a presentation stage handle. World identity comes from the single source `tw::world_slot_of(world)` (65,535 slots times 256 epochs), copied into both `JageTweenQueue` and `JageTweenStageQueue` (`world_slot`, `world_epoch`) and every handle; both the C# and native (`detail::own_handle`) boundaries refuse a handle from another world (or a recreated world) with one `tween` Error and change nothing. Simulation starts (`Tween.Move`, `Scale`, `Rotate`, `RotateEuler`, `Field<T>`, standalone `Tweens.Delay`, and the explicit-`World` overloads on `Tweens`) append `JageTweenRecord` into `JageTweenQueue` (2,048 records by default, configurable via `Tweens.SetQueueCapacity`/`QueueCapacity`) with zero ABI crossings and zero managed allocations. Stage starts (`Tween.Value`, `PropertyBlockFloat/Color/Vector`, `MaterialFloat/Color/Vector`, `BusVolume`, `AudioParameter`, each with both live-read from-less and explicit-`from` overloads) append `JageTweenStageRecord` into `JageTweenStageQueue` (2,048 records and a pinned 64 KiB UTF-8 property-name arena) with zero ABI crossings and zero managed allocations. When a start reaches capacity before a step drains the queue, it drains automatically before writing the new record. `tween.drain` (-895) drains simulation starts, `tween.present.frame` / `tween.present.late` (and `Behaviours.Tick` via `tween_stage_frame`) drain stage starts, and control or query calls (`Pause`, `Kill`, `IsAlive`, `IsPlaying`, `Progress`, `LoopsDone`, `Tweens.IsTweening`, `Tweens.Flush`) drain on demand.
- **In-place fluent modifiers:** `Ease`, `Loops`, `Delay`, `Relative`, `From`, `BySpeed`, `Snap`, `TimeScale`, `Tag`, `Group`, `Unscaled`, `Frame` and `Late` locate the pending record via `serial - first_serial` and patch it in place while it is still queued. Calling `.Frame()` or `.Late()` on a pending `Tween.Field` record promotes it from `JageTweenQueue` to `JageTweenStageQueue` as an opted-in entity-field frame write while preserving the handle's serial and returning the same `Tween` handle (`t == t.Frame()`), migrating any already-attached watcher to the stage queue so controls and callbacks on the original handle continue to work. Calling a fluent modifier after the queue has drained emits a `tween` Warning and leaves the handle unchanged. `Owner(IBehaviour)` binds a simulation or stage tween to a behaviour so `Behaviours.Detach` and `Behaviours.Release` kill it automatically.
- **Chunk systems (`IChunkSystem`):** calling any main-thread queue start (simulation or stage), `.Frame()`/`.Late()` promotion, or callback/await registration from an `IChunkSystem` worker is refused with one `tween` Error and returns an invalid handle. Command-scope overloads (`Tween.Move(ref SystemContext, ...)`, `Scale`, `Rotate`, `RotateEuler`, `Field<T>`, and `Tweens.*(Commands, ...)` for starts and controls) record via `CommandBuffer` (`tween_start_commands`, `tween_control_commands`, `tween_control_all_commands`) and produce identical world hashes on 1 and 8 workers.
- **Typed field references:** `FieldRef<T>` carries `(Type, Offset, Kind, Components)`. Both the engine component generator (`Jage.Components.g.cs`) and the C# source generator (`SchemaGenerator.cs`) emit `public static FieldRef<T> <field>Field` for every non-read-only, non-array tweenable field of a component. `Tween.Field<T>` validates `sizeof(T)` against `field.Kind` (refusing mismatches with one `tween` Error and an invalid handle) and packs values directly from `in T` with no boxing.
- **Standalone delayed calls and world time scale in world state:** `Tweens.Delay(seconds)` (and `tw::delay(world, seconds, spec)` in C++) stores its track in `TweenDelays` on the `TweenSettings` singleton entity, stepped by Predicted kernel `tween.delays` (-887); no extra entity is created per delay. World-wide tween time scale (`Tweens.SetTimeScale`/`TimeScale`, C++ `tw::set_world_time_scale`/`tw::world_time_scale`) lives in `TweenSettings::world_time_scale`. Both survive snapshot capture and restore and obey rollback resimulation (`Simulation::predict` does not advance delays early or refire callbacks).
- **Control, filters, queries and settings:** `Tween` provides `Pause`, `Resume`, `Rewind`, `Restart`, `Complete`, `Kill`, `Seek`, `SetTimeScale`, `IsValid`, `IsAlive`, `IsPlaying`, `Progress`, `LoopsDone` and `Phase` uniformly across simulation and stage handles. `Tweens` provides entity, tag (`*Tag`), group (`*Group`) and world-wide (`*All`) batch controls across both tiers, `KillTarget`, `KillAudioParameter`, `StepStage`, `FrameWrites`, `IsTweening`, `Flush`, world-wide `SetTimeScale`/`TimeScale`, `SetGroupTimeScale`/`GroupTimeScale`, `SetKeepSteps`/`KeepSteps`, `SetQueueCapacity`/`QueueCapacity`, `SetCallbackCapacity`/`CallbackCapacity` and `SampleEase`. Invalid control or filter enum values at the ABI boundary are refused with one `tween` Error.
- **Batched callbacks, managed setters, watched events and `JAGE0010`:** `OnStart`, `OnLoop`, `OnComplete`, `OnKill`, `OnRewind`, `OnUpdate`, `OnPause`, `OnResume` and `Tween.Value` setters share a per-world pooled `Watcher[]` struct array with intrusive hash chains (by `(entity, serial)` and by `entity`) and static generic `delegate*` trampolines, so `(TState state, Action<TState> fn)` and `(TState state, Action<TState, TValue> setter)` allocate zero managed bytes after warm-up. `Jage.Analyzers` reports warning `JAGE0010` whenever a capturing lambda or instance-method delegate is passed to any `Tween.On*` or `Tweens.Delay` callback anywhere in user code (manual 22). `tween.dispatch` (-879) delivers simulation events via `tw::take_events`, while `JageTweenStageQueue` consumes and delivers stage events (`Stage::take_events`) and batched managed setter values (`Stage::take_managed_values`, `JageTweenManagedFn`) once per drain, control or timing point (never duplicating events on subsequent controls and never dropping zero-duration or refused-start events). Both paths skip event delivery during `Simulation::predict` resimulation (`Simulation::predicting()`), guard against re-entrant dispatch or `StepStage` with one `Error`, remove watchers before terminal callbacks run (zero gap steps), and catch exceptions around every callback so one throwing callback never skips later callbacks. Destroyed entities are batched by `on_entity_destroyed` and resolved through the O(1) entity-to-watcher index with zero `entity_alive` calls per step.
- **`await`, `WaitLoops`, `WaitTime` and `CancellationToken`:** `await tween` (`TweenAwaiter`), `tween.WithCancellation(ct)`, `tween.WaitLoops(n, ct)` and `tween.WaitTime(seconds, ct)` attach a watcher and chain continuations in a pooled `AwaitNode[]` intrusive list (multiple awaits on one handle all resume; plain `await tween` outside a behaviour allocates 0 managed bytes after warm-up, while `WithCancellation` / `WaitLoops` / `WaitTime` with a cancellable `CancellationToken` allocates a `CancelBox` plus `CancellationTokenRegistration`, and behaviour awaits post a `Pending` continuation node through `Behaviours.AwaitRunner`). `tween_state` returns `0` (gone), `1` (running), `2` (paused), `3` (completed) or `4` (killed) using live tracks, kept tracks, live stage rows (for promoted field handles) and a 256-entry `recent_ends` ring, so awaiting an already-completed or zero-duration simulation or stage tween returns `TweenEnd.Completed`. Refused starts (such as an entity without `Transform`, a `NaN` duration/value, or an unreadable from-less presentation property) and entities destroyed before drain emit synthetic `EventKilled` on drain so awaiters resume with `TweenEnd.Killed` and never leak a watcher. Inside a behaviour's async method (`Behaviours.RunAsync`), continuations post through `Behaviours.AwaitRunner` (`AwaitPoint.Fixed`, same step), so detaching the behaviour drops the continuation and a throwing continuation stops the behaviour with `script: <type> threw and is stopped`. Cancelling a `CancellationToken` mid-tween throws `OperationCanceledException` carrying that token. When a world ends (`JAGE_CONTROL_WORLD_END` or `World.DestroyWorld`), `Tweens.ForgetWorld` drops its cached queue pointers, watchers and pending awaits without resuming them.

### C# measured

Apple M5 Pro (15 cores), `macos-clang` RelWithDebInfo, 2026-11-28, 1-minute load average 1.16, three rounds of `jage script test --assembly build/macos-clang/csharp/bin/RunnerFixture.dll --filter TweenCost` (n = 1,000) and `jage tween bench --load idle --steps 200 --rounds 3`. Per-tween callback and await costs are measured as `(step with N watched or awaited completing tweens - same step with N unwatched completing tweens) / N` across interleaved rounds:

| Measurement | Measured median (3-round range) | Plan bound | Status | Notes |
|---|---|---|---|---|
| Queue-write start (`Tween.Move(...).Ease(...)`) | 34.2 ns/start (31.3 to 34.5 ns) | at most 30 ns/start | not met | Direct write into pinned `JageTweenQueue`, 0 ABI crossings |
| Start + drain (`Tweens.Flush()`) | 200.1 ns/start (198.5 to 202.5 ns) | at most 90 ns/start (30 + 60 ns) | not met | Drain alone 167.9 ns/start (164.1 to 167.9 ns); re-starting existing tracks inside the keep window |
| Batched `OnComplete` delta (state + static delegate) | 49.2 ns/tween (49.0 to 55.5 ns) | at most 15 ns/tween | not met | Full step 81.2 ns/tween (79.3 to 82.7 ns) minus unwatched step 32.3 ns/tween (32.2 to 32.8 ns) |
| `await tween` completion delta (`async Task<TweenEnd>`) | 151.8 ns/tween (150.5 to 159.8 ns) | at most 70 ns/tween | not met | Full step 181.7 ns/tween (181.3 to 195.5 ns) minus unwatched step 32.3 ns/tween; includes CLR `Task<TweenEnd>` completion |
| Managed bytes over 10,000 sim starts/updates/completions/kills | 0 B | 0 B | met | `TenThousandStartsUpdatesCompletionsAndKillsAllocateZeroManagedBytes` |
| Managed bytes over 10,000 stage setter starts/updates/completions | 0 B | 0 B | met | `StageManagedSetterAllocatesZeroManagedBytesAfterWarmUp` |
| `jage tween bench --load idle` (step) | 21.33 ns/step (10.88 to 25.90 ns) | at most 100 ns/step | met | Difference of 1 and 9 attaches over 100,000 entities |
| `jage tween bench --load idle` (`Simulation::frame()`) | 13.46 ns/frame (13.17 to 13.50 ns) | at most 100 ns/frame | met | Presentation stage attached with nothing on stage |
| Empty 30 Hz `Simulation.Run` (`idle-sim`) | 3,625.7 ns/step (3,605.6 to 3,660.3 ns) | | | Whole simulation step in C# |

The phone columns were not measured.

## Tests and probes

- ctest: `tween.clock`, `tween.layout`, `tween.events`, `tween.eases`, `tween.lanes`, `tween.channels`, `tween.fields`, `tween.control`, `tween.errors`, `tween.lifetime`, `tween.determinism`, `tween.allocations`, `tween.stage` (world hash invariance, `Frame`/`Late` scaled/unscaled points, `kill_target`, domain-isolated `Filter::By::Entity`, immediate `From` start write, cross-world handle refusal, D2 counted and recorder-refused frame writes, server-profile Warning without `jage_tween_present`, zero native allocations after warm-up), `tween.origin` (roots with and without a `WorldPosition` across origin moves in `Flat` and `Geodetic` worlds, paused and endless tracks, a restore), `tween.present` (`PropertyBlock`, `RuntimeMaterial`, `audio::Engine` bus and parameter writers, unbind kill, same-property slot replacement even at a lower row index, and 60-frame world-hash invariance across all 6 non-field writers on 32 entities plus hash divergence when 1 `EntityField` frame row is added), `tween.world_determinism`, `sim.errors` (`should_run_skips_main_system_without_flushing_or_counting`), `scripting.compile_diagnostics` (`tests/analyzers/tween-callbacks`: `JAGE0010`), `scripting.await_frames_determinism` (`TweensDeterminism`: `IChunkSystem` command-scope starts hash identically on 1 and 8 workers), `scripting.test_runner` (`RunnerPassingTweens` and `RunnerPassingTweenStage`: 16 simulation tests plus 13 presentation-stage tests covering stage hash invariance, scaled/unscaled/Frame/Late points, behaviour-host `Frame` single-stepping with scale/pause/unscaled, zero-duration/loop/control/refused-`NaN` exact events, `AudioParameter` hash match and `KillAudioParameter`, from-less live reads and explicit-`from` overloads, `SetGroupTimeScale` forwarding, `Tween.Field(...).Frame()` same-handle promotion/control/callbacks and `Tweens.Kill(entity)`, `IChunkSystem` and cross-world stage refusals, re-entrant `StepStage` refusal, and 10,000 stage `Tween.Value` runs allocating 0 managed bytes), `player.abi_rows`, `tools.world_guard`. By-hand timing fixture: `TweenCost`.
- Probes (`jage test-scene --headless --subsystem tween`): `tween/eases-pinned`, `tween/lanes-land-exactly`, `tween/determinism-workers`, `tween/frame-writes-flagged`, `tween/stage-hash-invariant`.

## Sampling a key track

Use `jage/tween/track.hpp` to sample a field at a time without advancing a world. Each `TrackKey` gives the time in nanoseconds, its value and the interpolation to the next key. Supply a nonempty array in strictly increasing order, starting at or above zero. `assign` checks the field kind, times, lane values and interpolation settings, normalises rotations and owns the keys. A failed assignment leaves the old track intact.

```cpp
namespace tw = jage::tween;
tw::TrackKey keys[] = {{0, tw::value(0)}, {2'000'000'000, tw::value(800)}};
keys[0].ease = tw::Ease::OutCubic;
tw::KeyTrack light;
if (light.assign(jage::schema::Kind::F32, keys)) {
    const auto halfway = tw::sample(light, 1'000'000'000);
    // halfway.v[0] is 700.
}
```

Sampling clamps outside the keys. An unassigned track returns zero. A step holds the left key until the exact time of the right key. For Hermite interpolation set `hermite` on the left key, leave `ease` at Linear and give the outgoing and incoming slopes in units per second. A bool switches at half the eased share and a rotation follows the shortest arc. Neither takes Hermite slopes. Integers round and saturate on output. The keys use the kinds in the Fields table. The `tween.track` suite compares direct seeks with exact frame steps and checks the digest of all 31 eases.

## Sequence evaluation and project actions

`engine/sequencer` uses that sampler for its state tracks. To inspect what the executable and a trusted game register, run the following commands. Each prints a sorted JSON array. The MCP tool `cli.sequence` takes the same arguments as a single string in `args`.

```sh
jage sequence tracks
jage sequence actions
jage sequence actions --project MyGame
```

The project form loads the game's script units, including named modules and assemblies. Only use it with code you trust. An action lists its source, instant or span shape, clock tier, skip and preview rules and typed parameters. A null default means the caller must supply that argument. A signal takes a nonempty name and an optional text payload.

Declare an action in a translation unit linked into the executable. The last two flags allow delivery on skip and in editor preview, respectively.

```cpp
#include "jage/sequencer/evaluator.hpp"
namespace seq = jage::sequencer;
const seq::Parameter fields[] = {{"name", jage::schema::Kind::StringId, "door", "Cue name."}};
void cue(const seq::ActionCall& call, void*) {
    if (call.context.signal)
        call.context.signal(call.context.user, call.args.find("name")->as_string(), "open");
}
JAGE_SEQUENCE_ACTION("game.open", fields, seq::Shape::Instant, seq::Tier::Presentation, true, false, cue);
```

A module registers a whole group on the main thread with `add_action_source(name, declarations, dispatch, user)`. Managed units use `Source::Managed`. Register once per source and remove it with `remove_action_source(name)` before unloading the code. A duplicate refuses the whole group. Cached calls from the removed source stop dispatching. Prepare again to bind a replacement. Only native declarations can opt into editor preview. Use schema number and bool kinds for values, StringId for text, Enum with its list of choices, EntityRef for a binding name and AssetRef for a 16-digit hexadecimal id.

Register a track type with `JAGE_SEQUENCE_TRACK(name, description, evaluate)`. The callback receives the time interval, id, context and optional keys. `Evaluator::prepare` copies the keys, binds arguments and sorts the events. An unknown action produces one warning per name and drops its calls. Each evaluation samples states at the destination in track order. Play crosses events after the starting time up to and including the destination. Start at -1 to include zero. Seek fires only marked instants and reconciles span membership. Skip delivers the actions marked always in time order and exits active spans with the skipped flag. The context selects the tier and receives signal and state callbacks. Use `sequencer.registry` and `sequencer.catalog` to check this contract.
