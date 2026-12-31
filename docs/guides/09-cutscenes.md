---
title: Direct a two-shot cutscene
summary: Frame a moving subject, cut to a close shot, show a subtitle and return control to the gameplay camera.
category: user-guide
level: intermediate
minutes: 20
---

# Direct a two-shot cutscene

The relay station receives a signal. A wide shot follows a beacon on the water. Cut to the lamp as it lights up, then ease back to the camera the player controls. Allow four seconds for the whole sequence.

## Step 1: Prepare the scene

Keep your ordinary camera in the scene. Put a visible subject in front of it and select an object to hold the sequence. Add a `SequenceDirector` in the Inspector. Save the scene. `jage edit scene.tree --project . --scene main` prints every object with its local id. Note the ids of the director and the subject.

Open the Game view. In the Scene view, compose a wide shot with the beacon in the middle and leave space on the left for a title. Create the asset and its camera track from the project directory.

```sh
jage edit sequence.new --project . path=relay.sequence.json duration_ns=4000000000 frame_rate=60
jage edit sequence.track.add --project . path=relay.sequence.json value='{"type":"camera","id":1}'
```

## Step 2: Place the cut

1. Open **Window > Sequencer**. Type `relay.sequence.json` in the first field and click **Open**.
2. Select the director in the **Hierarchy** and click **Director** in the panel. The field beside the button shows its local id.
3. Click the row `camera 1`.
4. Type `wide` in the field left of **+ Binding** and leave that button alone: the shot makes its binding itself.
5. Click **Shot from view**. The shot starts at the playhead and lasts one second. The editor creates a virtual camera at the current Scene view and binds it to the director.
6. Click the new shot and set `end_ns` to `2000000000`, which is two seconds.

A coding agent that is connected to the open editor does the same with `sequence.shot.from_view` and these fields. Put your director's id in.

```json
{"path":"relay.sequence.json","director":"aaaaak","track":1,"name":"wide","t":0,"end_ns":2000000000}
```

Move the Scene view closer. Set the playhead to two seconds: type `2` in the field after **s**. Make a second shot in the same way with the name `close` and set its `end_ns` to `4000000000`. The two clips share a boundary, so the first frame at two seconds is the close shot. Drag the second clip earlier to blend over the overlap.

For a moving shot, add a `CameraDolly` and a `CameraLookAt` to each virtual camera. Assign a spline in the dolly and your subject in the look-at. Key `CameraDolly.distance` on a property track for each camera. Set the first and last values in metres. Start the close shot farther along the same spline so the change of angle is clear.

Set these camera fields on the sequence to ease back during the final second. Keep the gameplay camera following the player while the shot runs.

```json
{"camera":{"blend_out_ns":1000000000,"ease":"InOutSine","listener":"camera"}}
```

## Step 3: Show a line and play the sound

Place a label named `subtitle` in a visible scene UI document. Give the term `radio/copy` the English text "Signal received." and add this cue.

```sh
jage edit sequence.track.add --project . path=relay.sequence.json value='{"type":"subtitle","id":2}'
jage edit sequence.clip.add --project . path=relay.sequence.json track=2 value='{"start_ns":2000000000,"end_ns":3750000000,"term":"radio/copy"}'
```

Add an audio track and a clip starting at `2000000000`. Set `sound` to the clip's asset id from your manifest. Listen in Play Mode. Seeking across the cut leaves a one-shot silent.

## Step 4: Check the three pictures

Save the scene and run these commands with its name and the director's local id. The times in `--at` are seconds. The output folder is relative to the project.

```sh
jage sequence validate .
jage sequence render . --scene main --sequence relay.sequence.json --director aaaaak --at 1,2.25,3.5 --size 480x270 --out stills
```

Open `0.png` to check the wide framing. In `1.png` the cue should be visible under the close shot. In `2.png` the camera should be halfway back to gameplay. If a target is missing, check the director's binding table against the names in the sequence.

## Step 5: Hand control back to the game

Enable `play_on_start` on the director for a scene that opens with this shot. For a sequence triggered by game code, leave it off and play it from the script instead.

```csharp
var shot = Jage.Directors.Play(world, director);
var result = await shot;
```

Bind the skip input to the live handle's `Skip()` method. Mark the signal that records receipt with `on_skip` set to `always`. Skip before the cut and check that receipt happens once, the chime stays silent and the gameplay camera takes over. Stop a preview before editing the scene again.
