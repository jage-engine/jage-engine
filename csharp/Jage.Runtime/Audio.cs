// source: own, manual 30 "C# surface"
using System;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using Jage.Components;
using Jage.Native;

// The audio surface (manual chapter 30, "C# surface"): clips, buses, sound groups, voices, the director, user volumes, music and mixers,
// over the audio functions of the script ABI.
namespace Jage.Audio
{
    public enum MicrophoneState { Off, Pending, Ready, Denied, Unavailable }

    /// <summary>One spoken piece held in a client's opt-in in-memory voice replay ring.</summary>
    public readonly struct VoicePiece
    {
        public int Speaker { get; }
        public uint StartFrame { get; }
        public uint FrameCount { get; }
        public double Seconds { get; }
        public float Loudness { get; }
        public VoicePiece(int speaker, uint startFrame, uint frameCount, double seconds, float loudness)
        {
            Speaker = speaker;
            StartFrame = startFrame;
            FrameCount = frameCount;
            Seconds = seconds;
            Loudness = loudness;
        }
    }

    /// <summary>One local microphone and remote VoiceSpeaker components in a client world. Call on the game thread.</summary>
    public static unsafe class VoiceChat
    {
        public static (string Id, string Name)[] Devices()
        {
            if (!Engine.Attached) return Array.Empty<(string, string)>();
            string text = NativeText.Read(Engine.Api->voice_devices);
            if (text.Length == 0) return Array.Empty<(string, string)>();
            using var doc = JsonDocument.Parse(text);
            var list = new List<(string, string)>();
            foreach (var row in doc.RootElement.EnumerateArray())
                list.Add((row.GetProperty("id").GetString() ?? "", row.GetProperty("name").GetString() ?? ""));
            return list.ToArray();
        }

        public static void Configure(bool activity, float threshold, bool muteSelf)
        {
            if (Engine.Attached) Engine.Api->voice_chat(null, 6, (activity ? 1 : 0) | (muteSelf ? 2 : 0), threshold, null, 0);
        }

        /// <summary>Join as a listener or request recording. An empty id follows the framework's selected input.</summary>
        public static MicrophoneState Start(World client, bool microphone, string device = "")
        {
            if (!Native.Ready) return MicrophoneState.Unavailable;
            using var id = new Utf8(device, stackalloc byte[256]);
            return (MicrophoneState)Engine.Api->voice_chat(client.Checked, 0, microphone ? 1 : 0, 0, id.Ptr, id.Length);
        }

        public static void Stop(World client) => Engine.Api->voice_chat(client.Checked, 1, 0, 0, null, 0);
        public static MicrophoneState Frame(World client, double seconds, bool push) =>
            (MicrophoneState)Engine.Api->voice_chat(client.Checked, 2, push ? 1 : 0, seconds, null, 0);
        public static bool Speaking(World client, int player = 0) => Engine.Api->voice_chat(client.Checked, 3, player, 0, null, 0) != 0;
        public static long Bytes(World client, int player = 0) => Engine.Api->voice_chat(client.Checked, 4, player, 0, null, 0);
        public static long Concealed(World client, int player) => Engine.Api->voice_chat(client.Checked, 5, player, 0, null, 0);

        /// <summary>Opt in or out of the in-memory voice replay ring (seconds &lt;= 0 clears and stops replays). Games that turn this on must tell players.</summary>
        public static void SetReplayBuffer(World client, int player = 0, double seconds = 60.0)
        {
            if (Engine.Attached) Engine.Api->voice_chat(client.Checked, 7, player, seconds, null, 0);
        }

        public static void ClearReplayBuffer(World client, int player = 0) => SetReplayBuffer(client, player, 0.0);

        public static VoicePiece[] ReplayPieces(World client, int player = 0)
        {
            if (!Engine.Attached) return Array.Empty<VoicePiece>();
            byte* data = null;
            uint n = Engine.Api->voice_replay_pieces(client.Checked, player, &data);
            if (NativeText.IsEmptyArray(data, n))
            {
                using var empty = new NativeSnapshot(data);
                return Array.Empty<VoicePiece>();
            }
            string text = NativeText.Take(data, n);
            using var doc = JsonDocument.Parse(text);
            var list = new List<VoicePiece>();
            foreach (var row in doc.RootElement.EnumerateArray())
            {
                list.Add(new VoicePiece(
                    row.GetProperty("speaker").GetInt32(),
                    row.GetProperty("start_frame").GetUInt32(),
                    row.GetProperty("frame_count").GetUInt32(),
                    row.GetProperty("seconds").GetDouble(),
                    (float)row.GetProperty("loudness").GetDouble()));
            }
            return list.ToArray();
        }

        public static AudioVoice? Replay(World client, VoicePiece piece, Entity at, string bus = "", float volume = 1f, float minDistance = 1f, float maxDistance = 25f) =>
            Replay(client, piece.Speaker, piece.StartFrame, piece.FrameCount, at, bus, volume, minDistance, maxDistance);

        public static AudioVoice? Replay(World client, int speaker, uint startFrame, uint frameCount, Entity at, string bus = "", float volume = 1f, float minDistance = 1f, float maxDistance = 25f)
        {
            if (!Native.Ready) return null;
            using var b = new Utf8(bus, stackalloc byte[128]);
            ulong h = Engine.Api->voice_replay(client.Checked, speaker, startFrame, frameCount, at.Id, b.Ptr, b.Length, volume, minDistance, maxDistance);
            return h != 0 ? new AudioVoice(h, null) : null;
        }
    }

    public enum SpatialMode { TwoD = 0, ThreeD = 1 }
    public enum VoiceStealing { Oldest = 0, Quietest = 1, None = 2 }
    public enum RolloffMode { Logarithmic = 0, Linear = 1, Custom = 2 }

    internal static unsafe class Native
    {
        public static uint Epoch;
        public static bool Ready => Engine.Attached && Engine.Api->audio_available() != 0;
        public static string F(float v) => v.ToString("R", CultureInfo.InvariantCulture);
        public static string Q(string? s)
        {
            var b = new StringBuilder("\"");
            foreach (char c in s ?? "")
            {
                if (c == '"' || c == '\\') b.Append('\\').Append(c);
                else if (c < ' ') b.Append("\\u").Append(((int)c).ToString("x4", CultureInfo.InvariantCulture));
                else b.Append(c);
            }
            return b.Append('"').ToString();
        }
        public static double Control(uint what, double value = 0) => Engine.Attached ? Engine.Api->audio_control(what, value) : 0;
    }

    /// <summary>Fill an interleaved block on the generators' own thread. firstFrame counts frames from zero at sampleRate Hz.</summary>
    public delegate void AudioGenerator(Span<float> samples, ulong firstFrame, int sampleRate);

    internal static unsafe class AudioStreams
    {
        private sealed class Entry(AudioGenerator fill)
        {
            internal readonly AudioGenerator Fill = fill;
            internal AudioVoice? Voice;
        }

        private struct Block
        {
            internal float* Samples;
            internal uint Count;
            internal uint Rate;
        }

        private static readonly Dictionary<ulong, Entry> Entries = new();
        private static ulong _serial;

        internal static AudioVoice? Play(AudioGenerator fill, int channels, string bus)
        {
            if (fill == null || channels is not (1 or 2) || !Engine.Attached) return null;
            var entry = new Entry(fill);
            ulong token;
            lock (Entries) Entries.Add(token = ++_serial, entry);
            using var name = new Utf8(bus, stackalloc byte[128]);
            ulong handle = Engine.Api->audio_play_stream(name.Ptr, name.Length, (uint)channels, &Receive, token);
            lock (Entries)
            {
                if (handle == 0) { Entries.Remove(token); return null; }
                if (Entries.ContainsKey(token)) return entry.Voice = new AudioVoice(handle, null);
            }
            Engine.Api->audio_voice_set(handle, Abi.JAGE_AUDIO_SET_STOP, null);
            return null;
        }

        private static void Fill(void* data, ulong token, ulong first)
        {
            Entry? entry;
            lock (Entries) if (!Entries.TryGetValue(token, out entry)) return;
            var block = (Block*)data;
            entry.Fill(new Span<float>(block->Samples, (int)block->Count), first, (int)block->Rate);
        }

        [UnmanagedCallersOnly]
        private static void Receive(ulong token, float* samples, uint count, ulong first, uint rate)
        {
            if (samples == null) { lock (Entries) Entries.Remove(token); return; }
            var block = new Block { Samples = samples, Count = count, Rate = rate };
            var fault = Jobs.InvokeWorker(&Fill, &block, token, first);
            if (fault == null) return;
            Entry? entry;
            lock (Entries) Entries.Remove(token, out entry);
            entry?.Voice?.Stop();
            Fault.Report("audio", "audio generator failed", fault);
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            List<AudioVoice> voices = new();
            lock (Entries)
            {
                foreach (var pair in Entries)
                {
                    if (ReferenceEquals(pair.Value.Fill, GameHandlers.Drop(pair.Value.Fill, owner))) continue;
                    Entries.Remove(pair.Key);
                    if (pair.Value.Voice is { } voice) voices.Add(voice);
                }
            }
            foreach (var voice in voices) voice.Stop();
        }
    }

    /// <summary>The engine itself: a host or test of its own runs the director's frame; the player and the editor run it every frame.</summary>
    public static class AudioEngine
    {
        /// <summary>Start a continuous mono or stereo voice on a bus. Stop it through the returned voice.</summary>
        public static AudioVoice? PlayStream([CalledPerFrame] AudioGenerator fill, int channels = 2, string bus = "") =>
            AudioStreams.Play(fill, channels, bus);
        public static bool Available => Native.Ready;
        [ThreadStatic] internal static ulong FrameSerial;
        public static void Frame(double seconds)
        {
            Native.Control(Abi.JAGE_AUDIO_CONTROL_FRAME, seconds);
            ++FrameSerial;
        }
        public static double Time => Native.Control(Abi.JAGE_AUDIO_CONTROL_TIME);
        public static void Reset() { Native.Control(Abi.JAGE_AUDIO_CONTROL_RESET); ++Native.Epoch; }
        public static unsafe string Stats()
        {
            if (!Native.Ready) return "{}";
            return NativeText.Read(Engine.Api->audio_stats_snapshot);
        }
    }

    /// <summary>A zone that holds a point (AudioEnvironment.ZonesAt): its entity and its weight, 0 outside to 1 a full blend inside.</summary>
    public readonly struct AudioZoneWeight
    {
        public readonly ulong Entity;
        public readonly float Weight;
        public AudioZoneWeight(ulong entity, float weight) { Entity = entity; Weight = weight; }
    }

    /// <summary>The audio zones of the attached world (manual 30): the listener's fold, the reverb slots and its sends.</summary>
    public static class AudioEnvironment
    {
        /// <summary>The listener's zone fold, the reverb slots and the listener's sends as JSON, as `jage audio environment` prints them.</summary>
        public static unsafe string State()
        {
            if (!Native.Ready) return "{}";
            return NativeText.Read(Engine.Api->audio_environment_snapshot);
        }

        /// <summary>The zones that hold a point, in fold order (lowest priority first); returns how many there are, which may exceed output's length.</summary>
        public static unsafe int ZonesAt(Vec3 point, Span<AudioZoneWeight> output)
        {
            if (!Native.Ready) return 0;
            int n = output.Length;
            ulong* entities = stackalloc ulong[Math.Max(1, Math.Min(n, 64))];
            float* weights = stackalloc float[Math.Max(1, Math.Min(n, 64))];
            int count = (int)Engine.Api->audio_zones_at(point.x, point.y, point.z, entities, weights, (uint)Math.Min(n, 64));
            for (int i = 0; i < count && i < n && i < 64; ++i) output[i] = new AudioZoneWeight(entities[i], weights[i]);
            return count;
        }

