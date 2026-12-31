// A client's correction table read from C# (manual 27, "Correction attribution"): the server moves the client's own ghost three times.
using System;
using System.Globalization;
using System.Linq;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int NetCorrections(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("corrections server");
            var client = NetWorlds.CreateClient("corrections client");
            foreach (var w in new[] { server, client })
                NetGhosts.RegisterPrefab(w, w.Create<Transform>(),
                    new NetGhostConfig { Name = "corrections.ship", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.OwnerPredicted });
            long now = 0;
            r.Put("listen", NetWorlds.Listen(server, "loopback:corrections"));
            r.Put("connect", NetWorlds.Connect(client, "loopback:corrections"));
            Entity ghost = default;
            bool spawned = false;
            bool asked = false;
            for (int i = 0; i < 150; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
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
                if (conns.Length == 0 || !server.Has<NetInGame>(conns[0]) || !server.Has<NetConnectionId>(conns[0])) continue;
                ghost = NetGhosts.Spawn(server, "corrections.ship", server.Read<NetConnectionId>(conns[0]).value);
                if (!server.Has<Transform>(ghost)) continue;
                server.Set(ghost, new Transform { position = new Vec3(1, 0, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                spawned = true;
            }
            r.Put("spawned", spawned);
            if (!spawned)
            {
                NetWorlds.Destroy(client);
                NetWorlds.Destroy(server);
                return;
            }
            r.Put("reset", NetWorlds.ResetCorrections(client));
            r.Put("log", NetWorlds.SetCorrectionLog(client, true));
            ulong before = NetWorlds.Statistics(client).Corrections;
            for (int move = 1; move <= 3; ++move)
            {
                server.Set(ghost, new Transform { position = new Vec3(1 + 2 * move, 0, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                for (int i = 0; i < 15; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            }
            var rows = NetWorlds.Corrections(client);
            r.Put("corrections", NetWorlds.Statistics(client).Corrections - before);
            r.Put("rows", string.Join(" | ", rows.Select(f => string.Create(CultureInfo.InvariantCulture, $"{f.GhostType} {f.Component} {f.Field} {f.First} {f.NearStep} {f.LargestDifference:0.###} {f.Step}"))));
            NetWorlds.ResetCorrections(client);
            r.Put("after_reset", NetWorlds.Corrections(client).Length);
            r.Put("server_rows", NetWorlds.Corrections(server).Length);
            NetWorlds.SetCorrectionLog(client, false);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });
    }
}
