# 47 - Navigation: the tile bake, the mesh and the order of arrival, queries, links and doors, jage nav, the editor

## Game guide - Find a walkable route

Navigation builds a mesh of places a character can reach. Use a path query to check whether the character can fit through a gap before debugging its movement code.

### Bake the ground

Start with a 3D game that has a `main` scene and `NavSettings`. Static colliders and terrain supply the ground.

```sh
jage nav info
jage nav bake . main --out routes
```

1. Check the agent profile in the scene.
2. Bake after changing a wall, a ramp or a floor.
3. Inspect the resulting tiles and test a route between two points on the ground.

```sh
jage nav tile routes/main.jagenav
jage nav path routes/main.jagenav --from 2,0,2 --to 4,0,4
```

### Diagnose a missing path

| Symptom | Check the profile |
|---|---|
| A doorway is blocked | Radius |
| The agent cannot pass under a beam | Height |
| A step breaks the route | Climb |
| A ramp is missing | Maximum slope |

Use `NavAgent` on the moving character. A `NavLink` can join two separate walkable areas when the character has a way to cross the gap.

### Agents

An agent is a character that walks to a point by itself.

```csharp
using Jage;

public static class Guard
{
    public static void Send(World world, Entity guard, Vec3 post) => Nav.SetDestination(world, guard, post);
}
```

| Field | Meaning |
|---|---|
| `profile` | The size of the character the ground was baked for |
| `speed`, `acceleration` | How fast it walks and how quickly it starts and brakes |
| `stopping_distance` | How far from the goal it stops |
| `avoidance`, `priority` | Whether it walks around others, and who gives way |
| `areas` | The kinds of ground it may use |

You may set the goal every tick, for example to follow a player. The agent looks for a new way only when the goal has moved far enough.

### Links

A link joins two places that a character cannot walk between: a jump over a gap, a ladder or a teleporter.

1. Add `NavLink` and set `start`, `end` and `kind`: `Jump`, `Ladder` or `Teleport`.
2. Turn off `bidirectional` if there is no way back.
3. Raise `cost` if characters should prefer to walk.

Both ends must lie on walkable ground.

### Obstacles

`NavObstacle` closes the ground under a crate, a car or a barrier, and the characters walk around it. Set the size of the object itself; the engine adds the width of the character. When the object has moved, the ground opens and closes with it after a moment.

### Path requests

Ask for a path without an agent, for example to show the way on a map. The answer arrives in a later tick, so many requests do not stop the game.

| Answer | Meaning |
|---|---|
| `Pending` | Not worked out yet |
| `Complete` | The points of the way are there |
| `NoPath` | No way leads to the goal |
| `NoMesh` | There is no baked ground at the start or the goal |

`partial` says that the way ends at the nearest point that can be reached.

### Queries in a world

Ask for walkable ground from a system, not from another thread while the ground is changing. A question at that moment gets the answer `NoMesh` and an error in the log. Ask again in the next tick.

## Engine reference

### Inspecting a stopped agent

The navigation check for Why? reads the agent's path state. Waiting keeps the answer open. NoPath or OffMesh points to Destination and offers to frame the agent without changing its goal. See manual 14, "Why?".

`engine/navigation` (`jage::navigation`, header `jage/navigation/navigation.hpp`) is JAGE's navigation subsystem: navigation meshes baked per tile by Recast from collision triangles, one mesh per agent profile, and queries that give the same bits on every machine and for every order in which tiles arrive.

Two libraries: `jage_navigation` (the bake from triangles, the meshes, the queries, the residency listener; server and client profile) and `jage_navigation_assets` (the section baker that reads projects, documents and the derivation cache; left out of the server profile as `jage_physics_assets` is, and in the closure check of strict consumers). Recast, Detour and DetourTileCache of recastnavigation 1.6.0 build as `jage_recast` (`cmake/JageRecast.cmake`, chapter 02 "Third-party code"); only `engine/navigation/src/recast.hpp` includes their headers, and no public header names their types.

## A creature from spawn to attack range

What a game programmer needs for a creature on a server, in the order of the work. The C# is `tests/services/Creatures.cs`, which `navigation.creatures` runs on a streamed world; the sections after this one say how each part works.

**1. The world's settings.** One `NavSettings` in the singletons of the world document (`scenes/<world>/scene.json`). One profile serves creatures of every size that walk where a person walks: the radius keeps paths off walls, a wide body's reach is the game's collision.

```json
"singletons": {"NavSettings": {"profiles": [{"height": 2.0, "radius": 0.4, "climb": 0.9, "slope": 45, "snap": [2, 4, 2], "max_water_depth": 1.155}]}}
```

**2. The bake.** Ground is every static collider and the terrain; nothing is marked by hand. `jage build`, `jage streaming pack` and a zone on a project folder bake the tiles into the server's chunk packages by themselves. `jage nav bake <project> <world> --chunk <key>` bakes one chunk and prints its tiles, polygons and seconds; with `--out <dir>` it writes `<dir>/<key>.jagenav`, and `jage nav path <dir>/<key>.jagenav --from x,y,z --to x,y,z` answers whether a walk joins two points of that chunk and over which corners (`jage nav tile` lists the tiles). A place a creature should reach and does not: look for a step over `climb`, a slope over `slope`, a gap, or a collider that is missing.

A scene bake needs every mesh collider before it computes the cache key. If a frame requests the bake while a collider mesh still imports, the bake returns an error and writes no tiles. The next bake uses the imported geometry and includes its digest in the key. The `navigation.scene` suite checks the refusal and the completed bake.

**3. What the server loads.** Nothing to call: a chunk's tiles enter the mesh in the tick the chunk activates and leave with it, and the world document's `NavSettings` row gives the search budget (`paths_per_tick`, 64). A world without `NavSettings` has no mesh: `Nav.Sample` is false everywhere.

**4. The spawn.** `Nav.RandomReachablePoint` spreads creatures about a point: every point it draws can be walked to from the middle without leaving the circle, so none stands behind a wall or on a roof. Create the entity with `NavAgent` and `NavPath`; with the `Velocity` drive navigation only says where to, and the game's motor moves the body. A point of the mesh lies on the ground to within a few decimetres (99 of 100 within 0.27 m on a hand-built rocky island), so the body goes onto the nearest hit of a ray from 0.9 m over it to 0.9 m under it (`OnGround`), not onto the point itself. Both components start with their defaults, so set the fields that differ through `world.Get`, never with a whole `new NavAgent`, which is all zeros.

```csharp
public void OnUpdate(ref SystemContext ctx)
{
    World world = ctx.World;
    using var all = _spawners.CollectEntities(Allocator.Temp);
    foreach (Entity spawner in all.AsSpan())
    {
        CreatureSpawner s = world.Read<CreatureSpawner>(spawner);
        Vec3 at = world.Read<Transform>(spawner).position;
        // no mesh under it: its chunk is not loaded yet
        if (s.Done || !Nav.Sample(world, at, default, out Nav.Point middle)) continue;
        world.Get<CreatureSpawner>(spawner).Done = true;
        var random = Nav.Generator.Stream(1, Stream, spawner.Id);
        for (int i = 0; i < s.Count; i++)
        {
            if (!Nav.RandomReachablePoint(world, at, s.Spread, default, ref random, out Nav.Point p)) p = middle;
            Spawn(world, OnGround(world, p.Position), s);
        }
    }
}

// The ground nearest to a point, no further than `reach` over or under it: a point of the mesh lies within a few decimetres of it.
public static Vec3 OnGround(World world, Vec3 at, float reach = 0.9f)
{
    Span<Physics.Hit> hits = stackalloc Physics.Hit[16];
    uint count = Physics.RaycastAll(world, at + new Vec3(0, reach, 0), new Vec3(0, -1, 0), 2 * reach, hits, 0xFFFF, Physics.QueryFlags.Statics);
    float nearest = reach + 1;
    Vec3 ground = at;
    for (int i = 0; i < Math.Min(count, hits.Length); i++)
    {
        float off = MathF.Abs(hits[i].Point.y - at.y);
        if (off >= nearest) continue;
        nearest = off;
        ground = hits[i].Point;
    }
    return ground;
}

public static Entity Spawn(World world, Vec3 at, in CreatureSpawner s)
{
    // NavPath from the start: adding it later would move the row while a system walks over it
    Entity e = world.Create<Transform, NavAgent, NavPath, Creature>();
    world.Get<Transform>(e).position = at;
    ref NavAgent agent = ref world.Get<NavAgent>(e);
    agent.drive = NavDrive.Velocity;   // navigation says where to, CreatureMotor moves the body
    agent.speed = s.Speed;
    agent.acceleration = 10000;        // full speed at once
    agent.angular_speed = 100000;      // turns at once
    agent.auto_brake = false;          // and stops at once
    ref Creature c = ref world.Get<Creature>(e);
    c.Home = at;
    c.AttackRange = s.AttackRange;
    c.Sight = s.Sight;
    c.Leash = s.Leash;
    c.RoamRadius = s.RoamRadius;
    return e;
}
```

**Spawning in an area.** Where a designer drew an outline instead of a point, the rule is: the highest ground under the open sky, so under no roof and on no rock nobody can leave. One ray from the sky, its first hit is the place, then the question whether that ground is on the mesh and joined to the middle of the place; the next random point when not. A spawn point that carries its own height (a guard inside a house, under whose roof the sky ray would never look) goes onto the ground nearest to it, `OnGround` above with the metres the author may have been off as its reach, and is asked the same question. `RandomReachablePoint` is for roaming about a point.

```csharp
// A place for one body in an area: the ground a ray from the sky hits first (so under no roof and no rock), from which a walk leads to
// `middle`, `apart` metres from every body placed before. The tries it took; 0: none found.
public static int PlaceInArea(World world, ReadOnlySpan<Vec2> corners, Vec3 middle, ReadOnlySpan<Vec3> taken, float apart, ref Rng random, out Vec3 place, int tries = 64, float above = 0.9f)
{
    const float Sky = 1000;
    Vec2 low = corners[0], high = corners[0];
    foreach (Vec2 c in corners)
    {
        low = new Vec2(MathF.Min(low.x, c.x), MathF.Min(low.y, c.y));
        high = new Vec2(MathF.Max(high.x, c.x), MathF.Max(high.y, c.y));
    }
    place = default;
    for (int i = 1; i <= tries; i++)
    {
        Vec2 at = random.NextVec2(low, high);
        for (int k = 0; k < 64 && !Inside(corners, at); k++) at = random.NextVec2(low, high);
        if (!Physics.Raycast(world, new Vec3(at.x, Sky, at.y), new Vec3(0, -1, 0), 2 * Sky, out Physics.Hit hit, 0xFFFF, Physics.QueryFlags.Statics)) continue;
        if (Crowded(taken, hit.Point, apart) || CanReach(world, middle, hit.Point, 65535, above) != Reach.Yes) continue;
        place = hit.Point;
        return i;
    }
    return 0;
}
```

Whether a spot of the game's own choice can be reached (a quest point, an authored spawn) takes two calls, because both snap to the nearest ground in the profile's box: where the ground is, how far that lies from the spot, then a search without corners. It runs on the calling thread, outside the budget: ask once, not each tick.

```csharp
// Whether a walk leads from one point to a spot itself. The spot must lie on the mesh: a search alone would answer for the nearest
// ground, beside a rock or on the floor below. Unknown: the search ran out of nodes; ask again with more.
public static Reach CanReach(World world, Vec3 from, Vec3 spot, uint nodes = 0, float above = 0.9f)
{
    const float Beside = 0.4f;  // the profile's radius; `above` is its climb
    if (!Nav.Sample(world, spot, default, out Nav.Point ground)) return Reach.No;
    Vec3 off = ground.Position - spot;
    if (off.x * off.x + off.z * off.z > Beside * Beside || MathF.Abs(off.y) > above) return Reach.No;
    // searched from the spot: an island ends the search at once, the world would not
    Nav.PathResult path = Nav.FindPath(world, ground.Position, from, new NavQuery { max_nodes = nodes }, default);
    if (path.Status != NavStatus.Complete) return Reach.No;
    return path.Partial ? Reach.Unknown : Reach.Yes;
}
```

**5. The decision**, a few times a second, not each tick. `Nav.SetDestination` may be called every time with the prey's position: a new path is searched only once that has moved `repath_distance` (0.5 m). `stopping_distance` is how far before the goal the creature stops, measured along its path, so it is never further away than that in a straight line; a line of sight is the game's own ray. While the game holds a body (a swing, a root, a stun) it sets `agent.hold`: the creature stands, keeps its path, the others walk round it, and it does not count as stuck.

