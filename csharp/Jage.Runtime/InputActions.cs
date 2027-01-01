// source: own, manual 22 "Input actions"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Text;
using System.Text.Json;
using Jage.Native;

namespace Jage.Input
{
    /// <summary>A button reads pressed from its press point; an axis reads -1 to 1 (manual 22, "Input actions").</summary>
    public enum InputActionKind : byte { Button, Axis }

    /// <summary>The device a binding reads: what glyphs and prompts follow.</summary>
    public enum InputDevice : byte { None, Keyboard, Mouse, Gamepad, Pen, Joystick, Touchscreen, Pointer }

    /// <summary>Bitmask of devices an input user pairs or an action map accepts (manual 04).</summary>
    [Flags]
    public enum InputDeviceMask : byte
    {
        None = 0,
        Keyboard = 1 << 0,
        Mouse = 1 << 1,
        Gamepad = 1 << 2,
        Pen = 1 << 3,
        Joystick = 1 << 4,
        Touchscreen = 1 << 5,
        Pointer = 1 << 6,
        KeyboardMouse = Keyboard | Mouse,
        All = Keyboard | Mouse | Gamepad | Pen | Joystick | Touchscreen | Pointer,
    }

    /// <summary>One binding of an action: a control path, or a composite of a negative and a positive path (an axis from two keys); resolved once.</summary>
    public sealed class InputBinding
    {
        private readonly bool _composite;
        private readonly InputControl _path, _negative, _positive;
        internal readonly ControlKey PathKey, NegativeKey, PositiveKey;

        /// <summary>"&lt;Keyboard&gt;/w", "&lt;Gamepad&gt;/buttonSouth", "&lt;Gamepad&gt;/leftStick/x", "&lt;Mouse&gt;/delta/x", or the devices' "/Keyboard/w"; empty is unbound; throws on an unknown control</summary>
        public InputBinding(string path, float scale = 1, float deadZone = -1)
        {
            if (path == null) throw new ArgumentException("unknown control ", nameof(path));
            _composite = false;
            if (path.Length == 0)
            {
                _path = default;
                PathKey = default;
                Path = "";
            }
            else
            {
                _path = InputControls.Resolve(path, out PathKey);
                Path = path;
            }
            Scale = scale;
            DeadZone = deadZone;
        }

        private InputBinding(string negative, string positive, float scale, bool invert, float deadZone)
        {
            if (negative == null) throw new ArgumentException("unknown control ", nameof(negative));
            if (positive == null) throw new ArgumentException("unknown control ", nameof(positive));
            _composite = true;
            if (negative.Length == 0) { _negative = default; NegativeKey = default; Negative = ""; }
            else { _negative = InputControls.Resolve(negative, out NegativeKey); Negative = negative; }
            if (positive.Length == 0) { _positive = default; PositiveKey = default; Positive = ""; }
            else { _positive = InputControls.Resolve(positive, out PositiveKey); Positive = positive; }
            Scale = scale;
            Invert = invert;
            DeadZone = deadZone;
        }

        /// <summary>an axis from two controls: positive minus negative</summary>
        public static InputBinding Composite(string negative, string positive, float scale = 1, bool invert = false) => new(negative, positive, scale, invert, -1);

        internal static InputBinding CompositeWithDeadZone(string negative, string positive, float scale, bool invert, float deadZone) => new(negative, positive, scale, invert, deadZone);

        public string Path { get; } = "";
        public string Negative { get; } = "";
        public string Positive { get; } = "";
        public float Scale { get; init; } = 1;
        public bool Invert { get; init; }
        /// <summary>below this magnitude a stick or a trigger reads 0 (a stick's rest rescaled to 0..1); negative: the stick default (0.15), none on a trigger</summary>
        public float DeadZone { get; init; } = -1;

        public bool IsComposite => _composite;
        public bool IsUnbound => _composite ? Negative.Length == 0 && Positive.Length == 0 : Path.Length == 0;
        public InputDevice Device => _composite ? (_positive.Device != InputDevice.None ? _positive.Device : _negative.Device) : _path.Device;

        internal InputBinding WithParameters(float scale, bool invert, float deadZone) =>
            _composite ? new InputBinding(Negative, Positive, scale, invert, deadZone) : new InputBinding(Path, scale, deadZone) { Invert = invert };

        internal InputBinding WithPath(string path) => new(path, Scale, DeadZone) { Invert = Invert };

        internal InputBinding WithPart(BindingPart part, string path) =>
            part == BindingPart.Negative
                ? new InputBinding(path, Positive, Scale, Invert, DeadZone)
                : new InputBinding(Negative, path, Scale, Invert, DeadZone);

        internal bool SameControls(InputBinding other) =>
            _composite == other._composite && (_composite
                ? NegativeKey.Equals(other.NegativeKey) && PositiveKey.Equals(other.PositiveKey)
                : PathKey.Equals(other.PathKey));

        internal bool SameBinding(InputBinding other) =>
            SameControls(other) && Scale == other.Scale && Invert == other.Invert && DeadZone == other.DeadZone;

        internal string DescribeControls() => _composite ? Negative + "|" + Positive : Path;

        internal InputSample Read(InputActionMap map)
        {
            InputSample value = _composite
                ? InputControls.Read(_positive, DeadZone, map) - InputControls.Read(_negative, DeadZone, map)
                : InputControls.Read(_path, DeadZone, map);
            float scale = Invert ? -Scale : Scale;
            bool motion = _composite ? _positive.IsMotion || _negative.IsMotion : _path.IsMotion;
            float Apply(float v) => motion ? v * scale : Math.Clamp(v * scale, -1f, 1f);
            return new(Apply(value.Current), Apply(value.Released), Apply(value.Pressed));
        }

        /// <summary>what a player reads on the binding: a key's label on the current layout, "A", "LT", "W/S", empty when unbound</summary>
        public string DisplayName => _composite
            ? (IsUnbound ? "" : (Negative.Length > 0 ? InputControls.Display(Negative) : "") + "/" + (Positive.Length > 0 ? InputControls.Display(Positive) : ""))
            : (Path.Length > 0 ? InputControls.Display(Path) : "");

        internal void Write(Utf8JsonWriter w, InputBinding? against = null)
        {
            w.WriteStartObject();
            if (_composite) { w.WriteString("negative", Negative); w.WriteString("positive", Positive); }
            else w.WriteString("path", Path);
            if (Scale != (against?.Scale ?? 1f)) w.WriteNumber("scale", Scale);
            if (Invert != (against?.Invert ?? false)) w.WriteBoolean("invert", Invert);
            if (against != null ? DeadZone != against.DeadZone : DeadZone >= 0) w.WriteNumber("deadzone", DeadZone);
            w.WriteEndObject();
        }

        internal static bool ValidateShape(JsonElement b, string actionName, bool allowEmpty, out string error)
        {
            error = "";
            if (b.ValueKind != JsonValueKind.Object) { error = $"action {actionName}: a binding must be an object"; return false; }
            if (b.TryGetProperty("scale", out var sEl))
            {
                if (sEl.ValueKind != JsonValueKind.Number || !sEl.TryGetSingle(out float s) || float.IsNaN(s) || float.IsInfinity(s))
                {
                    error = $"action {actionName}: invalid scale";
                    return false;
                }
            }
            if (b.TryGetProperty("invert", out var invEl) && invEl.ValueKind != JsonValueKind.True && invEl.ValueKind != JsonValueKind.False)
            {
                error = $"action {actionName}: invalid invert";
                return false;
            }
            if (b.TryGetProperty("deadzone", out var dzEl))
            {
                if (dzEl.ValueKind != JsonValueKind.Number || !dzEl.TryGetSingle(out float dz) || float.IsNaN(dz) || float.IsInfinity(dz) || dz >= 1f)
                {
                    error = $"action {actionName}: invalid deadzone";
                    return false;
                }
            }
            bool hasNeg = b.TryGetProperty("negative", out var negEl);
            bool hasPos = b.TryGetProperty("positive", out var posEl);
            if (hasNeg || hasPos)
            {
                if (hasNeg && negEl.ValueKind != JsonValueKind.String) { error = $"action {actionName}: negative must be a string"; return false; }
                if (hasPos && posEl.ValueKind != JsonValueKind.String) { error = $"action {actionName}: positive must be a string"; return false; }
                string negative = hasNeg ? negEl.GetString() ?? "" : "";
                string positive = hasPos ? posEl.GetString() ?? "" : "";
                if (!allowEmpty && (negative.Length == 0 || positive.Length == 0)) { error = $"action {actionName}: a composite needs a negative and a positive path"; return false; }
                if (allowEmpty && (!hasNeg || !hasPos)) { error = $"action {actionName}: a composite needs a negative and a positive path"; return false; }
                return true;
            }
            bool hasPath = b.TryGetProperty("path", out var pathEl);
            if (hasPath && pathEl.ValueKind != JsonValueKind.String) { error = $"action {actionName}: path must be a string"; return false; }
            string path = hasPath ? pathEl.GetString() ?? "" : "";
            if (!allowEmpty && path.Length == 0) { error = $"action {actionName}: a binding without a path"; return false; }
            if (allowEmpty && !hasPath) { error = $"action {actionName}: a binding without a path"; return false; }
            return true;
        }

        internal static bool TryRead(JsonElement b, string actionName, bool allowEmpty, InputBinding? defaultParameters, out InputBinding? binding, out string error)
        {
            binding = null;
            if (!ValidateShape(b, actionName, allowEmpty, out error)) return false;
            bool hasNeg = b.TryGetProperty("negative", out var negEl);
            bool hasPos = b.TryGetProperty("positive", out var posEl);
            bool hasPath = b.TryGetProperty("path", out var pathEl);
            bool composite = hasNeg || hasPos;
            float defScale = defaultParameters?.Scale ?? 1f;
            bool defInvert = defaultParameters?.Invert ?? false;
            float defDeadZone = defaultParameters?.DeadZone ?? -1f;
            float scale = b.TryGetProperty("scale", out var sEl) ? sEl.GetSingle() : defScale;
            bool invert = b.TryGetProperty("invert", out var invEl) ? invEl.GetBoolean() : defInvert;
            float deadZone = b.TryGetProperty("deadzone", out var dzEl) ? dzEl.GetSingle() : defDeadZone;
            if (composite)
            {
                string negative = hasNeg ? negEl.GetString() ?? "" : "";
                string positive = hasPos ? posEl.GetString() ?? "" : "";
                if (negative.Length > 0 && !InputControls.Known(negative)) { error = $"action {actionName}: unknown control {negative}"; return false; }
                if (positive.Length > 0 && !InputControls.Known(positive)) { error = $"action {actionName}: unknown control {positive}"; return false; }
                binding = new InputBinding(negative, positive, scale, invert, deadZone);
                return true;
            }
            string path = hasPath ? pathEl.GetString() ?? "" : "";
            if (path.Length > 0 && !InputControls.Known(path)) { error = $"action {actionName}: unknown control {path}"; return false; }
            binding = new InputBinding(path, scale, deadZone) { Invert = invert };
            return true;
        }
    }

    public sealed class InputAction
    {
        internal const int MaxBindings = 8;
        private readonly List<InputBinding> _bindings = new();
        private List<InputBinding>? _defaults;
        private bool _replaced;
        private float _value, _frameValue;
        private InputDevice _device;
        private bool _wasDown, _pressed, _released;
        private bool _typed, _wasTyped;  // held on a key that rests while a panel takes what is typed: now, at the end of the last frame
        private long _sampledEpoch = -1;
        private int _sampledPolls;
        private long _pressFrame = -1, _releaseFrame = -1;
        private ulong _pressStep, _releaseStep;

