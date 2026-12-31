// source: own, manual 04 "Local input users"
using System;
using System.Collections.Generic;
using Jage.Native;

namespace Jage.Input
{
    public enum JoinRejectReason : byte
    {
        None = 0,
        AlreadyPaired = 1,
        MaxUsersReached = 2,
        NoMatchingScheme = 3,
        DeviceDisconnected = 4,
        InvalidDevice = 5,
    }

    public enum InputUserEventKind : byte
    {
        Joined = 0,
        Left = 1,
        DeviceLost = 2,
        DeviceRegained = 3,
        JoinRejected = 4,
        SchemeChanged = 5,
    }

    /// <summary>Device requirement and join triggers for one local control scheme (manual 04, 22).</summary>
    public sealed class ControlScheme
    {
        private readonly GamepadButton[] _joinGamepadButtons;
        private readonly Key[] _joinKeys;
        private readonly MouseButton[] _joinMouseButtons;

        public ControlScheme(
            string name,
            InputDeviceMask devices,
            GamepadButton[]? joinGamepadButtons = null,
            Key[]? joinKeys = null,
            MouseButton[]? joinMouseButtons = null,
            bool joinAnyButton = false)
        {
            if (string.IsNullOrEmpty(name)) throw new ArgumentException("scheme name cannot be empty", nameof(name));
            if (devices == InputDeviceMask.None) throw new ArgumentException("scheme must require at least one device", nameof(devices));
            Name = name;
            Devices = devices;
            _joinGamepadButtons = joinGamepadButtons != null ? (GamepadButton[])joinGamepadButtons.Clone() : Array.Empty<GamepadButton>();
            _joinKeys = joinKeys != null ? (Key[])joinKeys.Clone() : Array.Empty<Key>();
            _joinMouseButtons = joinMouseButtons != null ? (MouseButton[])joinMouseButtons.Clone() : Array.Empty<MouseButton>();
            JoinAnyButton = joinAnyButton;
        }

        public string Name { get; }
        public InputDeviceMask Devices { get; }
        public IReadOnlyList<GamepadButton> JoinGamepadButtons => _joinGamepadButtons;
        public IReadOnlyList<Key> JoinKeys => _joinKeys;
        public IReadOnlyList<MouseButton> JoinMouseButtons => _joinMouseButtons;
        public bool JoinAnyButton { get; }

        public static ControlScheme Gamepad { get; } = new(
            "Gamepad",
            InputDeviceMask.Gamepad,
            joinGamepadButtons: new[] { GamepadButton.South, GamepadButton.Start });

        public static ControlScheme KeyboardMouse { get; } = new(
            "KeyboardMouse",
            InputDeviceMask.KeyboardMouse,
            joinKeys: new[] { Key.Enter, Key.Space },
            joinMouseButtons: new[] { MouseButton.Left });

        internal bool GamepadJoinPressed(Gamepad pad)
        {
            if (!pad.IsConnected) return false;
            if (JoinAnyButton)
            {
                var controls = pad.AllControls;
                for (int i = 0; i < controls.Count; ++i)
                    if (controls[i].WasPressed) return true;
                return false;
            }
            for (int i = 0; i < _joinGamepadButtons.Length; ++i)
                if (pad[_joinGamepadButtons[i]].WasPressed) return true;
            return false;
        }

        internal bool KeyboardMouseJoinPressed()
        {
            var kb = Keyboard.Current;
            var mouse = Mouse.Current;
            if (JoinAnyButton)
            {
                foreach (var k in kb.AllKeys)
                    if (k.WasPressed) return true;
                if (mouse.Left.WasPressed || mouse.Right.WasPressed || mouse.Middle.WasPressed || mouse.Back.WasPressed || mouse.Forward.WasPressed)
                    return true;
                return false;
            }
            for (int i = 0; i < _joinKeys.Length; ++i)
                if (kb[_joinKeys[i]].WasPressed) return true;
            for (int i = 0; i < _joinMouseButtons.Length; ++i)
                if (MouseButtonPressed(mouse, _joinMouseButtons[i])) return true;
            return false;
        }

        private static bool MouseButtonPressed(Mouse mouse, MouseButton button) => button switch
        {
            MouseButton.Left => mouse.Left.WasPressed,
            MouseButton.Right => mouse.Right.WasPressed,
            MouseButton.Middle => mouse.Middle.WasPressed,
            MouseButton.Back => mouse.Back.WasPressed,
            MouseButton.Forward => mouse.Forward.WasPressed,
            _ => false,
        };
    }

