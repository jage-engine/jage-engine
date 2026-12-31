# 54 - Sequencer

## Game guide - Check a cutscene before playback

Keep camera shots, lighting changes and timed signals together in one sequence. Use the validator to catch mistakes such as a misspelled binding or a missing clip before you start the game.

### Write a shot

1. Save this file as `assets/opening.sequence.json` in your project.
2. Run `jage assets scan .` at the project root and commit both the sequence and its entry in `assets.manifest.json`.

```json
{
  "format": "jage-sequence",
  "version": 1,
  "duration_ns": 4000000000,
  "frame_rate": 30,
  "clock": "presentation",
  "bindings": [{"name": "ramp", "kind": "scene"}],
  "tracks": [
    {"id": 1, "type": "camera", "clips": [
      {"camera": "ramp", "start_ns": 0, "end_ns": 4000000000}
    ]},
    {"id": 2, "type": "action", "clips": [
      {"start_ns": 3000000000, "action": "signal", "args": {"name": "lift"}, "on_skip": "always"}
    ]}
  ]
}
```

The shot lasts four seconds. The `lift` signal falls one second before the end. The binding names a scene camera so the same shot can use a different camera in each scene.

### Find and fix a problem

```sh
jage sequence info assets/opening.sequence.json --json
jage sequence validate .
jage sequence migrate . --dry-run
jage sequence migrate .
```

| Result | What to check |
|---|---|
| A track is missing from the count | Read its issue and repair the named track in the file. |
| A clip names a missing asset | Check the 16-digit id in the asset manifest and restore the source. |
| The version is newer | Open the file with the engine version that wrote it. |

The dry run lists files whose bytes would change. Migration checks the whole selection before writing. Review the diff before committing it.

## Engine reference

`engine/sequencer` provides `jage::sequencer` in every profile. Include `jage/sequencer/document.hpp`. A `SequenceRef` is a schema asset reference tagged `sequence`. The ordinary document importer and the build's document packs carry the source. `load_asset` resolves the id through the asset database and reads the checked source from the project or the mounted content (chapters 10 and 28).

### File contract

The first members are `format` and `version`. Other members sort by name. Track ids are distinct positive integers. Tracks sort by id, clips and cues by `start_ns`, markers and keys by `t`. Ties keep their input order. Binding order is significant. The compact JSON writer preserves signed integer nanoseconds and emits the shortest numbers that read back equal. The file contains neither build times nor asset paths.

The required fields are the format, version, nonnegative `duration_ns`, positive integer `frame_rate` and `tracks`. `clock` is `presentation` or `simulation`. The `time` choices are `scaled`, `unscaled` and `audio`. The optional `letterbox` takes an aspect and fade times. The `camera` block takes blend times, an ease and the listener. The optional `markers` array holds a name and a time per marker.

A binding has a unique name and a kind. A `scene` binding refers to a director entry, a `runtime` binding to an entity supplied by the game and a `spawn` binding to a `prefab` asset id. A track's `target` is a binding name. A nested `sequence` clip takes a sequence id and a map from child binding names to parent binding names. At most eight documents, including the root, can appear on one path. Cycles are errors.

A key has `t` and `v` (a number, a boolean or one to four numeric lanes), optional slopes `in_slope` and `out_slope`, a `step` flag or an ease from chapter 43. Times in a key array must be distinct and inside the duration. A property track names a component field such as `Light.intensity`. Clip intervals start at `start_ns` and end at `end_ns` when present. Camera shots require an end and a camera binding. Animation clips name their clip asset. A subtitle cue has a term and an end. An action clip has an action name and a parameter object named `args`.

### Loading and migration

`load_document` reads up to 16 MiB per file, 64 MiB with nested sources per load. Pass a resolver to check references. Outside a project the CLI checks id syntax alone. The result retains every track in `Document::root`, even when `Document::issues` explains why a track cannot play. Iterate the indices in `Document::tracks` for usable tracks. A bad header fails the load without replacing the open document. `write_document` emits the current format.

The CLI and MCP tool `cli.sequence` accept `info <file> [--json]`, `validate <project|file>` and `migrate <project|file> [--dry-run]`. Validation and migration return 3 on issues and 2 for usage errors. A project walk starts at `assets/`. Migration runs the version ladder from the file's version, compares canonical bytes and commits changed files through one file transaction with the hash of each input (chapter 14). Version 1 is the first format.

A property track with `path_version` passes the keyed field and its values through the component's registered schema steps. A step must yield one consistent field name for the track; what the steps write into a component that names nothing, the older default of another field, is no part of the key. An action clip with `args_type` migrates its `args` object from its schema stamp `$v` (default 1). A missing or ambiguous step leaves the original track in the document and records an issue. The MCP reply carries the CLI result in `output` and the status in `exit_code`.

`sequencer.document`, `sequencer.commands`, `build.mount`, `fuzz.sequence_document` and the `sequencer/document` probe exercise the reader, writer, project walk, recovery and mounted lookup.

### Play a sequence

Add a `SequenceDirector` to an active scene entity. Set `sequence` to the asset id, add a `SequenceBinding` for each scene name and select `play_on_start`. The table stores entity references in the same form as other scene components. The director starts once when it first presents. Removing the director stops its play. A director uses `Presentation`, `Once` and rate 1 by default.