        internal InputAction(InputActionMap map, string name, InputActionKind kind) { Map = map; Name = name; Kind = kind; }

        public InputActionMap Map { get; }
        public string Name { get; }
        public InputActionKind Kind { get; }
        public IReadOnlyList<InputBinding> Bindings => _bindings;
        public IReadOnlyList<InputBinding> DefaultBindings => _defaults ?? _bindings;
        /// <summary>the magnitude from which a button reads pressed</summary>
        public float PressPoint = 0.5f;

        private string[] _scopes = Array.Empty<string>();
        /// <summary>The modes of the map this action runs in, none: in every mode. Scopes tell a rebinding which actions never run together; they switch nothing off.</summary>
        public IReadOnlyList<string> Scopes => _scopes;

        /// <summary>Names the modes this action runs in; without a name the action runs in every mode again.</summary>
        public InputAction InScopes(params string[] scopes)
        {
            if (scopes == null) throw new ArgumentNullException(nameof(scopes));
            var named = new List<string>(scopes.Length);
            foreach (string scope in scopes)
            {
                if (string.IsNullOrEmpty(scope)) throw new ArgumentException("a scope needs a name", nameof(scopes));
                if (!named.Contains(scope)) named.Add(scope);
            }
            _scopes = named.ToArray();
            return this;
        }

        /// <summary>False when both actions belong to one map, both name scopes and share none: a rebinding sees no conflict between them.</summary>
        public bool RunsWith(InputAction other)
        {
            if (other == null) throw new ArgumentNullException(nameof(other));
            if (!ReferenceEquals(Map, other.Map) || _scopes.Length == 0 || other._scopes.Length == 0) return true;
            foreach (string mine in _scopes)
                foreach (string theirs in other._scopes)
                    if (string.Equals(mine, theirs, StringComparison.Ordinal)) return true;
            return false;
        }

        /// <summary>True when the control can go to this binding and what it held can go back to every action that has the control now.</summary>
        public bool CanSwap(int binding, BindingPart part, string path, IReadOnlyList<InputActionMap>? conflictMaps = null)
        {
            CheckBindingIndex(binding);
            if (path == null) throw new ArgumentException("unknown control ", nameof(path));
            if (path.Length > 0 && !InputControls.Known(path)) throw new ArgumentException("unknown control " + path, nameof(path));
            bool composite = _bindings[binding].IsComposite;
            if (composite != (part == BindingPart.Negative || part == BindingPart.Positive)) return false;
            return ValidateBindingChange(binding, part, path, RebindConflicts.Swap, conflictMaps, part, out _);
        }

        internal bool IsReplaced => _replaced;

        internal bool HasAnyOverride
        {
            get
            {
                if (_defaults == null) return false;
                if (_replaced) return true;
                if (_bindings.Count != _defaults.Count) return true;
                for (int i = 0; i < _defaults.Count; ++i)
                    if (!_bindings[i].SameBinding(_defaults[i])) return true;
                return false;
            }
        }

        public InputAction Bind(string path, float scale = 1, float deadZone = -1) => Bind(new InputBinding(path, scale, deadZone));
        public InputAction BindAxis(string negative, string positive, float scale = 1) => Bind(InputBinding.Composite(negative, positive, scale));

        public InputAction Bind(InputBinding binding)
        {
            _bindings.Add(binding);
            _sampledEpoch = -1;
            return this;
        }

        public RebindOperation StartRebind(int binding, RebindOptions? options = null) => RebindManager.Start(this, binding, options);

        public RebindResult SetBinding(int binding, string path, RebindConflicts policy = RebindConflicts.Report, IReadOnlyList<InputActionMap>? conflictMaps = null)
        {
            CheckBindingIndex(binding);
            if (_bindings[binding].IsComposite) throw new ArgumentException("SetBinding cannot be called on a composite binding; use SetBindingPart", nameof(binding));
            if (path == null) throw new ArgumentException("unknown control ", nameof(path));
            if (path.Length > 0 && !InputControls.Known(path)) throw new ArgumentException("unknown control " + path, nameof(path));
            return ApplyBindingChange(binding, BindingPart.Whole, path, 0f, policy, conflictMaps, deferred: false);
        }

        public RebindResult SetBindingPart(int binding, BindingPart part, string path, RebindConflicts policy = RebindConflicts.Report, IReadOnlyList<InputActionMap>? conflictMaps = null)
        {
            CheckBindingIndex(binding);
            if (!_bindings[binding].IsComposite) throw new ArgumentException("SetBindingPart can only be called on a composite binding; use SetBinding", nameof(binding));
            if (part != BindingPart.Negative && part != BindingPart.Positive) throw new ArgumentOutOfRangeException(nameof(part), "part must be Negative or Positive");
            if (path == null) throw new ArgumentException("unknown control ", nameof(path));
            if (path.Length > 0 && !InputControls.Known(path)) throw new ArgumentException("unknown control " + path, nameof(path));
            return ApplyBindingChange(binding, part, path, 0f, policy, conflictMaps, deferred: false);
        }

        public void SetBindingParameters(int binding, float? scale = null, bool? invert = null, float? deadZone = null)
        {
            CheckBindingIndex(binding);
            if (scale.HasValue && (float.IsNaN(scale.Value) || float.IsInfinity(scale.Value)))
                throw new ArgumentOutOfRangeException(nameof(scale), "scale must be finite");
            if (deadZone.HasValue && (float.IsNaN(deadZone.Value) || float.IsInfinity(deadZone.Value) || deadZone.Value >= 1f))
                throw new ArgumentOutOfRangeException(nameof(deadZone), "deadZone must be below 1");
            EnsureDefaults();
            InputBinding cur = _bindings[binding];
            _bindings[binding] = cur.WithParameters(scale ?? cur.Scale, invert ?? cur.Invert, deadZone ?? cur.DeadZone);
            PruneDefaultsIfClean();
            Invalidate();
            Map.BumpAndNotify(this);
        }

        public int AddBinding(string path, float scale = 1, float deadZone = -1)
        {
            if (float.IsNaN(scale) || float.IsInfinity(scale)) throw new ArgumentOutOfRangeException(nameof(scale), "scale must be finite");
            if (float.IsNaN(deadZone) || float.IsInfinity(deadZone) || deadZone >= 1f) throw new ArgumentOutOfRangeException(nameof(deadZone), "deadZone must be below 1");
            var created = new InputBinding(path, scale, deadZone);
            if (_bindings.Count >= MaxBindings) return -1;
            EnsureDefaults();
            _bindings.Add(created);
            int idx = _bindings.Count - 1;
            Invalidate();
            Map.BumpAndNotify(this);
            return idx;
        }

        public void ResetBinding(int binding)
        {
            CheckBindingIndex(binding);
            if (_defaults == null) return;
            if (binding >= _defaults.Count) _bindings.RemoveAt(binding);
            else _bindings[binding] = _defaults[binding];
            PruneDefaultsIfClean();
            Invalidate();
            Map.BumpAndNotify(this);
        }

        public void ResetBindings()
        {
            if (_defaults == null) return;
            _bindings.Clear();
            _bindings.AddRange(_defaults);
            _defaults = null;
            _replaced = false;
            Invalidate();
            Map.BumpAndNotify(this);
        }

        public bool IsOverridden(int binding)
        {
            CheckBindingIndex(binding);
            if (_defaults == null) return false;
            if (_replaced) return true;
            if (binding >= _defaults.Count) return true;
            return !_bindings[binding].SameBinding(_defaults[binding]);
        }

        internal void CheckBindingIndex(int binding)
        {
            if (binding < 0 || binding >= _bindings.Count) throw new ArgumentOutOfRangeException(nameof(binding), "no binding at index " + binding);
        }

        internal void EnsureDefaults()
        {
            _defaults ??= new List<InputBinding>(_bindings);
        }

        internal void PruneDefaultsIfClean()
        {
            if (_defaults != null && !HasAnyOverride)
            {
                _defaults = null;
                _replaced = false;
            }
        }

        internal void Invalidate()
        {
            _sampledEpoch = -1;
        }

        internal void Replace(IReadOnlyList<InputBinding> bindings, bool markReplaced = true)
        {
            EnsureDefaults();
            _bindings.Clear();
            int count = Math.Min(bindings.Count, MaxBindings);
            for (int i = 0; i < count; ++i) _bindings.Add(bindings[i]);
            _replaced = markReplaced;
            PruneDefaultsIfClean();
            _sampledEpoch = -1;
        }

        internal void SetOverrideAt(int index, InputBinding binding)
        {
            EnsureDefaults();
            _bindings[index] = binding;
            PruneDefaultsIfClean();
            _sampledEpoch = -1;
        }

        internal void AppendOverride(InputBinding binding)
        {
            EnsureDefaults();
            _bindings.Add(binding);
            _sampledEpoch = -1;
        }

        internal bool ResetBindingsSilent()
        {
            if (_defaults == null) return false;
            _bindings.Clear();
            _bindings.AddRange(_defaults);
            _defaults = null;
            _replaced = false;
            _sampledEpoch = -1;
            return true;
        }

        [System.Runtime.CompilerServices.InlineArray(16)]
        private struct ConflictBuffer
        {
            private RebindConflict _first;
        }

        internal RebindResult ApplyBindingChange(int binding, BindingPart part, string path, float direction, RebindConflicts policy, IReadOnlyList<InputActionMap>? conflictMaps, bool deferred, List<InputAction>? deferredChanged = null)
        {
            InputBinding prev = _bindings[binding];
            string prevComposite = prev.IsComposite ? prev.Negative + "|" + prev.Positive : prev.Path;
            string prevPartPath = prev.IsComposite ? (part == BindingPart.Negative ? prev.Negative : prev.Positive) : prev.Path;
            ControlKey prevPartKey = prev.IsComposite ? (part == BindingPart.Negative ? prev.NegativeKey : prev.PositiveKey) : prev.PathKey;
            ControlKey newKey = path.Length > 0 ? InputControls.ResolveKey(path) : default;

            // A composite part never takes its sibling's control under any policy.
            if (prev.IsComposite && path.Length > 0)
            {
                BindingPart siblingPart = part == BindingPart.Negative ? BindingPart.Positive : BindingPart.Negative;
                ControlKey siblingKey = part == BindingPart.Negative ? prev.PositiveKey : prev.NegativeKey;
                if (ControlKey.Conflicts(newKey, Map.GamepadSlot, siblingKey, Map.GamepadSlot))
                {
                    var siblingConflict = new[] { new RebindConflict(this, binding, siblingPart) };
                    return new RebindResult(RebindState.Refused, RebindReason.Conflict, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, siblingConflict);
                }
            }

            ConflictBuffer rawBuf = default;
            Span<RebindConflict> buf = rawBuf;
            int total = 0;
            if (path.Length > 0)
            {
                total = CollectConflicts(path, buf, binding, part, conflictMaps);
            }
            RebindConflict[] conflicts = total == 0 ? Array.Empty<RebindConflict>() : buf.Slice(0, Math.Min(total, buf.Length)).ToArray();

            if (conflicts.Length > 0)
            {
                if (policy == RebindConflicts.Refuse)
                    return new RebindResult(RebindState.Refused, RebindReason.Conflict, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, conflicts);

                if (policy == RebindConflicts.Swap && (!CanSwapConflicts(conflicts, prevPartPath, prevPartKey) || SwapMeetsThird(conflicts, prevPartPath, binding, conflictMaps)))
                    return new RebindResult(RebindState.Refused, RebindReason.SwapIncompatible, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, conflicts);
            }

            List<InputAction>? changed = deferred ? deferredChanged : new List<InputAction>(4);
            if (conflicts.Length > 0 && (policy == RebindConflicts.Swap || policy == RebindConflicts.Unbind))
            {
                string replacement = policy == RebindConflicts.Swap ? prevPartPath : "";
                for (int i = 0; i < conflicts.Length; ++i)
                {
                    RebindConflict c = conflicts[i];
                    c.Action.EnsureDefaults();
                    InputBinding target = c.Action._bindings[c.Binding];
                    c.Action._bindings[c.Binding] = target.IsComposite ? target.WithPart(c.Part, replacement) : target.WithPath(replacement);
                    c.Action.PruneDefaultsIfClean();
                    c.Action.Invalidate();
                    c.Action.Map.BumpEpoch();
                    AddUnique(changed, c.Action);
                }
            }

            EnsureDefaults();
            InputBinding updated = prev.IsComposite ? prev.WithPart(part, path) : prev.WithPath(path);
            _bindings[binding] = updated;
            PruneDefaultsIfClean();
            Invalidate();
            Map.BumpEpoch();
            AddUnique(changed, this);

            if (!deferred && changed != null)
            {
                for (int i = 0; i < changed.Count; ++i) changed[i].Map.RaiseBindingsChanged(changed[i]);
            }

            return new RebindResult(RebindState.Completed, RebindReason.None, this, binding, path, prevComposite, updated.Negative, updated.Positive, direction, conflicts);
        }

