// What a hosted server and a joined client leave in the process once they are destroyed (manual chapter 22, "Test runner").
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerWorldMemory
    {
        private const int Rounds = 12;
        // the first rounds fill what the process keeps once: code, pools, the allocator's own pages
        private const int Warm = 4;
        private const int Ghosts = 2000;
        private const double BoundPerRound = 1.0;

        [FrameTest]
        [Timeout(300000)]
        public IEnumerator ServerAndClientWorldsLeaveNothing()
        {
            var heap = new List<double>();
            for (int round = 0; round < Rounds; ++round)
            {
                yield return HostJoinAndEnd();
                System.GC.Collect();
                System.GC.WaitForPendingFinalizers();
                heap.Add(Megabytes("heap"));
                TestRun.WriteLine(string.Create(CultureInfo.InvariantCulture,
                    $"round {round}: footprint {Megabytes("footprint"):0.0} MB, engine heap {heap[round]:0.00} MB, Temp memory {TempArena.HeldBytes / 1048576.0:0.0} MB, managed {System.GC.GetTotalMemory(false) / 1048576.0:0.0} MB"));
            }
            double perRound = (heap[^1] - heap[Warm]) / (Rounds - 1 - Warm);
            Expect.Less(perRound, BoundPerRound, "MB of engine heap a server and a client world left per round");
        }

        private static double Megabytes(string name) => ProfilerRecorder.Memory(name) / 1048576.0;

        private static IEnumerator HostJoinAndEnd()
        {
            ServerSettings.Next = new ServerSettings { Name = "memory", Port = 0 };
            World server = NetBootstrap.CreateServerWorld("memory server");
            yield return Wait.Until(() => server.TryGetSingletonEntity<NetListening>(out _));
            for (int i = 0; i < Ghosts; ++i)
            {
                Entity e = server.Create();
                server.Add(e, new Transform { position = new Vec3(i % 50, 0, i / 50) });
                server.Add(e, new NetGhost());
                // never disposed: a query's data ends with its world
                if (i < 200) _ = server.Query<Transform>().EntityCount;
            }
            World client = NetBootstrap.CreateClientWorld("memory client");
            Expect.True(Sessions.Join(client, "udp://127.0.0.1:" + server.GetSingleton<NetServerInfo>().port.ToString(CultureInfo.InvariantCulture)));
            yield return Wait.Until(() => Sessions.IsJoined(client));
            yield return Wait.Frames(60);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
        }
    }
}
