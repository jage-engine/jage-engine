# 49 - VFX graph: document, library, compiler, runtime, editor, converter contract and measurements

## Game guide - Design a particle graph

A visual effects graph connects the stages of a particle effect. Use one when you want to control how particles start, move and appear on screen.

### Create and inspect an effect

```sh
jage vfxgraph new glow --out effects
jage vfxgraph describe effects/glow.vfxgraph.json
jage vfxgraph validate effects/glow.vfxgraph.json --json
```

1. Open the graph and follow the connections from left to right.
2. Change one value such as the rate of new particles.
3. Validate again before comparing the result.

```text
spawn -> initialise -> update -> output
```

### Match a colour

The Inspector picker for an exposed graph colour uses sRGB, just like the [particle emitter](31-vfx.md). The graph stores linear RGB. Its blackboard swatch and gradient previews display those values in sRGB. The numeric lists and gradient key rows show the stored values.

Use linear RGB in the graph file, graph commands and C# properties. For example, an sRGB red channel of 0.5 in the picker gives about 0.214 in the graph. Use `colour.GammaToLinear()` to pass an sRGB colour to `ParticleGraphs.SetColor`. Leave alpha unchanged.

### Find a missing particle

| Stage | What to check |
|---|---|
| Spawn | Are new particles requested? |
| Initialise | Do they have a positive lifetime and size? |
| Update | Do they move out of view? |
| Output | Does the graph draw them with a visible colour? |

```sh
jage vfxgraph simulate effects/glow.vfxgraph.json --seconds 2 --seed 7 --json
```

Use the same seed while adjusting the effect. If particles survive in the simulation but disappear on screen, inspect the output stage and the camera.

### The GPU form

An effect with many particles runs on the graphics card. The engine turns the graph into a program for it by itself.

Three things keep an effect from running there: a block that exists only for the processor, too many values for each particle, and too many outputs in one system. The message names the block or the number. Remove values that you do not use, or split the effect into two systems.

## Engine reference

The VFX graph is the second way to author particle effects beside the module components of chapter 31: an effect is a graph of contexts (spawn, initialize, update, output), the blocks inside them and operators that feed their inputs, written as one deterministic JSON document. The artist tutorial is `docs/guides/07-vfx-graph.md`. This chapter is the "how" of the VFX graph module:

| Part | Header | Source |
|---|---|---|
| Document, canonical JSON, checks, flow rules, `validate`, `systems` | `jage/vfx/graph.hpp` | `engine/vfx/src/graph.cpp` |
| Library: kinds, ports, settings, standard attributes, budget rows | `jage/vfx/graph_library.hpp` | `engine/vfx/src/graph_library.cpp` |
| Edit operations and their JSON form | `jage/vfx/graph_tools.hpp` | `engine/vfx/src/graph_tools.cpp` |
| Compiler: passes 1 to 5, the program, the derivation | `jage/vfx/graph_compile.hpp` | `engine/vfx/src/graph_compile.cpp`, `src/graph_bounds.cpp` (library `jage_vfx_stop`) |
| The GPU form: Slang generator, shared simulation module, batched compute and sorting | `jage/vfx/graph_gpu.hpp` | `engine/vfx/src/graph_slang.cpp`, `engine/shaders/library/vfx/vfx_sim.slang`, `engine/vfx/src/render.cpp` |
| The CPU form's interpreter: one function per operation | `jage/vfx/graph_ops.hpp` | `engine/vfx/src/graph_ops.cpp` |
| The CPU form: plan, state, step, records, sort, GPU events, bench | `jage/vfx/graph_run.hpp` | `engine/vfx/src/graph_run.cpp` |
| The runtime: `ParticleGraph`, bound graphs, overrides, events, spawners, forms, budgets | `jage/vfx/particle_graph.hpp`, `jage/vfx/components.hpp` | `engine/vfx/src/graph_asset.cpp`, `src/graph_system.cpp`, `src/stop.cpp` |
| Samplers: mesh, skinned mesh and point cache sets, point cache files, the bakes, signed distance and vector fields, 3D and cube textures, the scene's depth and colour | `jage/vfx/sample_assets.hpp`, `jage/vfx/simulate.hpp` (`ShapeMesh`) | `engine/vfx/src/sample_assets.cpp`, `src/graph_system.cpp` (`apply_samples`), `engine/shaders/library/vfx/vfx_graph_sample.slang` |
| Outputs: the look, the expansion, the own materials, six-way smoke, motion vectors, draw | `jage/vfx/vfx.hpp` (`GraphOutputDraw`, `graph_expand_params`), `jage/vfx/sprites.hpp` | `engine/vfx/src/graph_run.cpp`, `src/graph_system.cpp`, `src/sprites.cpp`, `src/render.cpp` |
| The test effects and their generated textures (test fixtures, never shipped) | `engine/vfx/tests/effects/include/jage/vfx/test_effects.hpp` | `engine/vfx/tests/effects/test_effects.cpp` (library `jage_vfx_test_effects`), `engine/vfx/tests/effects/content` |
| The editor panel, Scene preview, `record_bounds` and Inspector overrides | | `engine/editor/src/vfx_graph_panel.cpp`, `vfx_graph_canvas.cpp`, `vfx_graph_commands.cpp`, `vfx_graph_preview.cpp`, `graph_inspector.cpp` |
| The C# runtime surface (`Jage.ParticleGraphs`) | | `csharp/Jage.Runtime/ParticleGraph.cs` |
| The command line `jage vfxgraph`, `jage vfx measure`, `jage vfx bench` and probe `vfx/graph` | | `engine/vfx/src/vfxgraph_commands.cpp`, `src/vfx_commands.cpp` |

Everything is in namespace `jage::vfx::graph`; the document, library and edits are in the library `jage_vfx` (RELAXED; they hold no simulation arithmetic), the compiler in `jage_vfx_stop`, which is strict, so constant folding, table sampling and the bounds give the same bits, and the derivation the same bytes, on every machine. Kind names are the context and block names effect artists know; the rest of the engine uses JAGE's names.

## The file

One file is one effect, `vfx/<name>.vfxgraph.json`; a sub-graph is `<name>.vfxsubgraph.json` of kind `operator` or `block`. The top-level keys, in the order they are written:

