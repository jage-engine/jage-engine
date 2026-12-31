// source: own, manual 22 "Input actions"
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using Jage.Native;

namespace Jage.Input
{
    /// <summary>The device kinds a rebind listens to. Touch has no bindable control.</summary>
    [Flags]
    public enum InputDeviceKinds : byte
    {
        None = 0,
        Keyboard = 1,
        Mouse = 2,
        Gamepad = 4,
        All = 7,
        Pen = 8,
    }

    public enum RebindExpect : byte
    {
        Auto,    // from the binding: a composite takes buttons for its parts, a plain binding of an Axis action an axis, else a button
        Button,  // a key, a native key, a mouse button, a pad button, a trigger past the threshold, a stick direction
        Axis,    // a stick axis or a trigger; mouse motion and the wheel when AllowMouseAxes
    }

    public enum BindingPart : byte
    {
        Whole,
        Negative,
        Positive,
        All,  // the negative part, then the positive part
    }

    public enum RebindConflicts : byte
    {
        Report,
        Refuse,
        Swap,
        Unbind,
    }

    public enum RebindState : byte
    {
        Waiting,
        Completed,
        Cancelled,
        TimedOut,
        Refused,
    }

    public enum RebindReason : byte
    {
        None,
        CancelControl,
        CancelCall,
        FocusLost,
        MapDisposed,
        Superseded,
        Conflict,
        SwapIncompatible,
    }

    public enum RebindRejection : byte
    {
        Excluded,
        DeviceNotListened,
        KindNotExpected,
    }

    public sealed class RebindOptions
    {
        public InputDeviceKinds Devices = InputDeviceKinds.All;
        public RebindExpect Expect = RebindExpect.Auto;
        public BindingPart Part = BindingPart.Whole;  // Whole on a composite means All
        public List<string> Exclude { get; } = new() { "<Gamepad>/guide", "<Keyboard>/leftMeta", "<Keyboard>/rightMeta", "<Keyboard>/printScreen" };
        public List<string> Cancel { get; } = new() { "<Keyboard>/escape", "<Gamepad>/start" };
        public float TimeoutSeconds;                  // 0: none; counted on the host's frame clock
        public RebindConflicts Conflicts = RebindConflicts.Report;
        public List<InputActionMap> ConflictMaps { get; } = new();  // checked beside the action's own map
        public bool AllowMouseAxes;                   // mouse motion and the wheel may bind an axis
        public float Threshold = 0.5f;                // what a trigger or a stick must reach, 0.3 to 0.95
        public int GamepadSlot = -2;                  // -2: the map's pad rule; -1: any connected pad; 0 to 7: that slot
    }

    public readonly struct RebindConflict
    {
        internal RebindConflict(InputAction action, int binding, BindingPart part)
        {
            Action = action;
            Binding = binding;
            Part = part;
        }

        public InputAction Action { get; }
        public int Binding { get; }
        public BindingPart Part { get; }  // Whole, Negative or Positive
    }

    public sealed class RebindResult
    {
        internal RebindResult(RebindState state, RebindReason reason, InputAction action, int binding,
            string path, string previousPath, string negativePath, string positivePath, float direction,
            IReadOnlyList<RebindConflict> conflicts)
        {
            State = state;
            Reason = reason;
            Action = action;
            Binding = binding;
            Path = path;
            PreviousPath = previousPath;
            NegativePath = negativePath;
            PositivePath = positivePath;
            Direction = direction;
            Conflicts = conflicts;
        }

        public RebindState State { get; }
        public RebindReason Reason { get; }
        public InputAction Action { get; }
        public int Binding { get; }
        public string Path { get; }          // the new control in the saved form, "" when nothing was bound
        public string PreviousPath { get; }  // a composite: "negative|positive"
        public string NegativePath { get; }  // a composite's parts after the operation
        public string PositivePath { get; }
        public float Direction { get; }      // an axis control: the sign of the deflection that matched, else 0
        public IReadOnlyList<RebindConflict> Conflicts { get; }
    }

    public readonly struct RebindAwaiter : ICriticalNotifyCompletion
    {
        private readonly RebindOperation _op;
        internal RebindAwaiter(RebindOperation op) { _op = op; }

        public bool IsCompleted => _op.State != RebindState.Waiting;

        public RebindResult GetResult()
        {
            if (_op.State == RebindState.Waiting || _op.Result == null)
                throw new InvalidOperationException("rebind operation is still waiting");
            return _op.Result;
        }

        public void OnCompleted([CalledPerEvent] Action continuation) => _op.AddContinuation(continuation);
        public void UnsafeOnCompleted([CalledPerEvent] Action continuation) => _op.AddContinuation(continuation);
    }

    /// <summary>One per process at a time. No dependency on Jage.UI.</summary>
    public sealed class RebindOperation
    {
        private readonly InputDeviceKinds _devices;
        private readonly RebindExpect _expect;
        private readonly BindingPart _requestedPart;
        private readonly ControlKey[] _exclude;
        private readonly ControlKey[] _cancel;
        private readonly float _timeoutSeconds;
        private readonly RebindConflicts _policy;
        private readonly InputActionMap[] _conflictMaps;
        private readonly bool _allowMouseAxes;
        private readonly float _threshold;
        private readonly int _gamepadSlot;
        private readonly string _initialPreviousPath;

        private double _elapsed;
        private bool _startedThisFrame = true;
        private bool _cancelRequested;
        private bool _handlersFlushed;
        private ulong _armedLo;
        private uint _armedHi;
        private float _mouseSumX, _mouseSumY;
        private ulong _rejectedKeys0, _rejectedKeys1, _rejectedKeys2;
        private uint _rejectedMouseButtons, _rejectedMouseAxes;
        private ulong _rejectedPadButtons0, _rejectedPadButtons1;
        private uint _rejectedPadTriggers, _rejectedPadStickAxes;
        private ulong _rejectedPadStickDirs;
        private uint[]? _rejectedNative;
        private int _rejectedNativeCount;
        private List<Action>? _continuations;
        private string? _pendingNegativePath;
        private ControlKey _pendingNegativeKey;