        internal bool ValidateBindingChange(int binding, BindingPart part, string path, RebindConflicts policy, IReadOnlyList<InputActionMap>? conflictMaps, BindingPart exceptPart, out RebindResult refused)
        {
            InputBinding prev = _bindings[binding];
            string prevComposite = prev.IsComposite ? prev.Negative + "|" + prev.Positive : prev.Path;
            string prevPartPath = prev.IsComposite ? (part == BindingPart.Negative ? prev.Negative : prev.Positive) : prev.Path;
            ControlKey prevPartKey = prev.IsComposite ? (part == BindingPart.Negative ? prev.NegativeKey : prev.PositiveKey) : prev.PathKey;
            ConflictBuffer rawBuf = default;
            Span<RebindConflict> buf = rawBuf;
            int total = path.Length > 0 ? CollectConflicts(path, buf, binding, exceptPart, conflictMaps) : 0;
            RebindConflict[] conflicts = total == 0 ? Array.Empty<RebindConflict>() : buf.Slice(0, Math.Min(total, buf.Length)).ToArray();

            if (conflicts.Length > 0)
            {
                if (policy == RebindConflicts.Refuse)
                {
                    refused = new RebindResult(RebindState.Refused, RebindReason.Conflict, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, conflicts);
                    return false;
                }
                if (policy == RebindConflicts.Swap && (!CanSwapConflicts(conflicts, prevPartPath, prevPartKey) || SwapMeetsThird(conflicts, prevPartPath, binding, conflictMaps)))
                {
                    refused = new RebindResult(RebindState.Refused, RebindReason.SwapIncompatible, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, conflicts);
                    return false;
                }
            }
            refused = null!;
            return true;
        }

        internal RebindResult ApplyCompositeAllChange(int binding, string negPath, string posPath, float direction, RebindConflicts policy, IReadOnlyList<InputActionMap>? conflictMaps, bool deferred, List<InputAction>? deferredChanged = null)
        {
            InputBinding prev = _bindings[binding];
            string prevComposite = prev.Negative + "|" + prev.Positive;

            ConflictBuffer negRaw = default;
            Span<RebindConflict> negBuf = negRaw;
            int negTotal = negPath.Length > 0 ? CollectConflicts(negPath, negBuf, binding, BindingPart.Whole, conflictMaps) : 0;
            RebindConflict[] negConflicts = negTotal == 0 ? Array.Empty<RebindConflict>() : negBuf.Slice(0, Math.Min(negTotal, negBuf.Length)).ToArray();

            ConflictBuffer posRaw = default;
            Span<RebindConflict> posBuf = posRaw;
            int posTotal = posPath.Length > 0 ? CollectConflicts(posPath, posBuf, binding, BindingPart.Whole, conflictMaps) : 0;
            RebindConflict[] posConflicts = posTotal == 0 ? Array.Empty<RebindConflict>() : posBuf.Slice(0, Math.Min(posTotal, posBuf.Length)).ToArray();

            RebindConflict[] allConflicts;
            if (negConflicts.Length == 0) allConflicts = posConflicts;
            else if (posConflicts.Length == 0) allConflicts = negConflicts;
            else
            {
                allConflicts = new RebindConflict[negConflicts.Length + posConflicts.Length];
                Array.Copy(negConflicts, 0, allConflicts, 0, negConflicts.Length);
                Array.Copy(posConflicts, 0, allConflicts, negConflicts.Length, posConflicts.Length);
            }

            if (allConflicts.Length > 0)
            {
                if (policy == RebindConflicts.Refuse)
                    return new RebindResult(RebindState.Refused, RebindReason.Conflict, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, allConflicts);

                if (policy == RebindConflicts.Swap)
                {
                    if (!CanSwapConflicts(negConflicts, prev.Negative, prev.NegativeKey)
                        || !CanSwapConflicts(posConflicts, prev.Positive, prev.PositiveKey)
                        || SwapMeetsThird(negConflicts, prev.Negative, binding, conflictMaps)
                        || SwapMeetsThird(posConflicts, prev.Positive, binding, conflictMaps))
                        return new RebindResult(RebindState.Refused, RebindReason.SwapIncompatible, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, allConflicts);

                    for (int i = 0; i < negConflicts.Length; ++i)
                    {
                        for (int j = 0; j < posConflicts.Length; ++j)
                        {
                            if (!ReferenceEquals(negConflicts[i].Action, posConflicts[j].Action) || negConflicts[i].Binding != posConflicts[j].Binding) continue;
                            if (negConflicts[i].Part == posConflicts[j].Part)
                                return new RebindResult(RebindState.Refused, RebindReason.SwapIncompatible, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, allConflicts);
                            int targetSlot = negConflicts[i].Action.Map.GamepadSlot;
                            if (ControlKey.Conflicts(prev.NegativeKey, targetSlot, prev.PositiveKey, targetSlot))
                                return new RebindResult(RebindState.Refused, RebindReason.SwapIncompatible, this, binding, "", prevComposite, prev.Negative, prev.Positive, 0f, allConflicts);
                        }
                    }
                }
            }

            List<InputAction>? changed = deferred ? deferredChanged : new List<InputAction>(4);
            if (policy == RebindConflicts.Swap || policy == RebindConflicts.Unbind)
            {
                ApplyConflictReplacements(negConflicts, policy == RebindConflicts.Swap ? prev.Negative : "", changed);
                ApplyConflictReplacements(posConflicts, policy == RebindConflicts.Swap ? prev.Positive : "", changed);
            }

            EnsureDefaults();
            InputBinding updated = prev.WithPart(BindingPart.Negative, negPath).WithPart(BindingPart.Positive, posPath);
            _bindings[binding] = updated;
            PruneDefaultsIfClean();
            Invalidate();
            Map.BumpEpoch();
            AddUnique(changed, this);

            if (!deferred && changed != null)
            {
                for (int i = 0; i < changed.Count; ++i) changed[i].Map.RaiseBindingsChanged(changed[i]);
            }

            return new RebindResult(RebindState.Completed, RebindReason.None, this, binding, updated.Negative + "|" + updated.Positive, prevComposite, updated.Negative, updated.Positive, direction, allConflicts);
        }

        private static void ApplyConflictReplacements(RebindConflict[] conflicts, string replacement, List<InputAction>? changed)
        {
            for (int i = 0; i < conflicts.Length; ++i)
            {
                RebindConflict c = conflicts[i];
                c.Action.EnsureDefaults();
                InputBinding target = c.Action._bindings[c.Binding];
                c.Action._bindings[c.Binding] = target.IsComposite ? target.WithPart(c.Part, replacement) : target.WithPath(replacement);
                c.Action.PruneDefaultsIfClean();
                c.Action.Invalidate();
                c.Action.Map.BumpEpoch();
                AddUnique(changed, c.Action);
            }
        }

        private int CollectConflicts(string path, Span<RebindConflict> buf, int exceptBinding, BindingPart exceptPart, IReadOnlyList<InputActionMap>? conflictMaps)
        {
            int count = Map.FindConflicts(path, buf, this, exceptBinding, exceptPart);
            if (conflictMaps == null || conflictMaps.Count == 0) return count;
            for (int i = 0; i < conflictMaps.Count; ++i)
            {
                InputActionMap other = conflictMaps[i];
                if (other == null || ReferenceEquals(other, Map)) continue;
                bool duplicate = false;
                for (int j = 0; j < i; ++j) if (ReferenceEquals(conflictMaps[j], other)) { duplicate = true; break; }
                if (duplicate) continue;
                Span<RebindConflict> slice = count < buf.Length ? buf.Slice(count) : Span<RebindConflict>.Empty;
                count += other.FindConflicts(path, slice, this, exceptBinding, exceptPart);
            }
            return count;
        }

        private static bool CanSwapConflicts(RebindConflict[] conflicts, string prevPath, ControlKey prevKey)
        {
            for (int i = 0; i < conflicts.Length; ++i)
            {
                if (!CanSwapInto(conflicts[i], prevPath, prevKey)) return false;
                if (prevPath.Length > 0)
                {
                    for (int j = i + 1; j < conflicts.Length; ++j)
                    {
                        if (ReferenceEquals(conflicts[i].Action, conflicts[j].Action) && conflicts[i].Binding == conflicts[j].Binding)
                            return false;
                    }
                }
            }
            return true;
        }

        // the control that goes back meets an action this one is scoped apart from: the swap would leave two bound
        private bool SwapMeetsThird(RebindConflict[] conflicts, string prevPath, int binding, IReadOnlyList<InputActionMap>? conflictMaps)
        {
            if (prevPath.Length == 0) return false;
            ConflictBuffer raw = default;
            Span<RebindConflict> buf = raw;
            for (int i = 0; i < conflicts.Length; ++i)
            {
                RebindConflict c = conflicts[i];
                InputActionMap home = c.Action.Map;
                if (ThirdIn(home, c, prevPath, buf, binding)) return true;
                if (!ReferenceEquals(home, Map) && ThirdIn(Map, c, prevPath, buf, binding)) return true;
                if (conflictMaps == null) continue;
                for (int m = 0; m < conflictMaps.Count; ++m)
                {
                    InputActionMap other = conflictMaps[m];
                    if (other == null || ReferenceEquals(other, home) || ReferenceEquals(other, Map)) continue;
                    if (ThirdIn(other, c, prevPath, buf, binding)) return true;
                }
            }
            return false;
        }

        private bool ThirdIn(InputActionMap map, in RebindConflict target, string prevPath, Span<RebindConflict> buf, int binding)
        {
            int total = map.FindConflicts(prevPath, buf, target.Action, target.Binding, target.Part);
            int count = Math.Min(total, buf.Length);
            for (int i = 0; i < count; ++i)
            {
                RebindConflict hit = buf[i];
                if (ReferenceEquals(hit.Action, this) && hit.Binding == binding) continue;
                if (!hit.Action.RunsWith(this)) return true;
            }
            return false;
        }

