# 61 - Player controllers and finished figures

## Game guide - Move a player and follow it with a camera

Choose the view first. The same capsule can carry a first-person view, a third-person figure or a character seen from above.

### Set up the player

| View | Controller | Camera target |
|---|---|---|
| First person | `FirstPerson` | Eyes |
| Third person | `ThirdPerson` | Body |
| From above | `TopDown` | Ground position |

1. Put a Transform and a Character Motor on the player root. Set the height to the standing height of the figure in metres and place the root at the soles.
2. Choose one controller. Use First Person for looking around at eye level, Third Person for movement relative to a following camera, or Top Down for movement towards a point on the ground.
3. For a visible player, import a finished skinned model as a GLB. Keep its skeleton and meshes together below the player. Add an Animator and choose a clip as described in chapter 32. The motor moves the root and the animation moves the bones.
4. Set the camera target to the player. Test the camera against a wall and on a moving platform. Chapter 55 covers framing and obstruction. Chapter 35 describes the motor, input and climbing.

### Test the controls

Try each view with the built-in test scenes.

```sh
jage camera-rig kits --kit all --json
```

## Engine reference

`engine/character` provides two libraries. `jage::third_person` links the three controllers, pace and the crouch and climb volumes. It runs in the predicted step on the client and the server. `jage::character_camera` adds camera rigs, their commands and the starter scenes on the client. Include the controller by name under `jage/character/`. The third-person motor queries `volume.hpp` to decide whether to crouch or climb.

`make_starter_kit_scene` builds the motor, targets, obstacles, moving platform and camera in a caller's world. It needs no character mesh. `run_starter_kit` runs the inputs twice and returns the replay hash, tick count and time. The suites `character.first_person`, `character.third_person`, `character.top_down`, `character.camera` and `character.starter_kits` exercise these libraries independently of model authoring.