        /// <summary>The AudioRoom entity that holds a point (0 outside) and its weight there (manual 30).</summary>
        public static unsafe ulong RoomAt(Vec3 point, out float weight)
        {
            weight = 0;
            if (!Native.Ready) return 0;
            float w = 0;
            ulong room = Engine.Api->audio_room_at(point.x, point.y, point.z, &w);
            weight = w;
            return room;
        }

        /// <summary>The path of a source at a point to the listener as JSON: its rooms, the portals with their crossing points, the length, diffraction and gains.</summary>
        public static unsafe string Path(Vec3 source)
        {
            if (!Native.Ready) return "{}";
            byte* text = null;
            uint n = Engine.Api->audio_path_snapshot(source.x, source.y, source.z, &text);
            return NativeText.Take(text, n);
        }
    }

    /// <summary>Openings between audio rooms: open is the game's, 0 closed to 1 open; the audio engine reads it and never writes it.</summary>
    public static class AudioPortals
    {
        /// <summary>Opens (1), closes (0) or half opens a portal; false when the entity has no AudioPortal.</summary>
        public static bool SetOpen(World w, Entity e, float open)
        {
            if (!w.Has<AudioPortal>(e)) return false;
            w.Get<AudioPortal>(e).open = Math.Clamp(open, 0f, 1f);
            return true;
        }
        /// <summary>The portal's open value; -1 when the entity has no AudioPortal.</summary>
        public static float IsOpen(World w, Entity e) => w.Has<AudioPortal>(e) ? w.Get<AudioPortal>(e).open : -1f;
    }

    /// <summary>A live load can return a pending clip. Built and imported assets report length, samples, channels and frequency immediately, including through LoadResource. A source with no known header reports zero until the worker reads it. GetData and SetData return false until IsReady.</summary>
    public sealed unsafe class AudioClip : IFrameWait
    {
        internal ulong Handle;
        public string Name { get; set; } = "";
        private AudioClip(ulong handle, string clipName) { Handle = handle; Name = clipName; }

        private static string FileBaseName(string path)
        {
            string p = path.Replace('\\', '/');
            int end = p.Length;
            while (end > 1 && p[end - 1] == '/') --end;
            int slash = p.LastIndexOf('/', end - 1);
            return slash < 0 ? p.Substring(0, end) : p.Substring(slash + 1, end - slash - 1);
        }

