// source: own, manual 04 "Text to speech"
using System;
using System.Collections.Generic;
using System.Runtime.Loader;
using System.Text;
using Jage.Native;

namespace Jage
{
    public enum SpeechStatus { Ok, NotAvailable, NotReady, InvalidText, InvalidParameter, NotSpeaking }
    public enum SpeechFailure { None, UnknownVoice, UnknownLanguage, Unavailable, System }
    public enum SpeechState { Unavailable, Starting, Ready }
    public enum SpeechBackend { System, Null }
    public enum VoiceQuality { Unknown, Default, Enhanced, Premium }
    /// <summary>AtWord: a resumed utterance continues from the start of its last word</summary>
    public enum SpeechPauseKind { InPlace, AtWord }

    public readonly record struct SpeechVoice(string Id, string Name, string Language, VoiceQuality Quality, bool Network);

    public readonly record struct SpeechRequest(ulong Id, SpeechStatus Status)
    {
        public bool Ok => Status == SpeechStatus.Ok;
    }

    /// <summary>The system's own voices (manual 04, "Text to speech"). Events are raised at the frame's end on the frame thread, in real time: gate presentation with them, never simulation state.</summary>
    public static unsafe class Speech
    {
        public static SpeechState State => Engine.Attached ? (SpeechState)Engine.Api->tts_state(null) : SpeechState.Unavailable;
        public static string Backend => Engine.Attached ? NativeText.Read(Abi.JAGE_TTS_TEXT_BACKEND, Engine.Api->tts_text_snapshot) : "none";
        public static string Reason => Engine.Attached ? NativeText.Read(Abi.JAGE_TTS_TEXT_REASON, Engine.Api->tts_text_snapshot) : "";
        public static bool WordEvents => StateWord(0) != 0;
        public static SpeechPauseKind PauseKind => StateWord(1) == Abi.JAGE_TTS_PAUSE_AT_WORD ? SpeechPauseKind.AtWord : SpeechPauseKind.InPlace;
        public static bool IsSpeaking => StateWord(2) != 0;
        public static bool IsPaused => StateWord(3) != 0;
        /// <summary>From Prepare with a language or voice until that voice is loaded.</summary>
        public static bool IsWarming => StateWord(4) != 0;

