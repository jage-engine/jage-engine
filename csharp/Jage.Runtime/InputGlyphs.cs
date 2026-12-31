// source: own, manual 13 "Input glyphs"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage.Input
{
    /// <summary>A control as a prompt shows it: value type, zero allocations to make, copy or compare (manual 22).</summary>
    public readonly struct InputGlyph : IEquatable<InputGlyph>
    {
        public InputGlyph(ushort id, InputDeviceClass deviceClass)
        {
            Id = id;
            Class = deviceClass;
        }

        public ushort Id { get; }
        public InputDeviceClass Class { get; }
        public bool IsEmpty => Id == 0;
        public string Name => Id == 0 ? "" : GlyphMap.NameOf(Id);
        public string Text => Id == 0 ? "" : InputGlyphCache.TextOf(Class, Id);

        public bool Equals(InputGlyph other) => Id == other.Id && Class == other.Class;
        public override bool Equals(object? obj) => obj is InputGlyph other && Equals(other);
        public override int GetHashCode() => (Id << 8) | (byte)Class;
        public static bool operator ==(InputGlyph a, InputGlyph b) => a.Equals(b);
        public static bool operator !=(InputGlyph a, InputGlyph b) => !a.Equals(b);
        public override string ToString() => IsEmpty ? "" : Name;
    }

    /// <summary>Handle on a ui::GlyphSet (manual 13, "Input glyphs"; manual 22).</summary>
    public sealed unsafe class InputGlyphSet
    {
        private static readonly Dictionary<string, InputGlyphSet> Builtins = new(StringComparer.Ordinal);

        public string Name { get; }
        internal ulong Handle { get; }

        private InputGlyphSet(string name, ulong handle)
        {
            Name = name;
            Handle = handle;
        }

        internal static readonly InputGlyphSet Empty = new("", 3);

        public static InputGlyphSet Builtin(string name)
        {
            if (string.IsNullOrEmpty(name)) throw new ArgumentException("unknown glyph set ", nameof(name));
            if (Builtins.TryGetValue(name, out var cached)) return cached;
            if (Encoding.UTF8.GetByteCount(name) > 64) throw new ArgumentException("unknown glyph set " + name, nameof(name));
            ulong h = 0;
            if (Engine.Attached && Services.Available(Abi.JAGE_SERVICE_UI))
            {
                Span<byte> buf = stackalloc byte[64];
                int n = Encoding.UTF8.GetBytes(name, buf);
                fixed (byte* p = buf) h = Engine.Api->input_glyph_set_builtin(p, (uint)n);
            }
            else if (name == "keyboard-mouse") h = 1;
            else if (name == "letters") h = 2;
            if (h == 0) throw new ArgumentException("unknown glyph set " + name, nameof(name));
            var set = new InputGlyphSet(name, h);
            Builtins[name] = set;
            return set;
        }
    }

    /// <summary>Registry of active glyph sets per device class (manual 22).</summary>
    public static unsafe class InputGlyphSets
    {
        // per device class, each unit's override in the order they were set; the last one is in use
        private static readonly List<(InputGlyphSet Set, Unit? Owner)>[] Overrides = CreateOverrides();

        private static List<(InputGlyphSet Set, Unit? Owner)>[] CreateOverrides()
        {
            var lists = new List<(InputGlyphSet Set, Unit? Owner)>[9];
            for (int i = 0; i < lists.Length; ++i) lists[i] = new List<(InputGlyphSet Set, Unit? Owner)>();
            return lists;
        }

        private static InputGlyphSet? InUse(int idx) => Overrides[idx].Count > 0 ? Overrides[idx][^1].Set : null;

        private static void Apply(int idx)
        {
            if (Engine.Attached && Services.Available(Abi.JAGE_SERVICE_UI))
                Engine.Api->input_glyph_set_use((uint)idx, 0, InUse(idx)?.Handle ?? 0);
            InputGlyphCache.ClearClass((InputDeviceClass)idx);
        }

        [CalledPerEvent] public static event Action? Changed;

        public static void Use(InputDeviceClass cls, InputGlyphSet? set)
        {
            int idx = (int)cls;
            if (idx < 0 || idx >= Overrides.Length) return;
            // the calling unit's override replaces its earlier one; null takes it back (every override when no unit is known)
            Unit? owner = Unit.Creating;
            Overrides[idx].RemoveAll(o => o.Owner == owner || (owner == null && set == null));
            if (set != null) Overrides[idx].Add((set, owner));
            Apply(idx);
            Raise();
        }

        // a leave changed a class's set in use: raised after the leaving game's handlers were dropped, so only the staying games hear it
        private static bool _changedByLeave;

        internal static void RaiseAfterLeave()
        {
            if (!_changedByLeave) return;
            _changedByLeave = false;
            Raise();
        }

        private static void Raise()
        {
            var handlers = Changed;
            if (handlers != null)
            {
                foreach (Delegate d in handlers.GetInvocationList())
                {
                    try
                    {
                        using var _ = GameHandlers.Scope(d);
                        ((Action)d)();
                    }
                    catch (Exception e) { Fault.Report("managed", "an InputGlyphSets.Changed handler threw", e); }
                }
            }
        }

        public static InputGlyphSet Current(InputDeviceClass cls)
        {
            int idx = (int)cls;
            if (idx >= 0 && idx < Overrides.Length && InUse(idx) is { } set) return set;
            return cls switch
            {
                InputDeviceClass.KeyboardMouse => InputGlyphSet.Builtin("keyboard-mouse"),
                InputDeviceClass.Touch or InputDeviceClass.None => InputGlyphSet.Empty,
                _ => InputGlyphSet.Builtin("letters"),
            };
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner) => Changed = GameHandlers.Drop(Changed, owner);

        internal static void ResetAll()
        {
            bool clearNative = Engine.Attached && Services.Available(Abi.JAGE_SERVICE_UI);
            for (int i = 0; i < Overrides.Length; ++i)
            {
                if (Overrides[i].Count > 0)
                {
                    Overrides[i].Clear();
                    if (clearNative) Engine.Api->input_glyph_set_use((uint)i, 0, 0);
                }
            }
            InputGlyphCache.ClearAll();
        }

        // the overrides one unit set go; the last one another game set is in use again, else the built-in set
        internal static void Release(Unit unit)
        {
            for (int i = 0; i < Overrides.Length; ++i)
            {
                InputGlyphSet? before = InUse(i);
                if (Overrides[i].RemoveAll(o => unit.Owns(o.Owner)) == 0 || ReferenceEquals(before, InUse(i))) continue;
                Apply(i);
                _changedByLeave = true;
            }
        }
    }

    internal static unsafe class InputGlyphCache
    {
        private static readonly string?[][] Cache = CreateCache();
        private static int _layoutVersion = -1;
        private static ulong _kbLabelEpoch = ulong.MaxValue;

        private static string?[][] CreateCache()
        {
            var rows = new string?[9][];
            for (int i = 0; i < rows.Length; ++i) rows[i] = new string?[(int)Abi.JAGE_GLYPH_COUNT];
            return rows;
        }

        internal static void ClearClass(InputDeviceClass cls)
        {
            int idx = (int)cls;
            if (idx >= 0 && idx < Cache.Length) Array.Clear(Cache[idx], 0, Cache[idx].Length);
        }

        internal static void ClearKeyboard()
        {
            Array.Clear(Cache[(int)InputDeviceClass.KeyboardMouse], 0, Cache[(int)InputDeviceClass.KeyboardMouse].Length);
        }

        internal static void ClearAll()
        {
            for (int i = 0; i < Cache.Length; ++i) Array.Clear(Cache[i], 0, Cache[i].Length);
            _layoutVersion = -1;
            _kbLabelEpoch = ulong.MaxValue;
        }

        internal static string TextOf(InputDeviceClass cls, ushort id)
        {
            int ci = (int)cls;
            if (ci < 0 || ci >= Cache.Length || id >= Abi.JAGE_GLYPH_COUNT) return "";
            if (cls == InputDeviceClass.KeyboardMouse && Engine.Attached && Services.Available(Abi.JAGE_SERVICE_INPUT))
            {
                int lv = Keyboard.Current.LayoutVersion;
                ulong ke = Engine.Api->input_device_state(Abi.JAGE_DEVICE_KEY_LABEL_EPOCH);
                if (lv != _layoutVersion || ke != _kbLabelEpoch)
                {
                    _layoutVersion = lv;
                    _kbLabelEpoch = ke;
                    ClearKeyboard();
                }
            }
            string? cached = Cache[ci][id];
            if (cached != null) return cached;
            string text = "";
            if (Engine.Attached && Services.Available(Abi.JAGE_SERVICE_UI))
            {
                byte* buf = stackalloc byte[64];
                uint len = Engine.Api->input_glyph_text((uint)cls, id, buf, 64);
                if (len > 0) text = Encoding.UTF8.GetString(buf, (int)Math.Min(len, 64u));
                if (cls == InputDeviceClass.KeyboardMouse && Services.Available(Abi.JAGE_SERVICE_INPUT))
                    _kbLabelEpoch = Engine.Api->input_device_state(Abi.JAGE_DEVICE_KEY_LABEL_EPOCH);
            }
            Cache[ci][id] = text;
            return text;
        }
    }

    internal static unsafe class GlyphMap
    {
        private static readonly string[] Names = BuildNames();
        private static readonly Dictionary<uint, ushort> NativeCodeToId = new();
        private static readonly string?[] NativeNames = new string?[64];

        private static string[] BuildNames()
        {
            var a = new string[(int)Abi.JAGE_GLYPH_COUNT];
            a[(int)Key.Space] = "key/space";
            a[(int)Key.Apostrophe] = "key/quote";
            a[(int)Key.Comma] = "key/comma";
            a[(int)Key.Minus] = "key/minus";
            a[(int)Key.Period] = "key/period";
            a[(int)Key.Slash] = "key/slash";
            for (int i = 0; i <= 9; ++i) a[(int)Key.D0 + i] = "key/" + (char)('0' + i);
            a[(int)Key.Semicolon] = "key/semicolon";
            a[(int)Key.Equal] = "key/equals";
            for (int i = 0; i < 26; ++i) a[(int)Key.A + i] = "key/" + (char)('a' + i);
            a[(int)Key.LeftBracket] = "key/left-bracket";
            a[(int)Key.Backslash] = "key/backslash";
            a[(int)Key.RightBracket] = "key/right-bracket";
            a[(int)Key.GraveAccent] = "key/backquote";
            a[(int)Key.Escape] = "key/escape";
            a[(int)Key.Enter] = "key/enter";
            a[(int)Key.Tab] = "key/tab";
            a[(int)Key.Backspace] = "key/backspace";
            a[(int)Key.Insert] = "key/insert";
            a[(int)Key.Delete] = "key/delete";
            a[(int)Key.Right] = "key/right";
            a[(int)Key.Left] = "key/left";
            a[(int)Key.Down] = "key/down";
            a[(int)Key.Up] = "key/up";
            a[(int)Key.PageUp] = "key/page-up";
            a[(int)Key.PageDown] = "key/page-down";
            a[(int)Key.Home] = "key/home";
            a[(int)Key.End] = "key/end";
            a[(int)Key.CapsLock] = "key/caps-lock";
            a[(int)Key.ScrollLock] = "key/scroll-lock";
            a[(int)Key.NumLock] = "key/num-lock";
            a[(int)Key.PrintScreen] = "key/print-screen";
            a[(int)Key.Pause] = "key/pause";
            for (int i = 0; i < 20; ++i) a[(int)Key.F1 + i] = "key/f" + (i + 1).ToString(CultureInfo.InvariantCulture);
            for (int i = 0; i <= 9; ++i) a[(int)Key.Kp0 + i] = "key/numpad-" + (char)('0' + i);
            a[(int)Key.KpDecimal] = "key/numpad-period";
            a[(int)Key.KpDivide] = "key/numpad-divide";
            a[(int)Key.KpMultiply] = "key/numpad-multiply";
            a[(int)Key.KpSubtract] = "key/numpad-minus";
            a[(int)Key.KpAdd] = "key/numpad-plus";
            a[(int)Key.KpEnter] = "key/numpad-enter";
            a[(int)Key.KpEqual] = "key/numpad-equals";
            a[(int)Key.LeftShift] = "key/left-shift";
            a[(int)Key.LeftControl] = "key/left-ctrl";
            a[(int)Key.LeftAlt] = "key/left-alt";
            a[(int)Key.LeftSuper] = "key/left-super";
            a[(int)Key.RightShift] = "key/right-shift";
            a[(int)Key.RightControl] = "key/right-ctrl";
            a[(int)Key.RightAlt] = "key/right-alt";
            a[(int)Key.RightSuper] = "key/right-super";
            a[(int)Key.Menu] = "key/menu";

            a[(int)Abi.JAGE_GLYPH_MOUSE_LEFT] = "mouse/left";
            a[(int)Abi.JAGE_GLYPH_MOUSE_RIGHT] = "mouse/right";
            a[(int)Abi.JAGE_GLYPH_MOUSE_MIDDLE] = "mouse/middle";
            a[(int)Abi.JAGE_GLYPH_MOUSE_BACK] = "mouse/back";
            a[(int)Abi.JAGE_GLYPH_MOUSE_FORWARD] = "mouse/forward";
            a[(int)Abi.JAGE_GLYPH_MOUSE_MOVE] = "mouse/move";
            a[(int)Abi.JAGE_GLYPH_MOUSE_MOVE_X] = "mouse/move-x";
            a[(int)Abi.JAGE_GLYPH_MOUSE_MOVE_Y] = "mouse/move-y";
            a[(int)Abi.JAGE_GLYPH_MOUSE_WHEEL] = "mouse/wheel";
            a[(int)Abi.JAGE_GLYPH_MOUSE_WHEEL_X] = "mouse/wheel-x";

            a[(int)Abi.JAGE_GLYPH_PAD_SOUTH] = "pad/south";
            a[(int)Abi.JAGE_GLYPH_PAD_EAST] = "pad/east";
            a[(int)Abi.JAGE_GLYPH_PAD_WEST] = "pad/west";
            a[(int)Abi.JAGE_GLYPH_PAD_NORTH] = "pad/north";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_SHOULDER] = "pad/left-shoulder";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_SHOULDER] = "pad/right-shoulder";
            a[(int)Abi.JAGE_GLYPH_PAD_BACK] = "pad/back";
            a[(int)Abi.JAGE_GLYPH_PAD_START] = "pad/start";
            a[(int)Abi.JAGE_GLYPH_PAD_GUIDE] = "pad/guide";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_PRESS] = "pad/left-stick-press";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_PRESS] = "pad/right-stick-press";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_UP] = "pad/dpad/up";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_RIGHT] = "pad/dpad/right";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_DOWN] = "pad/dpad/down";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_LEFT] = "pad/dpad/left";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD] = "pad/dpad";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_X] = "pad/dpad/x";
            a[(int)Abi.JAGE_GLYPH_PAD_DPAD_Y] = "pad/dpad/y";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_TRIGGER] = "pad/left-trigger";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_TRIGGER] = "pad/right-trigger";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK] = "pad/left-stick";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_X] = "pad/left-stick/x";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_Y] = "pad/left-stick/y";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_UP] = "pad/left-stick/up";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_DOWN] = "pad/left-stick/down";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_LEFT] = "pad/left-stick/left";
            a[(int)Abi.JAGE_GLYPH_PAD_LEFT_STICK_RIGHT] = "pad/left-stick/right";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK] = "pad/right-stick";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_X] = "pad/right-stick/x";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_Y] = "pad/right-stick/y";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_UP] = "pad/right-stick/up";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_DOWN] = "pad/right-stick/down";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_LEFT] = "pad/right-stick/left";
            a[(int)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_RIGHT] = "pad/right-stick/right";

            a[(int)Abi.JAGE_GLYPH_TOUCH_TAP] = "touch/tap";
            a[(int)Abi.JAGE_GLYPH_TOUCH_HOLD] = "touch/hold";
            a[(int)Abi.JAGE_GLYPH_TOUCH_DRAG] = "touch/drag";
            return a;
        }

        internal static string NameOf(ushort id)
        {
            if (id >= Abi.JAGE_GLYPH_NATIVE_KEY_FIRST && id < Abi.JAGE_GLYPH_COUNT)
                return NativeNames[id - Abi.JAGE_GLYPH_NATIVE_KEY_FIRST] ?? "";
            return id < Names.Length ? Names[id] ?? "" : "";
        }

        internal static ushort NativeKeyId(uint code)
        {
            if (code == 0) return 0;
            if (NativeCodeToId.TryGetValue(code, out ushort cached)) return cached;
            if (!Engine.Attached || !Services.Available(Abi.JAGE_SERVICE_UI)) return 0;
            uint id = Engine.Api->input_glyph_native_key(code);
            if (id < Abi.JAGE_GLYPH_NATIVE_KEY_FIRST || id >= Abi.JAGE_GLYPH_COUNT) return 0;
            ushort u = (ushort)id;
            NativeCodeToId[code] = u;
            NativeNames[u - Abi.JAGE_GLYPH_NATIVE_KEY_FIRST] = "key/native/" + code.ToString(CultureInfo.InvariantCulture);
            return u;
        }

        internal static ushort IdOfPadButton(GamepadButton b) => b switch
        {
            GamepadButton.South => (ushort)Abi.JAGE_GLYPH_PAD_SOUTH,
            GamepadButton.East => (ushort)Abi.JAGE_GLYPH_PAD_EAST,
            GamepadButton.West => (ushort)Abi.JAGE_GLYPH_PAD_WEST,
            GamepadButton.North => (ushort)Abi.JAGE_GLYPH_PAD_NORTH,
            GamepadButton.LeftShoulder => (ushort)Abi.JAGE_GLYPH_PAD_LEFT_SHOULDER,
            GamepadButton.RightShoulder => (ushort)Abi.JAGE_GLYPH_PAD_RIGHT_SHOULDER,
            GamepadButton.Back => (ushort)Abi.JAGE_GLYPH_PAD_BACK,
            GamepadButton.Start => (ushort)Abi.JAGE_GLYPH_PAD_START,
            GamepadButton.Guide => (ushort)Abi.JAGE_GLYPH_PAD_GUIDE,
            GamepadButton.LeftStick => (ushort)Abi.JAGE_GLYPH_PAD_LEFT_STICK_PRESS,
            GamepadButton.RightStick => (ushort)Abi.JAGE_GLYPH_PAD_RIGHT_STICK_PRESS,
            GamepadButton.DpadUp => (ushort)Abi.JAGE_GLYPH_PAD_DPAD_UP,
            GamepadButton.DpadRight => (ushort)Abi.JAGE_GLYPH_PAD_DPAD_RIGHT,
            GamepadButton.DpadDown => (ushort)Abi.JAGE_GLYPH_PAD_DPAD_DOWN,
            GamepadButton.DpadLeft => (ushort)Abi.JAGE_GLYPH_PAD_DPAD_LEFT,
            _ => 0,
        };

        internal static ushort IdOf(in ControlKey key) => (ControlKeyKind)key.Kind switch
        {
            ControlKeyKind.Key => key.Code >= 1 && key.Code < (uint)Key.Count ? (ushort)(Abi.JAGE_GLYPH_KEY_FIRST + key.Code - 1) : (ushort)0,
            ControlKeyKind.NativeKey => NativeKeyId(key.Code),
            ControlKeyKind.EitherKey => key.Code switch
            {
                0 => (ushort)(Abi.JAGE_GLYPH_KEY_FIRST + (uint)Key.LeftShift - 1),
                1 => (ushort)(Abi.JAGE_GLYPH_KEY_FIRST + (uint)Key.LeftControl - 1),
                _ => (ushort)(Abi.JAGE_GLYPH_KEY_FIRST + (uint)Key.LeftAlt - 1),
            },
            ControlKeyKind.MouseButton => key.Code < 5 ? (ushort)(Abi.JAGE_GLYPH_MOUSE_LEFT + key.Code) : (ushort)0,
            ControlKeyKind.MouseAxis => key.Code switch
            {
                0 => (ushort)Abi.JAGE_GLYPH_MOUSE_MOVE_X,
                1 => (ushort)Abi.JAGE_GLYPH_MOUSE_MOVE_Y,
                2 => (ushort)Abi.JAGE_GLYPH_MOUSE_WHEEL_X,
                _ => (ushort)Abi.JAGE_GLYPH_MOUSE_WHEEL,
            },
            ControlKeyKind.PadButton => IdOfPadButton((GamepadButton)key.Code),
            ControlKeyKind.PadTrigger => (ushort)(key.Code == 0 ? Abi.JAGE_GLYPH_PAD_LEFT_TRIGGER : Abi.JAGE_GLYPH_PAD_RIGHT_TRIGGER),
            ControlKeyKind.PadStick => key.Part < 6
                ? (ushort)((key.Code == 0 ? Abi.JAGE_GLYPH_PAD_LEFT_STICK_X : Abi.JAGE_GLYPH_PAD_RIGHT_STICK_X) + key.Part)
                : (ushort)(key.Code == 0 ? Abi.JAGE_GLYPH_PAD_LEFT_STICK : Abi.JAGE_GLYPH_PAD_RIGHT_STICK),
            _ => 0,
        };
    }
}
