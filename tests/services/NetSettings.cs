// The send settings and replication tags a game writes from C# (manual 27, "Send settings and rings"): generated components, no ABI entry.
using System;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int NetSettings(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("settings server");
            long now = 1_000_000_000L / 30;
            NetWorlds.Update(now);
            r.Put("before", server.GetSingleton<NetTickRate>().send_hz);
            server.TryGetSingletonEntity<NetSendSettings>(out var settings);
            server.Get<NetSendSettings>(settings).send_hz = 15;
            for (int i = 0; i < 3; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            r.Put("send_hz", server.GetSingleton<NetTickRate>().send_hz);
            var tagged = server.Create<Transform>();
            server.Add<NetSeesAll>(tagged);
            r.Put("sees_all", server.Has<NetSeesAll>(tagged));
            server.Remove<NetSeesAll>(tagged);
            r.Put("sees_all_removed", !server.Has<NetSeesAll>(tagged));
            server.Add(tagged, new NetExtrapolation { max_ticks = 20 });
            r.Put("extrapolation", server.Has<NetExtrapolation>(tagged) ? server.Read<NetExtrapolation>(tagged).max_ticks.ToString(System.Globalization.CultureInfo.InvariantCulture) : "none");
            server.Remove<NetExtrapolation>(tagged);
            r.Put("extrapolation_removed", !server.Has<NetExtrapolation>(tagged));
            r.Put("new", new NetExtrapolation().max_ticks);
            r.Put("zero", default(NetExtrapolation).max_ticks);
            NetWorlds.Destroy(server);
        });

        [UnmanagedCallersOnly]
        public static int NetOwnRadius(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var server = NetWorlds.CreateServer("radius server");
            var client = NetWorlds.CreateClient("radius client");
            foreach (var w in new[] { server, client })
            {
                var prefab = w.Create<Transform>();
                NetGhosts.RegisterPrefab(w, prefab, new NetGhostConfig { Name = "cs.arrival", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated, EnterRadius = 400, HeightLimit = 300 });
                r.Put(w == server ? "server_prefab_clean" : "client_prefab_clean", !w.Has<NetRelevanceRadius>(prefab));
            }
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            long now = 0;
            void Run(int ticks) { for (int i = 0; i < ticks; ++i) NetWorlds.Update(now += 1_000_000_000L / 30); }
            for (int i = 0; i < 600 && NetWorlds.Statistics(server).InGame == 0; ++i)
            {
                Run(1);
                if (client.TryGetSingletonEntity<NetConnection>(out var link) && client.Read<NetConnection>(link).state == NetLinkState.Connected && !client.Has<NetInGame>(link)) client.Add<NetInGame>(link);
            }
            r.Put("found_viewer", server.TryGetSingletonEntity<NetConnection>(out var viewer));
            server.Add<NetFocus>(viewer);
            var ghost = NetGhosts.Spawn(server, "cs.arrival");
            ulong SeenAt(float x, float y) { server.Get<Transform>(ghost).position = new Vec3(x, y, 0); Run(20); return NetWorlds.Statistics(client).Ghosts; }
            r.Put("at_390", SeenAt(390, 240));
            r.Put("at_430", SeenAt(430, 0));
            r.Put("too_high", SeenAt(50, 330));
            server.Add(ghost, new NetRelevanceRadius { enter_radius = 600 });
            r.Put("own_at_590", SeenAt(590, 330));
            server.Remove<NetRelevanceRadius>(ghost);
            Run(20);
            r.Put("removed", NetWorlds.Statistics(client).Ghosts);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });

        [UnmanagedCallersOnly]
        public static int NetEventLimit(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const int limit = NetEvents.MaxEventsPerTick;
            r.Put("const_val", limit);
            var server = NetWorlds.CreateServer("limit server");
            var client = NetWorlds.CreateClient("limit client");
            NetWorlds.Listen(server, "loopback");
            NetWorlds.Connect(client, "loopback");
            long now = 0;
            bool joined = false;
            Entity clientConn = default;
            for (int i = 0; i < 600 && !joined; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                if (client.TryGetSingletonEntity<NetConnection>(out clientConn) && client.Read<NetConnection>(clientConn).state == NetLinkState.Connected)
                {
                    if (!client.Has<NetInGame>(clientConn)) client.Add<NetInGame>(clientConn);
                    joined = Jage.Sessions.IsJoined(client) && NetWorlds.Statistics(server).InGame == 1;
                }
            }
            r.Put("joined_before", joined);
            int sentAtBound = 0;
            for (int i = 0; i < limit; ++i)
                if (NetEvents.Send(client, new ClientRelease { sequence = (ulong)(i + 1) })) ++sentAtBound;
            for (int i = 0; i < 10; ++i) NetWorlds.Update(now += 1_000_000_000L / 30);
            var atBound = NetWorlds.Statistics(server);
            r.Put("at_bound_ok", sentAtBound == limit && Jage.Sessions.IsJoined(client) && atBound.Connections == 1 && atBound.InGame == 1 && atBound.EventsReceived == limit && atBound.EventsOverflowClosed == 0);
            for (int i = 0; i < limit + 1; ++i) _ = NetEvents.Send(client, new ClientRelease { sequence = (ulong)(limit + i + 1) });
            NetDisconnectReason clientEventReason = NetDisconnectReason.None;
            NetDisconnectReason serverEventReason = NetDisconnectReason.None;
            for (int i = 0; i < 30; ++i)
            {
                NetWorlds.Update(now += 1_000_000_000L / 30);
                foreach (var e in NetWorlds.ConnectionEvents(client)) if (e.State == NetLinkState.Disconnected) clientEventReason = e.Reason;
                foreach (var e in NetWorlds.ConnectionEvents(server)) if (e.State == NetLinkState.Disconnected) serverEventReason = e.Reason;
            }
            var after = NetWorlds.Statistics(server);
            string serverJson = NetWorlds.Stats(server);
            string clientJson = NetWorlds.Stats(client);
            r.Put("joined_after", Jage.Sessions.IsJoined(client));
            r.Put("client_state", client.Read<NetConnection>(clientConn).state);
            r.Put("client_reason", client.Read<NetConnection>(clientConn).reason);
            r.Put("client_event_reason", clientEventReason);
            r.Put("server_event_reason", serverEventReason);
            r.Put("send_after", NetEvents.Send(client, new ClientRelease { sequence = 9999 }));
            r.Put("server_connections", after.Connections);
            r.Put("server_in_game", after.InGame);
            r.Put("server_events_received", after.EventsReceived);
            r.Put("server_overflow_closed", after.EventsOverflowClosed);
            r.Put("server_json", serverJson.Replace('\n', ' '));
            r.Put("client_json", clientJson.Replace('\n', ' '));
            r.Put("json_ok", serverJson.Contains("\"connections\": 0") && serverJson.Contains("\"in_game\": 0") && serverJson.Contains("\"events_overflow_closed\": 1") && serverJson.Contains("\"events_refused\": 1") && clientJson.Contains("\"disconnect_reason\": \"protocol-error\""));
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        });
    }
}
