// source: own, manual 22 "Profiler reads"
using System;
using System.Collections.Generic;
using Jage.Native;

namespace Jage
{
    /// <summary>A profiler name as the rings recorded it: a zone (a system, a pass) or a counter (the renderer's draws, managed bytes).</summary>
    public readonly record struct ProfilerMarker(string Name)
    {
        /// <summary>a zone on the profiler's timeline: Begin and End bracket the work, Auto does it for a using block; a default marker records nothing</summary>
        public void Begin() { if (Name != null) ProfilerZones.Begin(Name); }
        public void End() { if (Name != null) ProfilerZones.End(); }
        public ProfilerScope Auto()
        {
            if (Name == null) return default;
            ProfilerZones.Begin(Name);
            return new ProfilerScope(true);
        }
    }

    public readonly struct ProfilerScope : IDisposable
    {
        private readonly bool open;
        internal ProfilerScope(bool open) { this.open = open; }
        public void Dispose() { if (open) ProfilerZones.End(); }
    }

    internal static class ProfilerZones
    {
        private static readonly System.Collections.Concurrent.ConcurrentDictionary<string, uint> Ids = new(StringComparer.Ordinal);

        internal static void Begin(string name)
        {
            if (!Engine.Attached) return;
            Profiler.Begin(Ids.GetOrAdd(name, Profiler.Name));
        }

        internal static void End()
        {
            if (Engine.Attached) default(Profiler.Zone).Dispose();
        }
    }

    /// <summary>Reads a profiler counter's newest value, or for a zone name its newest duration in nanoseconds (manual chapter 02).</summary>
    public sealed unsafe class ProfilerRecorder : IDisposable
    {
        public string Name { get; }
        public bool Valid => Name.Length > 0;
        private ProfilerRecorder(string name) { Name = name; }

        public static ProfilerRecorder Start(string name) => new(name);

        /// <summary>the counter's newest value, else the zone's newest duration in ns, 0 when neither was recorded</summary>
        public long LastValue
        {
            get
            {
                if (!Engine.Attached) return 0;
                using var n = new Utf8(Name, stackalloc byte[128]);
                long v = Engine.Api->profile_value(n.Ptr, n.Length, Abi.JAGE_PROFILE_COUNTER);
                if (v < 0) v = Engine.Api->profile_value(n.Ptr, n.Length, Abi.JAGE_PROFILE_ZONE_NS);
                return Math.Max(0, v);
            }
        }
        public long CurrentValue => LastValue;

        // "footprint", "footprint-peak" or "heap" of this process in bytes, 0 without an engine
        internal static long Memory(string name)
        {
            if (!Engine.Attached) return 0;
            using var n = new Utf8(name, stackalloc byte[32]);
            return Math.Max(0, Engine.Api->profile_value(n.Ptr, n.Length, Abi.JAGE_PROFILE_MEMORY));
        }

        public void Dispose() { }

        /// <summary>every zone and counter name recorded so far</summary>
        public static void Available(List<ProfilerMarker> into)
        {
            into.Clear();
            if (!Engine.Attached) return;
            foreach (var line in NativeText.Read(Engine.Api->profile_names_snapshot).Split('\n', StringSplitOptions.RemoveEmptyEntries)) into.Add(new ProfilerMarker(line));
        }
    }

    /// <summary>A frame's times in milliseconds: the host frame interval, main-thread busy time without GPU/present waits, render-graph recording and GPU frame span.</summary>
    public struct FrameTime
    {
        public double MainThreadMs, RenderThreadMs, GpuMs, CpuBusyMs;
        public readonly double CpuMs => MainThreadMs;
    }

    public static unsafe class FrameTimes
    {
        /// <summary>Enables GPU frame timing while the returned handle lives and stops it on Dispose (manual 22 and 26).</summary>
        public static IDisposable CollectGpu() => Profiler.Attach();

        /// <summary>fills the newest frame's times; the count filled (0 before a frame was recorded)</summary>
        public static uint Latest(uint count, FrameTime[] into)
        {
            if (count == 0 || into.Length == 0 || !Engine.Attached) return 0;
            long gpu = Application.Get(Abi.JAGE_APP_GPU_FRAME_NS);
            bool hostBound = gpu >= 0;
            long main = Application.Get(Abi.JAGE_APP_FRAME_NS);
            if (main < 0)
            {
                if (hostBound) return 0;
                main = Read("frame-ns", Abi.JAGE_PROFILE_COUNTER);
            }
            if (main < 0) return 0;
            long render = Application.Get(Abi.JAGE_APP_RENDER_THREAD_NS);
            if (render < 0 && !hostBound) render = Read("execute", Abi.JAGE_PROFILE_ZONE_NS);
            if (gpu < 0) gpu = Read("gpu-frame-ns", Abi.JAGE_PROFILE_COUNTER);
            long busy = Application.Get(Abi.JAGE_APP_CPU_BUSY_NS);
            if (busy < 0 && !hostBound) busy = Read("cpu-busy-ns", Abi.JAGE_PROFILE_COUNTER);
            into[0] = new FrameTime
            {
                MainThreadMs = main / 1e6,
                RenderThreadMs = Math.Max(0, render) / 1e6,
                GpuMs = Math.Max(0, gpu) / 1e6,
                CpuBusyMs = Math.Max(0, busy) / 1e6,
            };
            return 1;
        }

        private static long Read(string name, uint kind)
        {
            using var n = new Utf8(name, stackalloc byte[64]);
            return Engine.Api->profile_value(n.Ptr, n.Length, kind);
        }
    }
}
