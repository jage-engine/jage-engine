// The flat entry points of Steam's library that the stand-in calls; player.steam_ticket answers them from the test library (manual 28).
using System;
using System.Runtime.InteropServices;

namespace Steamworks
{
    internal static unsafe class Flat
    {
#if STEAMWORKS_WIN
        private const string Library = "steam_api64";
        internal const int Pack = 8;
#else
        private const string Library = "steam_api";
        internal const int Pack = 4;
#endif
        internal const int ErrorTextBytes = 1024;
        internal const int TicketCallback = 168;

        [DllImport(Library, EntryPoint = "SteamAPI_InitFlat", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int Init(byte* errorText);

        [DllImport(Library, EntryPoint = "SteamAPI_Shutdown", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void Shutdown();

        [DllImport(Library, EntryPoint = "SteamAPI_ManualDispatch_Init", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void TakeDispatch();

        [DllImport(Library, EntryPoint = "SteamAPI_GetHSteamPipe", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int Pipe();

        [DllImport(Library, EntryPoint = "SteamAPI_ManualDispatch_RunFrame", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void Pump(int pipe);

        [DllImport(Library, EntryPoint = "SteamAPI_ManualDispatch_GetNextCallback", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern byte Next(int pipe, Message* message);

        [DllImport(Library, EntryPoint = "SteamAPI_ManualDispatch_FreeLastCallback", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void Release(int pipe);

        [DllImport(Library, EntryPoint = "SteamAPI_SteamUser_v023", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern IntPtr User();

        [DllImport(Library, EntryPoint = "SteamAPI_ISteamUser_BLoggedOn", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern byte LoggedOn(IntPtr user);

        [DllImport(Library, EntryPoint = "SteamAPI_ISteamUser_GetAuthTicketForWebApi", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern uint AskWebApiTicket(IntPtr user, byte* identity);

        [DllImport(Library, EntryPoint = "SteamAPI_ISteamUser_CancelAuthTicket", ExactSpelling = true, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void DropTicket(IntPtr user, uint ticket);

        // One dispatched message as the library lays it out: whose it is, its number, its payload and the payload's size.
        [StructLayout(LayoutKind.Sequential, Pack = Pack)]
        internal struct Message
        {
            internal int Owner;
            internal int Number;
            internal IntPtr Payload;
            internal int PayloadBytes;
        }
    }
}