For a runtime binding, supply the actor when starting the sequence.

```cpp
#include "jage/sequencer/player.hpp"

namespace seq = jage::sequencer;

seq::Handle start_opening(jage::ecs::World& world, seq::SequenceRef opening, jage::ecs::Entity ship) {
    seq::Settings settings;
    settings.bindings.push_back({"ship", ship});
    return seq::Stage::of(world).play(opening, std::move(settings));
}
```

A handle belongs to the stage of one world. Use `play(director)` for a director or `play(document, settings)` for a checked in-memory document. Supply callbacks in `settings.signal` and `settings.finished`. An unresolved binding emits one warning and its tracks do no work. A spawn binding owns a local prefab instance from preparation through stop. A visible clip reveals it. Ghost prefabs cannot supply a spawn binding.

For a registered project prefab named `landing`, put `{"prefab":"landing"}` in `assets/landing.prefab` and scan the assets. Use its 16-digit manifest id in a spawn binding or activation clip. The manifest keeps that id when the asset moves. Validation and playback both check the name and document kind. For the bound project they use the same opened project as the prefab template (chapter 22, "Prefab references"). A check outside that project opens the project that owns the asset. A missing prefab produces an issue naming the asset path.

| Operation | Effect |
|---|---|
| `pause(handle, true)`, `pause(handle, false)` | Freeze or resume the clock. The pose remains visible. |
| `rate(handle, speed)` | Change signed speed. A negative rate goes towards zero. |
| `seek(handle, ns)` | Clamp to the document range and sample the new time. Only instant actions marked `on_seek: fire` fire on a forward seek. |
| `skip(handle)` | Apply the end state and fire the remaining `on_skip: always` actions in chronological order. The result is `Skipped`. |
| `stop(handle)` | Release held tracks, remove owned instances and invalidate the handle. An unfinished play reports `Stopped`. |
| `time(handle)`, `duration(handle)`, `state(handle)` | Read integer nanoseconds and the current state. |
| `binding(handle, name, scope)` | The live entity a binding name resolves to in the play's document (scope 0) or a nested scope, else an invalid entity. |

In Presentation, tween points 0 and 100 run first. `sequencer.sample` advances the clock and submits clip weights at 490. `animation.pose` evaluates them at 500. `sequencer.present` composes the result at 600. `scaled` follows simulation speed and pause. `unscaled` takes the frame interval directly. `Loop` crosses time zero each lap, `Hold` keeps the final frame and `Once` applies each track's end policy. An ordinary end reports `Finished` once. The next frame drops a finished play that holds nothing (no held track, pose, shot or UI value and no camera blend out of it), so its handle then reads `Invalid` and many one-shot plays leave no entries behind. A zero-length `Loop` stops after one lap per frame. Frame writes check the recorder, connections, prediction and ghost ancestors once per track and frame, again only when the target's components or one of those inputs changed.

### State tracks and events

- A `transform` samples local `position`, `rotation` (quaternion) and `scale` keys. Omitted channels keep their scene values. A `path` names a spline binding with `distance` keys in metres and `orient` set to `none`, `tangent` or `frame`. The composer carries the presented world through the subtree, including posed children. These matrices never enter the scene components. The `position` keys and the spline of a root are authored coordinates: under an origin that moved (chapter 18, "The authored frame") the root stands where the origin of now has that place.
- A `property` samples `keys` for a field `path` such as `Light.color.g`. It keeps its final value unless `after` is `restore`, which puts back the value from before the first write.
- An `activation` clip includes its start and excludes its end. Mode `visible` controls the subtree in the presentation table. Mode `enabled` writes the entity bit. Mode `spawn` creates the named prefab under the target on a forward crossing and destroys it at the end. Seeking across the start does not create an instance.
- `after: hold` retains a presented override until stop. The usual transform and visibility policy is `release`.
- A nested `sequence` clip maps child names to parent names. Its times are relative to its start, plus its `offset_ns` into the child (zero by default), on both clocks. The action evaluator orders its events with the parent's by absolute time. `signal` takes a `name` and optional text `payload`. A span entered by seeking receives enter and update at its local time. Skipping exits a running span with the skipped flag.

A property or enabled write increments `tween::Stage::frame_writes()`. The stage tests permission at binding and on each write, including restore. In a client world it allows local visual fields only. The pose components of chapter 32 count as such, so a cutscene can fade an IK chain or a look-at there too. Inputs and components read or written by a Predicted system stay under simulation control. It refuses a recorder, a ghost or its descendants and an explicit network command target. A refused write emits one error per track with the track and entity ids and the field path. Input components and world transforms cannot serve as property paths. Tween's own networking rule remains in chapter 43.

The presentation library `jage_sequencer_present` is absent from the server. In the profiler inspect `sequencer.present`, `sequencer-playing`, `sequencer-tracks` and `sequencer-frame-writes`. The tests are `sequencer.player` and the headless probe `sequencer/play`.

### Virtual cameras

Add a `VirtualCamera` and a `Transform` to an entity in the client world. A screen `Camera` supplies the renderer's settings. Outside a shot the highest priority enabled virtual camera wins, with the smaller entity id breaking a tie. A change of the winner cuts, unless the newly selected camera carries a `CameraBlend` (chapter 55), which blends into it over its `duration`. A shot can select a lower priority camera. The gameplay camera keeps moving while the virtual camera is live.

