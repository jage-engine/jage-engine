using Jage.Audio;
using Jage.UI;
using Display = Jage.UI.Display;

namespace Jage.Framework;

/// <summary>A HUD label for the local player (zero) or a remote connection. Refresh after VoiceChat.Frame.</summary>
public sealed class SpeakingIndicator : Label
{
    public SpeakingIndicator(string caption, int player = 0) : base(caption)
    {
        Player = player;
        SetSpeaking(false);
    }

    public int Player { get; set; }
    public void Refresh(World client) => SetSpeaking(VoiceChat.Speaking(client, Player));
    public void SetSpeaking(bool speaking) => Style.Display = speaking ? Display.Flex : Display.None;
}
