// Stand-in for the Steam package in player.steam_ticket: only the public names the probe game compiles against, JAGE's own code behind them (manual 28).
using System;
using System.Runtime.InteropServices;
using System.Text;

namespace Steamworks
{
    public enum EResult
    {
        k_EResultOK = 1,
    }

    public enum ESteamAPIInitResult
    {
        k_ESteamAPIInitResult_OK = 0,
    }

    public readonly struct HAuthTicket : IEquatable<HAuthTicket>
    {
        public static readonly HAuthTicket Invalid = default;
        internal readonly uint Number;

        internal HAuthTicket(uint number) => Number = number;
        public bool Equals(HAuthTicket other) => Number == other.Number;
        public override bool Equals(object boxed) => boxed is HAuthTicket other && Equals(other);
        public override int GetHashCode() => (int)Number;
        public static bool operator ==(HAuthTicket left, HAuthTicket right) => left.Equals(right);
        public static bool operator !=(HAuthTicket left, HAuthTicket right) => !left.Equals(right);
    }

    // Not blittable on purpose: the ticket is an array inside the struct, which only the marshaller can fill.
    [CallbackNumber(Flat.TicketCallback)]
    [StructLayout(LayoutKind.Sequential, Pack = Flat.Pack)]
    public struct GetTicketForWebApiResponse_t
    {
        internal const int TicketCapacity = 2560;

        public HAuthTicket m_hAuthTicket;
        public EResult m_eResult;
        public int m_cubTicket;
        [MarshalAs(UnmanagedType.ByValArray, SizeConst = TicketCapacity)]
        public byte[] m_rgubTicket;
    }

    public static unsafe class SteamAPI
    {
        public static ESteamAPIInitResult InitEx(out string error)
        {
            byte* text = stackalloc byte[Flat.ErrorTextBytes];
            text[0] = 0;
            int answer = Flat.Init(text);
            int length = 0;
            while (length < Flat.ErrorTextBytes && text[length] != 0) ++length;
            error = Encoding.UTF8.GetString(text, length);
            if (answer == 0) CallbackDispatcher.Start();
            return (ESteamAPIInitResult)answer;
        }

        public static void RunCallbacks() => CallbackDispatcher.Deliver();

        public static void Shutdown()
        {
            CallbackDispatcher.Stop();
            Flat.Shutdown();
        }
    }

    public static unsafe class SteamUser
    {
        public static bool BLoggedOn() => Flat.LoggedOn(Flat.User()) != 0;

        public static HAuthTicket GetAuthTicketForWebApi(string identity)
        {
            byte[] utf8 = Encoding.UTF8.GetBytes(identity + "\0");
            fixed (byte* text = utf8) return new HAuthTicket(Flat.AskWebApiTicket(Flat.User(), text));
        }

        public static void CancelAuthTicket(HAuthTicket ticket) => Flat.DropTicket(Flat.User(), ticket.Number);
    }
}
