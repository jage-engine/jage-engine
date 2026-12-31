---
title: Build visual effects with VFX Graph
summary: Build fire, smoke and water-jet effects from an empty graph, expose parameters for the Inspector and C#, preview them in the scene and tune them for the Low and Deck tiers.
category: user-guide
level: intermediate
minutes: 45
---

# Build visual effects with VFX Graph

A VFX Graph describes a particle effect as a node network: contexts on a horizontal flow (`Spawn`, `Initialize`, `Update` and an output such as `OutputQuad`), ordered blocks inside each context, and data operators feeding their inputs. Each effect lives in `assets/vfx/<name>.vfxgraph.json` and runs on either the GPU or the CPU form depending on its particle capacity and quality tier.

For a quick start the engine has ready particle effects such as `fire`, `smoke`, `sparks` and `splash`: choose **Entity > Particle Effect** and pick one. A VFX graph is an effect of your own that you build in this panel, and there is no ready-made one. This guide uses the project from [Your first 3D game](01-quickstart.md). You build a fire from an empty graph, then lit smoke and a water jet, expose parameters on the blackboard, place and preview the effects in the Scene view, drive them from C#, and tune them for the `low` and `deck` profiles. A few terminal steps assume `jage` is on your PATH, as shown at the end of [step 10 of the first guide](01-quickstart.md#put-jage-on-your-path).

## Step 1: Open the VFX Graph panel and create an empty graph

The VFX Graph panel is not in the default layout. Open it with **Window > VFX Graph**. The first open adds a tab next to **Scene** and **Game**. Drag the tab to dock it beside the Scene view, or press `Shift+Space` over the panel to maximise and restore it.

