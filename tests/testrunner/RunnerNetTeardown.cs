// Networked worlds a PlayMode test leaves behind (manual chapter 22, "Test runner"): the runner ends them, the next test binds the same port.
using System.Collections;
using System.Globalization;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Testing;

namespace RunnerFixture
{
    // A client-world system that reads an entity of the test's own world each step, like a camera follower.
    public sealed class RfHostReader : ISystem
    {
        private readonly World _host;
        private readonly Entity _counter;

        public RfHostReader(World host, Entity counter) { _host = host; _counter = counter; }

        public static int Steps;

        public void Declare(SystemBuilder b) => b.Name("rf-host-reader");

        public void OnCreate(World world) { }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_host.Read<RfCounter>(_counter).value >= 0) ++Steps;
        }

        public void OnDestroy() { }
    }

    public class RunnerNetTeardown
    {
        private const ushort Port = 7917;

        [FrameTest]
        public IEnumerator FirstHostsTheFixedPort() => HostAndJoin();

        [FrameTest]
        public IEnumerator SecondHostsTheFixedPortAgain() => HostAndJoin();

        // the server ends under a client whose entities carry transforms; the client is left for the runner
        [FrameTest]
        public IEnumerator ThirdEndsTheServerUnderItsClient()
        {
            yield return null;
            World server = NetWorlds.CreateServer("teardown server");
            string port = Port.ToString(CultureInfo.InvariantCulture);
            Expect.Equal((int)Port, (int)NetWorlds.Listen(server, "udp://0.0.0.0:" + port), "the server could not bind its fixed port");
            World client = NetWorlds.CreateClient("teardown client");
            Expect.True(NetWorlds.Connect(client, "udp://127.0.0.1:" + port));
            for (int i = 0; i < 32; ++i) client.Create<Transform>();
            yield return Wait.Until(() => Connected(client));
            NetWorlds.Destroy(server);
            yield return Wait.Frames(30);
            Expect.Equal(1, NetWorlds.All.Count);
        }

        // a server on the fixed port and a client joined over UDP, both left running for the runner to end
        private static IEnumerator HostAndJoin()
        {
            // a frame first: the worlds an earlier test left would step here and read its freed world
            yield return null;
            World host = TestRun.World;
            Expect.True(host.TryGetSingletonEntity<RfCounter>(out Entity counter));
            NetWorlds.SetInstaller((setup, role) => { if (role == NetRole.Client) setup.Add(new RfHostReader(host, counter)); });
            World server = NetWorlds.CreateServer("teardown server");
            string port = Port.ToString(CultureInfo.InvariantCulture);
            Expect.Equal((int)Port, (int)NetWorlds.Listen(server, "udp://0.0.0.0:" + port), "the server could not bind its fixed port");
            World client = NetWorlds.CreateClient("teardown client");
            Expect.True(NetWorlds.Connect(client, "udp://127.0.0.1:" + port));
            int before = RfHostReader.Steps;
            yield return Wait.Until(() => Connected(client));
            yield return Wait.Frames(10);
            Expect.Greater(RfHostReader.Steps, before);
            Expect.Equal(2, NetWorlds.All.Count, "networked worlds of an earlier test are still there");
        }

        private static bool Connected(World client)
        {
            using var q = client.Query().With<NetConnection>().Build();
            using var found = q.CollectEntities(Allocator.Temp);
            for (int i = 0; i < found.Length; ++i)
                if (client.Read<NetConnection>(found[i]).state == NetLinkState.Connected) return true;
            return false;
        }
    }
}