        internal RebindOperation(
            InputAction action, int binding,
            InputDeviceKinds devices, RebindExpect expect, BindingPart requestedPart, BindingPart waitingFor,
            ControlKey[] exclude, ControlKey[] cancel,
            float timeoutSeconds, RebindConflicts policy, InputActionMap[] conflictMaps,
            bool allowMouseAxes, float threshold, int gamepadSlot, string initialPreviousPath)
        {
            Action = action;
            Binding = binding;
            _devices = devices;
            _expect = expect;
            _requestedPart = requestedPart;
            WaitingFor = waitingFor;
            _exclude = exclude;
            _cancel = cancel;
            _timeoutSeconds = timeoutSeconds;
            _policy = policy;
            _conflictMaps = conflictMaps;
            _allowMouseAxes = allowMouseAxes;
            _threshold = threshold;
            _gamepadSlot = gamepadSlot;
            _initialPreviousPath = initialPreviousPath;
            State = RebindState.Waiting;
        }

        public InputAction Action { get; }
        public int Binding { get; }
        public RebindState State { get; private set; }
        public BindingPart WaitingFor { get; private set; }
        public float Elapsed => (float)_elapsed;
        public float Remaining => _timeoutSeconds <= 0f ? float.PositiveInfinity : MathF.Max(0f, _timeoutSeconds - (float)_elapsed);
        public RebindResult? Result { get; private set; }

        [CalledPerEvent] public event Action<RebindResult>? Completed;
        [CalledPerEvent] public event Action<BindingPart, string>? PartCompleted;
        [CalledPerEvent] public event Action<string, RebindRejection>? Rejected;

        public static RebindOperation? Active => RebindManager.Active;

        public void Cancel()
        {
            if (State != RebindState.Waiting) return;
            _cancelRequested = true;
        }

        public RebindAwaiter GetAwaiter() => new(this);

        internal void AddContinuation(Action continuation)
        {
            if (continuation == null) return;
            if (_handlersFlushed)
            {
                continuation();
                return;
            }
            _continuations ??= new List<Action>(2);
            _continuations.Add(continuation);
        }

        internal void DropHandlers()
        {
            Completed = null;
            PartCompleted = null;
            Rejected = null;
            _continuations?.Clear();
            _handlersFlushed = true;
        }