    public readonly struct InputUserEvent
    {
        public InputUserEvent(
            InputUserEventKind kind,
            InputUser? user,
            uint userId,
            int playerIndex,
            InputDeviceMask devices,
            int gamepadSlot,
            JoinRejectReason rejectReason = JoinRejectReason.None)
        {
            Kind = kind;
            User = user;
            UserId = userId;
            PlayerIndex = playerIndex;
            Devices = devices;
            GamepadSlot = gamepadSlot;
            RejectReason = rejectReason;
        }

        public InputUserEventKind Kind { get; }
        public InputUser? User { get; }
        public uint UserId { get; }
        public int PlayerIndex { get; }
        public InputDeviceMask Devices { get; }
        public int GamepadSlot { get; }
        public JoinRejectReason RejectReason { get; }
    }

    /// <summary>One local player with paired device(s), a control scheme, recovery events and an independent action map.</summary>
    public sealed class InputUser
    {
        private readonly InputUserManager _manager;

        internal InputUser(
            InputUserManager manager,
            uint id,
            int playerIndex,
            ControlScheme scheme,
            InputDeviceMask pairedDevices,
            int gamepadSlot,
            InputDeviceClass deviceClass,
            InputActionMap actionMap)
        {
            _manager = manager;
            Id = id;
            PlayerIndex = playerIndex;
            Scheme = scheme;
            PairedDevices = pairedDevices;
            GamepadSlot = gamepadSlot;
            DeviceClass = deviceClass;
            ActionMap = actionMap;
            IsActive = true;
        }

        public uint Id { get; }
        public int PlayerIndex { get; }
        public bool IsActive { get; internal set; }
        public bool IsDeviceLost { get; internal set; }
        public ControlScheme Scheme { get; internal set; }
        public InputDeviceMask PairedDevices { get; internal set; }
        /// <summary>Paired gamepad slot (0 to 7), or -1 when paired to KeyboardMouse or while device is lost.</summary>
        public int GamepadSlot { get; internal set; }
        public Gamepad? Gamepad => IsActive && !IsDeviceLost && GamepadSlot >= 0 ? Gamepad.At((uint)GamepadSlot) : null;
        public InputDeviceClass DeviceClass { get; internal set; }
        public InputActionMap ActionMap { get; }

        internal int GamepadVendor;
        internal int GamepadProduct;
        internal int LostGamepadSlot = -1;
        internal int LostVendor;
        internal int LostProduct;
        internal InputDeviceClass LostClass;
        internal ulong LostOrder;

        [CalledPerEvent] public event Action<InputUser>? DeviceLost;
        [CalledPerEvent] public event Action<InputUser>? DeviceRegained;
        [CalledPerEvent] public event Action<InputUser>? Left;
        [CalledPerEvent] public event Action<InputUser, ControlScheme>? SchemeChanged;

        public void Leave() => _manager.Leave(this);

        public InputGlyph Glyph(string actionName) => ActionMap[actionName].Glyph(DeviceClass);
        public string DisplayString(string actionName) => ActionMap[actionName].DisplayString(DeviceClass);

        internal void RaiseDeviceLost(Unit? owner) => Invoke(DeviceLost, this, owner, "DeviceLost");
        internal void RaiseDeviceRegained(Unit? owner) => Invoke(DeviceRegained, this, owner, "DeviceRegained");
        internal void RaiseLeft(Unit? owner) => Invoke(Left, this, owner, "Left");