```csharp
case CreatureMode.Chase:
case CreatureMode.Attack:
    if (!hunts || Level(at, c.Home) > c.Leash)
    {
        GoHome(world, row.Entity, ref c, ref agent);
        break;
    }
    // in range and seen: it stands and swings, and goes on at once when the prey steps back
    bool swings = Vec3.Distance(at, prey) <= c.AttackRange && Sees(world, at, prey);
    c.Mode = swings ? CreatureMode.Attack : CreatureMode.Chase;
    if (swings) c.Swings++;
    agent.hold = swings;
    agent.stopping_distance = c.AttackRange * 0.9f;
    // every decision: a new path is searched only once the goal has moved repath_distance
    Nav.SetDestination(world, row.Entity, prey);
    break;
```

**6. The motor**, each tick: the body moves by `desired_velocity` (already steered round the other agents), the ground comes from a ray against the statics, exact where the mesh is a voxel off, and the yaw from the agent. Yaw is degrees about +y, from +z towards +x: 0 looks along +z, 90 along +x. A body modelled looking along -z adds 180.

```csharp
public void OnUpdate(ref SystemContext ctx)
{
    World world = ctx.World;
    float dt = ctx.DeltaTime;
    foreach (var row in _bodies.Rows<Transform, NavAgent, Creature>())
    {
        ref Transform body = ref row.Item1;
        ref NavAgent agent = ref row.Item2;
        ref Creature c = ref row.Item3;
        Vec3 to = body.position + agent.desired_velocity * dt;
        // the ground from a step above the feet down to a step below them; none there: it falls
        if (Physics.Raycast(world, to + new Vec3(0, Step, 0), new Vec3(0, -1, 0), 2 * Step, out Physics.Hit ground, 0xFFFF, Physics.QueryFlags.Statics))
        {
            to.y = ground.Point.y;
            c.Fall = 0;
        }
        else
        {
            c.Fall += Gravity * dt;
            to.y -= c.Fall * dt;
        }
        body.position = to;
        // yaw counts degrees about +y from +z towards +x; a body modelled looking along -z adds 180
        float yaw = Maths.Radians(agent.yaw);
        if (c.Mode == CreatureMode.Attack && world.TryGet(c.Prey, out Transform prey))
            yaw = Maths.Atan2(prey.position.x - to.x, prey.position.z - to.z);
        body.rotation = Quat.Euler(0, yaw, 0);
    }
}
```

A motor may move the body otherwise (push it out of another, knock it back): the agent follows the body, not the other way round. A creature that gains less than a quarter of the way it wants to go for a second, behind others or against an obstacle, asks for a new path by itself, again each second, and from then on goes through the agents that stand in its way until it is clear of them (`passing`): a row of archers does not hold up the swordsmen behind it. `stuck_time` says for how long it has been held back, so a game can give up after a few seconds. Keeping bodies that stand in one place apart is the motor's work.

**7. Roam, home, flee.**

```csharp
private void Roam(World world, Entity e, ref Creature c, ref NavAgent agent, float dt)
{
    if (agent.state is NavAgentState.Moving or NavAgentState.Waiting) return;
    // it stands: without a destination an agent costs its navigation nothing
    if (agent.has_destination) Nav.Stop(world, e);
    if (c.RoamRadius <= 0) return;
    c.Wait -= dt;
    if (c.Wait > 0) return;
    c.Wait = Pause;
    var random = Nav.Generator.Stream(1, Stream, e.Id, c.Roams++);
    if (!Nav.RandomReachablePoint(world, c.Home, c.RoamRadius, default, ref random, out Nav.Point goal)) return;
    agent.stopping_distance = 0;
    Nav.SetDestination(world, e, goal.Position);
}
```

The leash is the test `Level(at, c.Home) > c.Leash` above: the creature then walks home with `Nav.SetDestination` and is put there only when no walk leads back:

```csharp
case CreatureMode.Home:
    if (agent.state == NavAgentState.Arrived && !agent.partial)
    {
        c.Mode = CreatureMode.Roam;
        Nav.Stop(world, row.Entity);
    }
    // no way back (it was pushed off, a door closed): put it there
    else if (agent.state is NavAgentState.NoPath or NavAgentState.OffMesh) Nav.Warp(world, row.Entity, c.Home);
    break;
```

To flee, `Nav.Raycast` walks the mesh in a straight line and says how far it came:

```csharp
// where to run from a threat: of five directions away from it the one with the longest free walk
private static bool AwayFrom(World world, Vec3 from, Vec3 threat, float distance, out Vec3 point)
{
    point = from;
    float away = Maths.Atan2(from.x - threat.x, from.z - threat.z), best = 1;
    for (int i = 0; i < 5; i++)
    {
        float turn = (i + 1) / 2 * (i % 2 == 0 ? 1 : -1) * (MathF.PI / 4);
        Maths.SinCos(away + turn, out float s, out float k);
        Vec3 to = new(from.x + s * distance, from.y, from.z + k * distance);
        if (!Nav.Raycast(world, from, to, default, out Nav.RayResult walk) || walk.T * distance <= best + 0.5f) continue;
        best = walk.T * distance;
        point = walk.Position;
    }
    return best > 1;
}
```

**What the agent says** (read it each tick; `desired_velocity` is zero in every state but `Moving`):

| `NavAgent.state` | Meaning | What the game does |
|---|---|---|
| `Idle` | no destination | nothing, or the next roam |
| `Waiting` | its first path is being searched, a tick or two | nothing |
| `Moving` | walks; `remaining` is the metres to the path's end | moves the body by `desired_velocity` |
| `Arrived` | `remaining` is within `stopping_distance`. With `partial` the path ends short of the goal: at the edge of the loaded chunks, or at the ground nearest to a goal off the mesh | without `partial` attack, loot, talk; with it wait, or give up after a while |
| `NoPath` | the goal has ground, and no walk leads there (a roof, an island) | a chaser waits for its prey to come down or goes home, a roamer draws another point; a new path is searched when the destination moves or tiles arrive |
| `OffMesh` | no polygon within the profile's `snap` box of the body | its chunk is not loaded or it was thrown off the ground: `Nav.Warp` puts it back, or it sleeps until its chunk is there |

**A chunk that is not loaded** ends the mesh at its border. A path into it is `partial`: the creature walks to the border, is `Arrived` there with `partial` set, and goes on by itself in the tick after the chunk has activated. The same answer, `partial`, means on a whole mesh that the search ran out of nodes: the default `max_nodes` of 2048 polygons gave up from about 330 m on over a terrain strewn with rocks, where the same walks were found with 65535. A longer walk than that needs a higher `max_nodes` in `NavSettings`, or way points. A creature whose own chunk deactivates is `OffMesh` and stands; spawn creatures from their chunk (`Nav.Sample` is false until its tiles are there) and let them go with it.

## The dependency

- recastnavigation 1.6.0 (tag v1.6.0, zlib licence), the release tarball at a pinned SHA-256, registered with `jage_third_party_notice`. Taken: `Recast/`, `Detour/`, `DetourTileCache/`; not taken: DetourCrowd, DebugUtils, RecastDemo, the tests. No source is altered.
- Compiled STRICT (chapter 02, "Floating point"), without exceptions, with the engine's RTTI setting, as Jolt is: navigation derives from `rcContext`, `dtTileCacheAlloc`, `dtTileCacheCompressor` and `dtQueryFilter`, and a sanitized caller checks the vptr. Recast and Detour do not throw and make no OS call, so no exception boundary is needed.
- Defines every user of the headers sees: `DT_POLYREF64` (64-bit polygon references: 16 salt, 28 tile and 20 polygon bits) and `DT_VIRTUAL_QUERYFILTER` (the area filter is a subclass).
- `engine/navigation/src/recast_qsort.hpp` is force-included into `RecastContour.cpp` and `DetourNavMeshBuilder.cpp` alone: it includes `<stdlib.h>` and `<cstdlib>`, declares `jage_recast_qsort` with C++ linkage and maps their five `qsort` calls to it, a stable merge sort (`recast_qsort.cpp`), because the order a C library's `qsort` leaves equal keys in is unspecified and the bounding-volume tree and the contour holes depend on it (`navigation.digest`, `the_qsort_mapping_is_a_stable_sort`).
- Not used, because their result follows the order tiles arrived in or reads libm: `dtNavMeshQuery::findPath`, `findNearestPoly`, `findRandomPoint`, Detour's off-mesh connections, the `dtTileCache` manager class, Recast's `rcMarkWalkableTriangles` (its `cosf`). In their place: an own search, an own nearest-polygon collector, an own sampler, own slope marking.
- Asserts: in a build that keeps them (without `NDEBUG`, the Debug sanitizer presets), `rcAssert` and `dtAssert` go to one Error each through `core::emit` (`rcAssertFailSetCustom` and `dtAssertFailSetCustom` at static initialisation, `mesh.cpp`), never to C's `assert`; under `NDEBUG` they compile out.

## Settings and profiles

`NavSettings` is a singleton of `scene.json` or of the world document, never of a chunk document (the editor refuses that edit, section "Editor"). It holds up to 8 `NavProfile` (none: one profile of the defaults), the area table, `paths_per_tick` (64), `max_nodes` (2048) and `carves_per_tick` (4). Every field has a range, so a live edit cannot set a budget without bound or a value that is not finite.

| `NavProfile` field | Default | Meaning |
|---|---|---|
| `height` | 2.0 m | clearance an agent needs |
| `radius` | 0.4 m | the mesh keeps this far from walls (eroded by `ceil(radius / cell)` voxels) |
| `climb` | 0.9 m | step an agent walks up (`floor(climb / cell_height)` voxels, with a 1e-4 margin so 0.9 / 0.1 is 9) |
| `slope` | 45 degrees | steepest walkable ground, the limit included |
| `cell`, `cell_height` | 0.25 m, 0.1 m | voxel edge and height |
| `tile` | 32 m | tile edge on the world grid; divides the world's cell size |
| `snap` | 2, 4, 2 m | half extents of the nearest-polygon box |
| `max_water_depth` | 0 | ground deeper under a water surface gets no polygon; 0: no rule; a very small value such as 0.01: any water closes the ground (and the shore up to one `cell_height` above the surface, the step heights are rounded by) |
| `layers` | all | collider layers the bake reads |
| `edge_error` | 1.3 voxels | how far a polygon border may stray from the region border |

Areas: 0 is not walkable, 63 is the default walkable area, 1 to 62 are named areas; `NavArea` gives an area a name and a cost per profile, an area not listed costs 1.

