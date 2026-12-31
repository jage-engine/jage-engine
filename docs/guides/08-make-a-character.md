---
title: Put a character in your game
summary: Import a finished skinned figure, check its bones and play a clip on the player.
category: user-guide
level: beginner
minutes: 10
---

# Put a character in your game

Start with a GLB that includes a skinned mesh and its skeleton. For this example the file is called `actor.glb`. A GLB can also contain the animations and textures. If the artist supplied separate images, keep their paths relative to the model.

## Step 1: Check the figure

1. Open a project, such as the one in [Your first 3D game](01-quickstart.md).
2. Put the model in the project's `assets` folder. Drag it from **Project** into the **Scene** view.
3. Expand the model in **Hierarchy**. Keep the bones and the meshes together. On the mesh, check the **Mesh Renderer** in the **Inspector**.
4. Check the figure's size against the ground. One unit in the scene is a metre.

You can check the rig and list the clips from the project folder.

```sh
jage anim rig assets/actor.glb
jage anim clip assets/actor.glb --json
```

## Step 2: Play a clip

Use a clip made for this skeleton first. Put an Animator on the root above the meshes and choose a graph with the clip as its starting state. Press **Play**. If the bones move but the mesh stays still, check that the exported mesh has skin weights and that its joints belong to this skeleton.

To use a clip from another humanoid, create an avatar for the figure and check the mapping of the hands, feet and hips. Chapter 32 of the manual walks through retargeting the clip.

## Step 3: Move the player

Keep the figure below the player root. Set the Character Motor height to the figure's standing height and line up the soles with the bottom of the capsule. Use the motor to move the player when the walking clip plays in place. Chapter 61 covers player controllers and chapter 55 covers camera rigs.

## Step 4: Ship the figure

Keep the finished model, its referenced images and the animations in the project. Build the game with the same project files that you tested. Keep the licence and attribution files that came with the model.