        internal void RaiseSchemeChanged(ControlScheme scheme, Unit? owner)
        {
            var handlers = SchemeChanged;
            if (handlers == null) return;
            using var scope = new RunsAs(owner);
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<InputUser, ControlScheme>)d)(this, scheme); }
                catch (Exception e) { Fault.Report("managed", "an InputUser.SchemeChanged handler threw", e); }
            }
        }

        internal void ClearHandlers()
        {
            DeviceLost = null;
            DeviceRegained = null;
            Left = null;
            SchemeChanged = null;
        }

        private static void Invoke(Action<InputUser>? handlers, InputUser user, Unit? owner, string name)
        {
            if (handlers == null) return;
            using var scope = new RunsAs(owner);
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<InputUser>)d)(user); }
                catch (Exception e) { Fault.Report("managed", $"an InputUser.{name} handler threw", e); }
            }
        }
    }

    /// <summary>Manages local input users: join on button, unique device pairing, lost/regained recovery and per-user action maps.</summary>
    public sealed class InputUserManager : IDisposable
    {
        public const int MaxSupportedUsers = 8;

        private static readonly List<InputUserManager> LiveManagers = new();
        private static readonly Action FrameStartHook = OnFrameStarted;

        private readonly Unit? _owner;
        private readonly List<ControlScheme> _schemes = new();
        private readonly InputUser?[] _slots = new InputUser?[MaxSupportedUsers];
        private readonly List<InputUser> _users = new();
        private readonly List<InputUserEvent> _events = new();
        private readonly bool[] _padConnected = new bool[8];
        private readonly bool[] _regainedScratch = new bool[8];
        private InputActionMap? _templateMap;
        private int _maxUsers;
        private uint _nextUserId = 1;
        private ulong _nextLostOrder = 1;
        private long _lastPollKey = -1;
        private bool _disposed;

        public InputUserManager(InputActionMap? templateMap = null, int maxUsers = MaxSupportedUsers, bool joiningEnabled = true)
        {
            if (maxUsers < 1 || maxUsers > MaxSupportedUsers)
                throw new ArgumentOutOfRangeException(nameof(maxUsers), "maxUsers must be 1 to 8");
            _owner = Unit.Creating;
            _templateMap = templateMap?.Clone(register: false);
            _maxUsers = maxUsers;
            JoiningEnabled = joiningEnabled;
            _schemes.Add(ControlScheme.Gamepad);
            _schemes.Add(ControlScheme.KeyboardMouse);
            SyncConnectedDevices();
            lock (LiveManagers)
            {
                if (LiveManagers.Count == 0) Services.FrameStarted += FrameStartHook;
                LiveManagers.Add(this);
            }
        }

        public bool JoiningEnabled { get; set; }
        public int MaxUsers
        {
            get => _maxUsers;
            set
            {
                if (value < 1 || value > MaxSupportedUsers)
                    throw new ArgumentOutOfRangeException(nameof(value), "maxUsers must be 1 to 8");
                _maxUsers = value;
            }
        }

        public IReadOnlyList<ControlScheme> Schemes => _schemes;
        public IReadOnlyList<InputUser> Users => _users;
        public IReadOnlyList<InputUserEvent> LastEvents => _events;

        [CalledPerEvent] public event Action<InputUser>? UserJoined;
        [CalledPerEvent] public event Action<InputUser>? UserLeft;
        [CalledPerEvent] public event Action<InputUser>? DeviceLost;
        [CalledPerEvent] public event Action<InputUser>? DeviceRegained;
        [CalledPerEvent] public event Action<InputUserEvent>? JoinRejected;

        public void SetTemplateMap(InputActionMap? templateMap)
        {
            _templateMap?.Dispose();
            _templateMap = templateMap?.Clone(register: false);
        }

        public void ClearSchemes() => _schemes.Clear();

        public void AddScheme(ControlScheme scheme)
        {
            if (scheme == null) throw new ArgumentNullException(nameof(scheme));
            _schemes.Add(scheme);
        }

        public void SyncConnectedDevices()
        {
            for (uint i = 0; i < 8; ++i) _padConnected[i] = Gamepad.At(i)?.IsConnected == true;
        }

        public InputUser? FindById(uint userId)
        {
            if (userId == 0) return null;
            for (int i = 0; i < _users.Count; ++i)
                if (_users[i].Id == userId) return _users[i];
            return null;
        }

        public InputUser? AtIndex(int playerIndex) =>
            playerIndex >= 0 && playerIndex < MaxSupportedUsers ? _slots[playerIndex] : null;

        public InputUser? UserForGamepad(uint slot)
        {
            if (slot >= 8) return null;
            for (int i = 0; i < _users.Count; ++i)
            {
                InputUser u = _users[i];
                if (u.IsActive && !u.IsDeviceLost && u.GamepadSlot == (int)slot) return u;
            }
            return null;
        }

        public InputUser? UserForKeyboardMouse()
        {
            for (int i = 0; i < _users.Count; ++i)
            {
                InputUser u = _users[i];
                if (u.IsActive && !u.IsDeviceLost && (u.PairedDevices & InputDeviceMask.KeyboardMouse) != 0) return u;
            }
            return null;
        }

        public InputUser? JoinGamepad(Gamepad pad, out JoinRejectReason reason)
        {
            if (pad == null)
            {
                reason = JoinRejectReason.InvalidDevice;
                EmitReject(null, 0, 0, InputDeviceMask.Gamepad, -1, reason);
                return null;
            }
            return JoinGamepad(pad.Slot, out reason);
        }

        public InputUser? JoinGamepad(uint slot, out JoinRejectReason reason)
        {
            if (slot >= 8)
            {
                reason = JoinRejectReason.InvalidDevice;
                EmitReject(null, 0, 0, InputDeviceMask.Gamepad, (int)slot, reason);
                return null;
            }
            Gamepad? pad = Gamepad.At(slot);
            if (pad == null || !pad.IsConnected)
            {
                reason = JoinRejectReason.DeviceDisconnected;
                EmitReject(null, 0, 0, InputDeviceMask.Gamepad, (int)slot, reason);
                return null;
            }
            InputUser? owner = UserForGamepad(slot);
            if (owner != null)
            {
                reason = JoinRejectReason.AlreadyPaired;
                EmitReject(owner, owner.Id, owner.PlayerIndex, InputDeviceMask.Gamepad, (int)slot, reason);
                return null;
            }
            ControlScheme? scheme = FindSchemeFor(InputDeviceMask.Gamepad);
            if (scheme == null)
            {
                reason = JoinRejectReason.NoMatchingScheme;
                EmitReject(null, 0, 0, InputDeviceMask.Gamepad, (int)slot, reason);
                return null;
            }
            int idx = FindFreePlayerIndex();
            if (idx < 0)
            {
                reason = JoinRejectReason.MaxUsersReached;
                EmitReject(null, 0, 0, InputDeviceMask.Gamepad, (int)slot, reason);
                return null;
            }
            reason = JoinRejectReason.None;
            InputDeviceClass cls = pad.DeviceClass != InputDeviceClass.None ? pad.DeviceClass : InputDeviceClass.GamepadGeneric;
            return CommitJoin(idx, scheme, InputDeviceMask.Gamepad, (int)slot, cls, pad.VendorId, pad.ProductId);
        }

        public InputUser? JoinKeyboardMouse(out JoinRejectReason reason)
        {
            InputUser? owner = UserForKeyboardMouse();
            if (owner != null)
            {
                reason = JoinRejectReason.AlreadyPaired;
                EmitReject(owner, owner.Id, owner.PlayerIndex, InputDeviceMask.KeyboardMouse, -1, reason);
                return null;
            }
            ControlScheme? scheme = FindSchemeFor(InputDeviceMask.KeyboardMouse);
            if (scheme == null)
            {
                reason = JoinRejectReason.NoMatchingScheme;
                EmitReject(null, 0, 0, InputDeviceMask.KeyboardMouse, -1, reason);
                return null;
            }
            int idx = FindFreePlayerIndex();
            if (idx < 0)
            {
                reason = JoinRejectReason.MaxUsersReached;
                EmitReject(null, 0, 0, InputDeviceMask.KeyboardMouse, -1, reason);
                return null;
            }
            reason = JoinRejectReason.None;
            return CommitJoin(idx, scheme, InputDeviceMask.KeyboardMouse, -1, InputDeviceClass.KeyboardMouse);
        }

        public bool Leave(InputUser user)
        {
            if (user == null || !user.IsActive) return false;
            if (user.PlayerIndex < 0 || user.PlayerIndex >= MaxSupportedUsers || !ReferenceEquals(_slots[user.PlayerIndex], user))
                return false;
            _slots[user.PlayerIndex] = null;
            _users.Remove(user);
            int slot = user.GamepadSlot;
            InputDeviceMask devs = user.PairedDevices;
            user.IsActive = false;
            user.IsDeviceLost = false;
            user.GamepadSlot = -1;
            user.ActionMap.AllowedDevices = InputDeviceMask.None;
            user.ActionMap.GamepadSlot = InputActionMap.NoGamepadSlot;
            user.ActionMap.Dispose();
            var ev = new InputUserEvent(InputUserEventKind.Left, user, user.Id, user.PlayerIndex, devs, slot);
            _events.Add(ev);
            user.RaiseLeft(_owner);
            Raise(UserLeft, user, "UserLeft");
            user.ClearHandlers();
            return true;
        }

        public bool SwitchScheme(InputUser user, string schemeName, out JoinRejectReason reason, int gamepadSlot = -1)
        {
            if (user == null || !user.IsActive)
            {
                reason = JoinRejectReason.InvalidDevice;
                return false;
            }
            ControlScheme? scheme = FindSchemeByName(schemeName);
            if (scheme == null)
            {
                reason = JoinRejectReason.NoMatchingScheme;
                return false;
            }
            bool wantsPad = (scheme.Devices & InputDeviceMask.Gamepad) != 0;
            bool wantsKm = (scheme.Devices & InputDeviceMask.KeyboardMouse) != 0;
            Gamepad? pad = null;
            if (wantsPad)
            {
                if (gamepadSlot < 0 || gamepadSlot >= 8)
                {
                    reason = JoinRejectReason.InvalidDevice;
                    return false;
                }
                pad = Gamepad.At((uint)gamepadSlot);
                if (pad == null || !pad.IsConnected)
                {
                    reason = JoinRejectReason.DeviceDisconnected;
                    return false;
                }
                InputUser? owner = UserForGamepad((uint)gamepadSlot);
                if (owner != null && !ReferenceEquals(owner, user))
                {
                    reason = JoinRejectReason.AlreadyPaired;
                    return false;
                }
            }
            if (wantsKm)
            {
                InputUser? owner = UserForKeyboardMouse();
                if (owner != null && !ReferenceEquals(owner, user))
                {
                    reason = JoinRejectReason.AlreadyPaired;
                    return false;
                }
            }
            if (wantsPad && pad != null)
            {
                user.GamepadSlot = gamepadSlot;
                user.GamepadVendor = pad.VendorId;
                user.GamepadProduct = pad.ProductId;
                user.DeviceClass = pad.DeviceClass != InputDeviceClass.None ? pad.DeviceClass : InputDeviceClass.GamepadGeneric;
                user.ActionMap.GamepadSlot = gamepadSlot;
            }
            else
            {
                user.GamepadSlot = -1;
                user.GamepadVendor = 0;
                user.GamepadProduct = 0;
                user.DeviceClass = InputDeviceClass.KeyboardMouse;
                user.ActionMap.GamepadSlot = InputActionMap.NoGamepadSlot;
            }
            user.Scheme = scheme;
            user.PairedDevices = scheme.Devices;
            user.IsDeviceLost = false;
            user.LostGamepadSlot = -1;
            user.ActionMap.AllowedDevices = scheme.Devices;
            user.ActionMap.ResetActions(latchHeld: true);
            _events.Add(new InputUserEvent(InputUserEventKind.SchemeChanged, user, user.Id, user.PlayerIndex, user.PairedDevices, user.GamepadSlot));
            user.RaiseSchemeChanged(scheme, _owner);
            reason = JoinRejectReason.None;
            return true;
        }

        public void Update(bool force = false)
        {
            if (_disposed) return;
            long pollKey = ((long)InputClock.Frame << 32) | (uint)InputClock.Polls;
            if (!force && pollKey == _lastPollKey) return;
            _lastPollKey = pollKey;

            _events.Clear();
            Array.Clear(_regainedScratch, 0, _regainedScratch.Length);

            // 1. Detect gamepad disconnects first (DeviceLost).
            for (uint slot = 0; slot < 8; ++slot)
            {
                bool nowConnected = Gamepad.At(slot)?.IsConnected == true;
                if ((_padConnected[slot] && !nowConnected) || (!nowConnected && UserForGamepad(slot) != null))
                    HandleGamepadDisconnected(slot);
            }

            // 2. Detect gamepad reconnects next (DeviceRegained).
            for (uint slot = 0; slot < 8; ++slot)
            {
                bool nowConnected = Gamepad.At(slot)?.IsConnected == true;
                if (nowConnected && !_padConnected[slot])
                    _regainedScratch[slot] = HandleGamepadConnected(slot);
            }

            // 3. Process join-on-button for unpaired devices (and reject paired devices while joining is enabled).
            if (JoiningEnabled)
            {
                ControlScheme? padScheme = FindSchemeFor(InputDeviceMask.Gamepad);
                if (padScheme != null)
                {
                    for (uint slot = 0; slot < 8; ++slot)
                    {
                        if (_regainedScratch[slot]) continue;
                        Gamepad? pad = Gamepad.At(slot);
                        if (pad == null || !padScheme.GamepadJoinPressed(pad)) continue;
                        JoinGamepad(slot, out _);
                    }
                }
                ControlScheme? kmScheme = FindSchemeFor(InputDeviceMask.KeyboardMouse);
                if (kmScheme != null && kmScheme.KeyboardMouseJoinPressed())
                    JoinKeyboardMouse(out _);
            }
        }

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            lock (LiveManagers)
            {
                LiveManagers.Remove(this);
                if (LiveManagers.Count == 0) Services.FrameStarted -= FrameStartHook;
            }
            for (int i = _users.Count - 1; i >= 0; --i)
            {
                InputUser u = _users[i];
                u.IsActive = false;
                u.ActionMap.Dispose();
                u.ClearHandlers();
            }
            _users.Clear();
            Array.Clear(_slots, 0, _slots.Length);
            _events.Clear();
            _templateMap?.Dispose();
            _templateMap = null;
            UserJoined = null;
            UserLeft = null;
            DeviceLost = null;
            DeviceRegained = null;
            JoinRejected = null;
        }

        internal static void NotifyPolled()
        {
            InputUserManager[] snapshot;
            lock (LiveManagers)
            {
                if (LiveManagers.Count == 0) return;
                snapshot = LiveManagers.ToArray();
            }
            for (int i = 0; i < snapshot.Length; ++i) snapshot[i].Update();
        }

        private static void OnFrameStarted() => NotifyPolled();

        internal static void Release(Unit unit)
        {
            List<InputUserManager>? toDispose = null;
            lock (LiveManagers)
            {
                for (int i = LiveManagers.Count - 1; i >= 0; --i)
                {
                    if (!unit.Owns(LiveManagers[i]._owner)) continue;
                    toDispose ??= new List<InputUserManager>();
                    toDispose.Add(LiveManagers[i]);
                }
            }
            if (toDispose != null)
                for (int i = 0; i < toDispose.Count; ++i) toDispose[i].Dispose();
        }

        internal static void ReleaseAll()
        {
            InputUserManager[] snapshot;
            lock (LiveManagers)
            {
                if (LiveManagers.Count == 0) return;
                snapshot = LiveManagers.ToArray();
            }
            for (int i = 0; i < snapshot.Length; ++i) snapshot[i].Dispose();
        }

        private ControlScheme? FindSchemeFor(InputDeviceMask devices)
        {
            for (int i = 0; i < _schemes.Count; ++i)
                if (_schemes[i].Devices == devices) return _schemes[i];
            return null;
        }

        private ControlScheme? FindSchemeByName(string name)
        {
            for (int i = 0; i < _schemes.Count; ++i)
                if (string.Equals(_schemes[i].Name, name, StringComparison.Ordinal)) return _schemes[i];
            return null;
        }

        private int FindFreePlayerIndex()
        {
            for (int i = 0; i < _maxUsers; ++i)
                if (_slots[i] == null) return i;
            return -1;
        }

        private InputUser CommitJoin(int playerIndex, ControlScheme scheme, InputDeviceMask devices, int gamepadSlot, InputDeviceClass cls, int vendor = 0, int product = 0)
        {
            InputActionMap map = _templateMap != null ? _templateMap.Clone(register: false) : new InputActionMap("", register: false);
            map.AllowedDevices = devices;
            map.GamepadSlot = gamepadSlot >= 0 ? gamepadSlot : InputActionMap.NoGamepadSlot;
            map.Enable();

            var user = new InputUser(this, _nextUserId++, playerIndex, scheme, devices, gamepadSlot, cls, map)
            {
                GamepadVendor = vendor,
                GamepadProduct = product,
            };
            _slots[playerIndex] = user;
            _users.Add(user);
            _events.Add(new InputUserEvent(InputUserEventKind.Joined, user, user.Id, user.PlayerIndex, devices, gamepadSlot));
            Raise(UserJoined, user, "UserJoined");
            return user;
        }

        private void EmitReject(InputUser? user, uint userId, int playerIndex, InputDeviceMask devices, int gamepadSlot, JoinRejectReason reason)
        {
            var ev = new InputUserEvent(InputUserEventKind.JoinRejected, user, userId, playerIndex, devices, gamepadSlot, reason);
            _events.Add(ev);
            var handlers = JoinRejected;
            if (handlers == null) return;
            using var scope = new RunsAs(_owner);
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<InputUserEvent>)d)(ev); }
                catch (Exception e) { Fault.Report("managed", "an InputUserManager.JoinRejected handler threw", e); }
            }
        }

        private void HandleGamepadDisconnected(uint slot)
        {
            _padConnected[slot] = false;
            InputUser? u = UserForGamepad(slot);
            if (u == null || u.IsDeviceLost) return;
            Gamepad? pad = Gamepad.At(slot);
            bool hadIds = u.GamepadVendor != 0 || u.GamepadProduct != 0;
            u.IsDeviceLost = true;
            u.LostGamepadSlot = (int)slot;
            u.LostVendor = hadIds ? u.GamepadVendor : (pad?.VendorId ?? 0);
            u.LostProduct = hadIds ? u.GamepadProduct : (pad?.ProductId ?? 0);
            u.GamepadVendor = 0;
            u.GamepadProduct = 0;
            u.LostClass = u.DeviceClass;
            u.LostOrder = _nextLostOrder++;
            u.GamepadSlot = -1;
            u.ActionMap.AllowedDevices = InputDeviceMask.None;
            u.ActionMap.GamepadSlot = InputActionMap.NoGamepadSlot;
            u.ActionMap.ResetActions(latchHeld: false);
            _events.Add(new InputUserEvent(InputUserEventKind.DeviceLost, u, u.Id, u.PlayerIndex, InputDeviceMask.Gamepad, (int)slot));
            u.RaiseDeviceLost(_owner);
            Raise(DeviceLost, u, "DeviceLost");
        }

        private bool HandleGamepadConnected(uint slot)
        {
            _padConnected[slot] = true;
            if (UserForGamepad(slot) != null) return false;
            Gamepad? pad = Gamepad.At(slot);
            if (pad == null) return false;
            InputUser? best = FindRegainCandidate((int)slot, pad.VendorId, pad.ProductId, pad.DeviceClass);
            if (best == null) return false;
            best.IsDeviceLost = false;
            best.GamepadSlot = (int)slot;
            best.GamepadVendor = pad.VendorId;
            best.GamepadProduct = pad.ProductId;
            best.LostGamepadSlot = -1;
            best.DeviceClass = pad.DeviceClass != InputDeviceClass.None ? pad.DeviceClass : InputDeviceClass.GamepadGeneric;
            best.ActionMap.GamepadSlot = (int)slot;
            best.ActionMap.AllowedDevices = best.PairedDevices;
            best.ActionMap.ResetActions(latchHeld: true);
            _events.Add(new InputUserEvent(InputUserEventKind.DeviceRegained, best, best.Id, best.PlayerIndex, InputDeviceMask.Gamepad, (int)slot));
            best.RaiseDeviceRegained(_owner);
            Raise(DeviceRegained, best, "DeviceRegained");
            return true;
        }

        private InputUser? FindRegainCandidate(int slot, int vendor, int product, InputDeviceClass cls)
        {
            InputUser? best = null;
            int bestTier = 0;
            ulong bestOrder = ulong.MaxValue;
            bool hasIds = vendor != 0 || product != 0;
            for (int i = 0; i < _users.Count; ++i)
            {
                InputUser u = _users[i];
                if (!u.IsActive || !u.IsDeviceLost || (u.PairedDevices & InputDeviceMask.Gamepad) == 0) continue;
                int tier = 1;
                if (u.LostGamepadSlot == slot) tier = 2;
                if (hasIds && u.LostVendor == vendor && u.LostProduct == product && u.LostClass == cls)
                    tier = u.LostGamepadSlot == slot ? 4 : 3;
                if (tier > bestTier || (tier == bestTier && u.LostOrder < bestOrder))
                {
                    bestTier = tier;
                    bestOrder = u.LostOrder;
                    best = u;
                }
            }
            return best;
        }

        private void Raise(Action<InputUser>? handlers, InputUser user, string name)
        {
            if (handlers == null) return;
            using var scope = new RunsAs(_owner);
            foreach (Delegate d in handlers.GetInvocationList())
            {
                try { ((Action<InputUser>)d)(user); }
                catch (Exception e) { Fault.Report("managed", $"an InputUserManager.{name} handler threw", e); }
            }
        }
    }
}
