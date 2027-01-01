// source: own, manual 22 "Input"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage.Input
{
    /// <summary>The platform's key codes (chapter 04, window.hpp): the same values the engine reports.</summary>
    public enum Key
    {
        None = 0, Space, Apostrophe, Comma, Minus, Period, Slash, D0, D1, D2, D3, D4, D5, D6, D7, D8, D9,
        Semicolon, Equal, A, B, C, D, E, F, G, H, I, J, K, L, M, N, O, P, Q, R, S, T, U, V, W, X, Y, Z,
        LeftBracket, Backslash, RightBracket, GraveAccent, Escape, Enter, Tab, Backspace, Insert, Delete,
        Right, Left, Down, Up, PageUp, PageDown, Home, End, CapsLock, ScrollLock, NumLock, PrintScreen, Pause,
        F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13, F14, F15, F16, F17, F18, F19, F20,
        Kp0, Kp1, Kp2, Kp3, Kp4, Kp5, Kp6, Kp7, Kp8, Kp9, KpDecimal, KpDivide, KpMultiply, KpSubtract, KpAdd, KpEnter, KpEqual,
        LeftShift, LeftControl, LeftAlt, LeftSuper, RightShift, RightControl, RightAlt, RightSuper, Menu, Count,
    }

    public enum MouseButton : byte { Left = 0, Right = 1, Middle = 2, Back = 3, Forward = 4 }

    /// <summary>The platform's gamepad buttons (bit i of a button mask is button i).</summary>
    public enum GamepadButton : byte { South, East, West, North, LeftShoulder, RightShoulder, Back, Start, Guide, LeftStick, RightStick, DpadUp, DpadRight, DpadDown, DpadLeft }

    /// <summary>A button of a device: down now, and the edges of the current input frame (a poll of the platform's events).</summary>
    public abstract class InputButton
    {
        public abstract bool IsPressed { get; }
        public abstract bool WasPressed { get; }
        public abstract bool WasReleased { get; }
        public float Value => IsPressed ? 1f : 0f;
        /// <summary>the control's name on its device ("space", "buttonSouth", "dpad/up"), its path ("/Keyboard/space") and what a player reads on it</summary>
        public string Name { get; internal set; } = "";
        public virtual string Path => "";
        public virtual string DisplayName => Name;
        public virtual InputGlyph Glyph => default;
    }

    public sealed unsafe class KeyButton : InputButton
    {
        public Key Key { get; }
        internal KeyButton(Key key) { Key = key; Name = ControlNames.OfKey(key); }
        public override bool IsPressed => Engine.Attached && Engine.Api->input_key((uint)Key, Abi.JAGE_INPUT_DOWN) != 0;
        public override bool WasPressed => Engine.Attached && Engine.Api->input_key((uint)Key, Abi.JAGE_INPUT_PRESSED) != 0;
        public override bool WasReleased => Engine.Attached && Engine.Api->input_key((uint)Key, Abi.JAGE_INPUT_RELEASED) != 0;
        public override string Path => "/Keyboard/" + Name;
        public override InputGlyph Glyph => Key > Key.None && Key < Key.Count
            ? new InputGlyph((ushort)(Abi.JAGE_GLYPH_KEY_FIRST + (uint)Key - 1), InputDeviceClass.KeyboardMouse)
            : default;
        /// <summary>the label of the current keyboard layout ("Z" on the Y key of a German layout); the same string while the label's bytes stay: 0 bytes a read, main thread</summary>
        public override string DisplayName
        {
            get
            {
                if (!Engine.Attached) return Name;
                byte* b = stackalloc byte[LabelBytes];
                int n = (int)Math.Min(Engine.Api->input_key_label((uint)Key, b, LabelBytes), (uint)LabelBytes);
                if (n == 0) return Name;
                var now = new ReadOnlySpan<byte>(b, n);
                if (_label != null && now.SequenceEqual(_labelBytes.AsSpan(0, _labelLength))) return _label;
                now.CopyTo(_labelBytes);
                _labelLength = n;
                return _label = Encoding.UTF8.GetString(now);
            }
        }
        private const int LabelBytes = 64;
        private readonly byte[] _labelBytes = new byte[LabelBytes];
        private int _labelLength;
        private string? _label;
    }

    /// <summary>A key by the platform's own code (Android's KeyEvent code), also one Key does not name, such as a device's programmable key.</summary>
    public sealed unsafe class NativeKeyButton : InputButton
    {
        private ushort _glyphId;
        public uint Code { get; }
        internal NativeKeyButton(uint code) { Code = code; Name = "native" + code.ToString(System.Globalization.CultureInfo.InvariantCulture); }
        public override bool IsPressed => Engine.Attached && Engine.Api->input_native_key(Code, Abi.JAGE_INPUT_DOWN) != 0;
        public override bool WasPressed => Engine.Attached && Engine.Api->input_native_key(Code, Abi.JAGE_INPUT_PRESSED) != 0;
        public override bool WasReleased => Engine.Attached && Engine.Api->input_native_key(Code, Abi.JAGE_INPUT_RELEASED) != 0;
        public override string Path => "/Keyboard/" + Name;
        public override string DisplayName => "Key " + Code.ToString(System.Globalization.CultureInfo.InvariantCulture);
        public override InputGlyph Glyph
        {
            get
            {
                if (_glyphId == 0) _glyphId = GlyphMap.NativeKeyId(Code);
                return new InputGlyph(_glyphId, InputDeviceClass.KeyboardMouse);
            }
        }
    }

    /// <summary>Either of two keys (the left and right Shift, Control, Alt).</summary>
    public sealed class EitherKey : InputButton
    {
        private readonly KeyButton _a, _b;
        internal EitherKey(KeyButton a, KeyButton b, string name) { _a = a; _b = b; Name = name; }
        public override string Path => "/Keyboard/" + Name;
        public override bool IsPressed => _a.IsPressed || _b.IsPressed;
        /// <summary>went down while the other was not already held</summary>
        public override bool WasPressed => (_a.WasPressed && !(_b.IsPressed && !_b.WasPressed)) || (_b.WasPressed && !(_a.IsPressed && !_a.WasPressed));
        public override bool WasReleased => (_a.WasReleased || _b.WasReleased) && !IsPressed;
        public override InputGlyph Glyph => _a.Glyph;
    }

    public sealed class Keyboard
    {
        private static Keyboard? _current;
        private readonly KeyButton[] _keys = new KeyButton[(int)Key.Count];
        private bool _virtual;

        private Keyboard()
        {
            for (int i = 0; i < _keys.Length; ++i) _keys[i] = new KeyButton((Key)i);
            Shift = new EitherKey(_keys[(int)Key.LeftShift], _keys[(int)Key.RightShift], "shift");
            Ctrl = new EitherKey(_keys[(int)Key.LeftControl], _keys[(int)Key.RightControl], "ctrl");
            Alt = new EitherKey(_keys[(int)Key.LeftAlt], _keys[(int)Key.RightAlt], "alt");
            Services.FrameEnded += _ => RaiseText();
            Services.FrameEnded += _ => { if (WasUpdated) LastUpdateTime = InputClock.Now; };
        }

        public string Path => "/Keyboard";
        public int DeviceId => 1;
        /// <summary>What is typed goes to a screen panel: a text field has the focus, or a dropdown or a number pad is open. Input actions leave their keys alone then (InputActionMap.ReadsWhileTyping); one answer per input frame.</summary>
        public static unsafe bool TextEntry
        {
            get
            {
                long now = ((long)InputClock.Frame << 32) | (uint)InputClock.Polls;
                if (now == _textEntryAt) return _textEntry;
                _textEntryAt = now;
                return _textEntry = Services.Available(Abi.JAGE_SERVICE_INPUT) && Engine.Api->input_key(0, Abi.JAGE_INPUT_TEXT_ENTRY) != 0;
            }
        }
        private static long _textEntryAt = -1;
        private static bool _textEntry;
        /// <summary>seconds on the input clock when a key last went down or up</summary>
        public double LastUpdateTime { get; private set; }

        /// <summary>every key, in key code order</summary>
        public IEnumerable<KeyButton> AllKeys
        {
            get { for (int i = 1; i < _keys.Length; ++i) yield return _keys[i]; }
        }

        /// <summary>a key or a modifier pair by control name ("space", "1", "numpadEnter", "leftCtrl", "shift"), null when the keyboard has none</summary>
        public InputButton? Control(string name)
        {
            switch (name)
            {
                case "shift": return Shift;
                case "ctrl": return Ctrl;
                case "alt": return Alt;
            }
            if (name.Length >= 7 && name.Length <= 16 && name.StartsWith("native", StringComparison.Ordinal))
            {
                bool digits = true;
                for (int i = 6; i < name.Length; ++i)
                    if (name[i] < '0' || name[i] > '9') { digits = false; break; }
                if (digits && uint.TryParse(name.AsSpan(6), System.Globalization.NumberStyles.None, System.Globalization.CultureInfo.InvariantCulture, out uint code))
                    return NativeKey(code);
            }
            var key = ControlNames.KeyOf(name);
            return key == Key.None ? null : this[key];
        }

        /// <summary>the current keyboard layout's id; it changes when the player switches layouts. The same string while it stays: 0 bytes a call, main thread</summary>
        public string Layout
        {
            get
            {
                Refresh();
                return _layout;
            }
        }

        /// <summary>moves with every change of Layout: per-frame code compares it instead of the text</summary>
        public int LayoutVersion
        {
            get
            {
                Refresh();
                return _layoutVersion;
            }
        }

        private const int LayoutBytes = 128;
        private readonly byte[] _layoutBytes = new byte[LayoutBytes];
        private int _layoutLength = -1;
        private string _layout = "";
        private int _layoutVersion;

        private unsafe void Refresh()
        {
            if (!Engine.Attached) return;
            byte* b = stackalloc byte[LayoutBytes];
            int n = (int)Math.Min(Engine.Api->input_keyboard_layout(b, LayoutBytes), (uint)LayoutBytes);
            var now = new ReadOnlySpan<byte>(b, n);
            if (n == _layoutLength && now.SequenceEqual(_layoutBytes.AsSpan(0, n))) return;
            now.CopyTo(_layoutBytes);
            _layoutLength = n;
            _layout = Encoding.UTF8.GetString(now);
            ++_layoutVersion;
        }

        /// <summary>The keyboard: one per process, every physical keyboard and the injected one feed it.</summary>
        public static Keyboard Current => _current ??= new Keyboard();
        internal static void DropGameHandlers(AssemblyLoadContext? owner) { if (_current != null) _current.TextInput = GameHandlers.Drop(_current.TextInput, owner); }

        public KeyButton this[Key key] => _keys[(int)key < _keys.Length ? (int)key : 0];
        /// <summary>A key by the platform's own code (Android: 1015 for a programmable key the Key values do not name).</summary>
        public NativeKeyButton NativeKey(uint code)
        {
            if (!_native.TryGetValue(code, out var button)) _native[code] = button = new NativeKeyButton(code);
            return button;
        }
        private readonly Dictionary<uint, NativeKeyButton> _native = new();
        public InputButton Shift { get; }
        public InputButton Ctrl { get; }
        public InputButton Alt { get; }

        /// <summary>A key went down or up in the current input frame.</summary>
        public unsafe bool WasUpdated => Engine.Attached && (Engine.Api->input_key(0, Abi.JAGE_INPUT_PRESSED) != 0 || Engine.Api->input_key(0, Abi.JAGE_INPUT_RELEASED) != 0);

        /// <summary>The key a character or a key name stands for ("t", "1", "Escape"), null when none.</summary>
        public unsafe KeyButton? KeyNamed(string name)
        {
            if (!Engine.Attached) return null;
            using var n = new Utf8(name, stackalloc byte[64]);
            uint k = Engine.Api->input_key_named(n.Ptr, n.Length);
            return k == 0 ? null : this[(Key)k];
        }

        /// <summary>Characters typed in the frame, raised at the frame's end.</summary>
        [CalledPerEvent] public event Action<char>? TextInput;

        private void RaiseText()
        {
            if (TextInput == null) return;
            string typed = Input.Text;
            foreach (char c in typed) GameHandlers.Invoke(TextInput, c);
        }

        /// <summary>The keyboard as a test feeds it: AddVirtual marks it, RemoveVirtual releases the injected keys.</summary>
        public bool IsVirtual => _virtual;
        public static Keyboard AddVirtual() { Current._virtual = true; return Current; }
        public unsafe void RemoveVirtual()
        {
            if (!_virtual || !Engine.Attached) return;
            _virtual = false;
            Engine.Api->input_inject_keys(null, 0);
        }
    }

    public sealed unsafe class MouseButtonState : InputButton
    {
        private readonly MouseButton _b;
        internal MouseButtonState(MouseButton b) { _b = b; }
        public override bool IsPressed => Engine.Attached && Engine.Api->input_mouse_button((uint)_b, Abi.JAGE_INPUT_DOWN) != 0;
        public override bool WasPressed => Engine.Attached && Engine.Api->input_mouse_button((uint)_b, Abi.JAGE_INPUT_PRESSED) != 0;
        public override bool WasReleased => Engine.Attached && Engine.Api->input_mouse_button((uint)_b, Abi.JAGE_INPUT_RELEASED) != 0;
        public override InputGlyph Glyph => new((ushort)(Abi.JAGE_GLYPH_MOUSE_LEFT + (uint)_b), InputDeviceClass.KeyboardMouse);
    }

    public sealed unsafe class Mouse
    {
        private static Mouse? _current;
        private bool _virtual;
        private Mouse() { }

        public static Mouse Current => _current ??= new Mouse();
        public int DeviceId => 2;
        public MouseButtonState Left { get; } = new(MouseButton.Left);
        public MouseButtonState Right { get; } = new(MouseButton.Right);
        public MouseButtonState Middle { get; } = new(MouseButton.Middle);
        public MouseButtonState Back { get; } = new(MouseButton.Back);
        public MouseButtonState Forward { get; } = new(MouseButton.Forward);

        internal static JagePointerState State()
        {
            JagePointerState s;
            if (Engine.Attached) Engine.Api->input_pointer(&s);
            else s = default;
            return s;
        }

        /// <summary>Pixels of the host window from its top-left corner.</summary>
        public Vec2 Position { get { var s = State(); return new Vec2(s.x, s.y); } }
        /// <summary>The same from the bottom-left corner: code written for bottom-up screen points reads this.</summary>
        public Vec2 PositionFromBottom { get { var s = State(); return new Vec2(s.x, Screen.Height - s.y); } }
        public Vec2 Delta { get { var s = State(); return new Vec2(s.delta_x, s.delta_y); } }
        /// <summary>The wheel of the input frame in notches, y positive away from the user.</summary>
        public Vec2 Scroll { get { var s = State(); return new Vec2(s.scroll_x, s.scroll_y); } }
        public bool WasUpdated { get { var s = State(); return s.pressed != 0 || s.released != 0 || s.delta_x != 0 || s.delta_y != 0 || s.scroll_x != 0 || s.scroll_y != 0; } }

        public bool IsVirtual => _virtual;
        public static Mouse AddVirtual() { Current._virtual = true; return Current; }
        public void RemoveVirtual()
        {
            if (!_virtual || !Engine.Attached) return;
            _virtual = false;
            var up = State();
            up.down = 0;
            up.scroll_x = up.scroll_y = 0;
            Engine.Api->input_inject_pointer(&up);
        }
    }

    public sealed unsafe class GamepadButtonState : InputButton
    {
        private readonly Gamepad _pad;
        private readonly GamepadButton _button;
        private readonly int _bit;
        private readonly string _label;
        internal GamepadButtonState(Gamepad pad, GamepadButton b, string name, string label) { _pad = pad; _button = b; _bit = 1 << (int)b; Name = name; _label = label; }
        public override bool IsPressed => (_pad.Read().down & _bit) != 0;
        public override bool WasPressed => (_pad.Read().pressed & _bit) != 0;
        public override bool WasReleased => (_pad.Read().released & _bit) != 0;
        public override string Path => _pad.Path + "/" + Name;
        public override InputGlyph Glyph
        {
            get
            {
                InputDeviceClass cls = _pad.DeviceClass;
                if (cls == InputDeviceClass.None) cls = InputDeviceClass.GamepadGeneric;
                return new InputGlyph(GlyphMap.IdOfPadButton(_button), cls);
            }
        }
        public override string DisplayName
        {
            get
            {
                if (!Engine.Attached || !Services.Available(Abi.JAGE_SERVICE_UI)) return _label;
                string text = Glyph.Text;
                return text.Length > 0 ? text : _label;
            }
        }
    }

    /// <summary>A trigger read as a button: down from half travel.</summary>
    public sealed class TriggerButton : InputButton
    {
        private readonly Gamepad _pad;
        private readonly bool _left;
        private float _last;
        private int _frame = -1;
        private bool _was;
        internal TriggerButton(Gamepad pad, bool left) { _pad = pad; _left = left; Name = left ? "leftTrigger" : "rightTrigger"; }
        private float Now => _left ? _pad.LeftTrigger : _pad.RightTrigger;
        public override bool IsPressed => Now >= 0.5f;
        public override bool WasPressed { get { Track(); return IsPressed && !_was; } }
        public override bool WasReleased { get { Track(); return !IsPressed && _was; } }
        public override string Path => _pad.Path + "/" + Name;
        public override InputGlyph Glyph
        {
            get
            {
                InputDeviceClass cls = _pad.DeviceClass;
                if (cls == InputDeviceClass.None) cls = InputDeviceClass.GamepadGeneric;
                return new InputGlyph((ushort)(_left ? Abi.JAGE_GLYPH_PAD_LEFT_TRIGGER : Abi.JAGE_GLYPH_PAD_RIGHT_TRIGGER), cls);
            }
        }
        public override string DisplayName
        {
            get
            {
                if (!Engine.Attached || !Services.Available(Abi.JAGE_SERVICE_UI)) return _left ? "LT" : "RT";
                string text = Glyph.Text;
                return text.Length > 0 ? text : (_left ? "LT" : "RT");
            }
        }
        private void Track()
        {
            if (_frame == InputClock.Frame) return;
            _frame = InputClock.Frame;
            _was = _last >= 0.5f;
            _last = Now;
        }
    }

    // The input clock: seconds since the runtime started and the count of ended frames, what LastUpdateTime and edge tracking read.
    internal static class InputClock
    {
        private static readonly long Start = Stopwatch.GetTimestamp();
        public static double Now => (Stopwatch.GetTimestamp() - Start) / (double)Stopwatch.Frequency;
        public static int Frame;
        /// <summary>the input frames a test pumped itself (Input.Update): an input action reads its bindings again after one</summary>
        public static int Polls;
        static InputClock() => Services.FrameEnded += _ => ++Frame;
    }

    // Control names of the Input System, which saved bindings carry ("<Keyboard>/space", "<Gamepad>/buttonSouth").
    internal static class ControlNames
    {
        private static readonly string[] KeyNames = new string[(int)Key.Count];
        private static readonly Dictionary<string, Key> Keys = new(StringComparer.OrdinalIgnoreCase);

        static ControlNames()
        {
            for (Key k = Key.A; k <= Key.Z; ++k) Name(k, ((char)('a' + (k - Key.A))).ToString());
            for (Key k = Key.D0; k <= Key.D9; ++k) Name(k, ((char)('0' + (k - Key.D0))).ToString());
            for (Key k = Key.Kp0; k <= Key.Kp9; ++k) Name(k, "numpad" + (k - Key.Kp0));
            for (Key k = Key.F1; k <= Key.F20; ++k) Name(k, "f" + (k - Key.F1 + 1));
            Name(Key.Space, "space"); Name(Key.Apostrophe, "quote"); Name(Key.Comma, "comma"); Name(Key.Minus, "minus"); Name(Key.Period, "period");
            Name(Key.Slash, "slash"); Name(Key.Semicolon, "semicolon"); Name(Key.Equal, "equals"); Name(Key.LeftBracket, "leftBracket");
            Name(Key.Backslash, "backslash"); Name(Key.RightBracket, "rightBracket"); Name(Key.GraveAccent, "backquote"); Name(Key.Escape, "escape");
            Name(Key.Enter, "enter"); Name(Key.Tab, "tab"); Name(Key.Backspace, "backspace"); Name(Key.Insert, "insert"); Name(Key.Delete, "delete");
            Name(Key.Right, "rightArrow"); Name(Key.Left, "leftArrow"); Name(Key.Down, "downArrow"); Name(Key.Up, "upArrow"); Name(Key.PageUp, "pageUp");
            Name(Key.PageDown, "pageDown"); Name(Key.Home, "home"); Name(Key.End, "end"); Name(Key.CapsLock, "capsLock"); Name(Key.ScrollLock, "scrollLock");
            Name(Key.NumLock, "numLock"); Name(Key.PrintScreen, "printScreen"); Name(Key.Pause, "pause"); Name(Key.KpDecimal, "numpadPeriod");
            Name(Key.KpDivide, "numpadDivide"); Name(Key.KpMultiply, "numpadMultiply"); Name(Key.KpSubtract, "numpadMinus"); Name(Key.KpAdd, "numpadPlus");
            Name(Key.KpEnter, "numpadEnter"); Name(Key.KpEqual, "numpadEquals"); Name(Key.LeftShift, "leftShift"); Name(Key.LeftControl, "leftCtrl");
            Name(Key.LeftAlt, "leftAlt"); Name(Key.LeftSuper, "leftMeta"); Name(Key.RightShift, "rightShift"); Name(Key.RightControl, "rightCtrl");
            Name(Key.RightAlt, "rightAlt"); Name(Key.RightSuper, "rightMeta"); Name(Key.Menu, "contextMenu");
            foreach (var (alias, k) in new[] { ("leftCommand", Key.LeftSuper), ("leftWindows", Key.LeftSuper), ("leftApple", Key.LeftSuper),
                         ("rightCommand", Key.RightSuper), ("rightWindows", Key.RightSuper), ("rightApple", Key.RightSuper), ("altGr", Key.RightAlt) })
                Keys[alias] = k;
        }

        private static void Name(Key k, string name) { KeyNames[(int)k] = name; Keys[name] = k; }
        public static string OfKey(Key k) => (int)k < KeyNames.Length ? KeyNames[(int)k] ?? "" : "";
        public static Key KeyOf(string name) => Keys.TryGetValue(name, out var k) ? k : Key.None;
    }

    public sealed class Dpad
    {
        public InputButton Up { get; }
        public InputButton Down { get; }
        public InputButton Left { get; }
        public InputButton Right { get; }
        internal Dpad(Gamepad p)
        {
            Up = new GamepadButtonState(p, GamepadButton.DpadUp, "dpad/up", "D-Pad Up");
            Down = new GamepadButtonState(p, GamepadButton.DpadDown, "dpad/down", "D-Pad Down");
            Left = new GamepadButtonState(p, GamepadButton.DpadLeft, "dpad/left", "D-Pad Left");
            Right = new GamepadButtonState(p, GamepadButton.DpadRight, "dpad/right", "D-Pad Right");
        }
    }

    public sealed unsafe class Gamepad
    {
        /// <summary>Total number of gamepad slots (0 to SlotCount - 1).</summary>
        public const int SlotCount = 8;

        private static readonly Gamepad?[] Slots = new Gamepad?[SlotCount];
        private static readonly Gamepad?[] ConnectedSnapshotSlots = new Gamepad?[SlotCount];
        private static Gamepad[] _all = Array.Empty<Gamepad>();

        static Gamepad()
        {
            Services.FrameEnded += _ =>
            {
                for (int i = 0; i < Slots.Length; ++i) Slots[i]?.Stamp();
            };
        }

        public uint Slot { get; }
        private readonly bool _virtual;
        private bool _removed;

        private Gamepad(uint slot, bool isVirtual)
        {
            Slot = slot;
            _virtual = isVirtual;
            South = new GamepadButtonState(this, GamepadButton.South, "buttonSouth", "A");
            East = new GamepadButtonState(this, GamepadButton.East, "buttonEast", "B");
            West = new GamepadButtonState(this, GamepadButton.West, "buttonWest", "X");
            North = new GamepadButtonState(this, GamepadButton.North, "buttonNorth", "Y");
            LeftShoulder = new GamepadButtonState(this, GamepadButton.LeftShoulder, "leftShoulder", "LB");
            RightShoulder = new GamepadButtonState(this, GamepadButton.RightShoulder, "rightShoulder", "RB");
            Start = new GamepadButtonState(this, GamepadButton.Start, "start", "Start");
            Select = new GamepadButtonState(this, GamepadButton.Back, "select", "Select");
            Guide = new GamepadButtonState(this, GamepadButton.Guide, "guide", "Guide");
            LeftStickButton = new GamepadButtonState(this, GamepadButton.LeftStick, "leftStickPress", "LS");
            RightStickButton = new GamepadButtonState(this, GamepadButton.RightStick, "rightStickPress", "RS");
            Dpad = new Dpad(this);
            LeftTriggerButton = new TriggerButton(this, true);
            RightTriggerButton = new TriggerButton(this, false);
            _controls = new[] { South, East, West, North, LeftShoulder, RightShoulder, Start, Select, LeftStickButton, RightStickButton,
                                Dpad.Up, Dpad.Down, Dpad.Left, Dpad.Right, LeftTriggerButton, RightTriggerButton, Guide };
        }

        private readonly InputButton[] _controls;
        private JageGamepadState _stamped;
        private readonly byte[] _nameBytes = new byte[48];
        private int _nameLength = -1;
        private string _name = "";

        public string Path => "/Gamepad";
        public int DeviceId => 3 + (int)Slot;

        private JageGamepadInfo ReadInfo()
        {
            JageGamepadInfo info;
            if (Engine.Attached && Services.Available(Abi.JAGE_SERVICE_INPUT)) Engine.Api->input_gamepad_info(Slot, &info);
            else info = default;
            return info;
        }

        public InputDeviceClass DeviceClass => (InputDeviceClass)ReadInfo().device_class;
        public int VendorId => (int)ReadInfo().vendor;
        public int ProductId => (int)ReadInfo().product;
        /// <summary>SetRumble reaches a motor of this pad; false for a pad whose backend knows no way to its motors, and for a virtual pad</summary>
        public bool RumbleSupported => ReadInfo().rumble != 0;
        public string Name
        {
            get
            {
                if (!Engine.Attached) return "";
                JageGamepadInfo info = ReadInfo();
                byte* p = info.name;
                int n = 0;
                while (n < 48 && p[n] != 0) ++n;
                var now = new ReadOnlySpan<byte>(p, n);
                if (n == _nameLength && now.SequenceEqual(_nameBytes.AsSpan(0, n))) return _name;
                now.CopyTo(_nameBytes);
                _nameLength = n;
                return _name = n == 0 ? "" : Encoding.UTF8.GetString(now);
            }
        }

        /// <summary>a button by its GamepadButton</summary>
        public InputButton this[GamepadButton button] => button switch
        {
            GamepadButton.South => South, GamepadButton.East => East, GamepadButton.West => West, GamepadButton.North => North,
            GamepadButton.LeftShoulder => LeftShoulder, GamepadButton.RightShoulder => RightShoulder, GamepadButton.Back => Select,
            GamepadButton.Start => Start, GamepadButton.LeftStick => LeftStickButton, GamepadButton.RightStick => RightStickButton,
            GamepadButton.Guide => Guide,
            GamepadButton.DpadUp => Dpad.Up, GamepadButton.DpadDown => Dpad.Down, GamepadButton.DpadLeft => Dpad.Left, GamepadButton.DpadRight => Dpad.Right,
            _ => throw new ArgumentOutOfRangeException(nameof(button)),
        };
        /// <summary>seconds on the input clock when a button or an axis of this gamepad last changed</summary>
        public double LastUpdateTime { get; private set; }
        public InputButton LeftTriggerButton { get; }
        public InputButton RightTriggerButton { get; }
        /// <summary>every button, the dpad's and the triggers' included</summary>
        public IReadOnlyList<InputButton> AllControls => _controls;

        /// <summary>a button by control path ("buttonSouth", "dpad/up", "leftTrigger"), null when the gamepad has none</summary>
        public InputButton? Control(string path)
        {
            if (string.Equals(path, "leftTrigger", StringComparison.OrdinalIgnoreCase)) return LeftTriggerButton;
            if (string.Equals(path, "rightTrigger", StringComparison.OrdinalIgnoreCase)) return RightTriggerButton;
            int button = InputControls.PadButtonIndex(path);
            return button < 0 ? null : this[(GamepadButton)button];
        }

        private void Stamp()
        {
            var s = Read();
            if (s.connected == 0) return;
            if (s.pressed != 0 || s.released != 0 || Moved(s.left_x, _stamped.left_x) || Moved(s.left_y, _stamped.left_y) || Moved(s.right_x, _stamped.right_x)
                || Moved(s.right_y, _stamped.right_y) || Moved(s.left_trigger, _stamped.left_trigger) || Moved(s.right_trigger, _stamped.right_trigger))
            {
                LastUpdateTime = InputClock.Now;
                _stamped = s;
            }
        }

        private static bool Moved(float a, float b) => MathF.Abs(a - b) > 0.05f;

        internal JageGamepadState Read() => ReadSlot(Slot);

        internal static JageGamepadState ReadSlot(uint slot)
        {
            JageGamepadState s;
            if (Engine.Attached) Engine.Api->input_gamepad(slot, &s);
            else s = default;
            return s;
        }

        internal static JageGamepadState ReadCurrent(out uint slot)
        {
            for (slot = 0; slot < SlotCount; ++slot)
            {
                var state = ReadSlot(slot);
                if (state.connected != 0) return state;
            }
            return default;
        }

        /// <summary>The connected gamepad in the lowest slot, null when none is connected.</summary>
        public static Gamepad? Current => ReadCurrent(out uint slot).connected != 0 ? At(slot) : null;

        /// <summary>Every currently connected gamepad in ascending slot order (0 to SlotCount - 1); allocates nothing when the connected set is unchanged.</summary>
        public static IReadOnlyList<Gamepad> All
        {
            get
            {
                bool changed = false;
                int count = 0;
                for (uint i = 0; i < (uint)Slots.Length; ++i)
                {
                    Gamepad? pad = ReadSlot(i).connected != 0 ? (Slots[i] ??= new Gamepad(i, false)) : null;
                    if (pad != null) ++count;
                    if (!ReferenceEquals(ConnectedSnapshotSlots[i], pad))
                    {
                        ConnectedSnapshotSlots[i] = pad;
                        changed = true;
                    }
                }
                if (!changed) return _all;
                if (count == 0) return _all = Array.Empty<Gamepad>();
                var list = new Gamepad[count];
                int at = 0;
                for (int i = 0; i < ConnectedSnapshotSlots.Length; ++i)
                    if (ConnectedSnapshotSlots[i] is { } p) list[at++] = p;
                return _all = list;
            }
        }

        /// <summary>The gamepad at slot (0 to SlotCount - 1), or null when slot is out of range.</summary>
        public static Gamepad? At(uint slot) => slot < (uint)Slots.Length ? (Slots[slot] ??= new Gamepad(slot, false)) : null;

        /// <summary>The gamepad at slot (0 to SlotCount - 1), or null when slot is negative or out of range.</summary>
        public static Gamepad? At(int slot) => slot >= 0 && slot < Slots.Length ? (Slots[slot] ??= new Gamepad((uint)slot, false)) : null;

        public bool IsConnected => Read().connected != 0;
        public bool WasUpdated { get { var s = Read(); return s.pressed != 0 || s.released != 0; } }
        public InputButton South { get; }
        public InputButton East { get; }
        public InputButton West { get; }
        public InputButton North { get; }
        public InputButton LeftShoulder { get; }
        public InputButton RightShoulder { get; }
        public InputButton Start { get; }
        public InputButton Select { get; }
        public InputButton Guide { get; }
        public InputButton LeftStickButton { get; }
        public InputButton RightStickButton { get; }
        public Dpad Dpad { get; }
        /// <summary>y up, as the platform reports sticks</summary>
        public Vec2 LeftStick { get { var s = Read(); return new Vec2(s.left_x, s.left_y); } }
        public Vec2 RightStick { get { var s = Read(); return new Vec2(s.right_x, s.right_y); } }
        public float LeftTrigger => Read().left_trigger;
        public float RightTrigger => Read().right_trigger;

        public void SetRumble(float low, float high) { if (Engine.Attached) Engine.Api->input_set_rumble(Slot, low, high); }

        /// <summary>A gamepad no hardware stands behind (tests): the lowest free slot (from 0 up), fed by Input.Inject.</summary>
        public static Gamepad AddVirtual()
        {
            uint slot = Engine.Attached ? Engine.Api->input_add_gamepad() : 0xFFFFFFFFu;
            if (slot == 0xFFFFFFFFu) throw new InvalidOperationException("every gamepad slot is taken");
            return Slots[slot] = new Gamepad(slot, true);
        }

        public static Gamepad AddVirtual(InputDeviceClass cls)
        {
            uint slot = Engine.Attached ? Engine.Api->input_add_gamepad_class((uint)cls) : 0xFFFFFFFFu;
            if (slot == 0xFFFFFFFFu) throw new InvalidOperationException("every gamepad slot is taken");
            return Slots[slot] = new Gamepad(slot, true);
        }

        public void RemoveVirtual()
        {
            if (!_virtual || _removed || !Engine.Attached) return;
            _removed = true;
            Engine.Api->input_remove_gamepad(Slot);
            if (ReferenceEquals(Slots[Slot], this)) Slots[Slot] = null;
        }
    }

    /// <summary>One of a joystick's 16 buttons; button 0 is the trigger.</summary>
    public sealed class JoystickButtonState : InputButton
    {
        private readonly Joystick _joystick;
        private readonly uint _bit;
        internal JoystickButtonState(Joystick joystick, int index)
        {
            _joystick = joystick;
            _bit = 1u << index;
            Index = index;
            Name = index == 0 ? "trigger" : "button" + index.ToString(System.Globalization.CultureInfo.InvariantCulture);
        }
        public int Index { get; }
        public override bool IsPressed => (_joystick.Read().down & _bit) != 0;
        public override bool WasPressed => (_joystick.Read().pressed & _bit) != 0;
        public override bool WasReleased => (_joystick.Read().released & _bit) != 0;
        public override string Path => _joystick.Path + "/" + Name;
        public override string DisplayName => Index == 0 ? "Trigger" : "Button " + Index.ToString(System.Globalization.CultureInfo.InvariantCulture);
    }

    /// <summary>A stick the gamepad list does not claim (manual 04): a stick, a third axis, a twist, a hat and 16 buttons.</summary>
    public sealed unsafe class Joystick
    {
        public const int ButtonCount = 16;
        internal const int SlotCount = 8;
        private static readonly Joystick?[] Slots = new Joystick?[SlotCount];
        private readonly JoystickButtonState[] _buttons = new JoystickButtonState[ButtonCount];
        private readonly bool _virtual;
        public uint Slot { get; }

        private Joystick(uint slot, bool isVirtual)
        {
            Slot = slot;
            _virtual = isVirtual;
            for (int i = 0; i < ButtonCount; ++i) _buttons[i] = new JoystickButtonState(this, i);
            Services.FrameEnded += _ => { if (WasUpdated) LastUpdateTime = InputClock.Now; };
        }

        public string Path => "/Joystick";
        public int DeviceId => 12 + (int)Slot;
        public double LastUpdateTime { get; private set; }

        internal JageJoystickState Read() => ReadSlot(Slot);

        internal static JageJoystickState ReadSlot(uint slot)
        {
            JageJoystickState s;
            if (Engine.Attached) Engine.Api->input_joystick(slot, &s);
            else s = default;
            return s;
        }

        internal static JageJoystickState ReadCurrent(out uint slot)
        {
            for (slot = 0; slot < SlotCount; ++slot)
            {
                var state = ReadSlot(slot);
                if (state.connected != 0) return state;
            }
            return default;
        }

        /// <summary>The connected joystick in the lowest slot, null when none is connected.</summary>
        public static Joystick? Current => ReadCurrent(out uint slot).connected != 0 ? At(slot) : null;

        public static Joystick At(uint slot) => Slots[slot] ??= new Joystick(slot, false);

        public bool IsConnected => Read().connected != 0;
        public bool WasUpdated { get { var s = Read(); return s.pressed != 0 || s.released != 0; } }
        /// <summary>y away from the player, as the platform reports sticks</summary>
        public Vec2 Stick { get { var s = Read(); return new Vec2(s.stick_x, s.stick_y); } }
        public float Z => Read().z;
        public float Twist => Read().twist;
        public Vec2 Hat { get { var s = Read(); return new Vec2(s.hat_x, s.hat_y); } }
        public JoystickButtonState Trigger => _buttons[0];
        /// <summary>Button 0 is the trigger.</summary>
        public JoystickButtonState Button(int index) => _buttons[index];
        public bool IsVirtual => _virtual;

        /// <summary>A joystick no hardware stands behind (tests): the highest free slot, fed by Input.Inject.</summary>
        public static Joystick AddVirtual()
        {
            uint slot = Engine.Attached ? Engine.Api->input_add_joystick() : 0xFFFFFFFFu;
            if (slot == 0xFFFFFFFFu) throw new InvalidOperationException("every joystick slot is taken");
            return Slots[slot] = new Joystick(slot, true);
        }

        public void RemoveVirtual()
        {
            if (!_virtual || !Engine.Attached) return;
            Engine.Api->input_remove_joystick(Slot);
            Slots[Slot] = null;
        }
    }

    /// <summary>How the game window holds the cursor.</summary>
    public enum CursorLockMode { None = 0, Locked = 1, Confined = 2 }

    /// <summary>The system cursor of the game window: locked for a camera (hidden and pinned, Mouse.Delta is its motion), confined to the window, or free. In force while the window has the focus: the engine lets the cursor go when the focus is lost and takes it again on the return.</summary>
    public static unsafe class Cursor
    {
        public static CursorLockMode LockState
        {
            get { int shown; return Engine.Attached ? (CursorLockMode)Engine.Api->input_cursor(&shown) : CursorLockMode.None; }
            set { if (Engine.Attached) Engine.Api->input_set_cursor((uint)value, Visible ? 1 : 0); }
        }

        /// <summary>Whether the cursor shows while it is free or confined; a locked one never shows.</summary>
        public static bool Visible
        {
            get { int shown = 1; if (Engine.Attached) Engine.Api->input_cursor(&shown); return shown != 0; }
            set { if (Engine.Attached) Engine.Api->input_set_cursor((uint)LockState, value ? 1 : 0); }
        }
    }

    /// <summary>A keyboard state to inject: the keys held.</summary>
    public readonly struct KeyboardState
    {
        public readonly Key[] Keys;
        public KeyboardState(params Key[] keys) { Keys = keys; }
    }

    /// <summary>A mouse state to inject: position in pixels from the top-left, the wheel in notches, the buttons held (bit per MouseButton).</summary>
    public struct MouseState
    {
        public Vec2 Position;
        public Vec2 Scroll;
        public uint Buttons;
        public bool HasPosition;
        /// <summary>a position from the bottom-left corner</summary>
        public Vec2 PositionFromBottom { set { Position = new Vec2(value.x, Screen.Height - value.y); HasPosition = true; } }
        public Vec2 PositionFromTop { set { Position = value; HasPosition = true; } }
    }

    /// <summary>A gamepad state to inject: the buttons held (bit per GamepadButton) and the axes.</summary>
    public struct GamepadState
    {
        public uint Buttons;
        public Vec2 LeftStick, RightStick;
        public float LeftTrigger, RightTrigger;
        public GamepadState WithButton(GamepadButton button, bool down = true)
        {
            var s = this;
            s.Buttons = down ? s.Buttons | 1u << (int)button : s.Buttons & ~(1u << (int)button);
            return s;
        }
    }

    /// <summary>A joystick state to inject: the buttons held (bit per button, bit 0 the trigger) and the axes.</summary>
    public struct JoystickState
    {
        public uint Buttons;
        public Vec2 Stick, Hat;
        public float Z, Twist;
        public JoystickState WithButton(int button, bool down = true)
        {
            var s = this;
            s.Buttons = down ? s.Buttons | 1u << button : s.Buttons & ~(1u << button);
            return s;
        }
    }

    public enum TouchPhase : uint { Began, Moved, Ended, Cancelled, Stationary }

    public enum PointerType : byte { Mouse = 0, Touch = 1, Pen = 2 }

    public sealed unsafe class PenButtonState : InputButton
    {
        private readonly uint _bit;
        private readonly string _display;
        internal PenButtonState(uint bit, string name, string display) { _bit = bit; Name = name; _display = display; }
        internal uint Bit => _bit;
        public override bool IsPressed => (Pen.Read().flags & _bit) != 0;
        public override bool WasPressed => (Pen.Read().pressed & _bit) != 0;
        public override bool WasReleased => (Pen.Read().released & _bit) != 0;
        public override string Path => "/Pen/" + Name;
        public override string DisplayName => _display;
    }

    /// <summary>The tablet a pen draws on. Key stays the same when it is plugged in again and at the next start, so a setting is kept under it; "pen" where the system names no tablet.</summary>
    public readonly struct PenTablet
    {
        /// <summary>of this run of the program, 0 where the system names no tablet</summary>
        public uint Id { get; }
        public string Key { get; }
        public string Name { get; }
        internal PenTablet(uint id, string key, string name) { Id = id; Key = key; Name = name; }
    }

    public sealed unsafe class Pen
    {
        private PenTablet? _tablet;
        private static Pen? _current;
        private bool _virtual;
        private Pen()
        {
            Services.FrameEnded += _ => { if (WasUpdated) LastUpdateTime = InputClock.Now; };
        }

        public static Pen Current => _current ??= new Pen();
        public string Path => "/Pen";
        public int DeviceId => 11;
        public double LastUpdateTime { get; private set; }
        public PenButtonState Tip { get; } = new(Abi.JAGE_PEN_TIP, "tip", "Pen Tip");
        public PenButtonState Eraser { get; } = new(Abi.JAGE_PEN_ERASER, "eraser", "Pen Eraser");
        public PenButtonState Barrel { get; } = new(Abi.JAGE_PEN_BARREL, "barrel", "Pen Barrel");
        /// <summary>the second side button; Windows tells of one side button alone</summary>
        public PenButtonState Upper { get; } = new(Abi.JAGE_PEN_UPPER, "upper", "Pen Upper");
        public PenButtonState InRangeButton { get; } = new(Abi.JAGE_PEN_IN_RANGE, "inRange", "Pen In Range");

        internal static JagePenState Read()
        {
            JagePenState s;
            if (Engine.Attached) Engine.Api->input_pen(&s);
            else s = default;
            return s;
        }

        public uint ContactId => Read().id;
        /// <summary>Pixels of the host window from its top-left corner.</summary>
        public Vec2 Position { get { var s = Read(); return new Vec2(s.x, s.y); } }
        public Vec2 PositionFromBottom { get { var s = Read(); return new Vec2(s.x, Screen.Height - s.y); } }
        public Vec2 Delta { get { var s = Read(); return new Vec2(s.delta_x, s.delta_y); } }
        public float Pressure => Read().pressure;
        public float Radius => Read().radius;
        /// <summary>Planar tilt ratio in [-1, 1] (+x right, +y down, 0 upright).</summary>
        public Vec2 Tilt { get { var s = Read(); return new Vec2(s.tilt_x, s.tilt_y); } }
        /// <summary>Radians around the pen's own axis, 0 to 2 pi; 0 for a pen that does not tell it.</summary>
        public float Turn => Read().turn;
        /// <summary>The tablet of the last sample.</summary>
        public PenTablet Tablet
        {
            get
            {
                uint id = Read().tablet;
                if (_tablet is { } known && known.Id == id) return known;
                if (!Engine.Attached) return new PenTablet(0, "pen", "Pen");
                string text = NativeText.Read(id, Engine.Api->input_tablet_snapshot);
                int end = text.IndexOf('\n');
                var tablet = end < 0 ? new PenTablet(id, "pen", "Pen") : new PenTablet(id, text.Substring(0, end), text.Substring(end + 1));
                _tablet = tablet;
                return tablet;
            }
        }
        public bool InRange => (Read().flags & Abi.JAGE_PEN_IN_RANGE) != 0;
        public bool IsEraser => (Read().flags & (Abi.JAGE_PEN_INVERTED | Abi.JAGE_PEN_ERASER)) != 0;
        public bool IsTouching => (Read().flags & (Abi.JAGE_PEN_TIP | Abi.JAGE_PEN_ERASER)) != 0;
        public bool WasUpdated { get { var s = Read(); return s.pressed != 0 || s.released != 0 || s.delta_x != 0 || s.delta_y != 0; } }

        public bool IsVirtual => _virtual;
        public static Pen AddVirtual() { Current._virtual = true; return Current; }
        public void RemoveVirtual()
        {
            if (!_virtual || !Engine.Attached) return;
            _virtual = false;
            var leave = new JagePenState { id = Read().id };
            Engine.Api->input_inject_pen(&leave, (uint)TouchPhase.Stationary);
        }
    }

    public struct PenState
    {
        public uint Id;
        public TouchPhase Phase;
        public Vec2 Position;
        public float Pressure;
        public float Radius;
        public Vec2 Tilt;
        public bool InRange;
        public bool IsEraser;
        public bool IsBarrel;
        public bool IsUpper;
        public float Turn;
        /// <summary>PenTablet.Id</summary>
        public uint Tablet;
    }

    public readonly struct Touch
    {
        private readonly JageTouchState _state;
        internal Touch(JageTouchState state) { _state = state; }
        public ulong Id => _state.id;
        public TouchPhase Phase => (TouchPhase)_state.phase;
        public Vec2 Position => new Vec2(_state.x, _state.y);
        public Vec2 NormalizedPosition => new Vec2(_state.normalized_x, _state.normalized_y);
        public Vec2 Delta => new Vec2(_state.delta_x, _state.delta_y);
        public long TimestampNanoseconds => _state.timestamp_ns;
        public bool IsMouse => Id == Input.MousePointerId;
        public bool HeldByUi => (_state.flags & Abi.JAGE_TOUCH_HELD_BY_UI) != 0;
        public float Pressure => _state.pressure;
        public float Radius => _state.radius;
        public Vec2 Tilt => new Vec2(_state.tilt_x, _state.tilt_y);
        public PointerType PointerType => _state.pointer_type <= Abi.JAGE_POINTER_PEN ? (PointerType)_state.pointer_type : PointerType.Touch;
        public bool IsPen => PointerType == PointerType.Pen;
        public bool IsEraser => (_state.flags & Abi.JAGE_TOUCH_ERASER) != 0;
        public bool IsBarrel => (_state.flags & Abi.JAGE_TOUCH_BARREL) != 0;
        public bool IsUpper => (_state.flags & Abi.JAGE_TOUCH_UPPER) != 0;
        /// <summary>A pen's, in radians around its own axis.</summary>
        public float Turn => _state.turn;
        /// <summary>The primary touch only: it lifted in this frame within 0.3 s of landing and 12 points of where it landed.</summary>
        public bool IsTap => (_state.flags & Abi.JAGE_TOUCH_TAP) != 0;
    }

    /// <summary>The input frame and synthetic input; hosts poll the platform, a test that drives frames itself polls here.</summary>
    public static unsafe class Input
    {
        public const ulong MousePointerId = 1UL << 32;
        public static uint TouchCount => Engine.Attached ? Engine.Api->input_touch_count() : 0;
        public static uint TouchEventCount => Engine.Attached ? Engine.Api->input_touch_event_count() : 0;

        public static bool GetTouch(uint index, out Touch touch)
        {
            JageTouchState state = default;
            bool found = Engine.Attached && Engine.Api->input_touch_at(index, &state) != 0;
            touch = new Touch(state);
            return found;
        }

        public static bool GetTouchEvent(uint index, out Touch touch)
        {
            JageTouchState state = default;
            bool found = Engine.Attached && Engine.Api->input_touch_event_at(index, &state) != 0;
            touch = new Touch(state);
            return found;
        }

        public static bool TryGetTouch(ulong id, out Touch touch)
        {
            JageTouchState state = default;
            bool found = Engine.Attached && Engine.Api->input_touch_by_id(id, &state) != 0;
            touch = new Touch(state);
            return found;
        }

        /// <summary>The finger in a touch slot, 0 to 9: it takes the lowest free slot when it lands and keeps it through the frame it lifts in.</summary>
        public static bool TryGetTouchInSlot(uint slot, out Touch touch)
        {
            JageTouchState state = default;
            bool found = Engine.Attached && Engine.Api->input_touch_at_slot(slot, &state) != 0;
            touch = new Touch(state);
            return found;
        }

        /// <summary>The primary touch: the finger that landed with none down, through the frame it lifts in.</summary>
        public static bool TryGetPrimaryTouch(out Touch touch)
        {
            JageTouchState state = default;
            bool found = Engine.Attached && Engine.Api->input_primary_touch(&state) != 0;
            touch = new Touch(state);
            return found;
        }

        public static void InjectTouch(uint id, TouchPhase phase, Vec2 position)
        {
            if (Engine.Attached) Engine.Api->input_inject_touch(id, (uint)phase, position.x, position.y);
        }

        public static void InjectTouch(uint id, TouchPhase phase, Vec2 position, float pressure, float radius = 0f)
        {
            if (Engine.Attached) Engine.Api->input_inject_touch_sample(id, (uint)phase, position.x, position.y, pressure, radius);
        }

        public static void Inject(Pen pen, PenState state)
        {
            if (!Engine.Attached) return;
            uint flags = (state.InRange ? Abi.JAGE_PEN_IN_RANGE : 0u)
                | (state.IsEraser ? Abi.JAGE_PEN_INVERTED : 0u)
                | (state.IsBarrel ? Abi.JAGE_PEN_BARREL : 0u)
                | (state.IsUpper ? Abi.JAGE_PEN_UPPER : 0u);
            if (state.InRange && (state.Phase == TouchPhase.Began || state.Phase == TouchPhase.Moved))
                flags |= state.IsEraser ? Abi.JAGE_PEN_ERASER : Abi.JAGE_PEN_TIP;
            var s = new JagePenState
            {
                flags = flags,
                id = state.Id,
                x = state.Position.x,
                y = state.Position.y,
                pressure = state.Pressure,
                radius = state.Radius,
                tilt_x = state.Tilt.x,
                tilt_y = state.Tilt.y,
                turn = state.Turn,
                tablet = state.Tablet,
            };
            Engine.Api->input_inject_pen(&s, (uint)state.Phase);
        }

        /// <summary>Pumps a new input frame. In a test, action edges stay visible until the next update or yielded frame. A windowed host polls itself.</summary>
        public static void Update()
        {
            InputActionMap.BeforeTestPoll();
            if (Engine.Attached) Engine.Api->input_poll();
            ++InputClock.Polls;
            InputUserManager.NotifyPolled();
        }

        /// <summary>The text typed in the current input frame.</summary>
        public static string Text => Engine.Attached ? NativeText.Read(Engine.Api->input_text_snapshot) : "";

        public static void Inject(Keyboard keyboard, KeyboardState state)
        {
            if (!Engine.Attached) return;
            Key[] keys = state.Keys ?? Array.Empty<Key>();
            uint* k = stackalloc uint[Math.Max(1, keys.Length)];
            for (int i = 0; i < keys.Length; ++i) k[i] = (uint)keys[i];
            Engine.Api->input_inject_keys(k, (uint)keys.Length);
        }

        public static void Inject(Mouse mouse, MouseState state)
        {
            if (!Engine.Attached) return;
            JagePointerState now;
            Engine.Api->input_pointer(&now);
            var s = new JagePointerState
            {
                x = state.HasPosition ? state.Position.x : now.x,
                y = state.HasPosition ? state.Position.y : now.y,
                scroll_x = state.Scroll.x,
                scroll_y = state.Scroll.y,
                down = state.Buttons,
            };
            Engine.Api->input_inject_pointer(&s);
        }

        public static bool Inject(Gamepad pad, GamepadState state)
        {
            if (!Engine.Attached) return false;
            var s = new JageGamepadState
            {
                connected = 1, down = state.Buttons, left_x = state.LeftStick.x, left_y = state.LeftStick.y, right_x = state.RightStick.x,
                right_y = state.RightStick.y, left_trigger = state.LeftTrigger, right_trigger = state.RightTrigger,
            };
            return Engine.Api->input_inject_gamepad(pad.Slot, &s) != 0;
        }

        public static bool Inject(Joystick joystick, JoystickState state)
        {
            if (!Engine.Attached) return false;
            var s = new JageJoystickState
            {
                connected = 1, down = state.Buttons, stick_x = state.Stick.x, stick_y = state.Stick.y, z = state.Z, twist = state.Twist,
                hat_x = state.Hat.x, hat_y = state.Hat.y,
            };
            return Engine.Api->input_inject_joystick(joystick.Slot, &s) != 0;
        }

        public static void InjectText(string text)
        {
            if (!Engine.Attached) return;
            using var t = new Utf8(text, stackalloc byte[256]);
            Engine.Api->input_inject_text(t.Ptr, t.Length);
        }

        public static void InjectText(char c)
        {
            if (!Engine.Attached) return;
            Span<char> one = stackalloc char[1];
            one[0] = c;
            Span<byte> b = stackalloc byte[4];
            int n = Encoding.UTF8.GetBytes(one, b);
            fixed (byte* p = b) Engine.Api->input_inject_text(p, (uint)n);
        }

        /// <summary>Releases every injected key, button and finger and removes the virtual gamepads and joysticks.</summary>
        public static void ResetInjected() { if (Engine.Attached) Engine.Api->input_reset_injected(); }
    }
}
