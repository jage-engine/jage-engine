using System;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace __NAME__
{
    // The rules on their own, so a test calls them without a world, and the installer every networked world runs.
    public static class Coop
    {
        public const int Seats = 4;
        public const uint TickRate = 60;
        // your Steam app id; 480 is Valve's development app
        public const uint SteamApp = 480;
        public const float GrabRange = 1.8f;
        // the crate's centre before the figure's stretched arms: 0.55 m to its near face, outside the 0.28 m capsule; the shoulders are 1.16 m up
        public const float HoldAhead = 0.8f, HoldHeight = 1.1f;
        // crouched it bends forwards: it holds the crate at this share of the height and 0.95 m ahead, clear of its head; and where its voice sits
        public const float CrouchScale = 0.76f, CrouchAhead = 0.95f, HeadHeight = 1.4f;
        public const float ThrowSpeed = 8f, ThrowLift = 3f;
        public const float FallLimit = -20f;
        public const int NameLength = 24;
        public const string PlayerGhost = "coop.player", CrateGhost = "coop.crate", BallGhost = "coop.ball", RoundGhost = "coop.round";
        // RoundOrder.action
        public const byte StartRound = 1, BackToLobby = 2;

        // A Steam lobby decides who plays before its server exists, so that server starts the round at once.
        public static bool StartAtOnce;
        // The name the platform gives a relay member by its id (Steam's), which the server takes over the name a client sends.
        public static Func<ulong, string>? MemberName;

        public static Vec3 Facing(float yawDegrees)
        {
            float r = Maths.Radians(yawDegrees);
            return new Vec3(MathF.Sin(r), 0f, MathF.Cos(r));
        }

        public static float YawOf(Quat rotation)
        {
            Vec3 f = rotation * Vec3.Forward;
            return Maths.Degrees(MathF.Atan2(f.x, f.z));
        }

        public static Vec3 HoldPoint(Vec3 feet, float yawDegrees, float stance = 1f) => feet + Facing(yawDegrees) * Ahead(stance) + Vec3.Up * (HoldHeight * stance);

        public static float Ahead(float stance) => Maths.Lerp(CrouchAhead, HoldAhead, (stance - CrouchScale) / (1f - CrouchScale));

        // Where the hands pull a held prop: the hold point, or on a turn a point at most 45 degrees further round the carrier, so far out that the way there never comes nearer to him.
        public static Vec3 PullTo(Vec3 prop, Vec3 feet, float yawDegrees, float stance = 1f)
        {
            float x = prop.x - feet.x, z = prop.z - feet.z;
            if (x * x + z * z < 0.01f) return HoldPoint(feet, yawDegrees, stance);
            float bearing = Maths.Degrees(MathF.Atan2(x, z)), turn = Maths.Clamp(Maths.DeltaAngleDegrees(bearing, yawDegrees), -45f, 45f);
            return feet + Facing(bearing + turn) * (Ahead(stance) / MathF.Cos(Maths.Radians(turn))) + Vec3.Up * (HoldHeight * stance);
        }

        // 1 standing, CrouchScale while the character crouches: a held prop goes down with the arms
        public static float Stance(World w, Entity body) => w.TryGet<ThirdPerson>(body, out var state) && state.crouched ? CrouchScale : 1f;

        public static Vec3 ThrowVelocity(float yawDegrees) => Facing(yawDegrees) * ThrowSpeed + Vec3.Up * ThrowLift;

        // The lowest seat no one holds, 0 when all four are taken.
        public static int FreeSeat(ReadOnlySpan<int> taken)
        {
            for (int seat = 1; seat <= Seats; ++seat)
                if (taken.IndexOf(seat) < 0) return seat;
            return 0;
        }

        // The velocity that keeps a held prop at its hold point: the carrier's own velocity plus a pull that closes the gap within a few ticks, at most 14 m/s.
        public static Vec3 Carry(Vec3 at, Vec3 target, Vec3 carrier)
        {
            Vec3 v = carrier + (target - at) * 12f;
            float speed = v.Length;
            return speed > 14f ? v * (14f / speed) : v;
        }

        // A name as every HUD and room shows it: trimmed, without control characters, at most NameLength characters, else "Player <seat>" (empty for seat 0).
        [PerEvent("a player joins or takes a name")]
        public static string CleanName(string text, int seat)
        {
            Span<char> kept = stackalloc char[NameLength];
            int n = 0;
            foreach (char c in text.AsSpan().Trim())
            {
                if (char.IsControl(c) || char.IsSurrogate(c) || (n == 0 && char.IsWhiteSpace(c))) continue;
                if (n == kept.Length) break;
                kept[n++] = c;
            }
            while (n > 0 && char.IsWhiteSpace(kept[n - 1])) --n;
            if (n > 0) return new string(kept[..n]);
            return seat > 0 ? "Player " + seat.ToString(System.Globalization.CultureInfo.InvariantCulture) : "";
        }

        public static void Install(GameSetup setup, NetRole role)
        {
            var w = setup.World;
            bool server = role == NetRole.Server;
            Scenes.Load(w, "main");
            var player = PlayerPrefab(w);
            NetGhosts.RegisterPrefab(w, player, new NetGhostConfig { Name = PlayerGhost, Importance = 4, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
            NetGhosts.RegisterPrefab(w, PropPrefab(w, server, 0), new NetGhostConfig { Name = CrateGhost, Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
            NetGhosts.RegisterPrefab(w, PropPrefab(w, server, 1), new NetGhostConfig { Name = BallGhost, Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
            var round = w.Create<Round, Transform>();
            w.Set(round, new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One });
            w.Add<NetAlwaysRelevant>(round);
            Names.Set(w, round, "Round");
            NetGhosts.RegisterPrefab(w, round, new NetGhostConfig { Name = RoundGhost, Importance = 8, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
            if (server)
            {
                NetWorlds.VoiceRelay(w, true);
                w.Set(w.Create<NetPlayerPrefab>(), new NetPlayerPrefab { prefab = player });
                setup.Add(new ServerPlayers());
                setup.Add(new ServerHands());
            }
            else
            {
                w.Create<Intent>();
                setup.Add(new ClientControls());
                setup.Add(new ClientHold());
                setup.Add(new ClientView());
                setup.Add(new FigurePose());
            }
        }

        static Entity PlayerPrefab(World w)
        {
            var body = w.Create<Transform>();
            w.Set(body, new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One });
            // the character package's third-person controller on the motor: stance, air phases, traversal; the motor keeps the speeds
            w.Add<CharacterMotor>(body);
            ref var motor = ref w.Get<CharacterMotor>(body);
            motor.height = 1.8f;  // the figure's hair stands 10 cm above it
            motor.sprint_speed = 6.5f;
            w.Add<ThirdPerson>(body);
            w.Get<ThirdPerson>(body).crouch_height = 1.5f;
            w.Add<ThirdPersonInput>(body);
            float radius = w.Read<CharacterMotor>(body).radius, height = w.Read<CharacterMotor>(body).height;
            // a kinematic capsule the size of the motor's, so props bounce off players and players meet; the motor passes through its own
            w.Add<Collider>(body);
            ref var shape = ref w.Get<Collider>(body);
            shape.shape = ShapeKind.Capsule;
            shape.size = new Vec3(radius * 2f, height, radius * 2f);
            shape.center = new Vec3(0f, height * 0.5f, 0f);
            w.Add<RigidBody>(body);
            w.Get<RigidBody>(body).motion = MotionType.Kinematic;
            w.Add<CharacterCommand>(body);
            w.Add<Hands>(body);
            w.Add<CoopPlayer>(body);
            w.Add<NetActor>(body);
            w.Add<NetAutoCommandTarget>(body);
            w.Set(body, new NetAutoCommandTarget { enabled = true });
            Animate(w, body);
            Names.Set(w, body, "Player");
            return body;
        }

        // The figure's clips on a body: idle, walk and run by the speed, crouch, jump and fall, its feet held on the ground.
        public static void Animate(World w, Entity body)
        {
            w.Add<Animator>(body);
            ref var animator = ref w.Get<Animator>(body);
            animator.graph = Assets.FindPath("models/figure/figure.animgraph.json");
            animator.avatar = Assets.FindPath("models/figure/figure.avatar.json");
            w.Add<AnimatorState>(body);
            w.Add<CapsuleMotion>(body);
            w.Add<FootLock>(body);
            w.Get<FootLock>(body).source = FootContactSource.Markers;
            w.Add<FootPlacement>(body);
            w.Get<FootPlacement>(body).foot_height = 0.12f;
        }

        // A crate (kind 0) or a ball (kind 1): a dynamic body on the server, a kinematic one that follows its ghost on a client.
        static Entity PropPrefab(World w, bool server, int kind)
        {
            var e = w.Create<Transform>();
            w.Set(e, new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One });
            w.Add(e, new Prop { kind = kind });
            w.Add<Collider>(e);
            ref var c = ref w.Get<Collider>(e);
            c.shape = kind == 0 ? ShapeKind.Box : ShapeKind.Sphere;
            c.size = new Vec3(0.5f, 0.5f, 0.5f);
            // assets/physics/materials: crate.physicsmaterial.json and ball.physicsmaterial.json
            c.material = new AssetRef { id = kind == 0 ? 0x71c2e85b0fa6493dUL : 0x3e7a90c4d15f8b26UL };
            w.Add<RigidBody>(e);
            ref var b = ref w.Get<RigidBody>(e);
            b.motion = server ? MotionType.Dynamic : MotionType.Kinematic;
            b.mass = kind == 0 ? 8f : 2f;
            b.angular_damping = 0.3f;
            Names.Set(w, e, kind == 0 ? "Crate" : "Ball");
            return e;
        }
    }
}