        /// <summary>Empty until the backend is ready.</summary>
        public static IReadOnlyList<SpeechVoice> Voices
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<SpeechVoice>();
                string text = NativeText.Read(Abi.JAGE_TTS_TEXT_VOICES, Engine.Api->tts_text_snapshot);
                var list = new List<SpeechVoice>();
                foreach (string line in text.Split('\n', StringSplitOptions.RemoveEmptyEntries))
                {
                    string[] f = line.Split('\t');
                    if (f.Length < 5) continue;
                    var q = f[3] switch { "default" => VoiceQuality.Default, "enhanced" => VoiceQuality.Enhanced, "premium" => VoiceQuality.Premium, _ => VoiceQuality.Unknown };
                    list.Add(new SpeechVoice(f[0], f[1], f[2], q, f[4] == "1"));
                }
                return list;
            }
        }

        /// <summary>Whether a voice of the ready backend speaks the language by the engine's rule ("de" takes any "de-*").</summary>
        public static bool HasVoice(string language)
        {
            if (!Engine.Attached) return false;
            using var l = new Utf8(language, stackalloc byte[64]);
            return Engine.Api->tts_has_voice(l.Ptr, l.Length) == 1;
        }

        public static void Select(SpeechBackend backend)
        {
            if (Engine.Attached) Engine.Api->tts_select(backend == SpeechBackend.Null ? 1u : 0u);
        }

        /// <summary>Starts the backend, retries an unavailable one and warms the voice the engine picks for the voice or language (neither: the default), so the first Speak starts at once.</summary>
        public static void Prepare(string? language = null, string? voice = null)
        {
            if (!Engine.Attached) return;
            Watch();
            using var l = new Utf8(language, stackalloc byte[64]);
            using var v = new Utf8(voice, stackalloc byte[128]);
            Engine.Api->tts_prepare(l.Ptr, l.Length, v.Ptr, v.Length);
        }

        public static SpeechRequest Speak(string text, string? language = null, string? voice = null, float rate = 1f, float pitch = 1f, float volume = 1f, bool interrupt = false)
        {
            if (!Engine.Attached) return new SpeechRequest(0, SpeechStatus.NotAvailable);
            Watch();
            using var t = new Utf8(text, stackalloc byte[512]);
            using var l = new Utf8(language, stackalloc byte[64]);
            using var v = new Utf8(voice, stackalloc byte[128]);
            float* p = stackalloc float[3] { rate, pitch, volume };
            ulong id = 0;
            int s = Engine.Api->tts_speak(t.Ptr, t.Length, l.Ptr, l.Length, v.Ptr, v.Length, p, interrupt ? Abi.JAGE_TTS_INTERRUPT : 0u, &id);
            return new SpeechRequest(id, (SpeechStatus)s);
        }

        public static SpeechStatus Stop() => Control(Abi.JAGE_TTS_STOP);
        public static SpeechStatus Pause() => Control(Abi.JAGE_TTS_PAUSE);
        public static SpeechStatus Resume() => Control(Abi.JAGE_TTS_RESUME);

        [CalledPerEvent] public static event Action<ulong>? Started { add { Watch(); _started += value; } remove => _started -= value; }
        [CalledPerEvent] public static event Action<ulong>? Paused { add { Watch(); _paused += value; } remove => _paused -= value; }
        [CalledPerEvent] public static event Action<ulong>? Resumed { add { Watch(); _resumed += value; } remove => _resumed -= value; }
        [CalledPerEvent] public static event Action<ulong>? Finished { add { Watch(); _finished += value; } remove => _finished -= value; }
        [CalledPerEvent] public static event Action<ulong>? Stopped { add { Watch(); _stopped += value; } remove => _stopped -= value; }
        /// <summary>id, index and length of the word in the spoken C# string</summary>
        [CalledPerEvent] public static event Action<ulong, int, int>? WordBoundary { add { Watch(); _word += value; } remove => _word -= value; }
        [CalledPerEvent] public static event Action<ulong, SpeechFailure, string>? Failed { add { Watch(); _failed += value; } remove => _failed -= value; }
        private static event Action<ulong>? _started, _paused, _resumed, _finished, _stopped;
        private static event Action<ulong, int, int>? _word;
        private static event Action<ulong, SpeechFailure, string>? _failed;

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            _started = GameHandlers.Drop(_started, owner);
            _paused = GameHandlers.Drop(_paused, owner);
            _resumed = GameHandlers.Drop(_resumed, owner);
            _finished = GameHandlers.Drop(_finished, owner);
            _stopped = GameHandlers.Drop(_stopped, owner);
            _word = GameHandlers.Drop(_word, owner);
            _failed = GameHandlers.Drop(_failed, owner);
        }

        /// <summary>The null backend's script, for a game's tests and reproducible runs.</summary>
        public static class Null
        {
            public static void Configure(bool available = true, bool ready = true, bool stepped = false, bool pauseAtWord = false, string? reason = null)
            {
                if (!Engine.Attached) return;
                uint bits = (available ? Abi.JAGE_TTS_NULL_AVAILABLE : 0u) | (ready ? Abi.JAGE_TTS_NULL_READY : 0u) | (stepped ? Abi.JAGE_TTS_NULL_STEPPED : 0u) | (pauseAtWord ? Abi.JAGE_TTS_NULL_PAUSE_AT_WORD : 0u);
                using var r = new Utf8(reason, stackalloc byte[256]);
                Engine.Api->tts_null(Abi.JAGE_TTS_NULL_CONFIGURE, bits, r.Ptr, r.Length);
            }
            public static void SetReady() { if (Engine.Attached) Engine.Api->tts_null(Abi.JAGE_TTS_NULL_SET_READY, 0, null, 0); }
            public static bool Step() => Engine.Attached && Engine.Api->tts_null(Abi.JAGE_TTS_NULL_STEP, 0, null, 0) == 1;
            public static bool Fail(string reason) => Script(Abi.JAGE_TTS_NULL_FAIL, reason);
            public static bool SetUnavailable(string reason) => Script(Abi.JAGE_TTS_NULL_SET_UNAVAILABLE, reason);
            private static bool Script(uint op, string reason)
            {
                if (!Engine.Attached) return false;
                using var r = new Utf8(reason, stackalloc byte[256]);
                return Engine.Api->tts_null(op, 0, r.Ptr, r.Length) == 1;
            }
        }

        internal static bool Watching { get; private set; }
        private static byte[] _reason = Array.Empty<byte>();

        private static uint StateWord(int index)
        {
            if (!Engine.Attached) return 0;
            uint* o = stackalloc uint[5];
            Engine.Api->tts_state(o);
            return o[index];
        }

        private static SpeechStatus Control(uint op) => Engine.Attached ? (SpeechStatus)Engine.Api->tts_control(op) : SpeechStatus.NotSpeaking;

        // The frame-end handler, added on the first use of the class.
        private static void Watch()
        {
            if (Watching) return;
            Watching = true;
            if (_reason.Length == 0) _reason = new byte[256];
            Services.FrameEnded += _ => Raise();
        }

        // Hands out the events the engine took since the last frame; allocates only for a Failed reason.
        internal static void Raise()
        {
            if (!Engine.Attached) return;
            uint kind = 0;
            ulong id = 0;
            uint* range = stackalloc uint[5];
            for (;;)
            {
                uint n;
                fixed (byte* b = _reason) n = Engine.Api->tts_event(&kind, &id, range, b, (uint)_reason.Length);
                if (n == 0) return;
                if (n - 1 > _reason.Length)
                {
                    _reason = new byte[n];
                    continue;
                }
                switch (kind)
                {
                    case Abi.JAGE_TTS_EVENT_STARTED: GameHandlers.Invoke(_started, id); break;
                    case Abi.JAGE_TTS_EVENT_WORD: GameHandlers.Invoke(_word, id, (int)range[2], (int)range[3]); break;
                    case Abi.JAGE_TTS_EVENT_PAUSED: GameHandlers.Invoke(_paused, id); break;
                    case Abi.JAGE_TTS_EVENT_RESUMED: GameHandlers.Invoke(_resumed, id); break;
                    case Abi.JAGE_TTS_EVENT_FINISHED: GameHandlers.Invoke(_finished, id); break;
                    case Abi.JAGE_TTS_EVENT_STOPPED: GameHandlers.Invoke(_stopped, id); break;
                    case Abi.JAGE_TTS_EVENT_FAILED:
                        GameHandlers.Invoke(_failed, id, (SpeechFailure)range[4], Encoding.UTF8.GetString(_reason, 0, (int)(n - 1)));
                        break;
                }
            }
        }
    }
}
