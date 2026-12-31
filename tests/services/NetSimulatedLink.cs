// Reproducible in-process SimulatedLink on the stepped network clock, verified under full CPU load (manuals 25 and 27).
using System;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Threading;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private readonly record struct SimRunResult(
            bool Connected,
            bool Spawned,
            long ClientRttBits,
            long ServerRttBits,
            double ClientRttMs,
            ulong ClientSent,
            ulong ClientRecv,
            ulong ClientLost,
            ulong ServerSent,
            ulong ServerRecv,
            ulong ServerLost,
            NetSimStatistics OutLink,
            NetSimStatistics InLink,
            uint ClientNewestSnapshot,
            uint ServerNewestInput,
            int GhostPosXBits,
            int GhostPosYBits,
            int GhostPosZBits,
            int ServerEventsReceived,
            int ClientEventsReceived,
            ulong EventSequenceSum);

        private static SimRunResult RunSimulatedWeaponLink(string endpointTag, SimProfile profile, bool stallBeforeStep)
        {
            var server = NetWorlds.CreateServer("simlink server");
            var client = NetWorlds.CreateClient("simlink client");
            foreach (var w in new[] { server, client })
                NetGhosts.RegisterPrefab(w, w.Create<Transform>(),
                    new NetGhostConfig { Name = "simlink.target", Importance = 1, SupportedModes = NetGhostModes.All, DefaultMode = NetGhostMode.Interpolated });

            NetWorlds.Listen(server, endpointTag);
            bool connected = NetWorlds.Connect(client, endpointTag, profile);
            if (stallBeforeStep) Thread.Sleep(50);

            const long stepNs = 1_000_000_000L / 30;
            long now = 0;
            bool inGameAsked = false;
            bool spawned = false;
            Entity serverGhost = default;
            Entity serverConn = default;
            Entity clientConn = default;
            int shotsSent = 0;
            int serverEvents = 0;
            int clientEvents = 0;
            ulong seqSum = 0;

            for (int tick = 1; tick <= 180; ++tick)
            {
                NetWorlds.Update(now += stepNs);

                if (!inGameAsked)
                {
                    using var q = client.Query<NetConnection>();
                    using var found = q.CollectEntities(Jage.Collections.Allocator.Temp);
                    if (found.Length > 0)
                    {
                        clientConn = found[0];
                        client.Add<NetInGame>(clientConn);
                        inGameAsked = true;
                    }
                }

                if (!spawned)
                {
                    using var sq = server.Query<NetConnection>();
                    using var sfound = sq.CollectEntities(Jage.Collections.Allocator.Temp);
                    if (sfound.Length > 0 && server.Has<NetInGame>(sfound[0]))
                    {
                        serverConn = sfound[0];
                        serverGhost = NetGhosts.Spawn(server, "simlink.target", 0);
                        if (server.Has<Transform>(serverGhost))
                        {
                            server.Set(serverGhost, new Transform { position = new Vec3(0, 1, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                            spawned = true;
                        }
                    }
                }

                if (spawned)
                {
                    // Deterministic target motion and 20 reliable ServerToClients events that must survive 5% loss identically.
                    float x = tick * 0.25f;
                    server.Set(serverGhost, new Transform { position = new Vec3(x, 1, 0), rotation = new Quat(0, 0, 0, 1), scale = new Vec3(1, 1, 1) });
                    if (tick % 5 == 0 && shotsSent < 20)
                    {
                        uint seq = (uint)(shotsSent + 1);
                        if (NetEvents.Send(server, new CsgNetOperation { ghost = -11, sequence = seq }, serverConn))
                        {
                            ++shotsSent;
                            ++serverEvents;
                        }
                    }
                }

                int cn = NetEvents.ReceivedCount(client);
                for (int i = 0; i < cn; ++i)
                {
                    if (NetEvents.Received<CsgNetOperation>(client, i, out var op, out _) && op.ghost == -11)
                    {
                        ++clientEvents;
                        seqSum += op.sequence;
                    }
                }
            }

            NetWorlds.ConnectionStatistics(client, clientConn, out var cstats);
            NetWorlds.ConnectionStatistics(server, serverConn, out var sstats);
            NetWorlds.SimulatedLinkStatistics(client, out var outLink, out var inLink);

            Vec3 clientGhostPos = default;
            using (var gq = client.Query<NetGhost, Transform>())
            {
                using var ghosts = gq.CollectEntities(Jage.Collections.Allocator.Temp);
                if (ghosts.Length > 0) clientGhostPos = client.Read<Transform>(ghosts[0]).position;
            }

            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);

            return new SimRunResult(
                connected,
                spawned,
                BitConverter.DoubleToInt64Bits(cstats.RttMs),
                BitConverter.DoubleToInt64Bits(sstats.RttMs),
                cstats.RttMs,
                cstats.PacketsSent,
                cstats.PacketsReceived,
                cstats.PacketsLost,
                sstats.PacketsSent,
                sstats.PacketsReceived,
                sstats.PacketsLost,
                outLink,
                inLink,
                cstats.NewestSnapshot.Index,
                sstats.NewestInput.Index,
                BitConverter.SingleToInt32Bits(clientGhostPos.x),
                BitConverter.SingleToInt32Bits(clientGhostPos.y),
                BitConverter.SingleToInt32Bits(clientGhostPos.z),
                serverEvents,
                clientEvents,
                seqSum);
        }

        [UnmanagedCallersOnly]
        public static int NetSimulatedLink(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var profile = new SimProfile { LatencyMs = 75.0, Loss = 0.05, Seed = 2877 };

            // Run 1: idle CPU.
            SimRunResult a = RunSimulatedWeaponLink("loopback:simlink-a", profile, stallBeforeStep: false);

            // Run 2: under full CPU load across every hardware core plus a wall-clock stall right after Connect.
            int workers = Math.Max(2, System.Environment.ProcessorCount);
            using var stop = new ManualResetEventSlim(false);
            var threads = new Thread[workers];
            long sink = 0;
            for (int i = 0; i < workers; ++i)
            {
                int seed = i + 1;
                threads[i] = new Thread(() =>
                {
                    ulong x = (ulong)seed * 0x9e3779b97f4a7c15UL;
                    while (!stop.IsSet)
                    {
                        for (int k = 0; k < 4096; ++k) x = x * 6364136223846793005UL + 1442695040888963407UL;
                    }
                    Interlocked.Add(ref sink, (long)(x & 0xff));
                }) { IsBackground = true };
                threads[i].Start();
            }

            SimRunResult b;
            try
            {
                b = RunSimulatedWeaponLink("loopback:simlink-b", profile, stallBeforeStep: true);
            }
            finally
            {
                stop.Set();
                foreach (var t in threads) t.Join();
            }

            // Also verify connecting to an in-process UDP server by port through SimulatedLink and named profiles.
            var udpServer = NetWorlds.CreateServer("simlink udp server");
            var udpClient = NetWorlds.CreateClient("simlink udp client");
            ushort port = NetWorlds.Listen(udpServer, "udp://127.0.0.1:0");
            bool udpConnect = port != 0 && NetWorlds.Connect(udpClient, "udp://127.0.0.1:" + port.ToString(CultureInfo.InvariantCulture), SimProfile.Named("d21", 99));
            bool profileUpdated = udpConnect && NetWorlds.SetSimulatedLink(udpClient, new SimProfile { LatencyMs = 40.0, Loss = 0.01, Seed = 99 });
            long t2 = 0;
            for (int i = 0; i < 60; ++i) NetWorlds.Update(t2 += 1_000_000_000L / 30);
            bool hasUdpStats = NetWorlds.SimulatedLinkStatistics(udpClient, out var uOut, out var uIn);
            NetWorlds.Destroy(udpClient);
            NetWorlds.Destroy(udpServer);

            r.Put("connected", a.Connected && b.Connected);
            r.Put("spawned", a.Spawned && b.Spawned);
            r.Put("rtt_ms", string.Create(CultureInfo.InvariantCulture, $"{a.ClientRttMs:F3}"));
            r.Put("rtt_equal", a.ClientRttBits == b.ClientRttBits && a.ServerRttBits == b.ServerRttBits);
            r.Put("packets_equal", a.ClientSent == b.ClientSent && a.ClientRecv == b.ClientRecv && a.ClientLost == b.ClientLost &&
                                   a.ServerSent == b.ServerSent && a.ServerRecv == b.ServerRecv && a.ServerLost == b.ServerLost);
            r.Put("link_equal", a.OutLink.Sent == b.OutLink.Sent && a.OutLink.Delivered == b.OutLink.Delivered && a.OutLink.Lost == b.OutLink.Lost &&
                                a.InLink.Sent == b.InLink.Sent && a.InLink.Delivered == b.InLink.Delivered && a.InLink.Lost == b.InLink.Lost);
            r.Put("world_equal", a.ClientNewestSnapshot == b.ClientNewestSnapshot && a.ServerNewestInput == b.ServerNewestInput &&
                                 a.GhostPosXBits == b.GhostPosXBits && a.GhostPosYBits == b.GhostPosYBits && a.GhostPosZBits == b.GhostPosZBits &&
                                 a.ServerEventsReceived == b.ServerEventsReceived && a.ClientEventsReceived == b.ClientEventsReceived &&
                                 a.EventSequenceSum == b.EventSequenceSum);
            r.Put("lost_total", a.OutLink.Lost + a.InLink.Lost);
            r.Put("client_events", a.ClientEventsReceived);
            r.Put("udp_sim_ok", udpConnect && profileUpdated && hasUdpStats && uOut.Sent > 0 && uIn.Sent > 0);
            foreach (string pname in new[] { "none", "lan", "wifi", "d21", "mobile", "congested", "hostile" })
            {
                SimProfile np = SimProfile.Named(pname, 7);
                r.Put("profile_" + pname, string.Create(CultureInfo.InvariantCulture,
                    $"{np.LatencyMs:G17}|{np.JitterMs:G17}|{np.Loss:G17}|{np.BurstLoss:G17}|{np.BurstLength:G17}|{np.Duplicate:G17}|{np.Reorder:G17}|{np.ReorderMs:G17}|{np.BandwidthKbps:G17}|{np.QueueBytes}"));
            }
        });
    }
}
