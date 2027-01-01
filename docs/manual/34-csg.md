# 34 - CSG: solids, booleans, carving, the CsgBody component, greybox brushes, export

## Game guide - Cut openings in solid shapes

Constructive solid geometry combines simple shapes to make a more complex object. Use it to block out a room or try a doorway before modelling the final art.

### Make a hole through a wall

Save this shape tree as `wall.json`. The thinner box is the wall. The other reaches through its entire depth.

```json
{
  "subtract": [
    {"box": [6, 4, 0.4]},
    {"box": [2, 2, 1]}
  ]
}
```

```sh
jage csg eval wall.json
```

### Build the same shape in the editor

1. Create a `CsgCombine` to hold the brushes.
2. Add a box brush with the wall dimensions.
3. Add a second `CsgBrush` with the opening dimensions and select **Subtract**.
4. Move the cutting brush down until the opening reaches the floor.

| Operation | Result |
|---|---|
| Add | Keep the combined volume |
| Subtract | Remove the second shape from the first |
| Intersect | Keep only the overlapping part |

Make the shape solid, as step 4 of the next section shows. Then check that a character can walk through the opening. A convex collision hull can close a visible hole.

### Greybox brushes

Build the first version of a level from simple shapes that add to and cut from each other.

1. Create a `CsgCombine`. It holds the shapes and shows the result.
2. Add `CsgBrush` objects below it and choose `shape` and `size`.
3. Set `operation` to `Add`, `Subtract` or `Intersect`.
4. Make the shape solid. On the object with the `CsgCombine`, set its `collider` to `Exact`. Then add a `Collider` to the same object and set its `shape` to `Csg`. Without both, figures and bodies fall through.

A shape from **Entity > Create**, such as a Plane or a Cube, is a `CsgCombine` with `Exact` and has its `Collider` with `shape` `Csg` already, so it is solid from the start.

A shape you make or drag below another shape has no `Collider` of its own, because the upper one holds the result of both.

| Shape | Good for |
|---|---|
| `Box`, `Wedge`, `Stairs` | Rooms, ramps and steps |
| `Cylinder`, `Sphere`, `Cone` | Pillars and domes |
| `Polygon` | Floors with any outline |

The order of the children matters: each one changes the result of those above it. When the level is right, bake the result into a model that you can edit further in a 3D program.

Leave `smoothing_angle` at -1 to keep a brush's own shading. A sphere makes a smooth dent when you subtract it. The normals point into the opening, including in the baked model.

### Pictures on faces

A picture stands upright on each side of a shape. It starts in the lower left corner of the shape and repeats every metre. A cube of 1 metre shows it once on each side.

The settings stand under `uv` on the `CsgCombine`. An entry in the `faces` of a brush sets one side by itself.

1. Set `scale` to the size of one picture in metres. A wall of 4 by 4 metres shows it once with a `scale` of 4.
2. Set `offset` to move the picture.
3. Set `projection` to `Box` and `space` to `World` to let the picture run on from one shape to the next.

A brush that cuts has its own face settings. The picture in the opening starts in the lower left corner of that brush. On a `CsgBody`, the picture on the faces of a cut starts in the lower left corner of the body.

A scene from an older engine keeps its look. Its shapes have `uv_layout` at `Legacy`: a picture starts in the middle and is mirrored top to bottom. Choose `Upright` on the `CsgCombine` or the `CsgBody` to change that.

Shapes that a game makes from C# are upright too. This line in the game's `Setup` keeps the old look for all of them:

```csharp
Csg.DefaultUvLayout = CsgUvLayout.Legacy;
```

The line works for `Csg.Brush` and `Csg.Combine`. Set `uv_layout` yourself on a `CsgBody` or `CsgCombine` that your code creates in another way.

### CsgBody

`CsgBody` is an object the game can cut while it runs, such as a wall that breaks.

| Field | Meaning |
|---|---|
| `source` | The shape it starts with |
| `material`, `interior_material` | The outside, and the faces that cuts leave |
| `collider` | `Exact` for holes a player can walk through, `Convex` for loose pieces |
| `min_volume`, `when_empty` | When too little is left, and what happens then |
| `density` | Gives the mass that remains |

A cut can let sunlight through a wall. When the renderer receives the changed mesh it keeps
sunlight for the world until it receives a repaired occlusion graph. Include the new opening
as a portal in that graph. See chapter 15, "Cells and portals".

### Networked games

In a network game only the server cuts. It sends the list of cuts, and every client repeats them and gets the same shape. A player who joins later receives the whole list. Cut a body from server code only; a cut on a client changes nothing for the others. The server also decides how pictures lie on the bodies it makes: their `uv_layout` goes to every client.

## Engine reference

`engine/csg` (`jage::csg`, header `jage/csg/csg.hpp`) is JAGE's constructive solid geometry (decided 2026-10-30): runtime destruction and carving in games, and fast greyboxing in the editor whose geometry exports to Blender and FBX.

## The dependency and its boundary