        private static bool CanSwapInto(in RebindConflict target, string prevPath, ControlKey prevKey)
        {
            if (prevPath.Length == 0) return true;
            if (target.Part != BindingPart.Whole)
            {
                if (!prevKey.CanServeButtonOrPart) return false;
                InputBinding tb = target.Action._bindings[target.Binding];
                ControlKey sibling = target.Part == BindingPart.Negative ? tb.PositiveKey : tb.NegativeKey;
                int targetSlot = target.Action.Map.GamepadSlot;
                if (ControlKey.Conflicts(prevKey, targetSlot, sibling, targetSlot)) return false;
                return true;
            }
            if (target.Action.Kind == InputActionKind.Button) return prevKey.CanServeButtonOrPart;
            return prevKey.CanServeAxis;
        }

        private static void AddUnique(List<InputAction>? list, InputAction action)
        {
            if (list == null) return;
            for (int i = 0; i < list.Count; ++i) if (ReferenceEquals(list[i], action)) return;
            list.Add(action);
        }

        // The largest magnitude wins, the first binding on a tie.
        private void Sample()
        {
            if (_sampledEpoch == Map.Epoch && _sampledPolls == InputClock.Polls) return;
            _sampledEpoch = Map.Epoch;
            _sampledPolls = InputClock.Polls;
            float best = 0, released = 0, pressed = 0, resting = 0;
            var device = InputDevice.None;
            bool live = Map.Enabled && !InputActionMap.InputGated;
            if (live)
            {
                InputDeviceMask allowed = Map.AllowedDevices;
                foreach (var b in _bindings)
                {
                    var source = b.Device;
                    if (!Map.Allows(source, allowed)) continue;
                    var sample = b.Read(Map);
                    if (source == InputDevice.Keyboard && !Map.ReadsWhileTyping && Keyboard.TextEntry)
                    {
                        resting = Math.Max(resting, MathF.Abs(sample.Current));
                        continue;
                    }
                    if (MathF.Abs(sample.Current) > MathF.Abs(best)) { best = sample.Current; device = source; }
                    released = Math.Max(released, MathF.Abs(sample.Released));
                    pressed = Math.Max(pressed, MathF.Abs(sample.Pressed));
                }
            }
            _value = Kind == InputActionKind.Button ? MathF.Abs(best) : best;
            _device = device;
            bool down = MathF.Abs(_value) >= PressPoint;
            _typed = resting >= PressPoint;
            // a key still held as the typing ends went down for the panel: it is no press
            bool was = _wasDown || (_wasTyped && (Map.ReadsWhileTyping || !Keyboard.TextEntry));
            _pressed = live && pressed >= PressPoint && (!was || (released < PressPoint && down));
            _released = live && ((_wasDown && released < PressPoint) || (!was && pressed >= PressPoint && !down));
        }

        public float Value { get { Sample(); return _value; } }
        /// <summary>the device of the binding that won, None while nothing is held</summary>
        public InputDevice ActiveDevice { get { Sample(); return _device; } }

        public bool IsPressed => MathF.Abs(Value) >= PressPoint;
        /// <summary>Device edges retain a release and press inside one poll; held alternative bindings keep the action down.</summary>
        public bool WasPressed { get { Sample(); return _pressed; } }
        public bool WasReleased { get { Sample(); return _released; } }
        /// <summary>the same edge once per simulation step: the first step of the frame that asks gets it, the frame's later steps do not</summary>
        public bool WasPressedAt(ulong step) => Latch(WasPressed, step, ref _pressFrame, ref _pressStep);
        public bool WasReleasedAt(ulong step) => Latch(WasReleased, step, ref _releaseFrame, ref _releaseStep);

        private bool Latch(bool edge, ulong step, ref long frame, ref ulong at)
        {
            if (!edge) return false;
            if (frame != Map.Frames) { frame = Map.Frames; at = step; return true; }
            return at == step;
        }

        /// <summary>the first binding of a device as a player reads it ("W/S", "LT"), empty when the action has none there</summary>
        public string DisplayBinding(InputDevice device)
        {
            foreach (var b in _bindings) if (b.Device == device) return b.DisplayName;
            return "";
        }

        private static bool MatchesDeviceClass(InputDevice bindingDevice, InputDeviceClass cls) => cls switch
        {
            InputDeviceClass.KeyboardMouse => bindingDevice == InputDevice.Keyboard || bindingDevice == InputDevice.Mouse || bindingDevice == InputDevice.Pen || bindingDevice == InputDevice.Pointer,
            InputDeviceClass.Touch => bindingDevice == InputDevice.Pen || bindingDevice == InputDevice.Touchscreen || bindingDevice == InputDevice.Pointer,
            InputDeviceClass.GamepadGeneric or InputDeviceClass.GamepadLetters or InputDeviceClass.GamepadShapes
                or InputDeviceClass.GamepadLettersMirrored or InputDeviceClass.Handheld or InputDeviceClass.PlatformOwn => bindingDevice == InputDevice.Gamepad,
            _ => false,
        };

        private InputBinding? FirstBindingFor(InputDeviceClass cls)
        {
            InputDeviceMask allowed = Map.AllowedDevices;
            for (int i = 0; i < _bindings.Count; ++i)
            {
                InputBinding b = _bindings[i];
                if (!b.IsUnbound && Map.Allows(b.Device, allowed) && MatchesDeviceClass(b.Device, cls)) return b;
            }
            return null;
        }

        /// <summary>The first glyph of this action for cls (None: InputDevices.ActiveClass); a composite returns its positive part.</summary>
        public InputGlyph Glyph(InputDeviceClass cls = InputDeviceClass.None)
        {
            if (cls == InputDeviceClass.None) cls = InputDevices.ActiveClass;
            InputBinding? b = FirstBindingFor(cls);
            if (b == null) return default;
            ushort id = b.IsComposite
                ? (b.PositiveKey.Kind != 0 ? GlyphMap.IdOf(b.PositiveKey) : GlyphMap.IdOf(b.NegativeKey))
                : GlyphMap.IdOf(b.PathKey);
            return id == 0 ? default : new InputGlyph(id, cls);
        }

        /// <summary>All glyphs of the winning binding for cls (composite: negative, positive); returns count written.</summary>
        public int Glyphs(Span<InputGlyph> into, InputDeviceClass cls = InputDeviceClass.None)
        {
            if (cls == InputDeviceClass.None) cls = InputDevices.ActiveClass;
            InputBinding? b = FirstBindingFor(cls);
            if (b == null || into.Length == 0) return 0;
            if (b.IsComposite)
            {
                int n = 0;
                if (b.NegativeKey.Kind != 0)
                {
                    ushort id = GlyphMap.IdOf(b.NegativeKey);
                    if (id != 0 && n < into.Length) into[n++] = new InputGlyph(id, cls);
                }
                if (b.PositiveKey.Kind != 0)
                {
                    ushort id = GlyphMap.IdOf(b.PositiveKey);
                    if (id != 0 && n < into.Length) into[n++] = new InputGlyph(id, cls);
                }
                return n;
            }
            ushort single = GlyphMap.IdOf(b.PathKey);
            if (single == 0) return 0;
            into[0] = new InputGlyph(single, cls);
            return 1;
        }

        /// <summary>Readable text for cls ("A", "S/W"), empty when no binding matches cls.</summary>
        public string DisplayString(InputDeviceClass cls = InputDeviceClass.None)
        {
            Span<InputGlyph> buf = stackalloc InputGlyph[2];
            int n = Glyphs(buf, cls);
            if (n == 0) return "";
            if (n == 1) return buf[0].Text;
            return buf[0].Text + "/" + buf[1].Text;
        }

        internal void FormatGlyphNames(out string keyboard, out string gamepad, out string touch)
        {
            Span<InputGlyph> buf = stackalloc InputGlyph[2];
            int kn = Glyphs(buf, InputDeviceClass.KeyboardMouse);
            keyboard = kn == 0 ? "" : kn == 1 ? buf[0].Name : buf[0].Name + " " + buf[1].Name;
            int gn = Glyphs(buf, InputDeviceClass.GamepadLetters);
            gamepad = gn == 0 ? "" : gn == 1 ? buf[0].Name : buf[0].Name + " " + buf[1].Name;
            touch = "";
        }

        /// <summary>the value at the end of the last frame</summary>
        public float PreviousValue => _frameValue;

        internal InputDevice EndFrame()
        {
            Sample();
            _wasDown = MathF.Abs(_value) >= PressPoint;
            _wasTyped = _typed;
            _frameValue = _value;
            return _device;
        }

        // enabled: a control held already raises no press; disabled: no state is left to raise a release later
        internal void Reset(bool enabled)
        {
            _sampledEpoch = -1;
            _wasDown = enabled && IsPressed;
            _wasTyped = enabled && _typed;
            _frameValue = 0;
            _pressed = _released = false;
        }
    }

    /// <summary>Named actions (manual 22, "Input actions"): what a game reads instead of keys, loaded from and saved as JSON for rebinding.</summary>
    public sealed class InputActionMap : IDisposable
    {
        private static readonly List<InputActionMap> Registry = new();
        private static readonly HashSet<string> DuplicateWarned = new(StringComparer.Ordinal);
        private static readonly List<InputActionMap> EnabledMaps = new();
        // moves when a map is registered or leaves, or an action is added: what waiting InputPrompts try again on
        internal static int Generation;

        private readonly List<InputAction> _actions = new();
        private readonly Dictionary<string, InputAction> _byName = new(StringComparer.Ordinal);
        private readonly Action<float> _onFrameEnded;
        public const int AnyGamepadSlot = -1;
        public const int NoGamepadSlot = -2;
        private bool _enabled;
        private int _gamepadSlot = AnyGamepadSlot;
        private InputDeviceMask _allowedDevices = InputDeviceMask.All;
        private bool _readsWhileTyping;
        private int _joystickSlot = -1;

        public InputActionMap(string name = "") : this(name, register: true) { }

        internal InputActionMap(string name, bool register)
        {
            Name = name ?? "";
            Owner = Unit.Creating;
            _onFrameEnded = _ => { if (!TestPolling) EndFrame(); };
            if (register && Name.Length > 0)
            {
                for (int i = 0; i < Registry.Count; ++i)
                {
                    if (string.Equals(Registry[i].Name, Name, StringComparison.Ordinal))
                    {
                        if (DuplicateWarned.Add(Name)) Log.Warning("input", $"two input action maps are named {Name}: Find gives the newest");
                        break;
                    }
                }
                Registry.Add(this);
                ++Generation;
            }
        }

        public string Name { get; }
        internal Unit? Owner { get; }
        public IReadOnlyList<InputAction> Actions => _actions;
        public bool Enabled => _enabled;
        /// <summary>the device of the last frame in which an action of the map was held</summary>
        public InputDevice LastDevice { get; private set; }
        /// <summary>the gamepad slot the map reads, 0 to 7; -1: Gamepad.Current; -2: no gamepad (paired user lost or keyboard-mouse scheme)</summary>
        public int GamepadSlot
        {
            get => _gamepadSlot;
            set
            {
                if (value < NoGamepadSlot || value > 7) throw new ArgumentOutOfRangeException(nameof(value), "a gamepad slot is -2 to 7");
                if (_gamepadSlot != value) _readDevices &= ~InputDeviceMask.Gamepad;
                _gamepadSlot = value;
                ++Epoch;
            }
        }

        /// <summary>Devices this action map reads; bindings for other devices are ignored (default All).</summary>
        public InputDeviceMask AllowedDevices
        {
            get => _allowedDevices;
            set
            {
                if (_allowedDevices == value) return;
                _allowedDevices = value;
                ++Epoch;
            }
        }