        public static AudioClip? Load(AssetRef asset) => Load(asset, false);
        /// <summary>Request a resident copy on the clip worker when keepInMemory is true. Otherwise use the asset's settings.</summary>
        public static AudioClip? Load(AssetRef asset, bool keepInMemory)
        {
            if (!Engine.Attached)
            {
                Log.Warning("audio", $"AudioClip.Load({asset.id:x16}): not attached");
                return null;
            }
            if (asset.id == 0)
            {
                Log.Warning("audio", "AudioClip.Load(0000000000000000): empty asset id");
                return null;
            }
            ulong h = keepInMemory ? Engine.Api->audio_clip_load_memory(asset.id) : Engine.Api->audio_clip_load(asset.id);
            return h == 0 ? null : new AudioClip(h, Assets.Path(asset));
        }
        /// <summary>Load a WAV or Ogg file by path. In a live frame a file outside the project reports zero length, samples, channels and frequency until ready. Check LoadFailed if the request finishes without becoming ready. With jage play --record-loads, a file opened under the project's assets folder contributes its project path to the recording.</summary>
        public static AudioClip? Load(string path)
        {
            if (TryLoad(path, out AudioClip? clip, out string error)) return clip;
            string shown = string.IsNullOrEmpty(path) || error.Contains(path, StringComparison.Ordinal) ? error : "AudioClip.Load(\"" + path + "\"): " + error;
            Log.Warning("audio", shown);
            return null;
        }
        public static AudioClip? Load(string path, out string error) => TryLoad(path, out AudioClip? clip, out error) ? clip : null;
        /// <summary>In a live frame true means the request was accepted. A file outside the project reports zero length, samples, channels and frequency while pending. Check LoadFailed once IsDone. An immediate refusal returns false with an error.</summary>
        public static bool TryLoad(string path, out AudioClip? clip, out string error)
        {
            clip = null;
            if (string.IsNullOrEmpty(path)) { error = "audio clip path is empty"; return false; }
            if (!Engine.Attached) { error = "engine is not attached"; return false; }
            using var p = new Utf8(path, stackalloc byte[256]);
            byte* errPtr = null;
            uint errLen = 0;
            try
            {
                ulong h = Engine.Api->audio_clip_load_file(p.Ptr, p.Length, &errPtr, &errLen);
                if (h == 0)
                {
                    error = errPtr != null && errLen > 0 ? Encoding.UTF8.GetString(errPtr, (int)errLen) : "audio clip load failed";
                    return false;
                }
                error = "";
                clip = new AudioClip(h, FileBaseName(path));
                return true;
            }
            finally
            {
                if (errPtr != null) Engine.Api->memory_free(errPtr);
            }
        }
        public static AudioClip? LoadResource(string key)
        {
            if (!Engine.Attached)
            {
                Log.Warning("audio", "AudioClip.LoadResource(\"" + (key ?? "") + "\"): not attached");
                return null;
            }
            AssetRef asset = Assets.FindResource(key);
            if (asset.id == 0) return null;
            ulong h = Engine.Api->audio_clip_load(asset.id);
            return h == 0 ? null : new AudioClip(h, Assets.Path(asset));
        }
        /// <summary>A silent clip to fill with SetData: 1 or 2 channels, or a bed of 6 (5.1) or 8 (7.1) in the order front left, front right, centre, LFE, back pair (7.1), side pair</summary>
        public static AudioClip Create(string clipName, int lengthSamples, int channels, int frequency, bool stream)
        {
            if (!Engine.Attached) return new AudioClip(0, clipName);
            using var n = new Utf8(clipName, stackalloc byte[128]);
            return new AudioClip(Engine.Api->audio_clip_create(n.Ptr, n.Length, (uint)Math.Max(1, lengthSamples), (uint)(channels == 6 || channels == 8 ? channels : Math.Clamp(channels, 1, 2)), (uint)Math.Max(1, frequency), stream ? 1 : 0), clipName);
        }
        public bool SetData(float[] data, int offsetSamples)
        {
            if (Handle == 0 || !Engine.Attached || data == null || data.Length == 0 || offsetSamples < 0 || !IsReady) return false;
            fixed (float* p = data) return Engine.Api->audio_clip_data(Handle, 1, p, (uint)offsetSamples, (uint)(data.Length / Math.Max(1, channels))) != 0;
        }
        public bool GetData(float[] data, int offsetSamples)
        {
            if (Handle == 0 || !Engine.Attached || data == null || data.Length == 0 || offsetSamples < 0 || !IsReady) return false;
            fixed (float* p = data) return Engine.Api->audio_clip_data(Handle, 0, p, (uint)offsetSamples, (uint)(data.Length / Math.Max(1, channels))) != 0;
        }
        public int samples => Handle == 0 ? 0 : (int)Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_FRAMES);
        public int channels => Handle == 0 ? 1 : (int)Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_CHANNELS);
        public int frequency => Handle == 0 ? 0 : (int)Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_RATE);
        public float length => Handle == 0 ? 0 : (float)Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_SECONDS);
        public AssetRef Asset => new() { id = Handle == 0 ? 0 : Engine.Api->audio_clip_asset(Handle) };
        private uint State => Handle == 0 ? 2u : (uint)Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_STATE);
        /// <summary>True when the ready clip plays from memory without a stream.</summary>
        public bool KeepInMemory => Handle != 0 && Engine.Attached && Engine.Api->audio_clip_info(Handle, Abi.JAGE_AUDIO_CLIP_RESIDENT) != 0;
        /// <summary>Ready to play. A loop or music waits for the clip. A one-shot waits up to 100 ms of unpaused playback time.</summary>
        public bool IsReady => State == 0;
        /// <summary>The load failed (the reason went to the log) or the handle is gone.</summary>
        public bool LoadFailed => State == 2;
        /// <summary>ready or failed: a coroutine yields the clip, Jage.Testing steps until it is done</summary>
        public bool IsDone => State != 1;
        /// <summary>async code awaits the clip in its behaviour's frames: await clip.Ready(Behaviours.Await(this))</summary>
        public FrameAwaitable Ready(FrameAwaitables frames) => frames.Until(() => IsDone);
        public void Release() { if (Handle != 0 && Engine.Attached) Engine.Api->audio_clip_release(Handle); Handle = 0; }
    }

    /// <summary>One node of the bus tree; the engine learns it on first use and again whenever its fields change.</summary>
    public sealed unsafe class Bus
    {
        public string id = "";
        public string Name { get; set; } = "";
        public Bus? parent;
        private float? _volume;
        /// <summary>Assign to override the mixer's authored gain. An unassigned bus reads as 1 and leaves an existing gain alone.</summary>
        public float volume { get => _volume ?? 1; set => _volume = value; }
        /// <summary>Keep this bus and its descendants outside the loudness window.</summary>
        public bool bypassWindow;
        public DuckRule[] duckRules = Array.Empty<DuckRule>();

        public sealed class DuckRule
        {
            public Bus? target;
            public float duckTo = 0.3f;
            public float attackSeconds = 0.08f;
            public float holdSeconds = 0.2f;
            public float releaseSeconds = 0.6f;
        }

        private readonly record struct Duck(string? Target, float Gain, float Attack, float Hold, float Release)
        {
            internal Duck(DuckRule r) : this(r.target?.id, r.duckTo, r.attackSeconds, r.holdSeconds, r.releaseSeconds) { }
        }
        private readonly record struct Definition(string Id, string? Parent, float? Volume, bool Bypass);
        private Definition? _defined;
        private Duck[] _ducks = Array.Empty<Duck>();

        private bool Matches(Definition definition)
        {
            if (_epoch != Native.Epoch || _defined != definition || _ducks.Length != duckRules.Length) return false;
            for (int i = 0; i < _ducks.Length; ++i)
                if (_ducks[i] != new Duck(duckRules[i])) return false;
            return true;
        }

        internal uint Define(int depth = 0)
        {
            if (!Native.Ready || depth > 64) return 0;
            parent?.Define(depth + 1);
            var definition = new Definition(id, parent?.id, _volume, bypassWindow);
            if (Matches(definition)) return _id;
            using var n = new Utf8(id, stackalloc byte[128]);
            uint bus = Engine.Api->audio_bus_find(n.Ptr, n.Length);
            bool sameBus = _epoch == Native.Epoch && _defined?.Id == id;
            bool clearRouting = sameBus && (_defined?.Parent != null || _ducks.Length > 0);
            if (bus != uint.MaxValue && parent == null && duckRules.Length == 0 && !clearRouting)
            {
                if (_volume is float gain) Engine.Api->audio_bus_set(bus, Abi.JAGE_AUDIO_BUS_VOLUME, gain);
            }
            else
            {
                using var p = new Utf8(parent?.id ?? "", stackalloc byte[128]);
                float gain = _volume ?? (bus == uint.MaxValue ? 1 : AudioBuses.GetVolume(bus));
                bus = Engine.Api->audio_bus(n.Ptr, n.Length, p.Ptr, p.Length, gain);
            }
            if ((bypassWindow || (sameBus && _defined?.Bypass == true)) && (bus != 0 || id == "master"))
                Engine.Api->audio_bus_set(bus, Abi.JAGE_AUDIO_BUS_BYPASS_WINDOW, bypassWindow ? 1 : 0);
            float* env = stackalloc float[4];
            foreach (var r in duckRules)
            {
                if (r.target == null) continue;
                r.target.Define(depth + 1);
                byte[] t = Encoding.UTF8.GetBytes(r.target.id);
                env[0] = r.duckTo;
                env[1] = r.attackSeconds;
                env[2] = r.holdSeconds;
                env[3] = r.releaseSeconds;
                fixed (byte* tp = t) Engine.Api->audio_bus_duck(bus, tp, (uint)t.Length, env);
            }
            _defined = definition;
            if (_ducks.Length != duckRules.Length) _ducks = new Duck[duckRules.Length];
            for (int i = 0; i < _ducks.Length; ++i) _ducks[i] = new Duck(duckRules[i]);
            _epoch = Native.Epoch;
            _id = bus;
            return bus;
        }
        private uint _id, _epoch;

        /// <summary>Authored gain of the chain from this bus to the root, each node once.</summary>
        public float EffectiveAuthoredVolume()
        {
            float gain = 1;
            var seen = new HashSet<Bus>();
            for (Bus? b = this; b != null && seen.Add(b); b = b.parent) gain *= Math.Clamp(b.volume, 0, 1);
            return gain;
        }
    }

    /// <summary>The bus tree from code: a bus defined ahead of its first voice holds its volumes from that voice's first block.</summary>
    public static unsafe class AudioBuses
    {
        /// <summary>Sends the bus, its parents and its duck targets now; false without audio or without an id. The effects a bus has from the mixer document stay, AudioEffects.Define changes them.</summary>
        public static bool Define(Bus bus)
        {
            if (bus == null || string.IsNullOrEmpty(bus.id) || !Native.Ready) return false;
            bus.Define();
            return Exists(bus.id);
        }
        /// <summary>The master is always there.</summary>
        public static bool Exists(string id)
        {
            if (string.IsNullOrEmpty(id) || !Native.Ready) return false;
            using var n = new Utf8(id, stackalloc byte[128]);
            return Engine.Api->audio_bus_find(n.Ptr, n.Length) != 0xFFFFFFFFu;
        }
        /// <summary>Current live bus volume (NaN when unavailable or unknown).</summary>
        public static float GetVolume(Bus bus) => bus == null ? float.NaN : GetVolume(bus.Define());
        public static float GetVolume(uint busId)
        {
            if (!Native.Ready) return float.NaN;
            float v = 0;
            return Engine.Api->audio_bus_get(busId, Abi.JAGE_AUDIO_BUS_VOLUME, &v) != 0 ? v : float.NaN;
        }
    }

    /// <summary>One playable sound: weighted variations routed into a bus, with spatial, retrigger, voice-limit and occlusion behaviour.</summary>
    public sealed unsafe class SoundGroup
    {
        public sealed class Variation
        {
            public AudioClip? clip;
            public float weight = 1;
            public Vec2 pitchRange = new(1, 1);
            public Vec2 volumeRange = new(1, 1);
        }

        public string id = "";
        public string Name { get; set; } = "";
        public Bus? bus;
        /// <summary>Relative loudness in dB (-160 to 160). Leave unset to bypass the window.</summary>
        public float? loudnessDb;
        public Variation[] variations = Array.Empty<Variation>();
        public bool loop;
        public SpatialMode spatial = SpatialMode.ThreeD;
        public int priority = 128;
        public float minRetriggerSeconds;
        public float minDistance = 1;
        public float maxDistance = 25;
        public RolloffMode rolloff = RolloffMode.Logarithmic;
        public float dopplerLevel;
        public float spread;
        public int voiceLimit = 8;
        public VoiceStealing stealing = VoiceStealing.Oldest;
        public bool occludable = true;
        public float occludedLowPassHz = 1200;
        public float occludedVolume = 0.6f;
        /// <summary>the group's volume and pitch as curves over a parameter (weather.rain, a game parameter), evaluated per mixer block</summary>
        public ParameterCurve? volumeCurve;
        public ParameterCurve? pitchCurve;

        /// <summary>weight-proportional pick from a 0..1 roll; clip-less and zero-weight entries never win while another can</summary>
        public Variation? PickVariation(float roll)
        {
            float total = 0;
            foreach (var v in variations) if (v?.clip != null) total += Math.Max(0, v.weight);
            if (total <= 0) return null;
            float target = Math.Clamp(roll, 0, 1) * total, acc = 0;
            Variation? last = null;
            foreach (var v in variations)
            {
                if (v?.clip == null || v.weight <= 0) continue;
                last = v;
                acc += v.weight;
                if (target < acc) return v;
            }
            return last;
        }

        private readonly record struct Definition(string Id, string? Bus, float? Loudness, bool Loop, SpatialMode Spatial,
            int Priority, float Interval, float Near, float Far, RolloffMode Rolloff, float Doppler, float Spread, int Limit,
            VoiceStealing Stealing, bool Occludable, float LowPass, float Occluded);
        private readonly record struct Pick(ulong Handle, float Weight, float PitchMin, float PitchMax, float GainMin, float GainMax)
        {
            internal static Pick Of(Variation? v) => v?.clip == null ? default :
                new(v.clip.Handle, v.weight, v.pitchRange.x, v.pitchRange.y, v.volumeRange.x, v.volumeRange.y);
        }
        private readonly struct Curve
        {
            private readonly string? _parameter;
            private readonly Vec2[]? _points;
            internal Curve(ParameterCurve? curve)
            {
                if (curve?.Bound != true) return;
                _parameter = curve.parameter;
                _points = (Vec2[])curve.points.Clone();
            }
            internal bool Matches(ParameterCurve? curve)
            {
                if (curve?.Bound != true) return _points == null;
                if (_parameter != curve.parameter || _points == null || _points.Length != curve.points.Length) return false;
                for (int i = 0; i < _points.Length; ++i)
                    if (_points[i].x != curve.points[i].x || _points[i].y != curve.points[i].y) return false;
                return true;
            }
        }
        private Definition _defined;
        private Pick[] _picks = Array.Empty<Pick>();
        private Curve _volumeCurve, _pitchCurve;
        private bool Matches(Definition definition)
        {
            if (EngineId == 0 || _defined != definition || variations.Length != _picks.Length ||
                !_volumeCurve.Matches(volumeCurve) || !_pitchCurve.Matches(pitchCurve)) return false;
            for (int i = 0; i < _picks.Length; ++i)
                if (_picks[i] != Pick.Of(variations[i])) return false;
            return true;
        }
        private uint _id, _epoch;
        // The engine group this object last defined; 0 when it defined none or the engine was reset since.
        internal uint EngineId => _epoch == Native.Epoch ? _id : 0;
        /// <summary>Define or refresh this group before PlaySurface, without starting a voice.</summary>
        public bool Prepare() => Define() != 0;
        internal uint Define()
        {
            if (!Native.Ready) return 0;
            bus?.Define();
            var definition = new Definition(string.IsNullOrEmpty(id) ? Name : id, bus?.id, loudnessDb, loop, spatial,
                priority, minRetriggerSeconds, minDistance, maxDistance, rolloff, dopplerLevel, spread, voiceLimit,
                stealing, occludable, occludedLowPassHz, occludedVolume);
            if (Matches(definition)) return _id;
            var j = new StringBuilder("{\"id\":").Append(Native.Q(string.IsNullOrEmpty(id) ? Name : id)).Append(",\"bus\":").Append(Native.Q(bus?.id ?? ""));
            if (loudnessDb is float db) j.Append(",\"loudness_db\":").Append(Native.F(db));
            j.Append(",\"variations\":[");
            bool first = true;
            foreach (var v in variations)
            {
                if (v?.clip == null || v.clip.Handle == 0) continue;
                if (!first) j.Append(',');
                first = false;
                j.Append("{\"clip\":\"handle:").Append(v.clip.Handle.ToString(CultureInfo.InvariantCulture)).Append("\",\"weight\":").Append(Native.F(v.weight));
                j.Append(",\"pitch\":[").Append(Native.F(v.pitchRange.x)).Append(',').Append(Native.F(v.pitchRange.y)).Append(']');
                j.Append(",\"volume\":[").Append(Native.F(v.volumeRange.x)).Append(',').Append(Native.F(v.volumeRange.y)).Append("]}");
            }
            j.Append("],\"loop\":").Append(loop ? "true" : "false").Append(",\"spatial\":").Append(spatial == SpatialMode.TwoD ? "\"TwoD\"" : "\"ThreeD\"");
            j.Append(",\"priority\":").Append(priority).Append(",\"min_retrigger\":").Append(Native.F(minRetriggerSeconds));
            j.Append(",\"min_distance\":").Append(Native.F(minDistance)).Append(",\"max_distance\":").Append(Native.F(maxDistance));
            j.Append(",\"rolloff\":").Append(Native.Q(rolloff.ToString())).Append(",\"doppler\":").Append(Native.F(dopplerLevel)).Append(",\"spread\":").Append(Native.F(spread));
            j.Append(",\"voice_limit\":").Append(voiceLimit).Append(",\"stealing\":").Append(Native.Q(stealing.ToString()));
            j.Append(",\"occludable\":").Append(occludable ? "true" : "false").Append(",\"occluded_lowpass_hz\":").Append(Native.F(occludedLowPassHz)).Append(",\"occluded_volume\":").Append(Native.F(occludedVolume));
            if (volumeCurve?.Bound == true) j.Append(",\"volume_curve\":").Append(volumeCurve.Json());
            if (pitchCurve?.Bound == true) j.Append(",\"pitch_curve\":").Append(pitchCurve.Json());
            j.Append('}');
            string doc = j.ToString();
            using var t = new Utf8(doc, stackalloc byte[512]);
            _id = Engine.Api->audio_group(t.Ptr, t.Length);
            _defined = definition;
            if (_picks.Length != variations.Length) _picks = new Pick[variations.Length];
            for (int i = 0; i < _picks.Length; ++i) _picks[i] = Pick.Of(variations[i]);
            _volumeCurve = new Curve(volumeCurve);
            _pitchCurve = new Curve(pitchCurve);
            _epoch = Native.Epoch;
            return _id;
        }
    }

    /// <summary>A project cue number (zero means absent) and its linear gain.</summary>
    public readonly struct SurfaceCue
    {
        public readonly uint Id;
        public readonly float Gain;
        public SurfaceCue(uint id, float gain = 1) { Id = id; Gain = gain; }
    }

    /// <summary>One surface at moisture 0, 0.5 and 1. Omit Damp to blend Dry directly into Wet.</summary>
    public readonly struct SurfaceProfile
    {
        public readonly SurfaceCue Dry, Damp, Wet;
        public SurfaceProfile(SurfaceCue dry, SurfaceCue damp = default, SurfaceCue wet = default)
        { Dry = dry; Damp = damp; Wet = wet; }
        internal bool Empty => Dry.Id == 0 && Damp.Id == 0 && Wet.Id == 0;
    }

    /// <summary>Contact sounds on terrain, a placed material or a custom set of weighted surfaces (manual 30).</summary>
    public static unsafe class SurfaceAudio
    {
        public const int MaxVoices = 8;

        /// <summary>Absolute world XZ. A hole or unavailable tile returns zero. Fallback covers an unmapped layer on a hit.</summary>
        public static int MixTerrain(double x, double z, ReadOnlySpan<SurfaceProfile> byLayer, float moisture,
                                     Span<SurfaceCue> output, SurfaceProfile fallback = default)
        {
            if (!Engine.Attached) return 0;
            byte* layers = stackalloc byte[4];
            float* weights = stackalloc float[4];
            int n = (int)Engine.Api->terrain_contact(x, z, layers, weights);
            if (n <= 0 || n > 4) return 0;
            Span<SurfaceProfile> profiles = stackalloc SurfaceProfile[n];
            for (int i = 0; i < n; ++i)
            {
                int index = layers[i];
                profiles[i] = index < byLayer.Length && !byLayer[index].Empty ? byLayer[index] : fallback;
            }
            return Mix(profiles, new ReadOnlySpan<float>(weights, n), moisture, output);
        }

        public static int MixMaterial(SurfaceProfile material, float moisture, Span<SurfaceCue> output) =>
            Mix(stackalloc SurfaceProfile[] { material }, stackalloc float[] { 1 }, moisture, output);

        /// <summary>One to four matching profiles and weights. Supply MaxVoices slots. Only the returned prefix is written.</summary>
        public static int Mix(ReadOnlySpan<SurfaceProfile> profiles, ReadOnlySpan<float> weights, float moisture, Span<SurfaceCue> output)
        {
            int n = profiles.Length;
            if (!Engine.Attached || n < 1 || n > 4 || weights.Length != n || output.Length < MaxVoices) return 0;
            uint* cues = stackalloc uint[12];
            float* gains = stackalloc float[12];
            for (int i = 0; i < n; ++i)
            {
                var p = profiles[i];
                cues[3 * i] = p.Dry.Id; cues[3 * i + 1] = p.Damp.Id; cues[3 * i + 2] = p.Wet.Id;
                gains[3 * i] = p.Dry.Gain; gains[3 * i + 1] = p.Damp.Gain; gains[3 * i + 2] = p.Wet.Gain;
            }
            uint* ids = stackalloc uint[MaxVoices];
            float* levels = stackalloc float[MaxVoices];
            fixed (float* w = weights)
            {
                int count = (int)Engine.Api->audio_surface_mix((uint)n, w, cues, gains, moisture, ids, levels);
                for (int i = 0; i < count; ++i) output[i] = new SurfaceCue(ids[i], levels[i]);
                return count;
            }
        }
    }

    /// <summary>The kinds of surface events a surface table maps to sound groups (manual 30).</summary>
    public enum SurfaceKind : uint { FootstepWalk = 0, FootstepRun = 1, Land = 2, Impact = 3, Slide = 4 }

    /// <summary>A surface under a point (SurfaceSounds.ContactAt): its interned name and its weight in the blend.</summary>
    public readonly struct SurfaceWeight
    {
        /// <summary>The surface's interned name, as a physics material's surface names it.</summary>
        public readonly StringId Surface;
        /// <summary>Its share of the blend, the weights of a contact adding up to 1 on terrain.</summary>
        public readonly float Weight;
        /// <summary>A surface and its weight.</summary>
        public SurfaceWeight(StringId surface, float weight) { Surface = surface; Weight = weight; }
        /// <summary>The surface's name as text.</summary>
        public string Name => EngineMemory.Text(Surface) ?? "";
    }

    /// <summary>The project's surface table and its events (manual 30): the engine raises steps, landings, impacts and slides for entities with SurfaceFootsteps; game code raises any kind here, for World.Default's audio.surfaces frame.</summary>
    public static unsafe class SurfaceSounds
    {
        /// <summary>Loads a surface table asset; the default loads the project's assets/audio/main.surfacetable.json. False when it did not load (the reason is logged).</summary>
        public static bool Load(Jage.AssetRef table = default) => Native.Ready && Engine.Api->audio_surface_load(table.id) != 0;

        /// <summary>Raises an event of a kind on a named surface (empty: the table's default) at a position. Strength is a speed in m/s for a kind with a range in the table's kinds, else the volume; moisture 0 dry to 1 wet, below 0 the value of Moisture.</summary>
        public static bool Play(SurfaceKind kind, string surface, Vec3 position, float strength = 1, float moisture = -1)
        {
            if (!Native.Ready) return false;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            using var t = new Utf8(surface ?? "", stackalloc byte[128]);
            return Engine.Api->audio_surface_play(World.Default.Checked, (uint)kind, t.Ptr, t.Length, p, strength, moisture) != 0;
        }

        /// <summary>Raises an event on the material under a physics hit (a projectile's impact), at the hit's point.</summary>
        public static bool Play(SurfaceKind kind, in Jage.Physics.Hit hit, float strength = 1, float moisture = -1)
        {
            if (!Native.Ready) return false;
            fixed (Jage.Physics.Hit* h = &hit)
                return Engine.Api->audio_surface_play_hit(World.Default.Checked, (uint)kind, (JagePhysicsHit*)h, strength, moisture) != 0;
        }

        /// <summary>The surfaces under a point with their weights: a ray down, a terrain quad's blend of layer materials. Returns how many, up to four.</summary>
        public static int ContactAt(Vec3 position, Span<SurfaceWeight> output)
        {
            if (!Native.Ready || World.Default.Handle == null) return 0;
            ulong* ids = stackalloc ulong[4];
            float* weights = stackalloc float[4];
            int n = (int)Engine.Api->audio_surface_contact_at(World.Default.Checked, position.x, position.y, position.z, ids, weights, 4);
            for (int i = 0; i < n && i < 4 && i < output.Length; ++i) output[i] = new SurfaceWeight(new StringId { hash = ids[i] }, weights[i]);
            return Math.Min(n, 4);
        }

        /// <summary>The surface ids of the loaded project table.</summary>
        public static string[] Surfaces
        {
            get
            {
                if (!Native.Ready) return Array.Empty<string>();
                using var doc = JsonDocument.Parse(NativeText.Read(Engine.Api->audio_surface_list_snapshot));
                var list = new List<string>();
                foreach (var e in doc.RootElement.EnumerateArray()) list.Add(e.GetString() ?? "");
                return list.ToArray();
            }
        }

        /// <summary>The moisture the engine's own events play at, 0 dry to 1 wet; 0 until the game sets it (the engine derives none, as the weather does not decide it).</summary>
        public static float Moisture
        {
            get => Native.Ready ? Engine.Api->audio_surface_moisture_get() : 0;
            set { if (Native.Ready) Engine.Api->audio_surface_moisture_set(value); }
        }
    }

    /// <summary>A playing voice; its state is the engine's, read on access.</summary>
    public sealed unsafe class AudioVoice
    {
        internal readonly ulong Handle;
        public SoundGroup? Group { get; }
        internal AudioVoice(ulong handle, SoundGroup? group) { Handle = handle; Group = group; }
        private double Get(uint what) => Engine.Attached ? Engine.Api->audio_voice_get(Handle, what) : 0;
        private void Set(uint what, float v) { if (Engine.Attached) Engine.Api->audio_voice_set(Handle, what, &v); }
        /// <summary>How many times this generator ran out of samples. Zero for clips and recycled voices.</summary>
        public ulong StreamUnderruns => Engine.Attached ? Engine.Api->audio_stream_underruns(Handle) : 0;
        public bool IsActive => Get(Abi.JAGE_AUDIO_VOICE_ACTIVE) != 0;
        public bool Virtualized => Get(Abi.JAGE_AUDIO_VOICE_VIRTUAL) != 0;
        public float CurrentGain => (float)Get(Abi.JAGE_AUDIO_VOICE_GAIN);
        public float StartedAt => (float)Get(Abi.JAGE_AUDIO_VOICE_STARTED);
        public double StartedAtExact => Get(Abi.JAGE_AUDIO_VOICE_STARTED);  // AudioEngine.Time when it started, exact after days
        public float OcclusionClarity => (float)Get(Abi.JAGE_AUDIO_VOICE_CLARITY);
        public float Time { get => (float)Get(Abi.JAGE_AUDIO_VOICE_TIME); set => Set(Abi.JAGE_AUDIO_SET_SEEK, value); }
        public float Pitch => (float)Get(Abi.JAGE_AUDIO_VOICE_PITCH);
        public float VolumeScale { get => (float)Get(Abi.JAGE_AUDIO_VOICE_VOLUME_SCALE); set => Set(Abi.JAGE_AUDIO_SET_VOLUME_SCALE, value); }
        public float PitchScale { get => (float)Get(Abi.JAGE_AUDIO_VOICE_PITCH_SCALE); set => Set(Abi.JAGE_AUDIO_SET_PITCH_SCALE, value); }
        public Vec3 Position { set { if (Engine.Attached) { float* p = stackalloc float[3] { value.x, value.y, value.z }; Engine.Api->audio_voice_set(Handle, Abi.JAGE_AUDIO_SET_POSITION, p); } } }
        public void Stop() { if (Engine.Attached) Engine.Api->audio_voice_set(Handle, Abi.JAGE_AUDIO_SET_STOP, null); }
    }

    /// <summary>The playback core: groups by reference or id, the pooled voices, the global voice cap.</summary>
    public sealed unsafe class AudioDirector
    {
        public static AudioDirector? Instance { get; private set; }
        private readonly Dictionary<string, SoundGroup> _groups = new();
        private Func<float>? _roll;
        public static AudioDirector EnsureExists() => Instance ??= new AudioDirector();
        public static void Destroy() { Instance?.StopAll(); Instance = null; }

        public int maxVoices
        {
            get => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_MAX_VOICES, 0);
            set => Native.Control(Abi.JAGE_AUDIO_CONTROL_MAX_VOICES, value);
        }
        /// <summary>a roll source for tests: the engine takes its value for every variation, pitch and volume pick of a play</summary>
        public void SetRollSource([CalledPerFrame] Func<float>? roll) { _roll = roll; if (roll == null) Native.Control(Abi.JAGE_AUDIO_CONTROL_ROLL, -1); }
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            AudioStreams.DropGameHandlers(owner);
            if (Instance?._roll is not { } roll) return;
            var kept = GameHandlers.Drop(roll, owner);
            if (!ReferenceEquals(kept, roll)) Instance.SetRollSource(kept);
        }
        public void RegisterGroups(IEnumerable<SoundGroup>? groups)
        {
            if (groups == null) return;
            foreach (var g in groups) if (g != null && !string.IsNullOrEmpty(g.id)) _groups[g.id] = g;
        }
        public SoundGroup? FindGroup(string id) => !string.IsNullOrEmpty(id) && _groups.TryGetValue(id, out var g) ? g : null;
        public AudioVoice? Play(SoundGroup? group) => Play(group, default, 1, 1, false);
        public AudioVoice? Play(SoundGroup? group, Vec3 position) => Play(group, position, 1, 1, true);
        public AudioVoice? Play(SoundGroup? group, Vec3 position, float volumeScale, float pitchScale) => Play(group, position, volumeScale, pitchScale, true);
        private readonly HashSet<string> _missing = new();
        /// <summary>Play a registered group or a project sound group by its document id. An unknown id warns once and returns null.</summary>
        public AudioVoice? PlayById(string id, Vec3 position)
        {
            if (FindGroup(id) is { } group) return Play(group, position);
            if (!Native.Ready) return null;
            using var name = new Utf8(id, stackalloc byte[256]);
            uint found = Engine.Api->audio_group_find(name.Ptr, name.Length);
            if (found == 0)
            {
                if (_missing.Add(id)) Log.Warning("audio", $"Unknown sound group '{id}'");
                return null;
            }
            ulong handle = Start(found, position, 1, 1, true);
            return handle == 0 ? null : new AudioVoice(handle, null);
        }

        /// <summary>Play without taking a voice handle. An unchanged group allocates no managed memory.</summary>
        public void PlayOnce(SoundGroup? group, Vec3 position) => Start(group?.Define() ?? 0, position, 1, 1, true);

        private AudioVoice? Play(SoundGroup? group, Vec3 position, float volumeScale, float pitchScale, bool positioned)
        {
            ulong handle = Start(group?.Define() ?? 0, position, volumeScale, pitchScale, positioned);
            return handle == 0 ? null : new AudioVoice(handle, group);
        }

        private ulong Start(uint id, Vec3 position, float volumeScale, float pitchScale, bool positioned)
        {
            if (id == 0) return 0;
            if (_roll is { } roll)
            {
                float sample;
                using (GameHandlers.Scope(roll)) sample = roll();
                Native.Control(Abi.JAGE_AUDIO_CONTROL_ROLL, Math.Clamp(sample, 0, 1));
            }
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            return Engine.Api->audio_play(id, positioned ? p : null, volumeScale, pitchScale);
        }

        /// <summary>Play one-shots from a mixed prefix. Cue ids index groups, with slot zero unused. TwoD groups ignore position. Returns voices started.</summary>
        public int PlaySurface(ReadOnlySpan<SurfaceCue> mix, ReadOnlySpan<SoundGroup?> groups, Vec3 position,
                               float volumeScale = 1, float pitchScale = 1)
        {
            if (mix.Length > SurfaceAudio.MaxVoices || !Native.Ready || !float.IsFinite(volumeScale) || volumeScale <= 0 ||
                !float.IsFinite(pitchScale) || pitchScale <= 0) return 0;
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            int started = 0;
            foreach (var cue in mix)
            {
                float gain = cue.Gain * volumeScale;
                if (cue.Id == 0 || cue.Id >= groups.Length || !float.IsFinite(gain) || gain <= 0) continue;
                var group = groups[(int)cue.Id];
                if (group == null || group.loop) continue;
                uint id = group.EngineId;
                if (id == 0) id = group.Define();
                if (id == 0) continue;
                if (_roll is { } roll)
                {
                    float sample;
                    using (GameHandlers.Scope(roll)) sample = roll();
                    Native.Control(Abi.JAGE_AUDIO_CONTROL_ROLL, Math.Clamp(sample, 0, 1));
                }
                if (Engine.Api->audio_play(id, p, gain, pitchScale) != 0) ++started;
            }
            return started;
        }

        public void StopAll() => Native.Control(Abi.JAGE_AUDIO_CONTROL_STOP_ALL);
        /// <summary>Stops every voice of the engine group this object last defined, with the stop's fade; the number stopped, presentation state.</summary>
        public int StopGroup(SoundGroup? group) => group == null || group.EngineId == 0 ? 0 : (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_STOP_GROUP, group.EngineId);
        public int ActiveVoiceCount(SoundGroup group) => group == null ? 0 : (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_GROUP_VOICES, group.Define());
        public int PoolSize => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_POOL);
    }

    /// <summary>The player's volume per bus id (settings menus write here), on top of the authored tree.</summary>
    public static unsafe class AudioSettings
    {
        private static ulong _serial;
        [CalledPerEvent] public static event Action? Changed;
        internal static void DropGameHandlers(AssemblyLoadContext? owner) => Changed = GameHandlers.Drop(Changed, owner);
        /// <summary>Set the live mix window. Rise and fall are seconds per height. A zero rise catches a blast at once.</summary>
        public static bool SetLoudnessWindow(bool enabled, float heightDb = 40, float rise = 0, float fall = 1)
        {
            if (!Native.Ready || !(heightDb >= 1 && heightDb <= 160 && rise >= 0 && rise <= 60 && fall >= 0 && fall <= 60)) return false;
            string json = "{\"loudness_window\":{\"enabled\":" + (enabled ? "true" : "false") + ",\"height_db\":" + Native.F(heightDb)
                + ",\"rise\":" + Native.F(rise) + ",\"fall\":" + Native.F(fall) + "}}";
            using var text = new Utf8(json, stackalloc byte[192]);
            return Engine.Api->audio_mixer(text.Ptr, text.Length) != 0;
        }

        public static void SetUserVolume(string busId, float volume)
        {
            if (string.IsNullOrEmpty(busId) || !Engine.Attached) return;
            using var n = new Utf8(busId, stackalloc byte[128]);
            Engine.Api->audio_user_volume(n.Ptr, n.Length, Math.Clamp(volume, 0, 1));
            GameHandlers.Invoke(Changed);
        }
        public static float GetUserVolume(string busId)
        {
            if (string.IsNullOrEmpty(busId) || !Engine.Attached) return 1;
            using var n = new Utf8(busId, stackalloc byte[128]);
            return Engine.Api->audio_user_volume(n.Ptr, n.Length, -1);
        }
        public static float ChainUserVolume(Bus? bus)
        {
            float gain = 1;
            var seen = new HashSet<Bus>();
            for (Bus? b = bus; b != null && seen.Add(b); b = b.parent) gain *= GetUserVolume(b.id);
            return gain;
        }
        public static void Reset() { Native.Control(Abi.JAGE_AUDIO_CONTROL_RESET_USER); GameHandlers.Invoke(Changed); }
        /// <summary>the user volumes changed outside this surface (a script of another unit, the editor): Changed fires on the next read</summary>
        public static bool Poll()
        {
            ulong s = (ulong)Native.Control(Abi.JAGE_AUDIO_CONTROL_USER_SERIAL);
            if (s == _serial) return false;
            _serial = s;
            GameHandlers.Invoke(Changed);
            return true;
        }
        public static double dspTime => Native.Control(Abi.JAGE_AUDIO_CONTROL_DSP_TIME);
        public static int outputSampleRate => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_RATE);
        /// <summary>The mixer's channels: 1, 2, 4, 6 (5.1) or 8 (7.1), from settings.audio.speaker_layout or the endpoint; 0 while no output runs</summary>
        public static int outputChannels => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_CHANNELS);
        /// <summary>The voices the object renderer plays at once (settings.audio.object_audio), 0 without one; ObjectVoices are the ones it plays now</summary>
        public static int ObjectPlaces => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_OBJECT_PLACES);
        public static int ObjectVoices => (int)Native.Control(Abi.JAGE_AUDIO_CONTROL_OBJECTS);
        /// <summary>Turns the sound field with the head (manual 30): the head's rotation and its place in metres in the AudioListener's frame. inListener: the listener's entity carries the pose already, as a headset's camera does, and only 5.1 and 7.1 clips turn.</summary>
        public static void SetHeadPose(Quat rotation, Vec3 position = default, bool inListener = false)
        {
            if (!Engine.Attached) return;
            float* p = stackalloc float[7] { rotation.x, rotation.y, rotation.z, rotation.w, position.x, position.y, position.z };
            Engine.Api->audio_head_pose(p, inListener ? 1 : 0);
        }
        public static void ClearHeadPose() { if (Engine.Attached) Engine.Api->audio_head_pose(null, 0); }
        public static bool HeadTracked => Native.Control(Abi.JAGE_AUDIO_CONTROL_HEAD_TRACKED) != 0;
        public static bool Paused { get => Native.Control(Abi.JAGE_AUDIO_CONTROL_PAUSE, -1) != 0; set => Native.Control(Abi.JAGE_AUDIO_CONTROL_PAUSE, value ? 1 : 0); }
        /// <summary>Global listener volume multiplier (0 to 1), combined with the active AudioListener component volume without overwriting it.</summary>
        public static float ListenerVolume { get => (float)Native.Control(Abi.JAGE_AUDIO_CONTROL_LISTENER_VOLUME, -1); set => Native.Control(Abi.JAGE_AUDIO_CONTROL_LISTENER_VOLUME, Math.Clamp(value, 0, 1)); }
    }

    /// <summary>A piecewise-linear curve over a parameter: up to 8 points in order of x, held at the ends.</summary>
    public sealed class ParameterCurve
    {
        public string parameter = "";
        public Vec2[] points = Array.Empty<Vec2>();
        public ParameterCurve() { }
        public ParameterCurve(string parameter, params Vec2[] points) { this.parameter = parameter; this.points = points; }
        public bool Bound => !string.IsNullOrEmpty(parameter) && points.Length > 0;
        public float Evaluate(float x)
        {
            if (points.Length == 0) return 1;
            if (float.IsNaN(x) || x <= points[0].x) return points[0].y;
            for (int i = 1; i < points.Length; ++i)
                if (x < points[i].x)
                {
                    float span = points[i].x - points[i - 1].x;
                    return span > 0 ? points[i - 1].y + (points[i].y - points[i - 1].y) * ((x - points[i - 1].x) / span) : points[i].y;
                }
            return points[^1].y;
        }
        internal string Json()
        {
            var j = new StringBuilder("{\"parameter\":").Append(Native.Q(parameter)).Append(",\"points\":[");
            for (int i = 0; i < points.Length; ++i) j.Append(i == 0 ? "[" : ",[").Append(Native.F(points[i].x)).Append(',').Append(Native.F(points[i].y)).Append(']');
            return j.Append("]}").ToString();
        }
    }

    /// <summary>The audio parameters (manual 30, "Parameters"): the weather's seven at the listener and the game's, each ramped to per block.</summary>
    public static unsafe class AudioParameters
    {
        public const string WeatherRain = "weather.rain", WeatherWind = "weather.wind", WeatherGust = "weather.gust", WeatherFog = "weather.fog";
        public const string SeaWaveHeight = "sea.wave_height", SeaSurface = "sea.surface", SeaBreaking = "sea.breaking";
        /// <summary>a game parameter with its range and default; false when refused (64 parameters, a weather parameter's range)</summary>
        public static bool Define(string name, float min, float max, float value = 0)
        {
            if (string.IsNullOrEmpty(name) || !Native.Ready) return false;
            using var n = new Utf8(name, stackalloc byte[128]);
            return Engine.Api->audio_parameter_define(n.Ptr, n.Length, min, max, value) >= 0;
        }
        /// <summary>the target, clamped to the range, reached seconds from now on the mixer's clock (0: by the next block's end)</summary>
        public static bool Set(string name, float value, float seconds = 0)
        {
            if (string.IsNullOrEmpty(name) || !Native.Ready) return false;
            using var n = new Utf8(name, stackalloc byte[128]);
            return Engine.Api->audio_parameter_set(n.Ptr, n.Length, value, seconds) != 0;
        }
        private static double Read(string name, uint what)
        {
            if (string.IsNullOrEmpty(name) || !Native.Ready) return double.NaN;
            using var n = new Utf8(name, stackalloc byte[128]);
            return Engine.Api->audio_parameter_get(n.Ptr, n.Length, what);
        }
        public static bool Exists(string name) => !double.IsNaN(Read(name, Abi.JAGE_AUDIO_PARAM_VALUE));
        /// <summary>the last target set; NaN when unknown</summary>
        public static float Get(string name) => (float)Read(name, Abi.JAGE_AUDIO_PARAM_VALUE);
        /// <summary>where the mixer's ramp stood at its last block</summary>
        public static float Mixer(string name) => (float)Read(name, Abi.JAGE_AUDIO_PARAM_MIXER);
        public static Vec2 Range(string name) => new((float)Read(name, Abi.JAGE_AUDIO_PARAM_MIN), (float)Read(name, Abi.JAGE_AUDIO_PARAM_MAX));
        public static float Default(string name) => (float)Read(name, Abi.JAGE_AUDIO_PARAM_DEFAULT);
        /// <summary>every parameter as a JSON array of name, min, max, default, value, mixer, weather</summary>
        public static string List()
        {
            if (!Native.Ready) return "[]";
            return NativeText.Read(Engine.Api->audio_parameters_snapshot);
        }
    }

    /// <summary>One piece of music as layered stems that start on one mixer frame and loop together.</summary>
    public sealed unsafe class MusicTrack
    {
        public sealed class Stem
        {
            public AudioClip? clip;
            public string stemId = "";
            public bool startAudible = true;
            public float volume = 1;
            /// <summary>a gain factor over an audio parameter: the stem fades with the parameter, per mixer block</summary>
            public ParameterCurve? volumeCurve;
        }
        /// <summary>the tempo from a bar on; bpm counts the beats a bar has (6/8: six at the eighths' tempo)</summary>
        public readonly record struct TempoChange(int Bar, double Bpm, int Beats = 4);
        /// <summary>a named place: a beat of a bar, or with Bar 0 the seconds into the clip</summary>
        public readonly record struct Marker(string Name, int Bar, double Beat = 1, double Seconds = 0);
        public string id = "";
        public string Name { get; set; } = "";
        public Bus? bus;
        public Stem[] stems = Array.Empty<Stem>();
        /// <summary>by bar, the first from bar 1; empty: the track has no bars</summary>
        public TempoChange[] tempo = Array.Empty<TempoChange>();
        /// <summary>seconds into the clip where bar 1 begins</summary>
        public double offset;
        public Marker[] markers = Array.Empty<Marker>();
        public Stem? FindStem(string stemId) { foreach (var s in stems) if (s != null && s.stemId == stemId) return s; return null; }

        private string? _defined;
        private uint _id, _epoch;
        internal uint Define()
        {
            if (!Native.Ready) return 0;
            if (_epoch != Native.Epoch) { _defined = null; _id = 0; }
            bus?.Define();
            var j = new StringBuilder("{\"id\":").Append(Native.Q(string.IsNullOrEmpty(id) ? Name : id)).Append(",\"bus\":").Append(Native.Q(bus?.id ?? "")).Append(",\"stems\":[");
            bool first = true;
            foreach (var s in stems)
            {
                if (s?.clip == null || s.clip.Handle == 0) continue;
                if (!first) j.Append(',');
                first = false;
                j.Append("{\"id\":").Append(Native.Q(s.stemId)).Append(",\"clip\":\"handle:").Append(s.clip.Handle.ToString(CultureInfo.InvariantCulture)).Append("\",\"start_audible\":").Append(s.startAudible ? "true" : "false").Append(",\"volume\":").Append(Native.F(s.volume));
                if (s.volumeCurve?.Bound == true) j.Append(",\"volume_curve\":").Append(s.volumeCurve.Json());
                j.Append('}');
            }
            j.Append("],\"offset\":").Append(offset.ToString("R", CultureInfo.InvariantCulture)).Append(",\"tempo\":[");
            for (int i = 0; i < tempo.Length; ++i)
                j.Append(i == 0 ? "{\"bar\":" : ",{\"bar\":").Append(tempo[i].Bar.ToString(CultureInfo.InvariantCulture)).Append(",\"bpm\":").Append(tempo[i].Bpm.ToString("R", CultureInfo.InvariantCulture)).Append(",\"beats\":").Append(tempo[i].Beats.ToString(CultureInfo.InvariantCulture)).Append('}');
            j.Append("],\"markers\":[");
            for (int i = 0; i < markers.Length; ++i)
                j.Append(i == 0 ? "{\"name\":" : ",{\"name\":").Append(Native.Q(markers[i].Name)).Append(",\"bar\":").Append(markers[i].Bar.ToString(CultureInfo.InvariantCulture)).Append(",\"beat\":").Append(markers[i].Beat.ToString("R", CultureInfo.InvariantCulture)).Append(",\"seconds\":").Append(markers[i].Seconds.ToString("R", CultureInfo.InvariantCulture)).Append('}');
            string doc = j.Append("]}").ToString();
            if (doc == _defined && _id != 0) return _id;
            using var t = new Utf8(doc, stackalloc byte[512]);
            _id = Engine.Api->audio_track(t.Ptr, t.Length);
            _defined = doc;
            _epoch = Native.Epoch;
            return _id;
        }
    }

    /// <summary>Where a transition or a stinger falls: the next such place of the playing track; End is where its loop begins again.</summary>
    public enum MusicSync { Now = 0, Beat = 1, Bar = 2, Marker = 3, End = 4 }
    public enum MusicCueKind { Beat, Marker, Track }

    /// <summary>A beat, a marker or the begin of a track, about 0.1 s before it sounds: Ahead is the time left, Frame its place on the music's clock.</summary>
    public readonly record struct MusicCue(MusicCueKind Kind, uint Track, int Bar, int Beat, string Marker, ulong Frame, double Ahead)
    {
        public bool IsOf(MusicTrack track) => track != null && track.Define() == Track;
    }

    /// <summary>The music layer: one track at a time, crossfades, transitions on a beat, a bar or a marker, stingers, stem fades, the same gain chain the voices use.</summary>
    public sealed unsafe class MusicPlayer
    {
        public static MusicPlayer? Instance { get; private set; }
        public const double ScheduleLeadSeconds = 0.05;
        private MusicTrack? _current, _next;
        public static MusicPlayer EnsureExists() => Instance ??= new MusicPlayer();
        public static float CrossfadeWeight(float progress) => MathF.Sin(Math.Clamp(progress, 0, 1) * MathF.PI * 0.5f);
        public MusicTrack? CurrentTrack
        {
            get
            {
                uint now = (uint)Music(Abi.JAGE_AUDIO_MUSIC_CURRENT);
                if (_next != null && now == _next.Define()) { _current = _next; _next = null; }
                return _current != null && now == _current.Define() ? _current : null;
            }
        }
        public bool IsFading => Music(Abi.JAGE_AUDIO_MUSIC_FADING) != 0;
        public void PlayTrack(MusicTrack? track, float crossfadeSeconds)
        {
            _current = track;
            _next = null;
            Music(track == null ? Abi.JAGE_AUDIO_MUSIC_STOP : Abi.JAGE_AUDIO_MUSIC_PLAY, null, crossfadeSeconds, 0, track?.Define() ?? 0);
        }
        public void Stop(float fadeSeconds) => PlayTrack(null, fadeSeconds);
        /// <summary>The track changes on the next such place of the playing one, to the sample: its bar 1 falls there. Null: silence from there. The old track fades over
        /// fadeOutSeconds from that place, the new one over fadeInSeconds from its first sample. PlayTrack or another TransitionTo takes the place of one that waits.</summary>
        public bool TransitionTo(MusicTrack? track, MusicSync sync = MusicSync.Bar, float fadeOutSeconds = 0, float fadeInSeconds = 0, string marker = "")
        {
            if (!Native.Ready) return false;
            _ = CurrentTrack;
            uint id = track?.Define() ?? 0;
            if (track != null && id == 0) return false;
            using var m = new Utf8(marker ?? "", stackalloc byte[128]);
            if (Engine.Api->audio_music_transition(id, (uint)sync, m.Ptr, m.Length, fadeOutSeconds, fadeInSeconds) == 0) return false;
            _next = track;
            return true;
        }
        /// <summary>ends a transition that waits; the playing track goes on</summary>
        public void CancelTransition() { _next = null; Music(Abi.JAGE_AUDIO_MUSIC_CANCEL); }
        public bool TransitionWaiting => Music(Abi.JAGE_AUDIO_MUSIC_TRANSITION) != 0;
        /// <summary>seconds until the transition that waits; -1 without one</summary>
        public double TransitionIn => Native.Ready ? Music(Abi.JAGE_AUDIO_MUSIC_UNTIL) : -1;
        /// <summary>a clip once over the music, on the next such place of the playing track; without a bus on the track's</summary>
        public bool PlayStinger(AudioClip clip, MusicSync sync = MusicSync.Beat, float volume = 1, Bus? bus = null, string marker = "") => Sting(clip, sync, volume, bus, marker, 0);
        /// <summary>a clip once over the music on a cue's very frame: from a Cued handler it sounds with the beat or the marker</summary>
        public bool PlayStinger(AudioClip clip, in MusicCue on, float volume = 1, Bus? bus = null) => Sting(clip, MusicSync.Now, volume, bus, "", on.Frame);
        private static bool Sting(AudioClip clip, MusicSync sync, float volume, Bus? bus, string marker, ulong frame)
        {
            if (!Native.Ready || clip == null || clip.Handle == 0) return false;
            bus?.Define();
            using var b = new Utf8(bus?.id ?? "", stackalloc byte[128]);
            using var m = new Utf8(marker ?? "", stackalloc byte[128]);
            return Engine.Api->audio_music_stinger(clip.Handle, b.Ptr, b.Length, volume, (uint)sync, m.Ptr, m.Length, frame) != 0;
        }
        /// <summary>the bar that sounds, from 1; 0 before bar 1 or without a tempo</summary>
        public int Bar => (int)Music(Abi.JAGE_AUDIO_MUSIC_BAR);
        public int Beat => (int)Music(Abi.JAGE_AUDIO_MUSIC_BEAT);
        /// <summary>0 to 1 through the beat</summary>
        public float BeatPhase => (float)Music(Abi.JAGE_AUDIO_MUSIC_PHASE);
        /// <summary>seconds into the playing track's clip</summary>
        public double TrackSeconds => Music(Abi.JAGE_AUDIO_MUSIC_SECONDS);

        /// <summary>Beats, markers and tracks that begin, at the end of the frame that comes about 0.1 s before the sound. They follow the output that plays: none without
        /// one, and their frame differs from run to run, so no rule a replay repeats hangs on them.</summary>
        [CalledPerEvent] public static event Action<MusicCue>? Cued
        {
            add
            {
                if (value == null) return;
                if (_cued == null) Services.FrameEnded += Observe;
                _cued += value;
            }
            remove
            {
                if (value == null) return;
                _cued -= value;
                if (_cued == null) Unobserve();
            }
        }
        private static event Action<MusicCue>? _cued;
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            if (_cued == null) return;
            _cued = GameHandlers.Drop(_cued, owner);
            if (_cued == null) Unobserve();
        }
        private static void Unobserve()
        {
            Services.FrameEnded -= Observe;
            Music(Abi.JAGE_AUDIO_MUSIC_EVENTS, null, 0);
        }
        private static void Observe(float dt)
        {
            _ = dt;
            if (!Native.Ready) return;
            Music(Abi.JAGE_AUDIO_MUSIC_EVENTS, null, 1);
            byte* data = null;
            uint n = Engine.Api->audio_music_events(&data);
            if (NativeText.IsEmptyArray(data, n)) { using var empty = new NativeSnapshot(data); return; }
            using var doc = JsonDocument.Parse(NativeText.Take(data, n));
            foreach (var e in doc.RootElement.EnumerateArray())
            {
                var kind = e.GetProperty("kind").GetString() switch { "marker" => MusicCueKind.Marker, "track" => MusicCueKind.Track, _ => MusicCueKind.Beat };
                _cued?.Invoke(new MusicCue(kind, e.GetProperty("track").GetUInt32(), e.GetProperty("bar").GetInt32(), e.GetProperty("beat").GetInt32(), e.GetProperty("marker").GetString() ?? "", e.GetProperty("frame").GetUInt64(), e.GetProperty("ahead").GetDouble()));
            }
        }
        public void StopImmediate() { _current = _next = null; Music(Abi.JAGE_AUDIO_MUSIC_STOP_NOW); }
        public void SetStemAudible(string stemId, bool audible, float fadeSeconds) => Music(Abi.JAGE_AUDIO_MUSIC_STEM, stemId, audible ? 1 : 0, fadeSeconds);
        public float StemGain(string stemId) => (float)Music(Abi.JAGE_AUDIO_MUSIC_STEM_GAIN, stemId);
        public float StemFade(string stemId) => (float)Music(Abi.JAGE_AUDIO_MUSIC_STEM_FADE, stemId);
        public float StemTime(string stemId) => (float)Music(Abi.JAGE_AUDIO_MUSIC_STEM_TIME, stemId);
        public bool StemPlaying(string stemId) => Music(Abi.JAGE_AUDIO_MUSIC_STEM_PLAYING, stemId) != 0;
        public int ActiveStems => (int)Music(Abi.JAGE_AUDIO_MUSIC_STEMS);

        private static double Music(uint what, string? stem = null, float a = 0, float b = 0, uint track = 0)
        {
            if (!Native.Ready) return 0;
            using var n = new Utf8(stem ?? "", stackalloc byte[128]);
            return Engine.Api->audio_music(what, track, n.Ptr, n.Length, a, b);
        }
    }

    /// <summary>A mixer document (buses, duck rules, snapshots) and its snapshots.</summary>
    public sealed unsafe class AudioMixer
    {
        public string Name { get; set; } = "";
        private readonly Dictionary<string, string> _exposed = new();
        private readonly List<string> _buses = new();
        public static AudioMixer? Load(AssetRef asset)
        {
            string? text = Assets.Text(asset);
            if (text == null || !Native.Ready) return null;
            using var t = new Utf8(text, stackalloc byte[512]);
            if (Engine.Api->audio_mixer(t.Ptr, t.Length) == 0) return null;
            var m = new AudioMixer { Name = Assets.Path(asset) };
            try
            {
                using var doc = JsonDocument.Parse(text);
                if (doc.RootElement.TryGetProperty("buses", out var buses))
                    foreach (var b in buses.EnumerateArray())
                        if (b.TryGetProperty("id", out var id) && id.GetString() is { } s) m._buses.Add(s);
            }
            catch (JsonException) { }
            // exposed parameters: "exposed": {"MusicVolume": "music", ...}
            int at = text.IndexOf("\"exposed\"", StringComparison.Ordinal);
            if (at >= 0)
            {
                int open = text.IndexOf('{', at), close = text.IndexOf('}', open + 1);
                if (open > 0 && close > open)
                    foreach (var pair in text.Substring(open + 1, close - open - 1).Split(','))
                    {
                        var kv = pair.Split(':');
                        if (kv.Length == 2) m._exposed[kv[0].Trim().Trim('"')] = kv[1].Trim().Trim('"');
                    }
            }
            return m;
        }
        public AudioMixerSnapshot FindSnapshot(string snapshotName) => new(snapshotName);
        /// <summary>the buses whose id contains the path (all for an empty path)</summary>
        public AudioMixerGroup[] FindMatchingGroups(string subPath)
        {
            var found = new List<AudioMixerGroup>();
            foreach (var b in _buses)
                if (string.IsNullOrEmpty(subPath) || b.Contains(subPath, StringComparison.OrdinalIgnoreCase)) found.Add(new AudioMixerGroup(b, this));
            return found.ToArray();
        }
        public void TransitionToSnapshots(AudioMixerSnapshot[] snapshots, float[] weights, float timeToReach)
        {
            var names = new StringBuilder();
            foreach (var s in snapshots) names.Append(names.Length == 0 ? "" : "\n").Append(s.Name);
            using var t = new Utf8(names.ToString(), stackalloc byte[256]);
            fixed (float* w = weights) Engine.Api->audio_snapshot(t.Ptr, t.Length, w, (uint)weights.Length, timeToReach);
        }
        /// <summary>an exposed volume parameter in dB onto its bus</summary>
        public bool SetFloat(string parameter, float valueDb)
        {
            if (!_exposed.TryGetValue(parameter, out var bus) || !Native.Ready) return false;
            using var n = new Utf8(bus, stackalloc byte[128]);
            uint id = Engine.Api->audio_bus_find(n.Ptr, n.Length);
            return id != 0xFFFFFFFFu && Engine.Api->audio_bus_set(id, Abi.JAGE_AUDIO_BUS_VOLUME, MathF.Pow(10, valueDb / 20)) != 0;
        }
        /// <summary>Sets a live parameter of a bus's effect (its name in the effect's entry, mix and bypass included), reached after seconds without a chain swap, a switch such as a band's type at once; false when the bus, effect or parameter is unknown.</summary>
        public static bool SetEffect(string bus, string effect, string parameter, float value, float seconds = 0)
        {
            if (!Native.Ready) return false;
            using var b = new Utf8(bus, stackalloc byte[128]);
            uint id = Engine.Api->audio_bus_find(b.Ptr, b.Length);
            if (id == 0xFFFFFFFFu) return false;
            using var e = new Utf8(effect, stackalloc byte[128]);
            using var p = new Utf8(parameter, stackalloc byte[64]);
            return Engine.Api->audio_effect_set(id, e.Ptr, e.Length, p.Ptr, p.Length, value, seconds) != 0;
        }
        /// <summary>Reads a bus effect's parameter as the mixer runs it; NaN when the bus, effect or parameter is unknown.</summary>
        public static float GetEffect(string bus, string effect, string parameter)
        {
            if (!Native.Ready) return float.NaN;
            using var b = new Utf8(bus, stackalloc byte[128]);
            uint id = Engine.Api->audio_bus_find(b.Ptr, b.Length);
            if (id == 0xFFFFFFFFu) return float.NaN;
            using var e = new Utf8(effect, stackalloc byte[128]);
            using var p = new Utf8(parameter, stackalloc byte[64]);
            float v = 0;
            return Engine.Api->audio_effect_get(id, e.Ptr, e.Length, p.Ptr, p.Length, &v) != 0 ? v : float.NaN;
        }
    }

    /// <summary>One effect of a chain (manual 30): its id in the chain, its wet share and bypass; the records below are its types.</summary>
    public abstract record AudioEffect(string Id)
    {
        /// <summary>The wet share, 0 dry to 1 wet.</summary>
        public float Mix { get; init; } = 1;
        /// <summary>Passes the signal through unchanged while true.</summary>
        public bool Bypass { get; init; }
        /// <summary>The effect's type name in a document: eq, compressor, echo, distortion, chorus, phaser, reverb or convolution.</summary>
        public abstract string Type { get; }
        /// <summary>Writes the type's own members of the effect's entry.</summary>
        protected abstract void WriteParameters(StringBuilder b);
        /// <summary>The effect's entry of a chain or mixer document as JSON.</summary>
        public string ToJson()
        {
            var b = new StringBuilder("{\"id\":").Append(Native.Q(Id)).Append(",\"type\":").Append(Native.Q(Type));
            WriteParameters(b);
            return b.Append(",\"mix\":").Append(Native.F(Mix)).Append(",\"bypass\":").Append(Bypass ? "true" : "false").Append('}').ToString();
        }
        /// <summary>Appends one numeric member to an entry being written.</summary>
        protected static void Member(StringBuilder b, string name, float value) => b.Append(",\"").Append(name).Append("\":").Append(Native.F(value));
    }

    /// <summary>One band of a ParametricEq: its filter shape, centre or corner frequency, gain and Q.</summary>
    public readonly record struct EqBand(EqBandType Shape, float Hz, float GainDb = 0, float Q = 0.7071f);
    /// <summary>The filter shapes of an equaliser band.</summary>
    public enum EqBandType { Peak = 0, LowShelf = 1, HighShelf = 2, LowPass = 3, HighPass = 4, Notch = 5 }

    /// <summary>An equaliser of up to eight biquad bands (peak, shelves, low-pass, high-pass, notch), every channel by itself.</summary>
    public sealed record ParametricEq(string Id, EqBand[] Bands) : AudioEffect(Id)
    {
        private static readonly string[] Shapes = { "peak", "low_shelf", "high_shelf", "lowpass", "highpass", "notch" };
        /// <summary>The type name eq.</summary>
        public override string Type => "eq";
        /// <summary>Writes the bands.</summary>
        protected override void WriteParameters(StringBuilder b)
        {
            b.Append(",\"bands\":[");
            for (int i = 0; i < Bands.Length; ++i)
            {
                EqBand e = Bands[i];
                b.Append(i == 0 ? "{" : ",{").Append("\"type\":").Append(Native.Q(Shapes[Math.Clamp((int)e.Shape, 0, 5)]));
                b.Append(",\"hz\":").Append(Native.F(e.Hz)).Append(",\"gain_db\":").Append(Native.F(e.GainDb)).Append(",\"q\":").Append(Native.F(e.Q)).Append('}');
            }
            b.Append(']');
        }
    }

    /// <summary>A feed-forward compressor in the log domain with one detector over the channels; MixerLevels report its gain reduction.</summary>
    public sealed record Compressor(string Id) : AudioEffect(Id)
    {
        /// <summary>The level in dB above which the gain falls, -60 to 0.</summary>
        public float ThresholdDb { get; init; } = -18;
        /// <summary>Input dB above the threshold per output dB, 1 to 100 (a limiter).</summary>
        public float Ratio { get; init; } = 4;
        /// <summary>The soft knee's width in dB, 0 to 24.</summary>
        public float KneeDb { get; init; } = 6;
        /// <summary>The attack time in milliseconds, 0.1 to 200.</summary>
        public float AttackMs { get; init; } = 10;
        /// <summary>The release time in milliseconds, 1 to 2000.</summary>
        public float ReleaseMs { get; init; } = 100;
        /// <summary>The make-up gain in dB, 0 to 24.</summary>
        public float MakeupDb { get; init; }
        /// <summary>Detects the mean of the squares instead of the peak.</summary>
        public bool Rms { get; init; }
        /// <summary>The type name compressor.</summary>
        public override string Type => "compressor";
        /// <summary>Writes the compressor's parameters.</summary>
        protected override void WriteParameters(StringBuilder b)
        {
            Member(b, "threshold_db", ThresholdDb); Member(b, "ratio", Ratio); Member(b, "knee_db", KneeDb); Member(b, "attack_ms", AttackMs);
            Member(b, "release_ms", ReleaseMs); Member(b, "makeup_db", MakeupDb); Member(b, "rms", Rms ? 1 : 0);
        }
    }

    /// <summary>A delay line with feedback and a damping low-pass in the loop, optionally crossing the two channels of each pair.</summary>
    public sealed record Echo(string Id) : AudioEffect(Id)
    {
        /// <summary>The delay in milliseconds, 1 to 2000.</summary>
        public float TimeMs { get; init; } = 300;
        /// <summary>The share fed back, 0 to 0.95.</summary>
        public float Feedback { get; init; } = 0.4f;
        /// <summary>The loop's low-pass cutoff in Hz, 500 to 20000.</summary>
        public float DampingHz { get; init; } = 8000;
        /// <summary>Crosses the repeats between the two channels of each pair.</summary>
        public bool PingPong { get; init; }
        /// <summary>The type name echo.</summary>
        public override string Type => "echo";
        /// <summary>Writes the echo's parameters.</summary>
        protected override void WriteParameters(StringBuilder b) { Member(b, "time_ms", TimeMs); Member(b, "feedback", Feedback); Member(b, "damping_hz", DampingHz); Member(b, "ping_pong", PingPong ? 1 : 0); }
    }

    /// <summary>Drive into a soft (tanh) or hard clip at twice the rate, a tone low-pass and an output level.</summary>
    public sealed record Distortion(string Id) : AudioEffect(Id)
    {
        /// <summary>The drive in dB, 0 to 48.</summary>
        public float DriveDb { get; init; } = 12;
        /// <summary>Clips hard instead of the soft tanh curve.</summary>
        public bool Hard { get; init; }
        /// <summary>The tone low-pass cutoff in Hz, 500 to 20000.</summary>
        public float ToneHz { get; init; } = 12000;
        /// <summary>The output level in dB, -24 to 12.</summary>
        public float LevelDb { get; init; }
        /// <summary>The type name distortion.</summary>
        public override string Type => "distortion";
        /// <summary>Writes the distortion's parameters.</summary>
        protected override void WriteParameters(StringBuilder b) { Member(b, "drive_db", DriveDb); Member(b, "mode", Hard ? 1 : 0); Member(b, "tone_hz", ToneHz); Member(b, "level_db", LevelDb); }
    }

    /// <summary>Two modulated delay taps per channel, the oscillators a quarter turn apart between the two channels of a pair.</summary>
    public sealed record Chorus(string Id) : AudioEffect(Id)
    {
        /// <summary>The oscillator's rate in Hz, 0 to 10.</summary>
        public float RateHz { get; init; } = 0.8f;
        /// <summary>The modulation depth in milliseconds, 0 to 10.</summary>
        public float DepthMs { get; init; } = 2;
        /// <summary>The taps' centre delay in milliseconds, 1 to 40.</summary>
        public float DelayMs { get; init; } = 12;
        /// <summary>The share fed back, -0.9 to 0.9.</summary>
        public float Feedback { get; init; }
        /// <summary>The type name chorus.</summary>
        public override string Type => "chorus";
        /// <summary>Writes the chorus's parameters.</summary>
        protected override void WriteParameters(StringBuilder b) { Member(b, "rate_hz", RateHz); Member(b, "depth_ms", DepthMs); Member(b, "delay_ms", DelayMs); Member(b, "feedback", Feedback); }
    }

    /// <summary>A chain of first-order all-pass stages swept by one oscillator, with feedback.</summary>
    public sealed record Phaser(string Id) : AudioEffect(Id)
    {
        /// <summary>The sweep's rate in Hz, 0 to 10.</summary>
        public float RateHz { get; init; } = 0.5f;
        /// <summary>The sweep's depth, 0 to 1.</summary>
        public float Depth { get; init; } = 0.7f;
        /// <summary>The share fed back, -0.9 to 0.9.</summary>
        public float Feedback { get; init; } = 0.3f;
        /// <summary>The all-pass stages, 2 to 12.</summary>
        public int Stages { get; init; } = 4;
        /// <summary>The sweep's centre in Hz, 100 to 8000.</summary>
        public float CentreHz { get; init; } = 1000;
        /// <summary>The sweep's spread in octaves, 0 to 4.</summary>
        public float Spread { get; init; } = 2;
        /// <summary>The type name phaser.</summary>
        public override string Type => "phaser";
        /// <summary>Writes the phaser's parameters.</summary>
        protected override void WriteParameters(StringBuilder b) { Member(b, "rate_hz", RateHz); Member(b, "depth", Depth); Member(b, "feedback", Feedback); Member(b, "stages", Stages); Member(b, "centre_hz", CentreHz); Member(b, "spread", Spread); }
    }

    /// <summary>The engine's eight-line feedback delay network reverb, stereo, as a zone's preset runs it.</summary>
    public sealed record Reverb(string Id) : AudioEffect(Id)
    {
        /// <summary>The decay time in seconds, 0.1 to 20.</summary>
        public float Decay { get; init; } = 1.5f;
        /// <summary>The high-frequency damping, 0 to 1.</summary>
        public float Damping { get; init; } = 0.5f;
        /// <summary>The pre-delay in seconds, 0 to 0.2.</summary>
        public float PreDelay { get; init; } = 0.01f;
        /// <summary>The room size scale, 0.3 to 2.</summary>
        public float Size { get; init; } = 1;
        /// <summary>The wet gain, 0 to 4.</summary>
        public float Wet { get; init; } = 1;
        /// <summary>The type name reverb.</summary>
        public override string Type => "reverb";
        /// <summary>Writes the reverb's parameters.</summary>
        protected override void WriteParameters(StringBuilder b) { Member(b, "decay", Decay); Member(b, "damping", Damping); Member(b, "pre_delay", PreDelay); Member(b, "size", Size); Member(b, "wet", Wet); }
    }

    /// <summary>A partitioned convolution through an impulse response asset (an audio asset with the impulse_response role).</summary>
    public sealed record ConvolutionReverb(string Id, AssetRef Response) : AudioEffect(Id)
    {
        /// <summary>The wet gain in dB, -60 to 12.</summary>
        public float WetDb { get; init; }
        /// <summary>The type name convolution.</summary>
        public override string Type => "convolution";
        /// <summary>Writes the response's asset id and the wet gain.</summary>
        protected override void WriteParameters(StringBuilder b)
        {
            Member(b, "wet_db", WetDb);
            b.Append(",\"ir\":\"").Append(Response.id.ToString("x16", CultureInfo.InvariantCulture)).Append('"');
        }
    }

    /// <summary>An effect chain of up to eight effects, built in code: a bus's inserts (AudioEffects.Define) or a zone chain document (ToJson).</summary>
    public sealed class EffectChain
    {
        /// <summary>The chain's id, as a zone's chain document names it.</summary>
        public string Id { get; set; }
        /// <summary>The effects in signal order.</summary>
        public List<AudioEffect> Effects { get; } = new();
        /// <summary>Makes an empty chain with an id.</summary>
        public EffectChain(string id = "") { Id = id; }
        /// <summary>Appends an effect and returns the chain, so chains build in one expression.</summary>
        public EffectChain Add(AudioEffect effect) { Effects.Add(effect); return this; }
        /// <summary>The effects as the JSON list a bus's effects member holds.</summary>
        public string EffectsJson()
        {
            var b = new StringBuilder("[");
            for (int i = 0; i < Effects.Count; ++i) b.Append(i == 0 ? "" : ",").Append(Effects[i].ToJson());
            return b.Append(']').ToString();
        }
        /// <summary>The chain document jage-audio-effects version 1, as a *.effectchain.json file holds it.</summary>
        public string ToJson() => "{\"format\":\"jage-audio-effects\",\"version\":1,\"id\":" + Native.Q(Id) + ",\"effects\":" + EffectsJson() + "}";
    }

    /// <summary>Bus effect chains from code (manual 30).</summary>
    public static unsafe class AudioEffects
    {
        /// <summary>Gives a bus its whole chain: the same structure takes the new values without a swap, another is built and swapped at a block start; false when the bus is unknown or the chain is refused (the reason in the log).</summary>
        public static bool Define(string bus, EffectChain chain)
        {
            if (!Native.Ready) return false;
            using var b = new Utf8(bus, stackalloc byte[128]);
            uint id = Engine.Api->audio_bus_find(b.Ptr, b.Length);
            if (id == 0xFFFFFFFFu) return false;
            using var t = new Utf8(chain.EffectsJson(), stackalloc byte[512]);
            return Engine.Api->audio_bus_effects_set(id, t.Ptr, t.Length) != 0;
        }
    }

    /// <summary>An impulse response asset made ready for convolution on the clip worker without blocking: IsReady turns true once it loaded.</summary>
    public sealed unsafe class ImpulseResponse : IDisposable
    {
        private ulong _handle;
        private float _length;
        private int _channels;
        private int _state = 1;
        private ImpulseResponse(ulong handle) { _handle = handle; }
        /// <summary>Starts loading an impulse response asset (an audio asset with the impulse_response role); null when audio is off or the asset is none.</summary>
        public static ImpulseResponse? Load(AssetRef asset)
        {
            if (asset.id == 0 || !Native.Ready) return null;
            ulong h = Engine.Api->audio_ir_load(asset.id);
            return h == 0 ? null : new ImpulseResponse(h);
        }
        private int Poll()
        {
            if (_state != 1 || _handle == 0 || !Engine.Attached) return _state;
            float* facts = stackalloc float[2];
            _state = Engine.Api->audio_ir_info(_handle, facts);
            if (_state == 2) { _length = facts[0]; _channels = (int)facts[1]; }
            return _state;
        }
        /// <summary>True once the response is loaded and transformed.</summary>
        public bool IsReady => Poll() == 2;
        /// <summary>True when the load failed (the reason in the log) or the response was released.</summary>
        public bool Failed => Poll() == 0;
        /// <summary>The response's length in seconds once ready, else 0.</summary>
        public float Length { get { Poll(); return _length; } }
        /// <summary>The response's channels once ready (1, 2 or 4 for true stereo), else 0.</summary>
        public int Channels { get { Poll(); return _channels; } }
        /// <summary>Forgets the load; the engine's convolutions keep the responses they hold.</summary>
        public void Dispose()
        {
            if (_handle != 0 && Engine.Attached) Engine.Api->audio_ir_release(_handle);
            _handle = 0;
            if (_state == 1) _state = 0;
        }
    }

    /// <summary>A group of a mixer is a bus; an AudioSource routes into it by the bus id.</summary>
    public sealed class AudioMixerGroup
    {
        public string Name { get; set; }
        public AudioMixer? audioMixer { get; }
        public AudioMixerGroup(string bus, AudioMixer? mixer = null) { Name = bus; audioMixer = mixer; }
    }

    public sealed unsafe class AudioMixerSnapshot
    {
        public string Name;
        public AudioMixerSnapshot(string snapshotName) { Name = snapshotName; }
        public void TransitionTo(float timeToReach)
        {
            using var t = new Utf8(Name, stackalloc byte[128]);
            float w = 1;
            Engine.Api->audio_snapshot(t.Ptr, t.Length, &w, 1, timeToReach);
        }
    }

    /// <summary>The playback calls on an entity's AudioSource component: playing is simulation data the audio system follows.</summary>
    public static unsafe class AudioSources
    {
        // A source these calls add starts by them alone, never by its wake.
        private static ref AudioSource Source(World w, Entity e)
        {
            if (w.Has<AudioSource>(e)) return ref w.Get<AudioSource>(e);
            ref var added = ref w.GetOrAdd<AudioSource>(e);
            added.play_on_awake = false;
            return ref added;
        }
        public static void Play(World w, Entity e) { ref var s = ref Source(w, e); s.playing = true; s.play_serial++; }
        public static void Stop(World w, Entity e)
        {
            if (Native.Ready) Engine.Api->audio_source_pause(w.Checked, e.Id, 2);
            Source(w, e).playing = false;
        }
        /// <summary>Pause keeps the position for UnPause (or the next Play); UnPause without a Pause plays nothing</summary>
        public static void Pause(World w, Entity e)
        {
            if (!w.Has<AudioSource>(e) || !Native.Ready) return;
            if (Engine.Api->audio_source_pause(w.Checked, e.Id, 1) != 0) Source(w, e).playing = false;
        }
        public static void UnPause(World w, Entity e)
        {
            if (Native.Ready && Engine.Api->audio_source_pause(w.Checked, e.Id, 0) != 0) Play(w, e);
        }
        /// <summary>From the engine alone: a source its wake started plays though its playing flag is false; a PlayOneShot or PlayDelayed of it counts until the last one ends</summary>
        public static bool IsPlaying(World w, Entity e) => w.Has<AudioSource>(e) && Native.Ready && Engine.Api->audio_source_state(w.Checked, e.Id, 1) != 0;
        public static void SetClip(World w, Entity e, AudioClip? clip) => Source(w, e).clip = clip?.Asset ?? default;
        /// <summary>Adds an effect with its default values at the end of the source's own chain (manual 30, "Effects on one source"); the reference holds until the chain's length changes</summary>
        public static ref SourceEffect AddEffect(World w, Entity e, SourceEffectType type)
        {
            int n = w.GetOrAdd<AudioSourceEffects>(e).effects.Length;
            ref var added = ref w.ResizeBuffer<SourceEffect>(e, AudioSourceEffects.effectsField, n + 1)[n];
            added.type = type;
            return ref added;
        }
        /// <summary>The effects of the source's own chain in order; a value written here is heard over the frame, also while the source plays. Empty without a chain</summary>
        public static Span<SourceEffect> Effects(World w, Entity e) => w.Has<AudioSourceEffects>(e) ? w.GetBuffer<SourceEffect>(e, AudioSourceEffects.effectsField) : default;
        public static void ClearEffects(World w, Entity e) { if (w.Has<AudioSourceEffects>(e)) w.Remove<AudioSourceEffects>(e); }
        public static float Time(World w, Entity e) => Native.Ready ? (float)Engine.Api->audio_source_state(w.Checked, e.Id, 0) : 0;
        public static AudioMixerGroup? OutputGroup(World w, Entity e) => w.Has<AudioSource>(e) && EngineMemory.Text(w.Get<AudioSource>(e).bus) is { Length: > 0 } bus ? new AudioMixerGroup(bus) : null;
        public static void SetOutputGroup(World w, Entity e, AudioMixerGroup? group) => Source(w, e).bus = EngineMemory.Intern(group?.Name ?? "");
        public static void PlayOneShot(World w, Entity e, AudioClip? clip, float volumeScale = 1)
        {
            if (clip == null || !Native.Ready || !w.Has<AudioSource>(e)) return;
            Engine.Api->audio_source_play(w.Checked, e.Id, clip.Handle, volumeScale, 0);
        }
        public static void PlayDelayed(World w, Entity e, float delay)
        {
            if (!Native.Ready || !w.Has<AudioSource>(e)) return;
            Engine.Api->audio_source_play(w.Checked, e.Id, 0, 1, delay);
        }
        public static void PlayClipAtPoint(AudioClip? clip, Vec3 position, float volume = 1)
        {
            if (clip == null || !Native.Ready) return;
            using var t = new Utf8("{\"spatial\":\"ThreeD\",\"max_distance\":500}", stackalloc byte[64]);
            float* p = stackalloc float[3] { position.x, position.y, position.z };
            Engine.Api->audio_play_clip(clip.Handle, t.Ptr, t.Length, p, volume, 1, 0);
        }
    }
}
