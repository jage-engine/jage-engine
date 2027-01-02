---
title: Bring a Blender model into your game
summary: Import a glTF or FBX model, check its materials, place it in the scene and send changes back to Blender.
category: user-guide
level: beginner
minutes: 20
---

# Bring a Blender model into your game

JAGE reads glTF (`.gltf`, `.glb`), FBX (`.fbx`) and Wavefront OBJ (`.obj` with its `.mtl`) files. You can drop a file into your project, or you can install the JAGE Bridge add-on in Blender, which sends models into your project and takes them back for another round of edits.

This guide follows one model from Blender to the scene and back. You need a project (see [Your first 3D game](01-quickstart.md)) and Blender 4.2 or newer.

## Step 1: Prepare the model in Blender

JAGE works in metres, with Y up in the scene. A few habits save you trouble.

- Model at real size. One Blender unit is one metre.
- Apply scale and rotation before you export, with **Object > Apply > All Transforms**.
- Give every mesh a UV map and fill every material slot.
- Keep the textures as files next to the model, or let the exporter embed them.
- Save every texture as PNG, JPG, TGA, BMP, TIFF, EXR or HDR. JAGE does not read PSD, WebP, GIF, DDS or KTX2. Export those as PNG from your image editor.

glTF is the best format: it carries PBR materials, skins and animations in one open standard. An FBX file also works. Its centimetres become metres, and the scale of 100 that Blender writes on the root nodes stays on the root, so the model arrives at its true size. An OBJ file carries meshes and simple materials, no skins and no animations; keep its `.mtl` file and its textures next to it, and leave the exporter at Y up.

## Step 2: Send the model into your project

You have two ways. Pick one.

### Option A: Copy the file

1. In Blender, choose **File > Export > glTF 2.0** and save the `.glb` file, or the `.gltf` file with its `.bin` and textures.
2. Copy the files into the `assets` folder of your project, for example `assets/models`. A new project is in the folder `JAGE Projects` in your home folder, unless you chose another place.

The editor looks at the `assets` folder once a second. A new file shows up in the **Project** panel with `importing` beside it, and then as a `model`. If you added the file while the editor was closed, open the editor again.

On macOS and Windows you can also drag the `.glb` file from the Finder or the Explorer into the **Project** panel, or click **+** there and choose **Import Files...**. You can choose several files at once, pictures and sounds too.

### Option B: Use the JAGE Bridge add-on

The add-on is the folder `jage_bridge` in your JAGE. On a Mac, right-click the app `JAGE`, choose **Show Package Contents** and open `Contents/Resources/engine/share/jage/blender`. On Windows, open `engine\share\jage\blender` in the folder `JAGE`.

1. Zip the `jage_bridge` folder.
2. In Blender, choose **Edit > Preferences > Add-ons > Install from Disk** and pick the zip. Turn **JAGE Bridge** on.
3. In the 3D viewport, press `N` to open the sidebar and click the **JAGE** tab.
4. Set **Project** to your project folder. **Folder** is the subfolder below `assets` for your sends, `models` by default.
5. Set **Size class** to what you model: `prop`, `character`, `vehicle`, `building` or `terrain-piece`.
6. Select your objects and click **Send selection**. The add-on writes one glTF into `assets/models`, with its textures next to it.

The other buttons help you build good models.

| Button | What it does |
|---|---|
| Send collection as prefab | Sends each top-level object of the active collection as its own glTF and writes `<collection>.prefab`, which keeps the layout of the collection. |
| Place reference figure | Adds a figure of **Reference height** next to your selection, so you judge the scale against a person. |
| Pre-send check | Runs the checks without sending. |
| Open from JAGE / Send back to JAGE | The round trip of Step 7. |

The checks refuse a send when the size is outside the size class, when a scale is not applied, when a mesh has no UV map, or when a material slot is empty. Turn **Check scale** or **Check transforms** off only when you know the model is right.

## Step 3: Check the import

1. Open the **Project** panel (`Cmd+4` on macOS, `Ctrl+4` on Windows).
2. Click the row of your model. The detail beside the list shows the asset id and its parts, such as `mesh:<name>` and `material:<name>`, plus the animation clips.
3. If the row says `importing`, wait. If it shows an error, select it and click **Import again** after you fix the file.

The **Console** panel names problems of the file, for example a material that JAGE approximates.

If it says that the triangles of a mesh **wind against their normals**, the model shows its inside and looks like dark, streaky metal. Select the model in the Project panel and click **Turn the faces outwards** in its **Import report**. The button sets **Faces** in the import settings to `match_normals`, and JAGE Engine imports the model again. To repair the file itself, open it in Blender, select the object, press `Tab` and `A`, choose **Mesh > Normals > Recalculate Outside**, and export the model again.

The detail of a model also holds **Model import settings**: **Faces**, **Normals**, **Normal weighting**, **Smoothing source**, **Tangents** and **Smoothing angle**. Change them when the shading looks faceted or smeared. JAGE Engine imports the model again after each change. A model with animations also lists its takes, with **Loop**, **Root travel** and more.

> [!TIP]
> Use the search field at the top of the Project panel to find an asset in a large project. It takes several words, and `t:model` or `t:texture` keeps one type. The refresh button rescans the `assets` folder at once.

When you select a file, its details open on the right. If only the names fit in the list, drag the divider beside the folders to the left to see more columns.

## Step 4: Know what happens to the materials

JAGE turns each glTF or FBX material into a Lit material with physically based values:

- base colour with alpha, metallic, and smoothness as one minus the roughness
- emission, normal scale and occlusion strength
- an alpha mask as alpha clip, and a blend mode as a plain alpha blend
- a double-sided material as culling off
- the maps for base colour, emission, normal, occlusion and metallic-roughness

A material with the glTF extension for unlit surfaces becomes an Unlit material.

When JAGE can only approximate a material, for example a map on the second UV set, the Console shows a warning that starts with `material` and the model name.

To replace an imported material with your own, select the object with the mesh, find the `MeshRenderer` block in the Inspector, and pick another asset for `material` with the `...` button, or drag the material from the Project panel onto the field. A model with several materials has the list `materials`, one entry for each part of the mesh: drop a material on an entry to replace it, on the list's head to add it at the end, or on the upper or lower edge of an entry to insert it there. [Lighting, materials and post-processing](05-lighting-materials.md) shows how to edit a material.

## Step 5: Place the model in the scene

Drag the model from the Project panel into the Scene view. Its shape follows the pointer over the ground, and the model stands where you let go. `Cmd+Z` or `Ctrl+Z` takes it back.

You can also click the model in the Project panel and then **Place in Scene** in its detail.

JAGE builds the model as a small tree of objects. The root is named after the file. Below it sits one object for each node of the model, with its own position, rotation and scale. Every node that draws a mesh gets a `MeshRenderer`. A model with animations also gets an `Animator` on the root, which plays the first clip.

You can also open the Command Palette with `Cmd+K` or `Ctrl+K`, type `Place Model` and press `Enter`. It places the model that is selected in the Project panel.

**Place in Scene** and the command put the root at the origin of the scene, where the template's cube stands too. Move the model aside in the next step.

### Give a tree one picture for the distance

A tree has a stem, branches and leaves, and far away all of them are a few pixels. JAGE can draw one picture of the whole tree there, an impostor. It shows the tree from the direction you look from and takes the light of the scene.

1. Click the model in the Project panel. For a prefab, select one in the scene.
2. Turn on **One impostor for all parts** in the detail or in the Inspector.
3. Look at the preview: the meshes on the left, the impostor on the right, at the distance where one takes over from the other. The lines below it say what both cost and which parts stay, for example a lamp.

The prefabs you made from the model get the impostor too. JAGE makes it in the background, and the tree draws its meshes until it is there. A build makes the ones that are missing. Turn the switch off to have everything as it was, or press `Cmd+Z` or `Ctrl+Z`.

For many models at once, close the editor and run `jage edit impostor.switch --project . path=models/trees` in your project folder.

## Step 6: Move, rotate and scale

1. Select the root of the model in the **Hierarchy**.
2. In the Inspector, edit the `Transform` block. `position` is in metres, `rotation` in degrees and `scale` is a factor. For example, set `position` to `3`, `0`, `0`.
3. Or use the Scene view. Press `W` for the move handles, `E` for the rotation rings and `R` for the scale handles, then drag a handle.
4. Press `F` to frame the selection in the view.

The handles snap to steps of 0.25 m, 15 degrees and 0.1 for scale when snapping is on. Holding `Cmd` (macOS) or `Ctrl` (Windows) at the start of a drag inverts snapping for that drag.

If the model has clips, select the object and look for the block **Clips of** your model below the component blocks in the Inspector. Click a clip to preview it in the Scene view.

Press `Cmd+S` (macOS) or `Ctrl+S` (Windows and Linux) to save the scene. Only a save changes the scene file. Five seconds after your last change the editor also keeps a recovery copy and offers it when it ended without a save.

## Step 7: Change the model and send it back

The round trip keeps the asset id of the model, so every object in your scenes that uses it stays in place.

1. Select the placed object in the Hierarchy.
2. Press **Open in Blender** in the object's **Mesh Renderer** card in the Inspector. Or press `Cmd+K` or `Ctrl+K`, type `Open in Blender` and press `Enter`. Without a placed object, select the model in the Project panel and click **Open in Blender** in its detail.
3. Blender starts with the add-on already loaded. The model appears in a new collection whose name starts with `JAGE`.
4. Edit the model in Blender. Keep the collection.
5. In the **JAGE** tab of the sidebar, click **Send back to JAGE**.

The add-on writes the model over the original file, in the format of that file, and the editor imports it again within a second. The animation clips of the model come along: Blender shows each as an action on a muted track in the Nonlinear Animation editor, and they go back under their names. The model opens without a clip playing; pick one in the Action Editor to see or change it. If the file would lose a clip or the shapes of morph targets, the add-on names them and leaves the file as it is; turn on **Send back with losses** in the sidebar to replace it anyway; the setting holds for one send. Press `Open in Blender` again while Blender is still open, and Blender updates the open collection.

All three ways do the same, and the editor goes on while Blender is open. JAGE looks for Blender through the variable `JAGE_BLENDER`, then your `PATH`, then `/Applications` and the `Applications` folder in your home folder on macOS, `C:/Program Files/Blender Foundation` on Windows, and `/opt` and `/snap/bin` on Linux. If it finds none, it tells you.

## Where to go next

- [Write gameplay in C#](03-csharp-scripting.md) moves your model with code.
- [Lighting, materials and post-processing](05-lighting-materials.md) edits the materials your model arrived with.
- [Physics, audio and shipping](06-physics-audio-build.md) gives it a collider and a rigid body.
- [Assets and the import pipeline](../manual/10-assets.md) shows how to register files and mend a missing asset.
- [Placing a model](../manual/14-editor.md#placing-a-model) puts any model file into a scene.
- [Model materials](../manual/15-renderer.md#model-materials) says what a material from a model file becomes.