        internal bool Allows(InputDevice device, InputDeviceMask mask) => device switch
        {
            InputDevice.Keyboard => (mask & InputDeviceMask.Keyboard) != 0,
            InputDevice.Mouse => (mask & InputDeviceMask.Mouse) != 0,
            InputDevice.Gamepad => (mask & InputDeviceMask.Gamepad) != 0,
            InputDevice.Pen => (mask & InputDeviceMask.Pen) != 0,
            InputDevice.Joystick => (mask & InputDeviceMask.Joystick) != 0,
            InputDevice.Touchscreen => (mask & InputDeviceMask.Touchscreen) != 0,
            InputDevice.Pointer => (mask & (InputDeviceMask.Pointer | InputDeviceMask.Mouse)) != 0,  // whoever has the mouse points with it
            _ => false,
        };

        /// <summary>Creates an independent copy of this map and its bindings without registering a duplicate map name by default.</summary>
        public InputActionMap Clone(string? name = null, bool register = false)
        {
            var copy = new InputActionMap(name ?? Name, register)
            {
                _gamepadSlot = _gamepadSlot,
                _allowedDevices = _allowedDevices,
                _readsWhileTyping = _readsWhileTyping,
                _joystickSlot = _joystickSlot,
            };
            for (int i = 0; i < _actions.Count; ++i)
            {
                InputAction src = _actions[i];
                InputAction dst = copy.Add(src.Name, src.Kind);
                dst.PressPoint = src.PressPoint;
                dst.InScopes([.. src.Scopes]);
                var bindings = src.Bindings;
                for (int bi = 0; bi < bindings.Count; ++bi)
                {
                    InputBinding b = bindings[bi];
                    dst.Bind(b.IsComposite
                        ? InputBinding.CompositeWithDeadZone(b.Negative, b.Positive, b.Scale, b.Invert, b.DeadZone)
                        : new InputBinding(b.Path, b.Scale, b.DeadZone) { Invert = b.Invert });
                }
            }
            return copy;
        }

        internal void ResetActions(bool latchHeld)
        {
            ++Epoch;
            for (int i = 0; i < _actions.Count; ++i) _actions[i].Reset(latchHeld && !InputGated);
        }

        /// <summary>The map's key bindings read on while a screen panel takes what is typed (Keyboard.TextEntry): a chat's own send and close keys. Off, they are at rest and a key held as the typing began is released.</summary>
        public bool ReadsWhileTyping
        {
            get => _readsWhileTyping;
            set { _readsWhileTyping = value; ++Epoch; }
        }

        /// <summary>the joystick slot the map reads, 0 to 7; -1: the connected one in the lowest slot (Joystick.Current)</summary>
        public int JoystickSlot
        {
            get => _joystickSlot;
            set
            {
                if (value < -1 || value > 7) throw new ArgumentOutOfRangeException(nameof(value), "a joystick slot is -1 to 7");
                if (_joystickSlot != value) _readDevices &= ~InputDeviceMask.Joystick;
                _joystickSlot = value;
                ++Epoch;
            }
        }

        public bool HasOverrides
        {
            get
            {
                for (int i = 0; i < _actions.Count; ++i)
                    if (_actions[i].HasAnyOverride) return true;
                return false;
            }
        }

        [CalledPerEvent] public event Action<InputAction>? BindingsChanged;

        public static bool InputGated { get; internal set; }

        public static InputActionMap? Find(string name)
        {
            if (string.IsNullOrEmpty(name)) return null;
            for (int i = Registry.Count - 1; i >= 0; --i)
                if (string.Equals(Registry[i].Name, name, StringComparison.Ordinal)) return Registry[i];
            return null;
        }

        public static InputAction? FindAction(string mapAndAction)
        {
            if (string.IsNullOrEmpty(mapAndAction)) return null;
            int slash = mapAndAction.IndexOf('/');
            if (slash <= 0 || slash + 1 >= mapAndAction.Length) return null;
            var map = Find(mapAndAction.Substring(0, slash));
            return map != null && map.TryGet(mapAndAction.Substring(slash + 1), out var action) ? action : null;
        }

        internal static IReadOnlyList<InputActionMap> RegisteredMaps => Registry;

        // The resumed test reads the same input frame as the systems that ran during its yield.
        internal static bool TestPolling;
        internal static void BeforeTestPoll()
        {
            if (!TestPolling) return;
            for (int i = 0; i < EnabledMaps.Count; ++i) EnabledMaps[i].EndFrame();
        }

        internal static void ResetEnabledMaps(bool enabledState)
        {
            for (int i = 0; i < EnabledMaps.Count; ++i)
            {
                InputActionMap m = EnabledMaps[i];
                ++m.Epoch;
                for (int j = 0; j < m._actions.Count; ++j) m._actions[j].Reset(enabledState);
            }
        }

        internal static void CancelForHost() => RebindManager.CancelForHost();

        internal static void ReleaseAll()
        {
            InputUserManager.ReleaseAll();
            InputDevices.ResetAll();
            InputGlyphSets.ResetAll();
            RebindManager.ReleaseAll();
            for (int i = EnabledMaps.Count - 1; i >= 0; --i) EnabledMaps[i].Disable();
            for (int i = 0; i < Registry.Count; ++i) Registry[i].BindingsChanged = null;
            Registry.Clear();
            EnabledMaps.Clear();
            DuplicateWarned.Clear();
        }

        // the maps one unit made, with their rebinding; another game's maps stay registered and enabled
        internal static void Release(Unit unit)
        {
            InputUserManager.Release(unit);
            InputDevices.ResetAll();
            InputGlyphSets.Release(unit);
            RebindManager.Release(unit);
            for (int i = EnabledMaps.Count - 1; i >= 0; --i) if (unit.Owns(EnabledMaps[i].Owner)) EnabledMaps[i].Disable();
            for (int i = Registry.Count - 1; i >= 0; --i)
            {
                if (!unit.Owns(Registry[i].Owner)) continue;
                Registry[i].BindingsChanged = null;
                DuplicateWarned.Remove(Registry[i].Name);
                Registry.RemoveAt(i);
                ++Generation;
            }
        }

        internal long Epoch { get; private set; }
        internal long Frames { get; private set; }

        private InputDeviceMask _readDevices;
        private int _devicePoll;
        private JageGamepadState _pad;
        private JageJoystickState _stick;
        private JagePointerState _mouse;
        private JagePenState _pen;
        private bool _keysDown, _keysPressed, _keysReleased;
        private Touch _primary;
        private bool _hasPrimary;

        // A rebind changes the action epoch inside the same input frame.
        private bool FirstRead(InputDeviceMask device)
        {
            if (_devicePoll != InputClock.Polls)
            {
                _devicePoll = InputClock.Polls;
                _readDevices = InputDeviceMask.None;
            }
            if ((_readDevices & device) != 0) return false;
            _readDevices |= device;
            return true;
        }

        internal ref readonly JageGamepadState Pad
        {
            get
            {
                if (FirstRead(InputDeviceMask.Gamepad))
                    _pad = _gamepadSlot switch
                    {
                        NoGamepadSlot => default,
                        AnyGamepadSlot => Gamepad.ReadCurrent(out _),
                        _ => Gamepad.ReadSlot((uint)_gamepadSlot),
                    };
                return ref _pad;
            }
        }

        internal ref readonly JageJoystickState Stick
        {
            get
            {
                if (FirstRead(InputDeviceMask.Joystick))
                    _stick = _joystickSlot < 0 ? Joystick.ReadCurrent(out _) : Joystick.ReadSlot((uint)_joystickSlot);
                return ref _stick;
            }
        }

        internal ref readonly JagePointerState MouseState
        {
            get
            {
                if (FirstRead(InputDeviceMask.Mouse)) _mouse = Mouse.State();
                return ref _mouse;
            }
        }

        internal ref readonly JagePenState PenState
        {
            get
            {
                if (FirstRead(InputDeviceMask.Pen)) _pen = Pen.Read();
                return ref _pen;
            }
        }

        internal bool PrimaryTouch(out Touch touch)
        {
            if (FirstRead(InputDeviceMask.Touchscreen)) _hasPrimary = Input.TryGetPrimaryTouch(out _primary);
            touch = _primary;
            return _hasPrimary;
        }

        internal unsafe InputSample ReadKey(InputButton key)
        {
            if (FirstRead(InputDeviceMask.Keyboard))
            {
                _keysDown = Engine.Attached && Engine.Api->input_key(0, Abi.JAGE_INPUT_DOWN) != 0;
                _keysPressed = Engine.Attached && Engine.Api->input_key(0, Abi.JAGE_INPUT_PRESSED) != 0;
                _keysReleased = _keysDown && Engine.Api->input_key(0, Abi.JAGE_INPUT_RELEASED) != 0;
            }
            if (_keysDown && key.IsPressed) return new(1, _keysReleased && key.WasReleased ? 0 : 1, 1);
            return new(0, 0, _keysPressed && key.WasPressed ? 1 : 0);
        }

        internal void BumpEpoch() => ++Epoch;