| Component | Controls |
|---|---|
| `VirtualCamera` | `priority`, vertical `fov` in degrees, `near_plane`, `far_plane`, `focus_distance` in metres, `roll` in degrees. A focus distance of zero leaves the focus to the volume's depth of field. |
| `CameraDolly` | The `spline` entity, `distance` in metres, `orient` and an `offset` in the transported frame. None keeps the original rotation, Tangent looks along the path and Frame follows the path's up direction too. |
| `CameraLookAt` | A `target` entity or world `point`, a world `offset` and an `up` direction. Aim follows the target's presented pose. |
| `CameraNoise` | `position_amplitude` in metres and `rotation_amplitude` in degrees with their per-axis frequencies in samples per second. The seed and sample time determine the displacement. |

The order is dolly, aim, lens keys, rig and noise. Camera rigs are described in chapter 55. A camera clip names a camera binding and takes local keys for `fov`, `focus_distance` and `roll`. Adjacent clips cut. Overlap blends the two poses and lenses for the length of the overlap, with the incoming clip's ease. In this example the first shot lasts three seconds and the two shots overlap for half a second.

A blend of two cameras moves the focus evenly to the eye: over 1 / focus, since the blur grows with the difference of the reciprocal distances (chapter 15, "Depth of field"). A camera without a focus of its own counts with the volume's, so a blend from such a camera to one focused at 4 m, in a volume focused at 10 m, starts at 10 m and is at 5.71 m half way. A blend of two such cameras leaves the volume's focus as it is. `blend_in_ns`, `blend_out_ns`, `skip_blend_ns`, overlapping shots and `CameraBlend` all blend this way.

The `focus_distance` keys of a shot follow their curve in metres from one distance to the next. A key of 0 hands the focus to the volume: from or to such a key the lane blends with the volume's focus by the key's ease, as two cameras do, and slopes have no part in it.

```json
{
  "id": 2, "type": "camera",
  "clips": [
    {"camera": "ramp", "start_ns": 0, "end_ns": 3000000000},
    {"camera": "cockpit", "start_ns": 2500000000, "end_ns": 4000000000,
     "ease": "InOutSine", "fov": [{"t": 0, "v": 55}, {"t": 1000000000, "v": 42}]}
  ]
}
```

Set `camera.blend_in_ns`, `camera.blend_out_ns` and `camera.ease` on the sequence to ease from and back to the current gameplay camera. A skip cuts back by default. A positive `camera.skip_blend_ns` blends back from the shot at the skipped time. The `letterbox` object accepts `aspect`, `fade_in_ns` and `fade_out_ns`. A target taller than the chosen aspect gains black bars above and below the scene. The screen panels draw over the full target.

Set `camera.listener` to `camera` to hear through the shot in the player and in editor Play mode. Its position and rotation, including roll, drive the active audio listener for that frame. On release the listener returns to its current scene pose. The scene listener keeps its volume (chapter 30).

The frame camera's layers, post processing and exposure remain in force. A cut resets temporal history. The render view reaches the VFX camera inputs and the player uses its position for the animation distance budget. See chapter 15 for frame extraction and chapter 26 for the player's scene pass. `sequencer.camera` and the headless probe `sequencer/camera` exercise camera selection and sampling.

### Pose a character

Bind an `animation` track to an Animator or a model root with named bone entities. Each clip starts at its `offset_ns` into the source clip, zero by default. Overlap two clips to cross-fade, with the ease on the incoming clip. An omitted `end_ns` means the end of the sequence. Use `after: hold` for a final pose that remains until stop.

```json
{
  "id": 3,
  "type": "animation",
  "target": "actor",
  "clips": [
    {"start_ns": 0, "end_ns": 1500000000, "clip": "000000000000001f", "root_motion": "presented"},
    {"start_ns": 1000000000, "end_ns": 3000000000, "clip": "0000000000000020", "mirror": true, "ease": "InOutSine"}
  ]
}
```

`mirror` reflects the pose across the model's x = 0 plane and swaps the left and right bones the Animator's avatar pairs (each `Left` slot with its `Right` slot, chapter 32); the difference of a pair's rest frames is applied, so a rest pose mirrors to itself. A bone without a partner under a swapped parent keeps its own local pose. A rig without an avatar that pairs sides plays the clip unmirrored with one Warning, and `sequence.validate` reports a mirrored clip on a director binding whose entity lacks such an avatar.

With `root_motion: presented` the actor's shown root travels. The default `off` samples the bones in place under the original root. A presentation track refuses `world`. Chapter 32 describes the pose override. A seek or stop followed by a read of the presented world also works on an unticked scene. The `sequencer.player` test compares that path with the same time reached by playing.

### Scrub the scene in the editor

Use `sequence.preview` in one editor session. These calls share a playhead. A new `jage edit` process has its own session.