| Key | Content |
|---|---|
| `format`, `version` | `"jage-vfxgraph"`, `4` |
| `name`, `kind` | the effect's name; `effect`, `operator` or `block` |
| `properties` | the blackboard in its authored order: `id` (`p<number>`), `name` (what C# and the Inspector set it by, unique), `type`, `value`, `range` ([min, max], when set), `hdr` (colours, when true), `exposed`, `category` |
| `attributes` | custom attributes, `name` and `type` (float, int, uint, bool, vector2 to vector4), sorted by name |
| `nodes` | `id` (`n<number>` for new nodes), `kind`, `position` [x, y], `group`, `settings` (keys sorted), `inputs` (port key to value, only values that differ from the port default) |
| `contexts` | `node` (a context node) and `blocks` (its block node ids in execution order), sorted by node |
| `edges` | data edges `{"from": [node, port key], "to": [node, port key]}`; a third number addresses a field (a vector component or a shape field, 0 to 63); into one input either one whole-port edge or one edge per field, never both; sorted by target |
| `flow` | flow edges `{"from": [node, slot], "to": [node, slot]}`, sorted |
| `tiers` | per budget row and node: `row` (desktop, low, mobile, web), `node` (an Initialize or an output), `settings` |
| `next_id` | the number of the next `n<number>` id |

The key editor (chapter 14) reads curves and gradients directly from `PortValue`. It writes a property default through `vfxgraph.set_property` with field `value` and a free input through `vfxgraph.set_input` with its stable port key. A graph curve keeps its own time domain and key limit when displayed in the editor.

A value (an unconnected input or a property default) describes itself, so a node whose kind this engine does not know keeps its values: exactly one of `{"value": [numbers], "space": "local"}` (scalars, vectors, colours, matrices row-major, shape fields in order; `space` on position, direction and vector values, on shapes, whose position fields it places, and on dynamic values; exactly the type's component count, 1 to 16 numbers on a dynamic port), `{"curve": [[time, value, in tangent, out tangent], ...]}` (1 to 64 keys, times ascending), `{"gradient": {"colors": [[time, r, g, b], ...], "alphas": [[time, a], ...], "stepped": true}}` (1 to 8 keys each, times ascending in 0 to 1, linear colours) or `{"asset": "<reference>"}`.

Equal graphs write equal bytes. `Graph::write` writes nodes sorted by id, edges and flow sorted and deduplicated, setting keys sorted and every number canonical: an integer within 2^53 as an integer, every other number as the shortest text that reads back as the same float (`canonical_number`: 0.1f is written `0.1`, never `0.10000000149011612`). No time, machine name or absolute path enters the file. An asset reference is a 16-hex asset id or a relative path inside the graph's folder (`asset_reference_valid`: no leading `/`, no drive, no backslash, no `.` or `..` part).

Reading (`read_graph`, `load_graph`, `Graph::from_json`) checks every reference and rule and names the first problem, and changes its output only on success: node ids (1 to 64 of letters, digits, `_`, `-`) unique; a property name that is no other property's id; every known context in `contexts` and every known block in exactly one context that takes it; settings of known kinds against their specs (enum choices, integers, attribute and property names, asset references); inputs of known kinds against their port types; edges between existing nodes and port keys (and fields) of known kinds, one whole edge or one edge per field into an input, without a cycle; tier rows, nodes and keys; and the flow rules below. Integers go through `core::saturate_cast`. A document of a newer version is refused with both numbers ("jage-vfxgraph version 7 is newer than this engine reads (4)"), and a reader of a newer engine upgrades an older version in memory. Version 2 adds the outputs' look settings (`shading`, `texture`, `normal_map`, `brightness`, `smoothness`, `metallic`; "Outputs"): a version 1 document reads with their defaults and writes as version 4, and one that names them, or the output tier keys `flipbook_blend` and `shading`, is refused ("setting shading: version 2, the document is version 1"); a fragment of any supported version pastes. Version 1 drops both unused output switches on import. Version 2 refuses both switches. Version 3 takes `motion_vectors` and upgrades both older versions with motion off. Version 4 adds six-way smoke lighting (`positive_lightmap`, `negative_lightmap`, `absorption`, `ambient` and `shading` `six_way` on quad and strip outputs and their tiers): a version 1, 2 or 3 document upgrades with their defaults and writes as version 4, and one that names them is refused ("setting absorption: version 4, the document is version 3"). `check(graph, error)` runs the same checks on a graph in memory.

Every version refuses a key it does not know, at every level, by name ("node: unknown key 'colour'"), and a key given twice: an addition to the format is a version step. The library is part of the version too: `inputs` hold only values that differ from the port default, so a changed default, port key or setting of a kind changes every stored effect, and such a change is a version step with an upgrade; `vfx.graph` pins the bytes of `library_json()` (`graph.library_is_pinned`) so it fails first.

A node of a kind the library does not have stays in the document, is written back unchanged and is reported by `validate` as `unsupported`; its outputs read their defaults. That holds for contexts too: a context of an unknown kind (an output the converter has no row for) keeps its place in `contexts` and its blocks, takes tier overrides without a key check and feeds the flow rules nothing. So a partly converted graph opens and shows what is missing.

### Port keys

Inputs and edges address ports by a stable key, never by position. A kind's static ports have their name as key; the ports that follow settings keep one key per role, whatever the settings insert before them: `value` (the attribute value of `SetAttribute` and `SetSpawnEventAttribute`, the output of `GetAttribute`, `Property` and `Inline`), `min`, `max`, `blend`, `curve`, `curve_x` to `curve_w`, `gradient`, `speed_range`, `sample_time`, `map`, `value_scale`, `value_bias`, `index`, `relative`, `up`, `position`, `front`, `out`; a sub-graph node's inputs are keyed by the sub-graph's property ids and its outputs by the names of its `SubgraphOutput` entries. The display name may differ (`Property`'s output is named after its property, `SetAttribute`'s value after its attribute). `port_rules()` and `library_json()` list, per kind that follows its settings, every key with its direction, its type and the settings that make it; a converter computes a node's ports from them or asks `node_ports`.

### Limits

`check` holds every document, read or edited, to: at most 65 536 nodes, 262 144 edges, flow edges and tier overrides, 1024 properties and 256 custom attributes; a graph name of at most 256 bytes, a node kind of 1 to 64, a group title of at most 256, a property name of 1 to 128 and a category of at most 128; ids of 1 to 64 letters, digits, `_` and `-`, port keys the same with `.`; data edges at most 256 operators deep into a node (`kMaxDataDepth`, checked by the compiler); a strip system's `strip_count` times `points_per_strip` at most 16 777 216 (an error at the Initialize, the capacity clamped); at most 16 numbers a value, 64 curve keys, 8 colour and 8 alpha keys, slots 0 to 15, fields 0 to 63. At draw time an `OutputMesh` holds its particles times its mesh's vertices to at most 4 194 304 and times its indices to at most 33 554 432 per output and view (`kGraphMeshVertexLimit`, `kGraphMeshIndexLimit`, `vfx.hpp`): 256 MiB of 64-byte vertices (320 MiB of the view's arena, which keeps a quarter more) and 128 MiB of indices, every product below 2^32. An output above either draws nothing and warns once with its entity, the particle count, the mesh's two counts and the limits ("Mesh outputs").

## Contexts and flow rules

| Context | Flow inputs | Flow outputs | Main settings |
|---|---|---|---|
| `Event` | 0 | 1 | `name` (`OnPlay`, `OnStop` or a script's event) |
| `Spawn` | 2 (start, stop) | 1 | loop duration, loop count, each `infinite`, `constant` or `random`, and delays before and after, each `none`, `constant` or `random`, with the ports of their values |
| `GPUEvent` | 1 | 1 | port `count` per event |
| `Initialize` | 1 | 1 | `system`, `capacity`, `space` (local, world), `bounds` (fixed, recorded), `path` (auto, cpu, gpu), `data` (particles, strips with `strip_count` and `points_per_strip`), `max_lifetime_mode` (derived, authored) with port `max_lifetime` |
| `Update` | 1 | 1 | `update_position`, `update_rotation`, `age_particles`, `reap_particles` |
| `OutputQuad`, `OutputMesh`, `OutputStripQuad` | 1 | 0 | `motion_vectors` (quads only), `material`, `blend`, `sort`, `soft` (port `soft_distance`), `orientation`, flipbook size and blend, `shading` (`unlit`, `lit`, `six_way`, the last on quads and strips), `texture`, `normal_map`, `positive_lightmap`, `negative_lightmap`, `brightness`, `smoothness`, `metallic`, `absorption`, `ambient`, sorting layer and order; ports for the size limits on screen |
| `OutputEvent` | 1 | 0 | `name` |
| `SubgraphBlocks` | 0 | 0 | the one context of a block sub-graph |

The flow rules, checked by reading and by every edit: an `Event` or a `Spawn` feeds `Spawn`, `Initialize` or `OutputEvent`; a `GPUEvent` is fed by trigger blocks (`TriggerEventOnDie`, `TriggerEventOnCollide`, `TriggerEventRate`, `TriggerEventAlways`, each with one flow output) that sit in an `Update`, and feeds one `Initialize`; an `Initialize` takes CPU spawn events or GPU events, never both; one `Initialize` feeds at most one `Update`; outputs hang under the `Update`, or under the `Initialize` when the system has no `Update`; an `Update` and an output have one parent; no context feeds itself and no chain of spawns or GPU events returns to where it started. Missing links are not errors of the document (an editor adds a context before it connects it); `validate` reports a system without a spawner or an output and a context without a parent as warnings. `systems(graph)` lists each system: its `Initialize`, its `Update`, its outputs and its spawners.

## The library

`node_kinds()` is the table of every context, block and operator: kind, title, category, class, the contexts a block may sit in, input and output ports with types and defaults, settings with kind, choices and default, flow slots, `cpu_form` and whether the ports follow the settings. `library_json()` writes it with the port types, the standard attributes and the budget rows (`"format": "jage-vfxgraph-library"`): the machine-readable library a converter maps into. The families: attribute blocks (`SetAttribute`, `AttributeFromCurve`, `AttributeFromMap`, `InheritSource`, `SetSpawnEventAttribute`), spawn blocks, position shapes (sphere, circle, cone, box, oriented box, line, torus, sequential line, circle and grid, mesh, skinned mesh, signed distance field, point cache, depth buffer), velocity, forces, collision and kill, triggers, output blocks (`Orient`, `CameraFade`, `FlipbookPlayer`, `ShaderGraphProperty`), math, vector, random and noise, sampling, context values (`Property`, `GetAttribute` among them) and sub-graphs (`Subgraph`, `SubgraphBlock`, `SubgraphOutput`).

Port types: float, int, uint, bool, vector2 to vector4, color, the spaced types position, direction and vector (a vector3 written in the system's space or in the space its value names), matrix4, curve, gradient, texture2d, texture3d, cubemap, mesh, point_cache, the shapes sphere (center, radius), box (center, size), oriented_box (center, angles, size), cone (center, angles, base_radius, top_radius, height), torus (center, angles, major_radius, minor_radius), line (start, end), plane (position, normal) and circle (center, angles, radius), whose fields are sub-ports (`port_fields`), and dynamic, the operand type the compiler resolves from the links. `convertible(from, to)`: equal types, any of the numeric types other than matrix4 into another (a scalar is broadcast, a vector truncated or extended, a link between spaces gets its conversion), dynamic with any numeric type; curves, gradients, assets and shapes only into their own type.

The ports of `SetAttribute`, `AttributeFromCurve`, `AttributeFromMap`, `SetSpawnEventAttribute`, `GetAttribute`, `Property`, `Inline`, `Orient`, `ShaderGraphProperty`, `Swizzle`, the sub-graph nodes and `SubgraphOutput` follow their settings: `node_ports(graph, node, ports, error, resolver)` returns them (for example `SetAttribute` of `color` with `random: uniform` has `min` and `max` of type vector3, plus `blend` with `composition: blend`); "Port keys" above has the rules. Every kind with a `composition` setting gets a `blend` input (float, default 0.5) when composition is `blend`. Sub-graph nodes resolve through a `SubgraphResolver` that maps the `graph` setting to a loaded sub-graph: its exposed properties are the inputs, the `outputs` setting of its `SubgraphOutput` node (`name:type;...`) the outputs.

Standard attributes (`standard_attributes()`, in this order, which the layout of part 2 follows): position, targetPosition (position), velocity, direction (vector), age, lifetime (float), alive (bool), size (float), scale, pivot, angle, angularVelocity (vector3), color (vector3, linear), alpha, texIndex, mass (float), axisX, axisY, axisZ (vector3), and read only particleId, seed (uint), spawnCount, spawnTime (float, Initialize only), spawnIndex (uint, Initialize only), stripIndex, particleIndexInStrip, collisionCount (uint), collisionPosition (position) and collisionNormal (direction).

## Editing

`graph_tools.hpp` has one function per edit, and the editor panel and its CLI and MCP twins call them: `add_context`, `add_block`, `move_block`, `add_node`, `remove_node` (a context takes its blocks, every removal its edges, flow edges and tier overrides), `move_node`, `move_nodes` (a drag of a selection, one edit), `set_group`, `connect` (by port keys; a whole-port edge replaces every edge into the input, a field edge replaces the whole-port edge and the edge into its field; refuses types that do not convert, missing ports and fields, and cycles), `disconnect`, `connect_flow`, `disconnect_flow`, `set_input` (null, or a value equal to the port default, removes the stored value), `set_setting` (null removes it; inputs and edges stay on their port by key, and those whose key the new settings no longer have, or whose type no longer fits, are dropped), `add_property` (ids `p<number>` above the highest, never reused), `remove_property` (refused while a `Property` operator reads it), `set_property` (name, value, range, hdr, exposed, category), `move_property` (the blackboard's order), `add_attribute`, `remove_attribute` (refused while a node names it) and `set_tier`. A new graph comes from `new_graph(name, kind)`; a block sub-graph starts with its `SubgraphBlocks` context. `connect`, `set_input`, `set_setting` and `apply_edit` take a `SubgraphResolver`, so sub-graph nodes are wired, given values and pruned like any other node; without one their ports are unknown and those edits are refused by name. A canvas note is a node of kind `Note` (settings `text`, `width`, `height`; no ports, the compiler skips it), a group the `group` title of the nodes in it.

### Copy, paste and duplicate

`copy_nodes(graph, ids, fragment)` writes a fragment (`"format": "jage-vfxgraph-fragment"`, `version`, `graph` a document of the copied nodes, `loose_blocks`): the nodes, a copied context with all its blocks, the edges and flow edges among the copied nodes, the properties their `Property` operators read and the custom attributes they name. `paste(graph, fragment, dx, dy, context, ids)` gives every node a new `n<number>` id, moves it by (dx, dy), puts blocks copied without their context into `context` (empty: the context they came from, refused when the graph has none of that id), maps each property by name and type and requires each attribute with its type, and refuses the paste naming the first property or attribute the graph lacks; `ids` are the new ids in the order of the fragment's nodes (sorted by their old ids). `duplicate(graph, ids, dx, dy, made)` is both in one edit. A fragment of one graph pastes into another.

Every edit works on a copy, puts it into the canonical order and commits it only when `check` passes: a refused edit returns false, names its reason and leaves the graph byte for byte as it was. A successful edit leaves a document that reads back to the same bytes.

`apply_edit(graph, op, result, error)` takes one operation as JSON, `{"op": "<name>", ...}`, and `edit_ops()` lists the names with their argument keys (`?` marks the optional ones):

| op | Arguments | Result |
|---|---|---|
| `add_context` | `kind x? y? settings?` | `id` |
| `add_block` | `context kind index? settings?` (index -1 or absent: the end) | `id` |
| `move_block` | `block context index?` | |
| `add_node` | `kind x? y? settings?` | `id` |
| `remove_node`, `move_node`, `set_group` | `node`, `node x y`, `node group` | |
| `move_nodes` | `nodes dx dy` | |
| `connect`, `disconnect` | `from to` as `[node, port key]` or `[node, port key, field]`; `to` | |
| `connect_flow`, `disconnect_flow` | `from to` as `[node, slot]` | |
| `set_input`, `set_setting` | `node port value` (port: the key), `node key value` | |
| `add_property`, `remove_property`, `set_property`, `move_property` | `type name`, `property`, `property field value`, `property index` | `id` for add |
| `add_attribute`, `remove_attribute` | `name type`, `name` | |
| `set_tier` | `row node key value` | |
| `set_name` | `name` | |
| `copy_nodes` | `nodes` (changes nothing) | `fragment` |
| `paste` | `fragment dx? dy? context?` | `ids` |
| `duplicate` | `nodes dx? dy?` | `ids` |
| `batch` | `ops`: operations applied in order as one edit, all of them or none; inside it `"$k"` is the `id` operation k made, `"$k.i"` the i-th of its `ids` and `"$k.fragment"` its fragment, anywhere in a later operation | `results` |

Undo and redo hold documents: an editor keeps the canonical bytes before each edit.

## Tiers

A tier override changes what a graph adds on one budget row of chapter 31 ("Budgets"), whose numbers hold for graphs and modules together: on an `Initialize`, `capacity` (1 to 16 777 216), `spawn_scale` (0 to 1000) and `enabled`; on an output, `enabled`, `max_size_on_screen` (a fraction of the screen that caps the output's port of that name), `sort`, `soft`, `flipbook_blend` and `shading` (`unlit`, `lit` or `six_way`): the levers against overdraw of "Outputs", "Tiers and overdraw". A secondary system such as embers is off on `low` with `set_tier(graph, "low", init, "enabled", false)`.

## Validation

`validate(graph, options)` returns every issue, sorted by node, each with its node id and, where it is about one, the input or output `port` key, the `field` and the `setting`, so a panel marks the pin or the edge: `error` (a failed check, a type mismatch on an edge, a write to a read-only attribute, an attribute read in a context that does not have it and a source attribute read outside an Initialize (an operator counts for every context its values reach through its consumers), an unresolved sub-graph when a resolver was given), `unsupported` (a kind the library does not have), `no_cpu_form` (a node of a kind without a CPU form, on a row without the GPU path, `options.profile` mobile, web, ios or android, or in a system with `path: cpu`, an operator when its values reach one of that system's contexts) and `warning`. `has_errors` is true for an error or an unsupported node, and `issues_json` writes the list as JSON (`kind`, `node`, `message`, and `port`, `field`, `setting` when set). The kinds without a CPU form are `AttributeFromMap`, texture, cube map and signed distance field sampling (`SampleTexture2D`, `SampleTexture3D`, `SampleCubemap`, `SampleSdf`, `PositionSdf`, `ConformToSdf`, `CollideSdf`), `SampleSceneDepth`, `SampleSceneColor`, `PositionDepth` and `VectorFieldForce`; the depth-buffer collision takes `WorldCollider` on the CPU form, as the module path does.

### Scene Wind

The operator `Scene Wind` (`SceneWind`, a context value) answers the scene's wind at a position: `velocity` in the world, horizontal, in m/s, with the gust front that stands there (chapter 38, "Gust fronts"), and `gust`, the front's share from 0 to 1 (0.46 between the fronts, 0.5 in a steady wind). Read `position` into it and feed `velocity` to a `Force` block in the mode `relative`, and leaves, dust and petals lift when the front reaches them and settle behind it; feed `gust` to a spawn rate or a size and an effect starts with the front. The field's rows and the ground's lee or ridge at the effect come from the frame, the front from the particle's own place, by the same function in both forms: `weather::gust_share` on the CPU, `gusts.slang` on the GPU. A world without a Weather gives the default wind of 5 m/s towards 30 degrees, steady. Test: `vfx.graph_ops` `scene_wind_carries_a_front_past_the_particles`.

## Compiling

`compile(graph, options, program)` lowers an effect to one `Program`: the frame section, the property block, the tables, the spawners and one `SystemProgram` per Initialize. It returns false when an issue is an error or an unsupported kind; the program then holds what compiled, so a preview shows the rest. `program.issues` holds `validate`'s issues and the compiler's, each by node.

Passes:

1. Sub-graphs are inlined through the `SubgraphResolver` of `CompileOptions` (an unresolved one is an error at its node): the nodes of an operator sub-graph join with ids `<host>.<id>`, its `Property` operators are replaced by what feeds the host's input of that property (an edge, or the stored or default value as an `Inline` node), the host's outputs by what feeds its `SubgraphOutput`; a block sub-graph's blocks take the host's place in its context and must sit in that context. A host nested 64 levels deep (a sub-graph that includes itself) is an error at that host and is dropped as an unresolved one is; any number of sub-graph uses side by side inlines, and an inlining that would pass 65 536 nodes stops with an error at its host. Dynamic ports take the shader graph's rule (chapter 21): the smallest connected width other than 1, a float unless every connected operand is an integer type; narrowing truncates, widening pads with 0 and a final 1 for a colour or vector4, a scalar repeats. A spaced value meets its input's space through `transform_position`, `transform_direction` or `transform_vector` with the frame's matrices.
2. Rate classes, in one pass in topological order over the data edges that also measures each node's depth: a node deeper than `kMaxDataDepth` (256 operators on the longest path into it) is an error at its id and nothing is lowered. A node is constant (no input that changes), frame (properties, time, camera, the effect's matrices, mesh and point cache sampling, a `Random` of mode `per_component`, which draws from the system seed in every section) or particle (attributes, `AgeOverLifetime`, a per-particle `Random`, and every kind without a CPU form: texture, cube map, signed distance field and scene sampling run where the particles run, never in the frame section the CPU evaluates, and such a node feeding a spawn, context or GPU event input is an error at its id). Operations with only constant arguments fold at compile time (arithmetic, comparisons, logic, bit operations, conversions, swizzles, vector products and lengths; `sin`, `cos`, `exp` and `pow` through `core::detmath`), except a division by zero, a square root of a negative and any result that is not finite; integer `add`, `sub`, `mul` and `neg` wrap at 32 bits as the run time does. `mod`, `exp2`, `log`, `log2`, `log10`, `tan`, `asin`, `acos`, `atan`, `atan2` and `smoothstep` do not fold. Frame expressions are evaluated once a frame in the frame section and reach the particle sections as `load_frame` of a frame value in the property block. A particle value where no particle exists (a spawn block's or a context's input) is an error at the node that reads it. Equal operations are made once per section.
3. Attribute liveness: an attribute takes state when the Initialize or the Update writes it and the Update or an output reads it before writing it; the rest are locals of their section, and a read of an attribute nothing writes is its default as a constant. The layout packs the stored attributes into float4 rows, standard ones in the order of `standard_attributes()`, then custom ones by name, each into the first row with room for its width. The Initialize stores every stored attribute (its value, or its default), the Update the ones it wrote. A system with a lifetime keeps `age` as state, so the bounds see every change the Update makes to it. The Update ends with the implicit steps of its settings: `position += velocity * dt` when something writes velocity, `angle += angularVelocity * dt` likewise, `age += dt` when the system has a lifetime or something reads age, and `kill(age >= lifetime)` when the system has a lifetime; `TriggerEventOnDie` fires after that kill.
4. Bounds (`bound_program`, `src/graph_bounds.cpp`): intervals over the sections with properties bounded by their `range` (unbounded without one), random values in [0, 1], curves and gradients by the extremum of their keys (`Table::bound`, the keys and every Hermite segment's extrema, not only the 32 samples; a table a property feeds is unbounded, as an entity may override it), time unbounded above. A system's `max_lifetime` is the upper end of what its Initialize stores into `lifetime`, widened by what its Update stores when that grows, plus the depth of a negative start age (`hi(lifetime) - min(0, lo(age))`). `clamp(x, lo, hi)` spans `min(max(x, lo), hi)` at both ends. An Update that writes `age` other than by adding a value whose lower end is 0 or more (a `SetAttribute` of age, a negative `lifetime_loss`) is an error at the writing block, and one with `age_particles` off and `reap_particles` on is an error at the Update with `setting` `age_particles`: those particles live without end. No upper end is an error at the Initialize with `setting` `max_lifetime_mode`: give the values a range, or set `max_lifetime_mode` to `authored`, which clamps every stored lifetime to the port `max_lifetime` with a `min`. A system without a written lifetime, without an Update or without `reap_particles` is immortal. The effect's stop bound is the longest of each spawner's span (its start spawns' spans, the delay before, loop count times the longer of loop duration and the single bursts' delays plus the delay after; an infinite loop, a script event or an immortal system make it infinite) plus the longest chain of `max_lifetime` through the GPU events from the systems it spawns.
5. The program: per section, straight-line operations in SSA form (the result of op i is register i), no branches (`select` and the alive mask, `kill` and `cull`), each with a result type (a base and a width of 1 to 16 lanes), argument registers, two immediates and the node it came from. Dead operations are removed. Curves and gradients become tables of 32 samples at t = i / 31 (a gradient as linear RGBA), deduplicated. The property block lays out the properties first fit in float4 slots (a curve or gradient property as its table), then the frame values.

The derivation: `derivation_key(graph, options)` is the SHA-256 content hash of the document's bytes, `kCompilerVersion` and, sorted by reference, the bytes of every sub-graph the resolver gives (transitively), so a changed sub-graph changes the key, and `Program::write()` (`"format": "jage-vfxgraph-program"`) writes the constants, assets, property block, frame section, tables, spawners, systems with their layouts, sections, outputs, events, bounds and tier overrides, the stop bound and the issues. Equal documents give equal bytes; a document read from shuffled JSON gives the same bytes. `JAGE_VFX_GRAPH_DUMP=<file>` makes `vfx.graph_compile`'s first case write its program there for reading.

The operations (`opcode_table()`: name, argument counts, the rate of the result, whether the compiler folds it, whether it has a CPU form). Each has one Slang text ("The GPU form") and one interpreter function ("The CPU form"); `random` is `hash32(seed, channel)`'s 24 high bits over 2^24 in both forms.

| Group | Operations | Arguments and immediates |
|---|---|---|
| Values | `const`, `load_property`, `load_frame`, `asset_handle`, `load_attribute`, `store_attribute`, `load_source`, `load_alive` | `imm`: the constant, property, frame value, asset, layout slot or source attribute; `store_attribute` takes the value |
| Particle state | `kill`, `cull` | a bool: kill ends the particle, cull hides it in this output |
| Context | `delta_time`, `total_time`, `particle_total_time`, `system_seed`, `particle_id`, `particle_seed`, `spawn_index`, `spawn_count`, `spawn_time`, `strip_index`, `index_in_strip`, `local_to_world`, `world_to_local`, `view_matrix`, `camera` | none; `camera`'s `imm` is the field of `MainCamera`'s outputs in order |
| The wind | `gust_row`, `scene_wind` | `gust_row`'s `imm` is the row, 0 to 5 those of the gust field and 6 the ground's exposure at the effect; `scene_wind` takes a position in the world and the seven rows, four lanes: the velocity and the front's share |
| Arithmetic, per lane | `add` to `atan2`, `cmp_eq` to `cmp_ge`, `and`, `or`, `xor`, `not`, `select`, `bit_and` to `shr` | operands of the result's type; `select` takes a bool first |
| Shape of values | `convert` (`imm` 1: pad the last lane with 1), `slice` (`imm` first lane), `insert` (`imm` first lane, `imm2` width), `construct`, `swizzle` (`imm` two bits a lane) | |
| Vectors | `dot`, `cross`, `length`, `normalize`, `distance`, `rotate_2d`, `rotate_3d`, `look_at`, `transform_position`, `transform_direction`, `transform_vector` | the transforms take the matrix first |
| Random and noise | `random` (seed register, `imm` channel), `random_direction` (two randoms), `noise` (coordinate, frequency, octaves, roughness, lacunarity; `imm` type and dimensions: value 0, gradient 1, cellular 2, dimensions in bits 4 to 7; four lanes: value and derivatives), `curl_noise` (the same plus amplitude), `field_noise` (position, oriented box, frequency, octaves, roughness, lacunarity; `imm` type) | |
| Tables and samplers | `sample_curve`, `sample_gradient` (t; `imm` table), `sample_texture_2d`, `sample_texture_3d`, `sample_cubemap`, `sample_map` (`imm` sample mode), `sample_mesh`, `sample_skinned_mesh` (`imm` vertex, edge, surface), `sample_sdf`, `sample_point_cache`, `sample_scene_depth`, `sample_scene_color`, `sample_vector_field` (`imm` 1: signed) | handles first; the outputs of a sampler with several are one register sliced |
| Fused blocks | `sample_shape` (shape, arc, thickness, three randoms or sequencers; `imm` shape sphere 0, circle 1, cone 2, box 3, oriented box 4, line 5, torus 6 with bit 8 the cone's volume height; `imm2` placement surface 0, volume 1, thickness_absolute 2, thickness_relative 3, the thickness a constant 0 for surface and volume; the box shapes take randoms for `spawn: custom`, having no sequencer), `sequential` (index and the block's ports; `imm` line, circle, grid; `imm2` wrap), `position_mesh`, `position_skinned_mesh` (handle, index; `imm` vertex 0, edge 1, surface 2), `position_point_cache` (handle, index), `position_sdf`, `position_depth` (seven lanes, the last 1 when culled); each position op gives six lanes, position then direction | |
| Fused update | `collide` (position, velocity, shape, [bounce, friction, radius, random], dt, handle; `imm` plane 0, sphere 1, box 2, cone 3, signed distance field 4, depth 5; `imm2` bit 0 inverted, bit 1 rough; ten lanes: position, velocity, normal, hit), `inside` (shape, position; `imm` 1 sphere, 2 box), `conform` (position, velocity, shape, [attraction speed, force, stick distance, stick force], dt, handle; `imm` 1 signed distance field), `orient` (position, velocity, two vectors, the camera position in the system's space; `imm` fixed axis 0, look at 1, advanced 2; `imm2` axes; nine lanes), `camera_fade` (position, the camera position in the system's space, [fade in, fade out]) | |
| Effects | `trigger_event` (count, condition, the child's source attributes; `imm` the event), `write_record` (position, color, alpha, size, scale, angle, velocity, texIndex, pivot, axisX, axisY, axisZ, visible; `imm` 1 world space) | |

What a context's own ports and settings carry reaches the program unchanged: `SystemProgram::settings` and `inputs` (frame registers of `bounds_center`, `bounds_size`, `max_lifetime`), `OutputProgram::settings`, `inputs` and `alignment` (an expansion alignment from the output's `orientation` or an `Orient` block, or `axes` when the record carries `Orient`'s axes), `SpawnProgram` with its blocks' frame registers, start and stop sources and targets, and each system's tier overrides.

## The GPU form

`generate_gpu(graph, program, system, out)` (`include/jage/vfx/graph_gpu.hpp`, `src/graph_slang.cpp`, strict code in `jage_vfx_stop`) turns one system of a compiled program into one Slang compute program, `GpuProgram::source`, whose hash names its file `vfx/vg_<hash>.slang` in the shader cache (`write_graph_program`; the folder is one of the shader roots a compile's source may lie in, chapter 07). The text is engine-made only: its first line names `kGpuFormVersion` and `kCompilerVersion`, so a change of the generator or the compiler changes every hash, and no name of the document (the effect's, a system's) enters it, so a renamed effect shares its programs and no text of a document can end a comment or reach the compiler. Equal sections give equal text; the capacity is read from the frame header, so the rows of a tier that change only capacities share their programs. It imports `vfx_sim` (`engine/shaders/library/vfx/vfx_sim.slang`), the module of the functions the module path's `vfx_particles.slang` also imports: the hashes and the value noise of `curves.hpp`, the table samplers, the emitter transforms and the floating origin's shift, the depth collision, the record writer and the live words, and one function `vg_<operation>` per operation that is more than an expression. That module is the operations' specification: the CPU form's interpreter computes the same.

A program has one function per section, `vg_initialize`, `vg_update` and `vg_output<k>`, over a `VgParticle` (the state rows of the slot, the alive flag, the serial, the seed and the spawn values), and the entries `csSimulate` and `csSimulateLive` (the second also writes the live words the compaction counts), one thread a slot in groups of 64. Per slot and frame, with `capacity`, `first_serial`, `spawn` and `seed` from the frame header:

- slot `i` is born when `k = (i + capacity - first_serial % capacity) % capacity < spawn`: `particleId` is `first_serial + k`, `seed` is `hash32(system seed, particleId)` (the two-argument hash of `curves.hpp`), `spawnIndex` is `k`, `spawnCount` is `spawn`, `spawnTime` is `dt (k + 0.5) / spawn` and `particle_total_time` the frame's total time less `dt` plus `spawnTime`. Its rows start at 0, it runs the Initialize, then the Update in the same frame with the same `dt`, then the outputs.
- an older slot runs the Update when its alive word says so, with `particleId = newest - ((newest % capacity + capacity - i) % capacity)` for `newest = first_serial + spawn - 1`; a world-space system's stored attributes of the position type move by the floating origin's shift as points and those of the direction and vector types as vectors, once, before the Update.
- every slot writes each output's record and, from `csSimulateLive`, its live word; a dead or culled particle's record has no live flag.
- the alive flag is a lane of the slot's own state: the first free lane of the layout, or a row of its own (`GpuProgram::alive_row`, `alive_lane`), so no two threads write one float4 of state.

Parameter buffers (seven of the engine's twelve, eight with GPU events, two more with the samplers' `gSamples` and `gColor`, "Samplers"): `gFrames` (one `GraphFrame` per instance, 27 float4: capacity, first serial, spawn and system seed; rows, outputs, the shift, depth and colour flags and the depth row; the frame's seconds and total seconds; the sampler index, phase, source base and rows to clear, then the state, event, property and record offsets, the local-to-world columns; the shift's rows; the last frame's depth camera with its far and near planes; the world-to-local columns; the last frame's colour: width, height, words a row and its format), `gProps` (the property block: float4 slots, float lanes as floats, int, uint and bool lanes as their 32-bit patterns, a value wider than 4 in whole slots from lane 0; the frame section's values, which the CPU evaluates once a frame), `gTables` (every table of the program in order, `gpu_tables`, each sampled linearly between its 32 samples), `gState` (per slot `rows` float4), `gParticleRecordsOut` (per output `capacity` records of 4 float4 and a live word a slot, `GpuProgram::output_base`, so each output is a records range of its own), `gDepth` (the depth history for `collide` against the depth buffer, tested in world space: a local system's points through its local-to-world matrix, a world system's as they are) and `gSource` (the frame's spawn events, `gpu_sources`: a header with the event count and the rows per event, then per event its first spawn index, its count and one row per source attribute; spawn `k` reads the event whose range holds it, zeros without one). Texture handles come from the property block ("The runtime", "Textures"): `sample_texture_2d` reads `sample_bindless_level` at its explicit level with the sampler of `GraphFrame.more.x` (the texture store's clamped trilinear one), `sample_map` loads the texel its mode picks (`vg_texture_map`: index and sequential wrap over the texels row by row, relative scales [0, 1] to the last texel, random takes the texel under [0, 1)), and a program that samples imports `bindless`; the handles are the textures' indices in the global range, so every bindless window reads them. The sampler and texture words (2D, 3D and cube, "Samplers") use frame zero of the dispatch. Instances with different handles or samplers run in separate dispatches on all profiles, and so do instances with another `gSamples` buffer (sets uploaded with the frame stay with their instance) or colour binding. A system's state and records stay under 2^28 float4 each and a system has at most 63 outputs (`kMaxGpuVectors`, `kMaxGpuOutputs`; above, an error at the Initialize), so every index is a 32-bit one and every output's draw has a key of its own.

The record: position and roll, size times scale and the packed colour and alpha, velocity and `texIndex`, the rotation about x and y and the flags; positions and velocities into world space for a local system; `angle` in degrees becomes radians, and an output whose orientation is `axes` takes its rotation from `axisX`, `axisY` and `axisZ` (`vg_axes_euler`, the order of mesh particles' Euler angles). An output's alignment selects the expansion's: `face_camera_plane` the view, `face_camera_position` facing, `along_velocity` velocity, `axes` the record's rotation, `fixed_axis` the rotation's y to the view's camera. The record's last word is the output's pivot offset (`pack_pivot`, "Outputs"), and an output of `axes` expands its quads along the rotation the axes give (alignment 5), one of `fixed_axis` about the rotation's y towards each view's camera (alignment 6). The GPU expands `OutputQuad`, `OutputStripQuad` and `OutputMesh`, the mesh output from the same records ("Mesh outputs").

Graph noise uses Perlin's corner gradients and Worley's distance to the nearest feature point. For value and gradient noise, both forms use the cubic weight `t*t*(3 - 2*t)` and its derivative `6*t*(1 - t)` so the value and slope agree at a cell boundary. The same derivatives give the curl without extra samples on either side of the particle.

Semantics both forms share: `asin`, `acos`, `atan` and `atan2` are the engine's own `vg_asin`, `vg_acos`, `vg_atan` and `vg_atan2` (`asin_rule`, `acos_rule`, `atan_rule`, `atan2_rule` of `jage/vfx/graph_ops.hpp` on the CPU form), never the driver's: Vulkan allows 4096 ulps for `atan` and `atan2` and lets `asin` and `acos` inherit that, and lavapipe was 3610 ulps off in `asin`, 1307 in `acos`, 48 in `atan` and 51 in `atan2` (night 2026-12-15). Both forms use the same reduced intervals and polynomial coefficients ("Inverse angles"). Input to `asin` and `acos` clamps to [-1, 1] (NaN as 1), signed zeros pass through `asin` and `atan`, and `vfx.graph_ops` holds all four within 4 ulps of `core::detmath` on the CPU form. The other float functions stay the driver's within Vulkan's bounds: `sin` and `cos` 2^-11 absolute in [-pi, pi], `tan` inherited from them, `exp` and `exp2` 3 + 2|x| ulps, `log` and `log2` 3 ulps outside [0.5, 2] and 2^-21 absolute inside, `pow` inherited from `exp2(y log2 x)`, `sqrt` from `1 / inversesqrt` (2 ulps); a float function typed integer truncates back as `convert`; `lerp` is `a + (b - a) t`; `mod` of floats truncates (`a - b trunc(a / b)`), of integers is `%` with 0 for a zero divisor, as an integer division; `round` rounds half to even; `frac` is `x - floor(x)`; `normalize` keeps a zero vector; comparisons read lane 0; `convert` to uint clamps to [0, 4294967040], to int to the int range, then truncates; `shl` and `shr` by 32 or more give 0; `random` is `float(hash32(seed, channel) >> 8) / 2^24`; `random_direction` of u1, u2 is `(r cos a, r sin a, z)` with `z = 2 u1 - 1`, `a = 2 pi u2`, `r = sqrt(max(0, 1 - z^2))`. The fused operations (`vg_sample_shape`, `vg_sequential_*`, `vg_collide`, `vg_inside`, `vg_conform_sphere`, `vg_orient`, `vg_camera_fade`, `vg_noise`, `vg_curl_noise`, `vg_field_noise`, `vg_rotate_2d`, `vg_rotate_3d`, `vg_look_at`, `vg_transform_*`) are defined by their text in `vfx_sim.slang`: every shape's axis is +y (a circle and a torus lie in the xz plane, a cone rises along y), angles of shapes are degrees applied z, x, y; noise is a fractal sum normalised by its amplitudes, value in [-1, 1] with its derivatives, value and gradient noise on a hashed lattice blended by the cubic smoothstep, cellular noise `2 d - 1` of the nearest feature point's distance; a collision pushes the predicted point `p + v dt` out of the shape by its penetration and reflects the normal speed by the bounce and the tangent by one minus the friction.

With `data: strips`, the capacity is `strip_count` times `points_per_strip`. The spawn serial selects a ring in round robin order. An event uses the parent particle id modulo the strip count instead. A new point replaces the oldest in that ring when full. Read `stripIndex` for the ring and `particleIndexInStrip` for the offset from its oldest slot. Death leaves a gap. A change of parent system or particle id starts a separate run, even when both share one ring. Stretch covers each continuous run from 0 to 1. A tier capacity must divide evenly into at least two slots per strip. The compiler rejects a strip output on a particle system. `OutputStripQuad` joins consecutive live points with their own size, colour and alpha. Select stretch for a single texture along the trail or `repeat_per_segment` for a tile per link.

Operations without a GPU form are refused at their node and the system stays off the GPU form (`has_gpu_form`): the frame-only ones the compiler never puts into a particle section (`load_property`, `asset_handle`, `world_to_local`, `view_matrix`, `camera`, `gust_row`).

The renderer: a runtime submits a system's frame as a `GraphGpuUpdate` (`System::submit_graph_update`: the program, the spawn decision and live window, the frame's seconds, the system seed, the local-to-world matrix, the property block, the tables with their overrides, the spawn events, the floating origin's move and the world box). The source reports each update it simulated (`System::consume_graph_update`), and `System::update` drops only those: an update it did not simulate (its program's pipelines still made off the frame, the particle kernels not ready) stays and merges into the next one of its entity and system, its seconds and spawns added, its first serial kept, its spawn events before the new ones and its floating origin's move before the new one, as the module path's issued and consumed updates do; a system the GPU form cannot draw (no program, no output, a failed program) is taken and dropped. The particle source compiles a program's two entries at its first frame on the calling thread (`precompile_batch`) and describes their pipelines in the particle pipeline group, so play makes the pipelines off the frame as the kernels of chapter 31; a program no system ran for 600 renderer frames gives its pipelines back. It keeps per entity and system a state range and one range of the GPU records (released with its particles when the runtime submits no update for 8 renderer frames, so a runtime submits every update, drawn or not), batches the systems by program per update in `vfx-simulate` beside the emitters, and expands each output per camera that sees the box in `vfx-expand` as a GPU emitter's quads, compacted on hardware devices. A device that expands by vertex capture has no GPU form. `run_graph_probe(device, program, frames, result)` runs frames of one system on a device without a renderer (with a frame's floating origin's move and a depth history) and reads back the state and the records; `check_graph_program(program, target, profile, report)` compiles both entries for a target name.

In a built player with a shader request index (chapter 28), `write_graph_program` uses the generated program's cache name to find the compiled shader and skips writing the Slang file.

Builds: the shader census of the component `ParticleGraph` (`register_shader_census`, so it is listed for content that holds the component) walks every `*.vfxgraph.json` below the project folder (not `cache`, `builds`, `bin`, `obj` or dot folders), compiles each effect with its folder's sub-graphs, generates every system and queues both entries, so `jage build` precompiles them into the pack; a cache-only player that misses one records the request in `missing.txt` as every program does (chapter 07).

### Inverse angles

The graph evaluates an angle per particle. A short polynomial with unit slope at zero preserves small rotations. The CPU and GPU use the same reductions so an effect that switches between them keeps its direction. For `asin` and `acos`, use s = x for |x| up to 1/2. Above that, the double-angle identity for cosine gives acos(|x|) = 2 asin(s) with s = sqrt((1 - |x|)/2). This keeps the small angle near 1 accurate. For the subtraction from pi/2 or pi, add half the rounding excess of the float constant to the small correction before doubling.

For the nonnegative slope a, choose the nearest multiple n of pi/4 by the two boundaries sqrt(2) - 1 and sqrt(2) + 1. Subtracting that angle gives the slope a, (a - 1)/(a + 1) or -1/a. For `atan2(y, x)` use |y/x|. A negative x reflects n to 4 - n and negates the reduced slope before reconstruction. The sign bit of y supplies the final sign, including both zeros on the negative axis. At x = 0 return the signed right angle for nonzero y and 0 at the origin. Split pi/4 at the float whose low two significand bits are cleared so all five multiples of the high part are exact. Multiply this high part by (pi/4 - high)/high and add the residual to the polynomial correction first.

Fit f(s) - s by s^3 P(s^2) on 16,385 uniformly spaced points from 0 to 1/2 for asin and from 0 to sqrt(2) - 1 for atan. Use five and four coefficients respectively. Start at the mapped roots of the Chebyshev polynomial of degree one greater than the coefficient count, rounded to the nearest grid points. Solve for the coefficients and a common alternating error. Replace each point by the largest absolute error in its sign interval and repeat until the alternating error reaches 0.999999 of the maximum. Round the coefficients to float. The grid maxima before rounding are 1.53e-9 and 4.94e-9 radians. `vfx.graph_ops` checks the reconstructed angles against the double library over the unit interval, reciprocal slopes and all quadrants, including signed axes.

On the grid of 524,289 signed arguments plus small powers of two, the maximum absolute errors
in radians for `asin`, `acos`, `atan` and `atan2` fell from 1.633e-7, 3.006e-7, 1.391e-7 and 2.680e-7
to 1.202e-7, 2.120e-7, 1.019e-7 and 1.719e-7 respectively.

### Batching small graph systems

The Y dimension of a simulation dispatch selects an instance. A group has 64 lanes in X and one in Y.
All groups read the sampler and texture indices through frame zero, uniformly across the dispatch.
The renderer groups the same program, capacity, state and event pages, dependency level, depth and
live-word mode. It keeps a batch open per sampler and pair of table and texture hashes, and compares
the table bytes and texture words before sharing a batch. Different numeric property
values, spawn sources, seeds and transforms can share a dispatch. State pages hold up to 512 rings and
8 MiB, with a larger ring alone. The renderer clears reused slots before any event scan. Records, state,
properties, event vectors and sources have separate offsets. Each effect's event slice survives through
all its levels. A page changes to copy source once per adjacent set of counter reads.

The GPU probe accepts one or two sets of inputs in instance order, then parent-first program order.
The tests compare each range of state and output records byte for byte with its own single-instance run.
The second instance uses separate spawn sources, state, properties, events and records. The checks include
strip counters, depth collisions and a chain of three systems. The runtime test alternates two textures
and then two sets of curve samples across four instances and expects two dispatches in each case.

`Stats::graph_dispatches` counts simulation dispatches in the update. The profiler shows
`graph-dispatches`. One parent batch followed by one child batch takes five dispatches for a frame
without a reset. The graph_runtime test compares seven pairs to the CPU image with distinct seeds,
transforms and widths. It restarts one effect while the other six keep their rings and checks the
event and refusal counts.

Measured on M5 Pro, Metal, 320 by 180 at 60 updates per second. Each pair has 128 parent and 128 child
slots, a full burst and an always trigger. The times are mean GPU milliseconds over the last 16 of 32
frames for the two compute passes. They exclude rasterisation.

| Profile | Active pairs | Simulation before | Simulation after | Expansion after | Budget |
| --- | ---: | ---: | ---: | ---: | ---: |
| Desktop | 500 | 8.965 | 0.111 | 0.454 | 2 |
| Low | 256 | 5.095 | 0.030 | 0.116 | 3 |
| Low stress | 500 | 10.833 | 0.060 | 0.259 | separate measurement |

Desktop and Low use the shipping budgets. A pair counts as two emitters. Low admits 512 emitters.
Only the stress measurement raises the emitter limit to 1,024. It does not enter the acceptance result.

### GPU events

A trigger in Update writes a count and its source attributes to the effect's temporary storage buffer `gEvents`.
One parent slot owns each record. Its count is zero unless the trigger fires. The GPUEvent count multiplies that
count. For each child the records follow parent system order, then slot order, then block order within a slot.

The renderer dispatches parents before their children. A group of 64 lanes reduces one block to a count and
a two-word mask. A scan writes block offsets and advances the child's serial by at most its capacity. Each
child finds its source by searching the offsets and walking the set bits of its block. An occupied slot
keeps its particle. The child draws from its whole ring, so its spawn count stays on the device.
The last state rows hold the ring counters and per-slot serial, alive and refused flags. A reduction
copies one row per child to a readback buffer. The profiler receives the live, event and drop counts
after the device frame fence, without waiting for the GPU. Use a scene with both systems to test GPU events.
The linked probe `run_graph_probes` takes the programs in parent-first order. The `vfx.graph_ops` comparison checks three systems through wrap, death, refused spawns and two triggers, including per-slot serials and the child counter row.

The graph runtime test compares a burst across two blocks with its CPU picture. The children inherit
their parents' positions and the ring takes 144 of the 182 requested spawns.

## The CPU form

The CPU form runs a compiled program in `jage_vfx` (RELAXED) through a batched interpreter: `execute` in `src/graph_ops.cpp` (`jage/vfx/graph_ops.hpp`) has one function per operation over batches of 64 particles, each register a block of its width times 64 words. Each computes what the GPU form's text computes: the operations that are an expression in the generator (`src/graph_slang.cpp`) follow that expression, the fused ones are line-for-line twins of their `vg_` function in `vfx_sim.slang` (`noise_octave` and its fractal, curl and field sums, `vg_sample_shape`, `vg_sequential_*`, `shape_penetration` and `vg_collide`, `vg_inside`, `vg_conform_sphere`, `vg_orient`, `vg_camera_fade`, `vg_axes_euler`), so the forms differ only by float arithmetic. The mesh, skinned mesh and point cache samplers and positions read the `ShapeMesh` a handle resolves (`StepInput::mesh`; `mesh_point` and `mesh_vertex`, the twins of `vg_mesh_point` and `vg_point_cache`, "Samplers"), and `collide`'s depth shape goes through the `WorldCollider` (`StepInput::world`), as the module path does. The texture, cube map, map, signed distance field, scene and vector field samplers have no CPU form and write zeros. A float function typed integer (a dynamic operator whose connected operands are all integers) computes in float on both forms and truncates back as `convert` does (`vg_to_int`, `vg_to_uint`; the generator emits it per lane). `vg_axes_euler` takes `vg_asin` and `vg_atan2`, the inverse trigonometric operators `vg_asin`, `vg_acos`, `vg_atan` and `vg_atan2` (their CPU twins are `asin_rule`, `acos_rule`, `atan_rule`, `atan2_rule`). The `atan2` operator and `vg_axes_euler` take `vg_atan2`, which answers an exact zero x itself (Metal's `atan2(-1, 0)` gave +pi/2 where the CPU gives -pi/2), and `vg_round` returns a float of 2^23 or more unchanged, as its `x + 0.5` is a tie there.

`make_plan(program, graph, options, plan)` prepares a compiled program to run: each section's registers placed (`plan_section`: an operation that reads no particle value is uniform, computed once a frame for all 64 lanes; the rest live in a batch's lanes), each system's state laid out as one array of `capacity` words per stored attribute component, the source layout of its spawns, the budget row's tier overrides (`options.row`: `capacity`, `enabled`, `spawn_scale` for the spawner, an output's `enabled` and `sort`) and the property block's defaults from the document. `set_property(plan, block, id_or_name, values)` writes one property into a copy of `plan.defaults`.

`step(plan, state, input)` runs one frame:

1. The property block, then the frame section once (its values written into the block).
2. Rings: a system that CPU spawns feed is a ring by serial as the GPU path's (manual 31, "Drawing"): a spawn takes only slots whose particles are dead for sure (the spawn's time plus the system's `max_lifetime`; an immortal system never recycles a slot and stops at `capacity`), the rest of a request is dropped and counted, and the window of earlier frames starts at the oldest spawn the frame began with. A system the GPU events feed is its whole ring.
3. Initialize and update all particles, newborn and older, once at their system's level. A spawner has level zero. Each child runs one level after its deepest parent.
4. Merge the triggers of all parents by system, slot and block index. A child consumes at most one ring per frame. A particle alive at the start owns its slot through that frame. A refused spawn consumes a serial, and its index counts in the total used by spawnIndex, spawnCount and spawnTime. The child reads the event's source attributes during Initialize.
5. The automatic path compares the largest linked capacity against the device threshold and respects explicit paths and the group budget. A tier override rebuilds the linked layout. Without compaction the GPU expands the entire child ring per view. The particle counter keeps the last completed count until the next frame fence.
6. Outputs: every enabled output writes the records of the live, visible particles oldest first into `OutputRecords` (records, particle ids, bounds), then sorts them: `distance` (far to near from the camera position, stable), `youngest_first` (reversed), `oldest_first` and `off` (as made), `auto` is distance for alpha and premultiplied blending and off for the rest. The records reach the expansion as CPU particles' do (manual 31, "Drawing"), by compute or by vertex capture, so a GL class and the mobile and web rows draw graphs through this form.

As on the GPU form, the frame's n spawns of a system take `spawnIndex` k and `spawnTime` `dt (k + 0.5) / n`, `spawnCount` n, `particle_total_time` the frame's total time less `dt` plus `spawnTime` in the Initialize; the particle seed is `hash32(system seed, particleId)` with the system seed `hash32(effect seed, system index)`, which the frame header of the GPU form carries. `state_hash` mixes every system's ring and the words of its live particles in slot order; `read_attribute` reads one stored attribute of one live particle. The state, the spawn lists and the work buffers keep their storage once they have grown: a frame allocates nothing per particle. The step is profiled as the zone `vfx.graph`.

`vfx.graph_cpu` (`engine/vfx/tests/test_graph_run.cpp`) holds: the interpreter follows the motion the program describes (velocity, gravity, the implicit position and age steps, 19 updates to 1e-4); the state takes one column per component, a full ring drops the rest of a request, dead slots return and the arrays and work buffers keep their storage over 50 frames; records carry the world position through the emitter matrix, the packed colour and the drawn flag, and a camera fade culls; distance sort draws far to near and youngest first reverses the ring; the batches on four workers give the same state hash and records as one thread for every fixture; GPU events spawn children at their parents in slot order and drop past capacity; a budget row's tier overrides set the capacity and switch a system or an output off; a property set by name reaches the particles; and every test effect (fire, smoke, sparks with collision and a GPU event child, orient with advanced axes, and the five of `graph_fixtures.hpp`) runs 60 frames with finite records.

`vfx.graph_ops` (`engine/vfx/tests/test_graph_ops.cpp`) walks the operation table: every row with both forms runs in one of the test effects (those of `graph_fixtures.hpp` and `g_rows`, every operator on particle values summed into a custom attribute so none folds or drops, bit operations into a uint attribute compared word for word, float functions of integer operands into uint attributes compared within one step, `atan2` at an exact zero x), and each of their systems runs on both forms, the CPU form's `step` and the GPU form's program through `run_graph_probe` with the CPU's frame values, spawns and seeds: after the birth frame the state of every live slot and every output's records agree within 1e-5, after 30 frames and after 130 frames with bursts in frames 0, 20, 40, 75 and 95 (older particles updating beside newborns, deaths by lifetime, recycled slots; not g_math, which adds a noise of the position to the velocity every frame and so grows any difference without bound) within 1e-3 (the forms' float functions drift apart along a path), the alive and live words, integer attributes and flags equal and colours within one level. The rows without both forms are named in its output.

`jage vfx bench --graph <file> [--particles n] [--frames n]` measures the CPU form: every system at `--particles`, spawning what dies, after the ring filled; it prints `graph_cpu_step_ms`, `graph_cpu_particles_per_ms` and `graph_cpu_us_per_10k` on the job system (wall time), and `graph_cpu_one_thread_us_per_10k`, the same frames on one thread in that thread's CPU time, which a loaded machine changes least.

## The runtime

An entity plays a graph effect with the component `ParticleGraph` (`components.hpp`, a client component, hashed): `asset` (a `vfx/<name>.vfxgraph.json`, tag `vfxgraph`), `playing` (the request Play sets and Stop clears), `play_on_awake`, `seed` and `auto_random_seed`, `simulation_speed`, `use_unscaled_time`, `stop_action`, `culling` and `overrides` (`ParticleGraphOverride`: the property's id, up to four numbers, and the asset of a texture, mesh or point cache property as an `AssetRef` of the tag `texture`, `mesh` or `point_cache`, so the Inspector picks it and asset users find it; the property's type is always the graph's). Curve and gradient overrides live in the optional hashed component `ParticleGraphCurves` (`curves`, `gradients`), added with the first one, so an effect without them carries none. `ParticleGraph` implies `ParticleStop` (the strict count) and the presentation component `ParticleGraphState` (the drawing's clock, play state, seed and play count, visibility, the LOD rate and the cut, the world bounds, and per system `ParticleGraphSystem`: alive, capacity, spawned and dropped this frame, the form, whether the row keeps it). The rings, the CPU form's arrays and the spawners' state of each effect live in the world's vfx `System` (`System::graph_runtime()`, `src/graph_system.cpp`), keyed by entity, so no component holds a vector of particles; they go with the entity or when it is disabled. Every field is in the generated schema, so the Inspector shows the component with an asset picker for `.vfxgraph.json` files.

### Bound graphs

`bind_graph(id, graph, references, subgraphs)` (`particle_graph.hpp`, `src/graph_asset.cpp`) compiles a document once and keeps it under its asset id as a `BoundGraph`: the document, the `Program`, its derivation key, `ok` and the first error when it does not compile (the runtime plays nothing of such a graph), the asset id of each `Program::assets` reference (16-hex references name themselves, paths go through `references`) and each system's GPU form (`generate_gpu`, null where a system has none). The same document with the same references bound again keeps the binding its readers hold. `bind_database_graph(db, id, error)` reads the file, resolves its sub-graphs by id or by a path inside the graph's folder and the paths its values name, and binds it. The document sink of particle assets (chapter 31, "Particle assets") does the same for every `ParticleGraph.asset` a scene names, and hands the renderer, in the same `bind_project_assets` call, every 2D, 3D and cube texture the graph names (literal values, texture property defaults and the document's texture overrides; `SinkDocument::textures`, bound with `bind_texture_asset`, which uploads a `.texture` file of a 3D or cube texture as it is stored, and kept by id with `Renderer::bind_asset_texture`). `bind_database_graph` also binds the meshes and point caches the graph names (`bind_sample_asset`; one that does not load is a warning and samples as none), and the sink those of the document's `mesh` and `point_cache` overrides. Where the document is read beside the frame (chapter 31, "Particle assets"), a graph's id is expected until its textures, meshes and materials are bound: a world without a simulation makes no plan for it until then, and a playing one keeps its plan. Strict code and the property setters read `resolve_graph(id)`: the bound graph, or the one the `GraphResolver` binds (`set_graph_resolver`; the script services register one, as for particle assets), so a rendered and a headless run write the same overrides; an id the resolver could not bind is not read again until the next bind of it. `unbind_graph` forgets a binding. The sink's textures are owned by the graph's asset with the binding's owner (`SinkDocument::owner_asset`), so `release_unused_assets` frees them once no scene names the graph. A texture a script sets that no scene named is bound by the renderer's particle source through the `GraphTextureBinder` (`set_graph_texture_binder`; the script services register one that reads their database and owns the texture as a scene asset, freed once no override names it), and an id that stays unbound is reported once and reads white. `document_texture_overrides`, `graph_textures` and `graph_sample_assets` give the sink a document's asset overrides (texture, mesh and point cache, all 64 bits of each id), a graph's textures and its meshes and point caches, chosen by the graph's property types. A mesh or point cache a script sets that no scene named is bound by the `GraphSampleBinder` (`set_graph_sample_binder`; the script services register one that reads their database), asked once per id; one that stays unbound is reported once and samples as none. The compile is strict (`jage_vfx_stop`), so every machine reads the same stop bound.

### Properties and events

`set_graph_property(world, entity, id_or_name, numbers)`, `set_graph_asset`, `set_graph_curve` and `set_graph_gradient` write the entity's override of an exposed property (refused with the reason for a property that is not exposed, of another type or another width), `clear_graph_property` removes it, `graph_property` reads the override or the graph's default and `has_graph_property` tells whether the bound graph exposes it; this is the C# `ParticleGraphs.SetFloat` family's surface. Each frame the property block starts from the defaults with the overrides over it; a curve or gradient override is sampled into a copy of the program's tables (`StepInput::tables`, `ExecFrame::tables` on the CPU form, `GraphGpuUpdate::tables` on the GPU form).

`send_graph_event(world, entity, name, attributes)` queues a CPU event for the next frame of the world's System, at most 256 an effect (the rest is refused and counted in `graph_events_dropped`); `OnPlay` comes with every start and `OnStop` with every stop, and a script cannot send either (Play and Stop move the strict count with them). If Stop and Play both arrive before the next update, the effect delivers `OnStop` before `OnPlay`. The restarted spawner emits its burst once in that update. An `Event` context of that name delivers it to its flow targets: a `Spawn` context's start (slot 0) or stop (slot 1), an `Initialize` (it spawns the event's `spawnCount`, 1 without one, with the event's attributes as the particles' `source` values) and an `OutputEvent`, which appears in `graph_output_events(system)` for that frame (entity, the output's name, the count, the attributes). A `Spawn` context with no start link starts at `OnPlay`, one with no stop link stops at `OnStop`.

### Spawners

Each frame, after the property block and the frame section (`graph::evaluate_frame`, which `step` also runs first, so the spawners read this frame's values through `graph::frame_word`), the spawn contexts advance in program order. A started `Spawn` waits its delay before once, then runs its loops: each loop spawns for its duration (the longer of `loop_duration` and its single bursts' delays) and waits its delay after; `loop_count` loops, then it stops. Durations, counts and delays are constants or random picks between their two inputs, per start and loop, from the effect's seed. Its blocks add to a fractional carry whose whole part spawns: `ConstantRate` (rate times seconds), `VariableRate` (a rate picked between its bounds, held for a period picked between its bounds), `SingleBurst` (its count once per loop at its delay), `PeriodicBurst` (its count every period), `SpawnOverDistance` (the distance its position moved times the rate per unit, while its speed reaches the threshold); `SetSpawnEventAttribute` sets an attribute of the spawn event (its value, or a pick between min and max, per component or not). The LOD rate scales every count, and the row's `spawn_scale` each system's. A spawn reaches the spawner's flow targets: an `Initialize` spawns it with the attributes of the event that started the spawner and those the blocks set, a `Spawn` starts or stops, an `OutputEvent` is reported. This is the arithmetic the compiler's stop bound takes (pass 4): the span of a spawner is its delay before plus loops times loop and delay after.

### Forms, budgets, culling and LOD

`System::update` runs the effects beside the emitters of chapter 31. Every system of an effect counts as one emitter: the `max_emitters` cut keeps the nearest of emitters and effects by camera distance until their systems fill it, and the rest are culled. The CPU particle budget is shared fairly among the emitters and CPU form systems that run: each effect adds at most the share and all together at most the room left. A system takes the GPU form when its `path` is `gpu`, or `auto` with a capacity of the row's `gpu_threshold` or more, its program has a GPU form, the renderer simulates on the GPU (`System::set_gpu`), the row has the GPU path and its capacity fits the GPU particle budget after the emitters; else the CPU form, so the mobile and web rows and GL classes run graphs on the CPU form. A system with an operation that has no CPU form (a texture sampler) wants the GPU form under `auto` below the threshold too. Systems connected by GPU events run on one form together. The largest linked capacity and any GPU request govern automatic selection. If an enabled member requires the CPU or does not fit the GPU budget, its connected systems take the CPU form. A child system disabled by its tier override does not pull its enabled parent or siblings back to the CPU form (nor does it pull an `auto` parent onto the GPU), whereas a disabled parent keeps its enabled child on the CPU form so the child never reads uninitialised GPU event slots. The form is decided once a plan and held while the effect plays, so another effect's cull never moves it. `Host::configure_vfx` sets GPU availability through `vfx::gpu_simulates` before frame 0 so `play_on_awake` effects select the GPU form from the first step. A device that stops simulating on the GPU moves playing systems back to the CPU form once, dropping their live particles and starting a new ring. A system decided while GPU simulation was unavailable promotes to the GPU form if `System::set_gpu(true)` arrives later only while it holds no live or spawned CPU particles yet; playing systems with live particles and effects advanced through `Simulate` keep their CPU form and particles. Linked systems resolve their group form together before any system resets.

A row's `spawn_scale` scales each spawn of a system with its fraction carried to the system's next spawn, so a constant rate of one particle a frame at 0.6 spawns three in five frames rather than none (the count of each spawn was truncated before, and an effect whose rate gives a spawn a frame spawned nothing on the low row).

A new plan (a changed budget row, a live tier switch, the graph bound again under its id by an edit or a hot reload, another `ParticleGraph.asset`) starts new rings and keeps the effect's elapsed time, and a playing effect gets `OnPlay` again, so its spawners run as after Play; plans no effect plays any more go with their bound graphs. Play on a playing effect whose spawners all stopped restarts it. Setting `ParticleGraph.playing` starts an effect without a count that is not playing, as for emitters. An effect that did not run in the last update (culled, cut) starts its GPU rings anew when it runs again, with a new ring generation (`GraphGpuUpdate::generation`), so the renderer starts its state anew and no update of the old ring merges into it. A frame longer than the row's `max_step`, and owed time, run in slices of `max_step` (at most 64), the records made on the last. The budget row (`Budget::row`) picks the tier overrides: capacity, `spawn_scale`, `enabled` per system, `enabled` and `sort` per output.

`ParticleLod` on the entity scales the spawns by distance and culls past its cull distance, both over the row's `lod_bias`. Out of view (the renderer's primary camera against the effect's bounds: on the GPU form each system's Initialize box through the effect's matrix, on the CPU form that box joined with its particles' box, so an effect whose origin stands beside the view while its particles fly into it, a hose held just off screen, is in view before its first particle), `culling` decides: `AlwaysSimulate` runs, `Pause` stands, `PauseAndCatchup` owes the time and runs it when back in view, `Automatic` stands for an effect without an end and runs one with an end. A paused effect stands with its particles drawn. A culled effect does not simulate. None of them moves the strict count.

The GPU form: per system a ring by serial as the module path's: a spawn takes only slots whose particles are dead for sure (its time plus the system's `max_lifetime`), the rest is dropped and counted, and each frame `System::submit_graph_update` gets the program (with the row's capacity), the spawn decision and live window, the seconds, the system seed `hash32(effect seed, system)`, the matrix, the property block, the tables with their overrides, the spawn events' source rows (`gpu_sources`), the floating origin's move, the world box of the Initialize's bounds and the texture words. The CPU form runs `graph::step` with the systems of the GPU form skipped (`StepInput::skip`), and its outputs' records reach the renderer through `graph_cpu_draws(system)`, drawn as a CPU emitter's records by compute or vertex capture.

### Textures

A program's 2D, 3D and cube textures come in the property block: a literal texture value is a frame value of `asset_handle`, a texture property a property slot. The runtime lists those words with the texture's asset id (`GraphGpuUpdate::textures`), and the renderer's particle source writes each texture's index in the global range there (`Renderer::asset_texture_index`, a `bindless_alias` into `kBindlessGlobalWindow`) before the dispatch, so the dispatch keeps window 0 and reads every handle. An id the renderer has not bound reads index 0, the device's white texture, as does one the global range has no room for (reported once). Overrides of 3D and cube texture properties take the same words; meshes and point caches have handles of their own ("Samplers"). The runtime gives the CPU form no view matrix, so `view_matrix` reads identity there. The CPU form has no texture sampling and reads zeros (validate names those nodes on rows without the GPU path).

### Floating origin

A world-space system follows a floating origin's move as no motion: on the CPU form the System maps each live particle's stored positions as points and its directions and vectors as vectors, once; on the GPU form the move composes into the system's next update (`GraphGpuUpdate::shifted`), which the program applies before its Update. The CPU form's arrays and the spawners' last positions are the System's own, not components, so they map on a snapshot restore's move too.

### The strict stop bound

`ParticleStop` counts a graph effect as an emitter (chapter 31, "Stop actions"), with the compiled bounds in place of the module settings: an effect has a count when its graph compiles with a finite stop bound and its `stop_action` is Disable or Destroy. A start sets `end = ceil(stop_bound x base_hz x 65536)`; each base step adds `llround(65536 x simulation_speed)`; Play on a running effect that still spawns (`ticks` below `ceil(emission_bound x base_hz x 65536)`) keeps it; Stop sets `end = min(end, ticks + ceil(lifetime_chain x base_hz x 65536))` (the longest chain of `max_lifetime` through GPU events), Stop with clear `end = ticks`; Pause stops the ticks; Simulate adds its seconds. At `end` the effect's drawing is cleared and the action fires in that step. `Program::emission_bound` and `Program::lifetime_chain` are written by pass 4 beside the stop bound. `stop_finished` and `stop_ticks_remaining` read graph effects as emitters. An effect without a count ends its drawing by itself once its elapsed time passes the stop bound.

### Profiler

`Stats` counts `graph_effects`, `graph_systems`, `graph_gpu_systems`, `graph_particles`, `graph_gpu_particles`, `graph_spawned`, `graph_events` and `graph_events_dropped` per update; the counters `graph-systems`, `graph-particles`, `graph-events` and `graph-events-dropped` (subsystem `vfx`) and the zone `vfx.graph-effects` around the effects' frame, beside the CPU form's `vfx.graph`. `jage play --json` includes graph systems, live particles, GPU particles and spawned counts in `vfx` (`particles_peak`, `gpu_particles_peak`, `emitters_peak`, `particles_emitted`) alongside `graph_effects_peak`, `graph_systems_peak`, `graph_gpu_systems_peak` and `graph_particles_peak`.

## Samplers

The samplers read assets by id and the last frame's scene. The tablet game's burning house spawns fire on its mesh's surface (`PositionMesh` with `placement: surface`), its water hits walls through `CollideSdf` or `CollideDepth`, and a burning character smokes from its skinned mesh (`PositionSkinnedMesh`).

| Sampler | Blocks and operators | Forms |
|---|---|---|
| Static mesh | `SampleMesh` (position, normal, colour, uv), `PositionMesh` | both |
| Skinned mesh | `SampleSkinnedMesh`, `PositionSkinnedMesh` | both |
| Point cache | `SamplePointCache` (position, colour, count), `PositionPointCache` (position, the point's normal as direction) | both |
| Signed distance field | `SampleSdf` (distance, direction), `PositionSdf`, `ConformToSdf`, `CollideSdf` | GPU |
| Vector field | `VectorFieldForce` | GPU |
| 3D texture, cube map | `SampleTexture3D`, `SampleCubemap` (explicit level, the clamped trilinear sampler of `GraphFrame.more.x`) | GPU |
| Scene depth | `SampleSceneDepth` (linear depth and its point), `PositionDepth`, `CollideDepth` (CPU form: the `WorldCollider`) | GPU |
| Scene colour | `SampleSceneColor` | GPU |

A system with a sampler of the GPU form alone wants the GPU form under `path: auto` whatever its capacity ("Forms, budgets, culling and LOD"); on a row or device without the GPU simulation it runs on the CPU form, where those samplers write zeros, and `validate` names their nodes there (`no_cpu_form`).

### Meshes and point caches

A mesh or point cache is a `ShapeMesh` bound under its asset id (`bind_shape_mesh`, `jage/vfx/simulate.hpp`): positions, normals, linear colours, the first uv set, triangles, the running sum of the triangle areas, a model's skin (four joints and weights a vertex and the inverse bind matrices) and its packed sample set, the rows the GPU form reads (`pack_sample_set`: a header row with the vertex and triangle counts, three rows a vertex (position and u, normal and v, colour), a row a triangle (three indices and the running area)). `bind_sample_asset(db, id)` reads one from an asset database: a `.pointcache` file, or a model or its mesh sub-asset (`assets::load_model_primitive`, the first primitive) with its skin when it has one; the same source bound again (`ShapeMesh::source`, a hash of the file or of the model's intermediate) keeps its binding, its version and the GPU sets made of it, so a scene bound again uploads nothing new, and a changed source binds anew. The renderer's mesh sink of the module path's Mesh shape keeps a binding that has the mesh's skin. A sampled binding (`bind_shape_mesh` with `sampled`, which `bind_sample_asset` makes) lives while effects name it: every effect holds the meshes and point caches its graph and its overrides name from its first update on, played, paused or culled, and each update of the graph effects ends with `release_unused_sample_meshes`, which lets go a sampled binding that no effect, pose or GPU update held at this sweep and the one before (a scene bound ahead of its entities keeps its bindings until they appear); a binding made again unchanged starts that life anew, and a binding the Mesh shape made or uses stays. So a level of many burning objects and its scene changes keep only the meshes and point caches their effects name (`sample_mesh_count`, the counter `graph-sample-meshes`). The module path's Mesh shape reads the same registry (chapter 31). A missing normal reads (0, 1, 0), a missing colour white and a missing uv 0.

Both forms compute one point of a set from an index (`mesh_point` in `src/graph_ops.cpp`, `vg_mesh_point` in `vfx_graph_sample.slang`): vertex `index mod count`; edge: triangle `index mod triangles`, edge `hash32(index) mod 3`, the point at `u(index ^ 0x9e3779b9)` along it, `u(x)` the high 24 bits of `hash32(x)` over 2^24; surface: the triangle whose running area first exceeds `u(index)` of the total (a binary search; triangle `index mod triangles` when the total is 0), the barycentric point (1 - sqrt(r1), sqrt(r1) (1 - r2), sqrt(r1) r2) with `r1 = u(index ^ 0x85ebca6b)`, `r2 = u(index ^ 0xc2b2ae35)`; colour and uv interpolate as the position, the normal renormalised. A block with `spawn: random` draws the index from the particle's random stream (24 bits, `random * 2^24`), `custom` takes its `index` port. A point cache's point is vertex `index mod count`.

Handles: each frame the runtime (`apply_samples`, `src/graph_system.cpp`) lists the sets an effect samples, a mesh property's asset (its override, else the graph's default) and each literal mesh or point cache, and gives entry k the handle k + 1: in the property block for a property, through `StepInput::asset_handles` for a literal, so the frame values the particle sections read carry it on both forms. The CPU form resolves a handle through `StepInput::mesh`. The GPU update carries the frame's sets (`GraphGpuUpdate::sample_sets`, `samples`: the words that hold a handle and their set), and the particle source writes each word the first row of its set plus one in `gSamples`, one buffer per system holding its sets back to back: kept on the device by the sets' ids and versions while dispatches read it (8 renderer frames), uploaded with the frame when a skinned pose is among them; a buffer the device does not make gives every handle 0, and the next version of the sets asks again.

Skinned meshes: a mesh the program reads through `SampleSkinnedMesh` or `PositionSkinnedMesh` (a literal or a property; a property both a static and a skinned sampler read is skinned for both) is posed once per System update, whatever its slices, by the entity that draws it skinned near the effect: the effect's entity and its ancestors, then the entities below each of them (4096 at most), the first with a `SkinnedMesh` whose `MeshRenderer.mesh` is that asset (chapter 15, "Skinned meshes"), so an effect on a bone finds the body beside it. Its bones are the `SkinnedMesh.bones` entities' worlds as the animation presents them (`animation::presented(world).worlds`: an Animator that poses bone entities writes no component, chapter 32), else their transforms, and without bone entities its animator's pose (`animation::model_bones`), turned by `bone_frame`, times the mesh's inverse bind matrices; the vertices and normals are skinned by their four weights into the effect's space on the CPU, the areas summed again (the triangles, colours and uvs taken again when the rest mesh is another binding), and both forms sample the posed set, packed once per update for the GPU form. Without such an entity or a skin the mesh samples at rest. So a fire effect parented to a character smokes from its body as it moves.

A point cache file (`.pointcache`, `jage/vfx/sample_assets.hpp`), little-endian: the magic `JAGEPCH1`, the point count (1 to 16 777 216) and the flags (bit 0 normals, bit 1 colours, no other bit), then the positions (three floats a point), the normals and the linear colours (four floats) where flagged. `deserialize_point_cache` refuses a wrong magic, a count or flag outside its values and a length other than the header's, each by name, before anything is allocated, and a value that is not finite after reading the values; `serialize_point_cache` refuses a cache it would not read back. A point cache's vectors move into its `ShapeMesh`.

### Signed distance and vector fields, 3D and cube textures

A signed distance field is a 3D texture asset (a `.texture` file, chapter 10, "Texture files") in the oriented box of the block's `field` port (center, angles in degrees, size): each texel holds the distance at its centre in sides of the box's largest side, negative inside, as a 16-bit value over [-1, 1] in its red (high) and green (low) bytes (`encode_sdf_texel`, `decode_sdf_texel`), since a `.texture` file's 3D texels are RGBA8. `vg_sdf` loads the eight texels around a point and blends them, adds the distance to the box for a point outside it and takes the direction from the central differences one texel apart, each over its texel's side; `SampleSdf` gives both, `PositionSdf` moves a random point of the box onto the surface along the field in nine steps (`surface`), keeps one inside (`volume`) or moves the surface point inwards by a random share of `thickness` (`thickness_absolute`, `thickness_relative` of the largest side), `ConformToSdf` follows `ConformToSphere`'s law with the field's distance and direction, and `CollideSdf` walks the path from the particle to its predicted point in four steps and pushes the first point inside the field out of it (or the first outside back in, `inverted`) along the direction read there, with `vg_collide`'s answer (`vg_collide_response`), so a 0.2 m wall stops 24 m/s at 60 frames a second.

`VectorFieldForce` samples its 3D texture at the particle's place in its box (clamped trilinear), maps [0, 1] to [-1, 1] with `encoding: unsigned_normalized`, turns the vector with the box and applies it as `Force` does. A `.texture` file's 3D texels are RGBA8, so a field of signed vectors takes `unsigned_normalized`.

3D and cube textures bind by id as 2D ones do ("Textures"): `bind_texture_asset` uploads a `.texture` file of a 3D or cube texture as it is stored (`TextureStore::add_volume`, `add_cube`; the kind read from the file's header), and the handle is its index in the global range, which the program reads through `bindless_texture_3d` and `bindless_texture_cube`.

No sampler reads a texture through a view of another kind (the bindless table is one table read through typed views, chapter 08): a texture word is 0 until the renderer writes the index of a bound texture of the sampler's kind (`GraphTextureWord::kind`, `Renderer::asset_texture_type`; another kind writes 0 and is told once naming the texture), and handle 0 reads the default: a 3D texture or cube map sampler zero, a signed distance field `kNoField` (1e9 m, no direction: `PositionSdf` keeps its random point, `ConformToSdf` the velocity, `CollideSdf` no hit), a vector field no force; a 2D sampler reads the device's white texture at 0. The bind tells each sampler node that reads none (`report_texture_inputs`, `src/graph_asset.cpp`): a 3D or cube input given nothing (a literal or a property's default), a reference that names no asset, and, from a database, a texture of another kind than the sampler's view.

Bakes: `bake_sdf(mesh, resolution, padding)` measures a mesh's triangles over its bounds grown by `padding` metres, `resolution` texels along the largest side (2 to 256) and the others in proportion, the sign by the winding number, on the job system, and gives the box the field port takes; it tests every triangle for every texel (resolution 256 and 50 000 triangles are 8 x 10^11 tests), and its bytes may differ by one step between machines (RELAXED code, the C library's `atan2`), so a field is baked once and kept as an asset. `bake_point_cache(mesh, count, seed)` puts `count` points on its surface by area with its normals and colours. `jage vfxgraph bake-sdf` and `bake-points` ("The command line") write them from a model file, whose meshes `load_model_meshes` places by the world matrix of each node that names one (normals by its inverse transpose) with their colours and uvs.

### The scene's depth and colour

The particle source keeps the primary camera's last frame: its linear depth (`gDepth`, the depth history of "The GPU form") and, while a program samples it, its full opaque colour (`gColor`): the colour copy runs whatever the pipeline asks (`ProceduralSource::wants_scene_color`; never on the low forms, which have no copies), and before the transparents `vfx-color-history` copies it into a buffer of texel rows, RGBA16F as two words a texel or RGBA8 as one (sRGB decoded, Unorm as it is; another format is told once and reads black). The request is the frame's: once no program asks for it the copy stops, and after 8 frames of the primary camera without a request the buffer goes (`particle_arena_bytes(renderer).color_history`). `uv` (0 at the top left) picks the texel; `SampleSceneColor` reads it linear in scene units, black before a colour exists: the copy is exposed, so the sampler divides it by the pre-exposure of the frame it was taken in (`GraphFrame::time.z`), and the output exposes it once, as every colour of the graph. A record holds its colour in eight bits a channel, too few for a scene unit at night (1/32768 of a display unit at EV100 0): a program that samples the scene's colour writes its records times that same pre-exposure (`time.w`), and its draws take it off again in the vertex stage (`ProceduralDraw::color_scale`, `instance_color` in `common.slang`; Particles, Lit and shader graph materials). So in such a program a colour brighter than the picture's white ends at that white, also one that comes from elsewhere in the graph. Without `scene.hdr` the copy is the displayed picture and the same division applies, as for the particles' distortion. Test: `vfx.graph_samplers` `a_particle_that_shows_the_scene_colour_has_its_brightness_at_every_exposure` (EV100 15, 12, 6 and 0, and while the exposure moves). `SampleSceneDepth` reads the linear depth and its point in the system's space (the depth camera's view reversed, then the world-to-local matrix for a local system), 0 before a depth exists. `PositionDepth` places a particle under `uv` (`random`: the block's two randoms, `custom`: its port, `sequential`: texel `particleId` of the depth row by row) moved `depth_offset` towards the camera, its direction towards the camera, and kills it with `cull` `far_plane` at the far plane, `far_and_near` also at the near plane, and without a depth.

`vfx.graph_samplers` (`engine/vfx/tests/test_graph_samplers.cpp`) holds: a point cache reads back its bytes and refuses each defect by name; a point cache baked from a cube lies on its faces and repeats with its seed, a signed distance field baked from it is within 1 mm of the box's distance, and a mesh without triangles is refused; on the native device particles placed on a sphere's field sit within 2 cm of it and its sample measures 0.25 m at (0.75, 0, 0), particles falling onto it stay out of it, a 3D texture's texel, a cube map's face and the scene's colour reach the colour, the depth the size, a vector field the velocity, and a particle placed on the depth sits half a metre in front of it; a skinned mesh sampler follows a bone moved 2 m and samples at rest without a skinned holder, its random vertices spread over the cube's eight (a random index of 32 bits from 24 random bits put every particle on vertex 0 of a mesh of fewer than 256 vertices); and a scene binds the point cache and the 3D and cube texture files its graph names by id. And one case per defect the review found: samplers without their texture read their defaults on the device and the bind names each such node; a two-node glTF bakes and reads with both meshes in place; a skinned sampler follows an Animator posing bone entities on the CPU form's records and in the GPU form's posed set; and through the renderer a GPU form system places on a mesh and a skinned mesh with a mesh bound again between frames, samples the scene's colour, reads a 2D texture on its 3D port as none (told once), and the colour copy and its buffer go once the effect left; point caches bound and never played, and a scene loaded, played and unloaded twice, each leave the registry as empty as before. `vfx.graph_ops` runs the mesh, skinned mesh and point cache rows on both forms (`g_samplers` of `graph_fixtures.hpp`), and `vfx.graph_gpu` compiles every sampler (`g_samplers`, `g_gpu_samplers`) for Metal, SPIR-V and HLSL and for the low profile without a non-uniform resource index.

## Outputs

An output context draws its system's particles. Both forms hand the renderer the same records and the same `GraphOutputDraw` (`vfx.hpp`): the output's settings with the budget row's overrides, the frame's values of its ports `soft_distance`, `min_size_on_screen` and `max_size_on_screen`, and the asset ids of its `material`, `texture`, `normal_map`, `positive_lightmap`, `negative_lightmap` and, for `OutputMesh`, `mesh` (a 16-hex id names itself, a path the id its binding resolved), and the frame's values of its `ShaderGraphProperty` blocks ("Shader graph outputs"). The CPU form puts it in `GraphCpuDraw::look`, the GPU form in `GraphGpuUpdate::outputs`, and the particle source draws either through one path (`src/render.cpp`): `graph_expand_params` (public, `vfx.hpp`) sets the expansion, `graph_material` the material and `graph_draw` the draw and its place in the transparent order. The CPU form's records expand by compute or by vertex capture as a CPU emitter's, the GPU form's records range by compute, compacted on hardware devices; `vfx.graph_output` draws every output kind on both forms of one device within four levels. `OutputQuad` is the output these sections describe, and `OutputMesh` takes the same look with the differences of "Mesh outputs"; `OutputStripQuad` shares the material and draw path, including sorting layer and order. An output a row switches off (`enabled`) draws nothing on either form.

### Orientation

| `orientation` or `Orient` mode | The quad | Expansion alignment |
|---|---|---|
| `face_camera_plane` | in the camera's plane: its x and y the camera's right and up | 0 |
| `face_camera_position` | facing the camera's position | 3 |
| `along_velocity` | its y along the velocity, turned about it towards the camera | 4 |
| `fixed_axis` | its y the `up` direction ((0, 1, 0) by default), turned about it towards the camera of each view | 6 |
| `look_at_position` | its z towards `position` ((0, 0, 0) of the system's space by default) | 5 |
| `advanced` | an `Orient` block: z the `front` and y the `up` direction ((0, 0, 1) and (0, 1, 0)), or the pair the `axes` setting names; the setting alone: the `axisX`, `axisY` and `axisZ` the particle holds | 5 |

An `Orient` block decides over the output's `orientation` setting; a setting of `fixed_axis` or `look_at_position` without such a block orients as that block with its defaults, and `advanced` takes the axes the particle's blocks wrote (the identity where none did). Alignment 6 keeps the record's y axis and turns the quad about it towards the camera of the view that draws it, as the camera modes do, so a second camera (a render target, a reflection) sees it face itself. Alignments 5 and 6 write `axisX`, `axisY` and `axisZ`, turned within themselves by `angle`, into the record's rotation (`vg_axes_euler`), and the expansion builds the quad's right, up and normal from that rotation (`euler_rotate`); in the camera modes `angle.z` rolls the quad. The quad is `size` times `scale` across, `x` and `y` of the scale its sides.

### Pivot, flipbook and sizes on screen

- `pivot` places the quad around the particle's position in sizes: (0, -0.5, 0) puts the particle at the middle of the quad's bottom edge, so a flame grows upwards from where it was born, and the quad turns about that point. The record's last word carries the negated pivot (`pack_pivot` in `vfx_sim.slang` and `graph_ops.hpp`: x and y in 11 bits of 1/256, z in 10 bits of 1/128, each within [-4, 4), a component that is not a number packed as 0); the module path writes 0 there, which is no offset. The CPU form's bounds take the pivot's reach.
- `flipbook_x` and `flipbook_y` cut the texture into frames, the first at the top left, read row by row; `texIndex` picks the frame, wrapped over the frame count (a `FlipbookPlayer` counts on without end), and with `flipbook_blend` the material samples the frame and the next by the index's fraction, the last frame blending into the first. The module path's sheet keeps its last frame (`ExpandParams::sheet` w 0).
- `min_size_on_screen` and `max_size_on_screen` clamp the quad's sides to shares of the view's height (the module path's `min_particle_size` and `max_particle_size`); a row's `max_size_on_screen` caps the port.

### Materials

An output that names a `material` the renderer bound draws with it, its shader, maps and keywords as the material asset says (the document sink binds it with the graph). Every other output draws with its own material (`graph_output_material`, `sprites.hpp`), one per look (`graph_output_material_key`) in the material store as `vfx/graph/<key>`: Particles Unlit for `shading` `unlit`, Particles Lit for `lit` and `six_way` (chapter 15, "Particles"), both faces, the base map `texture` (none: the built-in Disc sprite of chapter 31, except in `six_way` with `positive_lightmap`, where opacity reads from `_PositiveLightmap.a`), the normal map `normal_map` on a `lit` output, `positive_lightmap` and `negative_lightmap` with `absorption` (0 to 1) and `ambient` (0 to 4) on a `six_way` quad or strip output (channels as seen on screen: `positive_lightmap` holds R right +X, G up +Y, B camera-facing +Z, A opacity; `negative_lightmap` holds R left -X, G down -Y, B back-lit -Z and its alpha is not read; both maps are linear and unpremultiplied, with 0.25 per channel as the thin-limit calibration where `ambient` 1 matches a `lit` surface; `absorption` deepens chroma on coloured smoke and darkens grey smoke where transmittance is low; `ambient` scales the six-direction SH sky fill; compared to `lit`, `six_way` reads two lightmaps in place of one normal map, evaluates six SH directions and skips the reflection probe lookup, and an effect without an unlit tier can omit `texture` to read opacity from `positive_lightmap` in four texture reads per flipbook-blended pixel instead of six), the base colour `brightness` (the HDR level over the record's 8-bit colour, 0 to 1000, in 256ths), `smoothness` and `metallic` (0 to 1, in thousandths), `flipbook_blend`, and the soft fade below. `blend` maps to the material's: `alpha` (Alpha), `additive` (Additive), `premultiplied` (Premultiply) and `opaque` (an opaque surface clipped at alpha one half, so a sprite or texture keeps its shape; no fade and no sort). The texture of `texture` and `normal_map` comes by asset id, as the property block's textures do ("Textures"): an id no scene bound goes to the script services' binder once (`graph_texture_binder`), and one that stays unbound warns once and draws white (no base map); a named `material` that is not bound warns once and the output draws with its own. The material's record holds its textures' bindless indices, so the source keeps them with it and makes the material again when a texture's index changed (a scene released and loaded again removes and adds the graph's textures). The soft distance takes the nearest of 16 rungs a doubling from 1 mm to 60 m, so a distance a property drives every frame makes at most 255 materials of one look.

### Motion vectors

Enable `motion_vectors` on a quad with its own particle material. It defaults to off and a tier override can switch it off on low and deck. Mesh and strip outputs reject the switch. Named materials keep their own response and receive ordinary vertex streams. Opaque quads use Surface for motion and None when disabled. Transparent quads discard coverage below 1/255 in the motion pass and write half the covered alpha as reactive weight.

The CPU and GPU forms estimate centre displacement from world velocity over the entire simulated frame, including all substeps. Local particles also use the emitter's previous transform. A repeated draw without an update, a pause and a catch-up frame contribute no particle motion. Changes to the quad's own size and spin are outside this estimate. The expansion carries three additional rows per job and no extra bytes per vertex. Motion view 23 shows rightward displacement in red. At 25 frames per second with 20 pixels per metre, a speed of 5 m/s gives four pixels.

The two tagged vertex words hold three finite binary16 displacements and an eight-bit flipbook weight. Expansion clamps the magnitudes to 65504 and rounds to nearest with ties to even. Both vertex stages use 32-bit arithmetic so the GLSL ES 3.0 form needs no extensions and the indexed form needs only its usual GPU shader extension (chapter 07). The `vfx.floor` readback checks the payload bits at rounding boundaries, including subnormal values.

The `vfx.graph_output` tests cover version 3 upgrades, direction and length on both forms, a moving local emitter, transparent texels, duplicate draws and flipbook colour. Mean vfx-expand time on the M5 Pro Mac mini over 16 measured frames after 16 warmup frames at 320 x 180 for 200000 small quads was 0.421 ms off and 0.452 ms on. This is expansion time alone.

### Mesh outputs

An `OutputMesh` draws its `mesh` (an asset id or path of a mesh the renderer bound, its first level and its first part only: a mesh of two parts draws the first) once per particle, on both forms through the expansion of mesh particles (`csExpandMesh`, `vfx-mesh-copy`, chapter 31), the GPU form from its records range as its quads would be read (slot `(first + i) mod capacity`), the CPU form from its records. The mesh turns by the output's alignment as a quad of that alignment does (`graph_mesh_params`, `vfx.hpp`, expansion mode 6): `face_camera_plane`, `face_camera_position` and `along_velocity` give the mesh's x, y and z the quad's right, up and normal, and the particle's rotation (`angle`, the record's Euler angles) turns the mesh within them; `axes`, `look_at_position` and `advanced` take the record's rotation alone; `fixed_axis` keeps the record's y and turns the mesh about it towards the view's camera, without a further turn. The mesh is scaled by `size` times `scale` and offset by `pivot` in sizes, as a module mesh particle is; its normals take the inverse of that scale and its tangents the scale, so a mesh stretched along one axis is lit as stretched (both paths of `mesh_vertex`). Its vertex colour times the particle's colour and alpha is the vertex colour, its first UV the flipbook frame's place of the mesh's UV (wrapped as a quad's), its second UV the next frame's place and the blend the index's fraction. Sizes on screen do not clamp a mesh. A dead slot's mesh collapses to its position, so the GPU form's mesh outputs are not compacted, and a mesh output's vertices and indices are sized by the window it expands (the live particles, rounded up to a power of two of at least 64), not by the system's capacity, on both forms: one live particle of a 4096-slot system takes 64 meshes of vertices. The window times the mesh's vertices and indices is held to the limits of "Limits". The CPU form's record bounds hold a unit quad or cube about each particle (0.866 sizes); for a mesh output the particle source grows them by the mesh's radius about its origin beyond 0.866, times the largest size of the records (`OutputRecords::size`), before the view test and the draw, so a mesh reaching into the view from a particle beside it draws. The GPU form's box is the Initialize's bounds, as for quads: they must hold the mesh at its largest size. The expansion copies the mesh into `vfx-mesh-copy` again whenever the store entry's buffers, offsets or counts change, so a mesh released and another bound at its store index, or one imported again, draws its new vertices. A mesh output casts no shadow (the particle source draws no shadow pass, as every graph output), writes the motion of a still surface (`motion_vectors` is refused on it, and the expansion zeroes its motion rows), and has no level of detail by distance: every particle draws the first level. An output's own material for a mesh draws front faces only and, without a `texture`, white instead of the Disc sprite; every other setting is the quad's. A mesh that is not named or not bound draws nothing: `validate` warns at an `OutputMesh` without a `mesh`, the particle source warns once per output that names none, and once per mesh id that is still not bound 8 frames after an output first named it (a mesh that streams in a frame late draws without a word). The document sink binds the mesh with the graph (`ParticleRenderer` with `render_mode` `Mesh`).

### Shader graph outputs

An output draws with a shader graph through a graph material (chapter 21, "Graph materials") named in its `material`: the graph's Lit or Unlit target, and chapter 21's targets add none an output needs. The particle reaches the graph through its vertex inputs: `VertexColor` is the particle's colour and alpha times the mesh's or quad's colour, `UV0` the flipbook frame's place and `UV1` the next frame's. The flipbook's blend fraction reaches no node of a shader graph, so a shader graph output cannot blend frames: it reads `UV0` alone, or blends by a fraction of its own that a `ShaderGraphProperty` sets. A `ShaderGraphProperty` block of the output (settings `reference`, the graph property's reference such as `_Tint`, 1 to 128 letters, digits and `_` not starting with a digit, and `type` `float`, `vector2`, `vector3`, `vector4`, `color` or `texture2d`; port `value` of that type, named after the reference) sets that property once a frame from a frame value: a constant, a property of the effect (an entity's override included) or an operator of those; a particle value there is the compiler's error "reads particle values where no particle exists". The compiled output holds them in block order (`OutputProgram::shader_values`, register and type), both forms hand them to the renderer as `GraphOutputDraw::shader_values`, and a texture value is the asset id of the property's texture.

An output with such blocks draws with its own copy of the named material, one per world, entity, system and output, made from the bound graph material (`Renderer::create_material` of `graph_material_asset`, as `new Material(material)` in a script). The particle source makes and writes the copies in its `begin_frame`, from the frame's CPU draws and GPU updates of every world it draws, before the renderer records the frame's materials, so the first frame that draws an output draws its copy; an output whose copy has no record yet draws nothing, never the named material's own values. A frame whose value differs from the copy's last writes it (`set_float`, `set_vector`, `set_color`, `set_texture`; a values-only change updates the record in place). A texture value writes the store key of the property's texture: one not bound yet is tried again each frame until it binds, and a texture value of none leaves the material's own texture. A block whose reference the graph does not have, or whose type does not fit the property's (a `float` sets a float or boolean, `vector2` to `vector4` and `color` the vectors and colours, `texture2d` a 2D texture), warns once per material and reference and sets nothing. A copy lives while its effect plays, in view or not: it goes 8 frames after its output last appeared in a CPU draw or a GPU update, and `destroy_material` takes its store record with it. A copy keeps the named material's keywords, blend and surface, and the material's own values as they were when the copy was made: a new binding of the named material (its graph saved again or bound anew), an edit of the material's values (its version) or another count of `ShaderGraphProperty` blocks makes the copy again from the material as it is then, and clears the material's warnings, so a property added after its warning is set. `validate` warns at a `ShaderGraphProperty` whose output names no material (a block sub-graph's blocks are left to their host) and at a second block of one context that sets the same reference, whose value replaces the first's.

### Soft particles

`soft` with a `soft_distance` above 0 fades the particle out over that distance where it meets the opaque scene behind it and the water's surface (the material's soft particles from 0 to the distance, on the rung of "Materials"): a puff of smoke that touches the floor or a wall ends without a line. An output's own soft material asks its camera for the depth copy (`ProceduralSource::wants_scene_depth`), whatever the frame's setting, as the built-in sprites do (chapter 31, "The default look"); a named material keeps the renderer's rule. The low profile's particle shaders have no soft fade.

### Sorting

Within a system, the CPU form orders each output's records by its `sort` (`auto`: by distance for `alpha` and `premultiplied`, as made for `additive` and `opaque`; `distance` far to near from each view camera, equal distances in ring order; `youngest_first`; `oldest_first` and `off` as made, oldest first). For distance sorting the GPU form compacts its live quads, computes one inverted squared distance per quad from the view camera and ranks tiles of 64 keys in group memory. Each lane then merges four consecutive destinations at a time using a binary search for its first pair of input positions. Equal distances keep their ring order. Two scratch arrays cost 16 bytes per window slot, only on the sorted output. The order stays on the device. Distance compacts on every compute device. Each merge covers only sorted windows larger than its run. Both forms reverse the ring for `youngest_first`. A mesh output on the GPU form is not compacted, so it draws its window in ring order (oldest first, or newest first for `youngest_first`) and `distance` sorts it on the CPU form only; a mesh output of alpha blend whose order matters takes the CPU form (`path: cpu`). A tier override can set `sort` to `off` on low and deck. The graph_output test compares 513 overlapping alpha quads across nine groups to the CPU sort and checks that switching the sort off changes the picture. The tablet game's smoke and spray systems of a few hundred particles stay below the row's `gpu_threshold`, so `auto` gives them the CPU form and its sort.

The same M5 Pro setup measures the expansion pass with tiny alpha quads and uniformly distributed
sphere positions. Mean GPU milliseconds include compaction, sorting and vertex output.

| Particles | Distance before | Distance after | Unsorted after |
| ---: | ---: | ---: | ---: |
| 100,000 | 0.703 | 0.282 | 0.131 |
| 200,000 | 0.856 | 0.632 | 0.370 |
| 1,000,000 | 4.654 | 3.420 | 1.852 |
| 2,000,000 | 9.731 | 7.255 | 3.528 |

At one million the extra cost of distance ordering is 1.568 ms. Simulation takes another 0.555 ms.
The two passes together exceed the Desktop GPU budget at that count even with sorting off.


Against the rest of the scene each output is one draw in the camera's transparent order (chapter 46, "The transparent order"; chapter 31, "Drawing"): by its `sorting_layer` (a name of the project's sorting layers, an unknown one draws as Default), then `sorting_order`, then the depth of its system's bounds' centre. So an effect sorts against transparent geometry as one unit: a smoke system in front of a window draws over it or under it whole, never interleaved per particle, and a higher `sorting_order` draws a far effect over a near one.

### Tiers and overdraw

The low row (tiers `low` and `deck` outside the mobile family) is where overdraw costs most. Its tier overrides of an output are the levers against it: `max_size_on_screen` caps the pixels one quad covers, `flipbook_blend` off halves the texture reads, `shading` `unlit` drops the lighting per pixel, and `enabled` off removes a secondary output; on the Initialize `capacity` and `spawn_scale` thin the system. The tier low preset already draws the low forms (`low_forms`), which have no soft fade and ask no depth copy, so `soft` off changes nothing on that row; it saves the depth copy and the forward pass's split (about 0.6 ms a camera at 1280 x 720, chapter 31, "Measured cost") on rows whose renderer keeps the fade. A fire on low is `set_tier(graph, "low", output, "flipbook_blend", false)` and `set_tier(graph, "low", output, "max_size_on_screen", 0.15)`.

Under the temporal method a blended own material resolves to the reactive response and writes the reactive value over the motion behind it (chapter 15), so a particle does not smear; quad outputs with `motion_vectors` enabled write per-particle displacement and reactive alpha as described in "Motion vectors" above, while an opaque output with `motion_vectors` off writes the motion of a still surface.

## Test effects

The engine ships no effects: a new graph starts empty, and the effects of a game are the game's own assets (the tablet game brings its own, converted from its Unity VFX Graphs; the artist guide `docs/guides/07-vfx-graph.md` builds a fire from an empty graph). Four test effects, a fire, smoke, a water jet and sparks, are fixtures of the vfx, editor and player suites and of the measurements below, and nothing of them reaches an engine archive, the install or the command line: the static library `jage_vfx_test_effects` (`engine/vfx/tests/effects`, built with the tests only) names them in `test_effects()`, `test_effect_ops(name)` gives the one `batch` operation of `apply_edit` that authors each from `new_graph(name)` (so every effect is a list of the edits of "Editing" and nothing else, which the editor's `vfxgraph.batch` applies as well), and `test_effect(name)` applies it. The textures they name are made by arithmetic in strict code (`test_texture`: value noise on an integer lattice with `core::detmath` where needed), so every machine writes the same bytes; the six-way smoke lightmaps among them exercise the six-way shading of "Outputs", which stays an engine feature. `write_test_effect(name, folder, stem)` writes `<stem>.vfxgraph.json` and its textures below `textures/`; the files of all four are `engine/vfx/tests/effects/content`, and `vfx.graph_effects` holds them to the generator byte for byte (after a change to the generator, `JAGE_WRITE_REFERENCES=1` on that test rewrites them).

Every system is in local space, so the Initialize boxes follow the entity: place the effect where it burns and turn it where it points (the jet leaves along the entity's +z). Gravity, the buoyancy of fire and smoke and the ground plane of the jet and the sparks are world-space values; `Wind` is in the effect's own axes.

| Effect | Systems | What it is |
|---|---|---|
| `test-fire` | `flames` (192), `glow` (24), `embers` (96) | Flames from a fire bed of 0.32 m radius: 44 a second, alive 0.75 to 1.15 s, rising at 0.7 to 1.3 m/s with a buoyancy of 1.6 m/s2, a turbulence of two octaves and a drag of 0.9, 0.62 to 0.95 m quads on a pivot of (0, -0.3, 0) that grow to their full size by 28 percent of their life and shrink to 0.4, turned up to 14 degrees, the 16-frame flame flipbook at 22 frames a second from a random frame with frame blending, additive, brightness 1.8, soft over 0.35 m; colour over life from pale yellow through orange to a dark red, fading in over 8 percent and out at the end. `glow`: 16 additive Disc sprites a second of 1.3 to 1.7 m over the bed, orange, pulsing to 0.42 alpha, soft over 0.6 m. `embers`: 0.3 times `Rate` sparks of 3.5 to 6 cm rising 1.2 to 2.6 m/s in a turbulence of 3, alive 1.2 to 2.4 s, additive, brightness 4 |
| `test-smoke` | `smoke` (96) | 12 puffs a second from a sphere of 0.35 m, rising at 0.8 to 1.25 m/s with a buoyancy of 0.75 m/s2, pulled towards `Wind` (a relative force, drag 0.35), a slow turbulence, 0.6 to 0.9 m growing to 2.9 times, turning up to 22 degrees a second, alive 4.2 to 6 s; the 16-frame volumetric smoke flipbook at 2.5 frames a second with frame blending and six-way directional lightmaps (`shading: six_way`, `absorption: 0.35`, `ambient: 1`), Particles Lit, alpha blending sorted by distance, soft over 0.8 m; darker and denser where it leaves the fire, lighter and thinner as it spreads |
| `test-water-jet` | `jet` (1100), `spray` (512), `mist` (96) | 520 droplets a second from a nozzle of 3.5 cm along +z and 20 degrees up at 8.6 to 9.2 m/s with a spread of 0.22 m/s, under gravity and a drag of 0.12: a parabola of about 5 m from a nozzle 1.1 m high. Droplets of 4.5 to 7.5 cm stretched 5.5 times along their flight (`along_velocity`), the droplet sprite and its normal map, Particles Lit, smoothness 0.92, alpha blending. A droplet that meets the ground plane (y 0 in world space) or, on the GPU form, the scene's depth dies and fires two GPU events into `spray` (2.5 to 5 cm drops thrown 0.8 to 2.2 m/s and up, alive 0.35 to 0.7 s) and one into `mist` (soft lit puffs of 0.22 to 0.4 m growing to 2.4 times at up to 0.2 alpha, alive 0.6 to 1 s). Connected GPU-event systems share one form; under `path: auto` the shipping capacities stay below `gpu_threshold` and take the CPU form, while `path: gpu` on desktop runs all three on the GPU form |
| `test-sparks` | `sparks` (256) | 50 sparks a second and pops of 12 to 28 every 0.35 to 0.9 s, thrown 2.2 to 5.5 m/s in every direction and 1.8 to 3.6 m/s up, under gravity, a drag of 0.7 and a fast turbulence, bouncing off the ground plane (bounce 0.35, friction 0.3, a quarter of the life lost per bounce), alive 0.35 to 0.85 s. Each is a streak sprite stretched along its flight to 0.07 s of travel and at least twice its width, additive at brightness 5, white-yellow to orange to red, and a faint additive halo four times its size as a second output |

Every effect has the same exposed properties, in category `Effect`, which the Inspector shows on `ParticleGraph.overrides` and C# sets by name (`set_graph_property`, "Properties and events"):

| Property | Type | Default | What it does |
|---|---|---|---|
| `Rate` | float, 0 to 200, 80, 1500 or 400 | 44, 12, 520, 50 | the spawn rate of the main system (the embers follow at 0.3 times) |
| `Size` | float, 0.1 to 4 | 1 | multiplies every particle's size |
| `Color` | colour (HDR) | flame, smoke, water or spark tint | multiplies the colour over life |
| `Wind` | vector3 | (0, 0, 0); smoke (0.6, 0, 0.2) | a force on every system (the smoke's pulls it towards that velocity) |
| `Strength` | float, 0 to 3 | 1 | multiplies the start speed: how high the flames lick, how fast the smoke rises, the jet's pressure, how far sparks fly |

Tier overrides of the low row (tiers `low` and `deck`), the levers of "Tiers and overdraw":

| Effect | Low row |
|---|---|
| `test-fire` | flames 112 slots at 0.65 of the rate, no soft fade, no frame blending, at most 0.3 of the screen; glow without soft fade; embers off |
| `test-smoke` | 56 slots at 0.6 of the rate, no soft fade, no frame blending, unlit, at most 0.35 of the screen |
| `test-water-jet` | jet 640 slots at 0.6 of the rate and unlit, spray 256 slots and unlit, mist off |
| `test-sparks` | 160 slots at 0.7 of the rate, the halo off |

The textures (`test_textures()`; paths inside the graph's folder): `textures/flame-flipbook.png` (512 x 512, 4 x 4 frames of a flame whose noise rises by its period once a loop, dark red at its rim to a pale yellow core, sRGB), `textures/smoke-flipbook.png`, `textures/smoke-flipbook-pos.png` and `textures/smoke-flipbook-neg.png` (4 x 4 frames baked from a looping 3D wispy smoke volume on a 48^3 voxel grid with shared light and view extinction and energy-conserving six-axis directional scatter calibrated around 0.25 per channel; sRGB base with soft shade for unlit smoke and water-jet mist plus linear +X/+Y/+Z/alpha and -X/-Y/-Z lightmaps), `textures/water-droplet.png` and `textures/water-droplet-normal.png` (64 x 64, a disc and a flattened sphere's normals) and `textures/spark-streak.png` (64 x 64, a head at the top, where a quad along its velocity heads, and a thinning tail). Every frame's border texels are transparent.

Full frame, overdraw, throughput, batching and edit-compile measurements for all four test effects across CPU and GPU forms and tiers are in "Measured cost" below.

## The command line

`jage vfxgraph` (`src/vfxgraph_commands.cpp`); a subcommand refuses an option it does not read (exit 2, `unknown option --x for vfxgraph <subcommand>`), and `<file>` is a `.vfxgraph.json` file; the command line has no effects of its own:

| Subcommand | What it does |
|---|---|
| `new <name> --out <folder>` | writes `<folder>/<name>.vfxgraph.json`, an empty effect |
| `nodes [--json]` | the library: kinds and categories, with `--json` `library_json()` (ports, types, defaults, settings, contexts, the CPU form) |
| `validate <file> [--profile <row>] [--json]` | `validate`'s issues by node, or the compiler's when it does not compile; exit 0 only for a graph that compiles |
| `describe <file> [--profile <row>]` | the exposed properties, the stop bound, per system its capacity, space, `max_lifetime`, state rows, bytes per particle (state rows times 16, a record of 64, a live word of 4 and 256 bytes of vertices per output and camera) and at capacity, its outputs with their alignment and its tier overrides |
| `compile <file> [--profile <row>] [--out <file>]` | `Program::write()`, the derivation |
| `check <file> --target <metal\|spirv\|hlsl\|dxil> [--profile <name>]` | compiles each system's GPU form for a target (`check_graph_program`); `--profile low` holds the low shader profile's uniform resource indices |
| `apply <file> (--op <json> \| --ops <file>)` | one edit operation of "Editing" (a `batch` for several), the file written back canonical; a refused edit changes nothing and names the reason |
| `upgrade <file>` | reads an older version and writes the current one |
| `simulate <file> [--seconds s] [--dt d] [--seed n] [--profile <row>] [--set Name=v[,v...]]... [--json]` | plays the effect headless on the CPU form; prints the particles per system and a hash of the records, the same every run |
| `bake-points <model> --out <file.pointcache> [--count n] [--seed n]` | a point cache of `count` points (4096) on the surface of a model file's meshes placed by their nodes (`bake_point_cache`) |
| `bake-sdf <model> --out <file.texture> [--resolution n] [--padding m] [--json]` | a signed distance field of a model file's meshes (`bake_sdf`, resolution 32, padding 0.1 m) as a 3D `.texture` file; prints the `field` value of the box it covers |
| `render <file> [--out <png>] [--seconds s] [--size WxH] [--profile <name>] [--at x,y,z] [--yaw deg] [--seed n] [--frames <folder>] [--set Name=v[,v...]]...` | plays the effect on the stage (a ground, a house of 5 x 3 x 4 m with a gable roof, a door and a window, the sun, a camera 10.5 m in front) on the native device, at (0, 0, 0.5) facing +z unless `--at` and `--yaw` place it; prints the particles per system, the particle draws and the GPU time of the stage alone and with the effect over the last 60 frames; `--out` writes the frame at the end, `--frames` every frame; `--profile` takes the profile's renderer settings and budget row |

`--set` writes an exposed property's override as a script does (`set_graph_property`); a file's textures (`.texture` files of any kind among them), meshes (glTF, FBX, OBJ, every mesh placed by its nodes, without a skin) and point caches are read from its folder.

The test-scene probe `vfx/graph` builds a graph of two systems from the node library (a steady stream under gravity and periodic bursts under turbulence and drag), plays it headless on the CPU form for 90 frames, fails when a system drew no particle, and holds two runs to one records hash; the four test effects run the same check in `vfx.graph_effects`.

## Tests and the fuzz harness

`vfx.graph` (`engine/vfx/tests/test_graph.cpp`) holds: the library rows are consistent (unique kinds, defaults that fit their ports and settings, ports that resolve with the default settings, 10 contexts, 29 standard attributes); an effect built by edit operations writes bytes that read back to the same bytes, also from a document with its arrays reversed and its setting keys reordered; numbers are the shortest text of a float; each flow rule refuses its violation and leaves the bytes unchanged; 27 refused edits change nothing; removals and setting changes keep the document consistent and a batch is all or nothing; reading names the first problem, the newer version with both numbers; an unknown kind stays and is reported; nodes without a CPU form are named on rows without the GPU path; sub-graphs resolve their ports through the resolver. And one case per defect the review found: a negative flow slot or field is refused, a whole-port edge and field edges never share an input, and 3000 random edit operations (kinds, connects with random keys and fields, flow, settings, inputs, removals, duplicates, block moves, node moves) leave after every accepted one a document that reads back to its bytes; a setting that inserts ports keeps stored inputs and edges on their key; sub-graph nodes are connected, given a value and pruned through the resolver; numbers and library defaults read alike under a comma `LC_NUMERIC`; a context of an unknown kind reads, writes the same bytes and is reported; property ids win over names, unknown keys and second spellings of a value are refused; copy, paste, duplicate and batch references; `validate` follows an operator to its contexts and names ports and settings; a `ShaderGraphProperty` takes its port type from its setting and the reference's name, a reference no shader could name is refused, and an output without a material (for the block) and an `OutputMesh` without a mesh are warned, a block sub-graph's `ShaderGraphProperty` is not and a second block of one reference is; the library is pinned.

`vfx.graph_compile` (`engine/vfx/tests/test_graph_compile.cpp`) holds: the operation table is complete and every compiled program keeps each operation's argument counts with arguments defined before use; constants fold, frame values move into the property block and a particle value in a spawn input is an error at its node; liveness stores only what a later frame reads, in table order and first fit; lifetime and stop bounds (a random lifetime, a GPU event child's chain, a property without and with a range, an authored max_lifetime clamp, a curve's extremum between its samples, a looping spawn); the derivation's bytes for equal and for shuffled documents and the key's change with the document; sub-graphs inlined and unresolved ones reported, an unknown block kind reported while the rest compiles; a block sub-graph's blocks keep their contexts. And one case per defect the review of the compiler found: unstored attributes relink to constants for 0 to 50 extra blocks in an output; blend compositions and custom spawns on every shape compile with every argument defined; surface and thickness placements and the camera in a local and a world system; samplers without a CPU form stay out of the frame section; 65 sub-graph uses compile, a self-including sub-graph is reported at its host and the key follows a sub-graph's bytes; the clamp, a negative start age, an age reset and `age_particles` off in the bounds; a 300-operator chain and an oversized strip capacity are errors; integer constants fold with wrap; a `ShaderGraphProperty`'s value is a frame value of its output in block order, written into the derivation's bytes, and a particle value there is refused.
`vfx.graph_runtime` (`engine/vfx/tests/test_graph_runtime.cpp`) holds: `ParticleGraph`, its override and state types are in the schema and the component implies its state and stop count; a constant rate spawns its rate, and two loops of a burst and a rate behind a delay before and between delays after spawn 40 and nothing in the delays or after; an `Event` spawns `spawnCount` particles at the event's position and reaches its `OutputEvent`, a start event starts a `Spawn` context and a halt event stops it; an entity's override changes its effect alone and clears back to the default; each system's form follows the path, the capacity against the row's threshold, the device and the row, a tier row sets the capacity or switches a system off, and a GPU event's parent and child take the GPU form together when both request it; 3000 effects with a budget of 512 emitters simulate the nearest 512 and stay within the CPU particle budget; the LOD halves the spawns past its first distance and culls past its cull distance; a floating origin's move maps world-space particles once on the CPU form and reaches the GPU form's next update; and on the native device a fire effect placed by an entity draws on the CPU form and the GPU form, and a 2D texture bound by asset id colours the GPU form's particles through the property block. And one case per defect the review found: a budget row switched live, a rebind under the same id and another asset keep a playing effect spawning, and Play recovers one whose spawners ran out; a property set in the first step hashes alike with the graph bound before and bound by the resolver; a texture override's id above INT64_MAX reaches the sink's list; a snapshot restore across a move maps the CPU form's particles; a system keeps its form while a neighbour is culled, a texture sampler takes the GPU form below the threshold and a culled GPU ring starts anew with a new generation; OnPlay and OnStop are refused as script events and the queue stops at 256.

`vfx.graph_stop` (the same file) holds: Destroy fires at the compiled bound's step (a 0.5 s loop and a 0.25 s lifetime: 45 steps after the start) with the same hash sequence whether the effect draws every step, a frame late, headless, culled by its LOD, cut by the emitter budget, out of view or at twice the time scale; Stop waits the longest lifetime chain from the step that applies it, and an effect without an end has no count.

`vfx.graph_gpu` (`engine/vfx/tests/test_graph_gpu.cpp`, the effects of `graph_fixtures.hpp`, which the CPU form's suites share) holds: every effect's systems generate, the operations without a GPU form are exactly the named ones, both sides of a GPU event agree on the buffer layout, an `OutputMesh` generates; names with a line feed, a trailing backslash and 200 bytes leave the text a plain name's; a capacity of 16 777 216 with 61 outputs and 64 outputs are refused at the Initialize; an update the renderer did not simulate merges into the next; equal documents give equal text and file, a changed input another hash; every effect, one that samples a 2D texture from a property and the samplers' effects ("Samplers"), compiles for Metal, SPIR-V and HLSL (DXIL on Windows) and for the low profile without a non-uniform resource index; on the native device a burst spawns into its slots inside its sphere, ages, falls and is reaped by its lifetime, and the same frames give the same bits after 1 and 60 frames; every effect runs with finite state and three outputs write records of their own; a world-space system collides with the depth at its particles; the renderer simulates and draws a submitted system, takes a system without an output without a device error, and draws a burst submitted while its pipelines were made off the frame; the census asks both entries of every system of a project's graphs.

`vfx.graph_output` (`engine/vfx/tests/test_graph_output.cpp`) holds: every orientation, by the setting and by an `Orient` block, expands its quad along its axes (a camera off the particle's axis, sides of 1 and perpendicular); a flipbook's index wraps over its frames, its blend is the fraction and its last frame blends into its first, while the module path's sheet keeps its last frame; a pivot of (0, -0.5, 0) puts the quad's bottom edge at the particle and the CPU form's bounds hold it, and the pivot word packs and clamps; the look follows the settings and the low row's overrides of `soft`, `flipbook_blend`, `shading` and `max_size_on_screen` reach the runtime's draw with the frame's soft distance; the own material follows the look and one key is one material; a version 1 document upgrades and refuses the look settings; each output kind (unlit alpha, additive, premultiplied, opaque, lit, flipbook blend, soft, fixed axis) draws its reference image (`engine/vfx/tests/ref/vfx/graph-<kind>.rgba`, Metal's; another Apple GPU within four levels at one pixel in 500, D3D12 and Vulkan at most one in 50 of the pixels the effect itself changes beyond eight levels, the effect being the pixels where the reference differs from the bare test scene the same device draws) and the GPU form draws the CPU form's picture within four levels at one pixel in 1000; a far effect of a higher `sorting_order` draws over a near one; an `OutputMesh` turns its mesh by every alignment as the quad's axes (a mesh of three unit arms, the particle's angle turning it within the camera plane and the record's rotation for `advanced`), reads its record from a wrapped ring slot and collapses a dead slot's mesh; an `OutputMesh` of the test scene's cube draws its reference image (`graph-mesh`) on the CPU form, the GPU form draws that picture within four levels at one pixel in 1000, and an unbound mesh draws nothing and warns once after 8 frames; an output with an unlit additive shader graph material whose `_Tint` a `ShaderGraphProperty` sets from an exposed colour property draws its reference image (`graph-shadergraph`), tinted away from the material's white, an entity's override of the property tints that entity's copy alone, and the GPU form draws the CPU form's picture within four levels at one pixel in 1000; two entities of one such effect in one world, one with an override, draw both colours in one picture. And one case per defect the review found: one live particle of a 4096-slot GPU system with a sphere of 561 vertices takes the vertices of its 64-slot window, not of its capacity, and 64 particles of a 66 049-vertex grid pass the limit, draw nothing and warn once; a 14 m plate whose particle stands 5 m beside the view draws its part in view on the CPU form; a mesh stretched by (4, 1, 1) has the normal of the inverse stretch and the tangent of the stretch; a store entry that takes another mesh's buffers draws the new mesh; a copy keeps its one store record and its tint through 12 frames out of view and on the first frame back; a copy follows a second binding of its material under the same id (a graph without `_Tint`, warned once, then one with it); a `texture2d` value whose texture binds four frames late reaches the copy; `six_way_lighting_responds_to_each_of_six_directions_and_absorption_and_ambient` pins all six directions and a 90 degree roll with and without `motion_vectors`, absorption, and flat-ambient parity with `lit` at 64/255; `output_normal_and_six_way_maps_bind_as_linear_textures` pins linear binding without import settings; and fire, smoke, sparks and water spray play with changed pixels, kept as 1280 x 720 stills where `JAGE_VFX_GRAPH_STILLS` names a folder.

`vfx.graph_effects` (`engine/vfx/tests/test_graph_effects.cpp`) holds: each test effect is one batch of edit operations and compiles without an error on the desktop, low, mobile and web rows, every system with a finite lifetime; each exposes `Rate`, `Size`, `Color`, `Wind` and `Strength`, and Rate 0 spawns no flames, Size 2 doubles them, Strength 1.5 throws the jet 1.5 m further and a wind carries the smoke; the flames rise, the smoke rises and its upper half is wider than its lower, the jet never goes below the ground and splashes spray and mist, the sparks fall, are streaks and die within a second; the low row thins every effect and switches the embers and the mist off; the textures' frames have clear borders, normal and six-way maps are linear, and the smoke flipbook holds its wispy coverage, silhouette variance, frame variety and 0.2 to 0.3 six-channel mean; `engine/vfx/tests/effects/content` is the generator's bytes; each effect plays every system within 90 frames and repeats its records; `jage vfxgraph new` writes an empty graph, `validate`, `apply`, `simulate` (one hash) of a file and the refusal of an option, of `effects`, of `--effect` and of an effect by name; and on the native device each effect draws on the stage at its place in "Measured cost". One case per bug this part found: a constant rate on the low row spawned nothing (`spawn_scale` truncated each spawn; the smoke 0 particles against 36), and the hose whose nozzle stood beside the view never played (4 particles of 500; the CPU form's box was its particles' only).

The fuzz harness `vfx_graph` (`tools/fuzz/vfx_graph.cpp`, chapter 01 "Fuzz tests") takes the input's first line as a document through `read_graph`, `validate` and `systems` and every further line (at most 64) as an operation through `apply_edit`, and fails when the document, or the document after an accepted operation, does not read back to its bytes; its seeds are an empty effect, an empty block sub-graph and an effect with a GPU event child system followed by four operations (a connect, a flow edge, a duplicate, a batch with a reference). Its ctest replay is `fuzz.vfx_graph`. A structured mutation pass of 4000 inputs from those seeds (values of the document replaced, subtrees copied and deleted, the operations kept) replayed without a crash or a byte difference on the M5 Pro Mac mini on 2026-12-14.

On the M5 Pro Mac mini (Metal), 16 frames after 16 warmup frames of one live alpha system, the mean GPU time of vfx-expand in ms was as follows. The frame was 320 x 180 with small quads to isolate expansion. Sorting a million quads exceeds the 2 ms desktop budget for the entire effect.

| Live quads | Off | Distance |
|---:|---:|---:|
| 8192 | 0.017 | 0.057 |
| 65536 | 0.182 | 0.551 |
| 100000 | 0.357 | 0.815 |
| 200000 | 0.540 | 0.892 |
| 1000000 | 1.972 | 4.736 |
| 2000000 | 3.733 | 10.167 |

### Preview and record bounds

Add a ParticleGraph component and choose the effect asset. Select its entity and click **VFX** on the Scene toolbar.
The second row switches between **Selection** and **All effects**. Play and pause, restart, drag the time slider to seek
from the start or choose a speed. The camera, depth test and soft particles are those of the scene. The preview
instantiates the expanded document in its own world. A scene edit, a change to the selected entity or an effect edit
rebuilds that world. Hiding Scene pauses its clock and lets the editor idle. Showing Scene resumes playback
without advancing by the hidden time. Disabling **VFX** or entering Play releases it. Seeking samples the CPU form at 60 Hz. During
playback the CPU form runs while the renderer warms the generated shaders. Playback restarts on the available
forms after the batch finishes. Initialize shows the form, alive count, capacity and state bytes for each instance.
Without a live reading, Compile shows the one-camera estimate from the describe command on Initialize,
in bytes per particle and at capacity.

`jage edit vfxgraph.preview` with no arguments reports the clock, speed, scope, shader batch time in milliseconds
and per-system readings. Set `all`, `play`, `restart`, `time` in seconds, `speed` from 0.05 to 4, or `enabled` false.
The MCP tool accepts the same fields. The clock and particle state are absent from scene undo and saves.

**Record Bounds** (`vfxgraph.record_bounds`, `path`, optional `padding` in metres, default 0.1 per side) samples every
output at 60 Hz on the CPU, for the finite stop bound or ten seconds for a loop. The largest recording is one hour.
It writes the union of each system's output boxes to its Initialize inputs and sets its bounds mode to recorded.
A driven box or a system without any visible CPU output refuses the whole edit. Undo restores every box at once.

### Per-entity graph values

The Inspector converts between the picker's sRGB and the linear RGB of a colour override. It keeps alpha and the HDR intensity separate. The CPU and GPU forms pack the graph's linear colour directly into the particle record. A graph gradient interpolates linear keys, then the editor encodes each sample for display.

The Inspector groups exposed parameters by blackboard category for a single selected entity.
In a window it reads no file itself: a job reads the graph with its sub-graphs, meshes and point caches (`hold_graph`,
`engine/editor/src/graph_inspector.hpp`), the panel says "The effect's graph is being read" and builds again when it is there.
After a change of the asset index, which a changed graph file is too, it shows the graph it has until the new one is read. A
command that needs a graph nobody has read (`vfxgraph.set_override`, a linked key preset, the start of the preview) has the
same job read it and answers once it is there (`after_graphs`); one that another command goes on with reads it itself.
A numeric drag is one undo step. During Play the Inspector and the override command use the graph already bound
to the game. Editing the asset does not restart the running effect. Change a field or use Reset beside an override
to return to the asset value. The scene keeps numbers and asset references on ParticleGraph and keys on
ParticleGraphCurves. An instance curve holds six keys. Colour and alpha tracks hold eight keys each.
Use **Presets** above the keys to share curves or gradients across effects and projects (manual 14, "Reusing keys across projects"). A linked instance must be detached before resetting its override.
The command and MCP tool `vfxgraph.set_override` take a scene `id` (default selection), `property` by exposed name or id,
and the graph's port `value` object, or `reset` true. An edit changes only that entity and is one scene undo step.

In C# call `Jage.ParticleGraphs.SetFloat(world, hose, "Flow", pressure)`. Store `ParticleGraphs.PropertyId("Flow")`
for repeated calls. Set and Get take either a name or that id, for Float, Int, UInt, Bool, Vector2, Vector3, Vector4,
Color, Texture, Mesh, PointCache, Curve and Gradient. Assets use 64-bit ids. HasProperty tests exposure and
ResetProperty removes an override. SendEvent queues an event. Use Play, Pause, Stop, Reinit and Simulate for playback.
IsFinished and StopTicksRemaining read the simulation count. AliveCount reads one system or all in presentation code.

Run `jage vfx measure vfx/Sparks.vfxgraph.json --profile low --frames 36 --at 12 --size 320x180` to measure an effect file.
A .vfxgraph.json file resolves textures and subgraphs relative to its folder. Module effects use the same command.
The profile selects the budget row, reported as `budget_row`. The pixels table includes
covered_pixels and layers from a single-sample overdraw pass at the requested frame. Layers counts procedural fragments
per covered pixel before opacity and depth rejection. This measures fill cost, including transparent texels.
## Measured cost

Measured 2026-12-15 on the M5 Pro Mac mini (Metal, RelWithDebInfo, commit `6357a158e`, shared host load average 8 to 14; three runs per timed case, medians reported). Rows for the Windows mini PC (AMD Radeon, D3D12), the Linux test server (NVIDIA GTX 1060, Vulkan) and `Pixel 8a` (OpenGL ES, CPU form) are filled by the multi-machine batch and marked `not yet measured` until those runs record them.

### Test effects at 1920 x 1080 (CPU and GPU forms)

The measured effects are the test effects of "Test effects", written as files by `write_test_effect`; on the stage `test-fire` and `test-sparks` stand in the window (`--at -1.3,1.47,-0.72`), `test-smoke` over the roof (`--at 0.6,4.3,-2.8`) and `test-water-jet` aims at the window from the left (`--at -5.2,1.1,4.2 --yaw 131`).

`jage vfxgraph render <file> --size 1920x1080 --seconds 5 --profile <desktop|low|deck> --at <place> [--yaw 131]`, reporting live particles at frame 300, mean GPU frame ms over the last 60 frames with the effect and on the bare stage, and the mean GPU ms of `vfx-*` compute and expansion passes. CPU rows run the effects' own `path: auto` (all capacities below `gpu_threshold`). GPU rows set `path: gpu` on every `Initialize` context at the same stage coordinates and yaw. On desktop, `test-smoke` and `test-water-jet` are fill bound (their soft fade triggers the scene depth copy and splits the forward pass, about 0.6 ms, chapter 31, "Measured cost"). On `low` and `deck`, `test-water-jet`'s `mist` system is disabled, which keeps the linked GPU-event chain (`jet`, `spray`, `mist`) on the CPU form even when `path: gpu` is set.

| Machine and backend | Effect | Form | Desktop (alive, with / stage, `vfx-*` ms) | Low (alive, with / stage, `vfx-*` ms) | Deck (alive, with / stage, `vfx-*` ms) |
|---|---|---|---|---|---|
| the M5 Pro Mac mini (Metal) | `test-fire` | CPU | 71, 1.500 / 1.196, 0.008 | 37, 0.422 / 0.404, 0.008 | 37, 0.431 / 0.405, 0.006 |
| the M5 Pro Mac mini (Metal) | `test-fire` | GPU | 93, 1.577 / 1.159, 0.061 | 44, 0.488 / 0.417, 0.084 | 44, 0.488 / 0.467, 0.085 |
| the M5 Pro Mac mini (Metal) | `test-smoke` | CPU | 57, 2.802 / 1.158, 0.008 | 34, 0.433 / 0.441, 0.007 | 34, 0.427 / 0.413, 0.006 |
| the M5 Pro Mac mini (Metal) | `test-smoke` | GPU | 60, 2.926 / 1.164, 0.122 | 35, 0.467 / 0.405, 0.088 | 35, 0.462 / 0.495, 0.081 |
| the M5 Pro Mac mini (Metal) | `test-water-jet` | CPU | 703, 2.272 / 1.175, 0.009 | 356, 0.403 / 0.561, 0.011 | 356, 0.409 / 0.706, 0.011 |
| the M5 Pro Mac mini (Metal) | `test-water-jet` | GPU | 1497, 4.269 / 1.159, 0.497 | 356 (CPU fallback), 0.390 / 0.447, 0.009 | 356 (CPU fallback), 0.390 / 0.435, 0.009 |
| the M5 Pro Mac mini (Metal) | `test-sparks` | CPU | 37, 1.441 / 1.459, 0.014 | 22, 0.409 / 0.411, 0.006 | 22, 0.412 / 0.422, 0.006 |
| the M5 Pro Mac mini (Metal) | `test-sparks` | GPU | 61, 1.189 / 1.161, 0.025 | 42, 0.478 / 0.442, 0.083 | 42, 0.436 / 0.425, 0.079 |
| the Windows mini PC (Radeon, D3D12) | four test effects | CPU, GPU | not yet measured | not yet measured | not yet measured |
| the Linux test server (GTX 1060, Vulkan) | four test effects | CPU, GPU | not yet measured | not yet measured | not yet measured |
| `Pixel 8a` (GLES) | four test effects | CPU | not yet measured | not yet measured | not yet measured |

### Overdraw layers at 1920 x 1080 and 640 x 360

`jage vfx measure <file> --profile <desktop|low> --frames 60 --at 40 --size <WxH>`. `layers` is the mean number of procedural particle fragments submitted per covered pixel before opacity and depth rejection.

| Machine and backend | Effect | Desktop 1920 x 1080 (covered px / layers) | Low 1920 x 1080 (covered px / layers) | Low 640 x 360 (covered px / layers) |
|---|---|---|---|---|
| the M5 Pro Mac mini (Metal) | `test-fire` | 82,230 / 10.376 | 81,178 / 9.128 | 9,062 / 9.087 |
| the M5 Pro Mac mini (Metal) | `test-smoke` | 25,159 / 1.862 | 16,625 / 1.377 | 1,846 / 1.373 |
| the M5 Pro Mac mini (Metal) | `test-water-jet` | 60,779 / 7.482 (CPU), 64,246 / 7.129 (GPU) | 44,075 / 3.229 | 4,879 / 3.231 |
| the M5 Pro Mac mini (Metal) | `test-sparks` | 24,389 / 1.641 | 2,885 / 1.011 | 322 / 1.009 |
| the Windows mini PC (Radeon, D3D12) | four test effects | not yet measured | not yet measured | not yet measured |
| the Linux test server (GTX 1060, Vulkan) | four test effects | not yet measured | not yet measured | not yet measured |
| `Pixel 8a` (GLES) | four test effects | not yet measured | not yet measured | not yet measured |

### Throughput per 10,000 particles and the one-million run

CPU form measured with `jage vfx bench --graph <file> --particles n --frames 300` (120 frames at 100,000), reporting both job-system wall time and single-thread CPU time per 10,000 live particles. GPU form measured with `jage vfxgraph render --size 320x180 --seconds 5` (3-run median of `vfx-*` passes, `Size=0.05` on the scaled test effects to isolate compute and expansion from fragment fill) and verified with `jage vfx measure` for `graph-storm` (the graph twin of chapter 31's `gpu-storm`: world space, sphere radius 6 m, lifetime 3 to 5 s, speed 1 to 3 m/s, 2-octave turbulence, gradient colour over life, additive quads). Module `gpu-storm` baseline measured on the same commit with `jage-dev vfx bench --particles n --frames 300`.

| Machine and backend | Effect | Live particles | GPU `vfx-*` total (ms) | GPU ms / 10k | CPU ms / 10k (jobs) | CPU ms / 10k (1 thread) |
|---|---|---:|---:|---:|---:|---:|
| the M5 Pro Mac mini (Metal) | `test-fire` | 10,106 | 0.129 | 0.127 | 0.694 | 3.868 |
| the M5 Pro Mac mini (Metal) | `test-smoke` (distance sort) | 10,000 | 0.145 | 0.145 | 1.260 | 6.347 |
| the M5 Pro Mac mini (Metal) | `test-water-jet` (3 systems) | 13,495 | 0.224 | 0.166 | 0.625 | 0.827 |
| the M5 Pro Mac mini (Metal) | `test-sparks` | 10,000 | 0.032 | 0.032 | 1.380 | 6.535 |
| the M5 Pro Mac mini (Metal) | `graph-storm` (100k) | 100,000 | 0.210 (`0.170` in `measure` 1080p) | 0.021 | 1.008 | 7.395 |
| the M5 Pro Mac mini (Metal) | `graph-storm` (1M) | 1,000,000 | 2.303 (`1.999` in `measure` 1080p: `0.869` sim + `1.130` expand) | 0.023 | not run at 1M | not run at 1M |
| the M5 Pro Mac mini (Metal) | module `gpu-storm` (100k) | 100,000 | 0.201 | 0.020 | 0.573 | n/a |
| the M5 Pro Mac mini (Metal) | module `gpu-storm` (1M) | 1,000,000 | 2.665 | 0.027 | 0.824 | n/a |
| the Windows mini PC (Radeon, D3D12) | four test effects, `graph-storm` 100k and 1M | 10k / 100k / 1M | not yet measured | not yet measured | not yet measured | not yet measured |
| the Linux test server (GTX 1060, Vulkan) | four test effects, `graph-storm` 100k and 1M | 10k / 100k / 1M | not yet measured | not yet measured | not yet measured | not yet measured |
| `Pixel 8a` (GLES) | four test effects, `graph-storm` (CPU form) | 10k | n/a (CPU form) | n/a (CPU form) | not yet measured | not yet measured |

### Batching cases at 1920 x 1080 (Desktop, Low and Deck, GPU and CPU forms)

Measured with `jage play --offscreen --no-splash --fixed-hz 60 --frames 40 --size 1920x1080 --pass-times` (3-run median of mean pass ms over frames 20 to 39, and mean CPU simulation ms per frame). Each pair has a 128-slot parent (`SingleBurst` 128 + `TriggerEventAlways`) feeding a 128-slot `GPUEvent` child. Desktop places 500 pairs (1,000 systems); Low and Deck place 256 pairs (512 systems, filling Low's 512-emitter budget).

| Machine and backend | Tier and pairs | Form | `vfx-simulate` (ms) | `vfx-expand` (ms) | `forward` (ms) | Total `frame-gpu` (ms) | CPU simulate (ms/frame) |
|---|---|---|---:|---:|---:|---:|---:|
| the M5 Pro Mac mini (Metal) | Desktop, 500 pairs | GPU | 0.242 | 0.274 | 1.377 | 2.043 | 3.098 |
| the M5 Pro Mac mini (Metal) | Desktop, 500 pairs | CPU | 0.000 | 0.238 | 2.018 | 2.474 | 17.980 |
| the M5 Pro Mac mini (Metal) | Low, 256 pairs | GPU | 0.107 | 0.126 | 0.485 | 0.907 | 1.924 |
| the M5 Pro Mac mini (Metal) | Low, 256 pairs | CPU | 0.000 | 0.087 | 0.661 | 1.074 | 10.749 |
| the M5 Pro Mac mini (Metal) | Deck, 256 pairs | GPU | 0.065 | 0.092 | 0.387 | 0.709 | 1.881 |
| the M5 Pro Mac mini (Metal) | Deck, 256 pairs | CPU | 0.000 | 1.309 | 1.129 | 3.119 | 11.224 |
| the Windows mini PC (Radeon, D3D12) | Desktop 500, Low 256, Deck 256 | GPU, CPU | not yet measured | not yet measured | not yet measured | not yet measured | not yet measured |
| the Linux test server (GTX 1060, Vulkan) | Desktop 500, Low 256, Deck 256 | GPU, CPU | not yet measured | not yet measured | not yet measured | not yet measured | not yet measured |
| `Pixel 8a` (GLES) | Mobile / Low batch | CPU | n/a (CPU form) | not yet measured | not yet measured | not yet measured | not yet measured |

### Compile time per edit

Measured on the M5 Pro Mac mini (Metal, 3-run medians): `jage vfxgraph compile` (passes 1 to 5 and derivation), `jage vfxgraph check --target metal` on a warm shader cache, `jage vfxgraph check --target metal` with an empty `JAGE_SHADER_CACHE` (full cold Slang-to-Metal compile of all systems in the effect), and `jage vfxgraph check --target spirv --profile low` (warm cache). In the editor Scene preview, the CPU form plays immediately while the GPU shaders warm in the background.

| Machine and backend | Effect | Systems | Graph compile (ms) | Warm Metal check (ms) | Cold Slang to Metal (ms) | Warm SPIR-V low (ms) |
|---|---|---:|---:|---:|---:|---:|
| the M5 Pro Mac mini (Metal) | `test-fire` | 3 | 25.9 | 30.8 | 963.9 | 32.3 |
| the M5 Pro Mac mini (Metal) | `test-smoke` | 1 | 20.3 | 22.1 | 488.0 | 23.3 |
| the M5 Pro Mac mini (Metal) | `test-water-jet` | 3 | 28.0 | 35.8 | 941.0 | 112.3 |
| the M5 Pro Mac mini (Metal) | `test-sparks` | 1 | 28.1 | 23.7 | 555.1 | 21.0 |
| the Windows mini PC (Radeon, D3D12) | four test effects | 1 to 3 | not yet measured | not yet measured | not yet measured | not yet measured |
| the Linux test server (GTX 1060, Vulkan) | four test effects | 1 to 3 | not yet measured | not yet measured | not yet measured | not yet measured |

### Mesh outputs and shader graph copies

Measured 2026-12-15 on the M5 Pro Mac mini (Metal, RelWithDebInfo, shared host load average 5 to 20, five runs, medians) by the prints of `vfx.graph_output`: `a_mesh_output_takes_vertices_for_its_window_and_draws_nothing_over_the_limit` times the GPU form's `vfx-expand` pass over 30 frames after 8 for 4096 particles of one `OutputMesh` at the test scene's 320 x 180 and reads the view's vertex arena (`particle_arena_bytes`, which keeps a quarter more than the frame takes); `two_entities_of_one_shader_graph_effect_draw_their_own_colours` times the frame that makes and records 20 new copies against the 8 frames after it (wall time to the device's idle).

| Case | `vfx-expand` (ms) | Vertex arena (MB) |
|---|---:|---:|
| 4096 cubes (24 vertices) | 0.024 | 7.9 |
| 4096 meshes of 1000 vertices | 1.816 | 327.7 |

| Case | First frame (ms) | Frames after it (ms) |
|---|---:|---:|
| 20 entities of one shader graph effect, 20 new copies | 6.47 | 2.88 |

## Converter contract

JAGE reads no `.vfx` or `.pcache` file directly; conversion from external authoring tools lives in the `project-converter` repository. The engine exposes a stable, machine-checkable target contract:

1. **Document format:** `"format": "jage-vfxgraph"`, `"version": 4`, written in canonical deterministic JSON ("The file"). Unknown keys at any object level are refused by name; version steps upgrade older documents in memory (`jage vfxgraph upgrade` rewrites them).
2. **Machine-readable library:** `jage vfxgraph nodes --json` emits `"format": "jage-vfxgraph-library"` listing every context, block, operator, dynamic port rule, port type, standard attribute, setting choice, default value, allowed host context and `cpu_form` flag. `vfx.graph` pins `library_json()` byte for byte.
3. **Partial conversion and diagnostics:** a converter writes any unmapped node or context kind verbatim under its source kind name. `from_json` keeps unknown nodes and contexts in the document, preserves their self-describing `inputs` and `settings`, substitutes port defaults for their outputs, and `jage vfxgraph validate <file> [--profile <row>] --json` reports every unknown kind as `unsupported` alongside `error`, `no_cpu_form` and `warning` entries keyed by node id, port key, field and setting. `validate` exits 0 only when the graph compiles with zero errors and zero unsupported kinds.
4. **Headless verification without the editor:** `jage vfxgraph describe <file> [--profile <row>]` inspects exposed properties, stop bounds, state rows and byte costs; `compile` emits the deterministic program derivation; `check --target <metal|spirv|hlsl|dxil> [--profile low]` verifies GPU code generation and low-profile uniform indexing; `simulate <file> --seconds s --json` produces a deterministic records hash; `render <file> --out <png>` renders a comparison still on the native stage.
5. **Conventions the converter maps into:**
   - Right-handed coordinates, `+Y` up, metres, seconds, degrees for `angle` and shape rotations (intrinsic Z, X, Y Euler order).
   - Linear RGB colours in properties, gradients and inputs; sRGB PNG files decoded on load, normal and six-way lightmap PNGs bound linear.
   - Texture rows top down: flipbook frame 0 is at the top left, read row by row.
   - System spaces are `local` and `world`; spaced port values (`position`, `direction`, `vector`, shapes) carry `"space": "local"` or `"world"` when explicit.
   - Capacities are integer slot counts; exposed blackboard property names are kept verbatim so gameplay calls convert by API rename alone.
   - Asset references are 16-hex asset ids or relative paths inside the effect's folder (no leading `/`, no backslash, no `.` or `..`).
   - Stable port keys ("Port keys") address every input and edge regardless of setting-driven port order; vector components and shape sub-fields use a 0-based third integer element in edge endpoints (`[node, port_key, field]`).

### Converter example document

The canonical version 4 document below defines a minimal rising-spark effect with one exposed property (`Rate`), one `Spawn -> Initialize -> Update -> OutputQuad` system, data and flow edges, and a `low` tier override. Verified against `jage vfxgraph validate --json` (`"compiles": true`, 0 issues), `describe --profile low` (3 state rows, 372 B/particle, 47,616 B at capacity), `check --target metal`, `check --target spirv --profile low`, and `simulate --seconds 2 --json` (14 particles alive, records hash `173d5d5f5710e430`):

```json
{
  "format": "jage-vfxgraph",
  "version": 4,
  "name": "rising-spark",
  "kind": "effect",
  "properties": [
    {
      "id": "p1",
      "name": "Rate",
      "type": "float",
      "value": {
        "value": [
          24
        ]
      },
      "range": [
        0,
        200
      ],
      "exposed": true,
      "category": "Effect"
    }
  ],
  "attributes": [],
  "nodes": [
    {
      "id": "n1",
      "kind": "Property",
      "position": [
        -180,
        140
      ],
      "settings": {
        "property": "p1"
      }
    },
    {
      "id": "n10",
      "kind": "OutputQuad",
      "position": [
        840,
        0
      ],
      "settings": {
        "absorption": 0,
        "ambient": 1,
        "blend": "additive",
        "brightness": 3,
        "flipbook_blend": false,
        "flipbook_x": 1,
        "flipbook_y": 1,
        "metallic": 0,
        "motion_vectors": false,
        "orientation": "along_velocity",
        "shading": "unlit",
        "smoothness": 0.5,
        "soft": false,
        "sort": "auto",
        "sorting_layer": "Default",
        "sorting_order": 0
      }
    },
    {
      "id": "n2",
      "kind": "Spawn",
      "position": [
        0,
        0
      ],
      "settings": {
        "delay_after_mode": "none",
        "delay_before_mode": "none",
        "loop_count_mode": "infinite",
        "loop_duration_mode": "infinite"
      }
    },
    {
      "id": "n3",
      "kind": "ConstantRate",
      "position": [
        0,
        0
      ]
    },
    {
      "id": "n4",
      "kind": "Initialize",
      "position": [
        280,
        0
      ],
      "settings": {
        "bounds": "fixed",
        "capacity": 128,
        "data": "particles",
        "max_lifetime_mode": "derived",
        "path": "auto",
        "points_per_strip": 64,
        "space": "local",
        "strip_count": 1,
        "system": "sparks"
      }
    },
    {
      "id": "n5",
      "kind": "SetAttribute",
      "position": [
        0,
        0
      ],
      "settings": {
        "attribute": "lifetime",
        "composition": "overwrite",
        "random": "uniform",
        "source": "slot"
      },
      "inputs": {
        "max": {
          "value": [
            0.9
          ]
        },
        "min": {
          "value": [
            0.4
          ]
        }
      }
    },
    {
      "id": "n6",
      "kind": "VelocityDirection",
      "position": [
        0,
        0
      ],
      "settings": {
        "composition": "overwrite",
        "speed_mode": "constant"
      },
      "inputs": {
        "speed": {
          "value": [
            2.5
          ]
        }
      }
    },
    {
      "id": "n7",
      "kind": "SetAttribute",
      "position": [
        0,
        0
      ],
      "settings": {
        "attribute": "size",
        "composition": "overwrite",
        "random": "off",
        "source": "slot"
      },
      "inputs": {
        "value": {
          "value": [
            0.06
          ]
        }
      }
    },
    {
      "id": "n8",
      "kind": "Update",
      "position": [
        560,
        0
      ],
      "settings": {
        "age_particles": true,
        "reap_particles": true,
        "update_position": true,
        "update_rotation": true
      }
    },
    {
      "id": "n9",
      "kind": "Gravity",
      "position": [
        0,
        0
      ]
    }
  ],
  "contexts": [
    {
      "node": "n10",
      "blocks": []
    },
    {
      "node": "n2",
      "blocks": [
        "n3"
      ]
    },
    {
      "node": "n4",
      "blocks": [
        "n5",
        "n6",
        "n7"
      ]
    },
    {
      "node": "n8",
      "blocks": [
        "n9"
      ]
    }
  ],
  "edges": [
    {
      "from": [
        "n1",
        "value"
      ],
      "to": [
        "n3",
        "rate"
      ]
    }
  ],
  "flow": [
    {
      "from": [
        "n2",
        0
      ],
      "to": [
        "n4",
        0
      ]
    },
    {
      "from": [
        "n4",
        0
      ],
      "to": [
        "n8",
        0
      ]
    },
    {
      "from": [
        "n8",
        0
      ],
      "to": [
        "n10",
        0
      ]
    }
  ],
  "tiers": [
    {
      "row": "low",
      "node": "n4",
      "settings": {
        "capacity": 64,
        "spawn_scale": 0.6
      }
    }
  ],
  "next_id": 11
}
```

## Licensing and test content

All VFX graph code and the test effects' documents and textures in this repository are original JAGE work:

- **Test effects (`engine/vfx/tests/effects/content/*.vfxgraph.json`, test fixtures, not installed):** `test-fire.vfxgraph.json`, `test-smoke.vfxgraph.json`, `test-water-jet.vfxgraph.json` and `test-sparks.vfxgraph.json` are generated solely by applying JAGE's own edit operation batches (`test_effect_ops` in `engine/vfx/tests/effects/test_effects.cpp`).
- **Test textures (`engine/vfx/tests/effects/content/textures/*.png`, not installed):** all seven PNG files (`flame-flipbook.png`, `smoke-flipbook.png`, `smoke-flipbook-pos.png`, `smoke-flipbook-neg.png`, `water-droplet.png`, `water-droplet-normal.png` and `spark-streak.png`) are generated deterministically in strict C++ (`jage_vfx_test_effects`, `test_texture`) from integer-lattice value noise, a 48 x 48 x 48 3D density volume raymarch for six-axis directional scatter, spherical height-field normals and analytical streak falloff. The test `vfx.graph_effects` holds every file in `engine/vfx/tests/effects/content/` byte for byte to the generator.
- **No third-party assets ship:** no external texture, flipbook, graph file, shader or third-party media asset is bundled with `engine/vfx`, so no third-party notice in `docs/licensing/third-party/` is required for the VFX graph module.
- **Simulation code provenance:** `engine/shaders/library/vfx/vfx_sim.slang`, `engine/vfx/src/graph_ops.cpp`, `engine/vfx/src/graph_slang.cpp` and the graph library tables are clean-room implementations.
