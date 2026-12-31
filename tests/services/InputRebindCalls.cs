// Interactive input rebinding, gating, and override document tests (manual 22, "Rebinding" and "Overrides").
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using Jage;
using Jage.Input;
using Jage.Native;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static void Pump(Simulation sim, float dt, Key[]? keys = null, Gamepad? pad = null, GamepadState? padState = null, MouseState? mouse = null)
        {
            if (keys != null) Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(keys));
            if (pad != null && padState.HasValue) Jage.Input.Input.Inject(pad, padState.Value);
            if (mouse.HasValue) Jage.Input.Input.Inject(Mouse.Current, mouse.Value);
            Jage.Input.Input.Update();
            Services.Frame(sim, dt);
        }

        [UnmanagedCallersOnly]
        public static int InputRebind(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const float dt = 1f / 60f;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Services.Frame(r.Simulation, dt);

            var pad = Gamepad.AddVirtual();
            var pad2 = Gamepad.AddVirtual();
            try
            {
                // 1. button_to_key
                using (var map = new InputActionMap("c1") { GamepadSlot = (int)pad.Slot })
                {
                    var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    var op = jump.StartRebind(0);
                    Services.Frame(r.Simulation, dt);  // start frame ends
                    Pump(r.Simulation, dt, new[] { Key.F });
                    bool ended = op.State == RebindState.Completed && op.Result?.Path == "<Keyboard>/f" && !InputActionMap.InputGated;
                    Pump(r.Simulation, dt, new[] { Key.F });
                    bool heldNoEdge = jump.IsPressed && !jump.WasPressed;
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    r.Put("c1", $"{ended} {heldNoEdge}");
                }

                // 2. button_to_pad_button
                using (var map = new InputActionMap("c2") { GamepadSlot = (int)pad.Slot })
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
                    map.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState());
                    var op = act.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, pad, new GamepadState().WithButton(GamepadButton.East));
                    r.Put("c2", $"{op.State} {op.Result?.Path}");
                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                }

                // 3. axis_to_stick
                using (var map = new InputActionMap("c3") { GamepadSlot = (int)pad.Slot })
                {
                    var steer = map.Add("Steer", InputActionKind.Axis).Bind("<Gamepad>/rightStick/x");
                    map.Enable();
                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                    var op = steer.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(-0.8f, 0f) });
                    r.Put("c3", $"{op.State} {op.Result?.Path} {op.Result?.Direction.ToString(CultureInfo.InvariantCulture)}");
                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                }

                // 4. excluded_is_rejected (once per control; second press completes)
                using (var map = new InputActionMap("c4") { GamepadSlot = (int)pad.Slot })
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    var op = act.StartRebind(0);
                    int rejCount = 0;
                    string rejInfo = "";
                    op.Rejected += (p, why) => { ++rejCount; rejInfo = p + ":" + why; };
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.LeftSuper });
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    bool stillWaiting = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, new[] { Key.LeftSuper });
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    Pump(r.Simulation, dt, new[] { Key.G });
                    Services.Frame(r.Simulation, dt);
                    r.Put("c4", $"{stillWaiting} {rejCount} {rejInfo} {op.State} {op.Result?.Path}");
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                }

                // 5. conflict_is_reported and Refuse
                using (var map = new InputActionMap("c5") { GamepadSlot = (int)pad.Slot })
                {
                    var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
                    var fire = map.Add("Fire", InputActionKind.Button).Bind("<Keyboard>/f");
                    map.Enable();
                    var op1 = fire.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Report });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Space });
                    string rep = $"{op1.State} {op1.Result?.Conflicts.Count} {op1.Result?.Conflicts[0].Action.Name} {op1.Result?.Conflicts[0].Binding} {op1.Result?.Conflicts[0].Part}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    fire.ResetBindings();

                    var op2 = fire.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Refuse });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Space });
                    string refu = $"{op2.State} {op2.Result?.Reason} {fire.Bindings[0].Path}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    r.Put("c5", rep + "|" + refu);
                }

                // 6. cancel (Escape, Escape with Devices=Gamepad, Cancel())
                using (var map = new InputActionMap("c6") { GamepadSlot = (int)pad.Slot })
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    var op1 = act.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Escape });
                    string s1 = $"{op1.State}:{op1.Result?.Reason}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    var op2 = act.StartRebind(0, new RebindOptions { Devices = InputDeviceKinds.Gamepad });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Escape });
                    string s2 = $"{op2.State}:{op2.Result?.Reason}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    var op3 = act.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    op3.Cancel();
                    Services.Frame(r.Simulation, dt);
                    string s3 = $"{op3.State}:{op3.Result?.Reason}:{act.Bindings[0].Path}";
                    r.Put("c6", $"{s1} {s2} {s3}");
                }

                // 7. swap_exchanges and SwapIncompatible
                using (var map = new InputActionMap("c7") { GamepadSlot = (int)pad.Slot })
                {
                    var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
                    var fire = map.Add("Fire", InputActionKind.Button).Bind("<Keyboard>/f");
                    var steer = map.Add("Steer", InputActionKind.Axis).Bind("<Gamepad>/leftStick/x");
                    var brake = map.Add("Brake", InputActionKind.Button).Bind("<Gamepad>/rightTrigger");
                    map.Enable();
                    var op1 = fire.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Swap });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Space });
                    string swapped = $"{op1.State} {fire.Bindings[0].Path} {jump.Bindings[0].Path}";
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState());

                    // Rebind Axis Steer (currently leftStick/x) to rightTrigger (held by Button Brake): Brake cannot take leftStick/x -> SwapIncompatible
                    var op2 = steer.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Swap });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, pad, new GamepadState { RightTrigger = 0.8f });
                    string incomp = $"{op2.State} {op2.Result?.Reason} {steer.Bindings[0].Path} {brake.Bindings[0].Path}";
                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                    r.Put("c7", swapped + "|" + incomp);
                }

                // 8. unbind_clears_the_other
                using (var map = new InputActionMap("c8") { GamepadSlot = (int)pad.Slot })
                {
                    var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
                    var fire = map.Add("Fire", InputActionKind.Button).Bind("<Keyboard>/f");
                    map.Enable();
                    var op = fire.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Unbind });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.Space });
                    r.Put("c8", $"{op.State} {fire.Bindings[0].Path} {jump.Bindings[0].IsUnbound} {jump.Bindings[0].Path.Length}");
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                }

                // 9. timeout_in_fixed_frames (30 frames at 1/60s for 0.5s)
                using (var map = new InputActionMap("c9"))
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    var op = act.StartRebind(0, new RebindOptions { TimeoutSeconds = 0.5f });
                    Services.Frame(r.Simulation, dt);  // start frame
                    for (int f = 1; f <= 29; ++f) Services.Frame(r.Simulation, dt);
                    bool at29 = op.State == RebindState.Waiting;
                    Services.Frame(r.Simulation, dt);
                    bool at30 = op.State == RebindState.TimedOut;
                    r.Put("c9", $"{at29} {at30}");
                }

                // 10. the_opening_press_never_binds
                using (var map = new InputActionMap("c10"))
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.J));
                    Jage.Input.Input.Update();
                    var op = act.StartRebind(0);
                    Services.Frame(r.Simulation, dt);  // opening press frame
                    bool afterOpen = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, new[] { Key.J });  // still held, no press edge
                    bool whileHeld = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, Array.Empty<Key>());  // release
                    Pump(r.Simulation, dt, new[] { Key.J });  // new press
                    r.Put("c10", $"{afterOpen} {whileHeld} {op.State} {op.Result?.Path}");
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                }

                // 11. the_completing_press_raises_no_edge
                using (var map = new InputActionMap("c11"))
                {
                    var other = map.Add("Other", InputActionKind.Button).Bind("<Keyboard>/f");
                    var target = map.Add("Target", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    var op = target.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.F });
                    bool gateZero = !InputActionMap.InputGated;
                    bool endEdge = other.WasPressed || other.WasReleased || target.WasPressed || target.WasReleased;
                    Pump(r.Simulation, dt, new[] { Key.F });
                    bool nextEdge = other.WasPressed || other.WasReleased || target.WasPressed || target.WasReleased;
                    r.Put("c11", $"{op.State} {gateZero} {endEdge} {nextEdge}");
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                }

                // 12. maps_read_zero_while_waiting (even when sampled earlier in the start frame)
                using (var map = new InputActionMap("c12"))
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/w");
                    map.Enable();
                    Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.W));
                    Jage.Input.Input.Update();
                    float before = act.Value;
                    var op = act.StartRebind(0);
                    float afterInSameFrame = act.Value;
                    bool edgesInSameFrame = act.WasPressed || act.WasReleased;
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.W });
                    float whileWaiting = act.Value;
                    op.Cancel();
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    r.Put("c12", $"{before} {afterInSameFrame} {edgesInSameFrame} {whileWaiting}");
                }

                // 13. stick_needs_a_crossing (resting >= 0.25, diagonal, pure crossing, trigger 0.49 vs 0.5)
                using (var map = new InputActionMap("c13") { GamepadSlot = (int)pad.Slot })
                {
                    var axis = map.Add("Axis", InputActionKind.Axis).Bind("<Gamepad>/rightStick/x");
                    var trig = map.Add("Trig", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(0.6f, 0f) });
                    var op = axis.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(0.6f, 0f) });
                    bool restIgnored = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(0.2f, 0f) });
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(0.7f, 0.6f) });
                    bool diagIgnored = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, null, pad, new GamepadState { LeftStick = new Vec2(0.7f, 0f) });
                    string stickMatch = $"{op.State}:{op.Result?.Path}:{op.Result?.Direction.ToString(CultureInfo.InvariantCulture)}";

                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                    var op2 = trig.StartRebind(0);
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, pad, new GamepadState { RightTrigger = 0.49f });
                    bool belowThresh = op2.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, null, pad, new GamepadState { RightTrigger = 0.5f });
                    string trigMatch = $"{op2.State}:{op2.Result?.Path}";
                    Pump(r.Simulation, dt, null, pad, new GamepadState());
                    r.Put("c13", $"{restIgnored} {diagIgnored} {stickMatch} {belowThresh} {trigMatch}");
                }

                // 14. composite_parts_in_order (Part.All, sibling rejection, Part.Positive alone, SetBindingPart sibling conflict)
                using (var map = new InputActionMap("c14"))
                {
                    var move = map.Add("Move", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w");
                    map.Enable();
                    var op = move.StartRebind(0);
                    string partDone = "";
                    string rej = "";
                    op.PartCompleted += (pt, p) => partDone = pt + ":" + p;
                    op.Rejected += (p, why) => rej = p + ":" + why;
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.J });
                    bool waitsPos = op.State == RebindState.Waiting && op.WaitingFor == BindingPart.Positive;
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    Pump(r.Simulation, dt, new[] { Key.J });  // same key rejected as Excluded
                    bool stillPos = op.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    Pump(r.Simulation, dt, new[] { Key.K });
                    Services.Frame(r.Simulation, dt);
                    string allDone = $"{waitsPos} {partDone} {stillPos} {rej} {op.State} {op.Result?.NegativePath} {op.Result?.PositivePath}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    // Part.Positive alone rejects sibling J
                    var op2 = move.StartRebind(0, new RebindOptions { Part = BindingPart.Positive });
                    string rej2 = "";
                    op2.Rejected += (p, why) => rej2 = p + ":" + why;
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.J });
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    bool posWaiting = op2.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, new[] { Key.L });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    // SetBindingPart with sibling -> Refused, Conflict
                    var sib = move.SetBindingPart(0, BindingPart.Positive, "<Keyboard>/j", RebindConflicts.Report);
                    r.Put("c14", $"{allDone}|{posWaiting} {rej2} {op2.Result?.PositivePath}|{sib.State} {sib.Reason} {sib.Conflicts.Count} {sib.Conflicts[0].Part}");
                }

                // 15. device_mask (Gamepad rejects key with DeviceNotListened, takes pad button)
                using (var map = new InputActionMap("c15") { GamepadSlot = (int)pad.Slot })
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
                    map.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState());
                    var op = act.StartRebind(0, new RebindOptions { Devices = InputDeviceKinds.Gamepad });
                    string rej = "";
                    op.Rejected += (p, why) => rej = p + ":" + why;
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.G });
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState().WithButton(GamepadButton.North));
                    Services.Frame(r.Simulation, dt);
                    r.Put("c15", $"{rej} {op.State} {op.Result?.Path}");
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState());
                }

                // 16. mouse_axes_only_when_allowed
                using (var map = new InputActionMap("c16"))
                {
                    var look = map.Add("Look", InputActionKind.Axis).Bind("<Gamepad>/rightStick/x");
                    map.Enable();
                    Pump(r.Simulation, dt, null, null, null, new MouseState { PositionFromTop = new Vec2(100, 100) });
                    var opOff = look.StartRebind(0, new RebindOptions { AllowMouseAxes = false });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, null, null, new MouseState { PositionFromTop = new Vec2(200, 100) });
                    bool ignoredWhenOff = opOff.State == RebindState.Waiting;
                    opOff.Cancel();
                    Services.Frame(r.Simulation, dt);

                    int thresh = Math.Max(48, Screen.Height / 15);
                    Pump(r.Simulation, dt, null, null, null, new MouseState { PositionFromTop = new Vec2(100, 100) });
                    var opOn = look.StartRebind(0, new RebindOptions { AllowMouseAxes = true });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, null, null, null, new MouseState { PositionFromTop = new Vec2(100 + thresh - 10, 100) });
                    bool belowThresh = opOn.State == RebindState.Waiting;
                    Pump(r.Simulation, dt, null, null, null, new MouseState { PositionFromTop = new Vec2(100 + thresh + 10, 100) });
                    r.Put("c16", $"{ignoredWhenOff} {belowThresh} {opOn.State} {opOn.Result?.Path} {opOn.Result?.Direction.ToString(CultureInfo.InvariantCulture)}");
                }

                // 17. superseded_and_disposed (and Disable does NOT cancel)
                {
                    var map = new InputActionMap("c17");
                    var a1 = map.Add("A1", InputActionKind.Button).Bind("<Keyboard>/a");
                    var a2 = map.Add("A2", InputActionKind.Button).Bind("<Keyboard>/b");
                    map.Enable();
                    var op1 = a1.StartRebind(0);
                    var op2 = a2.StartRebind(0);
                    bool sup = op1.State == RebindState.Cancelled && op1.Result?.Reason == RebindReason.Superseded && ReferenceEquals(RebindOperation.Active, op2);
                    map.Disable();
                    bool survivesDisable = op2.State == RebindState.Waiting && ReferenceEquals(RebindOperation.Active, op2);
                    map.Dispose();
                    bool disp = op2.State == RebindState.Cancelled && op2.Result?.Reason == RebindReason.MapDisposed && RebindOperation.Active == null && !InputActionMap.InputGated;
                    Services.Frame(r.Simulation, dt);
                    r.Put("c17", $"{sup} {survivesDisable} {disp}");
                }

                // 18. handlers_run_at_the_next_frame_start_in_order + GetResult throws while Waiting
                using (var map = new InputActionMap("c18"))
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    var op = act.StartRebind(0);
                    bool getThrew = false;
                    try { _ = op.GetAwaiter().GetResult(); }
                    catch (InvalidOperationException) { getThrew = true; }
                    var order = new List<string>();
                    op.Completed += _ => order.Add("completed");
                    op.GetAwaiter().OnCompleted(() => order.Add("continuation"));
                    uint sysId = AddOrderProbe(r.Simulation, order);
                    Services.Frame(r.Simulation, dt);  // start frame
                    order.Clear();
                    Pump(r.Simulation, dt, new[] { Key.F });  // ending frame
                    bool notYet = !order.Contains("completed") && !order.Contains("continuation");
                    order.Clear();
                    Pump(r.Simulation, dt, Array.Empty<Key>());  // next frame: StartFrame runs before sim_present!
                    r.Simulation.RemoveSystem(sysId);
                    r.Put("c18", $"{getThrew} {notYet} {string.Join(",", order)}");
                }

                // 19. a_host_cancel_ends_the_operation
                using (var map = new InputActionMap("c19"))
                {
                    var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
                    map.Enable();
                    var op = act.StartRebind(0);
                    bool ran = false;
                    op.Completed += _ => ran = true;
                    typeof(InputActionMap).GetMethod("CancelForHost", BindingFlags.NonPublic | BindingFlags.Static)!.Invoke(null, null);
                    bool immediate = op.State == RebindState.Cancelled && op.Result?.Reason == RebindReason.CancelCall && RebindOperation.Active == null && !InputActionMap.InputGated && !ran;
                    Services.Frame(r.Simulation, dt);
                    r.Put("c19", $"{immediate} {ran}");
                }

                // 20. an_unload_ends_the_operation_and_frees_the_context (ReleaseAll drops handlers without running them, clears gate, collects)
                {
                    var res20 = UnloadEndsOperationAndCollects();
                    r.Put("c20", res20);
                }

                // 21. every_key_and_pad_button_has_a_control_name
                using (var probeMap = new InputActionMap("c21"))
                {
                    var probeAct = probeMap.Add("Probe", InputActionKind.Button).Bind("<Keyboard>/a");
                    var missing = new List<string>();
                    foreach (var kb in Keyboard.Current.AllKeys)
                    {
                        if (string.IsNullOrEmpty(kb.Name)) { missing.Add("Key." + kb.Key); continue; }
                        try { probeAct.SetBinding(0, "<Keyboard>/" + kb.Name); }
                        catch (ArgumentException) { missing.Add("Key." + kb.Key); }
                    }
                    foreach (var c in Gamepad.At(0)!.AllControls)
                    {
                        if (string.IsNullOrEmpty(c.Name)) { missing.Add("Pad." + c.Name); continue; }
                        try { probeAct.SetBinding(0, "<Gamepad>/" + c.Name); }
                        catch (ArgumentException) { missing.Add("Pad." + c.Name); }
                    }
                    r.Put("c21", missing.Count == 0 ? "ok" : string.Join(",", missing));
                }

                // 22. option_errors_throw
                using (var map = new InputActionMap("c22"))
                {
                    var btn = map.Add("Btn", InputActionKind.Button).Bind("<Keyboard>/a");
                    var comp = map.Add("Comp", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w");
                    bool Threw<TEx>(Action a) where TEx : Exception
                    {
                        try { a(); return false; }
                        catch (TEx) { return true; }
                    }
                    bool ok =
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(-1)) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(1)) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { Threshold = 0.2f })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { Threshold = 0.96f })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { Threshold = float.NaN })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { GamepadSlot = -3 })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { GamepadSlot = 8 })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { TimeoutSeconds = -1f })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { TimeoutSeconds = float.NaN })) &&
                        Threw<ArgumentOutOfRangeException>(() => btn.StartRebind(0, new RebindOptions { TimeoutSeconds = float.PositiveInfinity })) &&
                        Threw<ArgumentException>(() => btn.StartRebind(0, new RebindOptions { Devices = InputDeviceKinds.None })) &&
                        Threw<ArgumentException>(() => btn.StartRebind(0, new RebindOptions { Part = BindingPart.Negative })) &&
                        Threw<ArgumentException>(() => { var o = new RebindOptions(); o.Exclude.Add("<Keyboard>/nope"); btn.StartRebind(0, o); }) &&
                        Threw<ArgumentException>(() => { var o = new RebindOptions(); o.Cancel.Add("<Keyboard>/nope"); btn.StartRebind(0, o); }) &&
                        Threw<ArgumentException>(() => comp.SetBinding(0, "<Keyboard>/f")) &&
                        Threw<ArgumentException>(() => btn.SetBindingPart(0, BindingPart.Negative, "<Keyboard>/f")) &&
                        Threw<ArgumentException>(() => btn.SetBinding(0, "<Keyboard>/nope"));
                    r.Put("c22", ok);
                }

                // 23. idle_cost, listening_cost (rest + repeated excluded press), rebind_allocations
                {
                    // idle_cost: 100 actions x 10,000 frames, 0 bytes allocated; measure net sample time over empty EndFrame baseline
                    using var idleMap = new InputActionMap("c23-idle");
                    var acts = new InputAction[100];
                    for (int i = 0; i < 100; ++i)
                        acts[i] = idleMap.Add("A" + i.ToString(CultureInfo.InvariantCulture), InputActionKind.Button).Bind("<Keyboard>/a");
                    Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Array.Empty<Key>()));
                    Jage.Input.Input.Update();
                    for (int w = 0; w < 200; ++w) Services.EndFrame(dt);
                    long bt0 = Stopwatch.GetTimestamp();
                    for (int f = 0; f < 10000; ++f) Services.EndFrame(dt);
                    long bt1 = Stopwatch.GetTimestamp();
                    idleMap.Enable();
                    for (int w = 0; w < 200; ++w)
                    {
                        for (int i = 0; i < 100; ++i) _ = acts[i].Value;
                        Services.EndFrame(dt);
                    }
                    var a0 = ThreadAllocations.StartEmpty();
                    long t0 = Stopwatch.GetTimestamp();
                    for (int f = 0; f < 10000; ++f)
                    {
                        for (int i = 0; i < 100; ++i) _ = acts[i].Value;
                        Services.EndFrame(dt);
                    }
                    long t1 = Stopwatch.GetTimestamp();
                    long idleAlloc = a0.Bytes;
                    double nsPerSample = Math.Max(0.0, (t1 - t0) - (bt1 - bt0)) * 1e9 / Stopwatch.Frequency / (10000.0 * 100.0);
                    idleMap.Disable();

                    // listening_cost: 8 virtual pads at rest + 4 keys held, 10,000 waiting frames -> 0 bytes allocated
                    var extraPads = new List<Gamepad>();
                    for (int s = 0; s < 6; ++s) extraPads.Add(Gamepad.AddVirtual());
                    var heldFour = new KeyboardState(Key.W, Key.A, Key.S, Key.D);
                    Jage.Input.Input.Inject(Keyboard.Current, heldFour);
                    Jage.Input.Input.Update();
                    Jage.Input.Input.Inject(Keyboard.Current, heldFour);
                    Jage.Input.Input.Update();  // clear KeyDown edges from frame_events while keeping 4 keys held
                    for (int w = 0; w < 200; ++w) Services.EndFrame(dt);
                    long lb0 = Stopwatch.GetTimestamp();
                    for (int f = 0; f < 10000; ++f) Services.EndFrame(dt);
                    long lb1 = Stopwatch.GetTimestamp();
                    var listenOp = acts[0].StartRebind(0);
                    Services.EndFrame(dt);  // start frame
                    // Warm up listener path
                    for (int w = 0; w < 200; ++w) Services.EndFrame(dt);
                    var l0 = ThreadAllocations.StartEmpty();
                    long lt0 = Stopwatch.GetTimestamp();
                    for (int f = 0; f < 10000; ++f) Services.EndFrame(dt);
                    long lt1 = Stopwatch.GetTimestamp();
                    long listenAlloc = l0.Bytes;
                    double usPerListenFrame = Math.Max(0.0, (lt1 - lt0) - (lb1 - lb0)) * 1e6 / Stopwatch.Frequency / 10000.0;
                    if (listenOp.State != RebindState.Waiting) throw new InvalidOperationException("listening_cost op ended early: " + listenOp.State);

                    // Repeated excluded key press: 0 bytes allocated after first excluded press frame
                    var superDown = new KeyboardState(Key.LeftSuper);
                    var emptyKb = new KeyboardState(Array.Empty<Key>());
                    var fDown = new KeyboardState(Key.F);
                    Jage.Input.Input.Inject(Keyboard.Current, superDown);
                    Jage.Input.Input.Update();
                    Services.EndFrame(dt);
                    Services.StartFrame();
                    Jage.Input.Input.Inject(Keyboard.Current, emptyKb);
                    Jage.Input.Input.Update();
                    Services.EndFrame(dt);
                    var ex0 = ThreadAllocations.StartEmpty();
                    for (int f = 0; f < 50; ++f)
                    {
                        Jage.Input.Input.Inject(Keyboard.Current, superDown);
                        Jage.Input.Input.Update();
                        Services.EndFrame(dt);
                        Jage.Input.Input.Inject(Keyboard.Current, emptyKb);
                        Jage.Input.Input.Update();
                        Services.EndFrame(dt);
                    }
                    long excludedRepeatAlloc = ex0.Bytes;
                    listenOp.Cancel();
                    Services.EndFrame(dt);
                    Services.StartFrame();
                    foreach (var ep in extraPads) ep.RemoveVirtual();

                    // rebind_allocations: one full Start -> End -> StartFrame cycle
                    Jage.Input.Input.Inject(Keyboard.Current, emptyKb);
                    Jage.Input.Input.Update();
                    Services.EndFrame(dt);
                    var r0 = ThreadAllocations.StartEmpty();
                    long rt0 = Stopwatch.GetTimestamp();
                    var oneOp = acts[1].StartRebind(0);
                    Services.EndFrame(dt);
                    Jage.Input.Input.Inject(Keyboard.Current, fDown);
                    Jage.Input.Input.Update();
                    Services.EndFrame(dt);
                    Services.StartFrame();
                    long rt1 = Stopwatch.GetTimestamp();
                    long rebindBytes = r0.Bytes;
                    double rebindUs = (rt1 - rt0) * 1e6 / Stopwatch.Frequency;
                    Jage.Input.Input.Inject(Keyboard.Current, emptyKb);
                    Jage.Input.Input.Update();
                    Services.EndFrame(dt);

                    r.Put("c23.alloc", $"{idleAlloc} {listenAlloc} {excludedRepeatAlloc} {rebindBytes}");
                    r.Put("c23.time", $"{nsPerSample.ToString("F2", CultureInfo.InvariantCulture)} {usPerListenFrame.ToString("F3", CultureInfo.InvariantCulture)} {rebindUs.ToString("F2", CultureInfo.InvariantCulture)}");
                }

                // 24. composite_all_is_atomic_on_refuse_and_cancel
                using (var map = new InputActionMap("c24") { GamepadSlot = (int)pad.Slot })
                {
                    var throttle = map.Add("Throttle", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w");
                    var jump = map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/w");
                    map.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    var op1 = throttle.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Refuse });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.W });
                    string partA = $"{op1.State} {op1.Result?.Reason} {throttle.Bindings[0].Negative} {throttle.Bindings[0].Positive} {jump.Bindings[0].Path}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    jump.SetBinding(0, "<Keyboard>/k");
                    var op2 = throttle.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Unbind });
                    string partEvt = "";
                    op2.PartCompleted += (p, path) => partEvt = p + ":" + path;
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.K });
                    bool untouchedMid = throttle.Bindings[0].Negative == "<Keyboard>/s" && throttle.Bindings[0].Positive == "<Keyboard>/w" && jump.Bindings[0].Path == "<Keyboard>/k";
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    Pump(r.Simulation, dt, new[] { Key.Escape });
                    bool untouchedAfter = throttle.Bindings[0].Negative == "<Keyboard>/s" && throttle.Bindings[0].Positive == "<Keyboard>/w" && jump.Bindings[0].Path == "<Keyboard>/k";
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    r.Put("c24", $"{partA}|{partEvt} {untouchedMid} {op2.State} {op2.Result?.Reason} {untouchedAfter}");
                }

                // 25. swap_checks_target_slot_and_refuses_duplicate_composite_target
                using (var p1 = new InputActionMap("c25-p1") { GamepadSlot = (int)pad.Slot })
                using (var p2 = new InputActionMap("c25-p2") { GamepadSlot = (int)pad2.Slot })
                {
                    var jump = p1.Add("Jump", InputActionKind.Button).Bind("<Gamepad>/dpad/down");
                    var throttle = p2.Add("Throttle", InputActionKind.Axis).BindAxis("<Gamepad>/dpad/down", "<Keyboard>/w");
                    p1.Enable();
                    p2.Enable();
                    Pump(r.Simulation, dt, Array.Empty<Key>(), pad, new GamepadState());
                    var op1 = jump.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Swap, ConflictMaps = { p2 } });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.W });
                    string slotCase = $"{op1.State} {op1.Result?.Reason} {jump.Bindings[0].Path} {throttle.Bindings[0].Negative} {throttle.Bindings[0].Positive}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());

                    var mod = p1.Add("Mod", InputActionKind.Axis).BindAxis("<Keyboard>/leftShift", "<Keyboard>/shift");
                    var act = p1.Add("Act", InputActionKind.Button).Bind("<Keyboard>/f");
                    var op2 = act.StartRebind(0, new RebindOptions { Conflicts = RebindConflicts.Swap });
                    Services.Frame(r.Simulation, dt);
                    Pump(r.Simulation, dt, new[] { Key.LeftShift });
                    string dupCase = $"{op2.State} {op2.Result?.Reason} {act.Bindings[0].Path} {mod.Bindings[0].Negative} {mod.Bindings[0].Positive}";
                    Pump(r.Simulation, dt, Array.Empty<Key>());
                    r.Put("c25", $"{slotCase}|{dupCase}");
                }
            }
            finally
            {
                pad.RemoveVirtual();
                pad2.RemoveVirtual();
                Jage.Input.Input.ResetInjected();
            }
        });

        private static List<string>? _orderProbeList;

        [UnmanagedCallersOnly]
        private static void OrderProbeMain(JageWorld* w, JageTick* t, void* u) => _orderProbeList?.Add("system");

        private static uint AddOrderProbe(Simulation sim, List<string> order)
        {
            _orderProbeList = order;
            byte[] name = Encoding.UTF8.GetBytes("sv-rebind-order\0");
            fixed (byte* pn = name)
            {
                var d = new JageSystemDesc
                {
                    name = pn,
                    group = (uint)SystemGroup.Presentation,
                    main = &OrderProbeMain,
                };
                return Engine.Api->sim_add_system(sim.Handle, &d);
            }
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static WeakReference CreateUnloadTarget(bool[] handlerRan)
        {
            var map = new InputActionMap("c20-unload");
            var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
            map.Enable();
            var op = act.StartRebind(0);
            op.Completed += _ => handlerRan[0] = true;
            return new WeakReference(map);
        }

        private static string UnloadEndsOperationAndCollects()
        {
            bool[] handlerRan = { false };
            WeakReference weak = CreateUnloadTarget(handlerRan);
            typeof(InputActionMap).GetMethod("ReleaseAll", BindingFlags.NonPublic | BindingFlags.Static)!.Invoke(null, null);
            bool activeNull = RebindOperation.Active == null;
            bool gateOff = !InputActionMap.InputGated;
            Services.StartFrame();
            bool noHandler = !handlerRan[0];
            for (int i = 0; i < 6 && weak.IsAlive; ++i) { GC.Collect(); GC.WaitForPendingFinalizers(); }
            bool collected = !weak.IsAlive;
            return $"{activeNull} {gateOff} {noHandler} {collected}";
        }

        [UnmanagedCallersOnly]
        public static int InputRebindNative(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const float dt = 1f / 60f;
            using var map = new InputActionMap("native-rebind");
            var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
            map.Enable();
            var op = act.StartRebind(0);
            Services.Frame(r.Simulation, dt);  // start frame (do not poll queued native key yet)
            Jage.Input.Input.Update();  // polls the queued KeyDown(Unknown, native_key=1015)
            Services.Frame(r.Simulation, dt);
            string display = act.Bindings[0].DisplayName;
            bool reads = act.IsPressed;
            r.Put("native", $"{op.State} {op.Result?.Path} {display} {reads}");
        });

        [UnmanagedCallersOnly]
        public static int InputRebindFocus(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const float dt = 1f / 60f;
            using var map = new InputActionMap("focus-rebind");
            var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
            map.Enable();
            var op = act.StartRebind(0);
            Services.Frame(r.Simulation, dt);  // start frame
            Services.Frame(r.Simulation, dt);  // focus is false -> Cancelled, FocusLost
            r.Put("focus", $"{op.State} {op.Result?.Reason} {act.Bindings[0].Path} {InputActionMap.InputGated}");
        });

        [UnmanagedCallersOnly]
        public static int InputRebindNoWindow(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const float dt = 1f / 60f;
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Services.Frame(r.Simulation, dt);
            using var map = new InputActionMap("no-window-rebind");
            var act = map.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
            map.Enable();
            var op = act.StartRebind(0);
            Services.Frame(r.Simulation, dt);
            Pump(r.Simulation, dt, Array.Empty<Key>());
            bool waits = op.State == RebindState.Waiting;
            Pump(r.Simulation, dt, new[] { Key.J });
            Pump(r.Simulation, dt, Array.Empty<Key>());
            r.Put("no_window", $"{Application.IsFocused} {waits} {op.State} {act.Bindings[0].Path}");
            op.Cancel();
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            Services.Frame(r.Simulation, dt);
        });

        [UnmanagedCallersOnly]
        public static int InputRebindScopes(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using (var map = new InputActionMap("scopes-apart"))
            {
                var use = map.Add("Use", InputActionKind.Button).Bind("<Keyboard>/f").InScopes("foot");
                var leave = map.Add("Leave", InputActionKind.Button).Bind("<Keyboard>/e").InScopes("vehicle");
                var pause = map.Add("Pause", InputActionKind.Button).Bind("<Keyboard>/p");
                using var copy = map.Clone();
                r.Put("clone", $"{copy["Use"].RunsWith(copy["Leave"])} {string.Join(",", copy.Scopes)}");
                var apart = use.SetBinding(0, "<Keyboard>/e", RebindConflicts.Refuse);
                var always = use.SetBinding(0, "<Keyboard>/p", RebindConflicts.Refuse);
                r.Put("apart", $"{use.RunsWith(leave)} {use.RunsWith(pause)} {apart.State} {always.State} {always.Reason} {use.Bindings[0].Path} {leave.Bindings[0].Path} {string.Join(",", map.Scopes)}");
            }
            using (var map = new InputActionMap("scopes-swap"))
            {
                var use = map.Add("Use", InputActionKind.Button).Bind("<Keyboard>/q").InScopes("foot");
                var horn = map.Add("Horn", InputActionKind.Button).Bind("<Keyboard>/e").InScopes("foot", "vehicle");
                var leave = map.Add("Leave", InputActionKind.Button).Bind("<Keyboard>/q").InScopes("vehicle");
                bool can = use.CanSwap(0, BindingPart.Whole, "<Keyboard>/e");
                var swap = use.SetBinding(0, "<Keyboard>/e", RebindConflicts.Swap);
                r.Put("swap", $"{can} {swap.State} {swap.Reason} {use.Bindings[0].Path} {horn.Bindings[0].Path} {leave.Bindings[0].Path}");
                leave.SetBinding(0, "<Keyboard>/l");
                bool free = use.CanSwap(0, BindingPart.Whole, "<Keyboard>/e");
                var done = use.SetBinding(0, "<Keyboard>/e", RebindConflicts.Swap);
                r.Put("swap_free", $"{free} {done.State} {use.Bindings[0].Path} {horn.Bindings[0].Path}");
            }
            using (var map = new InputActionMap("scopes-replace"))
            {
                var use = map.Add("Use", InputActionKind.Button).Bind("<Keyboard>/q").InScopes("foot");
                var talk = map.Add("Talk", InputActionKind.Button).Bind("<Keyboard>/e").InScopes("foot");
                var leave = map.Add("Leave", InputActionKind.Button).Bind("<Keyboard>/e").InScopes("vehicle");
                string json = map.ToJson().Replace("scopes-replace", "scopes-read");
                var replace = use.SetBinding(0, "<Keyboard>/e", RebindConflicts.Unbind);
                r.Put("replace", $"{replace.State} {replace.Conflicts.Count} [{talk.Bindings[0].Path}] {leave.Bindings[0].Path}");
                bool read = InputActionMap.TryParse(json, out var back, out string error);
                r.Put("json", $"{json.Contains("\"version\": 2")} {json.Contains("\"scopes\"")} {read} {(read ? string.Join(",", back["Leave"].Scopes) : error)}");
                back.Dispose();
                string old = json.Replace("\"version\": 2", "\"version\": 1");
                bool oldRead = InputActionMap.TryParse(old, out var oldMap, out string oldError);
                string later = json.Replace("\"version\": 2", "\"version\": 3");
                bool laterRead = InputActionMap.TryParse(later, out var laterMap, out string laterError);
                r.Put("versions", $"{oldRead} {oldError}|{laterRead} {laterError}");
                oldMap.Dispose();
                laterMap.Dispose();
            }
            using (var map = new InputActionMap("scopes-none"))
            {
                map.Add("Use", InputActionKind.Button).Bind("<Keyboard>/q");
                r.Put("plain", $"{map.ToJson().Contains("\"version\": 1")} {map.ToJson().Contains("\"scopes\"")} {map.Scopes.Count}");
            }
        });

        private static InputActionMap? _gateMap;
        private static RebindOperation? _gateOp;

        [UnmanagedCallersOnly]
        public static int InputRebindGateStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _gateMap?.Dispose();
            _gateMap = new InputActionMap("gate-rebind");
            var act = _gateMap.Add("Act", InputActionKind.Button).Bind("<Keyboard>/space");
            _gateMap.Enable();
            _gateOp = act.StartRebind(0);
            r.Put("waiting", $"{_gateOp.State} {InputActionMap.InputGated}");
        });

        [UnmanagedCallersOnly]
        public static int InputRebindGateEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _gateOp?.Cancel();
            _gateMap?.Dispose();
            _gateOp = null;
            _gateMap = null;
            Services.StartFrame();
            r.Put("ended", $"{RebindOperation.Active == null} {!InputActionMap.InputGated}");
        });

        // Starts a rebind with zero Suspending/Resumed handlers so C++ can call notify_suspending directly.
        private static InputActionMap? _suspendNoHandlerMap;
        private static RebindOperation? _suspendNoHandlerOp;
        private static bool _suspendNoHandlerCompleted;

        [UnmanagedCallersOnly]
        public static int InputRebindSuspendStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _suspendNoHandlerMap?.Dispose();
            _suspendNoHandlerCompleted = false;
            _suspendNoHandlerMap = new InputActionMap("suspend-no-handler");
            var act = _suspendNoHandlerMap.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
            _suspendNoHandlerMap.Enable();
            _suspendNoHandlerOp = act.StartRebind(0);
            _suspendNoHandlerOp.Completed += _ => _suspendNoHandlerCompleted = true;
            r.Put("started", $"{_suspendNoHandlerOp.State} {InputActionMap.InputGated}");
        });

        [UnmanagedCallersOnly]
        public static int InputRebindSuspendCheck(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Services.StartFrame();
            string state = _suspendNoHandlerOp != null ? $"{_suspendNoHandlerOp.State} {_suspendNoHandlerOp.Result?.Reason}" : "none";
            bool gated = InputActionMap.InputGated;
            bool completed = _suspendNoHandlerCompleted;
            _suspendNoHandlerMap?.Dispose();
            _suspendNoHandlerMap = null;
            _suspendNoHandlerOp = null;
            r.Put("checked", $"{state} {gated} {completed}");
        });

        [UnmanagedCallersOnly]
        public static int InputOverridesTests(byte* utf8, int length) => Call(utf8, length, r =>
        {
            InputActionMap MakeDefaults(string name = "Gameplay")
            {
                var m = new InputActionMap(name);
                m.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
                m.Add("Throttle", InputActionKind.Axis).BindAxis("<Keyboard>/s", "<Keyboard>/w").Bind("<Gamepad>/rightTrigger").Bind("<Gamepad>/leftStick/y");
                return m;
            }

            // 1. round_trip
            using (var m1 = MakeDefaults())
            using (var m2 = MakeDefaults())
            {
                m1["Jump"].SetBinding(0, "<Keyboard>/f");
                m1["Throttle"].SetBindingPart(0, BindingPart.Positive, "<Keyboard>/upArrow");
                string json = m1.OverridesToJson();
                bool ok = m2.ApplyOverrides(json, out string dropped, out string err);
                r.Put("o1", $"{ok} {dropped.Length} {err.Length} {m2["Jump"].Bindings[0].Path} {m2["Throttle"].Bindings[0].Positive}");
            }

            // 2. stale_was_is_dropped_and_named
            using (var m = MakeDefaults())
            {
                string doc = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/e\"},\"now\":{\"path\":\"<Keyboard>/f\"}}]}]}]}";
                bool ok = m.ApplyOverrides(doc, out string dropped, out string err);
                r.Put("o2", $"{ok} {err.Length} {m["Jump"].Bindings[0].Path} {dropped.Contains("Gameplay/Jump[0]: the default changed from <Keyboard>/e to <Keyboard>/space", StringComparison.Ordinal)}");
            }

            // 3. newer_version_is_refused_and_changes_nothing; wrong_format_is_refused
            using (var m = MakeDefaults())
            {
                bool v2 = m.ApplyOverrides("{\"format\":\"jage-input-overrides\",\"version\":2,\"maps\":[]}", out _, out string e2);
                bool wf = m.ApplyOverrides("{\"format\":\"other\",\"version\":1,\"maps\":[]}", out _, out string ef);
                bool rb = m.ApplyOverrides("{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"replace\":[],\"bindings\":[]}]}]}", out _, out string erb);
                r.Put("o3", $"{v2} {e2.Contains("version 2", StringComparison.Ordinal)} {wf} {ef.Length > 0} {rb} {erb.Length > 0} {!m.HasOverrides}");
            }

            // 4. the_whole_map_document_still_applies (and round-trips as replace)
            using (var m1 = MakeDefaults())
            using (var m2 = MakeDefaults())
            {
                bool ok1 = m1.ApplyOverrides("{\"format\":\"jage-input-actions\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"path\":\"<Keyboard>/k\"}]}]}", out string e1);
                string ovJson = m1.OverridesToJson();
                bool hasReplace = ovJson.Contains("\"replace\"", StringComparison.Ordinal);
                bool ok2 = m2.ApplyOverrides(ovJson, out string d2, out string e2);
                bool bad = m1.ApplyOverrides("{\"format\":\"jage-input-actions\",\"actions\":[{\"name\":\"Nope\",\"bindings\":[{\"path\":\"<Keyboard>/x\"}]}]}", out string eb);
                r.Put("o4", $"{ok1} {e1.Length} {hasReplace} {ok2} {d2.Length} {e2.Length} {m2["Jump"].Bindings[0].Path} {bad} {eb}");
            }

            // 5. unknown_action_index_control_are_dropped_by_name
            using (var m = MakeDefaults())
            {
                string doc = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[" +
                    "{\"name\":\"Missing\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/a\"},\"now\":{\"path\":\"<Keyboard>/b\"}}]}," +
                    "{\"name\":\"Jump\",\"bindings\":[" +
                    "{\"index\":5,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/f\"}}," +
                    "{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/notakey\"}}," +
                    "{\"index\":1,\"was\":{\"path\":\"<Gamepad>/buttonSouth\"},\"now\":{\"path\":\"<Gamepad>/buttonEast\"}}" +
                    "]}]}]}";
                bool ok = m.ApplyOverrides(doc, out string dropped, out string err);
                bool hasMissing = dropped.Contains("Gameplay/Missing", StringComparison.Ordinal);
                bool hasIdx = dropped.Contains("Gameplay/Jump[5]", StringComparison.Ordinal);
                bool hasCtrl = dropped.Contains("Gameplay/Jump[0]", StringComparison.Ordinal);
                r.Put("o5", $"{ok} {err.Length} {hasMissing} {hasIdx} {hasCtrl} {m["Jump"].Bindings[1].Path}");
            }

            // 6. unbind_and_added_binding_round_trip; 9th dropped; AddBinding returns -1 at 8; ResetBinding shifts added down
            using (var m1 = MakeDefaults())
            using (var m2 = MakeDefaults())
            {
                m1["Jump"].SetBinding(0, "");
                int i2 = m1["Jump"].AddBinding("<Keyboard>/g");
                int i3 = m1["Jump"].AddBinding("<Keyboard>/h");
                string json = m1.OverridesToJson();
                bool ok = m2.ApplyOverrides(json, out string dropped, out string err);
                bool rt = ok && dropped.Length == 0 && err.Length == 0 && m2["Jump"].Bindings[0].IsUnbound && m2["Jump"].Bindings.Count == 4 && m2["Jump"].Bindings[2].Path == "<Keyboard>/g" && m2["Jump"].Bindings[3].Path == "<Keyboard>/h";
                m2["Jump"].ResetBinding(2);
                bool shifted = m2["Jump"].Bindings.Count == 3 && m2["Jump"].Bindings[2].Path == "<Keyboard>/h";
                while (m2["Jump"].Bindings.Count < 8) _ = m2["Jump"].AddBinding("<Keyboard>/q");
                int ninth = m2["Jump"].AddBinding("<Keyboard>/z");
                string ninthDoc = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":8,\"was\":{},\"now\":{\"path\":\"<Keyboard>/z\"}}]}]}]}";
                bool ok9 = m2.ApplyOverrides(ninthDoc, out string drop9, out _);
                r.Put("o6", $"{i2} {i3} {rt} {shifted} {ninth} {ok9} {drop9.Contains("maximum of 8", StringComparison.Ordinal)}");
            }

            // 7. parameters_override: invert without control change; set back to default removes entry
            using (var m1 = MakeDefaults())
            using (var m2 = MakeDefaults())
            {
                m1["Throttle"].SetBindingParameters(2, invert: true);
                bool ov1 = m1["Throttle"].IsOverridden(2) && m1.HasOverrides;
                string json = m1.OverridesToJson();
                bool ok = m2.ApplyOverrides(json, out _, out _);
                bool applied = ok && m2["Throttle"].Bindings[2].Invert;
                m1["Throttle"].SetBindingParameters(2, invert: false);
                bool clean = !m1["Throttle"].IsOverridden(2) && !m1.HasOverrides;
                r.Put("o7", $"{ov1} {applied} {clean}");
            }

            // 8. reset_binding_action_map
            using (var m = MakeDefaults())
            {
                m["Jump"].SetBinding(0, "<Keyboard>/f");
                m["Jump"].SetBinding(1, "<Gamepad>/buttonEast");
                m["Throttle"].SetBindingParameters(2, invert: true);
                m["Jump"].ResetBinding(0);
                bool b0 = m["Jump"].Bindings[0].Path == "<Keyboard>/space" && m["Jump"].Bindings[1].Path == "<Gamepad>/buttonEast";
                m["Jump"].ResetBindings();
                bool actReset = !m["Jump"].IsOverridden(1) && m["Throttle"].IsOverridden(2);
                m.ResetBindings();
                bool mapReset = !m.HasOverrides && !m["Throttle"].Bindings[2].Invert;
                r.Put("o8", $"{b0} {actReset} {mapReset}");
            }

            // 9. two_maps_in_one_document
            using (var mA = MakeDefaults("MapA"))
            using (var mB = MakeDefaults("MapB"))
            using (var mA2 = MakeDefaults("MapA"))
            using (var mB2 = MakeDefaults("MapB"))
            {
                mA["Jump"].SetBinding(0, "<Keyboard>/f");
                mB["Jump"].SetBinding(0, "<Keyboard>/g");
                string both = InputOverrides.ToJson(new[] { mA, mB });
                // Instance method on mA2 ignores MapB (neither applies nor drops)
                bool single = mA2.ApplyOverrides(both, out string singleDrop, out string singleErr);
                bool multi = InputOverrides.Apply(new[] { mB2 }, both, out string multiDrop, out string multiErr);
                r.Put("o9", $"{single} {singleDrop.Length} {singleErr.Length} {mA2["Jump"].Bindings[0].Path} {multi} {multiErr.Length} {mB2["Jump"].Bindings[0].Path} {multiDrop.Contains("MapA", StringComparison.Ordinal)}");
            }

            // 10. a_composite_with_one_unbound_part_round_trips
            using (var m1 = MakeDefaults())
            using (var m2 = MakeDefaults())
            {
                m1["Throttle"].SetBindingPart(0, BindingPart.Negative, "");
                string disp = m1["Throttle"].Bindings[0].DisplayName;
                string json = m1.OverridesToJson();
                bool ok = m2.ApplyOverrides(json, out string d, out string e);
                var b = m2["Throttle"].Bindings[0];
                r.Put("o10", $"{ok} {d.Length} {e.Length} {b.IsComposite} {b.IsUnbound} {b.Negative.Length} {b.Positive} {disp}");
            }

            // 11. a_map_is_found_by_name_until_it_is_disposed (and newest wins with one warning)
            {
                int warns = 0;
                Action<int, string, string> listener = (sev, sub, msg) =>
                {
                    if (sev == 2 && sub == "input" && msg.Contains("two input action maps are named DupMap", StringComparison.Ordinal)) ++warns;
                };
                Log.Emitted += listener;
                try
                {
                    CreateNamedMapNoRef("HeldMap");
                    GC.Collect();
                    GC.WaitForPendingFinalizers();
                    var found = InputActionMap.Find("HeldMap");
                    bool keptAlive = found != null;
                    found?.Dispose();
                    bool goneAfterDispose = InputActionMap.Find("HeldMap") == null;

                    var d1 = new InputActionMap("DupMap");
                    var d2 = new InputActionMap("DupMap");
                    var d3 = new InputActionMap("DupMap");
                    bool newest = ReferenceEquals(InputActionMap.Find("DupMap"), d3);
                    d1.Dispose(); d2.Dispose(); d3.Dispose();
                    r.Put("o11", $"{keptAlive} {goneAfterDispose} {newest} {warns}");
                }
                finally
                {
                    Log.Emitted -= listener;
                }
            }

            // 12. malformed_binding_value_kinds_refuse_whole_document_without_throwing
            using (var m1 = MakeDefaults("Map1"))
            using (var m2 = MakeDefaults("Map2"))
            {
                string[] badDocs =
                {
                    "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Map1\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/f\"}}]}]},{\"name\":\"Map2\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":123}}]}]}]}",
                    "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Map1\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/f\"}}]}]},{\"name\":\"Map2\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/g\",\"invert\":\"true\"}}]}]}]}",
                    "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Map1\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/f\"}}]}]},{\"name\":\"Map2\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":0,\"was\":{\"path\":\"<Keyboard>/space\"},\"now\":{\"path\":\"<Keyboard>/g\",\"scale\":1e50}}]}]}]}",
                };
                int refusedClean = 0;
                for (int i = 0; i < badDocs.Length; ++i)
                {
                    bool threw = false;
                    bool ok = true;
                    string err = "";
                    try
                    {
                        ok = InputOverrides.Apply(new[] { m1, m2 }, badDocs[i], out _, out err);
                    }
                    catch
                    {
                        threw = true;
                    }
                    if (!threw && !ok && err.Length > 0 && !m1.HasOverrides && !m2.HasOverrides) ++refusedClean;
                }
                r.Put("o12", $"{refusedClean} {!m1.HasOverrides} {!m2.HasOverrides}");
            }

            // 13. non_default_parameters_overridden_back_to_identity_round_trip
            using (var m1 = new InputActionMap("LookMap"))
            using (var m2 = new InputActionMap("LookMap"))
            {
                m1.Add("LookY", InputActionKind.Axis).Bind(new InputBinding("<Gamepad>/rightStick/y", scale: 2f, deadZone: 0.25f) { Invert = true });
                m2.Add("LookY", InputActionKind.Axis).Bind(new InputBinding("<Gamepad>/rightStick/y", scale: 2f, deadZone: 0.25f) { Invert = true });
                m1["LookY"].SetBindingParameters(0, scale: 1f, invert: false, deadZone: -1f);
                string json = m1.OverridesToJson();
                bool ok = m2.ApplyOverrides(json, out string drop, out string err);
                var b = m2["LookY"].Bindings[0];
                r.Put("o13", $"{ok} {drop.Length} {err.Length} {m2.HasOverrides} {b.Scale == 1f} {!b.Invert} {b.DeadZone == -1f}");
            }

            // 14. split_replace_and_bindings_refused_and_shortened_replace_drops_out_of_range_index
            using (var mSplit = MakeDefaults())
            using (var mShort = MakeDefaults())
            {
                string splitSameMap = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[" +
                    "{\"name\":\"Jump\",\"replace\":[{\"path\":\"<Keyboard>/k\"}]}," +
                    "{\"name\":\"Jump\",\"bindings\":[{\"index\":1,\"was\":{\"path\":\"<Gamepad>/buttonSouth\"},\"now\":{\"path\":\"<Gamepad>/buttonEast\"}}]}" +
                    "]}]}";
                string splitTwoMaps = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[" +
                    "{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"replace\":[{\"path\":\"<Keyboard>/k\"}]}]}," +
                    "{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":1,\"was\":{\"path\":\"<Gamepad>/buttonSouth\"},\"now\":{\"path\":\"<Gamepad>/buttonEast\"}}]}]}" +
                    "]}";
                bool threw1 = false, ok1 = true; string e1 = "";
                try { ok1 = mSplit.ApplyOverrides(splitSameMap, out _, out e1); } catch { threw1 = true; }
                bool threw2 = false, ok2 = true; string e2 = "";
                try { ok2 = mSplit.ApplyOverrides(splitTwoMaps, out _, out e2); } catch { threw2 = true; }

                bool repOk = mShort.ApplyOverrides("{\"format\":\"jage-input-actions\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"path\":\"<Keyboard>/k\"}]}]}", out _);
                string idx1Doc = "{\"format\":\"jage-input-overrides\",\"version\":1,\"maps\":[{\"name\":\"Gameplay\",\"actions\":[{\"name\":\"Jump\",\"bindings\":[{\"index\":1,\"was\":{\"path\":\"<Gamepad>/buttonSouth\"},\"now\":{\"path\":\"<Gamepad>/buttonEast\"}}]}]}]}";
                bool threw3 = false, ok3 = false; string drop3 = "", e3 = "";
                try { ok3 = mShort.ApplyOverrides(idx1Doc, out drop3, out e3); } catch { threw3 = true; }
                r.Put("o14", $"{!threw1 && !ok1 && e1.Length > 0} {!threw2 && !ok2 && e2.Length > 0} {!mSplit.HasOverrides} {repOk && !threw3 && ok3 && e3.Length == 0 && drop3.Contains("Gameplay/Jump[1]", StringComparison.Ordinal) && mShort["Jump"].Bindings.Count == 1}");
            }
        });

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void CreateNamedMapNoRef(string name)
        {
            var m = new InputActionMap(name);
            m.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
        }
    }
}