| Operation | Arguments | Effect |
|---|---|---|
| `open` | `path` under assets or `director` as a scene local id, optional `bindings` and `time_ns` | Prepare the sequence and pause. A running director in Play Mode keeps its playhead unless a time was supplied. |
| `seek` | `time_ns` | Sample an absolute time in nanoseconds, clamped to the duration. |
| `step` | `frames` (signed, default 1) | Move from the current frame to the chosen frame boundary and pause. Each boundary uses the same integer clock as the fixed step. |
| `play`, `pause` | optional signed `rate` | Resume or freeze the playhead. An Edit Mode preview passes every wait, since no scene flow, residency or game code runs there to satisfy one. |
| `release` | `name` | Release the custom wait of that name, as `Stage::release` does for game code. |
| `skip` | | Apply the end state and fire the remaining `on_skip: always` actions, as `Stage::skip` does; the preview then stands finished at its duration. In Edit Mode a skip runs the actions a scrub to the end runs, those marked safe for preview. |
| `stop` | | Discard the preview. A preview of a running director in Play Mode returns that play to the state and rate it had at `open`; any other preview stops its handle. |

The clips a sequence names are read beside the editor's frames, and a clip whose contacts are solved can take minutes the first time (chapter 32). Until they are there `sequence.status` says `ready: false`, a picture of the view waits, and the preview keeps the last time asked for and shows it then. An editor without a window waits for them in `open`.

For a runtime binding, send an object that maps the binding name to the local id from the scene. The director supplies its own scene bindings. For example, these arguments open a sequence at half a second.

```json
{"op":"open","path":"shots/ramp.sequence.json","time_ns":500000000}
```

In Edit Mode the mirror binds an actor's clips to scene joints by name. In a window the preview can start with the Scene tab in front. The mirror supplies its screen documents and the Game View prepares its renderer beside the frames when a binding needs a mesh or material. Even with the Game tab hidden, the editor takes the finished assets into the renderer. A seek during loading replaces the requested time. The first sample shows that time, including the subtitle. In Play Mode a seek also lays the documents out, so an element shows the new time without another game frame.

`sequence.status` reports the mode, handle, state, whether it is ready, time, duration, frame rate, markers, actions (including signals) and document issues. Without a preview the state is `closed`. In Edit Mode the mirror receives the property writes. Only native actions explicitly marked safe for preview may run. Stop rebuilds the mirror from the current scene. In Play Mode the same operations drive the game world's stage, including its normal action dispatch. Chapter 14 describes the redraw rule.

### Run a gameplay sequence on the fixed clock

Set `clock` to `simulation` in the sequence and `SequenceDirector.clock` to `Simulation` in the scene. Bind the scene entities on the director. Set `play_on_start` to start at the first enabled step, or add `SequencePlayer` to that director to start from code. The player holds elapsed nanoseconds, a fractional remainder, the loop count, pause and completion flags and the original values of fields that restore. These values travel with the world in a snapshot. Rates, including negative rates, come from the director.

`sequencer.step` runs in Simulation at order -500. It visits directors in entity id order. A prediction correction repeats Predicted only. It never advances a simulation director or delivers its signals twice. Transform keys and spline tracks write the local transform on the step. An animation clip with `root_motion: world` applies the root delta over just the interval crossed by that step, including in reverse. The pose then leaves that way out, so the body is drawn where the figure stands (`player.a_take_that_moves_its_figure_in_the_world_draws_the_body_there_once`); what the take keeps in its pose moves the body alone (chapter 32, "Clips"). A target with a `WorldPosition` is moved in both (`sequencer.determinism`, `a_track_places_a_root_by_the_worlds_coordinates_under_a_moved_origin`). Enable changes and spawn requests go through the step's command buffer. `sequencer.spawn` at -499 resolves each request into a prefab subtree and releases it on exit.

The presentation system samples the camera shots, letterbox, poses, subtitles and visibility at the completed step plus the frame fraction, and holds input and HUD documents as a presentation play does. It dispatches presentation actions at the visual playhead. The fixed step emits `SequenceSignal` and `SequenceAction` with the director and step number. `signals(world)` and `simulation_actions(world)` hold the rows of every step of the current frame in step order, so a frame that runs several steps loses none; the first step of the next frame clears them. Steps driven outside a frame keep the rows of one step. Neither list is an input to the next tick. C# reads the same rows with `Sequences.SimulationSignal(world, index, out SequenceSignal signal)` and `Sequences.SimulationAction(world, index, out SequenceAction action)`, which return false past the end of the list.

A simulation track binds by name when the sequence is compiled and checks its component on each step, so a target that gains or loses the component later plays the same way in a run restored mid-sequence. The player keeps each restored original under its track id and target. `sequencer.spawn` resolves its requests in entity id order. A sequence whose `clock` is not `simulation` names both clocks in its warning.

