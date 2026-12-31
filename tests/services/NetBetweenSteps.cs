// Where a client draws its ghosts, set from C# (manual 27, "Between two steps"): a server's body in steady motion, three frames to a step.
using System;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static bool SameBits(in Transform t, Vec3 p, Quat q)
        {
            ReadOnlySpan<float> a = stackalloc float[] { t.position.x, t.position.y, t.position.z, t.rotation.x, t.rotation.y, t.rotation.z, t.rotation.w };
            ReadOnlySpan<float> b = stackalloc float[] { p.x, p.y, p.z, q.x, q.y, q.z, q.w };
            return MemoryMarshal.AsBytes(a).SequenceEqual(MemoryMarshal.AsBytes(b));
        }

        [UnmanagedCallersOnly]
        public static int NetBetweenSteps(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const long frameNs = 1_000_000_000L / 90;
            const float way = 6f / 90;
            var server = NetWorlds.CreateServer("between steps server");
            var client = NetWorlds.CreateClient("between steps client");
            foreach (var w in new[] { server, client })
                NetGhosts.RegisterPrefab(w, w.Create<Transform>(),
                    new NetGhostConfig { Name = "between.body", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });
            r.Put("default", NetWorlds.DrawsBetweenSteps(client));
            r.Put("server", NetWorlds.SetDrawBetweenSteps(server, false) || NetWorlds.DrawsBetweenSteps(server));
            r.Put("before_connect", NetWorlds.SetDrawBetweenSteps(client, false) && !NetWorlds.DrawsBetweenSteps(client));
            NetWorlds.Listen(server, "loopback:between");
            r.Put("connect", NetWorlds.Connect(client, "loopback:between"));

            long frame = 0;
            Entity body = default, ghost = default;
            bool asked = false, spawned = false;
            void Frame()
            {
                if (spawned) server.Set(body, new Transform { position = new Vec3(frame * way, 0, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                NetWorlds.Update(++frame * frameNs);
            }
            for (int i = 0; i < 90 * 4; ++i)
            {
                Frame();
                if (!asked)
                {
                    using var connections = client.Query<NetConnection>();
                    using var found = connections.CollectEntities(Jage.Collections.Allocator.Temp);
                    if (found.Length == 0) continue;
                    client.Add<NetInGame>(found[0]);
                    asked = true;
                }
                if (spawned) continue;
                using var serverConnections = server.Query<NetConnection>();
                using var conns = serverConnections.CollectEntities(Jage.Collections.Allocator.Temp);
                if (conns.Length == 0 || !server.Has<NetInGame>(conns[0])) continue;
                body = NetGhosts.Spawn(server, "between.body", 0);
                spawned = server.Has<Transform>(body);
            }
            using (var ghosts = client.Query().With<NetGhost>().With<Transform>().Without<NetGhostPrefab>().Build())
            {
                using var found = ghosts.CollectEntities(Jage.Collections.Allocator.Temp);
                if (found.Length > 0) ghost = found[0];
            }
            bool arrived = client.Has<Transform>(ghost);
            r.Put("arrived", arrived);
            if (arrived)
            {
                float last = client.Read<Transform>(ghost).position.x;
                // the frames that moved the ghost, those that drew it at its step's pose, and the longest way of one
                (int moved, int atStep, float longest) Walk(int frames, int switchEvery)
                {
                    int moved = 0, atStep = 0;
                    float longest = 0;
                    for (int i = 0; i < frames; ++i)
                    {
                        if (switchEvery != 0 && i % switchEvery == 0) NetWorlds.SetDrawBetweenSteps(client, !NetWorlds.DrawsBetweenSteps(client));
                        Frame();
                        var t = client.Read<Transform>(ghost);
                        if (t.position.x != last) ++moved;
                        longest = MathF.Max(longest, MathF.Abs(t.position.x - last));
                        last = t.position.x;
                        if (NetWorlds.SimulatedPose(client, ghost, out var p, out var q) && SameBits(t, p, q)) ++atStep;
                    }
                    return (moved, atStep, longest);
                }
                var off = Walk(180, 0);
                r.Put("off_moved", off.moved);
                r.Put("off_at_step", off.atStep);
                // an entity at a pose of its own that names the ghost: the frame moves it by the ghost's drawn offset
                var lamp = client.Create<Transform, DrawnBetweenSteps>();
                client.Set(lamp, new Transform { position = new Vec3(0, 2, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                client.Set(lamp, new DrawnBetweenSteps { ghost = ghost });
                NetWorlds.SetDrawBetweenSteps(client, true);
                Walk(9, 0);
                int beside = 0, away = 0;
                for (int i = 0; i < 90; ++i)
                {
                    Frame();
                    NetWorlds.SimulatedPose(client, ghost, out var step, out _);
                    NetWorlds.SimulatedPose(client, lamp, out var own, out _);
                    float offset = client.Read<Transform>(ghost).position.x - step.x, moved = client.Read<Transform>(lamp).position.x;
                    if (own.x == 0 && own.y == 2 && MathF.Abs(moved - offset) < way * 0.01f) ++beside;
                    if (offset != 0) ++away;
                }
                r.Put("beside", beside);
                r.Put("beside_away", away);
                var on = Walk(180, 0);
                r.Put("on_moved", on.moved);
                r.Put("on_at_step", on.atStep);
                r.Put("switched_longest", Walk(180, 7).longest);
            }
            NetWorlds.SetDrawBetweenSteps(client, false);
            NetWorlds.Disconnect(client);
            bool again = false;
            for (int i = 0; i < 270 && !again; ++i)
            {
                Frame();
                again = NetWorlds.Connect(client, "loopback:between");
            }
            for (int i = 0; i < 30; ++i) Frame();
            r.Put("again", again);
            r.Put("kept", !NetWorlds.DrawsBetweenSteps(client));
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });
    }
}