`validate(settings, cell_size, error)` refuses, naming the profile and the value: a size that is not a finite positive number, a tile that does not span a positive whole number of voxels, a horizontal snap extent outside signed tile coordinates, a tile whose voxels plus two borders (radius plus 3 each) exceed 255 (DetourTileCache stores a layer's width in a byte), a tile that does not divide the world's cell size. `settings_hash` covers the profiles, the bake version and the Recast version; areas and budgets change no tile.

## The bake

Tiles sit on the world grid from its origin: tile (x, z) covers `[x * tile, (x + 1) * tile)`; x and z are signed 16-bit numbers. `bake_tiles(settings, profile, triangles, tiles, out, error, workers)` bakes the listed tiles; `tiles_touched` lists the tiles a geometry's bounds touch; `layer_base` numbers a tile's layers from a stack (0 for the grid, (g + 1) x 64 for graph chunk g, section "Per chunk on streaming"), and a base that is no stack is refused. The input is triangles in world space with an area each: area 0 blocks without being walkable, an empty area list makes every triangle walkable. A tile reads every triangle whose bounds reach the tile grown by its border.

Per tile:

1. A Recast heightfield over the tile grown by the border, its vertical origin snapped down to a multiple of 64 m so neighbouring tiles quantise heights alike.
2. Own slope marking: a triangle is walkable when its normal's y is at least `cos(slope)` from `core::detmath`; Recast's marking, which calls `cosf`, is not used.
3. Rasterisation, the three span filters (low hanging obstacles, ledges, low height), the compact heightfield and erosion by the radius.
4. The heightfield layers and, per layer, its regions, by the engine's own code (`engine/navigation/src/layers.cpp`) in place of `rcBuildHeightfieldLayers` and `dtBuildTileCacheRegions`. Recast's gives up on a tile with more than 255 regions, or with more than 63 of them over or under one, as ground under many separate rocks has; Detour's gives up on a layer of more than 255 regions and writes past a region's list at its 17th neighbour. The engine keeps the same partitions and bytes where the counts and heights fit and the portals are unambiguous (`navigation.layers`). Each layer stores heights from 0 to 254 steps above its lowest cell. The byte 255 denotes empty ground. A run starts a new region if its next cell would exceed this range, or if joining the row above would do so. Navigation crosses the cut through portals. A higher neighbour can raise a portal only to step 254. Where two decks cross the same cell edge, the layer builder keeps the opposite ends of different crossings apart. This gives each portal one direction in its layer even where a ramp passes over another ramp. The layer step keeps Recast's 16 neighbours a region and 64 waiting regions, because they decide which regions join. Lists grow and region numbers have 32 bits. A layer of more than 248 regions, what the byte in Detour's outlines tells apart beside its portal marks, is cut into two layers whose common border becomes portals, as between any two layers of a tile. A tile holds at most 63 layers (`kLayersPerStack`), and a column at most 63 spans, because a span's connections have six bits: a tile with more is not baked, naming the tile and the count. Per layer the TileCache layer, run-length coded (PackBits) behind Detour's compressor interface, and the Detour tile built from it with DetourTileCache's region, contour and polygon builders and `dtCreateNavMeshData` with a bounding-volume tree, without off-mesh connections. A layer without polygons leaves no tile; a layer with more than 4095 polygons is refused, naming the tile.
   The ground inside a polygon: `rcBuildPolyMeshDetail` runs on the layer's own heights, compares each polygon with them every metre and adds triangles until none is further off than 0.15 m (`kDetailStep`, `kDetailError`), and the tile carries them as Detour's detail mesh, so every query that answers a height reads them. All heights of a tile are a voxel lower than Recast's, which names a voxel's top; the ground lies on its floor. Measured on nine chunks of 512 m (terrain with placed rocks) against the ground a statics ray finds: median 0.05 m, p99 0.27 m off over 40 000 points, where flat polygons were 0.20 m and 2.87 m off and 13 of 100 points further than the climb; 7 percent more bytes in the packages, no difference in the time of `sample` or a search. 2 m steps gave a p99 of 0.34 m, a tolerance of 0.3 m one of 0.32 m. Limits: what stays is the voxel, its height and the slope inside its 0.25 m. Further off than the climb lay 81 of the 40 000 points, nearly all at the edge of the loaded chunks, where a tile holds the ground of a neighbour's collider that is not loaded (up to 13 m); with the neighbours loaded it was none of 15 728 points, and in another draw one of 7 327 (1.9 m).
5. The link pool re-laid: Detour sizes a tile's pool for two links a border edge and drops what does not fit by arrival; the bake re-lays the tile's bytes with `kLinksPerBorderEdge` (8) links a border edge. The links hold 64-bit references, so when the header, vertices and polygons end off an 8-byte boundary one unused vertex is appended, which puts the link array on one (the sanitizers' alignment check).

`build_mesh_tile(profile, layer_data, ...)` is step 4's second half: a carve runs it on a layer with obstacles marked, and a layer rebuilt without obstacles gives the baked bytes.

A tile that cannot be baked: `bake_tiles` refuses the whole call, or, given a `missing` list, puts the tile with its reason there and bakes the others.

Bakes run on the job system when `workers` is not 1 and the pool has more than one worker; every worker count gives the same bytes. Each tile is a pure function of its triangles and the profile.

## Modifiers and water

Two components flagged `bake_input` (chapter 41, "Section bakers"): bakes read them from documents and no server package carries them, so a static that carries one stays a static record.

- `NavModifier` on an entity: its colliders get `area` (0 none, 63 the default, 1 to 62 named), or with `ignore` stay out of the bake, neither ground nor obstacle, or with `water` are a water surface: neither ground nor obstacle, and the water rule below measures from them. `water` takes triggers and every collider layer, flat or sloped, any shape; it is how a world whose water is drawn by a graph of its own tells the bake its swim planes. `ignore` wins over `water`.
- `NavModifierVolume`: a `Box` of `size` about the entity, or a `Prism` over up to eight `points` of the entity's xz plane from its origin `height` up; the walkable ground inside gets `area`, marked after erosion with Recast's convex volume marking (`BakeTriangles::volumes`).
- An outlined lake contributes its clipped triangles in both a scene and a streamed world. The notch of a concave shore and the ground on an island remain walkable when the rest of the profile permits it.
- Water: with a profile's `max_water_depth` above 0, a span whose ground lies more than that under a water surface over its column gets area 0, where nothing solid lies between the two: the floor of a cave or a hall under a river is dry, and each of several surfaces over each other wets only the room it lies in (the floor under an overhang inside a lake counts as dry too: it keeps its polygon, with no way to the land) (the ground is the floor of the span's top voxel, because rasterising rounds a surface up to the next voxel: at 0.1 m voxels ground exactly 1.2 m under is cut and ground 1.1 m under is kept) (the large-world game: 1.155 m, so nothing navigates more than 1.155 m under a swim plane). Water surfaces come from colliders marked `NavModifier.water` and from `Water` components: a `Lake`'s top face (the box about the entity, its top at half its height) and a `River`'s ribbon swept from its `Spline` and `SplineSweep` (`spline::sweep_params`, `sweep_mesh`), in world space (`BakeTriangles::water`). The ocean and a game's own water graph are no swim planes.

A layer holds no triangles, so a change to a modifier or to water shows after the next bake.

## Per chunk on streaming

The tiles of a world ride its server packages: section 7 of package version 6 holds the unit's tile set (chapter 41), the world index's section 9 the settings hash and tile count per profile.

- Opt-in: a world bakes navigation when its world document carries a `NavSettings` singleton; without one no package has section 7 and every query answers NoMesh, warned once. The world's origin must lie on every profile's tile grid, and each tile must divide the cell size; a world that breaks a rule is refused naming the profile and the value.
- What a unit reads (`reading_units`): the first-layer grid units whose cell or content bounds reach the unit's cell grown by the largest border (radius in voxels plus 3, times the voxel), both sides of every border alike, and the world's always-loaded set: the world document's own objects, prefabs expanded, read for every unit as a reading unit's document is (`BakeWorld::always_loaded`, which binds the meshes of a set that holds CSG). A graph chunk reads itself alone (not the always-loaded set) and bakes the tiles its bounds cover on its own stack of layers: graph chunk g (its index past the grid's chunks) numbers its layers from (g + 1) x 64, so its tiles share the grid's tile squares without taking the grid's layer numbers 0 to 62 (Recast makes at most 63 layers a tile); a world of more than 16 382 graph chunks (`kMaxGraphChunks`) is refused, because the stable id holds 20 bits of layer. It joins the grid and other graph chunks by door links (section "Links"). Units of other runtime layers bake nothing and are read by nothing, because a cell's layers come and go while its tiles stay.
- What a unit gives (`gather_unit`): its static block as the residency builds it (`streaming::prepare_package_block`, restored from the saved shapes with the terrain), filtered by the profile's collider `layers` through `physics::prepared_block_triangles`; records with a `NavModifier` taken out (`prepare_static_block_keeping_terrain`) and added again alone with their area or left out; entity rows with a static collider through a bake `ecs::World` (`scene::instantiate`, the results of its CSG bodies and combines, `physics::sync` (a Csg collider without a shape is left out without a word: the world that runs says it), `shape_triangles`; `gather_document`): no trigger (a trigger is always an entity row and blocks nothing), a collider layer the profile's `layers` read, and no `RigidBody` that moves on the entity or the ancestor whose body holds it (`physics::body_of`; a static one counts); its water surfaces and modifier volumes from the expanded document with `scene::document_world_matrix`. What is gathered is cut to the band the unit's tiles read (its box grown by the border), so the triangles of a large reader outside the band never reach the bake.
- The derivation (`tile_key`): SHA-256 over `jage-nav-tiles 10` (the number is the bake's rule version), the Recast version, `physics::static_block_format()`, the settings hash, the index of the unit being baked, the grid, the world document's digest, the prefabs and physics materials its objects use (`BuildResult::world_uses`), streaming's bake context (`streaming::bake_context`: its bake version and the server schema, because the tiles read the neighbours' baked packages) and, of every unit the tile set reads, the folder digest and the prefabs and physics materials it uses (`BuildResult::uses`). A unit or an always-loaded set with a `CsgBody` or a `CsgCombine` adds a mark and what the meshes its bodies start as hold (`BuildResult::csg`, `csg_mesh_digests`); one without either keeps the key it had. So an edited prefab bakes the tiles of the units that read a holder of it and no other. The section baker runs `DerivationCache::derive` on the project's `cache/derived` with the cache server of `assets::cache_server_for_project`: local, then the server, then the bake. The package key holds the tile key, so a moved box bakes its unit and every unit that reads it (`navigation.cache`, there also `a_replaced_model_bakes_the_readers_of_the_chunk_whose_body_starts_as_it`; test `navigation.streamed` `the_tiles_of_a_chunk_know_its_csg_bodies_and_combines`).
- A tile that cannot be baked stops neither its chunk nor the world: the package ships without it, one Error names the chunk, the tile and the cause, and agents path round the hole. `pack_world`, `jage build` and a zone on a project folder behave alike. Neither the tile set nor the package of such a chunk counts as baked, so the next bake makes that chunk again and reports again until its ground is changed; the other chunks are reused. Settings that do not validate, an origin off the tile grid and a tile size that does not divide the cell still refuse the world.

## Riding the residency

The navigation world of an `ecs::World` is a side table (one `Mesh` per profile, the tiles each unit brought, an atomic `changing` flag, since a query reads it on any thread), ended with its world. A chunk listener (chapter 41, "Hooks, adoption, promotion, swaps") runs after the zone's hooks:

- `activated`: the unit's section 7 is viewed in place in the residency's bytes (`Residency::package_bytes`) and its tiles enter every profile's mesh in the tick of the commit, chains sorted. The first chunk makes the meshes, each with the next power of two over section 9's tile count as slots (4096 without a section 9). A section 7 of another format, or of another settings hash than the index or the resident chunks, is refused with one Error ("bake the package again") and the chunk stays active without tiles. When no tile is resident (after every chunk left), or when the residency's index names other settings than the meshes hold (a swap to packages of other settings), the chunk makes the meshes anew for its settings, dropping the tiles of the old ones; the chunks of the swap then enter as they activate. The meshes then take their area costs and node budget from the world's `NavSettings` row (section "Queries in a world").
- `deactivating`: the unit's tiles leave. A swap or a refresh runs both around the new package.
- `ended`: the residency's destructor starts; its tiles leave the meshes, because their bytes go with it. What else it committed stays in the world.
- A path into a chunk that is not resident ends at the nearest polygon with `partial`.

## A scene outside a world

A scene document (`kind` scene) with a `NavSettings` singleton bakes its own tiles; a game without streamed worlds needs nothing else. A world document opened as a scene gets none here, also when it holds prefabs, because it keeps its kind while they expand: its tiles are its chunks'.

- The bake (`bake_scene_tiles`, `jage_navigation_assets`): the expanded document in a world of its own, the meshes of its colliders and of its `CsgBody` objects bound, CSG built, transforms composed, physics synced, then the run-time bake (section "Run-time bakes and snapshots"), through the derivation cache. Its key is the bake's rule version, the Recast version, the physics format, the settings hash, the form of the scene, the meshes its `CsgBody` objects are cut from as they are bound, and the digests of the meshes the bake bound. So the tiles `jage build` ships are those of the editor's Play (`navigation.scene` `the_tiles_know_a_body_of_a_model_that_no_renderer_bound`).
- When a scene is baked again: the form (`form_of` in `project_bake.cpp`) is a document made from the expanded one with the objects that hold a component of `kRead` other than a `Transform` or an `AffineTransform`, and every object above them. Each brings its components of `kRead`, its `Enabled` and its stable id. The key is made from this document and the bake reads this document and no other, so the two cannot part. An edit of a light, a camera, a name or a component outside `kRead`, and a move of an object that gives no form, take the tiles from the cache; an edit of a component of `kRead` on an object that gives form, a move of an object above it, a new parent, an `Enabled` on it or above it, the settings, a collider mesh and the mesh of a `CsgBody` that is bound or bound anew bake all tiles of the scene again. What `kRead` names counts whole, so the colour of a water bakes too. A prefab's objects count as the scene's own, because the document is expanded: a light in the prefab bakes nothing, its collider does. Two places read the hierarchy: the transforms compose along it, and a collider belongs to the body above it (`physics::body_of`); brushes combine in the order of their parent's children. `Enabled` is read when the entities are made (`scene::enabled_in_hierarchy`), and what it switches off with all below it is in no query of the bake. An object goes into the key by its place in the tree and not by its local id, because a new object in the scene moves the ids of the objects that prefabs bring. Tests: `navigation.scene` `an_edit_that_no_tile_comes_from_takes_the_tiles_from_the_cache`, `an_edit_of_anything_a_tile_comes_from_bakes_them_again` and `the_mesh_a_body_is_cut_from_counts_as_it_is_bound`, `editor.session` `a_play_after_an_edit_that_no_navigation_tile_comes_from_bakes_none`.
- `jage build` ships the tiles as `nav/<scene>.jagenav` in the scene's item, for clients and servers (`scene::add_scene_file`, chapter 11). A scene whose tiles cannot be made ships without them with one Error, a tile that cannot be baked is left out with one Error. `jage nav bake <project> <scene>` bakes the same file alone (`--out <dir>` writes it).
- The scene flow brings them in: the listener of `scene_tiles.cpp` runs right before the scene's entities are made (`scene::SceneListener`, chapter 11) and makes the file's tiles the world's meshes. Without a file, on a project folder or in the editor's play mode, the bake makes them, from the cache after the first time. The tiles come in before the scene's entities, so no tick of a client or a server sees the scene without them. A job reads or bakes them through the listener's `prepare` (`scene::SceneAhead`, chapter 11), for `SceneManager::load_async` and in the editor for the start of Play (in a window and in an editor that serves clients), and the frame that takes the scene in only makes the meshes. Multiplayer play makes one tile set and keeps it: the server's world and each client's, one that joins later too, get a copy, and what is wrong with the tiles is told once. Two kinds of load wait on the calling thread, which `core::LoadWait` counts (chapter 05): a synchronous one, and on a fixed clock (`SceneManager::set_deterministic`) an asynchronous one, whose next frame takes the scene in whatever its tiles and the files it comes in with take (test `scene.flow_async` `a_deterministic_frame_that_waits_for_a_scenes_file_counts_the_wait`). A load that goes, by an unload or with its manager, stops the bake between two tiles and waits for none; what was baked so far is not kept. The bake holds the types (`schema::ReadScope`) while it makes the entities of its world, for at most about 20 ms at a time, and neither while physics builds the bodies, which takes most of the time in a scene with tens of thousands of colliders, nor while it makes tiles (`read_world_geometry`, then `bake_world_tiles` on what that read), so a script reload with changed types waits for one such part alone. The world is the bake's own (`physics::mark_bake_world`, chapter 35) and holds only the components it reads, the list `kRead` in `project_bake.cpp`: a script reload may change the size of a game's component while the bake fills or reads its world, and no lock holds that back. A component the bake starts to read goes into that list and into the test `the_bake_reads_every_component_its_tiles_come_from`. Tests: `navigation.scene` `a_scene_loaded_beside_the_frames_enters_with_the_tiles_its_job_made`, `a_load_that_goes_waits_for_no_tile_and_holds_no_later_load`, `a_release_looks_into_no_world_that_a_bake_fills`, `a_type_changes_while_a_bake_fills_its_world` and `the_bake_reads_every_component_its_tiles_come_from`, `navigation.first_bake` `a_job_makes_the_first_transform_pass_while_the_owner_declares_systems`, `editor.session` `the_first_play_of_a_scene_makes_its_navigation_tiles_beside_the_frames`, `multiplayer_play_opens_no_world_before_the_scenes_navigation_tiles_are_there` and `multiplayer_play_bakes_a_scene_with_a_gap_once_for_all_its_worlds`. A file that does not read, or was baked with other settings than the document's, is refused with one Error, and the world has no mesh. They leave with the scene; of several loaded scenes with settings the one loaded last gives the meshes.
- Both `view_tile_set` and `read_tile_set` validate the profile before exposing tiles. A tiny positive tile edge can round to zero voxels even within the tolerance for a whole number. The readers reject it with the profile number (`tools/fuzz/seeds/navigation_tile_set/tile-rounds-to-zero.bin`). At query time the snap box and link endpoints also have to fit the grid. If either horizontal bound divided by the tile edge falls outside [-2147483648, 2147483648) in float arithmetic, the search finds no polygon and skips Detour's integer conversion.
- `read_tile_set` checks every index inside a tile before Detour sees it, and that the tile's box quantizes to Detour's 16-bit bounds (box not inverted, quantization factor not negative, factor times each side plus one at most 65535), because a file is not covered by a package's hash and Detour casts the quantized query box to `unsigned short` unchecked (fuzz harness `navigation_tile_set`, chapter 01; the night's finding with a box of -2.7e36 m is `tools/fuzz/seeds/navigation_tile_set/box-past-16-bit-quantization.bin`, test `navigation.refusals`). It also checks that every polygon's detail mesh has at least one triangle and at least one boundary edge (`DT_DETAIL_EDGE_BOUNDARY`) and that tile and detail vertex coordinates stay within the shared 1e15 m bound (`detail::kMaxDistanceCoord`), and `Mesh` queries (`closest_point`, `height`, `corridor_corners`, `find_path`, `raycast`, `move_along`, and nearest-polygon lookups) refuse query points beyond that same bound: for both `|pos|` and `|vertex|` bounded by B, `dtDistancePtSegSqr2D` evaluates at most 2 * (2B)^2 = 8 * B^2, which stays below `FLT_MAX` when B < sqrt(FLT_MAX / 8) (~6.5e18), so 1e15 m keeps every distance check finite (finding `tools/fuzz/seeds/navigation_tile_set/empty-detail-mesh.bin`, tests `navigation.refusals` `a_polygon_with_an_empty_or_unbounded_detail_mesh_is_refused` and `queries_refuse_points_beyond_detour_distance_range`). On the writer side, `build_mesh_tile` replaces any polygon whose Recast detail mesh has zero triangles or no boundary edge with Detour's fan triangulation (`detail::repair_detail_meshes`, preserving healthy polygons untouched) and runs the same tile validator (`detail::tile_mesh_defect`) as `read_tile_set` before returning a tile, refusing any remaining defect with one Error naming the tile so neither baked tile sets nor run-time carved snapshots emit a tile `read_tile_set` refuses (tests `navigation.refusals` `build_mesh_tile_never_emits_a_tile_read_tile_set_refuses` and `repair_detail_meshes_falls_back_to_fan_for_empty_or_unbounded_polygons`).

## Formats

A tile set is the format of `nav/<scene>.jagenav` and of section 7 of a server chunk package. All numbers little-endian.

| Bytes | Content |
|---|---|
| 0 to 63 | head: magic `SFNV`, version (1), settings hash, profile count, tile count, total size |
| 64 per profile | first tile and tile count in the table, then the profile's values (height, radius, climb, slope, cell, cell height, tile, snap, max water depth, edge error, layers), so a tool reads a file alone |
| 32 per tile | x, z (signed 16 bits), layer, polygons, offset and size of the coded layer, offset and size of the Detour tile |
| rest | per tile the coded layer and the Detour tile, each on an 8-byte boundary |

`write_tile_set` records the aligned offset and zero size of an empty layer or mesh without reading its buffer.

`read_tile_set` copies; `view_tile_set` gives spans into bytes that start on an 8-byte boundary, which `Mesh::add_tile` takes in place. Both refuse another magic or version ("bake the tiles again"), a table or a tile outside the bytes, tiles out of (z, x, layer) order, a Detour head that does not match its table row or whose sections do not add up to its size, and a profile that does not validate.

## The mesh and the order of arrival

`Mesh::create(settings, profile, max_tiles, error)` makes one `dtNavMesh` with the next power of two over `max_tiles` slots. `add_tile` uses the bytes in place (Detour writes the tile's links into them); `add_tile_copy` keeps its own copy; `remove_tile` takes a tile out. Tiles enter and leave on one thread; queries run on any thread between such changes.

Detour's own state follows arrival: tile slots come from a free list, tiles and links are prepended to lists. Results are made independent of it:

1. Nothing outside the mesh holds a Detour reference. Results and hashes hold `StableId`: tile z and x (signed 16 bits each), stack layer (20 bits: a grid cell's layers 0 to 62, graph chunk g's from (g + 1) x 64), polygon (12 bits); ordering by value orders by (z, x, layer, polygon).
2. After every tile added or removed, each polygon of the new tile and each border polygon of the tiles beside and above it gets its link chain sorted by (edge, target stable id, sub-edge range, side). Detour's `raycast` and `findStraightPath` and the walk along the surface, which walk these chains, then see one order for one resident set.
3. The search, the nearest polygon and the random point are own code with total orders.
4. A tile whose link pool is empty after linking is an Error naming it and counts in `stats().full_link_pools`; the bridge world of `navigation.order` shows none.

`state_hash` is xxh64 over the tiles in (z, x, layer) order: header, vertices, polygons and each chain's links by target stable id.

`Mesh::outline(out)` hands out what a painter draws, in the same order for every order of arrival: each resident tile with its bounds in (z, x, layer) order, each ground polygon in stable id order with its area and corners, and each edge's kind: `Wall` (no neighbour), `Inner` (a polygon of the same tile), `Joined` (a tile border edge linked to the tile beside it) or `Open` (a tile border edge whose neighbour tile is missing or did not join). At most 32 tiles may lie over each other at one square of the grid, graph chunks' stacks included: Detour joins a new tile to 32 at most, and one more is an Error naming the square. `Mesh::revision()` is another number after every tile that entered or left, so a painter keeps what it made of the outline.

## Queries

A `NavQuery` names the profile, the nearest-polygon box (zero: the profile's `snap`), the allowed areas (bit a for area a, zero: all) and the search's nodes (zero: the settings'). Area 0 is never walked.

- `sample`: an own collector over Detour's `queryPolygons` (the callback form, so no buffer cuts the candidate list), the least (distance, stable id); the distance is Detour's: vertical distance less the climb over a polygon, squared distance beside it. A tile whose bounds the box misses gives no candidate: Detour clamps the box into every tile of its square, which would find the ground of a tile far under or over the box (a point on a bridge deck 70 m over the terrain found the terrain). Detour clamps the box into every tile of its square; a tile whose bounds the box misses is skipped, so a point 70 m over the ground has no polygon; and a polygon whose nearest point lies beside the box in plan is none, where Detour takes it because their bounds meet. A polygon is flat between its corners and tiles carry no height detail: on flat floors its height is exact to a voxel, on hilly terrain it is not. Measured over nine 512 m chunks of a hand-built island (40 000 points): 0.26 m off the ground in the median, more than the climb of 0.9 m at 18 percent of the points, 7.2 m at most. So of two floors over each other on uneven ground `sample` may take the wrong one, and a body is put on the ground by a ray from the sampled point, not by its height. A point that is not finite has none either, in every query; `request_path` refuses one with an Error.
- `find_path`: an own A* over Detour's polygons. A polygon's neighbours are its sorted chain, then the link table's edges at that polygon (section "Links") in the table's order; a neighbour's position is the midpoint of the portal it was first reached through, and the end of a link whenever that link improves it, because a link enters its polygon there; the cost is distance times the area cost of the polygon walked, and a link adds its edge cost plus the walk to its start and from its end. The heuristic is straight distance times the lowest area cost times 0.999, lowered through the shortcuts (links of a NavLink row whose edge cost is below their length times the lowest area cost, whose area the query allows): per query each shortcut's exit gets the least it can cost to the goal, the straight distance or through other shortcuts by Dijkstra over their ends alone (`detail::shortcut_bounds`, no mesh search), and a node's heuristic is the least of its straight distance and, over the shortcuts, its distance to a start plus that shortcut's cost and bound, times 0.999. Without shortcuts the heuristic is the straight one bit for bit. The open list orders by (total, stable id), the node pool is an open-addressed table on stable id. Corners come from Detour's `findStraightPath` for each run of polygons between links; a link adds its two ends, and `links` gets each link the path takes with the corner it enters at (`NavPathLink`, `PathResult::links`). Status: `NoMesh` when no polygon lies in the box at `from`; `Complete` when the goal is reached, and with `partial` when the goal has no polygon in its box or the search ran out of nodes (the path ends at the node nearest the goal by (heuristic, stable id)); `NoPath` with `partial` when the goal has a polygon the search cannot reach. `truncated` when the corners do not fit the caller's span: the search asks Detour for one corner more than the span holds, because Detour flags a full buffer also when the path fits exactly. The node budget (the query's, else the settings') is clamped to 2 to 65535 (`kMaxSearchNodes`, the field's range), so a direct call cannot reserve without bound.
- `raycast`: Detour's on the sorted chains from the polygon under `from`: `hit`, the fraction walked, the point, the wall's normal, the last polygon.
- `random_point`: polygons in (z, x, layer, polygon) order, weighted by area, a polygon picked with the caller's `core::Rng`, the point inside it from Detour's `dtRandomPointInConvexPoly` with two more numbers of that generator. Detour's `findRandomPoint`, which walks tile slots and takes a generator without context, is not used.
- `random_reachable_point(from, radius)`: the polygons a walk from the one under `from` reaches without leaving the circle of `radius` metres (measured in xz), found breadth first over the sorted chains, through portals that come within the radius and over links whose two ends lie in it, at most the node budget of them. Each polygon is cut to a regular polygon of 32 sides inside the circle (0.6 percent less area than the circle), the pieces weighted by their area in stable id order, the piece and the point in it drawn with three numbers of the caller's generator, the height the polygon's. False when `from` has no polygon in its box or no ground lies in the circle.
- `find_path` with an empty corner span tells whether a walk leads to the polygon nearest the goal: `Complete` and not `partial`. `NoPath` is a goal on ground no walk reaches; `Complete` with `partial` a goal without a polygon in its box, or a search out of nodes. Whether the goal's own spot is that ground is `sample` and the distance of its answer (section "A creature from spawn to attack range", `CanReach`).
- Scratch (Detour's query object and the search's pools) is per thread; no query allocates once a thread's pools stand at the largest node budget it used.

## Grid, hex and point routes

Use a graph when the game already owns the connections between cells or places. A route on such a graph needs no world, mesh bake or agent. In C++ include `jage/navigation/graph.hpp`. A `GraphView` borrows the arrays during `build_flow(view, goal, field)`. The resulting `FlowField` owns its data. Rebuild it when the costs, links or goal change.

* Every index is a node. Give it cost 1 for ordinary ground, a larger positive value for a penalty, or 0 to block entry and exit. A step costs the link cost plus the destination node's value minus one. The starting node costs nothing. Node and link costs are unsigned 32-bit integers.
* `GraphKind::Grid` has four neighbours. `GraphKind::Hex` uses axial coordinates q and r with neighbours (+1,0), (-1,0), (0,+1), (0,-1), (+1,-1) and (-1,+1). Both use index `row * width + column`, with r as row and q as column. Give a positive width that divides the number of nodes. All links cost one before penalties.
* `GraphKind::Point` uses width zero and directed `GraphEdge` triples of source, destination and positive cost. Add the reverse link to allow travel both ways. A point's position belongs to the game. Parallel edges are legal.
* At most 1048576 nodes and 4194304 explicit edges. A bad kind, size, edge or goal, including a blocked goal, clears the C++ field and returns false. A blocked start has no route.
* Reverse Dijkstra visits incoming links from the goal. The smallest next id wins a cost tie, independent of edge order. Each hop strictly lowers the unsigned 64-bit distance. The largest possible simple route costs less than 2^53. The profiler shows `nav.flow`, `nav.flow.reached` and `nav.graph-path`.

Read `field.next[i]` and `field.distance[i]` for many agents targeting the same goal. The goal points to itself at cost zero. An unreachable node has `kNoHop` and `UINT64_MAX`. For one route, `field.path(start, out, turns_only)` writes the prefix that fits and returns the full number of nodes including both endpoints, zero if unreachable. Pass an empty span to size the output. The turns modifier compresses straight runs on a lattice without cutting a corner or changing the price. It preserves every point link.

In C#, `Nav.BuildFlow` takes the same inputs with edge triples flattened into one span, then the goal and caller-owned next and distance spans of at least the node count. A refusal leaves the outputs untouched. `Nav.GraphPath` takes the start, goal, path span and optional `turnsOnly` after the graph. It returns -1 on invalid input. Use `uint.MaxValue` and `ulong.MaxValue` for the two unreachable markers.

```csharp
ReadOnlySpan<uint> costs = [1, 9, 1, 1, 1, 1, 1, 1];
Span<uint> next = stackalloc uint[8];
Span<ulong> distance = stackalloc ulong[8];
if (Nav.BuildFlow(Nav.GraphKind.Grid, 4, costs, [], 3, next, distance))
{
    // From 0, take step 4. The route costs 5 and avoids the expensive cell 1.
    uint step = next[0];
}
```

## Queries in a world

`load_tile_set(world, set)` makes a tile set the meshes of an `ecs::World` (one per profile, copied). The area costs and the node budget come from the world's `NavSettings` row (an entity carrying it, the lowest entity id of several; none: the defaults, every area costing 1 and 2048 nodes), read when the meshes are made and before every run of `nav.requests`; they change no tile, so no hash moves. `has_mesh`, `mesh`, `stats` and `state_hash` read them. `sample`, `find_path`, `raycast` and `random_point` taking a world run on the world's mesh of the query's profile and answer exactly as that mesh does. A world without a mesh for the profile answers `NoMesh` (false) and warns once. While tiles enter, leave or are carved the world refuses every query with one Error each and `NoMesh`, as physics refuses a query during its step, because the link chains are being written. The navigation state of a world goes with the world's destruction.

## Path requests

A path request is the entity's `NavPath` row (`engine_owned`): `from`, `to`, the `NavQuery` as a nested struct, the request `tick`, and the answer navigation writes into it (`read_only`): `status` (`NoMesh` in a row nothing was asked through yet, `Pending`, then `Complete`, `NoPath` or `NoMesh`), `partial`, `truncated`, the `corners` (at most 256, `kMaxPathCorners`; more set `truncated`), the stable ids of the path's `polygons` and its `links` (each a `NavPathLink`: the polygons it joins, where the path enters and leaves it, the `NavLink` entity or none for a door, the corner it is entered at, its kind and traversal). Field ranges bound every value a live edit can set.

- `request_path(world, entity, from, to, query, tick)` writes the request and makes the row `Pending`; a new request on the same entity replaces the pending one, and a request on a served row makes it pending again. An entity without the row gets one, except from a chunk call (an Error: add the component before the step). False for an entity that is not alive. A `tick` of `kCurrentTick` (C#: the default) is the step `nav.requests` serves next (set at the start of every step by `nav.tiles`, so also right after a restore), so a caller without a clock of its own neither starves behind higher stable ids nor jumps the queue with 0.
- The system `nav.requests` (Simulation, order `INT_MAX - 104`, profiler zone `nav.requests`) first takes the world's `NavSettings` row into the meshes (section "Queries in a world"), then serves `NavSettings::paths_per_tick` pending rows a tick (that row's, else the default 64) in (request tick, `ecs::StableId`, entity) order; an entity without a `StableId` sorts as 0. It resolves each row's mesh on the main thread, runs the searches on jobs, each job writing only its own row through a per-thread scratch, then records a `NavPathReady` (entity, status, `partial`, `truncated`, corners) for each row in the order it served them; the records are polled (`path_events`), no event queue carries them, and C# reads served rows through `Nav.TryTakePath`. A request made in tick T is answered at the end of T and read in T + 1. The answer equals `find_path` on the world bit for bit; the polygon ids are kept up to the node budget.
- `take_path(world, entity, corners, out, polygons, links)` copies a served row into the caller's spans and answers false while it is `Pending` or without a row; `truncated` when the span is shorter than the row or the row was cut. The result lives in its row until the next request or the entity's end, so there is no queue beside the world.
- `path_events(world)` holds the `NavPathReady` events of the last run of `nav.requests` (none after a run that served nothing); `queued_requests(world)` the rows that run left pending. The polygon buffer of a request is clamped to 65535 like the node budget. Counters `nav.searches` (searches a tick) and `nav.queued_requests`; `stats(world).searches` counts every search served.
- A world without a navigation mesh runs no navigation system work: `nav.requests` skips before its zone (`should_run`), and its rows stay `Pending`.

## Agents

`NavAgent` (header `jage/navigation/navigation.hpp`) walks an entity to its destination over the mesh of its profile. The agent's own fields: `profile`, `areas` (a mask as `NavQuery`'s), `speed` (3.5 m/s), `acceleration` (8 m/s2, also the braking), `angular_speed` (360 degrees/s), `stopping_distance` (0), `repath_distance` (0.5 m), `auto_brake`, `rotate`, `avoidance`, `priority` (50), `time_horizon` (2 s), `drive`, `hold` and `destination` with `has_destination`. Everything else is `read_only` and written by navigation: `state` (`Idle`, `Waiting` for its first path, `Moving`, `Arrived`, `NoPath`, `OffMesh`, `OnLink`), `partial`, `replan`, `waiting`, `path_tick`, `path_goal`, `mesh_position` (its point on the mesh), `polygon` (the stable id under it), `corner` (the next one), `remaining` (metres along the corners to the path's end), `preferred_velocity`, `desired_velocity`, `velocity`, `yaw` and the `corridor` (stable ids from its polygon to the path's end). All of it is hashed gameplay state; the meshes are derived from the resident packages and need no row.

- `links`, `link_time` and `link_done` hold the links ahead on its corridor and its crossing (section "Links"). `set_destination(world, entity, point)` (C# `Nav.SetDestination`) sets the destination and adds `NavAgent` and `NavPath` when the entity has no `NavAgent` (not from a chunk call, an Error there); for an agent it moves no row, so a loop over agents may call it (chapter 22, "Changes inside a loop"), and `nav.follow` adds the `NavPath` of one that has none; it may be called every tick for a goal that moves, a new path is asked for only past `repath_distance`; `warp(world, entity, point)` (`Nav.Warp`) puts the agent on the nearest polygon within its profile's `snap` box at once, writes its `Transform` position and with it its `WorldPosition` when it has one, forgets its corridor and keeps its destination; `stop(world, entity)` (`Nav.Stop`) clears the destination and the corridor and stands it where it is. Each answers false for an entity this world does not simulate (a ghost in a client world), and `set_destination` and `warp` for a point that is not finite, with one Error. A Transform-driven agent is moved by navigation alone: move it elsewhere with `warp`.
- The agent asks for its path through its own `NavPath` row (section "Path requests"), so agents share the tick budget with every other request; the row is the agent's, a game that also calls `request_path` on it takes it over and the agent asks again. It asks when it has a destination and no corridor, when the destination moved more than `repath_distance` from the goal of its last request, and when `replan` is set: a tile under its polygon or corridor left (the residency's deactivation, a swap), the meshes were made anew (`load_tile_set`), or tiles arrived while its path was partial or failed. While a request waits it keeps walking its old corridor. A served path becomes the corridor from the polygon it stands on now; when that polygon is not on the path it asks again.
- `nav.follow` (Simulation, `INT_MAX - 103`, zone `nav.follow`) runs for every agent row with a `Transform` and authority, on jobs, each job writing only its own `NavAgent` and `NavPath` rows. It first adds `NavPath` on the main thread to agents without one. An agent without a destination sleeps: its row is read and not written, so its chunk does not count as changed and costs the transforms and replication nothing (`navigation.agents`); `polygon` and `mesh_position` are kept only while it has a destination, and the next one places it anew from its `Transform`. A path that starts on another polygon holding the same point (an agent on a vertex or an edge) is taken from there. Per agent: without a polygon it takes the nearest within its `snap` box (`OffMesh` when there is none, tried again every tick); a Velocity-driven agent's corridor start follows its `Transform`, which the game's motor moved (the walk along the surface from its point to the body's, and the corridor merge of Detour's path corridor on stable ids, after which the corridor is cut to the furthest of its next eight polygons the agent's own steps into, so one that steps round the other side of a corner is not pulled back to it; when the body is further than the radius beside that point or the climb above or below it, because it fell to another floor or was pushed over an edge, the nearest polygon at the body is taken and a new path asked for when it is another one). Then every corner to the path's end is pulled through the corridor with Detour's `findStraightPath` to the point of the corridor's last polygon nearest the destination, `remaining` is their length in xz (the walk, not the line of sight), and the agent is `Arrived` when `remaining - stopping_distance` is at most 1 mm; while the path to a goal that moved away is pending, the old path's end is no arrival and the agent stands `Waiting`. Otherwise the preferred velocity points at the next corner at `speed`, braked so it stops at the end (`sqrt(2 * acceleration * to_go)` with `auto_brake`, and never further than the end in one step), and within `acceleration * dt` of the last velocity.
- `nav.steer` (Simulation, `INT_MAX - 102`, zone `nav.steer`) avoids the other agents with reciprocal velocity obstacles (ORCA, van den Berg et al. 2011, the linear programs of their RVO2 written anew): first, on the main thread, and only when an agent with authority steers, every agent enters a grid of 4 m cells with its tick-start point (its `Transform` when it sleeps or the game moves it), its velocity, its height and its profile's radius, sleeping agents too; then on jobs each `Moving` agent with `avoidance` takes the eight nearest agents within `speed * time_horizon + 2 * radius + 1` metres (at most 64) whose bodies overlap its own in height, so agents on two floors ignore each other, ordered by (squared distance, entity id), makes one half-plane of permitted velocities for each over `time_horizon` (the step's time when they already overlap), and writes into `desired_velocity` the velocity within `speed` nearest its preferred one that keeps them all, or that breaks them least. Each agent takes half the avoidance from an equal neighbour, all of it from one that does not steer (idle, arrived, waiting, held, `avoidance` off) or whose `priority` number is lower, none from one whose number is higher. The grid and the neighbours are read from the tick's start, so no agent sees another's steered velocity and the job split changes no bit. Two agents at one point with one velocity part along x, the one of the lower entity id towards +x. The step of a Transform drive is clamped to the mesh by `nav.move`; for a Velocity drive `nav.steer` clamps `desired_velocity` itself where it changed it, to what one step along the surface allows, so a crowd pushes no body over an edge and a motor that does as told stays on the mesh.
- `nav.move` (Simulation, `INT_MAX - 101`, zone `nav.move`) moves each Transform-driven agent by its `desired_velocity` along the surface (`Mesh::move_along` from its polygon, clamped at walls, the corridor's start merged), takes the polygon's height and then the ground from a statics ray (`physics::raycast` down from `climb` above over twice `climb`, the profile's collider layers, statics only, past a solid body of the agent itself and what hangs below it: test `agents.a_solid_agent_walks_on_the_floor_and_not_on_itself`), writes the `Transform` position and, with `rotate`, a rotation about +y that turns towards its motion at `angular_speed`; an agent with a `WorldPosition` takes it along (`scene::follow_transform`). A Velocity-driven agent is only turned in `yaw`; its motor applies `desired_velocity` and may read `yaw`.
- Floating origins (chapter 18, chapter 33 "Places in a record"): tiles sit in the world's authored `GridFrame`, while world queries (`sample`, `find_path`, `raycast`, `random_point`, `random_reachable_point`), `nav.requests`, `nav.follow`, `nav.steer`, `nav.move`, `NavObstacle` carves, `NavLink` rows and run-time `bake_world` convert between `Transform` coordinates and the mesh's authored frame whenever a `SceneOrigin` stands away from it. Navigation registers `scene::add_origin_follower` (zone `nav.origin`) and `scene::add_place_mapper` in `engine/navigation/src/agents.cpp` for active `NavAgent` rows (`destination`, `path_goal`, `mesh_position`, `corner`, `links`, plus velocities and `yaw` in a `Geodetic` world) and active `NavPath` rows (`from`, `to`, `corners`, `links`), so an agent walking across an origin move or loaded from a record under another origin keeps its corridor and arrives at the same world place.
- A walk along the surface (`Mesh::move_along`, what `nav.follow`, `nav.steer` and `nav.move` step with) is Detour's `moveAlongSurface` written anew with two changes. Detour's walk opens the polygons whose edges toward a neighbour lie within the circle over the step and answers the target where a polygon's inside test claims it, else the point on a wall nearest to it. It took a target on an edge two polygons share, which by rounding neither claimed, and a tile border edge linked only along part of its length, whose unlinked stretch it took for a way on, and answered the nearest wall it saw, however far: on an island of the large-world game 11.4 m in one tick, which a Velocity drive's motor applied, so the body ended 1.26 m under the terrain, and on the `workload` scene 82 times in a run of `navigation.load`, up to 1.2 m. Here a target within four float roundings of a polygon's edge counts as inside, and a tile border edge leads on only along its links' ranges, the rest is a wall. A walk that would still end further from its target than it began, to four roundings of its coordinates, is refused: it stays at its start on its first polygon.
- An agent's velocity is never more than its `speed`: `nav.follow` caps its preferred velocity there (also after the game lowered `speed`), and a walk that `nav.move` or `nav.steer` steps with may not be longer than `speed` times the step's time (and four roundings). A walk that slides along a wall round a corner can be: in `navigation.load` 12 steps of 270 000, by up to 12 percent. It is walked again with the step shortened by the excess, then by halves, up to four times; where that too is longer, the step is not taken: the agent stands that tick, the step counts in `stats(world).refused_steps`, and a Warning names the system, the entity, the step's length and the length allowed.
- An agent is held back while the last step brought it less than a quarter of its pace (its `speed`, braked before its stop, at most what its `acceleration` gives in a second) along its preferred velocity: behind a crowd that steering stops it in, or a Velocity drive's body against something the mesh does not hold. `stuck_time` (`read_only`) counts the seconds; at each full one it asks for a new path and sets `passing`: `nav.steer` then leaves out the neighbours that stand (no steering of their own and no velocity), so a row of standing agents lets it through, until it gains again and none of them is within 1.5 times the two radii. Agents that walk are avoided all the time. An agent that wants to stand (arrived, waiting, no path, held) is not held back. `hold`, the game's own field, holds an agent of either drive (a root, a stun, a swing): no desired velocity, its path and its requests kept, so it goes on in the tick after `hold` ends.
- Every step is a function of the agent's row, its `Transform` and the meshes: no agent reads another's row, so the job split and the order of rows change no bit (`navigation.load`). Angles come from `core::detmath`, the rest is basic arithmetic and `sqrt`.
- Authority: `set_authority(fn)` installs who simulates an entity; replication registers it so a ghost in a client world is skipped (chapter 27, "Navigation"), and the server's moves arrive by the snapshot. Null answers true for every entity.
- A world without a mesh runs neither system (`should_run`): an agent sent on its way keeps its goal, stands where it is and walks once the tiles are there (test `navigation.agents` `an_agent_without_tiles_keeps_its_goal_and_walks_once_they_are_there`).

## Moving formations

Add `NavFormation` to each follower with a `NavAgent` and a `Transform`. Set `leader` to another entity with a `Transform` in the same coordinate system. Set `offset` in metres in its local axes. For two escorts use (-2,0,-2) and (2,0,-2). Rotation turns both slots with the leader. Scale has no effect. Give slots enough room for both radii.

At the start of `nav.follow`, before workers move anyone, `nav.formations` updates each authoritative follower's destination. Repath distance and the normal path budget limit searches. Local avoidance stays in `nav.steer`, so a follower can leave its slot to pass another agent. The slot is a goal, with no promise of rigid spacing in a bottleneck. A missing leader, self reference or invalid slot stops the follower. Use `hold` to pause. Remove the component before stopping permanently or assigning an independent destination, as a valid slot supplies a destination every tick.

## Obstacles

`NavObstacle` carves its footprint out of the tiles under it, so paths and agents go round it. Its fields: `shape` (`Cylinder`, upright, or `Box`), `center` (offset in the entity's space), `size` (a box's full extents; a cylinder's diameter in x and height in y; scaled by the entity), `move_threshold` (0.1 m); `read_only` and written by navigation: `carved`, `refused`, `carved_center`, `carved_half`, `carved_yaw`. These fields are the obstacle's state in the hashed rows; what the meshes hold is derived from them.

- The footprint comes from the entity's `Transform` (a root entity): an upright turn keeps the shape and turns a box about +y (`yaw` from `core::detmath`); a tilted entity carves the axis-aligned bounds of its box. A footprint has moved when its centre or its extents moved more than `move_threshold`, or a box's corner moved that far by its turn. An obstacle whose pose or size is not finite carves nothing.
- Give the obstacle's own size: each profile's tiles take it grown by that profile's `radius` (a box in x and z, so its corners a little more) and downwards by its `height`, as the bake keeps an agent off a wall and out from under a low ceiling. So an agent's centre stays a radius off the obstacle, and the ground under a barrier that hangs lower than the agent is high is closed.
- `nav.tiles` (Simulation, `INT_MIN + 100`, zone `nav.tiles`) runs first in the tick: it takes the world's `NavSettings` row, sets the tick a request of `kCurrentTick` takes, and carves, in (`StableId`, entity) order and up to `carves_per_tick` (4), each obstacle that appeared or moved; the rest wait in that order (counter `nav.carves_queued`). Before them, outside that budget, every carve leaves whose obstacle is gone (its entity destroyed or switched off, its `NavObstacle` or `Transform` removed), so what the tiles hold after `nav.tiles` is what the rows say. For each it writes the carved fields and collects every resident tile (all profiles and layers) its old or new footprint reaches; those tiles are rebuilt on jobs from their coded layers with every carved footprint that reaches them marked not walkable (`build_mesh_tile` with `Carve`s: Detour's `dtMarkCylinderArea` and `dtMarkBoxArea`, the box's half-angle terms from `core::detmath`), and swapped in on the main thread in the same tick (zone `nav.carve`, counter `nav.carves`). A tile no footprint reaches any more goes back to its baked bytes (in place for a package's tile). Agents whose polygon or corridor crosses a swapped tile ask for a path again in that tick's follow.
- No rebuild outlives its tick, so no job reads a chunk's bytes across a deactivation or a swap, and a tile's carve is a function of its layer and the rows' carved fields. A carve that leaves a tile without polygons takes it out until the carve goes; a tile that a carve would leave with more than 255 regions or 4 095 polygons refuses the obstacles that are new to it in that tick (all of them, when it is the tile that is new): one Error, no tile holds them, the others' carves stay, and their rows say `refused` until they move.
- A chunk that arrives under a resident obstacle's carved footprint is carved in its commit (the residency listener rebuilds its new tiles at once), so no tick sees it uncarved.

## Links

Links join two points of the mesh that no polygon edge joins: a jump over a wall, a ladder to a deck, a teleport across the world, a door into a graph chunk. They are rows of a link table, never Detour's off-mesh connections, so a tile rebuilt from its layer loses none and a link is not bound to tiles beside each other.

- `NavLink` on an entity: `start` and `end` in the entity's space through its `Transform` (world space without one), and through its parent's world matrix when it has a parent, as the editor draws it, `width` (metres across, perpendicular to start and end in xz), `cost` (what taking it costs a search; below 0, the default, the distance between its ends times its area's cost), `bidirectional`, `area` (1 to 63: a query whose area mask leaves it out does not take it), `kind` (`Jump`, `Ladder`, `Teleport`, `Custom`), `enabled` and `traverse` (`Auto`: navigation carries the agent; `Script`: the game does).
- The link table of a world (`detail::refresh_links`, `links.cpp`): every enabled row as a `LinkDesc`, and the door links. Each mesh resolves every end to the nearest polygon within its profile's `snap` box (`Mesh::set_links`); a link whose two ends resolve is one directed edge, two when bidirectional, ordered by (start polygon, end polygon, edge cost, `StableId`, entity, ordinal). An end that does not resolve leaves the link inactive: over a tile that is not resident (a teleport into a chunk that is not resident) silently, over a resident tile without a polygon in reach with one Warning naming the entity, again only after it resolved in between. A link whose two ends lie on one polygon is left out. The table is resolved again whenever tiles enter, leave or are carved (the residency's activation and deactivation, `rebuild_tiles`, `load_tile_set`, `bake_world`, a restore) and whenever a row changed, which `nav.tiles` and `nav.requests` check at their start by a hash over the rows; it is derived state and holds nothing a snapshot needs.
- Doors: Detour joins tiles only along tile borders, so a graph chunk never joins the grid by a shared band. For each `Door` portal of the residency's index whose two chunks are resident, every mesh gets door links: points along the aperture's floor edge (its lowest, longest edge in world space) one agent diameter (twice the profile's radius) apart, each resolved on both chunks' stacks (a grid chunk's layers 0 to 63, graph chunk g's (g + 1) x 64 onwards), bidirectional, cost 0, kind `Custom`, no entity. They are a function of the index and the resident set and hold no state; door links are no shortcuts.
- In the search a link is an edge after the polygon's chain (section "Queries"). A wide link is entered at the point of its width nearest the corner the run comes from and left as far across its width, on the polygon it reaches. A polygon is one place in the search, so a path holds each at most once: a link back into a polygon the search has already walked on from (a pad beside a teleport that ends on the same wide floor) is not taken.
- `MeshStats::links` and `WorldStats::links` count the active directed edges.

Agents cross links: a served path's `NavPath::links` becomes the agent's `links`, the links ahead on its corridor. `nav.follow` pulls the corners of the corridor's run up to the next link's start (no braking before it, never past it in one step); within the profile's radius of that start, on the link's polygon, the agent enters the link, because neighbours may hold it beside the point: state `OnLink`, `link_time` 0, one `NavLinkEntered` (entity, link, kind, traversal, start, end), the crossing starting from where it stands. `nav.move` then carries an `Auto` link: a `Teleport` lands at once, a `Jump` follows a parabola from start to end whose top lies 0.5 m over the higher end, a `Ladder` and a `Custom` link (a door's) go straight, both at the agent's `speed`, all of it basic arithmetic, and the agent lands at the end: its polygon the link's end polygon, the corridor from there, state `Moving`, one `NavLinkLeft`. A `Script` link waits with the agent standing until the game calls `complete_link(world, entity)` (C# `Nav.CompleteLink`); the next `nav.move` lands it. Navigation moves the `Transform` over a link for both drives, with one exception: a Velocity-driven agent walks through a door on its own motor. The meshes of both sides end a radius before the door, so for that stretch it has no polygon: it stays `Moving`, `desired_velocity` points at the far side while `link_time` runs, and once it is there it has the far side's polygon and its `NavLinkLeft`; pushed away from the door it is placed where it stands and asks for a new path. `links_entered(world)` and `links_left(world)` hold the events of the last tick in (`StableId`, entity) order, polled as `path_events` is. A tile change under the corridor clears the links ahead but leaves the one the agent is on; when it was the link's end that was rebuilt, the agent lands at the same point and the next `nav.follow` finds its polygon; `warp`, `stop` and meshes made anew end a crossing.

## Run-time bakes and snapshots

`bake_world(world, error)` (C# `Nav.Bake`) bakes a world that has no packages (`bake_world_tiles` gives its tile set without installing it, the editor's bake of a scene): its static colliders (as the package bake reads them: no trigger, a layer the profile reads, no moving body; `physics::shape_triangles`, so the world's physics is synced), its `NavModifier` (`ignore`, `area`, `water`) and `NavModifierVolume` rows and its `Water` surfaces, at its `NavSettings` row, on the job system, into tiles that replace its meshes; the obstacles' carves are made again from their rows. The caller waits for the whole bake. A tile that cannot be baked is left out with an Error, as in a package. The world keeps the tiles twice, the meshes' and a clean copy for tiles that are no longer carved and for the snapshot, which holds them all. It refuses a world whose tiles ride a residency, a world with nothing to bake and settings that do not validate.

Snapshots (chapter 06): the hashed state is `NavAgent`, `NavPath`, `NavObstacle` with its carved fields and `NavLink`; the meshes and their link tables are derived from the resident packages, the carved fields, the link rows and the index's doors, so a snapshot at any tick boundary restores without divergence for everything from `nav.tiles` on (an obstacle destroyed or switched off after `nav.tiles` ran leaves the tiles in the next tick's run; after a restore a destroyed one has left already, which only a direct query before that run sees). The one state nothing derives, the tiles `bake_world` made, is the snapshot section `NAVT` (version 1, the tile set format). Restore: the section's tiles come back as the world's meshes; package tiles are what the host's residency holds; every carve is made again from the rows' carved fields; the link ends resolve again; agents' rows are left as restored, an agent in mid-link included. A snapshot without the section on a world with run-time tiles leaves them cold with one Warning (no mesh until the next bake).

## C#

`csharp/Jage.Runtime/Nav.cs`, the static class `Nav` with the `World` first as `Jage.Physics`, over the ABI groups `JAGE_ABI_NAVIGATION` and `JAGE_ABI_NAVIGATION_APPENDED` (`nav_*`, `engine/navigation/src/abi_navigation.cpp`, chapter 22): `Nav.Sample`, `Nav.FindPath` (the corners into the caller's `Span<Vec3>`), `Nav.Raycast`, `Nav.RandomPoint` and `Nav.RandomReachablePoint` (a `Nav.Generator`, the six words of `core::RngState`, passed by `ref` and advanced; `Nav.Generator.Stream(seed, subsystemHash, entity, index)` is `core::Rng::stream`), `Nav.RequestPath`, `Nav.TryTakePath`, for agents `Nav.SetDestination`, `Nav.Warp` and `Nav.Stop` (section "Agents"), `Nav.Bake` (section "Run-time bakes and snapshots"), and for links `Nav.TryGetLink` (the link an agent is on: the `NavLink` entity, kind, traversal, start, end and whether `CompleteLink` ended it; ABI row `nav_link_state`) and `Nav.CompleteLink` (`nav_complete_link`), so a game polls the agent and carries it over a `Script` link. The query is the generated `NavQuery` struct (`profile`, `extents`, `areas`, `max_nodes`; zero means the defaults), the row the generated `NavPath` component. Each call answers with the bits of its C++ twin, writes into the caller's memory and allocates nothing on either side once a thread's scratch stands. The rows link into every player (chapter 26, "The player's link"); a build without `jage_navigation` answers 0 and reports "this build carries no navigation" once per row.

## Reference scenes

`floor` (a 64 m square), `wall` (a wall with a gap), `steps` (0.9 m and 1.0 m steps, 45 and 50 degree ramps), `bridge` (3 x 3 tiles, a deck 4 m over the ground with ramps, a block with two routes of equal cost round it), `workload` (the server workload of `jage physics bench`, chapter 35: 4 x 4 cells of 32 m from `physics::bench_cell`, each a seeded 17 x 17 heightfield and 40 box buildings). The probes, the CLI (`reference:<name>`) and the tests bake them at the default settings.

## CLI and MCP

`jage nav` (MCP `cli.nav`), each subcommand with `--json`:

- `nav graph <file> [--turns] [--flow]` reads a JSON graph and returns JSON with `reachable`, `cost` and `path`. Use `{"kind":"grid","width":4,"costs":[1,9,1,1,1,1,1,1],"from":0,"to":3}` for the example above. Replace `grid` with `hex` for axial cells. For `point` omit width and supply `"edges":[[0,1,2],[1,3,1]]`. The turns flag keeps bends and endpoints. The flow flag includes the complete next and distance arrays with null for unreachable nodes.
- `nav info`: the Recast version, the tile set format, the default settings' hash and profile, the reference scenes.
- `nav bake <project> <world> [--chunk name] [--profile n] [--out dir]`: every unit's tiles at the world's NavSettings, with tiles, polygons, section 7 bytes and seconds per unit and in total; `--out` writes one `<chunk>.jagenav` each. Tiles that could not be baked are listed with their reasons (`--json`: `missing` in total and per unit with `x`, `z`, `profile`, `reason`), the rest is baked, and the exit code is 1. In a program without the project tools (the server profile) it says so.
- `nav tile <file|reference:scene> [--out file.jagenav]`: the tile set's digest, profiles and tiles with their polygons and bytes; `--out` writes it.
- `nav path <source> --from x,y,z --to x,y,z [--profile n] [--link ax,ay,az:bx,by,bz[:cost[:oneway]]]...`: status, `partial`, `truncated`, corners, length and the links taken (each with its corner, kind and ends); every `--link` is a jump of the mesh's link table, bidirectional unless `oneway`, and one whose end lies off the mesh is named. Without `--json` exit 0 only for a complete path, with it exit 0 whenever the answer is printed.
- `nav path <source> --from x,y,z --to x,y,z [--profile n]`: status, `partial`, `truncated`, corners and length; without `--json` exit 0 only for a complete path, with it exit 0 whenever the answer is printed.
- `nav raycast <source> --from x,y,z --to x,y,z [--profile n]`: hit, fraction, point, normal and polygon.
- `nav bench [--scene floor|wall|steps|bridge] [--searches n] [--runs n]`: bakes the reference scene (default `bridge`), draws `searches` (default 256) pairs of area-weighted points from a fixed stream, searches each pair once to warm the thread's scratch, then times every search of `runs` (default 8) passes on one thread with the monotonic clock and prints the scene's tiles and polygons, the complete and partial answers, the mean polygons a path, and the median, p99 and mean microseconds of a search. `nav bench --agents n [--steps n] [--scene name]` runs `n` agents (default 300) for `steps` (default 300) steps at 30 Hz on a reference scene (default `workload`), each walking between area-weighted points of a fixed stream, taken from the region most of 16 first draws reach (so no agent starts or ends on an island such as a box top), and given the next when it arrives or finds no path, on the job system when it runs, and prints the arrivals, the steps' median, p99 and mean milliseconds and the world hash. The acceptance numbers are measured with it on the test machines and written there. `nav bench --carves n [--scene name]` times `n` rebuilds of one tile from its layer with one 2 m obstacle on it, what `nav.tiles` does for every tile a carve reaches.

## Editor

Every navigation edit is a document command (one undo step), an MCP tool and a `jage edit` command (`engine/editor/src/navigation_editor_commands.cpp`, MCP class Open); the inspector shows `NavSettings`, `NavAgent`, `NavObstacle`, `NavLink`, `NavModifier` and `NavModifierVolume` from the schema. A component command writes only the fields it names (the rest stay or take their defaults) and refuses a value out of its field's range naming the field; it adds a `Transform` to an entity without one.

| Command | What it does |
|---|---|
| `nav.bake` | bakes the open document and keeps the tiles as one mesh per profile: a scene as the run-time bake does (`bake_world_tiles` on the expanded document's world, CSG built, transforms composed, physics synced, at its `NavSettings` or the defaults), the edited streamed world as `jage nav bake` does (each unit through the section baker from the saved documents, `chunk` for one unit; a world without `NavSettings` is refused with the CLI's sentence). The answer has the CLI's fields: `scene` or `world`, `profiles`, `tiles`, `polygons`, `bytes` (the world's: the sum of the units' section 7 bytes), `seconds`, `missing` (tiles that could not be baked, each also an Error in the console), `units` (chunk, tiles, polygons, bytes, seconds, missing each) and `unsaved`, the world's open documents with edits the bake did not read (one Warning). It switches the view on |
| `nav.profile.set` | adds (`profile` the next number), edits or removes (`remove`) a profile of the `NavSettings` singleton (`name`, `height`, `radius`, `climb`, `slope`, `cell`, `cell_height`, `tile`, `snap`, `max_water_depth`, `layers`, `edge_error`) and sets the budgets `paths_per_tick`, `max_nodes`, `carves_per_tick`; the settings must validate (a `tile` that divides an open streamed world's cell). On a chunk of the edited world it is refused: "NavSettings live on the world document only" |
| `nav.area.set` | names an area (1 to 63) and sets its `cost` per metre, one number for every profile or an array of 8, or removes it from the table; the world document only, as above |
| `nav.agent.add` | makes the entity a `NavAgent` or edits one (`profile`, `areas`, `speed`, `acceleration`, `angular_speed`, `stopping_distance`, `repath_distance`, `auto_brake`, `rotate`, `avoidance`, `priority`, `time_horizon`, `drive`); a profile the settings do not have is refused |
| `nav.obstacle.add` | adds a `NavObstacle` fitted to the entity's collider: a box stays a box of its size, a sphere, capsule or cylinder becomes an upright cylinder of its diameter and height, at the collider's centre; `shape`, `center`, `size` and `move_threshold` override; `fitted` says whether a collider was there |
| `nav.link.add` | a `NavLink` on a new entity at `position` (its local and stable id given by `entity` and `stable` or recorded in the command log) or on `id`: `start`, `end` in the entity's space, `width`, `cost`, `bidirectional`, `area`, `kind`, `enabled`, `traverse`. Each end must have a polygon of the kept bake (`profile`, default 0) within the profile's `snap` box, else it is refused naming the end, the box and the point; the answer holds both ends in world space and their polygons' stable ids |
| `nav.link.set` | moves a link's `start` or `end` (in the entity's space, or with `space` `world` in world space, as a handle drag passes them) or edits its fields; a moved end without a polygon in reach is refused the same way, an end the call leaves is not checked |
| `nav.modifier.add` | gives the entity's colliders an `area` in the bake, leaves them out of it (`ignore`) or makes them a water surface (`water`) |
| `nav.volume.add` | a `NavModifierVolume` (`shape` Box or Prism, `size`, `points` three to eight `[x, z]`, `height`, `area`) on a new entity at `position` or on `id` |
| `nav.path` | a path on the kept bake with the links of the target's documents (their `NavLink` entities through their documents' world matrices) and its area costs: status, `partial`, `truncated`, polygons, length, corners and the links taken with their entity, document, kind, corner and ends |
| `nav.sample` | the nearest polygon within the box about `point`: its point, stable id and tile |
| `nav.raycast` | walks the kept bake's surface from `from` towards `to`: hit, fraction, point, normal, polygon |
| `nav.view` | shows or hides the view (`show`, or `toggle`; without both it only reads; off until a bake is kept, then on until the user switches it off) and picks its `profile`; answers what it draws: `mesh` (`kept`, `play` or `none`), tiles, polygons, open edges, links, link ends off the mesh, obstacles |
| `nav.info` | the document holding the settings, whether it has them, their hash, profiles, areas and budgets; the target's agents, obstacles, links, modifiers and volumes; the kept bake (document, tiles, polygons, bytes, `current`: the open documents hold what it read) and the Recast version |

The kept bake belongs to the session (`command_state("nav")`, chapter 14), to the open project and to the document it was made of; a query or link command bakes first when none of the open document is kept and says so (`mesh`: `baked` or `kept`). A window reads the saved documents of a world and bakes them on a job, after a save that runs, and the command answers when the mesh is there (chapter 14, "What waits for files"). `nav.bake` is explicit: an edit leaves the kept tiles as they are until the next bake, as `nav.info`'s `current` shows.

The view (`paint_navmesh` in `engine/editor/src/viewport_profiler.cpp`, beside `paint_colliders`, with `ui::DrawList` and the viewport's projector) draws the kept bake while editing and the played world's meshes in play mode, carves included, from `Mesh::outline`: polygons tinted by area (63 blue, a named area its own colour), tile borders grey, polygon edges faint, walls blue, tile border edges without a neighbour red; each `NavLink` of the document as an arc, green when both ends reach a polygon within the snap box and red when one does not, with a square at each end; each `NavObstacle`'s footprint at its base (in play mode the carved one). What it draws of the mesh is made once per `Mesh::revision`, and while editing the document's entities with a link or an obstacle are listed once per document revision; switched off it costs nothing.

Link handles: the ends of a selected `NavLink` are handles. A left drag that starts within 8 points of one moves that end over the horizontal plane through where it was grabbed, drawn red while it has no polygon in reach; the release runs one `nav.link.set` with the end in world space, so the drag is one undo step and the same command runs headless. An end on the entity's own origin leaves the click to the gizmo there when the move, rotate or scale tool shows one; the select tool drags that end. A refused end changes nothing and names its reason in the console.

## Probes

`jage test-scene --headless` runs `navigation/bake` (the wall scene bakes to the same digest twice), `navigation/path` (a path round the wall passes its gap) `navigation/agents` (an agent walks round the wall through its gap and arrives at its destination), `navigation/obstacle` (an obstacle in the doorway blocks it in its tick and the path returns when it goes) and `navigation/link` (an agent takes a one-way jump over the wall where it is cheaper than the gap, entering and leaving it once, and the way back walks through the gap).

## Tests

ctest `navigation.<suite>`:

| Suite | Pins |
|---|---|
| `graph` | grid, axial hex and directed point routes against all-pairs relaxation, equal costs, ordering, malformed input, turn points and every next hop on a 256 by 256 field |
| `digest` | the stable qsort mapping; the SHA-256 of the bridge and steps tile sets, the same with one worker and with the job system, and through a write and read |
| `layers` | on the reference scenes and on broken ground of up to 900 slabs: every walkable span lies in exactly one layer, no layer holds two over each other, every connected step stays inside a layer or is a portal, before and after the cut; ordinary layers keep Recast's bytes and the reference scenes keep Detour's regions. Ramps rising 288 steps along either grid axis keep a complete path and heights within one step at 0.1 m and 0.02 m. A portal to a neighbour above the range keeps the highest available step; a floor under 400 platforms bakes, which Recast refuses; a layer of too many regions is cut and paths cross the cut; one worker and four give the same bytes; on hills of 4 m and the same hills 3 m over them `sample` names the floor asked for at every metre, and a layer rebuilt without a change is its baked tile |
| `order` | 24 seeded orders of arrival over the bridge world, a third of the tiles removed and added again in another order: one state hash, one answer to a fixed set of paths, nearest polygons, rays and random points, reachable ones included, no full link pool; the hashes pinned (the answers hashed field by field, no padding byte), so the Linux and Windows runs prove the query bits as `digest` proves the tile bytes; the outline lists every baked polygon in stable id order, the same in reverse arrival, and without the middle tile its neighbours' edges towards it are `Open` until it comes back; 400 random points within 10 m of a wall lie on its near side, within 40 m also behind it through its gap; a path without a corner span tells the ground round the wall from the wall's top and from a point off the mesh |
| `profile` | a 0.9 m step is climbed and a 1.0 m one is not, 45 degrees is walked and 50 is not, a path rounds a wall's end no nearer than the radius; an area of cost 10 in the world's `NavSettings` row turns a path to the longer route; with two profiles in one world the 8 m gap beside the wall lets radius 0.4 through and not radius 4.5; ground 1.2 m under a water surface has no polygon at 1.155 m, ground 1.1 m under it has; the floor of a hall under a lake has one, the lake's own floor and a pool in the hall do not, 60 m of water included |
| `refusals` | a tile that does not divide the cell, a tile over 255 voxels, a layer base that is no stack and one past the 16 382 graph chunks (the last one bakes), another tile set format, a cut tile set, a tile added twice, a start off the mesh, a search out of nodes; a path of two corners into a span of two is not `truncated` and into one it is; a node budget past 65535 is clamped; the assert handlers are installed (Debug builds); of six tiles the one with 71 floors over each other is named and left out, and a path goes round it; a box 70 m over or under the floor finds no polygon; a point that is not finite is refused by `sample`, `find_path` and `raycast` |
| `cache` | a 3 x 3 world packed twice reuses every unit; a box moved into a corner cell bakes that unit and the three that read it, five reused; the index is version 7 with section 9; a chunk with 70 floors over each other in one tile ships without that tile with one Error naming both, and the next pack bakes that chunk alone again |
| `streamed` | a ray from a deck onto a ramp above another ramp at five tile sizes, a path across three chunks has no gap; a modifier volume and a lake on the border x = 64 give both sides area 5 and no ground under the lake; a trigger box on the ground leaves the ground's polygon; a volume of area 7 in the world document marks the ground; colliders marked as water, a flat trigger, a sloped slab and a static record of a package, leave no ground deeper than the swim depth under them and are none themselves |
| `residency` | a path to a chunk that is not resident ends partial; after the source moved the far chunk's tiles are in and the corner's are gone; a refresh of the far chunk leaves the same state hash; a world with a second runtime layer bakes tiles for the first layer only; a swap to packages of other settings makes the meshes anew with every tile back; the residency's end takes its tiles; a chunk that arrives where an obstacle stands has no ground under it in that commit, through carves, refreshes and deactivations that follow each other; a world without NavSettings has no mesh and answers NoMesh |
| `requests` | 200 requests at 64 a tick are served 64, 64, 64, 8 in (tick, StableId, entity) order with their events in that order; a second request replaces the first and a request on a served row is pending again; a short span sets `truncated`, the row holds the bits of `find_path`; a world without a mesh leaves its rows pending; a request of `kCurrentTick` carries the step served next; a `NavSettings` row of 3 paths a tick serves 3 |
| `agents` | an agent stops 1.5 m short with a stopping distance of 1.5 m, and one walks round the wall through its gap to its destination; a Velocity drive writes `desired_velocity` and leaves the `Transform` to the motor, whose move the corridor follows; `warp` and `stop` act at once and refuse an entity without `NavAgent`; an entity the authority seam answers false for is not moved; meshes made anew make an agent path again; a goal set every tick asks only when it moved past `repath_distance`; a body that fell from a deck to the ground paths from the ground; an agent on a vertex four tiles share takes its path with one search; a goal 7 m away behind a wall is as far as the walk round it, and a stopping distance of 30 m ends on the goal's side; no `Arrived` for a new goal before its path; a body off the mesh reads `OffMesh` and walks on when it is back; 40 sleeping agents are not written in 10 steps; a body at 0.3 of its step asks for no new path, at 0.2 for one a second, and one held for 3 s for none, its path kept; an agent behind a closed row of standing ones passes it after a second and avoids again behind it; 48 agents along and across the corner of four tiles all arrive; walks from random starts within 2 m to the ends, middles and random points of every shared edge of the `workload` scene, and from 0.1 to 0.6 m inside to 5 cm past each tile border edge, at the origin and moved to (5120, -12288), end no more than 1 cm further from the target than they began; agents that step from 1 m in x or z onto shared vertices at 32 Hz and 2 m/s, at both places, never step or are told more than 1/16 m; an agent walking round the wall crosses a floating origin move in Flat and Geodetic worlds and arrives at the same world destination |
| `steering` | two followers cross towards moving slots, turn with the leader and stop on leader loss. Two agents head on along one line pass each other no nearer than their two radii (0.8 m) and both arrive; with `avoidance` off they meet; an agent on a deck and one under it cross without leaving their lines; two and three agents at one point part and arrive; of 40 Velocity bodies that crowd round the middle and the corners of a platform of 15 m for 60 s none leaves the mesh |
| `obstacles` | every wall tile rebuilt from its layer without obstacles equals its baked bytes; a box in the doorway blocks the path in the tick it appears; a move of 0.05 m carves nothing and one of 0.5 m carves again; when it goes the path returns and the state hash is the clean one; with one carve a tick three obstacles are carved over three ticks in StableId order; an obstacle switched off opens the doorway and switched on closes it again; no ground 0.2 m beside a crate nor under one 1.5 m up, ground 0.9 m beside it and under one 2.5 m up; walls that would leave more than 255 regions in a tile are refused with one Error in five ticks and the first walls stay |
| `links` | a one-way jump over the wall is taken from one side and not back, eight metres wide it is entered and left at the height of the path's start across it, a disabled link is not, and the jump still holds after a carve rebuilt the tile it starts on; a ladder between the ground and the bridge's deck is taken both ways; of two equal teleports across tiles the lower `StableId`; the shortcut bounds of two chained teleports; an agent crosses an `Auto` jump on its arc and a teleport at once, and waits on a `Script` link until `complete_link`, each with one `NavLinkEntered` and one `NavLinkLeft`; a jump under a parent moved 40 m resolves its ends in the parent's space and is taken; free links that lead back into the start polygon, or lie in it, end the search with a path; an agent beside a door point by less than its radius goes through, and lands by its position when the carve rebuilt the far tile |
| `snapshot` | a run-time bake of two static colliders and a trigger marked as water (no ground under it), four agents and two obstacles: a capture between the second obstacle's move and its carve (one carve a tick) and in mid-path, restored and run 60 steps, ends on the hash of the straight run; the capture holds the `NAVT` section; after both obstacles were destroyed in one tick, a restore has the same meshes; a snapshot without it leaves the run-time tiles cold |
| `doors` | a world with a graph chunk (`vault`) beside a pad of chunk 001_001, joined by a door: the vault's tiles lie on layers 64 to 127; while only 001_001 is resident a path into the vault ends partial and neither the door nor a teleport row into it is in the link table; with both resident the path enters through one door link (from the grid's stack to the vault's) and the teleport is taken where cheaper; a box at the vault's floor height over 001_001's terrain finds no polygon |
| `creatures` | `tests/services/Creatures.cs` (section "A creature from spawn to attack range") on a streamed world of three flat chunks with a residency of the server profile, the C# systems alone deciding and moving: 40 creatures at 1.1, 1.8 and 2.5 m/s spread within 12 m, follow their prey over a chunk border, stop within 3, 10 and 30 m of it with their radii apart, follow again when it walks 30 m on with a search each time it moved half a metre, and two runs end on one world hash; of two over each other the one on a deck walks down its steps to the prey under it; prey in a chunk that is not loaded leaves the creature `Arrived` and `partial` at the mesh's edge until the chunk is active, and prey that hides sends it home; roaming stays within its radius and a frightened one runs; skipped without the runtime |
| `scene` | a scene with a floor, a wall and `NavSettings`: the scene flow brings the tiles and a path rounds the wall; a Single load of a scene without settings takes them; the shipped file gives the same state hash; a cut file and one baked with another radius are refused |
| `load` | 300 agents on the `workload` scene for 900 steps at 30 Hz, starts and destinations area-weighted points of the region most draws reach (not the box tops), each given a new one when it arrives: one world hash inline and on four workers, pinned on arm64; at least 200 arrivals, 80 percent of full pace walked, none without a path or off the mesh (the M5 Pro Mac mini: 214 arrivals, 28 033 m) |
| `script` | a host that links `jage::scripting` and `jage::navigation` alone, not the client's bindings, runs `ServicesFixture.Calls.Nav` and `NavTake` on the wall scene: `Nav.Sample`, `FindPath` (into 64 and into 2 corners), `Raycast`, a path without a corner span, four `RandomPoint`s and four `RandomReachablePoint`s with the generator's state after them, a profile without a mesh, `RequestPath`, `TryTakePath` while pending and after the step, each equal to the C++ bits; `NavAgentCalls` and `NavStop`: `Nav.SetDestination`, `Warp` and `Stop` act on the rows as their C++ twins, the agent walking between, and `Nav.Bake` on a world without a static collider is refused and leaves the meshes; `NavLinkCalls`: `Nav.TryGetLink` on an agent on a `Script` link reads the C++ row's link, `Nav.CompleteLink` ends it and the agent lands in the next step with `NavLinkLeft`, both refuse an entity without `NavAgent`; `NavAgentCalls` and `NavStop`: `Nav.SetDestination`, `Warp` and `Stop` act on the rows as their C++ twins, the agent walking between, and `Nav.Bake` on a world without a static collider is refused and leaves the meshes; `NavReach`: the `CanReach` of section "A creature from spawn to attack range" says yes to a 0.9 m step, no to a 1.0 m one, no to a spot on a 50 degree ramp that the search alone snaps to the floor below, unknown when the nodes run out; skipped without the runtime |