The native API is in `jage/sequencer/simulation.hpp`. A world reads its simulation documents from the assets a host bound with `scripting::bindings::bind_assets` (the player, `jage serve`, the editor's Game View and `jage script test --project` all bind them), so a build without the presentation library needs no game host code for them. A host that binds no assets can call `bind_sequences(world, database)`, or register documents and prefab templates with `register_sequence` and `register_prefab` before stepping. Prefab templates of a spawn track resolve through the presentation library, so a build without it registers them. Install the same sources when restoring into another world. A sequence with a missing source reports its asset id. The test `sequencer.determinism` `a_director_reads_its_document_from_the_bound_project_without_the_presentation_library` links the services library and not the presentation library.

Run the same moving platforms, activation windows and typed signals on a server and on a client with this command. Chapter 17 describes the snapshot and replay checks.

```sh
jage sim --scenario sequence-mix --seed 7 --hz 30 --entities 24 step 97 hash
```
## Authoring with the editor commands

### Time a subtitle

Run these commands in the project folder. Use a localisation term from your game. Every path below is relative to the project's `assets` directory.

```sh
jage edit sequence.new --project . path=shots/ramp.sequence.json duration_ns=4000000000 frame_rate=30
jage edit sequence.track.add --project . path=shots/ramp.sequence.json 'value={"type":"subtitle","id":1}'
jage edit sequence.clip.add --project . path=shots/ramp.sequence.json track=1 'value={"start_ns":0,"end_ns":3000000000,"term":"prologue/w12"}'
jage edit sequence.validate --project . path=shots/ramp.sequence.json
jage edit sequence.get --project . path=shots/ramp.sequence.json
```

The same command names and parameters work in MCP. Use numbers for nanoseconds. Pass objects and arrays directly in MCP and as quoted JSON in the shell. Read the result of `sequence.get` after an insert or a change of time to see the new clip indices.

### Edit a document

Every command takes `path`. Use a project file ending in `.sequence.json`. Package assets and paths outside the project are refused. For additions, `value` holds the new object. For changes, `value` holds the fields to patch and a null removes a field. Each edit checks the resulting document, referenced assets and nested sequences before committing the file. It refuses an edit that adds an issue the document did not have, so a document with a missing asset still takes unrelated edits.

| Command under `sequence.` | Parameters and effect |
|---|---|
| `new` | `duration_ns` defaults to 0 and `frame_rate` to 30. Creates a file with no tracks. Refuses an existing file. |
| `get`, `validate` | Read issues and the availability of undo and redo. Get includes the document. Validate fails on issues. Both add a mirrored animation clip on a director binding whose entity has no avatar that pairs sides. |
| `set` | Patch root fields in `value`. Format and version are fixed. |
| `binding.add`, `binding.set`, `binding.remove` | Add a declaration or use `name` to change or remove one. A track must still resolve its target. |
| `track.add`, `track.set`, `track.remove` | Add returns the new id. An omitted id takes the next one after the highest. Use `track` to patch or remove an existing id. |
| `track.move` | Move `track` to a zero-based display `index`. Each track stores its display position in `order`. File order stays by id. |
| `clip.add`, `clip.set`, `clip.remove` | Edit `track`. Use zero-based `index` to patch or remove. A subtitle track edits cues. |
| `clip.split` | Split clip `index` on `track` at `t` strictly inside its interval. The second animation, audio or nested clip advances its source offset by the elapsed time. |
| `key.set`, `key.remove`, `keys.set` | Edit `track`. Supply a key in `value`, a time `t` to remove, or a `keys` array to insert or replace distinct times together. Other times stay as they were. `keys.set` also takes `remove`, times deleted before the keys are written, and `lanes`, more objects with `track`, `lane`, `clip`, `keys` and `remove` that change in the same undo step. |
| `marker.add`, `marker.remove` | Add a marker with `name` and `t` or remove one by zero-based `index`. |
| `undo`, `redo` | Turn one matching edit in the current session. A different file, another scene edit or an external change stops the operation. |
| `view` | Read or set the visible range of the Sequencer panel. `path` defaults to the panel's sequence. Set `start_ns` and `span_ns` (0 shows the whole sequence), `zoom` by a factor around `at_ns` (default the middle), `scroll` by a number of views or `fit`. The range stays inside the duration. The result names `start_ns`, `span_ns` and `duration_ns`. It changes no file and takes no history step. |

The default key array is `keys`. Set `lane` to `position`, `rotation`, `scale`, `distance`, `fov`, `focus_distance` or `roll` to edit that array. Supply the zero-based `clip` for lens keys on a shot.

File edits use the editor's file transactions (chapter 14). Creation can be undone through Edit > Undo. Keep one MCP or editor session open for undo across commands. A single `jage edit` process saves its work and exits. A recorded command log runs in a single session with `jage edit replay`.

### Bind a scene and take a shot

Open the scene in the editor or pass `--scene` to `jage edit`. Use the local ids returned by `entity.create` or `scene.tree`.

- `sequence.director.bind` takes the director entity in `director`, the declared scene binding in `name` and the target entity in `id`. It stores the sequence asset and the target's stable reference on the director in one scene step.
- Deleting a bound object empties its row on the director and leaves the sequence file as it is, for its other directors. The delete names the file, the binding and the tracks that lost their object (chapter 14, "Names in other files"): bind another object, or remove the tracks.
- `sequence.key.capture` reads the property named by `track` from entity `id` and sets a key at `t`. A path such as `Transform.position.x` reads one lane.
- `sequence.shot.from_view` takes `director`, a fresh binding `name`, a camera track id in `track`, the playhead `t` and `end_ns`. It creates a virtual camera at the Scene view pose and field of view, adds the binding and inserts the shot, creating the track if needed. One undo turns the whole edit. The command log records the pose, lens and assigned ids for replay.

For `sequence.binding.add` with `kind` set to `spawn`, pass the 16-digit asset id
of a `.prefab` document as `prefab`. The editor checks the referenced name against
the project's registered prefabs before writing. A missing prefab or a scene name
leaves the sequence file and its history unchanged. Use `sequence.validate` to
check the link again after a project edit.

## Time sound to a shot

Add an `audio` track. A track with a `target` follows that binding in the presented world. Without a target, a sound plays in 2D. Use the asset ids from your project manifest.

```json
{
  "id": 8, "type": "audio", "bus": "voice",
  "clips": [
    {"start_ns": 250000000, "sound": "f83f91230e5700d2", "master": true},
    {"start_ns": 2000000000, "group": "b9c9ae40d38d1001"}
  ],
  "keys": [{"t": 0, "v": 0}, {"t": 250000000, "v": 1}]
}
```

The first sound starts a quarter of a second into the sequence. The bus gain reaches one at the same time. A clip names exactly one source.

| Member | Source |
|---|---|
| `sound` or `clip` | Audio asset id. `volume` scales the sound. |
| `group` | Sound group document id. The group chooses its variation and bus. |
| `music` | Music document id. `fade_ns` sets the crossfade time. |
| `snapshot` | Mixer document id. `name` selects its snapshot and `fade_ns` controls the transition. |

Use `offset_ns` to start inside a sound and `end_ns` to bound its interval. The mixer schedules a crossed start with a sample delay. A seek moves a voice to its new offset or starts the sound that covers the cursor. A seek back before a music or snapshot cue returns to the music and snapshot that were current at the track's first cue of that kind. Skipping silences the track's voices and applies the last music and snapshot cues directly. The track restores a keyed bus to the volume it had at the track's first write when released.

In the editor window, press **Play** in the Sequencer to hear the preview as it moves forward. The output opens beside the frames. Scrubbing, stepping, pausing and still captures are silent. Sound playback leaves the preview's restrictions on actions and waits in force.

Set the document's `time` to `audio` and mark one sound or group clip with `master: true` to follow its mixer cursor. The frame clock advances before and after the master, while its voice is virtual and on the null and offline devices. A track without a master corrects a voice more than one frame at 30 Hz outside the frame's span, from the previous playhead to the current one, so a long frame does not seek; a real device seeks it to the current playhead, the pulled null and offline devices, which render the frame after it is evaluated, to the previous one. The offline device uses the same sample schedule at fixed frame rates (chapter 30).

`sequencer.audio` checks the captured first sample, seek and drift, groups, bus keys, the clock, skip, silent sampling and the presentation player's use of project assets. `editor.sequence_window` checks the playing and paused output on the offline device.

Before starting a track, check `AudioTrack::pending()`. In a source project the clip worker can still be deriving a sound, a group variation or a music stem. Poll on the frame thread. The track ends such a sound at its length once the clip is there. Only the test waits for the worker.

## C# playback

Use a checked project asset and pass the runtime bindings by name. When the game omits
the world, playback uses `Player.Presented`, including on a host. A missing asset or
world gives an invalid handle. For a scene director use `Directors.Play(world, entity)`
with the generated `Jage.Components.SequenceDirector` on that entity.

The handle API plays on the presentation clock. Passing
`SequenceClock.Simulation` to it returns an invalid handle. Fixed-step sequences
run on scene directors with their clock set to Simulation.

```csharp
var opening = Assets.FindPath("opening.sequence.json");
var play = Sequences.Play(opening, new SequencePlaySettings {
    World = world, Bindings = new Dictionary<string, Entity> { ["ship"] = ship },
    StartTime = 0, Rate = 1, Wrap = SequenceWrap.Once, Saves = saves
});
using var skip = Sequences.BindSkip(play, skipAction, 0.6f);
SequenceResult result = await play;
play.Stop();
```

`Time`, `Duration` and `Seek` use seconds. `play.Resolve("ship")` returns the entity a binding name of the play's sequence names, or `Entity.Null`. Use `Pause`, `Resume` and the signed
`Rate` to control a run. Check `State` and `IsReady` before advancing a handle.
`Sequences.Signal` receives the name, text payload and handle. The optional save guard
opens before the first action and closes before `Sequences.Finished` reports the
handle and its result. Awaiting the handle gives the same `Finished`, `Skipped` or
`Stopped` result. `Stop` releases a held pose without sending a second notification.

Read `skip.Progress` for a hold indicator. Releasing the button resets progress.
`Sequences.BindSkip(action, seconds)` selects the most recent unfinished play of the
calling unit. A binding leaves on completion or disposal. In a frame test,
`yield return Jage.Testing.SequenceFrames.Advance(play, 12)` advances only this
handle by twelve frames at the test frequency, carrying fractional nanoseconds.

### Actions from game code

```csharp
[SequenceAction("ship.board", Always = true)]
internal static void Board(SequenceActionContext context, SequenceBindingName target, int seats = 1)
{
    Crew.Board(context.World, context.Resolve(target), seats);
}
```

The generated registry uses the parameter names. Numbers, bools, strings, enum
member names, binding names and sixteen-digit hexadecimal asset ids map to the
corresponding C# primitives, enum, `SequenceBindingName` and `AssetRef`. Omitting
a parameter with a declared default uses that value. `Span = true` declares a span,
which runs Enter, Update and Exit over its clip; otherwise the action fires once.
An optional first parameter of type `SequenceActionContext` receives the phase, local
nanoseconds, skip flag, world, play handle and director, and `Resolve` turns a binding
name of the clip's own sequence, nested ones included, into its entity. The generator
emits the calls directly, including for NativeAOT. A clip's arguments are converted
once when it fires or enters; a span reuses that call every frame until its exit, so
an active span allocates nothing per frame. After a script reload a running play,
including one started from C++, calls the reloaded method.

A C++ action reads the same through `ActionCall`: `world`, `handle`, `director` and
`binding(name)`. A clip of a declared action whose interval or arguments do not fit
its declaration costs one warning when the play is prepared and is skipped, the rest
of the sequence plays, and `sequence validate` reports it as an issue. A span that
starts exactly at the end of a nested sequence's window is left out of that path.

## Animate a document and show subtitles

Bind a scene `UiDocument` as `hud`. Address a named element in that document. This pair of tracks slides a label over half a second and shows a line for one second.

```json
[
  {"id": 1, "type": "ui", "target": "hud", "element": "title", "property": "translate",
   "keys": [{"t": 0, "v": [0,80]}, {"t": 500000000, "v": [0,0]}]},
  {"id": 2, "type": "subtitle",
   "cues": [{"start_ns": 0, "end_ns": 1000000000, "term": "intro/start", "speaker": "intro/pilot"}]}
]
```

A UI track overrides one typed inline property (chapter 13). Visibility and display step between booleans. Seeking samples the same keys as playback. The override clears on release, skip or stop. A track with `after: hold` keeps its final value until stop. A missing element skips that track with a warning.

The game template supplies a Subtitles entity with a document and sheet (chapter 39). A subtitle track can name a document as its target. Without a target it uses the first scene document with a `#subtitle` label. The presenter writes the line there and the optional speaker in `#subtitle-speaker`. The start belongs to the cue and the end does not. A gap clears both labels. The document's language applies even when paused. With no document a game handler receives the project's translation. See chapter 22 for `Subtitles`, `Sequences.SubtitleChanged`, `HoldInput` and `HideDocuments`.

With `root_motion: presented` the actor's shown root travels. The default `off` samples the bones in place under the original root. A presentation track refuses `world`. Chapter 32 describes the pose override. A seek or stop followed by a read of the presented world also works on an unticked scene. The `sequencer.player` test compares that path with the same time reached by playing.

## Prepare a scene and wait for the world

`Sequences.Prepare(asset, settings)` returns a paused handle. Preparation resolves scene bindings, loads clips, sounds, prefab templates and documents, and binds meshes and materials below the bound entities. It leaves the playhead at zero. Seeking a prepared handle keeps the input and HUD available until Resume. A clip that is not derived yet is read in a background job, the named takes and no other of their models, and `IsReady` stays false until it is there. Poll `IsReady` and call `Resume()` to start with the supplied start time. `Play` starts automatically once the assets are ready. While they load, `"hold_frame":"gameplay"` keeps the game visible and `"hold_frame":"black"` covers the picture. Stop cancels a prepared play and releases its asset pins.

A wait track uses clip starts. This track waits for the hangar scene, the cells around the binding named landing and a call to `handle.Release("hatch")`.

```json
{"id": 8, "type": "wait", "clips": [
  {"start_ns": 0, "condition": "scene_loaded", "name": "hangar"},
  {"start_ns": 500000000, "condition": "chunks_resident", "binding": "landing"},
  {"start_ns": 1000000000, "condition": "custom", "name": "hatch", "timeout_ns": 3000000000}
]}
```

The playhead stops at the first unsatisfied condition. Audio pauses with it and events past the hold do not fire. Conditions at the same time run in document order. Release returns false for a name no open or later wait uses. A release that arrives before its wait is kept for the next custom wait of that name; a rewind drops it. A positive timeout counts on the play's clock, issues one warning and continues. A wait without a timeout ends after 30 seconds of real time, so a paused game still leaves it. When a wait times out the play releases its input hold, its hidden HUD documents and its save guard with that warning. A rewind arms crossed waits again. Scrubbing can sample any time directly.

C++ uses `Stage::prepare`, `ready`, `pause(handle, false)` and `release`; `finish_reading` waits for the clips where no later frame shows them, as `sequence.render` does. A host can supply `Settings::ready` to include additional loads and `Settings::drop_holds` to hear a timed-out wait release its holds. A streamed player binds its client residency to the stage (chapter 41). A chunk wait without a client residency, or whose binding is dead or has no `StreamingSource`, continues with one warning. Use the profiler zone `sequencer.prepare` to examine preparation.

## Capture stills

```sh
jage sequence render FirstGame --scene main --sequence ui/welcome.sequence.json --at 0,0.5,1 --size 1280x720 --profile desktop --out cache/stills
```

The command opens the named scene or the boot scene. Use an asset path below assets or a manifest id. Supply `--director` with the local id of the director that holds the bindings. The editor command and MCP tool `sequence.render` take `path`, `at` (an array of seconds) and `out`. They also accept `width`, `height`, `profile`, `director` and a `bindings` object mapping names to local ids.

When an Edit Mode preview is open, the command samples a separate copy of the scene so the preview keeps its time and pose. It validates all times before writing. It samples the Game View offscreen at the requested times, in order, and writes `0.png`, `1.png` and so on. Relative folders start at the project. Its JSON result lists each file and its time in nanoseconds. Width and height default to 1280 by 720 and each accepts 8 to 8192. A call takes 1 to 4096 times, including zero and the end. `editor.sequence_render` compares the pixels through the session, MCP and the CLI.

If the Game View still awaits assets when the picture's wait ends, the file entry includes `lacks` with the count and any known names. Check it before using the still.

## Author in the Sequencer panel

Open **Window > Sequencer**. Enter a path such as `arrival.sequence.json` relative to the project's assets folder and choose **New**. A new file opens with ten seconds at 30 frames per second. Change either field in the Sequence inspector. **Open** loads the path. **Project selection** loads the asset selected in Project. Select a scene director and choose **Director** to preview its sequence with its bindings. The field beside the button accepts a director's scene id.

1. Enter a binding name and press **+ Binding**. With the actor selected in Hierarchy, click the binding row and choose **Bind selected entity**. A click on a binding row also folds or unfolds its tracks.
2. Pick the track type and press **+ Track**. Click its row to edit its target and properties. A property track takes a component and field such as `Light.intensity`. Use **Capture** to record the selected entity's value. Choose a transform channel or a shot's lens channel before adding a key.
3. For a camera track, set the director and enter a camera binding name. **Shot from view** creates the camera and its shot in one history step. For a subtitle, choose **+ Clip**, then edit the term and speaker. For an action, enter its registered name. Its argument fields come from the action declaration. Use the args object for a complete set of arguments.
4. Drag a clip by its centre to move it or by its ends to trim it. **Split at playhead** divides the selected clip. Click the ruler to seek. Enter a marker name and choose **+ Marker**. Drag its diamond to retime it or select it to edit or remove it. A marker move patches only the `markers` of the file.
5. Zoom with Ctrl or Cmd and the wheel around the pointer, or with the wheel over the ruler. Scroll in time with Shift and the wheel or a sideways swipe. The wheel alone scrolls the rows. After a click in the timeline, Ctrl or Cmd with Right zooms in two times and with Left zooms out, around the playhead. Right and Left scroll a tenth of the view, a whole view with Shift. F shows the whole sequence. `sequence.view` sets the same range from the CLI or MCP, and the panel follows it. Zoom in until a frame spans several pixels to drag a key onto an exact frame.
6. Click a key to edit its value or time. Drag across empty space to select a rectangle of keys, or use **All keys** on one lane. Drag a selection together or choose **Copy**, move the playhead and choose **Paste**. The first copied key lands at the playhead. All relative times and channels stay together. An occupied time or a key beyond the duration rejects the entire edit. A drag or a paste sends one `sequence.keys.set` with the keys of every lane it touches, so the other tracks stay as they are.
7. Each numeric channel uses the shared curve editor. Its horizontal axis spans the sequence from 0 to 1. The slope fields use that same interval. The document retains integer nanoseconds and slopes per second. Select a key in a long channel to see its group of up to 64 keys.
8. Enter seconds or a frame number, use the arrows to step by frames, or press **Play**. **Snap** rounds time edits and drags to frames. **Loop** repeats at the end. Use a negative rate to run backwards. **Stop** closes the preview. The Game View shows the sampled frame.

The inspector lists issues for the open file. Correct the named track and choose **Validate**. **Undo** and **Redo** use that file's history. A multi-key edit takes one step. The panel uses the editor commands described above, so a recorded session replays through the same authoring path.

## Check the Relay cutscene

Run the following command at the repository root with a built editor on the path.

```sh
jage sequence render tests/testgame/cutscene --scene main --director aaaaak --sequence relay.sequence.json --at 1,2.25,3.5 --size 480x270 --out stills
```

The shot follows a skinned beacon along the quay. The camera dollies share a spline and look at the beacon. The lamp moves on a clip, the beacon moves on a transform track and the light changes intensity. The station title slides and fades. A radio chime accompanies the cut.

| Time in seconds | What to check |
|---|---|
| 1 | The wide shot shows the station name and the first call. |
| 2.25 | The close shot shows the reply and the raised lamp. |
| 3.5 | The title has cleared and the view is halfway back to gameplay. |

`editor.gameview_reference` seeks from the close shot back to the wide shot, then into the blend. It compares the pixels from Edit Mode and Play Mode with the command at all three times. It checks skip, stop and the original scene hash. On each backend the paths must match byte for byte. The command also compares with three shared Metal frames. Metal allows three levels of variation. Other backends use the hardware rule in chapter 15. `player.sequence` compares the same captures with the C++ and C# games in a built layout. A run through the cut and an early skip each deliver `relay.received` exactly once. Normal completion and skip each report their own result exactly once.

## Measure the presentation cost

```sh
jage sequence bench --profile deck
```

The command resolves the deck profile to its low quality tier. It advances a presentation stage and samples the camera at 60 Hz. The CPU interval includes pose sampling, the presentation matrices and the view override. It excludes drawing, loading and the command's JSON output. Each run warms 32 frames and measures 600. Compare `mean_ns` and `p95_ns` with the 300000 ns frame budget.

The mix contains five skinned actors with 48 bones each, five transform tracks, five light tracks, four visibility tracks and one camera following a spline with a look-at and a changing lens. Each actor has its own animation track, for 20 tracks in all. The breakdown repeats the workload for each kind alone, including stage overhead, and divides by the number of tracks of that kind. The individual costs therefore overlap.

The `sequencer.player` allocation check counts native allocations over 64 frames after the same warmup. It also checks the camera lens, poses, light values, positions and preservation of a project clip with the same id.
