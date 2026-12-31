using System;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string NavBits(float value) => BitConverter.SingleToInt32Bits(value).ToString("x8", CultureInfo.InvariantCulture);
        private static string NavVec(Vec3 v) => NavBits(v.x) + " " + NavBits(v.y) + " " + NavBits(v.z);
        private static string NavPathText(Jage.Nav.PathResult p, ReadOnlySpan<Vec3> corners)
        {
            var text = string.Create(CultureInfo.InvariantCulture, $"{(int)p.Status} {(p.Partial ? 1 : 0)} {(p.Truncated ? 1 : 0)} {p.Corners} {p.Polygons}");
            for (int i = 0; i < p.Corners; i++) text += " " + NavVec(corners[i]);
            return text;
        }

        // navigation through the surface on the wall scene the host loaded: the C++ test makes the same calls through navigation.hpp
        [UnmanagedCallersOnly]
        public static int Nav(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            ReadOnlySpan<uint> costs = [1, 9, 1, 1, 1, 1, 1, 1];
            Span<uint> route = stackalloc uint[8];
            Span<ulong> distances = stackalloc ulong[8];
            bool ok = Jage.Nav.BuildFlow(Jage.Nav.GraphKind.Grid, 4, costs, [], 3, route, distances);
            r.Put("flow", $"{ok} {route[0]} {distances[0]} {route[3]} {distances[3]}");
            int count = Jage.Nav.GraphPath(Jage.Nav.GraphKind.Hex, 4, costs, [], 4, 1, route);
            r.Put("hex", $"{count} {route[0]} {route[1]}");
            count = Jage.Nav.GraphPath(Jage.Nav.GraphKind.Point, 0, [1,1,1], [0,2,9,0,1,3,1,2,1], 0, 2, route[..2]);
            r.Put("points", $"{count} {route[0]} {route[1]}");
            r.Put("invalid", Jage.Nav.BuildFlow(Jage.Nav.GraphKind.Grid, 4, costs, [], 3, route[..2], distances).ToString());
            var query = new NavQuery();
            r.Put("sample", Jage.Nav.Sample(w, new Vec3(20, 0.5f, 20), query, out var s) + " " + NavVec(s.Position) + " " + s.Polygon.ToString("x16", CultureInfo.InvariantCulture));
            Span<Vec3> corners = stackalloc Vec3[64];
            var path = Jage.Nav.FindPath(w, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, corners);
            r.Put("path", NavPathText(path, corners));
            Span<Vec3> two = stackalloc Vec3[2];
            r.Put("short", NavPathText(Jage.Nav.FindPath(w, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, two), two));
            r.Put("ray", Jage.Nav.Raycast(w, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, out var ray) + " " + ray.Hit + " " + NavBits(ray.T) + " " + NavVec(ray.Position) + " " + NavVec(ray.Normal) + " "
                         + ray.Polygon.ToString("x16", CultureInfo.InvariantCulture));
            var generator = Jage.Nav.Generator.Stream(7, 0x1234);
            string points = "";
            for (int i = 0; i < 4; i++)
                points += (Jage.Nav.RandomPoint(w, query, ref generator, out var p) ? "1 " : "0 ") + NavVec(p.Position) + " " + p.Polygon.ToString("x16", CultureInfo.InvariantCulture) + " ";
            r.Put("random", points + generator.Block + " " + generator.Position);
            string around = "";
            for (int i = 0; i < 4; i++)
                around += (Jage.Nav.RandomReachablePoint(w, new Vec3(44, 0, 8), 40, query, ref generator, out var p) ? "1 " : "0 ") + NavVec(p.Position) + " " + p.Polygon.ToString("x16", CultureInfo.InvariantCulture) + " ";
            r.Put("around", around + generator.Block + " " + generator.Position);
            r.Put("reachable", NavPathText(Jage.Nav.FindPath(w, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, default), default) + " " + NavPathText(Jage.Nav.FindPath(w, new Vec3(8, 0, 8), new Vec3(48, 3, 12), query, default), default));
            var wide = new NavQuery { profile = 5 };
            r.Put("nomesh", (int)Jage.Nav.FindPath(w, new Vec3(8, 0, 8), new Vec3(88, 0, 8), wide, corners).Status);
            var agent = w.Create();
            r.Put("request", Jage.Nav.RequestPath(w, agent, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, 3));
            r.Put("pending", Jage.Nav.TryTakePath(w, agent, corners, out var pending) + " " + pending.Status);
            r.Put("entity", agent.Id);
            var gone = w.Create();
            w.Destroy(gone);
            r.Put("dead", Jage.Nav.RequestPath(w, gone, new Vec3(8, 0, 8), new Vec3(88, 0, 8), query, 3));
        });

        // chapter 47's CanReach on the steps scene: the 0.9 m step, the 1.0 m step, a spot on the 50 degree ramp over the floor, the far corner with two nodes
        [UnmanagedCallersOnly]
        public static int NavReach(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Vec3 from = new(4, 0, 8), ramp = new(42.5f, 2.98f, 56);
            r.Put("step", Creatures.CreatureGround.CanReach(r.World, from, new Vec3(24, 0.9f, 8)));
            r.Put("high", Creatures.CreatureGround.CanReach(r.World, from, new Vec3(24, 1, 24)));
            r.Put("ramp", Creatures.CreatureGround.CanReach(r.World, from, ramp));
            var snapped = Jage.Nav.FindPath(r.World, from, ramp, default, default);
            r.Put("snapped", snapped.Status + " " + snapped.Partial);
            r.Put("nodes", Creatures.CreatureGround.CanReach(r.World, from, new Vec3(90, 0, 60), 2));
        });

        // Creatures placed in areas (chapter 47, "Spawning in an area"): the first argument is the middle, the second the greatest height of a
        // place over or under the mesh, the third whether they are spawned; then a line an area: a name, "area" or "points", the count,
        // speed, attack range, sight, leash, roam radius and the corners x,y,z. Answers the tries of each body, 0 without a place.
        [UnmanagedCallersOnly]
        public static int NavAreas(byte* utf8, int length) => Call(utf8, length, r =>
        {
            static float F(string s) => float.Parse(s, CultureInfo.InvariantCulture);
            static Vec3 V(string s) { string[] p = s.Split(','); return new Vec3(F(p[0]), F(p[1]), F(p[2])); }
            Vec3 middle = V(r.Args[0]);
            float above = F(r.Args[1]);
            bool spawn = r.Args[2] == "1";
            var taken = new System.Collections.Generic.List<Vec3>();
            var random = new Rng(34);
            foreach (string line in r.Args[3].Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                string[] f = line.Split(' ');
                var what = new Creatures.CreatureSpawner { Speed = F(f[3]), AttackRange = F(f[4]), Sight = F(f[5]), Leash = F(f[6]), RoamRadius = F(f[7]) };
                Vec3[] points = Array.ConvertAll(f[8..], V);
                Vec2[] corners = Array.ConvertAll(points, p => new Vec2(p.x, p.z));
                string text = "", places = "";
                for (int i = 0; i < int.Parse(f[2], CultureInfo.InvariantCulture); i++)
                {
                    Vec3 place;
                    int tries = 1;
                    if (f[1] == "area") tries = Creatures.CreatureGround.PlaceInArea(r.World, corners, middle, taken.ToArray(), 0.8f, ref random, out place, 64, above);
                    else
                    {
                        // authored points have their floor: the ground nearest to each
                        place = Creatures.CreatureSpawning.OnGround(r.World, points[i % points.Length], 8);
                        if (Creatures.CreatureGround.CanReach(r.World, middle, place, 65535, above) != Creatures.Reach.Yes) tries = 0;
                    }
                    text += tries.ToString(CultureInfo.InvariantCulture) + " ";
                    if (tries == 0) continue;
                    taken.Add(place);
                    places += string.Create(CultureInfo.InvariantCulture, $"{place.x},{place.y},{place.z} ");
                    if (spawn) Creatures.CreatureSpawning.Spawn(r.World, place, what);
                }
                r.Put("tries " + f[0], text);
                r.Put("places " + f[0], places);
            }
        });

        // the request of Nav after a step: its corners in full and into a short span
        [UnmanagedCallersOnly]
        public static int NavTake(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Span<Vec3> corners = stackalloc Vec3[64];
            Span<Vec3> two = stackalloc Vec3[2];
            using var rows = r.World.Query<Jage.Components.NavPath>();
            foreach (var chunk in rows.Chunks)
            {
                if (chunk.Count == 0) continue;
                Entity e = chunk.Entities[0];
                r.Put("taken", Jage.Nav.TryTakePath(r.World, e, corners, out var full) + " " + NavPathText(full, corners));
                r.Put("short", Jage.Nav.TryTakePath(r.World, e, two, out var cut) + " " + NavPathText(cut, two));
                return;
            }
            r.Put("taken", "none");
        });

        // agents on the wall scene: a destination, a warp, refusals on an entity without NavAgent
        [UnmanagedCallersOnly]
        public static int NavAgentCalls(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = new Vec3(8, 0, 8), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) };
            r.Put("destination", Jage.Nav.SetDestination(w, e, new Vec3(88, 0, 8)));
            r.Put("warp", Jage.Nav.Warp(w, e, new Vec3(10, 0.5f, 10)) + " " + NavVec(w.Get<Transform>(e).position));
            var bare = w.Create();
            r.Put("bare", Jage.Nav.Stop(w, bare) + " " + Jage.Nav.Warp(w, bare, new Vec3(10, 0, 10)));
            r.Put("agent", e.Id);
            r.Put("bake", Jage.Nav.Bake(w));
        });

        // the agent on its Script link after the host stepped: the link it is on, its completion, refusals on an entity without NavAgent
        [UnmanagedCallersOnly]
        public static int NavLinkCalls(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var rows = r.World.Query<Jage.Components.NavAgent>();
            foreach (var chunk in rows.Chunks)
            {
                if (chunk.Count == 0) continue;
                Entity e = chunk.Entities[0];
                bool on = Jage.Nav.TryGetLink(r.World, e, out var l);
                r.Put("link", on + " " + l.Link.Id + " " + (int)l.Kind + " " + (int)l.Traverse + " " + NavVec(l.Start) + " " + NavVec(l.End) + " " + l.Done);
                r.Put("complete", Jage.Nav.CompleteLink(r.World, e));
                Jage.Nav.TryGetLink(r.World, e, out var after);
                r.Put("done", after.Done);
                var bare = r.World.Create();
                r.Put("bare", Jage.Nav.TryGetLink(r.World, bare, out _) + " " + Jage.Nav.CompleteLink(r.World, bare));
                return;
            }
            r.Put("link", "none");
        });

        // stops the agent of NavAgentCalls after the host stepped
        [UnmanagedCallersOnly]
        public static int NavStop(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var rows = r.World.Query<Jage.Components.NavAgent>();
            foreach (var chunk in rows.Chunks)
            {
                if (chunk.Count == 0) continue;
                r.Put("stop", Jage.Nav.Stop(r.World, chunk.Entities[0]));
                return;
            }
            r.Put("stop", "none");
        });
    }
}