Manifold 3.5.4 (Apache 2.0, github.com/elalish/manifold) does the booleans, with Clipper2 (BSL 1.0, the commit `46f63917` that Manifold's release pins) for the polygon clean-up of extrusions. `cmake/JageManifold.cmake` downloads both release tarballs at pinned SHA-256s into `JAGE_DEPS_DIR` and compiles them as the static libraries `jage_manifold` and `jage_clipper2`:

- Sequential: `MANIFOLD_PAR=-1`, no TBB. TBB does not exist on the consoles and its parallel reductions change the order of floating-point operations; JAGE parallelises across operations on its own job system instead (one solid per job, section "Off the main thread").
- No iostream and no filesystem API (`MANIFOLD_NO_IOSTREAM`, `MANIFOLD_NO_FILESYSTEM`), no bindings, no tests.
- The STRICT floating-point class (chapter 02, "Floating point"): `jage_manifold`, `jage_clipper2` and `jage_csg` are STRICT, so no contraction and no fast-math (`jage_csg_render` is RELAXED); Manifold 3.5 computes its trigonometry with its own musl-derived functions (`manifold/math.h`), not the platform libm.
- Exceptions: Manifold's release build throws nothing of its own; Clipper2 throws on range errors and the standard library on allocation failure. Every Manifold and Clipper2 call sits in one file, `engine/csg/src/manifold_boundary.cpp`, compiled with exceptions in every preset (`jage_exception_boundary`); it catches everything and returns the message as a value (`detail::` functions over plain data in `src/boundary.hpp`). Manifold and Clipper2 keep their own flags; every other file of `jage_csg` compiles with `-fno-exceptions -fno-rtti` in the noexcept presets. Manifold's own status (not manifold, non-finite vertex, wrong property count) comes back as a named reason.
- Platforms: portable C++17 without OS calls, intrinsics or threads, so every JAGE target compiles it with its own toolchain, the consoles included; nothing in it is under NDA.
- Licences: the three notices (Manifold's Apache 2.0, its `svd.h` MIT notice and its `math.h` SunPro notice) and Clipper2's Boost licence ship in every build (`THIRD_PARTY_NOTICES.txt`, chapter 01 "Third-party notices").

Tests: `csg.boundary` (an exception thrown inside the boundary comes back as `"Manifold: ..."` to a caller compiled without exceptions; a unit cube imports with volume 1; an open mesh is refused with Manifold's reason; Manifold's 64-bit mesh indices narrow to JAGE's 32-bit ones through `detail::narrow_indices`, which refuses a value above 4294967295 as "the result is too large" instead of wrapping it, where an implicit narrowing in `to_mesh` failed the MSVC build with C4244 in push run 12321), `csg.join` (two shells become one closed surface of the right volume with their marks and numbers, an open one is refused), `csg.notices` (the texts reach the binary), `build.notices` (a build ships them).

## Solids

A `csg::Solid` is a closed, oriented 2-manifold, immutable and cheap to copy (it shares Manifold's result). Every operation is evaluated when it returns (the boundary checks Manifold's status, which runs the evaluation), so a solid is never a pending tree and several jobs may read one at once. Every operation returns a new solid; a failed one carries its reason, which `valid(error)` reports, and every later operation on it fails with the same reason instead of crashing.

```cpp
#include "jage/csg/csg.hpp"
namespace csg = jage::csg;

const csg::Solid wall = csg::Solid::box({4, 2, 0.5}, /*material slot*/ 0);
csg::CutFaces cut;                     // how the faces the tool leaves behind look
cut.projection = csg::Projection::Box; // or Triplanar
cut.space = csg::Space::World;         // UVs continue across neighbouring bodies
cut.scale = 0.5f;                      // metres per UV unit
cut.material = 1;                      // the interior material slot
const csg::Solid hole = csg::carve(wall, csg::Solid::sphere(0.4).transformed(csg::Mat4d::translation({0, 0, 0.25})), csg::Op::Subtract, cut, wall_to_world);
csg::Mesh mesh;
std::string error;
if (!hole.to_mesh(mesh, error)) { /* the reason */ }
```

- From meshes: `Solid::from_mesh(Mesh, out, error)` and `Solid::from_primitive(assets::MeshPrimitive, material, out, error)` validate first and name the failure: `open edges: N edges border only one triangle`, `non-manifold edges: N edges are shared by more than two triangles or wound the same way twice`, `degenerate input: ...` (no triangles, a non-finite vertex, triangles that repeat a vertex, a mesh that encloses no volume), `the mesh is inside out`. Positions are welded exactly, so UV and normal seams (split vertices) are fine.
- Primitives, centred on the origin, every face with its normals, UVs and the material slot: `box(size)`, `sphere(radius, segments)`, `cylinder(height, radius, segments)`, `cone(height, radius, segments)`, `wedge(size)` (stands on y = 0, the slope rises towards +z), `stairs(size, steps)` (stands on y = 0, rises towards +z), `extrusion(rings, height, material, out, error)` (polygon rings on the xz floor in any orientation, holes by winding, self-intersections resolved by Clipper2's non-zero fill, extruded along +y) and `hull(points, out, error)`. Sphere, cylinder and cone sides take UVs around the circumference in metres; the flat faces take box-projected UVs at one metre per unit. `box`, `sphere`, `cylinder` and `cone` take a `CsgUvLayout` as their last argument, `Legacy` when none is named (section "Pictures on faces"). Sines and cosines come from `core::detmath`.
- Operations: `boolean(a, b, op)` with `Op::Union`, `Subtract` and `Intersect`; `batch(solids, op)` (n-ary: the union of all, the first minus the rest, the common part; Manifold balances the tree); `carve(target, tool, op, cut, target_to_world)`; `transformed(Mat4d)` (normals and tangents follow), `with_material(slot)`, `hull()`, `trimmed(normal, offset)` (keeps the side the normal points to), `split(normal, offset, above, below)`, `decompose()` (connected components, ordered by their lowest bounds corner).
- Queries: `empty`, `volume`, `surface_area`, `bounds`, `triangle_count`, `genus`, `valid`.

## Joined shells

`csg::join(shells, out, error)` (`jage/csg/join.hpp`, library `jage_csg_join`) makes one closed surface of several closed shells without a solid, a scene or an entity; `jage_csg` stands on it. A `Shell` is a list of vertices with any number of values after x, y and z, triangles, a mark for each triangle, and pairs of vertices that lie at one place with other values. What one shell encloses of another goes. Each new vertex takes its values from the triangle it was cut out of, so both sides of a new edge keep their own, and each piece keeps the mark of its triangle. No triangle is merged with a neighbour. A shell that is not closed is refused with Manifold's reason.

## Cut faces, materials and smoothing

Every vertex carries fifteen properties through Manifold: position, normal, tangent with handedness, `uv0`, `uv1` and the material slot; Manifold interpolates them where a face is cut, so a kept face keeps its normals, tangents and UVs exactly at its own vertices and linearly along a cut. The material slot of a triangle travels as Manifold's `faceID`, which Manifold passes through every operation unchanged (it also keeps Manifold from merging faces of different materials).

For `Subtract`, Manifold reverses the winding of the tool triangles. JAGE reverses their vertex normals and tangent handedness together before interpolation, keeping the tangent direction and UVs. This applies to every tool after the first solid in a batch. A cut inside a subtracted brush reverses twice. Union and intersection keep the original directions. A tool prepared by `with_cut_faces` already has its orientation, so carving applies it once. The tests in `csg.greybox` check the winding of a sphere, cylinder, cone, nested cut and glTF round trip. `csg.body` checks the normals of a sphere cut during play.

`carve` (and `Solid::with_cut_faces`) rewrites the tool before the boolean: each tool triangle gets the normal it will have in the result (flipped for `Subtract`), UVs by planar projection, a tangent along growing u in JAGE's convention (`assets::generate_tangents`: the bitangent `cross(n, t) * w` points up the image) and the interior material slot (`CutFaces::material`, or `kKeepMaterial` to keep the tool's own). The projection's axis is the dominant axis of the triangle normal (`Projection::Box`) or of the mean of its three smooth vertex normals (`Projection::Triplanar`: the axis follows a curved tool's surface instead of each facet; one axis per triangle, so where the boolean cuts a triangle it interpolates one planar map), in the target's object space (`Space::Object`) or in world space through `target_to_world` (`Space::World`, so the UVs of cuts in neighbouring bodies line up). Where the picture starts and which way it goes on that axis is section "Pictures on faces".

`to_mesh(mesh, error, smoothing_angle)` returns one submesh per material slot in ascending order, the triangles in a canonical order (by material, then by their vertex positions with the smallest vertex first, winding kept) and the vertices numbered by first use, so equal solids give equal bytes whatever order Manifold produced. With `smoothing_angle >= 0` (degrees) the normals are recomputed: faces meeting at a vertex within the angle share an angle-weighted normal, sharper edges split the vertex; the tangents follow from `uv0` (`smooth_normals`, `compute_tangents`). `to_model(mesh, name)` makes an `assets::Model` of one node and one primitive per submesh, materials `material_<slot>` with a greybox palette, for the exporters and the bake.

## Pictures on faces

`CsgUvLayout` (`jage/csg/csg.hpp`, a schema enum) says how the UVs of a planar face lie. `CsgCombine.uv_layout` and `CsgBody.uv_layout` hold it for a component, `CutFaces::layout` for one carve.

| | `Upright` (0) | `Legacy` (1) |
|---|---|---|
| u, v | `right / scale + offset.x`, `1 - up / scale + offset.y` | `right / scale + offset.x`, `up / scale + offset.y` |
| right and up are measured from | the lower left corner of the shape's box | the shape's origin |
| in world space from | the world's origin | the world's origin |
| a picture | stands as on an imported board, tangents of handedness 1 | is mirrored top to bottom, tangents of handedness -1 |
| who has it | a component of version 2, so every new shape | a component of version 1, C++ solids and `CutFaces` that name no layout, shape trees |

The axes are those of a person who looks at the face from outside the solid. Right, up and the normal are right-handed, so a picture reads from left to right:

| Face | right | up |
|---|---|---|
| `+x`, `-x` | -z, +z | +y |
| `+y` | +x | -z |
| `-y` | +x | +z |
| `+z`, `-z` | +x, -x | +y |

- **Scale.** Shapes larger than 1 m keep one copy per `scale` metres. A cube of 1 m shows a picture once on each of its six sides, edge to edge.
- **Round sides** with the projection `Shape`: right goes around the axis and ends at the seam at +x, up is the height above the bottom, on a sphere the way from its lower pole.
- **Wedge** with the projection `Shape`: up is uphill on the slope.
- **Stairs and polygons** use the box around the whole shape, so a picture runs on from step to step.
- **What a brush cuts** is seen from inside the opening: the axes turn with the face, and the start is the box of the cutting brush, whose face settings count there. A brush that is cut out of a cutting brush looks outwards again (`BrushPictures::cut`).
- **What is carved out of a `CsgBody`** starts at the box of the body's source, because the settings stand on the body.
- **Which layout counts.** The root combine's holds for every brush below it, as its `uv` does. A body reads its layout with its source: when it is made, after `reset` and after a restore.

What was made before keeps its bytes. A `CsgCombine` or `CsgBody` without `"$v"` is of version 1, and its migration writes `Legacy`: scenes, prefabs, saves and baked chunks. A stored prefab edit that names no version reads the same way (`scene::unnamed_version`). A file is written in its old form until somebody edits the component. `CsgTree::hash` mixes the layout only when it is not `Legacy`, so an older snapshot still knows its results.

A world's chunks are packed once more after this change, because the key of a package holds the schema's fingerprint; chapter 41, "Measured: client residency", has the time for a large world. A package of an older bake still loads: `load_baked` migrates its rows (chapter 06, "Baked chunks").

Tests: `csg.pictures` (upright, unmirrored and with the tangents of an import on all seven shapes, three projections, two spaces, outside and in a cut; the start and the metre; a body's own and cut faces; a scene of version 1 with pinned hashes, saved, edited and loaded again; a snapshot section of version 1), `csg.render` `a_letter_and_a_normal_map_lie_on_a_made_cube_as_on_an_imported_board` (reads a letter on all six sides and compares a lit dome with the one on the board), `editor.csg` `a_cube_of_the_create_menu_shows_a_picture_once_and_upright`, `services.csg` (the C# default).

## Off the main thread

`csg::submit(work, name)` runs a function that returns a `Solid` as one job on the job system (chapter 05) and returns a `Task`: `done()` polls without blocking, `take()` returns the result (helping the job system while it waits), `ran_on_worker()` names the worker. A game issues its carves this way and swaps the mesh in on a later frame; independent bodies carve in parallel, one job each, while Manifold itself stays sequential.

## Trees

`solid_from_json(node, out, error)` evaluates a JSON tree, the form the CLI and agents use: primitive nodes `{"box": [x, y, z]}`, `{"sphere": r}`, `{"cylinder": [h, r]}`, `{"cone": [h, r]}`, `{"wedge": [x, y, z]}`, `{"stairs": [x, y, z], "steps": n}`, `{"extrude": [[[x, z], ...], ...], "height": h}`, `{"hull": [[x, y, z], ...]}` or `{"hull": node}`, `{"mesh": "<model file>"}` (the first primitive of a glTF, GLB or FBX; `jage build` ships the file with a tree that is a `.json` asset, chapter 28, "Models with their own file"), operation nodes `{"union": [...]}`, `{"subtract": [...]}`, `{"intersect": [...]}` (two operands as one boolean, more as a batch) and `{"trim": [nx, ny, nz], "offset": o, "of": node}`; every node takes `"at"`, `"rotate"` (quaternion xyzw), `"scale"`, `"material"` and `"segments"`. An unknown node names the accepted ones. The faces of a tree have the `Legacy` layout (section "Pictures on faces").

## Greybox brushes

For a still, `jage render` builds the initial combine and body meshes before drawing. The `csg.render` test compares every pixel of a static brush with the same view after a simulation step and also checks that removing the brush changes the picture.

Greyboxing in the editor: brushes that add, cut and intersect (`jage/csg/brush.hpp`, server-safe, so a game builds the same geometry at run time). Two components:

- `CsgCombine`, the root of a greybox: `operation` (what it applies when nested in another combine; a nested combine groups its children and applies this one operation, while materials, UV defaults, smoothing and the collider are the root's), `smoothing_angle` (degrees, below 0 the shapes' normals stay), `collider` (`None`, `Exact`: the result's triangles, `Convex`: a hull per connected part), `materials` (an asset id per material slot; without a list, as Create makes a shape, the block draws with the default material, and an empty entry in a list is a lost material the renderer warns of), `uv` (material slot and UV projection of every face without its own entry), `uv_layout` (section "Pictures on faces") and `bake_path` (the model `csg.bake` writes, relative to `assets/`, default `csg/<name>.glb`).
- `CsgBrush`: `shape` (`Box`, `Cylinder`, `Sphere`, `Cone`, `Wedge`, `Stairs`, `Polygon`), `operation` (`Add`, `Subtract`, `Intersect`), `size` (box, wedge and stairs: the size; sphere: the diameter in x; cylinder and cone: the diameter in x and the height in y; polygon: the height in y), `segments`, `steps`, `points` (the polygon's outline on the xz floor) and `faces`, one `CsgFace` per face group: `material` (an index into the combine's `materials`), `projection` (`Shape`: the primitive's own UVs in metres; `Box`: the triangle's dominant axis; `Triplanar`: the axis of each triangle's smooth normals, as for cut faces), `space` (`Object` or `World`), `scale` (metres per UV unit) and `offset`. The face groups are, in this order: box and stairs `+x`, `-x`, `+y`, `-y`, `+z`, `-z` (the stairs' treads are `+y`, their risers `-z`); wedge `+x`, `-x`, slope, bottom, back; cylinder, cone and polygon side, top, bottom; sphere one surface (`face_count`, `face_name`). Box, cylinder, cone and sphere are centred on the brush's origin; wedge, stairs and polygon stand on its y = 0, as the primitives above.

The combine order is the hierarchy order: a combine starts with its first child whatever that child's operation, and every later child applies its own operation to the result so far; a brush starts with its own shape and its children apply to it; a nested combine contributes its own result with its `operation`; a disabled entity below the root (the `Enabled` component of a document, the ECS enable bit of a world, chapter 06) and a child without a CSG component are left out. A disabled root still evaluates when a command asks for it (`csg.bake` hides the combine it baked and can bake it again), while the viewport and the runtime system skip it: `update_combines` builds nothing for a root whose bit is off and gives back its result and render child, and physics reads the same bit (chapter 35), so a disabled combine has neither a mesh nor a body and the two systems agree on what a disabled entity is. A `CsgBody` follows the same rule (`csg.body`: `a_disabled_body_applies_nothing_and_draws_nothing_until_it_is_enabled_again`): `update` applies no operation and raises no event for a disabled body and takes its mesh out of the render table, the operation log and the source stay, and the body goes on from them when it is enabled again; a body that `when_empty = Disable` disabled stays out of both tables the same way. `brush_mesh(brush, defaults, to_world, mesh, error)` builds the brush as a `csg::Mesh` with one submesh per material slot: every triangle of the primitive goes to the face group of its geometric normal, takes that group's slot and UVs (the projection rule of the cut faces above, divided by `scale` plus `offset`; `World` projects through the brush's world matrix, so neighbouring brushes' UVs line up) and the tangents follow from the UVs; Stairs are built as one box brush per step (the layout of `Solid::stairs`, each step with the stairs' face groups) united, because re-importing the float mesh of `Solid::stairs` can round a sliver of a riser shut and is refused as degenerate; their `brush_mesh` is that union's mesh. `brush_solid` turns a brush's mesh into a solid with `Solid::from_mesh`, which carries each submesh's slot as Manifold's face id through every boolean, so a face's material lands in the result's submesh of that slot. `tree_from_document(doc, combine, tree, error)` and `tree_from_world(world, entity, tree, error)` copy a combine's subtree (brushes, local and world matrices, settings) into a `CsgTree`, which `evaluate(tree)` turns into the solid in the combine's frame without touching the document or the world, so it runs on a job; `CsgTree::hash` covers every input, `evaluate_combine` does both steps, `combine_mesh` extracts the mesh with the smoothing applied. `collider_from(result, mesh, mode)` gives the `ColliderShapes` of the CsgBody section. Snapping: `snap(value, step)` and `snap(point, step)` round to the grid, `vertex_snap_offset(vertices, target, offset)` is the move that puts the nearest of `vertices` onto `target`, `brush_world_vertices(brush, to_world)` the brush's corners.

At run time the system `csg.combines` (late simulation, every `Simulation`) rebuilds each root combine whose tree hash changed as one job (`update_combines(world, wait)`; on a fixed clock, `scripting::fixed_clock()`, it waits for them, so a deterministic run never races the job pool), keeps the previous result until the new one is ready (it returns true while one is building; with `wait` it finishes the tree as it stands, past a running job of an earlier one), and hands the mesh with the slot materials to `set_render_mesh` (the renderer glue of the CsgBody section draws it); `combine_result` and `combine_collider` read the result and its collider. `combine_status` says where a combine stands: NotACombine, Nested (a combine inside another, whose root holds the result), Pending (no result yet), Failed (the last result is not a valid solid) or Ready. A Csg collider waits for Pending without a diagnostic and adds nothing to a Failed combine (chapter 35, "Shapes"); the moment a job finishes in does not reach the physics' body ids, which are reserved before the result exists (chapter 35, "Determinism"). The CSG reports its own failures once per evaluation: a brush it refuses as a Warning `csg: brush <id>: <reason>` (the brush is left out of the result), a result that is not a valid solid as an Error `csg: CsgCombine <id>: <error>`; a brush at a non-finite position fails the combine with "a vertex is not finite" (`physics.shapes`).

In the editor (chapter 14) the Scene view draws a combine as every other mesh: `SceneView` runs `update_combines` on the world it shows without waiting, so a changed tree is rebuilt on the job system and the previous result stays on screen until the new one is ready, also while a brush is dragged and through an edit that builds the mirror's world again (`adopt_combines` hands the results and running jobs to the same entities by StableId); then `sync_render` gives the results to the view's renderer before it extracts (`CsgSource::begin_frame` also syncs before runtime uploads and extraction and the Game View calls `sync_render` beside `bind_greybox_materials`, so a second renderer drawing the same world registers the CSG runtime mesh ids before awaiting assets). So a greybox has the scene's depth, its slot materials (the rows that draw them are the render children: both views' streamers read them beside the frame as they read any row's material, and a material that is still read leaves its part out; `bind_greybox_materials` binds them only for a renderer without a streamer; test `editor.asset_reads` `a_greybox_material_placed_or_undone_waits_for_no_file`; a changed material file shows as on any other mesh: `editor.gameview` `an_edit_mode_material_change_binds_into_the_view`), light, shadows and fog, a click picks its combine, and selecting the combine outlines its mesh. A command, a pick or a screenshot (`SceneView::render_now`) waits for the results. Over the frame stay the editing aids of `csg_preview_update` (`jage/editor/csg.hpp`): subtract brushes as orange wireframes and intersect brushes as blue ones (their feature edges), the selected brush outlined in the accent. Only without a graphics backend the panel paints the results itself, flat-shaded, sorted far to near and back faces culled, in the greybox palette of `to_model` per material slot. Dragging a brush with the move tool snaps its position to the grid step (0.25 m until `csg.snap` sets another), with shift held its nearest vertex snaps onto the nearest vertex of another brush of the combine within half a metre; the scale tool changes a brush's `size` in grid steps instead of its Transform scale. The inspector edits both components through their schema; a buffer of structs such as the face list shows each element as a block: a head with `Element i` and its remove button, then a row per field (before, the fields of an element squeezed into one row and ran off the panel), the hierarchy shows a combine icon and each brush's operation as its icon (`csg-add`, `csg-subtract`, `csg-intersect`, the operation as the tooltip). Every edit is a scene command, so undo restores the previous result. The commands, each with its `jage edit` twin and MCP tool:

- `csg.combine.create` (`name`, `parent`, `position`, `materials`, `smoothing_angle`) and `csg.brush.create` (`shape`, `operation`, `parent`: the combine, by default the primary's, `size`, `position`, `rotation`, `index`, `segments`, `steps`, `points`, `faces`, `name`): an entity with Transform and the component in one undo step; the command log records the assigned local and stable ids.
- `csg.brush.operation` (`id`, `operation`) and `csg.brush.order` (`id`, `index` or `delta`): the operation and the place in the combine order; the result lists the new order.
- `csg.snap` (`id`, `grid`, `size`, `target`): to the grid step (position, and with `size` the size), or with `target` the brush's nearest vertex onto that world point; `grid` also becomes the viewport's step.
- `csg.rebuild` (`id`) waits for the rebuilds and reports each combine; `csg.info` (`id`: a combine, or a brush alone in its frame) gives volume, area, bounds, triangles, vertices, the submeshes with their material slots and the mesh hash.
- `csg.collider` (`id`, `mode`: `Exact` or `Convex`) sets the combine's collider mode and reports the triangles or the hulls with their point counts.
- `csg.bake` (`id`, `path`, `hide`) writes the result as a static model through `to_model` and `assets::save_glb`: one mesh and node per material slot named `<name>_<slot>`, the collider as extra meshes `UCX_<name>_<i>`, scans the asset database (the model imports like any glTF, `jage assets scan` reports no issue), and creates `<name> Baked` beside the combine with the combine's Transform and a MeshRenderer per slot on the model's `mesh:<name>_<slot>` sub-asset with the slot's material, then disables the combine (`hide`, default true). Re-baking writes the same path, so the manifest keeps the asset id and every reference stays; the baked entity is replaced under its local and stable id. In a window the model is written and imported on a job, and the baked object is placed when it is there.
- `csg.export` (`id`, `path`): a combine's result or a brush as `.glb` or `.fbx` (`assets::save_glb`, `save_fbx`), the path absolute (served only on the full surface of the debug channel, chapter 44) or relative to the project, always joined below it (`project_file`); the Blender bridge calls it.

### Combine evaluation scaling

Within each combine or brush node, `fold` groups contiguous runs of children that share the same operation (`Add`, `Subtract` or `Intersect`) and evaluates each run of three or more operands through `batch` (`Manifold::BatchBoolean`, balanced binary tree). Child-order semantics follow the hierarchy: the first child starts the result whatever its operation, immediately following `Add` children join that initial union batch, and any operation switch flushes the current run before starting the next.

`tree_from_world` composes each node's world matrix directly from `Transform` or `AffineTransform` along `Parent` (`scene::world_matrix` at the root, `parent_world * local` for descendants), matching `tree_from_document` even before `TransformSystem` runs on step 1 so `csg.combines` evaluates each combine once with its true world-space UVs. When the job pool has at most one worker (`--jobs 1`), `update_combines` runs the queued task on worker 0 instead of leaving it pending.

Measured on Apple M5 Pro (`macos-clang`, standalone six-storey stair-core bench, all `Add` boxes with world-space Box UVs and six per-face slots, `Exact` collider, `evaluate` + `combine_mesh` total):

| Box brushes | Time (`evaluate` + `combine_mesh`) | Triangles |
|---:|---:|---:|
| 10 | 2.0 ms | 126 |
| 25 | 3.3 ms | 376 |
| 50 | 7.4 ms | 924 |
| 100 | 13.9 ms | 1,966 |
| 158 | 21.1 ms | 3,152 |
| 200 | 25.3 ms | 4,104 |
| 400 | 45.5 ms | 8,360 |

Test `csg.greybox` `two_hundred_box_unions_evaluate_under_one_second` pins the single `csg.batch` call (`csg.boolean == 0`), the sub-second bound for 200 box unions, deterministic rebuild hash, world-path parity with `tree_from_document` before and after `TransformSystem`, single-worker (`--jobs 1`) publication through `Simulation`, and contiguous `Add`, `Subtract` and `Intersect` run parity against sequential `boolean` volumes.

## CLI and probe

- `jage csg eval <tree.json|{json}> [--smoothing deg]`: the solid's volume, area, bounds, genus, triangle and vertex counts, its submeshes with their material slots and triangle counts, and the mesh hash.
- `jage csg check <model.gltf|glb|fbx>`: whether the model's first mesh is a closed solid, with the reason when not.
- `jage csg bench [--carves n] [--segments n]`: carves `n` spheres of radius 0.3 m one after another into an 8 x 4 x 0.5 m wall with the cut faces rewritten and the full mesh extracted after each, as a game does; prints mean, median, 95th percentile and maximum per carve, the final triangle count and volume.
- Probe `csg/booleans` in `jage test-scene --headless`: a 2 m box minus a sphere at its corner has the box's volume minus an eighth of the sphere, two runs give the same mesh bytes, an open mesh is refused by name.
- Probe `csg/greybox`: a combine of a 4 x 2 x 4 m box, a subtracted cylinder through it and a wedge beside it has the box's volume minus the cylinder's part plus the wedge's, and two rebuilds give the same mesh bytes.

Profiler zones (subsystem `csg`): `csg.import`, `csg.boolean`, `csg.batch`, `csg.carve`, `csg.cut-faces`, `csg.hull`, `csg.trim`, `csg.split`, `csg.decompose`, `csg.extrude`, `csg.mesh` (the mesh extraction and canonical ordering; the booleans themselves run inside `csg.boolean`, `csg.batch` and `csg.carve`), `csg.smooth`, and for the greybox brushes `csg.combine.brush` (a brush's mesh), `csg.combine.evaluate` (a combine tree), `csg.combine.mesh` (its mesh extraction), `csg.combine.update` (the runtime system) and `csg.combine.preview` (the editor's pass).

Tests (`engine/csg/tests`): `csg.solid` (import validation with named reasons; union, subtract and intersect volumes of two offset unit boxes within 1e-9; hull contains its points and is convex, two disjoint boxes decompose in two, a plane trim halves a box, split; an operation runs on a job worker while the main thread polls), `csg.carve` (cut-face UVs of the projection in world space, unit tangents orthogonal to the normals, kept vertices with their source UVs bit for bit, kept and interior submeshes; repeated runs byte-identical), `csg.tree` (a JSON tree equals the calls, an unknown node names the accepted ones), `csg.greybox` (a combine of a box minus a cylinder plus a wedge has the expected volume and reordering the children changes it as the order says, a disabled brush and a nested combine; a per-face material lands in its submesh before and after the boolean and the face's Box projection applies in object and world space; grid snap and the vertex snap offset; the world system rebuilds a combine whose brush changed, hands the mesh to the render table and publishes one convex hull per part; a waiting update builds the changed tree past an earlier job; on a fixed clock the world system finishes a combine on its first step). The editor's tests (`engine/editor/tests/test_csg_editor.cpp`, `editor.csg`): a property change rebuilds the preview to the new result hash and undo restores the previous hash, as do the operation and the order; grid snap and vertex snap through `csg.snap`; the bake imports without an issue in `jage assets scan`, carries the UCX_ colliders and a MeshRenderer per slot, and a re-bake keeps the asset id and the baked entity; every `csg.*` command gives the same result through `jage edit` and through MCP, the baked models byte for byte.

## CsgBody

`CsgBody` (`jage/csg/body.hpp`, component in the schema, C# `Jage.Components.CsgBody`) is a carvable, destructible body: what github.com/JohannHotzel/manifold-csg-unity's CsgBody does, with UVs, tangents and an interior material on the cut faces, which that package lacks.

| Field | What it does |
|---|---|
| `source` | the `CsgShape` the body starts as and resets to: `Box` (size), `Sphere` (diameter in x), `Cylinder` and `Cone` (diameter in x, height in y), `Mesh` (a closed mesh asset, scaled by size) with `segments` |
| `material`, `interior_material` | material assets of slot 0 (the source's faces) and slot 1 (the faces carving leaves) |
| `collider` | `Exact` (the result's triangles), `Convex` (one convex hull per connected part, their union covers the result), `Keep` (the collider stays as it was) |
| `when_empty` | `Destroy` (the entity with its subtree), `Disable`, `Keep`, applied when the volume falls below `min_volume` |
| `projection`, `uv_space`, `uv_scale` | the cut-face UVs (section "Cut faces, materials and smoothing") |
| `uv_layout` | how pictures lie on the source's faces and on cut faces (section "Pictures on faces"; replicated) |
| `smoothing_angle` | degrees; faces within it share normals, below 0 the stored normals stay |
| `density` | kg per cubic metre; `mass` is density times the remaining volume |
| `sequence`, `volume`, `mass`, `parts` | written by the system: operations applied (replicated), current volume, mass and connected parts |

```cpp
#include "jage/csg/body.hpp"
namespace csg = jage::csg;

const ecs::Entity wall = world.create<scene::Transform, csg::CsgBody>();
csg::CsgBody& b = *world.get<csg::CsgBody>(wall);
b.source = {csg::CsgShapeKind::Box, {8, 4, 0.5f}, 24, {}};
b.interior_material.id = rubble;
b.density = 2400;  // concrete
csg::CsgShape blast{csg::CsgShapeKind::Sphere, {0.6f, 0.6f, 0.6f}, 24, {}};
const std::uint32_t seq = csg::carve(world, wall, csg::CsgOp::Subtract, blast, csg::Mat4d::translation(hit_point));
// the simulation runs csg.bodies every step: the result, collider, mass and events arrive on a later step
for (const csg::BodyEvent& e : csg::take_events(world)) { /* Carved (sequence, volume, removed), Split (parts), Emptied */ }
```

- `carve(world, body, op, shape, shape_to_world)` queues an operation and returns its sequence; the pose is stored in the body's space (three axis columns and the origin in single precision, `CsgPose`), so a moving body keeps its holes and server and clients build the same matrix. `reset(world, body)` returns to the source and clears the log. `operations(world, body)` is the log, `apply_operation` appends one received from elsewhere (in sequence order, duplicates ignored, gaps held back).
- The system `csg.bodies` (late simulation, attached to every `Simulation` through `register_world_systems`; `update(world, wait)` runs it by hand; on a fixed clock it waits for its jobs) initialises new bodies from their source, starts the pending operations of each body as one job (`csg::submit`; bodies carve in parallel, one job each), and when a job is done writes the mesh, the collider, `volume`, `mass`, `parts` and `sequence`, raises one `Carved` event per operation (its sequence, the volume after it and the volume it removed), `Split` when the operation left more connected parts, `Emptied` and the when-empty policy. `take_events(world)` returns them; the schema events `CsgCarved`, `CsgEmptied` and `CsgSplit` are the same payloads for gameplay code and the C# surface.
- `body_mesh(world, body)` is the result (`Mesh`, submesh per material slot), `body_collider(world, body)` the `ColliderShapes` (mode, version, triangles or hulls). The collider is physics-neutral data: the physics layer (row 16) builds its mesh and convex shapes from it; mass by volume is already in `CsgBody::mass`.
- `result_hash(world, body)`: the hash of the result mesh, the determinism check of the networked case.
- Lifetime: the body tables (`release(world)`) and the greybox combines (`release_combines(world)`) are kept by the world's address and end with it, with the world's `Simulation` and, through `ecs::on_world_destroy` (chapter 6), with a world destroyed that has none, so a world built at a destroyed one's address starts without its bodies, operation logs, meshes and combine results (tests `csg.body` `a_world_built_at_a_destroyed_worlds_address_starts_without_its_bodies` and `csg.greybox` `a_world_built_at_a_destroyed_worlds_address_starts_without_its_combines`, which failed before: the second world answered the first one's bodies). The tables sit in holders that are never destroyed.
- `bind_mesh(asset_id, primitive)` makes a mesh asset available to `CsgShapeKind::Mesh`. Every renderer binds the meshes that the `CsgBody.source` of its world name (the renderer's mesh primitive sink). Where none runs, the road of the mesh colliders binds them (`physics::bind_document_meshes`, chapter 35, "Shapes"): the bake of a scene or a chunk and a server's load of a scene or a prefab bind the source of every `CsgBody` of the document before its entities are made, on both roads the first primitive of the mesh.
- A mesh no document named: a body or a cut of a simulated world that names a mesh nobody bound (a body made by code, a chunk's row on a server, a mesh as the tool of a cut) asks the binder of `set_mesh_binder` for it, once per world and mesh. The script services set one over the project's asset database beside that of the colliders (`bindings::bind_project`); on a frame thread a background job reads the mesh, with its import and the comparison with its source, from the live database where there is one and else from one of its own (`physics::bind_body_mesh`). While somebody reads it (`MeshRead`), the body has no result yet, its cuts queue and physics holds its step as it does for a pending mesh collider; `awaits_mesh(world, body)` says so. The bodies of a snapshot get theirs at once, since the restore carves them again; one whose mesh is still being imported waits, and once it is there a job carves it again as the snapshot says, while the ticks go on. A world without a simulation asks nobody: a body nobody carved is built again once its mesh is there.
- A body whose mesh does not bind (missing, no import, not closed) is empty and collides with nothing, and a cut with it cuts nothing. A Warning names the object and the mesh: `yard: CsgBody "Shard" is empty and collides with nothing: pane.obj is no closed solid: ...`. Who reads the mesh for a document says it once in the process, until the mesh binds or another project opens (`refuse_mesh`, and `MeshRead::refuse` for a read that may outlast its project); a mesh only a world named is said once per world, by the first body that names it. It is one message a mesh, not one a body. Neither a load nor a bake fails for it. Tests: `csg.body` `one_whose_mesh_nobody_bound_says_so_once_by_its_name`, `one_asks_for_its_mesh_and_waits_while_it_is_read`, `one_of_a_snapshot_asks_for_its_mesh_at_once`, `one_of_a_snapshot_waits_while_its_mesh_is_imported`, `one_of_a_snapshot_is_carved_again_beside_the_ticks` and `one_that_names_no_mesh_says_so_once_and_a_late_refusal_ends_with_its_project`; `physics.shapes` `document_meshes_bind_the_model_a_csg_body_starts_as_and_name_one_that_is_not_closed`, `a_csg_body_whose_model_file_is_gone_refuses_no_document` and `the_first_bind_of_a_csg_bodys_model_survives_a_held_import`; `services.scenes` `a_body_of_a_model_stops_a_figure_where_no_renderer_runs`, `a_body_of_a_model_in_a_streamed_chunk_stops_a_figure_on_a_server`, `a_cut_with_a_model_opens_a_wall_where_no_renderer_runs`, `a_cut_with_a_model_that_only_the_live_database_knows_opens_a_wall` and `a_cut_with_an_imported_model_is_compared_with_its_source_beside_the_frame`.
- Rendering: `jage_csg_render` (not in the server profile) registers a renderer extension: every renderer draws the CSG render table, CsgBody results and any mesh a subsystem sets with `set_render_mesh(world, entity, mesh, slot_materials)` (the greybox brushes), as one runtime mesh with one render child per submesh whose `MeshRenderer` takes the slot's material; it syncs in each primary frame (`sync_render` does it at once). The render children belong to the world (`render_children`), one list however many renderers draw it, and each renderer names its runtime mesh by the world's token and the entity, so the Scene view and the Game View share the edit mirror's children; `prune_render_children` destroys those whose mesh left the table. Each newly created render child takes its parent's world matrix (`scene::world_matrix`) as its initial `LocalToWorld`, so a combine or carved body that becomes ready after a simulated world's transform pass draws at its world transform on its first frame instead of at the origin and still follows later moves of the parent. Scene material loading (`bind_project_assets` and streamed asset prefetching) binds every material referenced by `CsgCombine.materials`, `CsgBody.material` and `CsgBody.interior_material` (and feeds `CsgBody.source.mesh` to `bind_mesh`; in a view with a streamer the mesh is read beside the frames, and in a world without a simulation a body nobody carved is built again once its mesh is there), so CSG shapes render with their authored materials in `jage play`, `jage render` and the editor without a `MeshRenderer` workaround; for a renderer with a streamer that waits for assets (the editor's views) the scene's binding leaves these materials to it, as those of a `MeshRenderer`, so a changed material file shows in them; in a non-simulated render such as `jage render`, `jage_csg_render` also builds unstarted combines and bodies on the first frame before syncing render children. Test `csg.render` (a native backend): a carved body draws two children, the source material and the interior material, `a_render_child_created_after_the_transform_pass_keeps_its_parents_world_matrix` pins the first-frame world matrix and rendered frame against `compose_scheduled`, and `csg_shape_materials_load_with_the_scene_and_render_their_colour` pins a red `CsgCombine` and a blue `CsgBody` loaded through `bind_project_assets` in both non-simulated and simulated worlds.

Measured with `jage csg bench --carves 100` (spheres of 0.6 m, 24 segments, into an 8 x 4 x 0.5 m wall, cut faces rewritten and the full mesh extracted after each carve; final 24 178 triangles, volume 12.822272601221991 on both machines):

| Machine | Mean per carve | Median | 95th percentile | Max |
|---|---|---|---|---|
| Apple M5 Max, macos-clang, load about 7 | 7.19 ms | 7.58 ms | 12.00 ms | 13.58 ms |
| the Linux test server container, Xeon E5-2690 v4, linux-clang, host load about 20 | 35.7 ms | 39.8 ms | 58.7 ms | 62.6 ms |

A carve costs about linear time in the triangles of both operands, so the time grows as the wall fills with holes; a game keeps big structures as several bodies (each wall segment its own) and lets them carve in parallel on the job system. `--body` runs the same carves through a `CsgBody` (queued, run as a job, collider, decomposition, mass and events included): on the M5 Max mean 8.15 ms, median 8.69 ms, 95th percentile 12.67 ms, max 12.92 ms per carve.

## Snapshots

The results of `CsgBody` and `CsgCombine` live beside the ECS and take part in world snapshots (chapter 06) with the section `CSGB` (version 2, which also reads version 1 as the `Legacy` layout; `jage/csg/snapshot.hpp`, `src/snapshot.cpp`), which comes back before physics' own, so a Csg collider finds its result (chapter 35, "Snapshots").

- A `CsgBody`: its source with its layout, the log of its operations and how many of them were applied, in the runs that applied them with their cut-face settings and the body's place then, the operations past a gap, and the collider mode. Never the result's mesh: the restore carves it again from these and waits for it, which gives the same bytes. A body with `Keep`, or one that was reset, carries the collider it keeps.
- A `CsgCombine`: whether it had a result, and that result's collider where its brushes changed since. Its result comes from the brushes.
- The events not yet taken.

A result that is still the captured one stays and is not built again. A snapshot from before the section leaves the results as they are.

`ColliderShapes::version` is a hash of the collider's mode and arrays: the same collider has the same version in every world and process.

The section is untrusted input: an operation, shape, pose or collider point that is not finite, an index beyond the vertices, runs that apply more than the log holds, or a list out of order refuses the snapshot before the world is touched ("snapshot: the CSG section is truncated or inconsistent").

## Networked games

Decided 2026-10-30: server-authoritative replication of the operation list, not of the result mesh. The server is the only one that carves. Every `Simulation` carries the systems `csg.net-send` (late simulation) and `csg.net-receive` (simulation, before the game's systems); they act when the simulation's world belongs to a networked session: a session of the process registry (C#, the bootstrap, hosted servers) by itself, an in-process host's session (`LocalHost`, the editor's multiplayer play) once named with `install_net(session)` (`jage/csg/net.hpp`) for as long as the returned pointer lives. A server sends each ghost body's log as `CsgNetOperation` events (the ghost id, sequence, operation, shape and pose; route server to clients, reliable) to every connection in game from where that connection stands, so a client that joins late receives the whole log from the first operation, and forgets connections that left; a client holds operations of ghosts that have not arrived yet and applies them in sequence, clearing the held map whenever the session closes, loses its connection or moves to another server so operations from a previous server never reach a new server's ghost with the same local id. An operation is under 100 bytes on the wire against a result mesh of hundreds of kilobytes, and the log replays to the same mesh because:

- every input is the same: the source shape from the prefab both sides register, the pose in single precision as the server stored it, the shape parameters, and `uv_layout`, which the server's ghost brings with it;
- the computation is deterministic: Manifold sequential under the STRICT floating-point class, JAGE's own primitives with `detmath`, Manifold's own trigonometry, canonical mesh output (section "Cut faces, materials and smoothing"). On one platform the result is byte-identical (`csg.carve`); `csg.body` pins the hash of a fixed twelve-carve sequence in both layouts (`Legacy` `bf9efad57473b189`, the same on Linux x86-64 and macOS arm64, measured 2026-10-30; CI holds Windows to it);
- gameplay on the server never depends on a client's mesh: the server's collider and mass are authoritative, a client's mesh and collider are presentation and prediction.

Test `csg.net`: a server and a client in one process (`LocalHost`), six carves on the server's ghost reach the client with the same result hash and sequence 6; a client added after the carves converges to the same hash. `install_net` names the session by its world's address and the name goes with the world (`ecs::on_world_destroy`; `net_installed(world)` asks, comparing the address only), so a world built at a destroyed session's address never finds a dangling `Session`; each install carries a token, so the end of an older handle leaves the name a later `install_net` of the same session made (tests `a_destroyed_sessions_world_leaves_no_session_named` and `an_older_handles_end_keeps_the_later_install`, both failing before). An operation the server sent before a close no update read reaches the step after a `Join` marked as the earlier connection's (`ReceivedEvent::earlier_connection`, chapter 29), and `csg.net-receive` leaves it, so the body the server ghosts with that id for the new connection is never carved by it (`csg.net` `an_earlier_servers_operation_after_a_rejoin_leaves_the_new_body_unchanged`). `held_operations_do_not_cross_disconnect_or_server_handover` covers what the client held before a close: it drops every held operation when the session or its connection goes, when a step lists the connection's close or a welcome, and when the connection id changes, so an operation of a ghost that never arrived from one server is not applied to the ghost another server (after a disconnect and join, or after `switch_server`) gives the same id; operations the new connection sends after its welcome are held and applied as before. The receive skips a step's events only while the link is not Connected at that step, so a step that reads an old close and a new welcome together still applies the new server's operations (the old connection's are marked `earlier_connection` and left; `disconnect_and_reconnect_within_one_step_keeps_the_new_servers_operations`).

## C#

`Csg.DefaultUvLayout` is the layout `Csg.Brush` gives a body, and `Csg.Combine` one whose first operand is no `CsgBody`; a combine of a body takes that body's. The value stands on the game that sets it, `Upright` until then, and goes with it, so `Setup` sets it on every load. It does not reach a component a game creates itself: `world.Create<Transform, CsgBody>()` and `new CsgCombine()` are `Upright` until the game writes their field. Two peers of a networked world agree either way, because the field is replicated.

`Csg.TakeEvents(world)` returns the world's own list, refilled by the next take of that world: copy what you keep past it. A step without events allocates nothing (no list, no parse; `RunnerPassingFrameCalls`, chapter 22 "Calls a game makes every frame"); a native error gives an empty list; worlds on different threads take their own events side by side, and the world's destruction drops its list. `TakeEvents` and `State` use `csg_events_snapshot` and `csg_state_snapshot` (chapter 22), which return one owned JSON result and its exact length. A large event batch is taken once and freed after decoding; `services.snapshots` checks 64 ordered events and an empty second drain.

`Jage.Csg` (csharp/Jage.Runtime/Csg.cs) over the ABI functions `csg_carve`, `csg_reset`, `csg_update`, `csg_events` and `csg_state` (`JAGE_ABI_CSG`, appended after the persistence functions): `Csg.Subtract`, `Union`, `Intersect` and `Carve(world, body, op, shape, pose)` (the sequence), `Reset`, `Update(world, wait)`, `TakeEvents` (kind, body, sequence, op, volume, removed, parts), `State` (JSON: sequence, volume, mass, parts, triangles, hash, collider), and the shape helpers `Sphere`, `Box`, `Cylinder`, `Cone`; the components and enums are generated (`CsgBody`, `CsgShape`, `CsgOp`, ...). Test `services.csg`: three subtracts from C# give sequences 1 to 3, three carved events and the mesh hash the C++ API gives for the same carves.

`Csg.Applied` carves with an entity as the tool (`Carve` answering whether the entity is a body), `Csg.IsEmpty` and `Csg.Triangles` read a body's state, `Csg.Combine` makes a new body placed like the first object and carved by the second where it stands, and `Csg.Brush` makes a body drawn as a shape. Test `services.csg` also checks that `Applied` answers false for an entity without a body and that `Combine` of a box and a sphere leaves one body of the box's volume minus the sphere's.
