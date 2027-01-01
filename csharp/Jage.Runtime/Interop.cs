// source: own, manual 22 "The C ABI"
using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using Jage.Native;

namespace Jage
{
    // UTF-8 text for one native call: in the caller's stack scratch, in native memory when it does not fit; no managed bytes.
    internal unsafe ref struct Utf8
    {
        private byte* _heap;
        public readonly byte* Ptr;
        public readonly uint Length;

        public Utf8(string? text, Span<byte> scratch) : this(text.AsSpan(), scratch) {}

        public Utf8(ReadOnlySpan<char> text, Span<byte> scratch)
        {
            _heap = null;
            if (text.IsEmpty) { Ptr = (byte*)Unsafe.AsPointer(ref MemoryMarshal.GetReference(scratch)); Length = 0; return; }
            int max = Encoding.UTF8.GetMaxByteCount(text.Length);
            if (max <= scratch.Length)
            {
                Length = (uint)Encoding.UTF8.GetBytes(text, scratch);
                Ptr = (byte*)Unsafe.AsPointer(ref MemoryMarshal.GetReference(scratch));
                return;
            }
            _heap = (byte*)NativeMemory.Alloc((nuint)max);
            Length = (uint)Encoding.UTF8.GetBytes(text, new Span<byte>(_heap, max));
            Ptr = _heap;
        }

        public void Dispose()
        {
            if (_heap != null) NativeMemory.Free(_heap);
            _heap = null;
        }
    }

    internal readonly unsafe struct NativeSnapshot : IDisposable
    {
        private readonly void* _data;
        public NativeSnapshot(void* data) => _data = data;
        public void Dispose() { if (_data != null) Engine.Api->memory_free(_data); }
    }

    internal static unsafe class NativeData
    {
        public static T[] Take<T>(void* data, ulong count) where T : unmanaged
        {
            using var owned = new NativeSnapshot(data);
            return data == null ? Array.Empty<T>() : new ReadOnlySpan<T>(data, checked((int)count)).ToArray();
        }
    }

    // One owned UTF-8 snapshot per call, decoded by its exact byte length.
    internal static unsafe class NativeText
    {
        /// <summary>a JSON array with nothing in it ("[]", whitespace allowed), told without making a string</summary>
        public static bool IsEmptyArray(byte* data, uint length)
        {
            if (data == null || length == uint.MaxValue) return true;
            for (uint i = 0; i < length; ++i)
                if (data[i] is not ((byte)'[' or (byte)']' or (byte)' ' or (byte)'\n' or (byte)'\r' or (byte)'\t')) return false;
            return true;
        }

        public static string Take(byte* data, uint length)
        {
            using var owned = new NativeSnapshot(data);
            return data == null || length == uint.MaxValue ? "" : Encoding.UTF8.GetString(data, checked((int)length));
        }

        public static string Read(ulong handle, delegate* unmanaged<ulong, byte**, uint> fn)
        {
            byte* data = null;
            uint n = fn(handle, &data);
            return Take(data, n);
        }

        public static string Read(uint which, delegate* unmanaged<uint, byte**, uint> fn)
        {
            byte* data = null;
            uint n = fn(which, &data);
            return Take(data, n);
        }

        public static string Read(delegate* unmanaged<byte**, uint> fn)
        {
            byte* data = null;
            uint n = fn(&data);
            return Take(data, n);
        }

        public static string? ReadKeyed(ulong handle, string key, delegate* unmanaged<ulong, byte*, uint, byte**, uint> fn)
        {
            using var k = new Utf8(key, stackalloc byte[128]);
            byte* data = null;
            uint n = fn(handle, k.Ptr, k.Length, &data);
            string text = Take(data, n);
            return n == uint.MaxValue ? null : text;
        }

        public static string? ReadKeyed(string key, delegate* unmanaged<byte*, uint, byte**, uint> fn)
        {
            using var k = new Utf8(key, stackalloc byte[128]);
            byte* data = null;
            uint n = fn(k.Ptr, k.Length, &data);
            string text = Take(data, n);
            return n == uint.MaxValue ? null : text;
        }

        /// <summary>true when the UTF-8 bytes equal the string, without making one</summary>
        public static bool Same(ReadOnlySpan<byte> utf8, string? text)
        {
            if (text == null) return utf8.Length == 0;
            if (utf8.Length < text.Length || utf8.Length > text.Length * 3) return false;
            Span<char> chars = utf8.Length <= 512 ? stackalloc char[utf8.Length] : new char[utf8.Length];
            int n = Encoding.UTF8.GetChars(utf8, chars);
            return chars.Slice(0, n).SequenceEqual(text.AsSpan());
        }
    }

    /// <summary>What the engine services need of the host runtime: a frame hook for the managed side of the services.</summary>
    public static unsafe class Services
    {
        // Raised at the start of a frame before simulation when the previous frame queued handlers (rebind completion).
        internal static event Action? FrameStarted;
        internal static bool NeedsFrameStart => FrameStarted != null;
        // Raised once per host frame after the native services ran: input text, button repeats, released UI handles.
        internal static event Action<float>? FrameEnded;

        public static bool Available(uint service) => Engine.Attached && Engine.Api->service_available(service) != 0;

        /// <summary>The managed start of a frame: device-class changes first, then queued frame-start handlers (rebind completion), before simulation and services.</summary>
        public static void StartFrame()
        {
            try
            {
                Jage.Input.InputDevices.DispatchFrameStart();
                FrameStarted?.Invoke();
            }
            catch (Exception e) { Fault.Report("managed", "a frame-start handler threw", e); }
        }

        /// <summary>A frame for hosts that drive the engine from C# (the frame-stepped test runner): frame-start handlers, the native services, the Presentation systems of the simulation, the managed side, then the compose a host's frame end runs.</summary>
        public static void Frame(Simulation simulation, float dt)
        {
            if (!Engine.Attached) return;
            StartFrame();
            Engine.Api->services_frame(dt);
            if (simulation.Handle != null) Engine.Api->sim_present(simulation.Handle, (long)Math.Round(dt * 1e9));
            EndFrame(dt);
            if (simulation.Handle != null) Engine.Api->sim_frame_composed(simulation.Handle);
        }

        /// <summary>The managed half of a frame; the engine's frame end calls it for hosts that run the services natively.</summary>
        public static void EndFrame(float dt)
        {
            try { FrameEnded?.Invoke(dt); }
            catch (Exception e) { Fault.Report("managed", "a frame-end handler threw", e); }
            Behaviours.EndAwaitFrame();
        }
    }
}
