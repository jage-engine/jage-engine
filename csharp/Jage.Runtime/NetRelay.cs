// source: own, manual 22 "Relay provider ABI"
using System;
using Jage.Native;

namespace Jage;

public enum NetRoute { Closed, Relay, Direct }

/// <summary>Game-thread bridge from authenticated provider messages to a network world.</summary>
public static unsafe class NetRelay
{
    public const int GrantBytes = 1024;
    public const int DatagramBytes = 1200;

    public static bool Listen(World server, ulong self) => Engine.Api->net_relay_listen(server.Checked, self) != 0;

    /// <summary>Call once after positive authentication. Return the grant privately to this peer.</summary>
    public static bool Grant(World server, ulong peer, Span<byte> token)
    {
        fixed (byte* p = token) return Engine.Api->net_relay_grant(server.Checked, peer, p, (uint)token.Length) != 0;
    }

    public static bool Connect(World client, ulong self, ulong owner, ReadOnlySpan<byte> token)
    {
        if (!Engine.Attached || Engine.Api->net_join(client.Checked) == 0) return false;
        fixed (byte* p = token) return Engine.Api->net_relay_connect(client.Checked, self, owner, p, (uint)token.Length) != 0;
    }

    public static bool Feed(World world, ulong peer, ReadOnlySpan<byte> datagram)
    {
        fixed (byte* p = datagram) return Engine.Api->net_relay_feed(world.Checked, peer, p, (uint)datagram.Length) != 0;
    }

    public static int Take(World world, out ulong peer, Span<byte> datagram)
    {
        peer = 0;
        fixed (ulong* id = &peer)
        fixed (byte* p = datagram) return (int)Engine.Api->net_relay_take(world.Checked, id, p, (uint)datagram.Length);
    }

    public static bool Measure(World world, ulong peer, int pingMs, int lossPpm, uint pop) =>
        Engine.Api->net_relay_quality(world.Checked, peer, pingMs, lossPpm, pop) != 0;

    /// <summary>The provider's two native functions, callable from any thread: with them the connections outlive a game thread that stands (manual 25). Set them after Listen or Connect; two nulls end it before the provider closes. False without a relay.</summary>
    public static bool Exchange(World world, delegate* unmanaged<void*, ulong*, byte*, uint, uint> receive, delegate* unmanaged<void*, ulong, byte*, uint, void> send, void* context) =>
        Engine.Api->net_relay_exchange(world.Checked, receive, send, context) != 0;

    /// <summary>Bind the host endpoint or try it on a client before the first update. Zero leaves the relay in use.</summary>
    public static uint DirectUdp(World world, string endpoint)
    {
        if (string.IsNullOrEmpty(endpoint) || endpoint.Length > 64) return 0;
        Span<byte> bytes = stackalloc byte[64];
        if (!System.Text.Encoding.UTF8.TryGetBytes(endpoint, bytes, out int size)) return 0;
        fixed (byte* p = bytes) return Engine.Api->net_relay_udp(world.Checked, p, (uint)size);
    }

    public static NetRoute Route(World world, ulong peer) => (NetRoute)Engine.Api->net_relay_route(world.Checked, peer);

    public static void Revoke(World world, ulong peer) => Engine.Api->net_relay_revoke(world.Checked, peer);
}
