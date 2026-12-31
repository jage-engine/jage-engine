// source: own, manual 47 "C#"
using System;
using Jage.Components;
using Jage.Native;

namespace Jage
{
    /// <summary>Navigation from C# (chapter 47): the nearest polygon, paths, rays and random points on a world's navigation mesh, path requests as NavPath rows that nav.requests serves within its tick budget, agents that walk to a destination (SetDestination, Warp, Stop) and the links they cross (TryGetLink, CompleteLink). Every call answers with the bits of its C++ twin; outputs go into the caller's spans and no call allocates. A NavQuery left zero reads profile 0, the profile's snap box, every area and the settings' node budget.</summary>
    public static unsafe class Nav
    {
        /// <summary>Four neighbours on a grid, six on an axial hex lattice or explicit directed links between points.</summary>
        public enum GraphKind : uint { Grid, Hex, Point }

        /// <summary>Build a shared field towards goal. Costs are row-major, zero blocks a cell and one is neutral. Points use width zero and (from, to, cost) triples. Both output spans need one entry per node. Unreachable nodes get uint.MaxValue and ulong.MaxValue.</summary>
        public static bool BuildFlow(GraphKind kind, uint width, ReadOnlySpan<uint> costs, ReadOnlySpan<uint> edges, uint goal,
                                     Span<uint> next, Span<ulong> distance)
        {
            if (!Engine.Attached || Engine.Api->nav_graph == null || edges.Length % 3 != 0 || next.Length < costs.Length || distance.Length < costs.Length) return false;
            fixed (uint* c = costs, e = edges, n = next)
            fixed (ulong* d = distance)
                return Engine.Api->nav_graph((uint)kind, width, c, (uint)costs.Length, e, (uint)(edges.Length / 3), goal, n, d, 0, 0, null, 0, null) != 0;
        }

        /// <summary>Write as much of the route as fits. Returns the full length, zero for no route or -1 for invalid input. Turns only removes interior nodes along straight grid and hex runs.</summary>
        public static int GraphPath(GraphKind kind, uint width, ReadOnlySpan<uint> costs, ReadOnlySpan<uint> edges, uint start, uint goal,
                                    Span<uint> path, bool turnsOnly = false)
        {
            if (!Engine.Attached || Engine.Api->nav_graph == null || edges.Length % 3 != 0) return -1;
            uint length = 0;
            fixed (uint* c = costs, e = edges, p = path)
                return Engine.Api->nav_graph((uint)kind, width, c, (uint)costs.Length, e, (uint)(edges.Length / 3), goal, null, null,
                                             start, turnsOnly ? 1u : 0u, p, (uint)path.Length, &length) != 0 ? (int)length : -1;
        }

        /// <summary>A point on the mesh and the stable id of its polygon, the same for every order tiles arrive in.</summary>
        public readonly record struct Point(Vec3 Position, ulong Polygon);

        /// <summary>A path's answer: the status, whether it ends short of the goal (Partial), whether it has more corners than the span holds (Truncated), the corners written and the polygons it crosses.</summary>
        public readonly record struct PathResult(NavStatus Status, bool Partial, bool Truncated, int Corners, int Polygons);

        /// <summary>A walk along the surface: whether it met a wall before the end (Hit), the fraction walked, the point it stopped at, the wall's normal and the last polygon walked.</summary>
        public readonly record struct RayResult(bool Hit, float T, Vec3 Position, Vec3 Normal, ulong Polygon);

        /// <summary>The state of the engine's deterministic generator (core::RngState): a stream of a seed, a subsystem hash, an entity and an index. RandomPoint advances it, so a script holds its own stream and no state is shared.</summary>
        public struct Generator
        {
            public ulong Key0, Key1, Entity, Index, Block;
            public uint Position;

            /// <summary>The stream core::Rng::stream(seed, subsystemHash, entity, index) starts.</summary>
            public static Generator Stream(ulong seed, ulong subsystemHash, ulong entity = 0, ulong index = 0) => new() { Key0 = seed, Key1 = subsystemHash, Entity = entity, Index = index };
        }

        /// <summary>The nearest polygon within the query's box; false when there is none or the world has no mesh for the profile.</summary>
        public static bool Sample(World world, Vec3 position, in NavQuery query, out Point point)
        {
            point = default;
            if (!Engine.Attached) return false;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            float* o = stackalloc float[3];
            ulong polygon = 0;
            int found = Engine.Api->nav_sample(world.Checked, p, query.profile, e, query.areas, query.max_nodes, o, &polygon);
            point = new Point(new Vec3(o[0], o[1], o[2]), polygon);
            return found != 0;
        }

