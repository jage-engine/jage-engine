using Jage;

namespace Sample
{
    [Event("OnLocal", Admission = true)] public partial struct OnLocal { public int A; }
    [Event("OnToClients", Route = EventRoute.ServerToClients, Admission = true)] public partial struct OnToClients { public int A; }
    [Event("OnToOwner", Route = EventRoute.ServerToOwner, Admission = true)] public partial struct OnToOwner { public int A; }
    [Event("OnToServer", Route = EventRoute.ClientToServer, Admission = true)] public partial struct OnToServer { public int A; }
}
