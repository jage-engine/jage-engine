# 55 - Camera rigs: composition, obstruction, bounds, groups and state

## Game guide - Keep a player camera clear

A camera rig frames a target without changing the game world's transforms. Add a rig to a virtual camera, then choose its position, bounds and response to walls for each game state.

### Frame the player

1. Select the virtual camera in the editor and run **Add Camera Rig**.
2. Set its target to the player and choose `Shoulder` for a third-person view.
3. Add a wall avoidance modifier and a confining volume for enclosed areas.

```cpp
CameraRig rig;
rig.composer = CameraComposer::Shoulder;
rig.distance = 4;
rig.height = 2;
rig.look_height = 1.5f;
```

A virtual camera is an entity with `Transform` and `VirtualCamera` (chapter 54). Add `CameraRig` to frame a target from its presented pose. The screen `Camera` continues to supply layers, exposure and post processing. A rig changes only the rendered view. It never writes the target's or camera's world transform, so prediction and rollback hashes do not depend on presentation time.

For a third-person player, set `CameraRig.target` to the player's entity, `composer` to `Shoulder`, `distance` to 4, `height` to 2, `look_height` to 1.5 and `shoulder` to 0.5. `Follow` trails the target, `Orbit` uses a world yaw and `Fixed` keeps the authored position while aiming at the target.

`Shoulder` trails like `Follow` and moves the eye and the aim `shoulder` metres to the target's right together, so the view looks past the right shoulder with the target left of the frame's centre; a negative `shoulder` takes the left one.

