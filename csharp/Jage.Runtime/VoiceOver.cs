// source: own, manual 30 "Voice-over"
using System;
using System.Collections.Generic;
using System.Runtime.Loader;
using System.Text.Json;
using Jage.Components;
using Jage.Native;

// Spoken lines (manual chapter 30, "Voice-over"): a localisation term plays its clip in the player's language, with subtitles and mouth shapes.
namespace Jage.Audio
{
    /// <summary>The fifteen mouth shapes, in the order VoiceLine.Visemes writes their weights.</summary>
    public enum Viseme { Sil, PP, FF, TH, DD, KK, CH, SS, NN, RR, AA, E, IH, OH, OU }

    /// <summary>A line that was said; the default value and an ended line answer as one that does not play.</summary>
    public readonly unsafe struct VoiceLine : IEquatable<VoiceLine>
    {
        public const int VisemeCount = 15;
        internal readonly uint Id;
        internal VoiceLine(uint id) => Id = id;
        /// <summary>from Say until the line's end, also while its clip loads</summary>
        public bool IsPlaying => State(out _, out _, out _, out _);
        /// <summary>true for a line without a clip in any language: it is read only</summary>
        public bool IsSilent => State(out _, out _, out _, out bool silent) && silent;
        /// <summary>what is heard now, in seconds of the clip</summary>
        public float Seconds => State(out float at, out _, out _, out _) ? at : 0;
        /// <summary>the clip's length; 0 until the line starts</summary>
        public float Length => State(out _, out float length, out _, out _) ? length : 0;
        public void Stop() { if (Native.Ready && Id != 0) Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_STOP, Id, 0, null); }
        /// <summary>The weights of the fifteen shapes, 0 to 1, at what is heard now, in the order of Viseme; false and zeros without a spoken line.</summary>
        public bool Visemes(Span<float> weights)
        {
            if (weights.Length < VisemeCount) throw new ArgumentException("fifteen weights", nameof(weights));
            weights.Clear();
            if (!Native.Ready || Id == 0) return false;
            fixed (float* w = weights) return Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_VISEMES, Id, 0, w) != 0;
        }
        private bool State(out float seconds, out float length, out bool started, out bool silent)
        {
            float* s = stackalloc float[4];
            bool known = Native.Ready && Id != 0 && Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_STATE, Id, 0, s) != 0;
            seconds = known ? s[0] : 0;
            length = known ? s[1] : 0;
            started = known && s[2] != 0;
            silent = known && s[3] != 0;
            return known;
        }
        public bool Equals(VoiceLine other) => Id == other.Id;
        public override bool Equals(object? obj) => obj is VoiceLine other && Equals(other);
        public override int GetHashCode() => (int)Id;
        public static bool operator ==(VoiceLine a, VoiceLine b) => a.Id == b.Id;
        public static bool operator !=(VoiceLine a, VoiceLine b) => a.Id != b.Id;
    }

    /// <summary>Lines by their localisation term. One line per speaker: a new one ends the one before. A language without a clip speaks its fallback's; without any the line is read.</summary>
    public static unsafe class VoiceOver
    {
        /// <summary>on the bus `voice` of the mixer document when it has one</summary>
        public static VoiceLine Say(string term, float volume = 1, Bus? bus = null) => Start(term, volume, bus, null, default, null);
        /// <summary>from an entity: the voice follows it and ends with it</summary>
        public static VoiceLine Say(string term, World world, Entity speaker, float minDistance = 2, float maxDistance = 30, float volume = 1, Bus? bus = null)
        {
            Vec3 at = Transforms.RenderPosition(world, speaker);
            float* place = stackalloc float[5] { at.x, at.y, at.z, minDistance, maxDistance };
            return Start(term, volume, bus, world, speaker, place);
        }
        public static VoiceLine SayAt(string term, Vec3 position, float minDistance = 2, float maxDistance = 30, float volume = 1, Bus? bus = null)
        {
            float* place = stackalloc float[5] { position.x, position.y, position.z, minDistance, maxDistance };
            return Start(term, volume, bus, null, default, place);
        }
        /// <summary>what the entity says now</summary>
        public static VoiceLine Of(Entity speaker) => new(Native.Ready ? Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_OF, 0, speaker.Id, null) : 0);
        public static void StopAll() { if (Native.Ready) Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_STOP_ALL, 0, 0, null); }

        /// <summary>The words that show now and who says them, both empty when they go: the arguments of Sequences.SubtitleChanged, so one handler serves both. While several lines play they are the ones that came last and still show. Subtitles.Enabled false takes them away at the frame's end, true brings them back.</summary>
        [CalledPerEvent] public static event Action<string, string>? SubtitleChanged
        {
            add { if (value != null) { Observing(); _subtitle += value; } }
            remove { if (value != null) { _subtitle -= value; Unobserve(); } }
        }
        /// <summary>A line began, once its clip was ready.</summary>
        [CalledPerEvent] public static event Action<VoiceLine, string>? Started
        {
            add { if (value != null) { Observing(); _started += value; } }
            remove { if (value != null) { _started -= value; Unobserve(); } }
        }
        /// <summary>A line and its term ended: spoken to its end, stopped, or replaced by the speaker's next.</summary>
        [CalledPerEvent] public static event Action<VoiceLine, string>? Ended
        {
            add { if (value != null) { Observing(); _ended += value; } }
            remove { if (value != null) { _ended -= value; Unobserve(); } }
        }

        private static Action<string, string>? _subtitle;
        private static Action<VoiceLine, string>? _started, _ended;
        private static bool _observing;
        private static readonly List<(VoiceLine Line, string Text, string Speaker)> _cues = new();
        private static (string Text, string Speaker) _shown = ("", "");

        private static VoiceLine Start(string term, float volume, Bus? bus, World? world, Entity speaker, float* place)
        {
            if (!Native.Ready || string.IsNullOrEmpty(term)) return default;
            bus?.Define();
            if (_observing) Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_EVENTS, 1, 0, null);
            using var t = new Utf8(term, stackalloc byte[256]);
            using var b = new Utf8(bus?.id ?? "", stackalloc byte[128]);
            return new VoiceLine(Engine.Api->audio_say(t.Ptr, t.Length, b.Ptr, b.Length, volume, world is World w ? w.Checked : null, world == null ? 0 : speaker.Id, place));
        }
        private static void Observing()
        {
            if (_observing) return;
            _observing = true;
            Services.FrameEnded += Observe;
            if (Native.Ready) Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_EVENTS, 1, 0, null);
        }
        private static void Unobserve()
        {
            if (!_observing || _subtitle != null || _started != null || _ended != null) return;
            _observing = false;
            _cues.Clear();
            _shown = ("", "");
            Services.FrameEnded -= Observe;
            if (Native.Ready) Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_EVENTS, 0, 0, null);
        }
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            if (!_observing) return;
            _subtitle = GameHandlers.Drop(_subtitle, owner);
            _started = GameHandlers.Drop(_started, owner);
            _ended = GameHandlers.Drop(_ended, owner);
            Unobserve();
        }
        private static void Observe(float dt)
        {
            _ = dt;
            if (!Native.Ready) return;
            Engine.Api->audio_line(Abi.JAGE_AUDIO_LINE_EVENTS, 1, 0, null);
            byte* data = null;
            uint n = Engine.Api->audio_lines(1, &data);
            if (NativeText.IsEmptyArray(data, n)) { using var empty = new NativeSnapshot(data); }
            else Take(NativeText.Take(data, n));
            // a run that ended took its lines without a word
            if (_cues.Count != 0) _cues.RemoveAll(static c => !c.Line.IsPlaying);
            Show();
        }
        private static void Show()
        {
            var now = Subtitles.Enabled && _cues.Count != 0 ? (_cues[^1].Text, _cues[^1].Speaker) : ("", "");
            if (now == _shown) return;
            _shown = now;
            _subtitle?.Invoke(now.Item1, now.Item2);
        }
        private static void Take(string events)
        {
            using var doc = JsonDocument.Parse(events);
            foreach (var e in doc.RootElement.EnumerateArray())
            {
                if (!_observing) return;
                var line = new VoiceLine(e.GetProperty("line").GetUInt32());
                string term = e.GetProperty("term").GetString() ?? "", text = e.GetProperty("text").GetString() ?? "";
                switch (e.GetProperty("kind").GetString())
                {
                    case "started": _started?.Invoke(line, term); break;
                    case "ended": _ended?.Invoke(line, term); break;
                    default:
                        _cues.RemoveAll(c => c.Line == line);
                        if (text.Length != 0) _cues.Add((line, text, e.GetProperty("speaker").GetString() ?? ""));
                        Show();
                        break;
                }
            }
        }
    }
}
