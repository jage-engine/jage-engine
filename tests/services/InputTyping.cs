// Input actions beside a text field that has the focus (manual 22, "Input actions").
using System;
using System.Runtime.InteropServices;
using Jage;
using Jage.Input;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static InputActionMap? _typingGame, _typingChat;
        private static Gamepad? _typingPad;

        // the maps are enabled in a frame of their own, on keys at rest
        [UnmanagedCallersOnly]
        public static int InputTypingStart(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Input.Input.ResetInjected();
            Jage.Input.Input.Update();
            _typingPad = Gamepad.AddVirtual();
            Jage.Input.Input.Inject(_typingPad, new GamepadState { LeftTrigger = 0.8f });
            _typingGame = new InputActionMap("typing-game") { GamepadSlot = (int)_typingPad.Slot };
            _typingGame.Add("Walk", InputActionKind.Button).Bind("<Keyboard>/w");
            _typingGame.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/enter");
            _typingGame.Add("Drive", InputActionKind.Axis).Bind("<Keyboard>/w").Bind("<Gamepad>/leftTrigger");
            _typingChat = new InputActionMap("typing-chat") { ReadsWhileTyping = true };
            _typingChat.Add("Send", InputActionKind.Button).Bind("<Keyboard>/enter");
            _typingGame.Enable();
            _typingChat.Enable();
            Services.EndFrame(0);
            r.Put("started", "True");
        });

        // one host frame's Update: what each action reads, then the frame's end
        [UnmanagedCallersOnly]
        public static int InputTypingRead(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string Edges(InputAction a) => $"{a.IsPressed} {a.WasPressed} {a.WasReleased}";
            r.Put("walk", Edges(_typingGame!["Walk"]));
            r.Put("jump", Edges(_typingGame["Jump"]));
            r.Put("drive", $"{_typingGame["Drive"].Value > 0.7f} {_typingGame["Drive"].ActiveDevice}");
            r.Put("send", Edges(_typingChat!["Send"]));
            r.Put("typing", $"{Keyboard.TextEntry} {Keyboard.Current[Key.W].IsPressed}");
            Services.EndFrame(0);
        });

        [UnmanagedCallersOnly]
        public static int InputTypingEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _typingGame?.Dispose();
            _typingChat?.Dispose();
            _typingPad?.RemoveVirtual();
            _typingGame = _typingChat = null;
            _typingPad = null;
            Jage.Input.Input.ResetInjected();
            r.Put("ended", "True");
        });
    }
}
