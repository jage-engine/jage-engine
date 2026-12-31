// source: own, manual 22 "Where a component is declared"
using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Jage.Native;

namespace Jage
{
    public static unsafe class Engine
    {
        public static JageApi* Api;

        public static bool Attached => Api != null;

        /// <summary>What sets the engine apart that the last Attach refused for its layouts; null when it refused another table or took the engine.</summary>
        internal static string? Refusal { get; private set; }

        public static bool Attach(JageApi* api) => Attach(api, tell: true);

        internal static bool Attach(JageApi* api, bool tell)
        {
            Refusal = null;
            if (api == null || api->version != Abi.Version || api->size != (uint)sizeof(JageApi) || api->layout != Abi.Layout) return false;
            JageApi* before = Api;
            Api = api;
            if (OtherLayouts(SurfaceLayouts.Pairs) is { } why)
            {
                Refusal = why;
                if (tell)
                {
                    string told = $"the game's code was made for another build than this JAGE Engine {Application.EngineVersion} ({why}): install the game again as a whole";
                    Log.Error("managed", told);
                }
                Api = before;
                return false;
            }
#if JAGE_ENGINE_SERVICES
            Rendering.RenderRun.Bind();
#endif
            if (!OperatingSystem.IsBrowser()) JobThread.Prepare();
            Application.ListenAtAttach();
            Jage.Tweens.Tweens.Attach();
            if (!_watching)
            {
                // an async Task of the game that threw and that nothing awaits: a fault once the collector finds the task
                _watching = true;
                AppDomain.CurrentDomain.UnhandledException += (_, e) =>
                {
                    if (Attached && e.ExceptionObject is Exception error) Fault.Report("managed", "unhandled game exception", error);
                };
                System.Threading.Tasks.TaskScheduler.UnobservedTaskException += (_, e) =>
                {
                    e.SetObserved();
                    Fault.Report("managed", "a game task threw and nothing awaited it", e.Exception.InnerExceptions.Count == 1 ? e.Exception.InnerExceptions[0] : e.Exception);
                };
            }
            return true;
        }
        private static bool _watching;

        // a type the running profile lacks is no difference
        internal static string? OtherLayouts(ReadOnlySpan<ulong> pairs)
        {
            int differ = 0, first = 0;
            for (int i = 0; i + 1 < pairs.Length; i += 2)
            {
                ulong now = Api->type_layout(pairs[i]);
                if (now != 0 && now != pairs[i + 1] && differ++ == 0) first = i / 2;
            }
            if (differ == 0) return null;
            string name = System.Text.Encoding.UTF8.GetString(SurfaceLayouts.Names).Split(' ')[first];
            return $"{differ} of its {pairs.Length / 2} engine types are laid out differently here, {name} is the first";
        }
    }

    public interface ISchemaType
    {
        static abstract ulong TypeHash { get; }
        static abstract ulong LayoutHash { get; }
    }

    public interface IComponent : ISchemaType { }

    /// <summary>A component with a per-row enable bit beside its column ([Component(Enableable = true)], manual 06 "Enableable components").</summary>
    public interface IEnableable { }

    /// <summary>A value of at most 8 bytes shared by every entity of a chunk; entities with other values sit in other archetypes ([SharedComponent], manual 06). The generator packs the fields into the 64-bit value field by field, so padding never reaches it.</summary>
    public interface ISharedComponent<TSelf> where TSelf : unmanaged, ISharedComponent<TSelf>
    {
        static abstract ulong TypeHash { get; }
        static abstract ulong Pack(in TSelf value);
        static abstract TSelf Unpack(ulong value);
    }

    /// <summary>A discrete event payload (JAGE_EVENT): serialised and versioned like a schema struct, routed by its declaration.</summary>
    public interface IEvent : ISchemaType { }

    /// <summary>Where an event goes; reliable and exactly once whenever it crosses the network.</summary>
    public enum EventRoute : uint { Local = 0, ServerToClients = 1, ServerToOwner = 2, ClientToServer = 3 }

    /// <summary>Consent category gating a versioned telemetry event declaration (manual 51).</summary>
    public enum TelemetryCategory : uint { Usage = 0, Crash = 1 }

