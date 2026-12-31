// A creature from its spawn to its attack range (manual 47, the section of that name, whose C# is this file): the spawn spread, the
// decisions ten times a second and the motor that moves the body. engine/navigation/tests/test_creatures.cpp runs it on a streamed world.
using System;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace Creatures
{
    [SchemaEnum("CreatureMode")]
    public enum CreatureMode : byte { Roam, Chase, Attack, Home, Flee }

    // Where creatures come from: an entity with a Transform and what each of its creatures is like.
    [Component("CreatureSpawner")]
    public partial struct CreatureSpawner
    {
        public int Count;
        public float Spread;       // metres about the spawner they appear in
        public float Speed;        // metres per second
        public float AttackRange;  // metres
        public float Sight;        // metres
        public float Leash;        // metres from its spawn point a creature follows its prey
        public float RoamRadius;   // metres about its spawn point it walks in without prey; 0: it stands
        public bool Done;
    }

    [Component("Creature")]
    public partial struct Creature
    {
        public CreatureMode Mode;
        public Vec3 Home;
        public EntityRef Prey;
        public float AttackRange, Sight, Leash, RoamRadius;
        public float Wait;   // seconds until its next roam
        public float Fall;   // metres per second downwards
        public uint Roams;   // the number of its next random goal
        public uint Swings;  // decisions it attacked in
        public bool Afraid;  // it flees from its prey
    }

    // What creatures hunt: a player's body.
    [Component("CreaturePrey")]
    public partial struct CreaturePrey
    {
        public bool Hidden;
    }

    // Spawns a spawner's creatures once the ground under it is loaded.
    public sealed class CreatureSpawning : ISystem
    {
        private const ulong Stream = 0x6372656174757265;
        private Query _spawners;

        public void Declare(SystemBuilder b) => b.Name("Creatures.Spawning").Order(-3);
        public void OnCreate(World world) => _spawners = world.Query<CreatureSpawner, Transform>();
        public void OnDestroy() => _spawners.Dispose();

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
    }

    // Decides ten times a second where each creature goes. Navigation does the rest each tick.
    public sealed class CreatureBrain : ISystem
    {
        private const ulong Stream = 0x726f616d;
        private const float Pause = 2;
        private Query _creatures, _prey;

        public void Declare(SystemBuilder b) => b.Name("Creatures.Brain").Order(-2).Hz(10);

        public void OnCreate(World world)
        {
            _creatures = world.Query<Creature, NavAgent, Transform>();
            _prey = world.Query<CreaturePrey, Transform>();
        }

        public void OnDestroy()
        {
            _creatures.Dispose();
            _prey.Dispose();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            World world = ctx.World;
            foreach (var row in _creatures.Rows<Creature, NavAgent, Transform>())
            {
                ref Creature c = ref row.Item1;
                ref NavAgent agent = ref row.Item2;
                Vec3 at = row.Item3.position;
                bool hunts = FindPrey(at, ref c, out Vec3 prey);
                switch (c.Mode)
                {
                    case CreatureMode.Roam:
                        if (hunts) c.Mode = c.Afraid ? CreatureMode.Flee : CreatureMode.Chase;
                        else Roam(world, row.Entity, ref c, ref agent, ctx.DeltaTime);
                        break;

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

                    case CreatureMode.Home:
                        if (agent.state == NavAgentState.Arrived && !agent.partial)
                        {
                            c.Mode = CreatureMode.Roam;
                            Nav.Stop(world, row.Entity);
                        }
                        // no way back (it was pushed off, a door closed): put it there
                        else if (agent.state is NavAgentState.NoPath or NavAgentState.OffMesh) Nav.Warp(world, row.Entity, c.Home);
                        break;

                    case CreatureMode.Flee:
                        if (!hunts) GoHome(world, row.Entity, ref c, ref agent);
                        else if (agent.state != NavAgentState.Moving && AwayFrom(world, at, prey, 12, out Vec3 refuge))
                        {
                            agent.stopping_distance = 0;
                            Nav.SetDestination(world, row.Entity, refuge);
                        }
                        break;
                }
            }
        }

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

        private static void GoHome(World world, Entity e, ref Creature c, ref NavAgent agent)
        {
            c.Mode = CreatureMode.Home;
            agent.hold = false;
            agent.stopping_distance = 0.5f;
            Nav.SetDestination(world, e, c.Home);
        }

        // the nearest prey in sight
        private bool FindPrey(Vec3 at, ref Creature c, out Vec3 position)
        {
            position = default;
            float best = c.Sight;
            Entity found = default;
            foreach (var row in _prey.Rows<CreaturePrey, Transform>())
            {
                float d = Vec3.Distance(at, row.Item2.position);
                if (row.Item1.Hidden || d > best) continue;
                best = d;
                found = row.Entity;
                position = row.Item2.position;
            }
            c.Prey = found;
            return found != default(Entity);
        }

        private static float Level(Vec3 a, Vec3 b) => new Vec3(b.x - a.x, 0, b.z - a.z).Length;

        // line of sight between two heads against the world's static colliders
        private static bool Sees(World world, Vec3 from, Vec3 to)
        {
            Vec3 eye = new(0, 1.6f, 0), way = to - from;
            float length = way.Length;
            return length < 0.01f || !Physics.RaycastAny(world, from + eye, way / length, length, 0xFFFF, Physics.QueryFlags.Statics);
        }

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
    }

    public enum Reach { No, Yes, Unknown }

    public static class CreatureGround
    {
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

        private static bool Crowded(ReadOnlySpan<Vec3> taken, Vec3 at, float apart)
        {
            foreach (Vec3 t in taken)
                if ((t.x - at.x) * (t.x - at.x) + (t.z - at.z) * (t.z - at.z) < apart * apart) return true;
            return false;
        }

        // a corner's y is its z in the world
        private static bool Inside(ReadOnlySpan<Vec2> corners, Vec2 at)
        {
            bool inside = false;
            for (int i = 0, j = corners.Length - 1; i < corners.Length; j = i++)
                if (corners[i].y > at.y != corners[j].y > at.y && at.x < (corners[j].x - corners[i].x) * (at.y - corners[i].y) / (corners[j].y - corners[i].y) + corners[i].x) inside = !inside;
            return inside;
        }
    }

    // Moves every body each tick by the velocity navigation wants, keeps it on the ground and turns it.
    public sealed class CreatureMotor : ISystem
    {
        private const float Step = 0.9f;      // the profile's climb
        private const float Gravity = 9.81f;
        private Query _bodies;

        public void Declare(SystemBuilder b) => b.Name("Creatures.Motor").Order(-1);
        public void OnCreate(World world) => _bodies = world.Query<Transform, NavAgent, Creature>();
        public void OnDestroy() => _bodies.Dispose();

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
    }
}
