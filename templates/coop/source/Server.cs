using System;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace __NAME__
{
    // Server: spawns the props and the round, seats every admitted body at its spawn point, keeps names and ready marks, starts the round.
    public sealed class ServerPlayers : ISystem
    {
        World world;
        Query bodies, props, spots, spawns;
        Entity round;
        readonly int[] taken = new int[Coop.Seats];

        public void Declare(SystemBuilder b) => b.Name("__NAME__.server.players").Doc("seats, names and readies the players and starts the round").Group(SystemGroup.Simulation);

        public void OnCreate(World w)
        {
            world = w;
            bodies = w.Query<CoopPlayer, NetOwner, Transform>();
            props = w.Query<Prop, Transform>();
            spots = w.Query<PropSpot, Transform>();
            spawns = w.Query<SpawnPoint, Transform>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (round.IsNull) Open();
            using var found = bodies.CollectEntities(Allocator.Temp);
            var list = found.AsSpan();
            int seated = 0;
            foreach (var e in list)
            {
                int seat = world.Read<CoopPlayer>(e).seat;
                if (seat > 0 && seated < taken.Length) taken[seated++] = seat;
            }
            foreach (var e in list)
            {
                ref var player = ref world.Get<CoopPlayer>(e);
                if (player.seat == 0 && (player.seat = Coop.FreeSeat(taken.AsSpan(0, seated))) > 0)
                {
                    if (seated < taken.Length) taken[seated++] = player.seat;
                    Place(e, player.seat);
                }
                else if (world.Read<Transform>(e).position.y < Coop.FallLimit) Place(e, player.seat);
            }
            Events(list);
            ref var r = ref world.Get<Round>(round);
            if (!Present(list, r.owner)) r.owner = FirstSeat(list);
            if (Coop.StartAtOnce && list.Length > 0) r.started = true;
            if (list.Length == 0) r.started = false;
            Respawn();
        }

        void Open()
        {
            round = NetGhosts.Spawn(world, Coop.RoundGhost);
            using var found = spots.CollectEntities(Allocator.Temp);
            foreach (var spot in found.AsSpan())
            {
                var at = world.Read<Transform>(spot);
                int kind = world.Read<PropSpot>(spot).kind;
                var prop = NetGhosts.Spawn(world, kind == 0 ? Coop.CrateGhost : Coop.BallGhost);
                world.Set(prop, at);
                world.Get<Prop>(prop).home = at.position;
                world.Destroy(spot);
            }
        }

        void Place(Entity body, int seat)
        {
            using var found = spawns.CollectEntities(Allocator.Temp);
            foreach (var spawn in found.AsSpan())
            {
                if (world.Read<SpawnPoint>(spawn).seat != seat) continue;
                var at = world.Read<Transform>(spawn);
                ref var t = ref world.Get<Transform>(body);
                t.position = at.position;
                t.rotation = at.rotation;
                ref var motor = ref world.Get<CharacterMotor>(body);
                motor.yaw = Coop.YawOf(at.rotation);
                motor.planar_velocity = Vec3.Zero;
                motor.vertical_velocity = 0f;
                // off its ground: a point beside it would count as the ground's own movement
                motor.ground = default;
                motor.ground_local = Vec3.Zero;
                motor.carrier = default;
                motor.carried_velocity = Vec3.Zero;
                motor.grounded = false;
                return;
            }
        }

        void Events(ReadOnlySpan<Entity> list)
        {
            ref var r = ref world.Get<Round>(round);
            for (int i = 0; i < NetEvents.ReceivedCount(world); ++i)
            {
                if (NetEvents.Received<Hello>(world, i, out var hello, out var from) && Body(from, out var a))
                    world.Get<CoopPlayer>(a).name = Name(from, hello.name.ToString(), world.Read<CoopPlayer>(a).seat);
                else if (NetEvents.Received<ReadyChange>(world, i, out var ready, out from) && Body(from, out var b) && !r.started)
                    world.Get<CoopPlayer>(b).ready = ready.ready;
                else if (NetEvents.Received<RoundOrder>(world, i, out var order, out from) && Body(from, out var c) && world.Read<NetOwner>(c).connection == r.owner)
                {
                    if (order.action == Coop.StartRound && !r.started && AllReady(list)) r.started = true;
                    else if (order.action == Coop.BackToLobby && r.started && !Coop.StartAtOnce) Lobby(list, ref r);
                }
            }
        }

        // The name a relay member has on its platform, else the one the client sent, cleaned.
        string Name(Entity connection, string sent, int seat)
        {
            ulong id = world.TryGet<NetConnection>(connection, out var c) ? c.client_id : 0;
            if (id != 0 && Coop.MemberName != null && NetRelay.Route(world, id) != NetRoute.Closed && Coop.MemberName(id) is { Length: > 0 } member) sent = member;
            return Coop.CleanName(sent, seat);
        }

        // Back to the lobby: the round stops, everyone stays connected and readies again.
        void Lobby(ReadOnlySpan<Entity> list, ref Round r)
        {
            r.started = false;
            foreach (var e in list) world.Get<CoopPlayer>(e).ready = false;
        }

        bool Body(Entity connection, out Entity body)
        {
            body = world.TryGet<NetCommandTarget>(connection, out var target) ? target.target : Entity.Null;
            return !body.IsNull && world.Exists(body) && world.Has<CoopPlayer>(body);
        }

        bool AllReady(ReadOnlySpan<Entity> list)
        {
            foreach (var e in list)
                if (!world.Read<CoopPlayer>(e).ready) return false;
            return list.Length > 0;
        }

        bool Present(ReadOnlySpan<Entity> list, int connection)
        {
            foreach (var e in list)
                if (world.Read<NetOwner>(e).connection == connection) return connection != 0;
            return false;
        }

        int FirstSeat(ReadOnlySpan<Entity> list)
        {
            int best = 0, seat = int.MaxValue;
            foreach (var e in list)
            {
                var p = world.Read<CoopPlayer>(e);
                if (p.seat > 0 && p.seat < seat) { seat = p.seat; best = world.Read<NetOwner>(e).connection; }
            }
            return best;
        }

        void Respawn()
        {
            using var found = props.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                ref var t = ref world.Get<Transform>(e);
                if (t.position.y >= Coop.FallLimit) continue;
                t.position = world.Read<Prop>(e).home;
                t.rotation = Quat.Identity;
                ref var b = ref world.Get<RigidBody>(e);
                b.linear_velocity = Vec3.Zero;
                b.angular_velocity = Vec3.Zero;
            }
        }

        public void OnDestroy()
        {
            bodies.Dispose();
            props.Dispose();
            spots.Dispose();
            spawns.Dispose();
        }
    }

    // Server: a press of grab picks up the nearest free prop or drops the held one, a press of throw throws it, the hands carry it.
    public sealed class ServerHands : ISystem
    {
        World world;
        Query bodies, props;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.server.hands").Doc("picks up, carries, drops and throws props").Group(SystemGroup.Simulation).Order(10);

        public void OnCreate(World w)
        {
            world = w;
            bodies = w.Query<CoopPlayer, Hands, Transform>();
            props = w.Query<Prop, Transform, RigidBody>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            using var found = bodies.CollectEntities(Allocator.Temp);
            Orphans(found.AsSpan());
            foreach (var e in found.AsSpan())
            {
                var hands = world.Read<Hands>(e);
                var at = world.Read<Transform>(e);
                ref var player = ref world.Get<CoopPlayer>(e);
                player.radio = hands.radio;
                Entity held = player.held;
                if (!held.IsNull && !world.Exists(held)) held = Entity.Null;
                float yaw = Coop.YawOf(at.rotation);
                int connection = world.TryGet<NetOwner>(e, out var owner) ? owner.connection : 0;
                if (hands.grab.IsSet)
                {
                    if (!held.IsNull) Release(ref held, Vec3.Zero);
                    else held = Nearest(at.position + Vec3.Up, connection);
                }
                if (hands.toss.IsSet && !held.IsNull) Release(ref held, Coop.ThrowVelocity(yaw));
                if (!held.IsNull)
                {
                    var prop = world.Read<Transform>(held).position;
                    var target = Coop.PullTo(prop, at.position, yaw, Coop.Stance(world, e));
                    if (Vec3.Distance(prop, target) > 3f) Release(ref held, Vec3.Zero);
                    else
                    {
                        Vec3 carrier = world.TryGet<CharacterMotor>(e, out var motor) ? motor.planar_velocity : Vec3.Zero;
                        ref var body = ref world.Get<RigidBody>(held);
                        body.gravity_scale = 0f;
                        body.linear_velocity = Coop.Carry(prop, target, carrier);
                        body.angular_velocity = body.angular_velocity * 0.8f;
                    }
                }
                world.Get<CoopPlayer>(e).held = held;
            }
        }

        // A prop whose carrier left (it disconnected, timed out or pressed Leave, and its body went) falls and is free again.
        void Orphans(ReadOnlySpan<Entity> list)
        {
            using var found = props.CollectEntities(Allocator.Temp);
            foreach (var prop in found.AsSpan())
            {
                if (world.Read<Prop>(prop).holder == 0 || HeldBy(list, prop)) continue;
                Entity held = prop;
                Release(ref held, Vec3.Zero);
            }
        }

        bool HeldBy(ReadOnlySpan<Entity> list, Entity prop)
        {
            foreach (var e in list)
                if ((Entity)world.Read<CoopPlayer>(e).held == prop) return true;
            return false;
        }

        Entity Nearest(Vec3 chest, int connection)
        {
            Entity best = Entity.Null;
            float distance = Coop.GrabRange;
            using var found = props.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                if (world.Read<Prop>(e).holder != 0) continue;
                float d = Vec3.Distance(world.Read<Transform>(e).position, chest);
                if (d <= distance) { distance = d; best = e; }
            }
            if (!best.IsNull) world.Get<Prop>(best).holder = connection == 0 ? -1 : connection;
            return best;
        }

        void Release(ref Entity held, Vec3 velocity)
        {
            ref var body = ref world.Get<RigidBody>(held);
            body.gravity_scale = 1f;
            if (velocity != Vec3.Zero) body.linear_velocity = velocity;
            world.Get<Prop>(held).holder = 0;
            held = Entity.Null;
        }

        public void OnDestroy()
        {
            bodies.Dispose();
            props.Dispose();
        }
    }
}
