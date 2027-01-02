// source: own, manual 14 "Scene gizmos and camera preview"
using System;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text.Json;

namespace Jage.Editor
{
    /// <summary>Draws a component column in the Scene view and gizmo.list.</summary>
    [AttributeUsage(AttributeTargets.Method)]
    public sealed class GizmoDrawerAttribute : Attribute
    {
        /// <summary>Names the component read by a public or internal static drawer.</summary>
        public GizmoDrawerAttribute(Type component) { Component = component; }
        /// <summary>The schema component of the drawer.</summary>
        public Type Component { get; }
        /// <summary>Draw only selected objects.</summary>
        public bool SelectedOnly { get; set; }
        /// <summary>Distance limit in metres for unselected objects. Zero removes the limit.</summary>
        public float MaxDistance { get; set; } = 100;
        /// <summary>Rebuild even when the component and selection have not changed.</summary>
        public bool Volatile { get; set; }
    }

    /// <summary>A component column borrowed for one call. Begin a visible row before drawing it.</summary>
    public readonly ref struct GizmoChunk<T> where T : unmanaged
    {
        private readonly ReadOnlySpan<T> _values;
        private readonly ReadOnlySpan<byte> _flags;
        internal unsafe GizmoChunk(GizmoInput* input)
        {
            if (input->Stride != sizeof(T)) throw new InvalidOperationException("The component layout changed. Rebuild the editor project.");
            _values = new(input->Components, input->Count);
            _flags = new(input->Flags, input->Count);
        }
        /// <summary>Number of rows in this column, including hidden rows.</summary>
        public int Count => _values.Length;
        /// <summary>Reads the component at a zero-based row.</summary>
        public ref readonly T this[int row] => ref _values[row];
        /// <summary>Whether the object belongs to the current selection.</summary>
        public bool Selected(int row) => (_flags[row] & 2) != 0;
        /// <summary>Whether editing and picking are locked for the object.</summary>
        public bool Locked(int row) => (_flags[row] & 4) != 0;
    }

    /// <summary>Draws local geometry for a chunk. The editor may repeat the call to grow its buffers.</summary>
    public delegate void DrawGizmos<T>(GizmoChunk<T> chunk, GizmoWriter writer) where T : unmanaged;

    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct GizmoInput
    {
        internal void* Components;
        internal byte* Flags;
        internal int Count, Stride;
        internal void* Context;
    }

    public sealed partial class EditorRegistration
    {
        [StructLayout(LayoutKind.Sequential)]
        private unsafe struct DrawCall
        {
            internal GizmoInput* Input;
            internal GizmoOutput* Output;
            internal int Unit, Slot;
            internal long Calls, Nanoseconds, Bytes;
        }

        private sealed partial class Entry
        {
            internal Action? Draw;
            internal unsafe DrawCall* Current;
            internal float Distance;
            internal bool Volatile, SelectedOnly;
            internal ulong Layout;

            internal void WriteGizmo(Utf8JsonWriter json)
            {
                if (Draw == null) return;
                json.WriteNumber("layout", Layout);
                json.WriteNumber("distance", Distance);
                json.WriteBoolean("volatile", Volatile);
                json.WriteBoolean("selected_only", SelectedOnly);
            }

            internal unsafe bool Render(DrawCall* call)
            {
                if (Draw == null || Current != null) return false;
                Current = call;
                try { return Enter(Draw); }
                finally
                {
                    Current = null;
                    call->Calls = _calls;
                    call->Nanoseconds = (long)(_ticks * (1_000_000_000.0 / Stopwatch.Frequency));
                    call->Bytes = _bytes;
                }
            }
        }

        /// <summary>Registers a generated component drawer with its compiled writer layout.</summary>
        public unsafe void AddGizmo<T>(string name, string component, bool selectedOnly, float distance, bool volatileInputs,
                                       ulong layout, DrawGizmos<T> draw) where T : unmanaged
        {
            var entry = new Entry { Name = name, Target = component, Kind = "gizmo", Distance = distance,
                                    Volatile = volatileInputs, SelectedOnly = selectedOnly, Layout = layout };
            entry.Draw = () =>
            {
                DrawCall* call = entry.Current;
                long start = Stopwatch.GetTimestamp();
                draw(new GizmoChunk<T>(call->Input), new GizmoWriter(call->Output, call->Input, selectedOnly));
                if (Stopwatch.GetElapsedTime(start).TotalMilliseconds > 100)
                    throw new TimeoutException("Gizmo drawer exceeded 100 ms. Reduce the work per chunk and rebuild.");
            };
            Register(entry);
        }

        [UnmanagedCallersOnly]
        private static unsafe int DrawChunk(DrawCall* call)
        {
            try
            {
                return Units.TryGetValue(call->Unit, out var unit) && (uint)call->Slot < (uint)unit._entries.Count &&
                    unit._entries[call->Slot].Render(call) ? 1 : 0;
            }
            catch (Exception) { return 0; }
        }

        /// <summary>Returns the editor assembly's chunk entry once when a unit installs its drawers.</summary>
        [UnmanagedCallersOnly]
        public static unsafe int ConnectGizmos(byte* data, int length)
        {
            if (length != sizeof(nint) || sizeof(GizmoInput) != 32 || sizeof(GizmoOutput) != 48 ||
                sizeof(GizmoPrimitive) != 64 || sizeof(DrawCall) != 48) return 0;
            *(delegate* unmanaged<DrawCall*, int>*)data = &DrawChunk;
            return 1;
        }
    }
}
