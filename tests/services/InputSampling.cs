using System;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Input;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static InputAction[] BindKeys(InputActionMap map)
        {
            var actions = new InputAction[40];
            for (int i = 0; i < actions.Length; ++i)
            {
                string name = i < 26 ? ((char)('a' + i)).ToString() : i < 36
                    ? (i - 26).ToString(CultureInfo.InvariantCulture) : "f" + (i - 35).ToString(CultureInfo.InvariantCulture);
                actions[i] = map.Add(name, InputActionKind.Button).Bind("<Keyboard>/" + name);
            }
            return actions;
        }

        [UnmanagedCallersOnly]
        public static int InputActionCost(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            using var map = new InputActionMap();
            var actions = BindKeys(map);
            map.Enable();
            void Frame()
            {
                foreach (var action in actions) _ = action.Value;
                Services.EndFrame(0);
            }
            for (int i = 0; i < 500; ++i) Frame();
            const int frames = 10000;
            var allocated = ThreadAllocations.StartEmpty();
            long start = Stopwatch.GetTimestamp();
            for (int i = 0; i < frames; ++i) Frame();
            long elapsed = Stopwatch.GetTimestamp() - start;
            long bytes = allocated.Bytes;
            r.Put("ns", (elapsed * 1e9 / Stopwatch.Frequency / frames).ToString("F1", CultureInfo.InvariantCulture));
            r.Put("bytes", bytes);
        });

        [UnmanagedCallersOnly]
        public static int InputActionReads(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var map = new InputActionMap();
            map.Enable();
            string mode = r.Args[0];
            if (mode == "keys")
            {
                int held = 0;
                foreach (var action in BindKeys(map)) if (action.IsPressed) ++held;
                Services.EndFrame(0);
                r.Put("held", held);
                return;
            }
            if (mode == "masked") map.AllowedDevices = InputDeviceMask.None;
            if (mode == "pinned") { map.GamepadSlot = 2; map.JoystickSlot = 3; }
            var pad = map.Add("Pad", InputActionKind.Button).Bind("<Gamepad>/start");
            var stick = map.Add("Stick", InputActionKind.Button).Bind("<Joystick>/button2");
            var roll = map.Add("Roll", InputActionKind.Axis).BindAxis("<Joystick>/stick/x", "<Gamepad>/rightTrigger");
            var move = map.Add("Move", InputActionKind.Axis).BindAxis("<Gamepad>/start", "<Keyboard>/w");
            if (mode == "unused")
            {
                r.Put("held", map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").IsPressed);
                return;
            }
            r.Put("values", $"{pad.IsPressed} {stick.IsPressed} {roll.Value == -0.5f} {move.Value == -1}");
            if (mode == "pinned")
            {
                map.GamepadSlot = InputActionMap.NoGamepadSlot;
                map.JoystickSlot = 0;
                r.Put("changed", !pad.IsPressed && !stick.IsPressed && roll.Value == 0);
            }
            if (mode == "edges")
            {
                Services.EndFrame(0);
                r.Put("again", pad.WasReleased && pad.WasPressed && stick.WasReleased && stick.WasPressed);
                Jage.Input.Input.Update();
                r.Put("poll", pad.IsPressed && stick.IsPressed);
            }
        });
    }
}
