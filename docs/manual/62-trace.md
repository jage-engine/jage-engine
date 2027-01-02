# 62 - Rays on the processor and the sky a place sees

## Game guide - See where a scene is open to the sky

A street corner is darker than the middle of a square, because houses hide part of the sky. `jage light sky` works that out for every place of a picture, without a graphics card, and shows it in grey: white sees the whole sky, black sees none of it.

### Draw the picture

1. Open a terminal in the project folder.
2. Draw the scene from above. The first name is the project folder, the second the scene.

```sh
jage light sky . main --all --out sky.png
```

3. Look from a place of your own. Name where you stand and where you look, in metres.

```sh
jage light sky . main --all --from 0,1.7,8 --to 0,1.5,0 --out sky.png
```

Blue is the sky itself, where no object stands.

### Choose what stands in the way

Without `--all` only objects count that are marked static (`is_static`) in their Mesh Renderer, and bodies made of shapes. That is right for light that is worked out ahead, because what moves would leave its shade behind. The command says how many objects it left out.

An object whose shadows are switched off stands in nobody's way. A leaf with a cut-out texture lets the sky through its holes. Glass lets through what its material leaves of the picture behind it.

### Make it smoother or faster

| Option | Does |
|---|---|
| `--rays 1024` | looks in 1024 directions from each place; 256 shows the shape of the shade, more is smoother |
| `--size 1920x1080` | sets the size of the picture |
| `--fov 60` | sets how wide the view is, in degrees |
| `--reach 64` | leaves out what stands further away than 64 metres |
| `--report sky.json` | writes the figures into a file |

### Find out how long a scene takes

```sh
jage light rays . main --all
```

It prints how many rays this machine traces in a second on one processor core. A place with 1024 rays takes 1024 of them.

## Engine reference

`engine/trace` (`jage::trace`) answers what a ray meets in a scene of placed meshes. It links `jage::core` and `jage::jobs` alone, so the server, the bake program and a tool without a window have it. `jage::trace_project` beside it reads a project's scene and carries `jage light`; the server profile leaves it out, as it takes the meshes and materials through the renderer's readers. Neither opens a graphics device.

| Header | Holds |
|---|---|
| `jage/trace/vector.hpp` | `Vec3` in doubles, `Placed`: a matrix with its inverse |
| `jage/trace/box_tree.hpp` | `BoxTree`, the tree both others stand on |
| `jage/trace/triangle_tree.hpp` | `TriangleTree`, the triangles of one mesh |
| `jage/trace/scene.hpp` | `Scene`, meshes at their places, with the caller's function for holes and glass |
| `jage/trace/sky.hpp` | `sky_at`, `trace_sky` |
| `jage/trace/scene_of_project.hpp` | `ProjectScene`, a project's scene as a `Scene` |

### The tree

A mesh has one tree, however often it stands in the scene, and one more tree holds the placed meshes. A node has four children, whose boxes one instruction tests together (NEON, SSE; plain code elsewhere). The boxes are split where the surface area heuristic finds the least cost over 16 bins on each axis (Wald 2007). From level 48 on a split halves the number, so no mesh of 2^32 triangles needs more than 80 levels and the walk needs no memory of its own.

There is no limit of meshes, triangles or depth below the 32-bit numbers a mesh counts its triangles with. Of one triangle the tree keeps the three corners and its share of the nodes, together about 58 bytes: 10 million triangles take 579 MB. A mesh that stands in the scene a hundred times takes that once.

Every triangle is tested in doubles, in a space turned so that the ray runs along one axis (Woop et al. 2013). Two triangles that share an edge then get the same number for it with the sign turned, so no ray slips between them. Boxes are floats: each is wider by eight roundings of the tree's largest coordinate, the ray starts at the edge of the tree, and the far distance carries a factor for the rounding of the test (Ize 2013). A box is never missed that way, which the test against every single triangle pins.

A mesh that its bones move keeps its tree: `TriangleTree::refit` gives each triangle its new place and fits the boxes to them, without sorting. The answers are those of a new tree; only a pose far from the first one makes the walk longer. `nearest` with a normal says the plane of the triangle too, which the editor uses for a pointer on a posed mesh.

`Met::front` and `Hit::at.front` say which side of the face the ray came from. The front is the side the corners run counter-clockwise on, also for a mirrored mesh, as the renderer draws it. Of two hits at the same distance the lower mesh counts, then the lower triangle.

### Holes and glass

The library knows no material. `Scene::add(tree, place, true)` marks a mesh whose surface has a say, and `Scene::build` takes the function that answers it: what share of red, green and blue light the surface lets through at that triangle and place. All of it is a hole, which no question reports. None of it is solid. Anything between is glass: `nearest` reports it with its share, `nearest_solid` goes on behind it and gives the product of all panes before the first solid face, and `passes` gives the product over the whole way, or nothing where something solid stands in it. The product is taken nearest pane first, whatever order the tree found them in.

`ProjectScene` gives these answers for a project's materials:

| Material | Lets through |
|---|---|
| Opaque | nothing, from either side |
| Alpha clipping | everything where the alpha is below the cutoff, as the texture's nearest texel has it |
| Transparent, Alpha or Premultiply | 1 minus the alpha, where it draws that side |
| Transparent, Multiply | its colour |
| Transparent, Additive | everything |
| Shader graph | nothing; the reading says so |

### Sky visibility

`sky_at` gives a place its `SkyLight`: `open`, `toward` and `back`. On a surface `open` is the light an even sky of brightness 1 sends onto its own normal. A probe has no normal (`{0, 0, 0}`) and keeps the mean over all directions. `toward` is the mean of direction times visibility over the mean visibility, so it points to the open part. `back` is the share of a probe's rays that first meet the back of a solid face: a probe in the open has none, one inside a wall has all.

The rays lie on a spiral of the golden angle over the hemisphere or the sphere, even in solid angle. The place alone, through `core::Rng`, sets where the spiral begins and how far it is turned. So a place gets the same answer whatever else is traced, on however many threads and in whatever order.

`trace_sky` cuts the places into background jobs of 16 and returns at once. The counter it is given says when the last one is done; a frame reads it and never waits for it.

### The same bytes everywhere

The library is STRICT (chapter 02, "Floating point"): no contraction, sines and cosines from `core::detmath`, and its sorts and partitions are its own or have a full order, as the C++ libraries order equal elements differently. `trace.sky` pins the SHA-256 of a traced scene with a turned house, a bush with holes and a pane of glass, on two and on nine threads. `jage light sky` prints the same digest over its own picture, so two machines can be compared with one line.

### Speed

`jage light rays` measures a scene on one thread, for at least a second each (`--seconds`):

| Kind | Asks |
|---|---|
| Nearest hit | `Scene::nearest` from places in view, in every direction above their surface |
| Any hit | `Scene::passes`, the same rays |
| Sight lines under a metre | `Scene::passes` between two places 25 to 87 cm apart, close to a surface |

It looks from `--from` to `--to`, and from above without them. Without a scene it takes a street of 6,003 boxes, 300 m long. `--model <asset> --copies 100` takes a model a hundred times side by side. Compare rates only from the same view: a view of open ground is several times as fast as one between walls.

### The editor's picking

`surface_ray`, `batch_drop_ground`, `triangles_in_box` and `nearest_vertex` of the editor (chapter 14) ask the same `TriangleTree`. The editor keeps its own list of what can be picked, as that follows what the view draws.