        /// <summary>A path of corners from one point to another into the caller's span; NoMesh when the start has no polygon within the box or the world has no mesh. A goal without a polygon gives Complete with Partial: the path ends nearest to it. With an empty span it only answers whether a walk leads there: Complete and not Partial, for the ground nearest to the point (chapter 47 shows the check that the point itself lies on it).</summary>
        public static PathResult FindPath(World world, Vec3 from, Vec3 to, in NavQuery query, Span<Vec3> corners)
        {
            if (!Engine.Attached) return new PathResult(NavStatus.NoMesh, false, false, 0, 0);
            float* a = stackalloc float[3] { from.x, from.y, from.z };
            float* b = stackalloc float[3] { to.x, to.y, to.z };
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            uint* r = stackalloc uint[4];
            uint status;
            fixed (Vec3* c = corners)
                status = Engine.Api->nav_find_path(world.Checked, a, b, query.profile, e, query.areas, query.max_nodes, (float*)c, (uint)corners.Length, r);
            return new PathResult((NavStatus)status, r[0] != 0, r[1] != 0, (int)r[2], (int)r[3]);
        }

        /// <summary>Walks the mesh's surface along the segment from the polygon under <paramref name="from"/>; false without a polygon there.</summary>
        public static bool Raycast(World world, Vec3 from, Vec3 to, in NavQuery query, out RayResult ray)
        {
            ray = default;
            if (!Engine.Attached) return false;
            float* a = stackalloc float[3] { from.x, from.y, from.z };
            float* b = stackalloc float[3] { to.x, to.y, to.z };
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            float* o = stackalloc float[8];
            ulong polygon = 0;
            int walked = Engine.Api->nav_raycast(world.Checked, a, b, query.profile, e, query.areas, query.max_nodes, o, &polygon);
            ray = new RayResult(o[0] != 0, o[1], new Vec3(o[2], o[3], o[4]), new Vec3(o[5], o[6], o[7]), polygon);
            return walked != 0;
        }

        /// <summary>An area-weighted point over the resident polygons, drawn from the caller's generator, which it advances. It draws from all ground there is, also from ground nobody can walk to, such as the inside of a rock that reaches into a hill: for spawning and roaming take RandomReachablePoint.</summary>
        public static bool RandomPoint(World world, in NavQuery query, ref Generator generator, out Point point)
        {
            point = default;
            if (!Engine.Attached) return false;
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            ulong* g = stackalloc ulong[6] { generator.Key0, generator.Key1, generator.Entity, generator.Index, generator.Block, generator.Position };
            float* o = stackalloc float[3];
            ulong polygon = 0;
            int found = Engine.Api->nav_random_point(world.Checked, query.profile, e, query.areas, query.max_nodes, g, o, &polygon);
            generator = new Generator { Key0 = g[0], Key1 = g[1], Entity = g[2], Index = g[3], Block = g[4], Position = (uint)g[5] };
            point = new Point(new Vec3(o[0], o[1], o[2]), polygon);
            return found != 0;
        }

        /// <summary>An area-weighted point within <paramref name="radius"/> metres (measured level) of <paramref name="from"/>, on ground a walk from there reaches without leaving that circle: a spread of spawns, the next goal of a roaming creature. Drawn from the caller's generator, which it advances. False when no ground is in reach.</summary>
        public static bool RandomReachablePoint(World world, Vec3 from, float radius, in NavQuery query, ref Generator generator, out Point point)
        {
            point = default;
            if (!Engine.Attached) return false;
            float* a = stackalloc float[3] { from.x, from.y, from.z };
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            ulong* g = stackalloc ulong[6] { generator.Key0, generator.Key1, generator.Entity, generator.Index, generator.Block, generator.Position };
            float* o = stackalloc float[3];
            ulong polygon = 0;
            int found = Engine.Api->nav_random_reachable_point(world.Checked, a, radius, query.profile, e, query.areas, query.max_nodes, g, o, &polygon);
            generator = new Generator { Key0 = g[0], Key1 = g[1], Entity = g[2], Index = g[3], Block = g[4], Position = (uint)g[5] };
            point = new Point(new Vec3(o[0], o[1], o[2]), polygon);
            return found != 0;
        }