        internal void RaiseRejected(string path, RebindRejection rejection)
        {
            var handlers = Rejected;
            if (handlers == null) return;
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<string, RebindRejection>)d)(path, rejection); }
                catch (Exception e) { Fault.Report("managed", "a RebindOperation.Rejected handler threw", e); }
            }
        }

        internal void RaisePartCompleted(BindingPart part, string path)
        {
            var handlers = PartCompleted;
            if (handlers == null) return;
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<BindingPart, string>)d)(part, path); }
                catch (Exception e) { Fault.Report("managed", "a RebindOperation.PartCompleted handler threw", e); }
            }
        }

        internal void RaiseCompletedAndContinuations()
        {
            if (_handlersFlushed || Result == null) return;
            _handlersFlushed = true;
            var handlers = Completed;
            if (handlers != null)
            {
                foreach (Delegate d in handlers.GetInvocationList())
                {
                    try { ((Action<RebindResult>)d)(Result); }
                    catch (Exception e) { Fault.Report("managed", "a RebindOperation.Completed handler threw", e); }
                }
            }
            if (_continuations != null)
            {
                var list = _continuations;
                _continuations = null;
                for (int i = 0; i < list.Count; ++i)
                {
                    try { list[i](); }
                    catch (Exception e) { Fault.Report("managed", "a rebind awaiter continuation threw", e); }
                }
            }
        }

        internal uint GateBits()
        {
            // Escape and Start end every wait, so no panel gets a key meanwhile
            uint bits = Abi.JAGE_INPUT_GATE_KEYS;
            if ((_devices & InputDeviceKinds.Mouse) != 0) bits |= Abi.JAGE_INPUT_GATE_MOUSE_BUTTONS;
            return bits;
        }

        internal unsafe void Arm()
        {
            _armedLo = 0;
            _armedHi = 0;
            _mouseSumX = 0f;
            _mouseSumY = 0f;
            if (!RebindManager.HasInputService) return;
            for (uint slot = 0; slot < 8; ++slot)
            {
                JageGamepadState gs;
                Engine.Api->input_gamepad(slot, &gs);
                if (gs.connected == 0) continue;
                SetArmed(slot, 0, gs.left_trigger < 0.25f);
                SetArmed(slot, 1, gs.right_trigger < 0.25f);
                SetArmed(slot, 2, gs.left_x < 0.25f);
                SetArmed(slot, 3, -gs.left_x < 0.25f);
                SetArmed(slot, 4, gs.left_y < 0.25f);
                SetArmed(slot, 5, -gs.left_y < 0.25f);
                SetArmed(slot, 6, gs.right_x < 0.25f);
                SetArmed(slot, 7, -gs.right_x < 0.25f);
                SetArmed(slot, 8, gs.right_y < 0.25f);
                SetArmed(slot, 9, -gs.right_y < 0.25f);
            }
        }

        private bool IsArmed(uint slot, int dir)
        {
            int bit = (int)slot * 10 + dir;
            return bit < 64 ? (_armedLo & (1UL << bit)) != 0 : (_armedHi & (1u << (bit - 64))) != 0;
        }

        private void SetArmed(uint slot, int dir, bool value)
        {
            int bit = (int)slot * 10 + dir;
            if (bit < 64)
            {
                if (value) _armedLo |= 1UL << bit;
                else _armedLo &= ~(1UL << bit);
            }
            else
            {
                int hi = bit - 64;
                if (value) _armedHi |= 1u << hi;
                else _armedHi &= ~(1u << hi);
            }
        }

        private void ClearSlotArmed(uint slot)
        {
            for (int d = 0; d < 10; ++d) SetArmed(slot, d, false);
        }

        internal void SetFinished(RebindResult result)
        {
            Result = result;
            State = result.State;
        }

        internal RebindResult MakeTerminalResult(RebindState state, RebindReason reason)
        {
            InputBinding cur = Action.Bindings[Binding];
            return new RebindResult(state, reason, Action, Binding, "", _initialPreviousPath,
                cur.IsComposite ? cur.Negative : "", cur.IsComposite ? cur.Positive : "", 0f, Array.Empty<RebindConflict>());
        }

        internal unsafe void Tick(float dt)
        {
            if (State != RebindState.Waiting) return;
            if (_cancelRequested)
            {
                RebindManager.EndAtFrameEnd(this, MakeTerminalResult(RebindState.Cancelled, RebindReason.CancelCall));
                return;
            }
            if (_startedThisFrame)
            {
                _startedThisFrame = false;
                return;
            }

            if (dt > 0f) _elapsed += dt;
            if (_timeoutSeconds > 0f && _elapsed >= _timeoutSeconds)
            {
                RebindManager.EndAtFrameEnd(this, MakeTerminalResult(RebindState.TimedOut, RebindReason.None));
                return;
            }

            if (!RebindManager.HasInputService) return;

            if (Services.Available(Abi.JAGE_SERVICE_APP) && Engine.Api->app_get(Abi.JAGE_APP_FOCUSED) == 0)
            {
                RebindManager.EndAtFrameEnd(this, MakeTerminalResult(RebindState.Cancelled, RebindReason.FocusLost));
                return;
            }

            // (a) Frame presses in native order: keys and mouse buttons in event order, then pad buttons by slot and button.
            JageInputPress* presses = stackalloc JageInputPress[32];
            uint count = Engine.Api->input_frame_presses(presses, 32);
            for (uint i = 0; i < count; ++i)
            {
                JageInputPress p = presses[i];
                ControlKey key;
                InputDeviceKinds deviceKind;
                int padSlot = -1;
                switch (p.kind)
                {
                    case Abi.JAGE_PRESS_KEY:
                        key = ControlKey.OfKey((Key)p.code);
                        deviceKind = InputDeviceKinds.Keyboard;
                        break;
                    case Abi.JAGE_PRESS_NATIVE_KEY:
                        key = ControlKey.OfNativeKey(p.code);
                        deviceKind = InputDeviceKinds.Keyboard;
                        break;
                    case Abi.JAGE_PRESS_MOUSE_BUTTON:
                        key = ControlKey.OfMouseButton(p.code);
                        deviceKind = InputDeviceKinds.Mouse;
                        break;
                    case Abi.JAGE_PRESS_PAD_BUTTON:
                        key = ControlKey.OfPadButton(p.code);
                        deviceKind = InputDeviceKinds.Gamepad;
                        padSlot = (int)p.slot;
                        break;
                    default:
                        continue;
                }
                if (EvaluateCandidate(key, deviceKind, padSlot, 0f)) return;
            }

            // (b) Analog crossings per pad slot in ascending order: left trigger, right trigger, left stick, right stick.
            for (uint slot = 0; slot < 8; ++slot)
            {
                JageGamepadState gs;
                Engine.Api->input_gamepad(slot, &gs);
                if (gs.connected == 0)
                {
                    ClearSlotArmed(slot);
                    continue;
                }

                // Triggers
                if (CheckTrigger(slot, 0, gs.left_trigger)) return;
                if (CheckTrigger(slot, 1, gs.right_trigger)) return;

                // Left stick, then right stick
                if (CheckStick(slot, 0, gs.left_x, gs.left_y)) return;
                if (CheckStick(slot, 1, gs.right_x, gs.right_y)) return;
            }

            // (c) Mouse motion and wheel when AllowMouseAxes and Axis expected.
            if (_allowMouseAxes && _expect == RebindExpect.Axis)
            {
                JagePointerState ps;
                Engine.Api->input_pointer(&ps);
                _mouseSumX += ps.delta_x;
                _mouseSumY += ps.delta_y;
                int screenH = (int)Engine.Api->app_get(Abi.JAGE_APP_SCREEN_HEIGHT);
                int thresh = Math.Max(48, screenH / 15);
                float ax = MathF.Abs(_mouseSumX), ay = MathF.Abs(_mouseSumY);
                if (ax >= thresh && ay <= 0.5f * ax)
                {
                    float dir = _mouseSumX > 0f ? 1f : -1f;
                    _mouseSumX = _mouseSumY = 0f;
                    if (EvaluateCandidate(ControlKey.OfMouseAxis(0), InputDeviceKinds.Mouse, -1, dir)) return;
                }
                else if (ay >= thresh && ax <= 0.5f * ay)
                {
                    float dir = _mouseSumY > 0f ? 1f : -1f;
                    _mouseSumX = _mouseSumY = 0f;
                    if (EvaluateCandidate(ControlKey.OfMouseAxis(1), InputDeviceKinds.Mouse, -1, dir)) return;
                }
                if (ps.scroll_x != 0f || ps.scroll_y != 0f)
                {
                    if (MathF.Abs(ps.scroll_y) >= MathF.Abs(ps.scroll_x))
                    {
                        if (EvaluateCandidate(ControlKey.OfMouseAxis(3), InputDeviceKinds.Mouse, -1, ps.scroll_y > 0f ? 1f : -1f)) return;
                    }
                    else
                    {
                        if (EvaluateCandidate(ControlKey.OfMouseAxis(2), InputDeviceKinds.Mouse, -1, ps.scroll_x > 0f ? 1f : -1f)) return;
                    }
                }
            }
        }

        private bool CheckTrigger(uint slot, int triggerIndex, float value)
        {
            if (value < 0.25f)
            {
                SetArmed(slot, triggerIndex, true);
                return false;
            }
            if (!IsArmed(slot, triggerIndex) || value < _threshold) return false;
            SetArmed(slot, triggerIndex, false);
            float dir = _expect == RebindExpect.Axis ? 1f : 0f;
            return EvaluateCandidate(ControlKey.OfPadTrigger((uint)triggerIndex), InputDeviceKinds.Gamepad, (int)slot, dir);
        }

        private bool CheckStick(uint slot, uint stickIndex, float x, float y)
        {
            int baseDir = 2 + (int)stickIndex * 4;
            if (x < 0.25f) SetArmed(slot, baseDir + 0, true);
            if (-x < 0.25f) SetArmed(slot, baseDir + 1, true);
            if (y < 0.25f) SetArmed(slot, baseDir + 2, true);
            if (-y < 0.25f) SetArmed(slot, baseDir + 3, true);

            float ax = MathF.Abs(x), ay = MathF.Abs(y);
            if (ax >= ay)
            {
                if (ax < _threshold || ay > 0.5f * ax) return false;
                bool pos = x > 0f;
                int dirIdx = baseDir + (pos ? 0 : 1);
                if (!IsArmed(slot, dirIdx)) return false;
                SetArmed(slot, dirIdx, false);
                ControlKey key = _expect == RebindExpect.Axis
                    ? ControlKey.OfPadStick(stickIndex, 0)
                    : ControlKey.OfPadStick(stickIndex, (byte)(pos ? 5 : 4));
                float dir = _expect == RebindExpect.Axis ? (pos ? 1f : -1f) : 0f;
                return EvaluateCandidate(key, InputDeviceKinds.Gamepad, (int)slot, dir);
            }
            else
            {
                if (ay < _threshold || ax > 0.5f * ay) return false;
                bool pos = y > 0f;
                int dirIdx = baseDir + (pos ? 2 : 3);
                if (!IsArmed(slot, dirIdx)) return false;
                SetArmed(slot, dirIdx, false);
                ControlKey key = _expect == RebindExpect.Axis
                    ? ControlKey.OfPadStick(stickIndex, 1)
                    : ControlKey.OfPadStick(stickIndex, (byte)(pos ? 2 : 3));
                float dir = _expect == RebindExpect.Axis ? (pos ? 1f : -1f) : 0f;
                return EvaluateCandidate(key, InputDeviceKinds.Gamepad, (int)slot, dir);
            }
        }

        // Returns true when this candidate ends the operation or advances a composite part for this frame.
        private bool EvaluateCandidate(in ControlKey key, InputDeviceKinds deviceKind, int padSlot, float direction)
        {
            // 1. Cancel controls always cancel, regardless of Devices.
            for (int i = 0; i < _cancel.Length; ++i)
            {
                if (ControlKey.MatchesInSet(_cancel[i], key))
                {
                    RebindManager.EndAtFrameEnd(this, MakeTerminalResult(RebindState.Cancelled, RebindReason.CancelControl));
                    return true;
                }
            }

            // 2. Device mask and gamepad slot rule.
            if ((_devices & deviceKind) == 0 || (deviceKind == InputDeviceKinds.Gamepad && _gamepadSlot >= 0 && padSlot != _gamepadSlot))
            {
                NoteRejected(key, padSlot, RebindRejection.DeviceNotListened);
                return false;
            }

            // 3. Excluded controls or sibling part of a composite.
            for (int i = 0; i < _exclude.Length; ++i)
            {
                if (ControlKey.MatchesInSet(_exclude[i], key))
                {
                    NoteRejected(key, padSlot, RebindRejection.Excluded);
                    return false;
                }
            }
            if (WaitingFor == BindingPart.Negative || WaitingFor == BindingPart.Positive)
            {
                if (_requestedPart != BindingPart.All || WaitingFor == BindingPart.Positive)
                {
                    InputBinding cur = Action.Bindings[Binding];
                    ControlKey sibling = _requestedPart == BindingPart.All && WaitingFor == BindingPart.Positive
                        ? _pendingNegativeKey
                        : (WaitingFor == BindingPart.Negative ? cur.PositiveKey : cur.NegativeKey);
                    if (ControlKey.Conflicts(key, Action.Map.GamepadSlot, sibling, Action.Map.GamepadSlot))
                    {
                        NoteRejected(key, padSlot, RebindRejection.Excluded);
                        return false;
                    }
                }
            }

            // 4. Expected kind.
            if (!MatchesExpectedKind(key))
            {
                NoteRejected(key, padSlot, RebindRejection.KindNotExpected);
                return false;
            }

            // 5. Match: apply.
            string path = InputControls.SavedPath(key);
            BindingPart part = WaitingFor;
            var changedActions = RebindManager.PendingChangedActions;
            if (_requestedPart == BindingPart.All && part == BindingPart.Negative)
            {
                if (!Action.ValidateBindingChange(Binding, BindingPart.Negative, path, _policy, _conflictMaps, BindingPart.Whole, out RebindResult negRefused))
                {
                    RebindResult refused = new RebindResult(RebindState.Refused, negRefused.Reason, Action, Binding, "",
                        _initialPreviousPath, negRefused.NegativePath, negRefused.PositivePath, 0f, negRefused.Conflicts);
                    RebindManager.EndAtFrameEnd(this, refused);
                    return true;
                }
                _pendingNegativePath = path;
                _pendingNegativeKey = key;
                RebindManager.NotePartCompleted(this, BindingPart.Negative, path);
                WaitingFor = BindingPart.Positive;
                _elapsed = 0.0;
                Arm();
                return true;
            }

            RebindResult applied = _requestedPart == BindingPart.All
                ? Action.ApplyCompositeAllChange(Binding, _pendingNegativePath!, path, direction, _policy, _conflictMaps, deferred: true, deferredChanged: changedActions)
                : Action.ApplyBindingChange(Binding, part, path, direction, _policy, _conflictMaps, deferred: true, deferredChanged: changedActions);
            if (applied.State == RebindState.Refused)
            {
                RebindResult refused = new RebindResult(RebindState.Refused, applied.Reason, Action, Binding, "",
                    _initialPreviousPath, applied.NegativePath, applied.PositivePath, 0f, applied.Conflicts);
                RebindManager.EndAtFrameEnd(this, refused);
                return true;
            }

            string finalPath = _requestedPart == BindingPart.All ? applied.NegativePath + "|" + applied.PositivePath : path;
            RebindResult done = new RebindResult(RebindState.Completed, RebindReason.None, Action, Binding,
                finalPath, _initialPreviousPath, applied.NegativePath, applied.PositivePath, direction, applied.Conflicts);
            RebindManager.EndAtFrameEnd(this, done);
            return true;
        }

        private bool MatchesExpectedKind(in ControlKey key)
        {
            if (WaitingFor == BindingPart.Negative || WaitingFor == BindingPart.Positive)
                return key.CanServeButtonOrPart;
            if (_expect == RebindExpect.Axis)
                return key.Kind == (byte)ControlKeyKind.MouseAxis ? _allowMouseAxes : key.CanServeAxis;
            return key.CanServeButtonOrPart;
        }

        private void NoteRejected(in ControlKey key, int padSlot, RebindRejection rejection)
        {
            if (!MarkRejectedOnce(key, padSlot)) return;
            RebindManager.NoteRejected(this, InputControls.SavedPath(key), rejection);
        }

        private bool MarkRejectedOnce(in ControlKey key, int padSlot)
        {
            int slot = padSlot >= 0 && padSlot < 8 ? padSlot : 0;
            switch ((ControlKeyKind)key.Kind)
            {
                case ControlKeyKind.Key:
                {
                    int k = (int)key.Code;
                    if (k < 64) { ulong b = 1UL << k; if ((_rejectedKeys0 & b) != 0) return false; _rejectedKeys0 |= b; return true; }
                    if (k < 128) { ulong b = 1UL << (k - 64); if ((_rejectedKeys1 & b) != 0) return false; _rejectedKeys1 |= b; return true; }
                    if (k < 192) { ulong b = 1UL << (k - 128); if ((_rejectedKeys2 & b) != 0) return false; _rejectedKeys2 |= b; return true; }
                    return true;
                }
                case ControlKeyKind.NativeKey:
                {
                    if (_rejectedNative != null)
                        for (int i = 0; i < _rejectedNativeCount; ++i)
                            if (_rejectedNative[i] == key.Code) return false;
                    _rejectedNative ??= new uint[8];
                    if (_rejectedNativeCount < _rejectedNative.Length) _rejectedNative[_rejectedNativeCount++] = key.Code;
                    return true;
                }
                case ControlKeyKind.MouseButton:
                {
                    uint b = 1u << (int)key.Code;
                    if ((_rejectedMouseButtons & b) != 0) return false;
                    _rejectedMouseButtons |= b;
                    return true;
                }
                case ControlKeyKind.MouseAxis:
                {
                    uint b = 1u << (int)key.Code;
                    if ((_rejectedMouseAxes & b) != 0) return false;
                    _rejectedMouseAxes |= b;
                    return true;
                }
                case ControlKeyKind.PadButton:
                {
                    int bit = slot * 15 + (int)key.Code;
                    if (bit < 64) { ulong b = 1UL << bit; if ((_rejectedPadButtons0 & b) != 0) return false; _rejectedPadButtons0 |= b; return true; }
                    ulong b2 = 1UL << (bit - 64);
                    if ((_rejectedPadButtons1 & b2) != 0) return false;
                    _rejectedPadButtons1 |= b2;
                    return true;
                }
                case ControlKeyKind.PadTrigger:
                {
                    uint b = 1u << (slot * 2 + (int)key.Code);
                    if ((_rejectedPadTriggers & b) != 0) return false;
                    _rejectedPadTriggers |= b;
                    return true;
                }
                case ControlKeyKind.PadStick:
                {
                    if (key.Part < 2)
                    {
                        uint b = 1u << (slot * 4 + (int)key.Code * 2 + key.Part);
                        if ((_rejectedPadStickAxes & b) != 0) return false;
                        _rejectedPadStickAxes |= b;
                        return true;
                    }
                    ulong bd = 1UL << (slot * 8 + (int)key.Code * 4 + (key.Part - 2));
                    if ((_rejectedPadStickDirs & bd) != 0) return false;
                    _rejectedPadStickDirs |= bd;
                    return true;
                }
                default:
                    return true;
            }
        }
    }

    internal enum ControlKeyKind : byte
    {
        None = 0,
        Key = 1,
        NativeKey = 2,
        EitherKey = 3,
        MouseButton = 4,
        MouseAxis = 5,
        PadButton = 6,
        PadTrigger = 7,
        PadStick = 8,
        PenButton = 9,
        PenAxis = 10,
        PenTilt = 11,
        JoyButton = 12,
        JoyAxis = 13,
        JoyStick = 14,
        Touch = 15,
        Pointer = 16,
    }

    internal readonly struct ControlKey : IEquatable<ControlKey>
    {
        public readonly byte Kind;
        public readonly byte Part;
        public readonly ushort SlotOrPad;
        public readonly uint Code;

        public ControlKey(ControlKeyKind kind, uint code, byte part = 0, ushort slotOrPad = 0)
        {
            Kind = (byte)kind;
            Code = code;
            Part = part;
            SlotOrPad = slotOrPad;
        }

        public static ControlKey OfKey(Key k) => new(ControlKeyKind.Key, (uint)k);
        public static ControlKey OfNativeKey(uint code) => new(ControlKeyKind.NativeKey, code);
        public static ControlKey OfEitherKey(uint which) => new(ControlKeyKind.EitherKey, which);
        public static ControlKey OfMouseButton(uint b) => new(ControlKeyKind.MouseButton, b);
        public static ControlKey OfMouseAxis(uint a) => new(ControlKeyKind.MouseAxis, a);
        public static ControlKey OfPadButton(uint b) => new(ControlKeyKind.PadButton, b);
        public static ControlKey OfPadTrigger(uint t) => new(ControlKeyKind.PadTrigger, t);
        public static ControlKey OfPadStick(uint stick, byte part) => new(ControlKeyKind.PadStick, stick, part);
        public static ControlKey OfPenButton(uint b) => new(ControlKeyKind.PenButton, b);
        public static ControlKey OfPenAxis(uint a) => new(ControlKeyKind.PenAxis, a);
        public static ControlKey OfPenTilt(byte part) => new(ControlKeyKind.PenTilt, 0, part);
        public static ControlKey OfJoyButton(uint b) => new(ControlKeyKind.JoyButton, b);
        public static ControlKey OfJoyAxis(uint a) => new(ControlKeyKind.JoyAxis, a);
        public static ControlKey OfJoyStick(uint stick, byte part) => new(ControlKeyKind.JoyStick, stick, part);
        public static ControlKey OfTouch(uint finger, byte part) => new(ControlKeyKind.Touch, finger, part);
        public static ControlKey OfPointer(byte part) => new(ControlKeyKind.Pointer, 0, part);

        public bool IsGamepad => Kind is (byte)ControlKeyKind.PadButton or (byte)ControlKeyKind.PadTrigger or (byte)ControlKeyKind.PadStick;

        public bool IsJoystick => Kind is (byte)ControlKeyKind.JoyButton or (byte)ControlKeyKind.JoyAxis or (byte)ControlKeyKind.JoyStick;

        public bool CanServeButtonOrPart => (ControlKeyKind)Kind switch
        {
            ControlKeyKind.Key or ControlKeyKind.NativeKey or ControlKeyKind.EitherKey or ControlKeyKind.MouseButton or ControlKeyKind.PadButton or ControlKeyKind.PadTrigger or ControlKeyKind.PenButton or ControlKeyKind.JoyButton => true,
            ControlKeyKind.PenAxis => Code == 0,
            ControlKeyKind.PadStick or ControlKeyKind.PenTilt or ControlKeyKind.JoyStick => Part >= 2,
            ControlKeyKind.Touch or ControlKeyKind.Pointer => Part >= InputControls.TouchPress,
            _ => false,
        };

        public bool CanServeAxis => (ControlKeyKind)Kind switch
        {
            ControlKeyKind.PadTrigger or ControlKeyKind.PadStick or ControlKeyKind.MouseAxis or ControlKeyKind.PenAxis or ControlKeyKind.PenTilt => true,
            ControlKeyKind.JoyAxis or ControlKeyKind.JoyStick => true,
            ControlKeyKind.Touch or ControlKeyKind.Pointer => Part != InputControls.TouchPress && Part != InputControls.TouchTap,
            _ => false,
        };

        public bool Equals(ControlKey other) => Kind == other.Kind && Part == other.Part && Code == other.Code;
        public override bool Equals(object? obj) => obj is ControlKey k && Equals(k);
        public override int GetHashCode() => HashCode.Combine(Kind, Part, Code);

        public static bool MatchesInSet(in ControlKey setEntry, in ControlKey candidate)
        {
            if (setEntry.Equals(candidate)) return true;
            if (setEntry.Kind == (byte)ControlKeyKind.EitherKey && candidate.Kind == (byte)ControlKeyKind.Key)
                return MatchesEitherKey(setEntry.Code, (Key)candidate.Code);
            if (setEntry.Kind == (byte)ControlKeyKind.PadStick && candidate.Kind == (byte)ControlKeyKind.PadStick && setEntry.Code == candidate.Code)
                return StickOverlap(setEntry.Part, candidate.Part);
            if (setEntry.Kind == (byte)ControlKeyKind.PenTilt && candidate.Kind == (byte)ControlKeyKind.PenTilt)
                return StickOverlap(setEntry.Part, candidate.Part);
            if (setEntry.Kind == (byte)ControlKeyKind.JoyStick && candidate.Kind == (byte)ControlKeyKind.JoyStick && setEntry.Code == candidate.Code)
                return StickOverlap(setEntry.Part, candidate.Part);
            return false;
        }

        public static bool Conflicts(in ControlKey a, int slotA, in ControlKey b, int slotB)
        {
            if (a.Kind == 0 || b.Kind == 0) return false;
            if (a.IsGamepad && b.IsGamepad && slotA >= 0 && slotB >= 0 && slotA != slotB) return false;
            if (a.IsJoystick && b.IsJoystick && slotA >= 0 && slotB >= 0 && slotA != slotB) return false;
            if (a.Equals(b)) return true;
            if (a.Kind == (byte)ControlKeyKind.PadStick && b.Kind == (byte)ControlKeyKind.PadStick && a.Code == b.Code)
                return StickOverlap(a.Part, b.Part);
            if (a.Kind == (byte)ControlKeyKind.PenTilt && b.Kind == (byte)ControlKeyKind.PenTilt)
                return StickOverlap(a.Part, b.Part);
            if (a.Kind == (byte)ControlKeyKind.JoyStick && b.Kind == (byte)ControlKeyKind.JoyStick && a.Code == b.Code)
                return StickOverlap(a.Part, b.Part);
            if (a.Kind == (byte)ControlKeyKind.EitherKey && b.Kind == (byte)ControlKeyKind.Key)
                return MatchesEitherKey(a.Code, (Key)b.Code);
            if (b.Kind == (byte)ControlKeyKind.EitherKey && a.Kind == (byte)ControlKeyKind.Key)
                return MatchesEitherKey(b.Code, (Key)a.Code);
            return false;
        }

        private static bool StickOverlap(byte pa, byte pb)
        {
            if (pa == pb) return true;
            if (pa == 0 && (pb == 4 || pb == 5)) return true;
            if (pb == 0 && (pa == 4 || pa == 5)) return true;
            if (pa == 1 && (pb == 2 || pb == 3)) return true;
            if (pb == 1 && (pa == 2 || pa == 3)) return true;
            return false;
        }

        private static bool MatchesEitherKey(uint either, Key key) => either switch
        {
            0 => key is Key.LeftShift or Key.RightShift,
            1 => key is Key.LeftControl or Key.RightControl,
            _ => key is Key.LeftAlt or Key.RightAlt,
        };
    }

    internal static unsafe class RebindManager
    {
        private readonly struct PendingEvent
        {
            public readonly RebindOperation Op;
            public readonly byte Kind; // 0 = Rejected, 1 = PartCompleted
            public readonly BindingPart Part;
            public readonly RebindRejection Rejection;
            public readonly string Path;

            public PendingEvent(RebindOperation op, string path, RebindRejection rejection)
            {
                Op = op; Kind = 0; Part = BindingPart.Whole; Rejection = rejection; Path = path;
            }

            public PendingEvent(RebindOperation op, BindingPart part, string path)
            {
                Op = op; Kind = 1; Part = part; Rejection = RebindRejection.Excluded; Path = path;
            }
        }

        private static readonly Action<float> FrameEndDelegate = TickFrameEnd;
        private static readonly Action FrameStartDelegate = FlushFrameStart;
        private static readonly ControlKey[] DefaultExcludeKeys =
        {
            ControlKey.OfPadButton((uint)GamepadButton.Guide),
            ControlKey.OfKey(Key.LeftSuper),
            ControlKey.OfKey(Key.RightSuper),
            ControlKey.OfKey(Key.PrintScreen),
        };
        private static readonly ControlKey[] DefaultCancelKeys =
        {
            ControlKey.OfKey(Key.Escape),
            ControlKey.OfPadButton((uint)GamepadButton.Start),
        };

        internal static RebindOperation? Active;
        private static bool _frameEndHooked;
        private static bool _frameStartHooked;

        private static readonly List<PendingEvent> PendingEvents = new();
        internal static readonly List<InputAction> PendingChangedActions = new();
        private static readonly List<RebindOperation> PendingCompleted = new();

        internal static RebindOperation Start(InputAction action, int binding, RebindOptions? options)
        {
            action.CheckBindingIndex(binding);
            InputDeviceKinds devices = InputDeviceKinds.All;
            RebindExpect expect = RebindExpect.Auto;
            BindingPart optPart = BindingPart.Whole;
            float timeoutSeconds = 0f;
            RebindConflicts policy = RebindConflicts.Report;
            bool allowMouseAxes = false;
            float threshold = 0.5f;
            int optGamepadSlot = -2;
            ControlKey[] exclude;
            ControlKey[] cancel;
            InputActionMap[] conflictMaps;

            if (options != null)
            {
                if (float.IsNaN(options.Threshold) || options.Threshold < 0.3f || options.Threshold > 0.95f)
                    throw new ArgumentOutOfRangeException(nameof(options), "Threshold must be between 0.3 and 0.95");
                if (options.GamepadSlot < -2 || options.GamepadSlot > 7)
                    throw new ArgumentOutOfRangeException(nameof(options), "GamepadSlot must be between -2 and 7");
                if (float.IsNaN(options.TimeoutSeconds) || float.IsInfinity(options.TimeoutSeconds) || options.TimeoutSeconds < 0f)
                    throw new ArgumentOutOfRangeException(nameof(options), "TimeoutSeconds must be finite and non-negative");
                if (options.Devices == InputDeviceKinds.None)
                    throw new ArgumentException("Devices cannot be None", nameof(options));
                devices = options.Devices;
                expect = options.Expect;
                optPart = options.Part;
                timeoutSeconds = options.TimeoutSeconds;
                policy = options.Conflicts;
                allowMouseAxes = options.AllowMouseAxes;
                threshold = options.Threshold;
                optGamepadSlot = options.GamepadSlot;
                exclude = ResolveSet(options.Exclude, "Exclude");
                cancel = ResolveSet(options.Cancel, "Cancel");
                conflictMaps = options.ConflictMaps.Count == 0 ? Array.Empty<InputActionMap>() : options.ConflictMaps.ToArray();
            }
            else
            {
                exclude = DefaultExcludeKeys;
                cancel = DefaultCancelKeys;
                conflictMaps = Array.Empty<InputActionMap>();
            }

            InputBinding target = action.Bindings[binding];
            if (!target.IsComposite && optPart != BindingPart.Whole)
                throw new ArgumentException("Part can only be Negative, Positive or All on a composite binding", nameof(options));

            BindingPart requestedPart = target.IsComposite && optPart == BindingPart.Whole ? BindingPart.All : optPart;
            BindingPart waitingFor = requestedPart == BindingPart.All ? BindingPart.Negative : requestedPart;
            if (expect == RebindExpect.Auto)
            {
                if (target.IsComposite) expect = RebindExpect.Button;
                else expect = action.Kind == InputActionKind.Axis ? RebindExpect.Axis : RebindExpect.Button;
            }
            int slot = optGamepadSlot == -2 ? action.Map.GamepadSlot : optGamepadSlot;
            string initialPrev = target.IsComposite ? target.Negative + "|" + target.Positive : target.Path;

            if (Active != null)
            {
                RebindOperation prev = Active;
                Active = null;
                prev.SetFinished(prev.MakeTerminalResult(RebindState.Cancelled, RebindReason.Superseded));
                QueueCompleted(prev);
            }

            var op = new RebindOperation(action, binding, devices, expect, requestedPart, waitingFor,
                exclude, cancel, timeoutSeconds, policy, conflictMaps,
                allowMouseAxes, threshold, slot, initialPrev);
            Active = op;
            EnsureFrameEndHooked();

            // Raise gate and silence all enabled maps immediately (including actions already sampled this frame).
            InputActionMap.InputGated = true;
            if (HasInputService) Engine.Api->input_set_gate(op.GateBits());
            InputActionMap.ResetEnabledMaps(false);
            op.Arm();
            return op;
        }

        internal static bool HasInputService => Services.Available(Abi.JAGE_SERVICE_INPUT);

        private static ControlKey[] ResolveSet(List<string> paths, string paramName)
        {
            if (paths == null || paths.Count == 0) return Array.Empty<ControlKey>();
            var keys = new ControlKey[paths.Count];
            for (int i = 0; i < paths.Count; ++i)
            {
                string p = paths[i];
                if (string.IsNullOrEmpty(p) || !InputControls.TryResolve(p, out _, out keys[i]))
                    throw new ArgumentException("unknown control " + p, paramName);
            }
            return keys;
        }

        private static void EnsureFrameEndHooked()
        {
            if (_frameEndHooked) return;
            _frameEndHooked = true;
            Services.FrameEnded += FrameEndDelegate;
        }

        private static void UnhookFrameEnd()
        {
            if (!_frameEndHooked) return;
            _frameEndHooked = false;
            Services.FrameEnded -= FrameEndDelegate;
        }

        private static void EnsureFrameStartHooked()
        {
            if (_frameStartHooked) return;
            _frameStartHooked = true;
            Services.FrameStarted += FrameStartDelegate;
        }

        private static void UnhookFrameStart()
        {
            if (!_frameStartHooked) return;
            _frameStartHooked = false;
            Services.FrameStarted -= FrameStartDelegate;
        }

        private static void TickFrameEnd(float dt)
        {
            RebindOperation? op = Active;
            if (op == null)
            {
                UnhookFrameEnd();
                return;
            }
            op.Tick(dt);
        }

        internal static void EndAtFrameEnd(RebindOperation op, RebindResult result)
        {
            op.SetFinished(result);
            if (ReferenceEquals(Active, op)) Active = null;
            UnhookFrameEnd();
            if (HasInputService) Engine.Api->input_set_gate(0);
            InputActionMap.InputGated = false;
            InputActionMap.ResetEnabledMaps(true);
            QueueCompleted(op);
        }

        internal static void NoteRejected(RebindOperation op, string path, RebindRejection rejection)
        {
            PendingEvents.Add(new PendingEvent(op, path, rejection));
            EnsureFrameStartHooked();
        }

        internal static void NotePartCompleted(RebindOperation op, BindingPart part, string path)
        {
            PendingEvents.Add(new PendingEvent(op, part, path));
            EnsureFrameStartHooked();
        }

        private static void QueueCompleted(RebindOperation op)
        {
            PendingCompleted.Add(op);
            EnsureFrameStartHooked();
        }

        internal static void OnMapDisposed(InputActionMap map)
        {
            RebindOperation? op = Active;
            if (op == null || !ReferenceEquals(op.Action.Map, map)) return;
            EndImmediate(op, RebindReason.MapDisposed, runHandlers: true);
        }

        internal static void CancelForHost()
        {
            RebindOperation? op = Active;
            if (op == null) return;
            EndImmediate(op, RebindReason.CancelCall, runHandlers: true);
        }

        internal static void ReleaseAll()
        {
            RebindOperation? op = Active;
            if (op != null) EndImmediate(op, RebindReason.MapDisposed, runHandlers: false);
            else if (InputActionMap.InputGated)
            {
                if (HasInputService) Engine.Api->input_set_gate(0);
                InputActionMap.InputGated = false;
            }
            UnhookFrameEnd();
            UnhookFrameStart();
            PendingEvents.Clear();
            PendingChangedActions.Clear();
            for (int i = 0; i < PendingCompleted.Count; ++i) PendingCompleted[i].DropHandlers();
            PendingCompleted.Clear();
        }

        // the rebinding of one unit's maps ends and its queued callbacks go; another game's operation runs on
        internal static void Release(Unit unit)
        {
            RebindOperation? op = Active;
            if (op != null && unit.Owns(op.Action.Map.Owner)) EndImmediate(op, RebindReason.MapDisposed, runHandlers: false);
            else if (op == null && InputActionMap.InputGated)
            {
                if (HasInputService) Engine.Api->input_set_gate(0);
                InputActionMap.InputGated = false;
            }
            if (Active == null) UnhookFrameEnd();
            PendingEvents.RemoveAll(e => unit.Owns(e.Op.Action.Map.Owner));
            PendingChangedActions.RemoveAll(a => unit.Owns(a.Map.Owner));
            for (int i = PendingCompleted.Count - 1; i >= 0; --i)
            {
                if (!unit.Owns(PendingCompleted[i].Action.Map.Owner)) continue;
                PendingCompleted[i].DropHandlers();
                PendingCompleted.RemoveAt(i);
            }
        }

        private static void EndImmediate(RebindOperation op, RebindReason reason, bool runHandlers)
        {
            Active = null;
            UnhookFrameEnd();
            if (HasInputService) Engine.Api->input_set_gate(0);
            InputActionMap.InputGated = false;
            InputActionMap.ResetEnabledMaps(true);
            op.SetFinished(op.MakeTerminalResult(RebindState.Cancelled, reason));
            if (runHandlers) QueueCompleted(op);
            else op.DropHandlers();
        }

        private static void FlushFrameStart()
        {
            UnhookFrameStart();
            if (PendingEvents.Count > 0)
            {
                PendingEvent[] evs = PendingEvents.ToArray();
                PendingEvents.Clear();
                for (int i = 0; i < evs.Length; ++i)
                {
                    using var owner = new RunsAs(evs[i].Op.Action.Map.Owner);
                    if (evs[i].Kind == 0) evs[i].Op.RaiseRejected(evs[i].Path, evs[i].Rejection);
                    else evs[i].Op.RaisePartCompleted(evs[i].Part, evs[i].Path);
                }
            }
            if (PendingChangedActions.Count > 0)
            {
                InputAction[] actions = PendingChangedActions.ToArray();
                PendingChangedActions.Clear();
                for (int i = 0; i < actions.Length; ++i) actions[i].Map.RaiseBindingsChanged(actions[i]);
            }
            if (PendingCompleted.Count > 0)
            {
                RebindOperation[] ops = PendingCompleted.ToArray();
                PendingCompleted.Clear();
                for (int i = 0; i < ops.Length; ++i)
                {
                    using var owner = new RunsAs(ops[i].Action.Map.Owner);
                    ops[i].RaiseCompletedAndContinuations();
                }
            }
        }
    }
}
