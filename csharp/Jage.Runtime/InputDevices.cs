// source: own, manual 22 "Input device classes"
using System;
using System.Runtime.Loader;
using Jage.Native;

namespace Jage.Input
{
    /// <summary>What a player holds, by the labels printed on it: platform::DeviceClass, value for value (manual 04, "Device classes").</summary>
    public enum InputDeviceClass : byte
    {
        None = 0,
        KeyboardMouse = 1,
        Touch = 2,
        GamepadGeneric = 3,
        GamepadLetters = 4,
        GamepadShapes = 5,
        GamepadLettersMirrored = 6,
        Handheld = 7,
        PlatformOwn = 8,
    }

    /// <summary>Active prompt device class and hardware class queries (manual 04, "Device classes"; manual 22).</summary>
    public static unsafe class InputDevices
    {
        private static Action<InputDeviceClass, InputDeviceClass>? _activeClassChanged;
        private static Action? _keyboardLayoutChanged;
        private static InputDeviceClass _lastActive;
        private static bool _hasLastActive;
        private static int _lastLayoutVersion;
        private static bool _hasLayoutVersion;

        private static bool HasInputService => Services.Available(Abi.JAGE_SERVICE_INPUT);

        public static InputDeviceClass ActiveClass =>
            HasInputService ? (InputDeviceClass)Engine.Api->input_device_state(Abi.JAGE_DEVICE_ACTIVE_CLASS) : InputDeviceClass.None;

        public static InputDeviceClass DetectedClass =>
            HasInputService ? (InputDeviceClass)Engine.Api->input_device_state(Abi.JAGE_DEVICE_DETECTED_CLASS) : InputDeviceClass.None;

        public static InputDeviceClass PinnedClass
        {
            get => HasInputService ? (InputDeviceClass)Engine.Api->input_device_state(Abi.JAGE_DEVICE_PINNED_CLASS) : InputDeviceClass.None;
            set
            {
                if (HasInputService) Engine.Api->input_pin_class((uint)value);
            }
        }

        public static Gamepad? ActiveGamepad
        {
            get
            {
                if (!HasInputService) return null;
                uint slot = (uint)Engine.Api->input_device_state(Abi.JAGE_DEVICE_ACTIVE_GAMEPAD);
                return Gamepad.At(slot);
            }
        }

        /// <summary>Raised at the start of the frame of the change (after Application.Resumed, before rebind handlers and simulation).</summary>
        [CalledPerEvent] public static event Action<InputDeviceClass, InputDeviceClass>? ActiveClassChanged
        {
            add
            {
                if (_activeClassChanged == null)
                {
                    InputDeviceClass cur = ActiveClass;
                    if (cur != InputDeviceClass.None)
                    {
                        _lastActive = cur;
                        _hasLastActive = true;
                    }
                    else
                    {
                        _hasLastActive = false;
                        _lastActive = InputDeviceClass.None;
                    }
                }
                _activeClassChanged += value;
            }
            remove
            {
                _activeClassChanged -= value;
                if (_activeClassChanged == null)
                {
                    _hasLastActive = false;
                    _lastActive = InputDeviceClass.None;
                }
            }
        }

        /// <summary>Raised at frame start when the host keyboard layout changed.</summary>
        [CalledPerEvent] public static event Action? KeyboardLayoutChanged
        {
            add
            {
                if (_keyboardLayoutChanged == null && HasInputService)
                {
                    _lastLayoutVersion = Keyboard.Current.LayoutVersion;
                    _hasLayoutVersion = true;
                }
                _keyboardLayoutChanged += value;
            }
            remove
            {
                _keyboardLayoutChanged -= value;
                if (_keyboardLayoutChanged == null) _hasLayoutVersion = false;
            }
        }

        public static string ClassName(InputDeviceClass cls) => cls switch
        {
            InputDeviceClass.KeyboardMouse => "keyboard-mouse",
            InputDeviceClass.Touch => "touch",
            InputDeviceClass.GamepadGeneric => "gamepad-generic",
            InputDeviceClass.GamepadLetters => "gamepad-letters",
            InputDeviceClass.GamepadShapes => "gamepad-shapes",
            InputDeviceClass.GamepadLettersMirrored => "gamepad-mirrored",
            InputDeviceClass.Handheld => "handheld",
            InputDeviceClass.PlatformOwn => "platform",
            _ => "",
        };

        public static InputDevice KindOf(InputDeviceClass cls) => cls switch
        {
            InputDeviceClass.KeyboardMouse => InputDevice.Keyboard,
            InputDeviceClass.GamepadGeneric or InputDeviceClass.GamepadLetters or InputDeviceClass.GamepadShapes
                or InputDeviceClass.GamepadLettersMirrored or InputDeviceClass.Handheld or InputDeviceClass.PlatformOwn => InputDevice.Gamepad,
            _ => InputDevice.None,
        };

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            _activeClassChanged = GameHandlers.Drop(_activeClassChanged, owner);
            _keyboardLayoutChanged = GameHandlers.Drop(_keyboardLayoutChanged, owner);
            if (_activeClassChanged == null) { _hasLastActive = false; _lastActive = InputDeviceClass.None; }
            if (_keyboardLayoutChanged == null) _hasLayoutVersion = false;
        }

        // the device state of a unit that left; the handlers are DropGameHandlers', per game
        internal static void ResetAll()
        {
            if (_activeClassChanged == null)
            {
                _lastActive = InputDeviceClass.None;
                _hasLastActive = false;
            }
            if (_keyboardLayoutChanged != null) return;
            _lastLayoutVersion = 0;
            _hasLayoutVersion = false;
        }

        internal static void DispatchFrameStart()
        {
            if (!HasInputService) return;
            InputDeviceClass now = ActiveClass;
            if (now == InputDeviceClass.None) return;
            if (_activeClassChanged != null)
            {
                if (!_hasLastActive)
                {
                    InputDeviceClass baseline = (InputDeviceClass)Engine.Api->input_device_state(Abi.JAGE_DEVICE_POST_LOAD_CLASS);
                    _lastActive = baseline != InputDeviceClass.None ? baseline : now;
                    _hasLastActive = true;
                }
                if (now != _lastActive)
                {
                    InputDeviceClass was = _lastActive;
                    _lastActive = now;
                    try { GameHandlers.Invoke(_activeClassChanged, was, now); }
                    catch (Exception e) { Fault.Report("managed", "an InputDevices.ActiveClassChanged handler threw", e); }
                }
            }
            if (_keyboardLayoutChanged != null)
            {
                int version = Keyboard.Current.LayoutVersion;
                if (_hasLayoutVersion && version != _lastLayoutVersion)
                {
                    _lastLayoutVersion = version;
                    try { GameHandlers.Invoke(_keyboardLayoutChanged); }
                    catch (Exception e) { Fault.Report("managed", "an InputDevices.KeyboardLayoutChanged handler threw", e); }
                }
                else
                {
                    _lastLayoutVersion = version;
                    _hasLayoutVersion = true;
                }
            }
        }
    }
}