        /// <summary>Makes the entity's NavPath row a pending request, replacing a pending one; nav.requests answers it at the end of a tick (earlier request ticks first, then by StableId) and TryTakePath reads it from the next. <paramref name="tick"/> left at its default is the step nav.requests serves next, so a script's requests queue fairly behind earlier ones. False for an entity that is not alive.</summary>
        public static bool RequestPath(World world, Entity entity, Vec3 from, Vec3 to, in NavQuery query, ulong tick = ulong.MaxValue)
        {
            if (!Engine.Attached) return false;
            float* a = stackalloc float[3] { from.x, from.y, from.z };
            float* b = stackalloc float[3] { to.x, to.y, to.z };
            float* e = stackalloc float[3] { query.extents.x, query.extents.y, query.extents.z };
            return Engine.Api->nav_request_path(world.Checked, entity.Id, a, b, query.profile, e, query.areas, query.max_nodes, tick) != 0;
        }

        /// <summary>Copies a served NavPath row's corners into the caller's span; false while the request is Pending or the entity has no NavPath. Truncated when the row holds more corners than the span. C# reads served requests by polling this; the NavPathReady records of nav.requests are the C++ side's path_events.</summary>
        public static bool TryTakePath(World world, Entity entity, Span<Vec3> corners, out PathResult result)
        {
            result = new PathResult(NavStatus.NoMesh, false, false, 0, 0);
            if (!Engine.Attached) return false;
            uint* r = stackalloc uint[5];
            int taken;
            fixed (Vec3* c = corners)
                taken = Engine.Api->nav_take_path(world.Checked, entity.Id, (float*)c, (uint)corners.Length, r);
            result = new PathResult((NavStatus)r[0], r[1] != 0, r[2] != 0, (int)r[3], (int)r[4]);
            return taken != 0;
        }

        /// <summary>Gives the entity a destination: nav.follow asks its NavPath row for a path and nav.move walks it there. Adds NavAgent and NavPath when it has none (not from a chunk call). False for an entity that is not alive.</summary>
        public static bool SetDestination(World world, Entity entity, Vec3 point)
        {
            if (!Engine.Attached) return false;
            float* p = stackalloc float[3] { point.x, point.y, point.z };
            return Engine.Api->nav_set_destination(world.Checked, entity.Id, p) != 0;
        }

        /// <summary>Puts the agent on the nearest polygon within its profile's snap box of the point at once, forgets its corridor and keeps its destination. False without such a polygon or without NavAgent.</summary>
        public static bool Warp(World world, Entity entity, Vec3 point)
        {
            if (!Engine.Attached) return false;
            float* p = stackalloc float[3] { point.x, point.y, point.z };
            return Engine.Api->nav_warp(world.Checked, entity.Id, p) != 0;
        }

        /// <summary>Bakes the world's static colliders (no trigger, no moving body), NavModifier and NavModifierVolume rows and Water surfaces at its NavSettings into run-time tiles that replace its meshes; a snapshot holds them. False with an Error naming the reason: a world whose tiles ride a residency, nothing to bake, settings that do not validate.</summary>
        public static bool Bake(World world)
        {
            if (!Engine.Attached) return false;
            return Engine.Api->nav_bake(world.Checked) != 0;
        }

        /// <summary>Clears the agent's destination and corridor and stops it where it stands. False without NavAgent.</summary>
        public static bool Stop(World world, Entity entity)
        {
            if (!Engine.Attached) return false;
            return Engine.Api->nav_stop(world.Checked, entity.Id) != 0;
        }

        /// <summary>The link an agent is on: the NavLink entity (default for a door link), its kind and traversal, where the agent entered and where it leaves it, and whether CompleteLink ended a Script traversal.</summary>
        public readonly record struct LinkState(Entity Link, NavLinkKind Kind, NavLinkTraverse Traverse, Vec3 Start, Vec3 End, bool Done);

        /// <summary>The link the agent is on (its NavAgent state is OnLink); false when it is on none. A game polls this to carry an agent over a Script link and then calls CompleteLink.</summary>
        public static bool TryGetLink(World world, Entity entity, out LinkState link)
        {
            link = default;
            if (!Engine.Attached) return false;
            float* o = stackalloc float[6];
            uint* info = stackalloc uint[3];
            ulong id = 0;
            int on = Engine.Api->nav_link_state(world.Checked, entity.Id, o, &id, info);
            link = new LinkState(new Entity(id), (NavLinkKind)info[0], (NavLinkTraverse)info[1], new Vec3(o[0], o[1], o[2]), new Vec3(o[3], o[4], o[5]), info[2] != 0);
            return on != 0;
        }

        /// <summary>Ends the Script traversal of the agent's link: nav.move lands it at the link's end in the next step and records NavLinkLeft. False when the agent is not on a Script link.</summary>
        public static bool CompleteLink(World world, Entity entity)
        {
            if (!Engine.Attached) return false;
            return Engine.Api->nav_complete_link(world.Checked, entity.Id) != 0;
        }
    }
}
