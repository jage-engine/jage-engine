// NativeAOT marshalling test with the in-tree callback dispatcher and test library.
using System;
using System.IO;
using Jage;
using Steamworks;

[assembly: Game(typeof(Ticket.Client))]

namespace Ticket;

public sealed class Client : IGame
{
    public void Setup(GameSetup game) => game.Add(new Request());
}

public sealed class Request : ISystem
{
    private Callback<GetTicketForWebApiResponse_t>? _callback;
    private HAuthTicket _handle = HAuthTicket.Invalid;
    private GetTicketForWebApiResponse_t? _response;

    public void Declare(SystemBuilder b) => b.Name("ticket-test").Group(SystemGroup.Presentation);

#pragma warning disable JAGE0001
    public void OnUpdate(ref SystemContext ctx)
    {
        var args = Application.CommandLineArgs;
        int at = Array.IndexOf(args, "--ticket-test");
        if (at < 0 || at + 3 >= args.Length) return;
        if (_callback == null)
        {
            if (SteamAPI.InitEx(out _) != ESteamAPIInitResult.k_ESteamAPIInitResult_OK)
            {
                Application.Quit(1);
                return;
            }
            _callback = Callback<GetTicketForWebApiResponse_t>.Create(reply => _response = reply);
        }
        SteamAPI.RunCallbacks();
        if (_handle == HAuthTicket.Invalid && SteamUser.BLoggedOn())
            _handle = SteamUser.GetAuthTicketForWebApi(args[at + 2]);
        if (_response is not { } ticket) return;
        SteamUser.CancelAuthTicket(_handle);
        _callback.Dispose();
        SteamAPI.Shutdown();
        if (ticket.m_hAuthTicket != _handle || ticket.m_eResult != EResult.k_EResultOK ||
            ticket.m_cubTicket <= 0 || ticket.m_cubTicket > ticket.m_rgubTicket.Length)
        {
            Application.Quit(1);
            return;
        }
        uint hash = 2166136261u;
        for (int i = 0; i < ticket.m_cubTicket; ++i) hash = unchecked((hash ^ ticket.m_rgubTicket[i]) * 16777619u);
        string actual = hash.ToString("x8", System.Globalization.CultureInfo.InvariantCulture);
        bool match = actual == args[at + 3];
        File.WriteAllText(args[at + 1], match ? $"ok {ticket.m_cubTicket}" : $"wrong bytes {actual}");
        Application.Quit(match ? 0 : 1);
    }
#pragma warning restore JAGE0001
}
