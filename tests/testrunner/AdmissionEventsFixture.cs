// A game's own admission that needs the client's start choice before it approves (manual 27, "Events and RPCs"; manual 29, "A hosted server").
using System.Collections;
using System.Collections.Generic;
using System.Globalization;
using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfSignal")]
    public partial struct RfSignal { public int Code; }

    [Component("RfLegacySignal")]
    public partial struct RfLegacySignal { public int Code; }

    [Event("RfStartChoice", Route = EventRoute.ClientToServer, Admission = true)]
    public partial struct RfStartChoice { public int Nation; }

    [Event("RfGreeting", Route = EventRoute.ClientToServer)]
    public partial struct RfGreeting { public int Code; }

    // The server's admission: it takes every request and approves a connection in the step its start choice arrives.
    public sealed class RfStartAdmission : ISystem
    {
        private World _world;
        private readonly HashSet<ulong> _open = new();
        public long Step, ChoiceStep, ApprovedStep, GreetingStep;
        public int Nation, Greetings, Code, Signal, LegacySignal;
        public bool ChoiceBeforeApproval, GreetingApproved;

        public void Declare(SystemBuilder b) => b.Name("RunnerFixture.RfStartAdmission").Group(SystemGroup.Simulation);

        public void OnCreate(World world) => _world = world;

        public void OnUpdate(ref SystemContext ctx)
        {
            ++Step;
            using (var requests = _world.Query<NetAdmission, NetEventSource>())
            using (var found = requests.CollectEntities(Allocator.Temp))
                foreach (var r in found.AsSpan())
                {
                    _open.Add(((Entity)_world.Read<NetEventSource>(r).connection).Id);
                    _world.Destroy(r);
                }
            using (var signals = _world.Query<RfSignal, NetEventSource>())
            using (var incoming = signals.CollectEntities(Allocator.Temp))
                foreach (var e in incoming.AsSpan())
                {
                    if (((Entity)_world.Read<NetEventSource>(e).connection).Id != 0)
                        Signal = _world.Read<RfSignal>(e).Code;
                    _world.Destroy(e);
                }
            using (var signals = _world.Query<RfLegacySignal, NetEventSource>())
            using (var incoming = signals.CollectEntities(Allocator.Temp))
                foreach (var e in incoming.AsSpan())
                {
                    if (((Entity)_world.Read<NetEventSource>(e).connection).Id != 0)
                        LegacySignal = _world.Read<RfLegacySignal>(e).Code;
                    _world.Destroy(e);
                }
            for (int i = 0; i < NetEvents.ReceivedCount(_world); ++i)
            {
                if (NetEvents.Received<RfStartChoice>(_world, i, out var choice, out var from))
                {
                    ChoiceStep = Step;
                    ChoiceBeforeApproval = !_world.Has<NetApproved>(from);
                    Nation = choice.Nation;
                    if (!_open.Remove(from.Id)) continue;
                    _world.Add<NetApproved>(from);
                    ApprovedStep = Step;
                }
                else if (NetEvents.Received<RfGreeting>(_world, i, out var greeting, out var sender))
                {
                    ++Greetings;
                    GreetingStep = Step;
                    GreetingApproved = _world.Has<NetApproved>(sender);
                    Code = greeting.Code;
                }
            }
        }

        public void OnDestroy() { }
    }

    public class RunnerPassingAdmissionEvents
    {
        [FrameTest]
        public IEnumerator AnAdmissionEventReachesTheGameBeforeItsApprovalWhileTheOthersWait()
        {
            yield return null;
            NetEventComponents.Register<RfSignal>(NetRoutes.ToServer);
#pragma warning disable CS0618
            NetEvents.Register<RfLegacySignal>(NetRoutes.ToServer);
#pragma warning restore CS0618
            var admission = new RfStartAdmission();
            NetWorlds.SetInstaller((setup, role) => { if (role == NetRole.Server) setup.Add(admission); });
            ServerSettings.Next = new ServerSettings { Name = "admission", Port = 0 };
            World server = NetBootstrap.CreateServerWorld("admission server");
            World client = NetBootstrap.CreateClientWorld("admission client");
            NetWorlds.SetInstaller((setup, role) => { });
            yield return Wait.Until(() => server.TryGetSingletonEntity<NetListening>(out _));
            string endpoint = "udp://127.0.0.1:" + server.GetSingleton<NetServerInfo>().port.ToString(CultureInfo.InvariantCulture);
            Expect.True(Sessions.Join(client, endpoint), "the client joins the hosted server");
            yield return Wait.Until(() => Sessions.IsJoined(client));
            // the greeting goes first and waits; the start choice behind it passes the open admission
            bool sent = NetEvents.Send(client, new RfGreeting { Code = 7 }) && NetEvents.Send(client, new RfStartChoice { Nation = 3 });
            yield return Wait.Until(() => admission.Greetings > 0 || admission.Step > 300);
            var signal = client.Create<RfSignal, NetEventTarget>();
            client.Get<RfSignal>(signal).Code = 19;
            var legacy = client.Create<RfLegacySignal, NetEventTarget>();
            client.Get<RfLegacySignal>(legacy).Code = 23;
            long deadline = admission.Step + 120;
            yield return Wait.Until(() => (admission.Signal != 0 && admission.LegacySignal != 0) || admission.Step >= deadline);
            NetWorlds.Destroy(client);
            NetWorlds.Destroy(server);
            Expect.Equal(23, admission.LegacySignal, "the old registration still routes a component to the server");
            Expect.Equal(19, admission.Signal, "the component reached the server as an entity with a source");
            Expect.True(sent, "the joined client sent its greeting, then its start choice");
            Expect.Equal(3, admission.Nation, "the start choice reached the game's admission");
            Expect.True(admission.ChoiceBeforeApproval, "the admission read the start choice while the connection was not approved");
            Expect.Equal(admission.ChoiceStep, admission.ApprovedStep, "the admission approved in the step it read the start choice");
            Expect.Equal(1, admission.Greetings, "the greeting reached the game once");
            Expect.Equal(7, admission.Code);
            Expect.Equal(admission.ApprovedStep + 1, admission.GreetingStep, "the greeting was held until the step after the approval");
            Expect.True(admission.GreetingApproved, "and read with the connection approved");
        }
    }
}
