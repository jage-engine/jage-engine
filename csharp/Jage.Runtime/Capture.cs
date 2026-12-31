// source: own, manual 26 "Photos and recordings"
using System;
using System.Runtime.Loader;
using Jage.Native;

namespace Jage
{
    public enum CaptureStatus : int { Ok = 0, Busy = 1, Idle = 2, NoEncoder = 3, BadRequest = 4, FileError = 5, EncoderError = 6, NoDevice = 7 }

    public enum RecordingState : uint { Idle = 0, Recording = 1, Paused = 2, Starting = 3 }

    /// <summary>Photos of the frame as PNG and recordings as MP4 (chapter 26, "Photos and recordings"). A relative name lands in the shared data path (Android: the app's external files folder, which adb pulls); the host carries a request out at its next frame and reports it through the events below, raised first in each frame. A photo works on every platform; a recording where the platform has an encoder: Android's MediaCodec from Android 8.0 and macOS's VideoToolbox, H.264 with AAC sound.</summary>
    public static unsafe class Capture
    {
        public readonly record struct Stats(uint Width, uint Height, uint Fps, uint Frames, uint MissedSlots, uint PausedMs, uint FpsDenominator);

        [CalledPerEvent] public static event Action<string>? PhotoWritten;
        [CalledPerEvent] public static event Action<string, string>? PhotoFailed;
        [CalledPerEvent] public static event Action<string>? RecordingStarted;
        [CalledPerEvent] public static event Action<string>? RecordingFinished;
        [CalledPerEvent] public static event Action<string, string>? RecordingFailed;

        /// <summary>`hud`: with the screen panels; without them the photo holds the camera background and the scene alone.</summary>
        public static CaptureStatus TakePhoto(string name, bool hud = true)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(name)) return CaptureStatus.BadRequest;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(name);
            fixed (byte* p = utf8) return (CaptureStatus)Engine.Api->capture_photo(p, (uint)utf8.Length, hud ? 1u : 0u);
        }

        /// <summary>fps / fpsDenominator frames a second (60000 / 1001: 59.94); bitrate 0: a tenth of a bit per pixel and frame; `audio`: the mixer's output as an AAC track.</summary>
        public static CaptureStatus StartRecording(string name, int width = 1920, int height = 1080, int fps = 30, bool audio = false, bool hud = false, int bitrate = 0, int fpsDenominator = 1)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(name) || width <= 0 || height <= 0 || fps <= 0 || fpsDenominator <= 0 || bitrate < 0) return CaptureStatus.BadRequest;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(name);
            uint* p = stackalloc uint[5] { (uint)width, (uint)height, (uint)fps, (uint)bitrate, (uint)fpsDenominator };
            uint flags = (audio ? 1u : 0u) | (hud ? 2u : 0u);
            fixed (byte* n = utf8) return (CaptureStatus)Engine.Api->capture_record_rate(n, (uint)utf8.Length, p, flags);
        }

        public static CaptureStatus StopRecording() => Engine.Attached ? (CaptureStatus)Engine.Api->capture_stop() : CaptureStatus.Idle;

        public static RecordingState State => Engine.Attached ? (RecordingState)Engine.Api->capture_state(null) : RecordingState.Idle;

        public static bool IsRecording => State != RecordingState.Idle;

        public static Stats Current
        {
            get
            {
                if (!Engine.Attached) return default;
                uint* o = stackalloc uint[7];
                Engine.Api->capture_state_rate(o);
                return new Stats(o[0], o[1], o[2], o[3], o[4], o[5], o[6]);
            }
        }

        // a game's handlers and its pending screen captures' callbacks go (owner null: every game's), which would keep its context loaded
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            PhotoWritten = GameHandlers.Drop(PhotoWritten, owner);
            PhotoFailed = GameHandlers.Drop(PhotoFailed, owner);
            RecordingStarted = GameHandlers.Drop(RecordingStarted, owner);
            RecordingFinished = GameHandlers.Drop(RecordingFinished, owner);
            RecordingFailed = GameHandlers.Drop(RecordingFailed, owner);
#if JAGE_ENGINE_SERVICES
            Rendering.ScreenCaptureRequest.ForgetCallbacks(owner);
            Rendering.TextureReadbackRequest.ForgetCallbacks(owner);
#endif
        }

        /// <summary>the system that raises the events: first in each frame; idempotent per simulation</summary>
        public static void Install(GameSetup game) => game.AddRuntime(new PumpSystem());

        private sealed class PumpSystem : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("Jage.Capture.Frame").Group(SystemGroup.Presentation).Order(int.MinValue);
            public void OnUpdate(ref SystemContext ctx) => Pump();
        }

        // one buffer for the capture events of every frame, grown to the longest event (Pump runs on the main thread)
        private static byte[] _eventBuffer = new byte[1024];

        public static void Pump()
        {
            if (!Engine.Attached) return;
#if JAGE_ENGINE_SERVICES
            Rendering.ScreenCaptureRequest.PumpCallbacks();
            Rendering.TextureReadbackRequest.PumpCallbacks();
#endif
            byte[] buffer = _eventBuffer;
            for (;;)
            {
                uint kind = 0;
                uint n;
                fixed (byte* b = buffer) n = Engine.Api->capture_event(&kind, b, (uint)buffer.Length);
                if (n == 0) return;
                if (n > buffer.Length)
                {
#pragma warning disable JAGE0018  // grows once to an event longer than the kept buffer
                    buffer = _eventBuffer = new byte[n];
#pragma warning restore JAGE0018
                    continue;
                }
                string text = System.Text.Encoding.UTF8.GetString(buffer, 0, (int)n);
                int cut = text.IndexOf('\n');
                string path = cut < 0 ? text : text.Substring(0, cut);
                string detail = cut < 0 ? "" : text.Substring(cut + 1);
                if (kind == Abi.JAGE_CAPTURE_PHOTO_WRITTEN) GameHandlers.Invoke(PhotoWritten, path);
                else if (kind == Abi.JAGE_CAPTURE_PHOTO_FAILED) GameHandlers.Invoke(PhotoFailed, path, detail);
                else if (kind == Abi.JAGE_CAPTURE_RECORDING_STARTED) GameHandlers.Invoke(RecordingStarted, path);
                else if (kind == Abi.JAGE_CAPTURE_RECORDING_FINISHED) GameHandlers.Invoke(RecordingFinished, path);
                else if (kind == Abi.JAGE_CAPTURE_RECORDING_FAILED) GameHandlers.Invoke(RecordingFailed, path, detail);
            }
        }
    }
}
