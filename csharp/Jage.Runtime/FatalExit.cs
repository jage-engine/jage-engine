// source: own, manual 22 "Faults"
using System;
using System.Text;
using Jage.Native;

namespace Jage;

/// <summary>Ends a game through the player, with a reason the player can act on.</summary>
public static unsafe class FatalExit
{
    /// <summary>Request the first fatal error. The host shows it and runs the ending handlers on the game thread.</summary>
    public static bool Show(string kind, string detail = "")
    {
        if (!Engine.Attached || string.IsNullOrEmpty(kind) || kind.Contains(':')) return false;
        using var request = new Utf8(string.IsNullOrEmpty(detail) ? kind : kind + ":" + detail, stackalloc byte[256]);
        return Engine.Api->fatal_exit(request.Ptr, request.Length) == 1;
    }

    /// <summary>The previous desktop session stopped without a clean exit.</summary>
    public static string PreviousNotice => Call("previous");
    public static void DismissPrevious() => Call("dismiss");

    internal static string Call(string operation, string data = "")
    {
        if (!Engine.Attached) return "";
        Span<byte> name = stackalloc byte[64];
        using var input = new Utf8(data, stackalloc byte[256]);
        byte* output = stackalloc byte[8192];
        uint size = Engine.Api->player_privacy(Text.Utf8Z(operation, name), input.Ptr, input.Length, output, 8192);
        return Encoding.UTF8.GetString(output, (int)size);
    }
}