1. Click **New Graph** in the toolbar at the top of the panel. The editor writes an empty effect, `assets/vfx/Effect1.vfxgraph.json`, and opens it.
2. Rename the file in the **Project** panel to `Fire.vfxgraph.json` (press `F2` on the file, then pick `vfx/Fire.vfxgraph.json` in the VFX Graph panel's file menu).

Navigate and edit the graph with the canvas controls:

| Action | Control |
|---|---|
| Pan the canvas | Drag empty space, or scroll the wheel |
| Move a context or node | Drag its title bar |
| Reorder blocks inside a context | Drag a block title above or below a sibling |
| Collapse or expand a node | Click the chevron in its title bar |
| Connect data or flow pins | Click an output pin, then click a compatible input pin |
| Select several nodes | `Shift`-click or `Ctrl`-click (`Cmd`-click on macOS), then drag together |
| Canvas shortcuts (click the canvas to focus) | `Cmd+A` / `Ctrl+A` select all, `Cmd+C` / `Ctrl+C` copy, `Cmd+V` / `Ctrl+V` paste, `Cmd+D` / `Ctrl+D` duplicate, `Cmd+Z` / `Ctrl+Z` undo, `Cmd+Shift+Z` / `Ctrl+Shift+Z` redo, `Delete` or `Backspace` remove, `Escape` cancel drag or wire |

> [!TIP]
> To create an empty effect from a terminal in your project folder, run `jage edit vfxgraph.new --project . path=vfx/Fire.vfxgraph.json`.

## Step 2: Build a fire from the empty graph

A fire is one system of flames: a few dozen quads a second rising from a fire bed, playing a flame flipbook, fading from a pale yellow core to a dark red.

1. Put the flame flipbook of your game into `assets/vfx/textures/`, for example `flame-flipbook.png` with 4 x 4 frames whose borders are transparent. Without a texture each quad draws the engine's soft Disc sprite, which is enough to follow the steps.
2. Open **Add Node...** in the toolbar and add the four contexts **Spawn**, **Initialize Particle**, **Update Particle** and **Output Particle Quad**. This guide calls them by their short names `Spawn`, `Initialize`, `Update` and `OutputQuad`. Connect the flow from left to right: click the flow output of `Spawn`, then the flow input of `Initialize`, and the same from `Initialize` to `Update` and from `Update` to `OutputQuad`. Click **Arrange** (or run `Arrange VFX Graph` from the Command Palette with `Cmd+K` or `Ctrl+K`) to line them up.
3. Select `Spawn`, open **Add Block...** and add **Constant Spawn Rate** (`ConstantRate`). Set its `rate` to `44` in the side panel.
4. Select `Initialize`. Set its `system` setting to `flames` and `capacity` to `192`. Then add these blocks with **Add Block...**:

| Block | Settings and inputs | What it does |
|---|---|---|
| Set Attribute (`SetAttribute`) | `attribute` `lifetime`, `random` `uniform`, `min` `0.75`, `max` `1.15` | Each flame lives about a second |
| Position (Circle) (`PositionCircle`) | `placement` `volume`, `circle` radius `0.32` | Spreads the flames over a fire bed |
| Velocity from Direction and Speed (`VelocityDirection`) | `speed_mode` `random`, `speed` `0.7`, `speed_max` `1.3` | Throws them up |
| Set Attribute (`SetAttribute`) | `attribute` `size`, `random` `uniform`, `min` `0.62`, `max` `0.95` | Quad size in metres |
| Set Attribute (`SetAttribute`) | `attribute` `texIndex`, `random` `uniform`, `min` `0`, `max` `16` | Starts each flame on a random flipbook frame |

5. Select `Update` and add: **Gravity** (`Gravity`) with `force` `(0, 1.6, 0)`, an upward buoyancy; **Turbulence** (`Turbulence`) with `intensity` `1.1`, `frequency` `1.6` and `octaves` `2`; **Linear Drag** (`LinearDrag`) with `drag` `0.9`; and **Flipbook Player** (`FlipbookPlayer`) with `frame_rate` `22`.
6. Select `OutputQuad` and add two **Attribute from Curve** (`AttributeFromCurve`) blocks. Set the first to `attribute` `size` and `composition` `multiply` and draw a curve that grows to 1 by a quarter of the life and shrinks to 0.4 at its end. Set the second to `attribute` `color` and give its gradient a pale yellow start, orange in the middle and a dark red end, with alpha fading in over the first tenth and out at the end. Drag points in the key editor, click **+ Key** to split the widest gap, or click **+ Color** / **+ Alpha** on a gradient.
7. Still on `OutputQuad`, set `blend` to `additive`, `brightness` to `1.8`, `texture` to `textures/flame-flipbook.png`, `flipbook_x` and `flipbook_y` to `4`, turn on `flipbook_blend` and `soft`, and set the input `soft_distance` to `0.35`. Each value saves canonical JSON at once and pushes one step onto the panel's **Undo** stack.
8. Click **Compile** (or run `Compile VFX Graph` from the palette). The status label shows **Compiled**, and the `Initialize` card shows its capacity in parentheses and its per-particle and at-capacity memory estimate. A wrong type or a missing connection highlights the node and pin instead.
9. Click **Record Bounds** (or run `Record VFX Bounds`) so view culling uses the real particle envelope. Run it again whenever you change speeds or lifetimes.

Add embers as a second system: select the four contexts of `flames` (`Shift`-click each title), press `Cmd+D` or `Ctrl+D` to duplicate them, and change the copy: `system` `embers` and `capacity` `96`, a `rate` of `13`, lifetimes of `1.2` to `2.4` s, speeds of `1.2` to `2.6`, sizes of `0.035` to `0.06`, no flipbook (clear `texture`, remove the Flipbook Player and the `texIndex` block), a stronger turbulence (`intensity` `3`) and a `brightness` of `4`.

## Step 3: Build a six-way lit smoke effect

Smoke needs directional light across its puffs so a fire lit from one side shows bright rims and dark undersides instead of flat billboards. The engine shades a puff from six baked directional lightmaps: your smoke flipbook's colour plus a positive map (right, up and front scatter, opacity in alpha) and a negative map (left, down and back), all with the same frames. Export them from the tool you simulate smoke in and put them into `assets/vfx/textures/`, for example `smoke-flipbook.png`, `smoke-flipbook-pos.png` and `smoke-flipbook-neg.png`.

1. Click **New Graph**, rename the file to `Smoke.vfxgraph.json` and build one system as in step 2: `Spawn` with a `ConstantRate` of `12`; `Initialize` with `system` `smoke`, `capacity` `96`, lifetimes of `4.2` to `6` s, a **Position (Sphere)** (`PositionSphere`) of radius `0.35`, an upward speed of `0.8` to `1.25` and sizes of `0.6` to `0.9`; `Update` with a gentle **Gravity** of `(0, 0.75, 0)`, a slow **Turbulence** and a **Flipbook Player** at `2.5` frames a second; `OutputQuad` with a size curve growing to about three times and a colour gradient from dark grey to a lighter, thinner grey.
2. Select the `OutputQuad` context and set its lighting in the side panel:

| Setting | Value | What it controls |
|---|---|---|
| `shading` | `six_way` | Reads the `+X/+Y/+Z` and `-X/-Y/-Z` lightmaps to shade puffs from all six directions |
| `positive_lightmap` | `textures/smoke-flipbook-pos.png` | Linear right, up, front directional scatter and opacity in alpha |
| `negative_lightmap` | `textures/smoke-flipbook-neg.png` | Linear left, down, back directional scatter |
| `absorption` | `0.35` | Darkens dense interior smoke and deepens tinted chroma where transmittance is low |
| `ambient` | `1` | Scales the six-direction sky ambient fill |
| `sort` | `distance` | Orders alpha puffs far to near so overlapping smoke does not pop |

3. Set `blend` to `alpha`, `texture` to `textures/smoke-flipbook.png`, `flipbook_x` and `flipbook_y` to `4`, turn on `flipbook_blend` and `soft`, and set `soft_distance` to `0.8`.
4. Click **Presets** above the size curve or the colour gradient to save the shape into the **Project** library (`editor/key-presets.json`) or **Personal** library, or choose **Link** so several effects update together when you edit the shared preset. See [Reusing keys across projects](../manual/14-editor.md#reusing-keys-across-projects).
5. Click **Compile** to confirm zero diagnostics, then **Record Bounds**.

## Step 4: Build a water-jet effect with GPU events

A water hose jet splits into splash droplets when it hits the ground or a wall. In VFX Graph that split is wired through `GPUEvent` contexts.

1. Click **New Graph** and rename the file to `WaterJet.vfxgraph.json`. Build the `jet` system as in step 2: a `ConstantRate` of `520`; `Initialize` with `system` `jet`, `capacity` `1100`, a small **Position (Sphere)** of `0.035` m at the nozzle, a **Velocity from Direction and Speed** along `(0, 0.34, 0.94)` (`+z`, 20 degrees up) at `8.6` to `9.2`, lifetimes of `1.7` to `2.1` s and sizes of `0.045` to `0.075`; `Update` with **Gravity** and a **Linear Drag** of `0.12`.
2. In the `jet` **Update** context add **Collide with Plane** (`CollidePlane`) with `plane` `(0, 0, 0, 0, 1, 0)` in world space and `lifetime_loss` `1`, so droplets die on the ground, and a **Trigger Event on Collide** (`TriggerEventOnCollide`) block with `count` `2`.
3. Set the `jet` `OutputQuad` to `orientation` `along_velocity`, `shading` `lit`, `blend` `alpha` and your droplet sprite and its normal map in `texture` and `normal_map`.
4. Add a **GPU Event** context (`GPUEvent`) and connect the flow output of the **Trigger Event on Collide** block to its flow input. Below it build the `spray` system: an `Initialize` with `system` `spray` and `capacity` `512` connected from the `GPUEvent`, an **Inherit Source Attribute** (`InheritSource`) block with `attribute` `position` so each drop starts where its droplet landed, a **Velocity (Random Direction)** (`VelocityRandom`) of `0.8` to `2.2`, lifetimes of `0.35` to `0.7` s, then `Update` with **Gravity** and an `OutputQuad`.
5. Click the `jet` **Initialize** context. Its `space` is `local`, so turning the entity aims the stream along the entity's `+z` axis while gravity and the ground plane stay in world space.
6. Click **Compile** and **Record Bounds**. Connected GPU-event systems always share one form, CPU or GPU.

## Step 5: Expose parameters on the blackboard

Exposed properties let level artists and gameplay scripts tune an effect per instance without duplicating the graph. Give the fire a `Rate` and a `Strength`:

1. Open `vfx/Fire.vfxgraph.json` in the VFX Graph panel and scroll to **Blackboard** in the left side panel.
2. Open **Add Property...** and choose `float`.
3. Rename the new property to `Rate`, set its default value to `44`, and check **Exposed**. Add a second `float` property `Strength` with the default `1`. Use **Up** and **Down** to order properties as they will appear in the Inspector.
4. Open **Add Node...** in the toolbar and choose `Property`. Select the new `Property` node on the canvas and pick `Rate` in its property dropdown. Wire its output pin into `rate` of the `ConstantRate` block of `flames`.
5. Add a second `Property` node for `Strength` and a `Multiply` operator. Wire `Strength` into input `a` of `Multiply`, set `b` to `1` in the side panel, and wire `Multiply`'s output into the `speed` input of the Velocity from Direction and Speed block, raising `speed_max` the same way. To clear an existing link first, select the destination node and click **Disconnect** in the side panel.
6. Click **Compile**. Any type mismatch or frame-rate error highlights the offending node and pin in the panel.

> [!NOTE]
> Exposed property names stay exactly as written in the blackboard. Renaming a property updates the Inspector and C# lookup name, while internal data wires keep the property's stable port key `value`.

## Step 6: Place effects in a scene and preview them live

Every effect plays on an entity with a `ParticleGraph` component.

1. Click **+** in the **Hierarchy** and pick **Empty**. Rename the new object `Campfire`, and position it in the Scene view.
2. In the **Inspector**, open **Add Component** and choose `ParticleGraph`.
3. Pick `vfx/Fire.vfxgraph.json` in the `asset` field. Repeat with two more objects for `Smoke` (`vfx/Smoke.vfxgraph.json`, placed slightly above the fire) and `Hose` (`vfx/WaterJet.vfxgraph.json`, rotated so `+z` points towards the fire).
4. Select `Campfire` and click **VFX** on the Scene view toolbar (or press `Cmd+K` or `Ctrl+K`, type `Preview VFX Graph` and press `Enter`).
5. A second toolbar row appears in the Scene view:
   - Choose between **Selection** (only the selected entity) and **All effects** (every `ParticleGraph` in the scene together, so you can see fire, smoke and water jet interact against the scene's depth).
   - Use Play/Pause, Restart, the time slider and the playback speed menu (`0.25x` to `4x`).
   - The preview shows in the Scene view also while **Particles** is unchecked in the list beside **Effects**. To see every effect of the scene run without a preview, check **Particles** there.
   - While preview runs, each `Initialize` card in the VFX Graph panel shows live form (`CPU` or `GPU`), alive count, capacity and state bytes.
6. In the **Inspector** for `Campfire`, look under the `Effect` heading below `ParticleGraph`. Adjust `Rate` or `Strength` for this instance alone. Every change is one scene undo step, and a **Reset** button appears beside each overridden property.

### Drive parameters from C#

Gameplay code sets exposed properties on `Jage.ParticleGraphs` in simulation code (see [Write gameplay in C#](03-csharp-scripting.md)). Cache `PropertyId` once for hot loops:

```csharp
using Jage;

static readonly ulong StrengthId = ParticleGraphs.PropertyId("Strength");

void UpdateHose(World world, Entity hose, float pressure)
{
    ParticleGraphs.SetFloat(world, hose, StrengthId, pressure);
}
```

Use `ParticleGraphs.Play`, `Pause`, `Stop`, `Reinit` and `SendEvent` to control playback and custom CPU events, and `ParticleGraphs.AliveCount` in presentation systems. After editing a script, press `Cmd+K` or `Ctrl+K`, type `Build Scripts` and press `Enter`, then press Play. During Play you can run the command `Particle Statistics` from the Command Palette (`Cmd+K` or `Ctrl+K`) to inspect active systems, GPU slots and simulation time.

## Step 7: Tune effects for the Low and Deck tiers

The `low` and `deck` profiles share the `low` budget row: 40,000 CPU particles, 200,000 GPU particles, 512 emitters (each system in a graph counts as one emitter), 0.75 render scale and no soft-particle depth copy. Large overlapping alpha or additive quads are the main cost on handheld and low-tier GPUs.

Give each effect a `low` row with `vfxgraph.set_tier` from the terminal (or run the command `Set Tier in VFX Graph` from the Command Palette with `Cmd+K` or `Ctrl+K`). On an `Initialize` node you can override `capacity`, `spawn_scale` and `enabled`; on an output node you can override `enabled`, `max_size_on_screen`, `sort`, `soft`, `flipbook_blend`, `shading` and `motion_vectors`. `node` is the id the side panel shows for the selected context:

```sh
jage edit vfxgraph.set_tier --project . path=vfx/Fire.vfxgraph.json row=low node=n12 key=capacity value=112
jage edit vfxgraph.set_tier --project . path=vfx/Fire.vfxgraph.json row=low node=n12 key=spawn_scale value=0.65
jage edit vfxgraph.set_tier --project . path=vfx/Fire.vfxgraph.json row=low node=n25 key=max_size_on_screen value=0.3
jage edit vfxgraph.set_tier --project . path=vfx/Smoke.vfxgraph.json row=low node=n24 key=shading value=unlit
```

Pass `value=null` to remove an override and fall back to the desktop setting. A good start for the effects of this guide:

| Effect | `low` and `deck` overrides |
|---|---|
| Fire | `flames`: 112 slots, `spawn_scale` 0.65, `flipbook_blend` off, `soft` off, `max_size_on_screen` 0.3; `embers`: disabled |
| Smoke | `smoke`: 56 slots, `spawn_scale` 0.6, `shading` `unlit`, `flipbook_blend` off, `soft` off, `max_size_on_screen` 0.35 |
| Water jet | `jet`: 640 slots, `spawn_scale` 0.6, `shading` `unlit`; `spray`: 256 slots, `shading` `unlit` |

Inspect what a graph costs on the `low` row before and after tuning:

```sh
jage vfxgraph describe assets/vfx/Fire.vfxgraph.json --profile low
jage vfxgraph validate assets/vfx/Fire.vfxgraph.json --profile low
jage vfxgraph check assets/vfx/Fire.vfxgraph.json --target spirv --profile low
```

- `describe` prints per-system capacity, state rows, bytes per particle and bytes at capacity under that row's overrides.
- `validate` reports any node without a CPU form when targeting a CPU-only row (`mobile` or `web`).
- `check --target spirv --profile low` verifies that every generated GPU program stays within the low shader profile's uniform resource indexing rules.

## Step 8: Measure GPU time and overdraw

Verify your Low and Deck tuning on real frames instead of guessing:

```sh
jage vfxgraph render assets/vfx/Fire.vfxgraph.json --size 1920x1080 --seconds 5 --profile low
jage vfxgraph render assets/vfx/Fire.vfxgraph.json --size 1920x1080 --seconds 5 --profile deck
jage vfx measure assets/vfx/Fire.vfxgraph.json --profile low --frames 60 --at 40 --size 1920x1080
```

- `jage vfxgraph render` plays the effect on a lit stage (house, ground and sun) and prints live particle counts per system, draw count, stage GPU time, frame GPU time with the effect and `vfx_passes_ms`.
- `jage vfx measure` adds a single-sample overdraw pass at `--at` and prints `covered_pixels` and `layers` (the mean number of procedural particle fragments drawn per covered pixel before opacity and depth rejection). If `layers` climbs above 4 to 6 on a fill-heavy effect, lower `max_size_on_screen`, thin `spawn_scale` or disable secondary outputs on the `low` row.

## Where to go next

- [VFX graph](../manual/49-vfxgraph.md) explains how an effect runs on each platform.
- [VFX Graph panel](../manual/14-editor.md#vfx-graph) sums up the panel's controls.
- [Particle systems](../manual/31-vfx.md) and [Budgets](../manual/31-vfx.md) cover module emitters and the shared particle budgets across all tiers.
- [Lighting, materials and post-processing](05-lighting-materials.md) explains exposure, lights and shader graphs that pair with particle effects.
- [Write gameplay in C#](03-csharp-scripting.md) covers simulation and presentation systems.