        internal void RaiseBindingsChanged(InputAction action)
        {
            var handlers = BindingsChanged;
            if (handlers == null) return;
            using var owner = new RunsAs(Owner);
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<InputAction>)d)(action); }
                catch (Exception e) { Fault.Report("managed", "a BindingsChanged handler threw", e); }
            }
        }

        internal void BumpAndNotify(InputAction action)
        {
            ++Epoch;
            RaiseBindingsChanged(action);
        }

        public InputAction Add(string name, InputActionKind kind)
        {
            if (_byName.ContainsKey(name)) throw new ArgumentException("the map already has an action " + name, nameof(name));
            var a = new InputAction(this, name, kind);
            _actions.Add(a);
            ++Generation;
            _byName[name] = a;
            return a;
        }

        public InputAction this[string name] => _byName.TryGetValue(name, out var a) ? a : throw new KeyNotFoundException("no input action " + name);
        public bool TryGet(string name, out InputAction? action) => _byName.TryGetValue(name, out action);

        public void Enable()
        {
            if (_enabled) return;
            _enabled = true;
            ++Epoch;
            EnabledMaps.Add(this);
            Services.FrameEnded += _onFrameEnded;
            foreach (var a in _actions) a.Reset(!InputGated);
        }

        public void Disable()
        {
            if (!_enabled) return;
            _enabled = false;
            _readDevices = InputDeviceMask.None;
            ++Epoch;
            EnabledMaps.Remove(this);
            Services.FrameEnded -= _onFrameEnded;
            foreach (var a in _actions) a.Reset(false);
        }

        public void Dispose()
        {
            RebindManager.OnMapDisposed(this);
            Disable();
            if (Registry.Remove(this)) ++Generation;
            BindingsChanged = null;
        }

        public void ResetBindings()
        {
            List<InputAction>? changed = null;
            for (int i = 0; i < _actions.Count; ++i)
            {
                if (_actions[i].ResetBindingsSilent())
                {
                    changed ??= new List<InputAction>();
                    changed.Add(_actions[i]);
                }
            }
            if (changed == null) return;
            ++Epoch;
            for (int i = 0; i < changed.Count; ++i) RaiseBindingsChanged(changed[i]);
        }

        /// <summary>The scopes the map's actions name, in the order of their first use.</summary>
        public IReadOnlyList<string> Scopes
        {
            get
            {
                var names = new List<string>();
                foreach (var a in _actions)
                    foreach (string scope in a.Scopes)
                        if (!names.Contains(scope)) names.Add(scope);
                return names;
            }
        }

        /// <summary>The bindings that hold the control. With except, actions it never runs with (InputAction.RunsWith) are left out.</summary>
        public int FindConflicts(string path, Span<RebindConflict> into, InputAction? except = null, int exceptBinding = -1, BindingPart exceptPart = BindingPart.Whole)
        {
            if (path == null) throw new ArgumentException("unknown control ", nameof(path));
            if (path.Length == 0) return 0;
            ControlKey key = InputControls.ResolveKey(path);
            int slotA = except != null ? except.Map.GamepadSlot : _gamepadSlot;
            int slotB = _gamepadSlot;
            if (key.IsJoystick)
            {
                slotA = except != null ? except.Map.JoystickSlot : _joystickSlot;
                slotB = _joystickSlot;
            }
            int count = 0;
            for (int i = 0; i < _actions.Count; ++i)
            {
                InputAction a = _actions[i];
                if (except != null && !ReferenceEquals(a, except) && !a.RunsWith(except)) continue;
                var bindings = a.Bindings;
                for (int bi = 0; bi < bindings.Count; ++bi)
                {
                    InputBinding b = bindings[bi];
                    bool sameTarget = ReferenceEquals(a, except) && bi == exceptBinding;
                    if (b.IsComposite)
                    {
                        if (!(sameTarget && (exceptPart == BindingPart.Whole || exceptPart == BindingPart.Negative)))
                        {
                            if (ControlKey.Conflicts(key, slotA, b.NegativeKey, slotB))
                            {
                                if (count < into.Length) into[count] = new RebindConflict(a, bi, BindingPart.Negative);
                                ++count;
                            }
                        }
                        if (!(sameTarget && (exceptPart == BindingPart.Whole || exceptPart == BindingPart.Positive)))
                        {
                            if (ControlKey.Conflicts(key, slotA, b.PositiveKey, slotB))
                            {
                                if (count < into.Length) into[count] = new RebindConflict(a, bi, BindingPart.Positive);
                                ++count;
                            }
                        }
                    }
                    else
                    {
                        if (sameTarget) continue;
                        if (ControlKey.Conflicts(key, slotA, b.PathKey, slotB))
                        {
                            if (count < into.Length) into[count] = new RebindConflict(a, bi, BindingPart.Whole);
                            ++count;
                        }
                    }
                }
            }
            return count;
        }

        private void EndFrame()
        {
            var device = InputDevice.None;
            foreach (var a in _actions)
            {
                var d = a.EndFrame();
                if (d != InputDevice.None && device == InputDevice.None) device = d;
            }
            if (device != InputDevice.None) LastDevice = device;
            _readDevices = InputDeviceMask.None;
            ++Frames;
            ++Epoch;
        }

        public string OverridesToJson() => InputOverrides.ToJson(new[] { this });

        /// <summary>the map as JSON: {"format": "jage-input-actions", "version": 1, "name": ..., "actions": [{"name", "kind", "press_point", "bindings": [...]}]}; version 2 with "scopes" per action as soon as one action names a scope</summary>
        public string ToJson()
        {
            using var stream = new MemoryStream();
            using (var w = new Utf8JsonWriter(stream, new JsonWriterOptions { Indented = true }))
            {
                w.WriteStartObject();
                w.WriteString("format", "jage-input-actions");
                bool scoped = false;
                foreach (var a in _actions) scoped = scoped || a.Scopes.Count > 0;
                w.WriteNumber("version", scoped ? 2 : 1);
                w.WriteString("name", Name);
                w.WriteStartArray("actions");
                foreach (var a in _actions)
                {
                    w.WriteStartObject();
                    w.WriteString("name", a.Name);
                    w.WriteString("kind", a.Kind == InputActionKind.Axis ? "Axis" : "Button");
                    w.WriteNumber("press_point", a.PressPoint);
                    if (a.Scopes.Count > 0)
                    {
                        w.WriteStartArray("scopes");
                        foreach (string scope in a.Scopes) w.WriteStringValue(scope);
                        w.WriteEndArray();
                    }
                    w.WriteStartArray("bindings");
                    foreach (var b in a.Bindings) b.Write(w);
                    w.WriteEndArray();
                    w.WriteEndObject();
                }
                w.WriteEndArray();
                w.WriteEndObject();
            }
            return Encoding.UTF8.GetString(stream.ToArray());
        }

        /// <summary>a map from its JSON; false with the reason when the document is not one (a later version, an unknown kind, a name twice, a binding without a path, an unknown control)</summary>
        public static bool TryParse(string json, out InputActionMap map, out string error) => TryParseInternal(json, register: true, out map, out error);

        internal static bool TryParseInternal(string json, bool register, out InputActionMap map, out string error)
        {
            map = new InputActionMap("", register: false);
            error = "";
            try
            {
                using var doc = JsonDocument.Parse(json);
                var root = doc.RootElement;
                if (!root.TryGetProperty("format", out var format) || format.GetString() != "jage-input-actions") { error = "not a jage-input-actions document"; return false; }
                int documentVersion = root.TryGetProperty("version", out var version) ? version.GetInt32() : 1;
                if (documentVersion > 2) { error = $"version {documentVersion} is newer than this reader's 2"; return false; }
                string parsedName = root.TryGetProperty("name", out var n) ? n.GetString() ?? "" : "";
                var parsed = new InputActionMap(parsedName, register: false);
                if (root.TryGetProperty("actions", out var actions))
                {
                    foreach (var a in actions.EnumerateArray())
                    {
                        string name = a.TryGetProperty("name", out var an) ? an.GetString() ?? "" : "";
                        if (name.Length == 0) { error = "an action without a name"; return false; }
                        string kind = a.TryGetProperty("kind", out var k) ? k.GetString() ?? "" : "Button";
                        if (kind != "Button" && kind != "Axis") { error = $"action {name}: unknown kind {kind} (Button or Axis)"; return false; }
                        if (parsed._byName.ContainsKey(name)) { error = $"action {name} appears twice"; return false; }
                        var action = parsed.Add(name, kind == "Axis" ? InputActionKind.Axis : InputActionKind.Button);
                        if (a.TryGetProperty("press_point", out var pp)) action.PressPoint = pp.GetSingle();
                        if (a.TryGetProperty("scopes", out var scopes))
                        {
                            if (documentVersion < 2) { error = $"action {name}: scopes need version 2"; return false; }
                            if (scopes.ValueKind != JsonValueKind.Array) { error = $"action {name}: scopes must be a list of names"; return false; }
                            var names = new List<string>();
                            foreach (var scope in scopes.EnumerateArray())
                            {
                                string scopeName = scope.ValueKind == JsonValueKind.String ? scope.GetString() ?? "" : "";
                                if (scopeName.Length == 0) { error = $"action {name}: scopes must be a list of names"; return false; }
                                names.Add(scopeName);
                            }
                            action.InScopes(names.ToArray());
                        }
                        if (!a.TryGetProperty("bindings", out var bindings)) continue;
                        foreach (var b in bindings.EnumerateArray())
                        {
                            if (!InputBinding.TryRead(b, name, allowEmpty: false, null, out var parsedBinding, out error)) return false;
                            action.Bind(parsedBinding!);
                        }
                    }
                }
                if (register && parsed.Name.Length > 0)
                {
                    for (int i = 0; i < Registry.Count; ++i)
                    {
                        if (string.Equals(Registry[i].Name, parsed.Name, StringComparison.Ordinal))
                        {
                            if (DuplicateWarned.Add(parsed.Name)) Log.Warning("input", $"two input action maps are named {parsed.Name}: Find gives the newest");
                            break;
                        }
                    }
                    Registry.Add(parsed);
                    ++Generation;
                }
                map = parsed;
                return true;
            }
            catch (JsonException e)
            {
                error = e.Message;
                return false;
            }
            catch (InvalidOperationException e)
            {
                error = e.Message;
                return false;
            }
            catch (FormatException e)
            {
                error = e.Message;
                return false;
            }
        }

        /// <summary>replaces the bindings of every action the JSON names (jage-input-actions) or applies jage-input-overrides entries for this map</summary>
        public bool ApplyOverrides(string json, out string error) => ApplyOverrides(json, out _, out error);

        public bool ApplyOverrides(string json, out string dropped, out string error)
        {
            dropped = "";
            error = "";
            if (InputOverrides.IsOverridesFormat(json))
                return InputOverrides.ApplySingle(this, json, out dropped, out error);
            if (!TryParseInternal(json, register: false, out var other, out error)) return false;
            foreach (var a in other.Actions)
                if (!_byName.ContainsKey(a.Name)) { error = "no input action " + a.Name; return false; }
            foreach (var a in other.Actions) _byName[a.Name].Replace(a.Bindings, markReplaced: true);
            ++Epoch;
            foreach (var a in other.Actions) RaiseBindingsChanged(_byName[a.Name]);
            return true;
        }
    }

    // A control path resolved onto its device once: a key or mouse button, the mouse's motion or wheel, a gamepad button, trigger or stick,
    // a pen control, a joystick's button, axis or stick, a finger's value or the pointer's.
    internal enum ControlKind : byte
    {
        None, Button, DeltaX, DeltaY, ScrollX, ScrollY, PadButton, TriggerButton, LeftTrigger, RightTrigger, Stick, PenPressure, PenTilt, PenDeltaX, PenDeltaY,
        JoyButton, JoyAxis, JoyStick, Touch, Pointer
    }

    // Apply the binding to all three values, including both edges of a tap inside one poll.
    internal readonly record struct InputSample(float Current, float Released, float Pressed)
    {
        internal InputSample(float value) : this(value, value, value) { }

        internal static InputSample Button(uint bit, uint down, uint released, uint pressed) =>
            new((down & bit) != 0 ? 1 : 0, (down & ~released & bit) != 0 ? 1 : 0, ((down | pressed) & bit) != 0 ? 1 : 0);

        public static InputSample operator -(InputSample a, InputSample b) =>
            new(a.Current - b.Current, a.Released - b.Released, a.Pressed - b.Pressed);
    }

    internal readonly struct InputControl
    {
        public readonly InputDevice Device;
        public readonly ControlKind Kind;
        public readonly InputButton? Button;
        public readonly int Index;  // a gamepad button's bit index; a stick: 0 left, 1 right; a joystick's button, axis or stick; a finger
        public readonly byte Part;  // a stick's or pen tilt's x, y, up, down, left, right; a finger's or the pointer's value

        public InputControl(InputDevice device, ControlKind kind, InputButton? button = null, int index = 0, byte part = 0)
        {
            Device = device;
            Kind = kind;
            Button = button;
            Index = index;
            Part = part;
        }

        public bool IsMotion => Kind is ControlKind.DeltaX or ControlKind.DeltaY or ControlKind.ScrollX or ControlKind.ScrollY or ControlKind.PenDeltaX or ControlKind.PenDeltaY
            || (Kind is ControlKind.Touch or ControlKind.Pointer && Part < InputControls.TouchPress);
    }

    // Control paths onto the devices: the Input System's names the devices carry (chapter 04 and 22).
    internal static class InputControls
    {
        private const float StickDeadZone = 0.15f;
        private static readonly string[] Parts = { "x", "y", "up", "down", "left", "right" };
        private static readonly string[] MouseButtons = { "leftButton", "rightButton", "middleButton", "backButton", "forwardButton" };
        private static readonly string[] PadButtonNames = {
            "buttonSouth", "buttonEast", "buttonWest", "buttonNorth",
            "leftShoulder", "rightShoulder", "select", "start", "guide",
            "leftStickPress", "rightStickPress", "dpad/up", "dpad/right", "dpad/down", "dpad/left"
        };
        // a finger's and the pointer's values in pixels of the window, then its contact; the pointer has the first five
        private static readonly string[] TouchParts = { "position/x", "position/y", "delta/x", "delta/y", "press", "pressure", "tap" };
        internal const byte TouchPress = 4, TouchPressure = 5, TouchTap = 6;
        internal const int TouchSlots = 10, PrimaryTouch = 10, AnyTouch = 11;

        private static bool TryNumber(string text, int max, out int value) =>
            int.TryParse(text, NumberStyles.None, CultureInfo.InvariantCulture, out value) && value <= max && (text.Length == 1 || text[0] != '0');

        // "<Device>/control" (the saved form) or "/Device/control" (InputButton.Path)
        private static (string device, string control) Split(string path)
        {
            if (path.Length >= 3 && path[0] == '<')
            {
                int close = path.IndexOf('>');
                if (close < 0 || close + 1 >= path.Length || path[close + 1] != '/') return ("", "");
                return (path.Substring(1, close - 1), path.Substring(close + 2));
            }
            if (path.Length >= 3 && path[0] == '/')
            {
                int slash = path.IndexOf('/', 1);
                if (slash < 0 || slash + 1 >= path.Length) return ("", "");
                return (path.Substring(1, slash - 1), path.Substring(slash + 1));
            }
            return ("", "");
        }

        internal static bool TryResolve(string path, out InputControl control, out ControlKey key)
        {
            control = default;
            key = default;
            var (device, name) = Split(path);
            switch (device)
            {
                case "Keyboard":
                {
                    var button = Keyboard.Current.Control(name);
                    if (button == null) return false;
                    control = new InputControl(InputDevice.Keyboard, ControlKind.Button, button);
                    if (button is KeyButton kb) key = ControlKey.OfKey(kb.Key);
                    else if (button is NativeKeyButton nb) key = ControlKey.OfNativeKey(nb.Code);
                    else if (name == "shift") key = ControlKey.OfEitherKey(0);
                    else if (name == "ctrl") key = ControlKey.OfEitherKey(1);
                    else if (name == "alt") key = ControlKey.OfEitherKey(2);
                    else return false;
                    return true;
                }
                case "Mouse":
                {
                    var m = Mouse.Current;
                    (InputButton? button, uint mbIndex) = name switch
                    {
                        "leftButton" => ((InputButton?)m.Left, 0u),
                        "rightButton" => (m.Right, 1u),
                        "middleButton" => (m.Middle, 2u),
                        "backButton" => (m.Back, 3u),
                        "forwardButton" => (m.Forward, 4u),
                        _ => (null, 0u),
                    };
                    if (button != null)
                    {
                        control = new InputControl(InputDevice.Mouse, ControlKind.Button, button);
                        key = ControlKey.OfMouseButton(mbIndex);
                        return true;
                    }
                    (ControlKind kind, uint axisIndex) = name switch
                    {
                        "delta/x" => (ControlKind.DeltaX, 0u),
                        "delta/y" => (ControlKind.DeltaY, 1u),
                        "scroll/x" => (ControlKind.ScrollX, 2u),
                        "scroll/y" => (ControlKind.ScrollY, 3u),
                        _ => (ControlKind.None, 0u),
                    };
                    if (kind == ControlKind.None) return false;
                    control = new InputControl(InputDevice.Mouse, kind);
                    key = ControlKey.OfMouseAxis(axisIndex);
                    return true;
                }
                case "Gamepad":
                {
                    if (name == "leftTrigger" || name == "rightTrigger")
                    {
                        uint t = name == "leftTrigger" ? 0u : 1u;
                        control = new InputControl(InputDevice.Gamepad, t == 0 ? ControlKind.LeftTrigger : ControlKind.RightTrigger);
                        key = ControlKey.OfPadTrigger(t);
                        return true;
                    }
                    int slash = name.IndexOf('/');
                    if (slash > 0 && (name.StartsWith("leftStick/", StringComparison.Ordinal) || name.StartsWith("rightStick/", StringComparison.Ordinal)))
                    {
                        int part = Array.IndexOf(Parts, name.Substring(slash + 1));
                        if (part < 0) return false;
                        int stick = name[0] == 'l' ? 0 : 1;
                        control = new InputControl(InputDevice.Gamepad, ControlKind.Stick, null, stick, (byte)part);
                        key = ControlKey.OfPadStick((uint)stick, (byte)part);
                        return true;
                    }
                    int button = PadButtonIndex(name);
                    if (button >= 0)
                    {
                        control = new InputControl(InputDevice.Gamepad, ControlKind.PadButton, index: button);
                        key = ControlKey.OfPadButton((uint)button);
                        return true;
                    }
                    // A trigger found by its button name has the button's half-travel threshold.
                    bool left = name.Equals("leftTrigger", StringComparison.OrdinalIgnoreCase);
                    if (!left && !name.Equals("rightTrigger", StringComparison.OrdinalIgnoreCase)) return false;
                    control = new InputControl(InputDevice.Gamepad, ControlKind.TriggerButton, index: left ? 0 : 1);
                    key = ControlKey.OfPadTrigger((uint)control.Index);
                    return true;
                }
                case "Pen":
                {
                    var pen = Pen.Current;
                    (InputButton? button, uint pbIndex) = name switch
                    {
                        "tip" => ((InputButton?)pen.Tip, 0u),
                        "eraser" => (pen.Eraser, 1u),
                        "barrel" => (pen.Barrel, 2u),
                        "inRange" => (pen.InRangeButton, 3u),
                        "upper" => (pen.Upper, 4u),
                        _ => (null, 0u),
                    };
                    if (button != null)
                    {
                        control = new InputControl(InputDevice.Pen, ControlKind.Button, button);
                        key = ControlKey.OfPenButton(pbIndex);
                        return true;
                    }
                    if (name == "pressure")
                    {
                        control = new InputControl(InputDevice.Pen, ControlKind.PenPressure);
                        key = ControlKey.OfPenAxis(0);
                        return true;
                    }
                    if (name == "delta/x")
                    {
                        control = new InputControl(InputDevice.Pen, ControlKind.PenDeltaX);
                        key = ControlKey.OfPenAxis(1);
                        return true;
                    }
                    if (name == "delta/y")
                    {
                        control = new InputControl(InputDevice.Pen, ControlKind.PenDeltaY);
                        key = ControlKey.OfPenAxis(2);
                        return true;
                    }
                    if (name.StartsWith("tilt/", StringComparison.Ordinal))
                    {
                        int part = Array.IndexOf(Parts, name.Substring(5));
                        if (part < 0) return false;
                        control = new InputControl(InputDevice.Pen, ControlKind.PenTilt, null, 0, (byte)part);
                        key = ControlKey.OfPenTilt((byte)part);
                        return true;
                    }
                    return false;
                }
                case "Joystick":
                {
                    if (name == "trigger" || name.StartsWith("button", StringComparison.Ordinal))
                    {
                        int b = 0;
                        if (name != "trigger" && !TryNumber(name.Substring(6), Joystick.ButtonCount - 1, out b)) return false;
                        control = new InputControl(InputDevice.Joystick, ControlKind.JoyButton, null, b);
                        key = ControlKey.OfJoyButton((uint)b);
                        return true;
                    }
                    if (name == "z" || name == "twist")
                    {
                        int a = name == "z" ? 0 : 1;
                        control = new InputControl(InputDevice.Joystick, ControlKind.JoyAxis, null, a);
                        key = ControlKey.OfJoyAxis((uint)a);
                        return true;
                    }
                    if (name.StartsWith("stick/", StringComparison.Ordinal) || name.StartsWith("hat/", StringComparison.Ordinal))
                    {
                        int stick = name[0] == 's' ? 0 : 1;
                        int part = Array.IndexOf(Parts, name.Substring(name.IndexOf('/') + 1));
                        if (part < 0) return false;
                        control = new InputControl(InputDevice.Joystick, ControlKind.JoyStick, null, stick, (byte)part);
                        key = ControlKey.OfJoyStick((uint)stick, (byte)part);
                        return true;
                    }
                    return false;
                }
                case "Touchscreen":
                {
                    int slash = name.IndexOf('/');
                    if (slash <= 0) return false;
                    string who = name.Substring(0, slash);
                    int finger;
                    if (who == "primaryTouch") finger = PrimaryTouch;
                    else if (who == "touch*") finger = AnyTouch;
                    else if (!who.StartsWith("touch", StringComparison.Ordinal) || !TryNumber(who.Substring(5), TouchSlots - 1, out finger)) return false;
                    int part = Array.IndexOf(TouchParts, name.Substring(slash + 1));
                    if (part < 0 || (part == TouchTap && finger != PrimaryTouch)) return false;
                    control = new InputControl(InputDevice.Touchscreen, ControlKind.Touch, null, finger, (byte)part);
                    key = ControlKey.OfTouch((uint)finger, (byte)part);
                    return true;
                }
                case "Pointer":
                {
                    int part = Array.IndexOf(TouchParts, name);
                    if (part < 0 || part > TouchPress) return false;
                    control = new InputControl(InputDevice.Pointer, ControlKind.Pointer, null, 0, (byte)part);
                    key = ControlKey.OfPointer((byte)part);
                    return true;
                }
                default:
                    return false;
            }
        }

        private static string TouchName(uint finger) => finger == PrimaryTouch ? "primaryTouch" : finger == AnyTouch ? "touch*" : "touch" + finger.ToString(CultureInfo.InvariantCulture);

        internal static int PadButtonIndex(string name)
        {
            for (int i = 0; i < PadButtonNames.Length; ++i)
                if (string.Equals(PadButtonNames[i], name, StringComparison.OrdinalIgnoreCase)) return i;
            return name switch
            {
                "a" or "cross" => (int)GamepadButton.South, "b" or "circle" => (int)GamepadButton.East,
                "x" or "square" => (int)GamepadButton.West, "y" or "triangle" => (int)GamepadButton.North,
                _ => -1,
            };
        }

        public static bool Known(string path) => TryResolve(path, out _, out _);

        public static InputControl Resolve(string path) => TryResolve(path, out var c, out _) ? c : throw new ArgumentException("unknown control " + path, nameof(path));

        internal static InputControl Resolve(string path, out ControlKey key) => TryResolve(path, out var c, out key) ? c : throw new ArgumentException("unknown control " + path, nameof(path));

        internal static ControlKey ResolveKey(string path) => TryResolve(path, out _, out var key) ? key : throw new ArgumentException("unknown control " + path, nameof(path));

        internal static string SavedPath(in ControlKey key) => (ControlKeyKind)key.Kind switch
        {
            ControlKeyKind.Key => "<Keyboard>/" + ControlNames.OfKey((Key)key.Code),
            ControlKeyKind.NativeKey => "<Keyboard>/native" + key.Code.ToString(CultureInfo.InvariantCulture),
            ControlKeyKind.EitherKey => key.Code switch { 0 => "<Keyboard>/shift", 1 => "<Keyboard>/ctrl", _ => "<Keyboard>/alt" },
            ControlKeyKind.MouseButton => key.Code < MouseButtons.Length ? "<Mouse>/" + MouseButtons[key.Code] : "",
            ControlKeyKind.MouseAxis => key.Code switch { 0 => "<Mouse>/delta/x", 1 => "<Mouse>/delta/y", 2 => "<Mouse>/scroll/x", _ => "<Mouse>/scroll/y" },
            ControlKeyKind.PadButton => key.Code < PadButtonNames.Length ? "<Gamepad>/" + PadButtonNames[key.Code] : "",
            ControlKeyKind.PadTrigger => key.Code == 0 ? "<Gamepad>/leftTrigger" : "<Gamepad>/rightTrigger",
            ControlKeyKind.PadStick => (key.Code == 0 ? "<Gamepad>/leftStick/" : "<Gamepad>/rightStick/") + (key.Part < Parts.Length ? Parts[key.Part] : "x"),
            ControlKeyKind.PenButton => key.Code switch { 0 => "<Pen>/tip", 1 => "<Pen>/eraser", 2 => "<Pen>/barrel", 4 => "<Pen>/upper", _ => "<Pen>/inRange" },
            ControlKeyKind.PenAxis => key.Code switch { 0 => "<Pen>/pressure", 1 => "<Pen>/delta/x", _ => "<Pen>/delta/y" },
            ControlKeyKind.PenTilt => "<Pen>/tilt/" + (key.Part < Parts.Length ? Parts[key.Part] : "x"),
            ControlKeyKind.JoyButton => key.Code == 0 ? "<Joystick>/trigger" : "<Joystick>/button" + key.Code.ToString(CultureInfo.InvariantCulture),
            ControlKeyKind.JoyAxis => key.Code == 0 ? "<Joystick>/z" : "<Joystick>/twist",
            ControlKeyKind.JoyStick => (key.Code == 0 ? "<Joystick>/stick/" : "<Joystick>/hat/") + (key.Part < Parts.Length ? Parts[key.Part] : "x"),
            ControlKeyKind.Touch => "<Touchscreen>/" + TouchName(key.Code) + "/" + (key.Part < TouchParts.Length ? TouchParts[key.Part] : "press"),
            ControlKeyKind.Pointer => "<Pointer>/" + (key.Part <= TouchPress ? TouchParts[key.Part] : "press"),
            _ => "",
        };

        private static float Dead(float v, float deadZone)
        {
            float dz = deadZone < 0 ? StickDeadZone : deadZone;
            float a = MathF.Abs(v);
            if (a <= dz) return 0;
            return MathF.Sign(v) * Math.Min(1f, (a - dz) / (1 - dz));
        }

        private static InputSample ReadButton(InputButton button)
        {
            if (button.IsPressed) return new(1, button.WasReleased ? 0 : 1, 1);
            return new(0, 0, button.WasPressed ? 1 : 0);
        }

        private static float StickPart(Vec2 stick, byte part) => part switch
        {
            0 => stick.x,
            1 => stick.y,
            2 => Math.Max(0, stick.y),
            3 => Math.Max(0, -stick.y),
            4 => Math.Max(0, -stick.x),
            _ => Math.Max(0, stick.x),
        };

        private static InputSample ReadContact(bool found, in Touch t, byte part)
        {
            if (!found) return default;
            bool down = t.Phase != TouchPhase.Ended && t.Phase != TouchPhase.Cancelled;
            return part switch
            {
                0 => new(t.Position.x),
                1 => new(t.Position.y),
                2 => new(t.Delta.x),
                3 => new(t.Delta.y),
                TouchPressure => new(down ? t.Pressure : 0),
                TouchTap => t.IsTap ? new(1, 0, 1) : default,
                _ => new(down ? 1 : 0),
            };
        }

        // A wildcard reads the hardest press or the lowest occupied slot's position.
        private static InputSample ReadTouch(int finger, byte part, InputActionMap map)
        {
            Touch t;
            if (finger == PrimaryTouch) return ReadContact(map.PrimaryTouch(out t), t, part);
            if (finger != AnyTouch) return ReadContact(Input.TryGetTouchInSlot((uint)finger, out t), t, part);
            float best = 0;
            for (uint slot = 0; slot < TouchSlots; ++slot)
            {
                if (!Input.TryGetTouchInSlot(slot, out t)) continue;
                var value = ReadContact(true, t, part);
                if (part < TouchPress) return value;
                best = Math.Max(best, value.Current);
            }
            return new(best);
        }

        // The pen while in range, else the primary touch, else the mouse with its left button.
        private static InputSample ReadPointer(byte part, InputActionMap map)
        {
            ref readonly var pen = ref map.PenState;
            if ((pen.flags & Abi.JAGE_PEN_IN_RANGE) != 0)
            {
                return part switch
                {
                    0 => new(pen.x),
                    1 => new(pen.y),
                    2 => new(pen.delta_x),
                    3 => new(pen.delta_y),
                    _ => InputSample.Button(Abi.JAGE_PEN_TIP | Abi.JAGE_PEN_ERASER, pen.flags, pen.released, pen.pressed),
                };
            }
            if (map.PrimaryTouch(out Touch t)) return ReadContact(true, t, part);
            ref readonly var mouse = ref map.MouseState;
            return part switch
            {
                0 => new(mouse.x),
                1 => new(mouse.y),
                2 => new(mouse.delta_x),
                3 => new(mouse.delta_y),
                _ => InputSample.Button(1, mouse.down, mouse.released, mouse.pressed),
            };
        }

        internal static InputSample Read(in InputControl c, float deadZone, InputActionMap map)
        {
            switch (c.Kind)
            {
                case ControlKind.Button:
                    if (c.Device == InputDevice.Keyboard && c.Button is not NativeKeyButton) return map.ReadKey(c.Button!);
                    if (c.Button is PenButtonState button)
                    {
                        ref readonly var pen = ref map.PenState;
                        return InputSample.Button(button.Bit, pen.flags, pen.released, pen.pressed);
                    }
                    return ReadButton(c.Button!);
                case ControlKind.Touch: return ReadTouch(c.Index, c.Part, map);
                case ControlKind.Pointer: return ReadPointer(c.Part, map);
                case ControlKind.JoyButton:
                {
                    ref readonly var stick = ref map.Stick;
                    return InputSample.Button(1u << c.Index, stick.down, stick.released, stick.pressed);
                }
                case ControlKind.JoyAxis: return new(Dead(c.Index == 0 ? map.Stick.z : map.Stick.twist, deadZone));
                case ControlKind.JoyStick:
                {
                    ref readonly var stick = ref map.Stick;
                    var axes = c.Index == 0 ? new Vec2(stick.stick_x, stick.stick_y) : new Vec2(stick.hat_x, stick.hat_y);
                    return new(Dead(StickPart(axes, c.Part), deadZone));
                }
                case ControlKind.DeltaX: return new(map.MouseState.delta_x);
                case ControlKind.DeltaY: return new(map.MouseState.delta_y);
                case ControlKind.ScrollX: return new(map.MouseState.scroll_x);
                case ControlKind.ScrollY: return new(map.MouseState.scroll_y);
                case ControlKind.PenPressure: return new(Trigger(map.PenState.pressure, deadZone));
                case ControlKind.PenDeltaX: return new(map.PenState.delta_x);
                case ControlKind.PenDeltaY: return new(map.PenState.delta_y);
                case ControlKind.PenTilt:
                {
                    ref readonly var pen = ref map.PenState;
                    float v = c.Part switch
                    {
                        0 => pen.tilt_x,
                        1 => pen.tilt_y,
                        2 => Math.Max(0f, -pen.tilt_y),
                        3 => Math.Max(0f, pen.tilt_y),
                        4 => Math.Max(0f, -pen.tilt_x),
                        _ => Math.Max(0f, pen.tilt_x),
                    };
                    return new(PenTiltDead(v, deadZone));
                }
                case ControlKind.PadButton:
                {
                    ref readonly var pad = ref map.Pad;
                    return InputSample.Button(1u << c.Index, pad.down, pad.released, pad.pressed);
                }
                case ControlKind.TriggerButton: return new((c.Index == 0 ? map.Pad.left_trigger : map.Pad.right_trigger) >= 0.5f ? 1 : 0);
                case ControlKind.LeftTrigger: return new(Trigger(map.Pad.left_trigger, deadZone));
                case ControlKind.RightTrigger: return new(Trigger(map.Pad.right_trigger, deadZone));
                case ControlKind.Stick:
                {
                    ref readonly var pad = ref map.Pad;
                    var axes = c.Index == 0 ? new Vec2(pad.left_x, pad.left_y) : new Vec2(pad.right_x, pad.right_y);
                    return new(Dead(StickPart(axes, c.Part), deadZone));
                }
                default: return default;
            }
        }

        // a trigger's travel; below a dead zone the binding names, 0
        private static float Trigger(float v, float deadZone) => deadZone > 0 && v < deadZone ? 0 : Math.Max(0, v);

        // pen tilt in [-1, 1] (or [0, 1] for directional parts): no default dead zone unless explicitly configured
        private static float PenTiltDead(float v, float deadZone)
        {
            if (deadZone <= 0f) return Math.Clamp(v, -1f, 1f);
            float a = MathF.Abs(v);
            if (a <= deadZone) return 0f;
            return MathF.Sign(v) * Math.Min(1f, (a - deadZone) / (1f - deadZone));
        }

        public static string Display(string path) => Display(path, InputDeviceClass.None);

        public static string Display(string path, InputDeviceClass cls)
        {
            var (device, control) = Split(path);
            switch (device)
            {
                case "Keyboard": return Keyboard.Current.Control(control)?.DisplayName ?? control;
                case "Mouse":
                {
                    if (TryResolve(path, out _, out var key))
                    {
                        ushort gid = GlyphMap.IdOf(key);
                        if (gid != 0)
                        {
                            string t = new InputGlyph(gid, InputDeviceClass.KeyboardMouse).Text;
                            if (t.Length > 0) return t;
                        }
                    }
                    return "Mouse " + control;
                }
                case "Gamepad":
                {
                    InputDeviceClass padClass = cls;
                    if (padClass == InputDeviceClass.None)
                    {
                        InputDeviceClass activeCls = InputDevices.ActiveClass;
                        if (InputDevices.KindOf(activeCls) == InputDevice.Gamepad) padClass = activeCls;
                        else if (InputDevices.ActiveGamepad is { } activePad && InputDevices.KindOf(activePad.DeviceClass) == InputDevice.Gamepad) padClass = activePad.DeviceClass;
                        else padClass = InputDeviceClass.GamepadGeneric;
                    }
                    if (TryResolve(path, out _, out var key))
                    {
                        ushort gid = GlyphMap.IdOf(key);
                        if (gid != 0)
                        {
                            string t = new InputGlyph(gid, padClass).Text;
                            if (t.Length > 0) return t;
                        }
                    }
                    if (control == "leftTrigger") return "LT";
                    if (control == "rightTrigger") return "RT";
                    if (control.StartsWith("leftStick/", StringComparison.Ordinal)) return "LS " + control.Substring(10);
                    if (control.StartsWith("rightStick/", StringComparison.Ordinal)) return "RS " + control.Substring(11);
                    return Gamepad.At(0)?.Control(control)?.DisplayName ?? control;
                }
                case "Pen":
                {
                    if (control.StartsWith("tilt/", StringComparison.Ordinal)) return "Pen Tilt " + control.Substring(5);
                    return control switch
                    {
                        "tip" => "Pen Tip",
                        "eraser" => "Pen Eraser",
                        "barrel" => "Pen Barrel",
                        "upper" => "Pen Upper",
                        "inRange" => "Pen In Range",
                        "pressure" => "Pen Pressure",
                        "delta/x" => "Pen Delta X",
                        "delta/y" => "Pen Delta Y",
                        _ => "Pen " + control,
                    };
                }
                case "Joystick":
                    if (TryResolve(path, out _, out var joyKey) && joyKey.Kind == (byte)ControlKeyKind.JoyButton)
                        return joyKey.Code == 0 ? "Trigger" : "Button " + joyKey.Code.ToString(CultureInfo.InvariantCulture);
                    return "Joystick " + control;
                case "Touchscreen": return "Touch " + control;
                case "Pointer": return "Pointer " + control;
                default: return path;
            }
        }
    }
}