    /// <summary>A versioned telemetry event payload ([TelemetryEvent], manual 51).</summary>
    public interface ITelemetryEvent : ISchemaType
    {
        static abstract string TelemetryName { get; }
        static abstract uint SchemaVersion { get; }
        static abstract TelemetryCategory Category { get; }
        string ToTelemetryJson();
    }

    /// <summary>NativeAOT-safe recording and JSON helpers for declared telemetry events (manual 51).</summary>
    public static class Telemetry
    {
        public static bool RecordJson(string name, string payloadJson) =>
            !string.IsNullOrEmpty(name) && !name.Contains('\n') && !string.IsNullOrEmpty(payloadJson) &&
            FatalExit.Call("telemetry", name + "\n" + payloadJson) == "ok";

        public static bool Record<T>(in T value) where T : unmanaged, ITelemetryEvent =>
            RecordJson(T.TelemetryName, value.ToTelemetryJson());

        public static bool WriteVec2(global::System.Text.Json.Utf8JsonWriter w, Vec2 v)
        {
            if (!float.IsFinite(v.x) || !float.IsFinite(v.y)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteEndArray();
            return true;
        }
        public static bool WriteVec3(global::System.Text.Json.Utf8JsonWriter w, Vec3 v)
        {
            if (!float.IsFinite(v.x) || !float.IsFinite(v.y) || !float.IsFinite(v.z)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteNumberValue(v.z); w.WriteEndArray();
            return true;
        }
        public static bool WriteVec4(global::System.Text.Json.Utf8JsonWriter w, Vec4 v)
        {
            if (!float.IsFinite(v.x) || !float.IsFinite(v.y) || !float.IsFinite(v.z) || !float.IsFinite(v.w)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteNumberValue(v.z); w.WriteNumberValue(v.w); w.WriteEndArray();
            return true;
        }
        public static bool WriteQuat(global::System.Text.Json.Utf8JsonWriter w, Quat v)
        {
            if (!float.IsFinite(v.x) || !float.IsFinite(v.y) || !float.IsFinite(v.z) || !float.IsFinite(v.w)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteNumberValue(v.z); w.WriteNumberValue(v.w); w.WriteEndArray();
            return true;
        }
        public static bool WriteColor(global::System.Text.Json.Utf8JsonWriter w, Color v)
        {
            if (!float.IsFinite(v.r) || !float.IsFinite(v.g) || !float.IsFinite(v.b) || !float.IsFinite(v.a)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.r); w.WriteNumberValue(v.g); w.WriteNumberValue(v.b); w.WriteNumberValue(v.a); w.WriteEndArray();
            return true;
        }
        public static bool WriteVec3d(global::System.Text.Json.Utf8JsonWriter w, Vec3d v)
        {
            if (!double.IsFinite(v.x) || !double.IsFinite(v.y) || !double.IsFinite(v.z)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteNumberValue(v.z); w.WriteEndArray();
            return true;
        }
        public static bool WriteQuatd(global::System.Text.Json.Utf8JsonWriter w, Quatd v)
        {
            if (!double.IsFinite(v.x) || !double.IsFinite(v.y) || !double.IsFinite(v.z) || !double.IsFinite(v.w)) return false;
            w.WriteStartArray(); w.WriteNumberValue(v.x); w.WriteNumberValue(v.y); w.WriteNumberValue(v.z); w.WriteNumberValue(v.w); w.WriteEndArray();
            return true;
        }
    }

    public static unsafe class Schema<T> where T : unmanaged, ISchemaType
    {
        /// <summary>The running engine has the type: a type of a module's client, server or editor library is absent where that library is.</summary>
        public static bool IsDeclared => Engine.Api->type_layout(T.TypeHash) != 0;
        /// <summary>engine and script disagree on a layout: a stale generated surface or a mismatched build</summary>
        public static bool LayoutMatches => Engine.Api->type_layout(T.TypeHash) == T.LayoutHash;
    }

    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class SchemaAttribute : Attribute
    {
        public SchemaAttribute(string name) { Name = name; }
        public string Name { get; }
        public uint Version { get; set; } = 1;
        public ulong Hash { get; set; }
        public bool Component { get; set; }
        public bool Event { get; set; }
        public EventRoute Route { get; set; }
        public bool Admission { get; set; }
        public bool Telemetry { get; set; }
        public TelemetryCategory Category { get; set; }
    }

    /// <summary>A C# event payload; the source generator registers it with the engine like a schema struct.</summary>
    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class EventAttribute : Attribute
    {
        public EventAttribute(string? name = null, uint version = 1) { Name = name; Version = version; }
        public string? Name { get; }
        public uint Version { get; }
        public EventRoute Route { get; set; }
        /// <summary>a client-to-server event its sender's open admission does not hold: the game's own admission reads it (manual 27, "Events and RPCs")</summary>
        public bool Admission { get; set; }
    }

    /// <summary>A versioned C# telemetry event payload; the source generator registers it and generates its recording surface (manual 51).</summary>
    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class TelemetryEventAttribute : Attribute
    {
        public TelemetryEventAttribute(string? name = null, uint version = 1) { Name = name; Version = version; }
        public string? Name { get; }
        public uint Version { get; }
        public TelemetryCategory Category { get; set; }
    }

    /// <summary>A C# component or schema struct; the source generator registers it with the engine.</summary>
    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class ComponentAttribute : Attribute
    {
        /// <summary>A component of this name (the struct's by default) and schema version.</summary>
        public ComponentAttribute(string? name = null, uint version = 1) { Name = name; Version = version; }
        public string? Name { get; }
        public uint Version { get; }
        /// <summary>a per-row enable bit: switched without moving the entity, queries skip a row whose bit is off</summary>
        public bool Enableable { get; set; }
    }

    /// <summary>A shared component: at most 8 bytes of plain fields, its value partitions chunks (JAGE0006 refuses a larger one).</summary>
    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class SharedComponentAttribute : Attribute
    {
        public SharedComponentAttribute(string? name = null) { Name = name; }
        public string? Name { get; }
    }

    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class SchemaStructAttribute : Attribute
    {
        public SchemaStructAttribute(string? name = null, uint version = 1) { Name = name; Version = version; }
        public string? Name { get; }
        public uint Version { get; }
    }

    [AttributeUsage(AttributeTargets.Enum)]
    public sealed class SchemaEnumAttribute : Attribute
    {
        public SchemaEnumAttribute(string? name = null) { Name = name; }
        public string? Name { get; }
    }

    /// <summary>A schema migration step for a persisted component, applied to a static method taking JsonObject (manual 03, 22, 33).</summary>
    [AttributeUsage(AttributeTargets.Method, AllowMultiple = false)]
    public sealed class MigrationAttribute : Attribute
    {
        public MigrationAttribute(Type target, uint from) { Target = target; From = from; }
        public Type Target { get; }
        public uint From { get; }
    }

    /// <summary>Names the StringId or integer field that identifies each entry of a struct buffer.</summary>
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class KeyedAttribute : Attribute
    {
        /// <summary>Declare the key by its schema field name.</summary>
        public KeyedAttribute(string field) { Field = field; }
        /// <summary>The key field in the element struct.</summary>
        public string Field { get; }

        /// <summary>Build a property path for one text key or one of its members.</summary>
        public static string Path(string list, string key, string? member = null)
        {
            string encoded = key.Replace("%", "%25").Replace(".", "%2E").Replace("[", "%5B").Replace("]", "%5D").Replace("/", "%2F");
            return list + "[" + encoded + (string.IsNullOrEmpty(member) ? "" : "." + member) + "]";
        }

        /// <summary>Build a property path for one integer key or one of its members.</summary>
        public static string Path<T>(string list, T key, string? member = null) where T : System.Numerics.IBinaryInteger<T>
            => Path(list, key.ToString(null, System.Globalization.CultureInfo.InvariantCulture), member);
    }

    /// <summary>What System.Text.Json passes to an engine type's second constructor, the one that leaves every member at 0: a member the text leaves out stays 0.</summary>
    public readonly struct FromJson { }

    /// <summary>The members `new T()` of an engine type starts at another value than 0 since this release: path, zero and new value of each. Read by the analyser's note JAGE0021 and leaves with it.</summary>
    [AttributeUsage(AttributeTargets.Struct)]
    public sealed class NewDefaultsAttribute : Attribute
    {
        public NewDefaultsAttribute(params string[] members) { Members = members; }
        public string[] Members { get; }
    }

    [AttributeUsage(AttributeTargets.Field)] public sealed class ReplicatedAttribute : Attribute { }
    [AttributeUsage(AttributeTargets.Field)] public sealed class PredictedAttribute : Attribute { }
    // Replicated, and remote clients interpolate it between snapshots (chapter 27).
    [AttributeUsage(AttributeTargets.Field)] public sealed class InterpolatedAttribute : Attribute { }
    // a replicated field only the ghost's owner receives, or everyone but the owner (manual 27)
    [AttributeUsage(AttributeTargets.Field)] public sealed class OwnerOnlyAttribute : Attribute { }
    [AttributeUsage(AttributeTargets.Field)] public sealed class NonOwnerOnlyAttribute : Attribute { }
    [AttributeUsage(AttributeTargets.Field)] public sealed class HiddenAttribute : Attribute { }
    // an input's field that stays on the client: its commands leave it out and the server sees the default (manual 27)
    [AttributeUsage(AttributeTargets.Field)] public sealed class NotSentAttribute : Attribute { }
    // a component, or a component's field, that no save record holds: a restore keeps the entity's own value (manual 33)
    [AttributeUsage(AttributeTargets.Struct | AttributeTargets.Field)] public sealed class NotSavedAttribute : Attribute { }
    /// <summary>Transfer this component between zone servers without writing it to a save.</summary>
    [AttributeUsage(AttributeTargets.Struct)] public sealed class CarryOnHandoverAttribute : Attribute { }
    [AttributeUsage(AttributeTargets.Field)] public sealed class EcefAttribute : Attribute { }
    /// <summary>A float lane that wraps every Period (an angle in degrees: 360): replication compares two values modulo it (chapter 03).</summary>
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class PeriodAttribute : Attribute { public PeriodAttribute(double period) { Period = period; } public double Period { get; } }
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class RangeAttribute : Attribute { public RangeAttribute(double min, double max) { Min = min; Max = max; } public double Min { get; } public double Max { get; } }
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class MinAttribute : Attribute { public MinAttribute(double min) { Min = min; } public double Min { get; } }
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class MaxAttribute : Attribute { public MaxAttribute(double max) { Max = max; } public double Max { get; } }

    /// <summary>The asset type an AssetRef or LocalizedAsset field names, as the Tag of the C++ declaration does.</summary>
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class AssetTypeAttribute : Attribute { public AssetTypeAttribute(string name) { Name = name; } public string Name { get; } }

    /// <summary>A replicated field travels with Bits bits per component over [Min, Max], or in steps of a precision over any value (chapter 03).</summary>
    [AttributeUsage(AttributeTargets.Field)]
    public sealed class QuantizedAttribute : Attribute
    {
        public const uint Step = 65534;
        public QuantizedAttribute(uint bits, double min, double max) { Bits = bits; Min = min; Max = max; }
        public QuantizedAttribute(double step) { Bits = Step; Min = step; Max = 0; }
        public uint Bits { get; }
        public double Min { get; }
        public double Max { get; }
        public double Precision => Bits == Step ? Min : (Max - Min) / (global::System.Math.Pow(2, Bits) - 1);
    }

    /// <summary>A Buffer field of an engine component: the owning type and the field's index.</summary>
    public readonly struct FieldRef
    {
        public FieldRef(ulong type, uint field) { Type = type; Field = field; }
        public ulong Type { get; }
        public uint Field { get; }
    }

    /// <summary>A tweenable field of a component: its type hash, byte offset, schema kind and component count.</summary>
    public readonly struct FieldRef<T> where T : unmanaged
    {
        public FieldRef(ulong type, uint offset, Jage.Native.Kind kind, byte components)
        {
            Type = type;
            Offset = offset;
            Kind = kind;
            Components = components;
        }
        public ulong Type { get; }
        public uint Offset { get; }
        public Jage.Native.Kind Kind { get; }
        public byte Components { get; }
    }

    [StructLayout(LayoutKind.Explicit, Size = 16)]
    internal unsafe struct DynamicBufferHeader
    {
#pragma warning disable CS0169
        [FieldOffset(0)] private ulong _align;
#pragma warning restore CS0169
        [FieldOffset(0)] public void* heap;
        [FieldOffset(8)] public uint count;
        [FieldOffset(12)] public uint capacity;
    }

    /// <summary>An engine Buffer field: this header, its inline elements after it inside the component; read by ref, resize via World.ResizeBuffer.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct DynamicBuffer<T> where T : unmanaged
    {
        private DynamicBufferHeader _h;

        public readonly int Length => (int)_h.count;
        public readonly bool IsEmpty => _h.count == 0;
        public readonly int Capacity => (int)_h.capacity;
        public readonly bool OnHeap => _h.heap != null;
        private T* Elements => _h.heap != null ? (T*)_h.heap : (T*)((byte*)Unsafe.AsPointer(ref this) + 16);
        public Span<T> AsSpan() => new(Elements, (int)_h.count);
        public readonly ReadOnlySpan<T> AsReadOnlySpan() => new(_h.heap != null ? (T*)_h.heap : (T*)((byte*)Unsafe.AsPointer(ref Unsafe.AsRef(in this)) + 16), (int)_h.count);
        public ref T this[int i]
        {
            get
            {
                if ((uint)i >= _h.count) throw new IndexOutOfRangeException();
                return ref Elements[i];
            }
        }
    }

    /// <summary>A list field of a C# component: elements in engine memory, resized through the ABI.</summary>
    [StructLayout(LayoutKind.Sequential)]
    public unsafe struct Buffer<T> where T : unmanaged
    {
        private JageBuffer _h;

        public readonly int Length => (int)_h.count;
        public readonly bool IsEmpty => _h.count == 0;
        public Span<T> AsSpan() => new(_h.data, (int)_h.count);
        public readonly ReadOnlySpan<T> AsReadOnlySpan() => new(_h.data, (int)_h.count);
        public ref T this[int i]
        {
            get
            {
                if ((uint)i >= _h.count) throw new IndexOutOfRangeException();
                return ref ((T*)_h.data)[i];
            }
        }

        public void Resize(int n)
        {
            if (_h.element_size == 0) _h.element_size = (uint)sizeof(T);
            Engine.Api->script_buffer_resize((JageBuffer*)Unsafe.AsPointer(ref _h), (uint)n);
        }

        public void Add(in T value)
        {
            Resize((int)_h.count + 1);
            ((T*)_h.data)[_h.count - 1] = value;
        }

        public void RemoveRange(int index, int count)
        {
            int n = (int)_h.count;
            if (index < 0 || count < 0 || index + count > n) throw new ArgumentOutOfRangeException(nameof(index));
            AsSpan().Slice(index + count).CopyTo(AsSpan().Slice(index));
            Resize(n - count);
        }

        public void RemoveAt(int index) => RemoveRange(index, 1);
        public void Clear() => Resize(0);
    }
}

namespace Jage.Hosting
{
    /// <summary>Native-to-managed bridge for [Migration] steps: parses UTF-8 JSON into a JsonObject and writes the result back in engine memory.</summary>
    public static unsafe class MigrationTrampoline
    {
        public static int Run(byte* json, uint length, byte** outText, uint* outLength, delegate*<System.Text.Json.Nodes.JsonObject, void> step)
        {
            if (json == null || outText == null || outLength == null || step == null) return 0;
            *outText = null;
            *outLength = 0;
            try
            {
                if (System.Text.Json.Nodes.JsonNode.Parse(new ReadOnlySpan<byte>(json, (int)length)) is not System.Text.Json.Nodes.JsonObject obj)
                {
                    Log.Error("managed", "schema migration step input is not a JSON object");
                    return 0;
                }
                step(obj);
                var buf = new System.Buffers.ArrayBufferWriter<byte>((int)length + 64);
                using (var writer = new System.Text.Json.Utf8JsonWriter(buf)) obj.WriteTo(writer);
                ReadOnlySpan<byte> utf8 = buf.WrittenSpan;
                byte* mem = (byte*)Engine.Api->memory_alloc((ulong)utf8.Length, 1);
                if (mem == null) return 0;
                utf8.CopyTo(new Span<byte>(mem, utf8.Length));
                *outText = mem;
                *outLength = (uint)utf8.Length;
                return 1;
            }
            catch (Exception e)
            {
                Fault.Report("managed", "schema migration step threw", e);
                return 0;
            }
        }
    }
}
