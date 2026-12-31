// source: own, manual 29 "Play in the local network"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Net;
using System.Net.Sockets;
using System.Text;
using Jage.Native;

namespace Jage
{
    /// <summary>How a join by code stands (Sessions.LanJoin). WrongCode and everything after it ended the join; the player may try again in the same world.</summary>
    public enum LanJoinState : uint
    {
        None, Asking, Connecting, Joined,
        /// <summary>The host refused the six digits.</summary>
        WrongCode,
        /// <summary>Nothing answered at the address: no host, another network, or a firewall between the two.</summary>
        NoAnswer,
        /// <summary>The host runs another version of the game or of the engine; NetWorlds.VersionRefusalText has the details when the game's version differs.</summary>
        OtherVersion,
        Full,
        /// <summary>The host answers and takes no code for the moment, as after wrong ones: try again a little later.</summary>
        Waits,
        /// <summary>The game on the host did not admit the player.</summary>
        Refused,
        /// <summary>The connection ended for another reason, or after the player was in the game; NetConnection.reason names it.</summary>
        Closed
    }

    /// <summary>A game of the local network: the name its host gave it, the address it answers at, and its players.</summary>
    public sealed record LanGame(string Name, string Address, int Players, int MostPlayers)
    {
        /// <summary>The port of ServerSettings.DiscoveryPort when it is zero.</summary>
        public const ushort DefaultDiscoveryPort = 47800;

        /// <summary>The game at an address a player typed, for a network a search does not reach: 10.0.0.5, or 10.0.0.5:47801 for a host with a DiscoveryPort of its own; null when the text is no such address. Its name and players are not known.</summary>
        public static LanGame? At(string? address)
        {
            string text = (address ?? "").Trim();
            ushort port = DefaultDiscoveryPort;
            if (text.IndexOf(':') is var colon and >= 0)
            {
                if (!ushort.TryParse(text.AsSpan(colon + 1), NumberStyles.None, CultureInfo.InvariantCulture, out port) || port == 0) return null;
                text = text.Substring(0, colon);
            }
            // "5" is a whole address to the parser
            if (text.Split('.').Length != 4 || !IPAddress.TryParse(text, out IPAddress? ip) || ip.AddressFamily != AddressFamily.InterNetwork) return null;
            return new LanGame("", ip + ":" + port.ToString(CultureInfo.InvariantCulture), 0, 0);
        }
    }

    /// <summary>A search for games of the local network (Sessions.FindLan): read Games while it runs and once after it.</summary>
    public sealed unsafe class LanSearch
    {
        private ulong _handle;
        private uint _seen;
        private LanGame[] _games = Array.Empty<LanGame>();

        internal LanSearch(ulong handle) { _handle = handle; }

        /// <summary>False once the search has ended, was cancelled or did not start.</summary>
        public bool Running { get { Read(); return _handle != 0; } }

        /// <summary>The games that answered so far, a host once; a new list when one came or changed.</summary>
        public IReadOnlyList<LanGame> Games { get { Read(); return _games; } }

        /// <summary>Ends the search; the games it found stay.</summary>
        public void Cancel()
        {
            Read();
            End();
        }

        private void Read()
        {
            if (_handle == 0) return;
            if (!Engine.Attached) { _handle = 0; return; }
            uint state = Engine.Api->net_lan_search_state(_handle);
            if (state >> 1 != _seen)
            {
                _seen = state >> 1;
                void* data = null;
                ulong size = Engine.Api->net_lan_search_games(_handle, &data);
                _games = Decoded(NativeData.Take<byte>(data, size));
            }
            if ((state & 1) == 0) End();
        }

        private void End()
        {
            if (_handle != 0 && Engine.Attached) Engine.Api->net_lan_search_end(_handle);
            _handle = 0;
        }

        private static LanGame[] Decoded(byte[] bytes)
        {
            var games = new List<LanGame>();
            for (int at = 0; at + 8 <= bytes.Length;)
            {
                int name = BitConverter.ToUInt16(bytes, at + 4), address = BitConverter.ToUInt16(bytes, at + 6);
                games.Add(new LanGame(Shown(Encoding.UTF8.GetString(bytes, at + 8, name)), Encoding.UTF8.GetString(bytes, at + 8 + name, address), BitConverter.ToUInt16(bytes, at), BitConverter.ToUInt16(bytes, at + 2)));
                at += 8 + name + address;
            }
            return games.ToArray();
        }

        // a name comes from another machine: it stays on one line
        private static string Shown(string name)
        {
            var text = new StringBuilder(name.Length);
            foreach (char c in name)
                if (!char.IsControl(c)) text.Append(c);
            return text.ToString();
        }
    }
}