`FirstPerson` places the eye at `eye_height` (scaled by the character's crouch stance) above the target and aims along `yaw` and `-pitch` with zero position damping lag, so moving platforms never pull the view behind the head.

`Hybrid` orbits around the same eye pivot when `distance > crossover_distance` and cuts in one frame to effective first-person view (`effective_composer` and `is_first_person`) when `distance <= crossover_distance` without rewriting `composer`. Use `CameraSample.first_person` to hide the player's own head or body mesh while inside the eye. Set `zoom_enabled` to adjust `distance` with `zoom_camera(rig, wheel_steps)`.

Wall deocclusion pulls the rendered eye forward without changing `distance` or triggering crossover. When `target` carries `FirstPerson` (chapter 35) and `follow_look` is true, `FirstPerson` and `Hybrid` rigs read `FirstPerson` state without writing ECS components. Pass `CameraContext.has_live_look`, `live_yaw` and `live_pitch` to render mouse look smoothly above the fixed simulation tick rate.

`TopDown` frames the target from an overhead azimuth and pitch (clamped to 15..89 degrees, default 55) at `distance`, reading `TopDown` camera fields when `follow_look` is true. `pick_top_down` (and `CameraApi.PickTopDown` in C#) raycasts viewport coordinates onto enabled `UseTarget` entities or hit surfaces, falling back to `ground_y` only when the ray hits nothing.

When `CameraDeoccluder` is present, first-person views sweep upward from the capsule interior to keep the eye below low overhangs. `guard_camera_blend` runs deocclusion only on active `CameraBlend` transitions where both virtual cameras frame the same target, leaving blends between distinct targets untouched.

On a third-person character (chapter 35) the rig aims at `look_height` times the share of the standing height its capsule has, so a crouch lowers the aim and a crossing keeps it standing. `yaw` and `pitch` are degrees.

The rig follows the presented target directly when `damping` is zero. A positive `damping` gives the number of seconds until half the framing error remains, applied to gameplay views per output camera.

Wall avoidance runs after the damping, so the eye still moves in front of a wall in the frame the wall appears, while the way back out is damped: with `damping` 0 the eye returns to full length in the frame a wall clears, with 0.15 a tenth of that return is left after half a second.

A third-person rig sets a damping for that reason; the same damping makes the eye trail a moving target by its speed times `damping` / ln 2, about 1 m at 5 m/s with 0.15.

Sequence shots sample without damping and can select any rig. Composition runs after dolly and look-at modifiers and before seeded noise.

Add `CameraDeoccluder` to sweep a sphere from the aim point toward the desired camera position against static colliders, and also against kinematic bodies (doors, lifts, carriers) when `kinematics` is set. `radius` is the camera's clearance, `skin` keeps the returned pose just before the hit and `layers` filters colliders. A wall between the player and camera moves the camera to the player's side.

Solid objects that hang below the character, a hat or a body made of cubes, are no wall to its camera, also when `target` is a point on the character.

When the aim point itself lies within `radius` of a collider (a low ceiling over a crouching player, a group's centre inside a pillar), the sweep starts from the highest clear point between the target's origin and the aim instead, and the sample counts as obstructed; a sample without a target, or whose target's origin touches a collider too, puts the eye at the aim. The physics scene must have been synchronised for the frame.

The companion `CameraState.clear_shot` makes state selection prefer a rig with an unobstructed view, with priority and then smaller entity id breaking ties. To rank them the brain samples every enabled virtual camera of an output in every frame, each with its sweeps, so a scene's camera cost is one rig sample (`jage camera-rig bench` below) per enabled virtual camera and output.

For a confined area, put `CameraBounds` on a volume entity and point `CameraConfiner.volume` at it. `min` and `max` are local box corners. The rig projects its world position into the volume, clamps it and transforms it back. The camera is clamped once before and once after wall avoidance. Volume rotation and scale follow its presented transform.

Add `CameraGroup` to keep its members in view. Each member has an entity, a bounding radius in metres and an `offset`; eight fit inline and a larger group grows the buffer. The rig computes their centre from presented poses, then moves along the view axis until every member fits in the vertical and horizontal field of view, accounting for the output aspect.

A member's origin is seldom its middle: a figure's origin lies between its feet. So a figure is framed from feet to head, as wide as the member's `radius` (or its capsule, where that is wider), and the group's centre takes the figure's middle.

The height is the `CharacterMotor`'s, the standing one, in metres of the world whatever the figure's scale. A figure that crouches or crosses an obstacle keeps its place in the picture, and the camera does not move with the shorter capsule. A figure without a `CharacterMotor` is a member like any other: give it an `offset`.

For anything else that should not be framed at its origin, set `offset`, the centre of the sphere in the member's own axes: it turns and scales with the member, while `radius` stays in metres. A member with an offset that is not zero is framed as that sphere alone, a figure too. A member with neither is framed as a sphere at its origin.

The drawn mesh's own bounds are not read: they arrive with the mesh in a later frame, and the picture would jump when they do.

`padding` reserves a fraction of each edge; `min_distance` and `max_distance` bound the result. A member destroyed between frames is ignored. The frame camera and each secondary screen camera supply their own aspect.

`CameraState.name` selects a gameplay mode such as `travel`, `combat` or `dialogue`. An empty name is a fallback. Set the current state from C++ with `sequencer::Stage::of(world).set_camera_state(schema::intern("combat"))`, or in C# with `Cameras.SetState(world, "combat")`. Empty state returns to fallback rigs.

`CameraBlend.duration` blends into a newly selected rig in seconds, starting from the gameplay camera when no rig was previously selected. Without a valid gameplay camera, the first zero-weight sample is inactive; the selected rig persists so the blend advances on later frames.

A sequence shot still wins while active; after it releases, the current gameplay state decides. To bind a rig to a secondary screen camera for split screen, set `CameraRig.output` to that screen `Camera` entity. An empty output drives the frame camera.

For an impact, add `CameraImpulse` to a virtual camera and call the `Stage` method `emit_camera_impulse(camera, translation, rotation, duration_ns, seed)` or `Cameras.Impulse(world, camera, translation, rotation, seconds, seed)`. Translation is in camera metres and rotation in degrees. The envelope decays over the duration. Sampling the same seed at the same integer presentation time gives the same view. An impulse changes neither the ECS world nor sequence document.

### Check the view

| Symptom | Setting to check |
|---|---|
| A wall hides the player | Add `CameraDeoccluder` and check its collision layers. |
| A room edge shows outside the level | Point `CameraConfiner` at a `CameraBounds` volume. |
| A party member leaves the view | Add the member to `CameraGroup` and check its radius. |
| A group shot cuts something off | Give that member an `offset` to its middle and a `radius` that holds it. |
| The wrong gameplay camera appears | Check `CameraState.name` and camera priority. |

For a character, put `CameraRig` and `CameraDeoccluder` on the virtual camera and point `target` at the capsule. Use Orbit for a player-controlled world heading. Use Follow for an offset relative to the body. Add `CameraFade` to nearby renderers that should dissolve as a wall pushes the view inward (chapter 15).

The optional `FreeCamera` object on `camera.rig` stores a detached world position and a yaw and pitch in degrees. Set `enabled` to fly independently of the character. Yaw zero faces +Z, positive pitch looks up and the confiner still applies. Clear `enabled` to resume following the target. The game template selects the `Follow` state on the first movement, stance or camera input. The V key switches modes and Q and E move down and up.

In the editor, select a camera entity and run **Add Camera Rig**. The `camera.rig` action adds `Transform`, `VirtualCamera`, `CameraRig` and the modifier objects you supply as one undoable edit. Its CLI twin is `jage edit camera.rig` and its MCP twin is `camera.rig`. The ordinary component inspector edits all fields from the registered schemas.

Selecting a rig in Scene view draws lines to its target and group members and shows its confining box. The `character/camera` headless scene probe checks a composed view without a window.

## Engine reference

`engine/character` owns the camera rig schema and `character::sample_camera` evaluator. It is a client profile library; the server has no camera presentation stage. The sequencer's `Brain` samples it after dolly/look-at, resolves state and clear-shot selection, then applies blend and impulse. The renderer asks for a view per output camera. Rendering a secondary camera temporarily replaces and restores the frame override so its own state and aspect cannot affect the main frame. Neither the composer nor the selector writes an ECS component during evaluation.

`camera.rig` is the CPU profiler zone for one evaluator call. `jage camera-rig bench --samples 10000 --json` measures one authored rig with group and bounds, first in the open and then with a wall sweep.

`jage camera-rig top-down --json` and `character/top-down-camera` run the playable overhead picking and click-to-move fixture. `jage camera-rig first-person --json` runs the playable native first-person hybrid fixture (wall-safe follow-to-first-person crossover, moving-platform carry, clear, locked and blocked target interaction) and reports median microseconds per tick. `character/first-person-camera` runs the same fixture as a headless test-scene probe. The output gives median microseconds per sample. The `character.camera` and `sequencer.camera` suites pin wall avoidance, rotated bounds, group projection, state choice, seeded impacts, split-screen isolation and the unchanged world hash. `renderer.camera_rig` pins Metal RGBA frames for wall avoidance, confinement and group composition; the geometry suites run on every supported backend. `jage camera-rig kits [--kit all|third-person|first-person|top-down] [--json]` runs the unified starter-kit test scene (`character/kit-third-person`, `character/kit-first-person`, `character/kit-top-down`, suite `character.starter_kits`).
