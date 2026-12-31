// source: own, manual 04 "Device haptics"
using System.Collections.Generic;
using Jage.Native;

namespace Jage
{
    public enum HapticStatus { Ok, NotSupported, Off, InvalidRequest }
    public enum HapticKind { Impact, Selection, Notification, Vibrate }
    public enum HapticImpact { Light, Medium, Heavy }
    public enum HapticNotification { Success, Warning, Error }
    public enum HapticBackend { System, Null }

    /// <summary>One effect the null backend recorded: Style is the HapticImpact or HapticNotification as a number, Milliseconds a Vibrate's length.</summary>
    public readonly record struct HapticPlayed(HapticKind Kind, int Style, uint Milliseconds);

    /// <summary>The device's own haptics, a phone's vibrator or Taptic Engine, on Android and iOS (manual 04, "Device haptics"); elsewhere every call answers NotSupported and Reason says why. A controller rumbles through Gamepad.SetRumble. Unity: Handheld.Vibrate.</summary>
    public static unsafe class Haptics
    {
        public static bool Available => (State & Abi.JAGE_HAPTICS_AVAILABLE) != 0;
        /// <summary>The system's touch-feedback setting is off: every call answers Off and plays nothing.</summary>
        public static bool SettingOff => (State & Abi.JAGE_HAPTICS_SETTING_OFF) != 0;
        public static string Backend => Engine.Attached ? NativeText.Read(Abi.JAGE_HAPTICS_TEXT_BACKEND, Engine.Api->haptics_text_snapshot) : "none";
        public static string Reason => Engine.Attached ? NativeText.Read(Abi.JAGE_HAPTICS_TEXT_REASON, Engine.Api->haptics_text_snapshot) : "";

        public static void Select(HapticBackend backend)
        {
            if (Engine.Attached) Engine.Api->haptics_select(backend == HapticBackend.Null ? 1u : 0u);
        }

        /// <summary>A tap of the given strength: a button press, a landing, a stamp.</summary>
        public static HapticStatus Impact(HapticImpact strength = HapticImpact.Medium) => Play(Abi.JAGE_HAPTICS_IMPACT, (uint)strength, 0f);
        /// <summary>The light tick of a value that changed: a picker's step, a slider's notch.</summary>
        public static HapticStatus Selection() => Play(Abi.JAGE_HAPTICS_SELECTION, 0u, 0f);
        public static HapticStatus Notification(HapticNotification type) => Play(Abi.JAGE_HAPTICS_NOTIFICATION, (uint)type, 0f);
        /// <summary>A plain vibration of more than 0 and at most 5 seconds; Handheld.Vibrate's is about 0.4.</summary>
        public static HapticStatus Vibrate(float seconds = 0.4f) => Play(Abi.JAGE_HAPTICS_VIBRATE, 0u, seconds);

        public static class Null
        {
            /// <summary>Selected with Select(HapticBackend.Null): records what it is asked; forgets what it recorded.</summary>
            public static void Configure(bool available = true, bool settingOff = false, string? reason = null)
            {
                if (!Engine.Attached) return;
                uint flags = (available ? Abi.JAGE_HAPTICS_NULL_AVAILABLE : 0u) | (settingOff ? Abi.JAGE_HAPTICS_NULL_OFF : 0u);
                using var r = new Utf8(reason, stackalloc byte[256]);
                Engine.Api->haptics_null(flags, r.Ptr, r.Length);
            }

            /// <summary>The last 256 effects played while the null backend was selected, oldest first.</summary>
            public static IReadOnlyList<HapticPlayed> Played
            {
                get
                {
                    var list = new List<HapticPlayed>();
                    if (!Engine.Attached) return list;
                    uint kind = 0, style = 0, ms = 0;
                    uint count = Engine.Api->haptics_null_played(0u, &kind, &style, &ms);
                    for (uint i = 0; i < count; ++i)
                    {
                        if (i > 0) Engine.Api->haptics_null_played(i, &kind, &style, &ms);
                        list.Add(new HapticPlayed((HapticKind)kind, (int)style, ms));
                    }
                    return list;
                }
            }
        }

        private static uint State => Engine.Attached ? Engine.Api->haptics_state() : 0u;

        private static HapticStatus Play(uint kind, uint style, float seconds) =>
            Engine.Attached ? (HapticStatus)Engine.Api->haptics_play(kind, style, seconds) : HapticStatus.NotSupported;
    }
}
