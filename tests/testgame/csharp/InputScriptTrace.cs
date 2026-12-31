#if JAGE_ENGINE_SERVICES
using System.Globalization;
using System.IO;
using System.Text;
using Jage;
using Jage.Input;

namespace TestGame
{
    internal sealed class InputScriptTrace : ISystem
    {
        private readonly string _kind, _path;
        private readonly StringBuilder _trace = new();
        private readonly InputActionMap _map = new("script");
        private readonly InputAction _key, _masked;
        private readonly StepTrace? _steps;
        private int _frame;

        public InputScriptTrace(string kind, string path, StepTrace? steps = null)
        {
            _kind = kind;
            _path = path;
            _steps = steps;
            _key = _map.Add("key", InputActionKind.Button).Bind("<Keyboard>/z");
            _masked = _map.Add("masked", InputActionKind.Button).Bind("<Keyboard>/z").Bind("<Keyboard>/leftShift");
        }

        public void Declare(SystemBuilder b) => b.Name("tg-input-script-trace").Group(SystemGroup.Presentation).Doc("records scripted input through the C# devices and actions");
        public void OnCreate(World world) => _map.Enable();
        public void OnDestroy() => _map.Dispose();

        private static int Bits(InputButton b) => (b.IsPressed ? 4 : 0) | (b.WasPressed ? 2 : 0) | (b.WasReleased ? 1 : 0);
        private static int Bits(InputAction a) => (a.IsPressed ? 4 : 0) | (a.WasPressed ? 2 : 0) | (a.WasReleased ? 1 : 0);
        private static string TraceNumber(float value) => value.ToString("R", CultureInfo.InvariantCulture);

#pragma warning disable JAGE0001, JAGE0018  // the trace's line of a pad, written while an input script records
        private static string Pad(uint slot)
        {
            var pad = Gamepad.At(slot)!;
            uint down = 0, pressed = 0, released = 0;
            for (var button = GamepadButton.South; button <= GamepadButton.DpadLeft; ++button)
            {
                uint bit = 1u << (int)button;
                var control = pad[button];
                if (control.IsPressed) down |= bit;
                if (control.WasPressed) pressed |= bit;
                if (control.WasReleased) released |= bit;
            }
            var left = pad.LeftStick;
            var right = pad.RightStick;
            return $"{(pad.IsConnected ? 1 : 0)}:{down}:{pressed}:{released}:" +
                $"{TraceNumber(left.x)},{TraceNumber(left.y)},{TraceNumber(right.x)},{TraceNumber(right.y)},{TraceNumber(pad.LeftTrigger)},{TraceNumber(pad.RightTrigger)}:" +
                $"{Bits(pad.LeftTriggerButton)}{Bits(pad.RightTriggerButton)}";
        }

#pragma warning restore JAGE0001, JAGE0018
#pragma warning disable JAGE0001, JAGE0018
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frame;
            _trace.Append(_frame.ToString(CultureInfo.InvariantCulture)).Append('|');
            if (_kind == "keys")
            {
                var keyboard = Keyboard.Current;
                foreach (var key in new[] { Key.Z, Key.Y, Key.Semicolon, Key.D1, Key.LeftShift }) _trace.Append(Bits(keyboard[key]));
                _trace.Append('|').Append(Jage.Input.Input.Text);
            }
            else if (_kind == "sides")
            {
                var mouse = Mouse.Current;
                _trace.Append(Bits(mouse.Back)).Append(Bits(mouse.Forward)).Append(Bits(mouse.Middle));
            }
            else if (_kind == "names")
            {
                for (var key = Key.Space; key < Key.Count; ++key)
                    if (Keyboard.Current[key].IsPressed) _trace.Append((int)key - 1);
                _trace.Append('|');
                var mouse = Mouse.Current;
                var buttons = new[] { mouse.Left, mouse.Right, mouse.Middle, mouse.Back, mouse.Forward };
                for (int i = 0; i < buttons.Length; ++i)
                    if (buttons[i].IsPressed) _trace.Append(i);
                _trace.Append('|');
                for (var button = GamepadButton.South; button <= GamepadButton.DpadLeft; ++button)
                    if (Gamepad.At(0)![button].IsPressed) _trace.Append((int)button);
            }
            else if (_kind == "repress")
            {
                ulong step = (ulong)_frame * 2;
                _trace.Append(Bits(Keyboard.Current[Key.Z])).Append('|').Append(Bits(_key)).Append('|');
                _trace.Append(_key.WasPressedAt(step) ? '1' : '0').Append(_key.WasPressedAt(step) ? '1' : '0').Append(_key.WasPressedAt(step + 1) ? '1' : '0');
                _trace.Append('|').Append(Bits(_masked));
            }
            else if (_kind == "steps")
            {
                // the frame's Presentation: its Step, Cycle and Z, the fixed steps' lines after the frames'
                _trace.Append(ctx.Step.ToString(CultureInfo.InvariantCulture)).Append('|').Append(ctx.Cycle.ToString(CultureInfo.InvariantCulture)).Append('|')
                      .Append(Keyboard.Current[Key.Z].IsPressed ? '1' : '0');
            }
            else if (_kind == "touches")
            {
                for (uint i = 0; i < Jage.Input.Input.TouchCount; ++i)
                {
                    if (!Jage.Input.Input.GetTouch(i, out var t)) continue;
                    _trace.Append(t.Id).Append(' ').Append(t.Phase).Append(' ').Append(TraceNumber(t.Position.x)).Append(',').Append(TraceNumber(t.Position.y));
                    _trace.Append(t.HeldByUi ? " ui;" : ";");
                }
            }
            else
            {
                _trace.Append(Pad(0)).Append('|').Append(Pad(1)).Append('|').Append(Gamepad.Current?.Slot);
            }
            _trace.Append('\n');
            if (_frame != (_kind == "touches" ? 600 : _kind == "names" ? (int)Key.Count + 1 : 8)) return;  // touches: ten seconds at 60 Hz, room for a finger
            if (_steps != null) _trace.Append(_steps.Lines);
            File.WriteAllText(_path, _trace.ToString(), new UTF8Encoding(false));
            // "steps" lets --frames end the run: a frame the game quits in is not presented, so its screenshot would not exist
            if (_steps == null) Application.Quit(7);
        }
#pragma warning restore JAGE0001, JAGE0018
    }
}
#endif
