// source: own, manual 14 "Editor code"
using System;
using System.Buffers;
using System.Collections.Generic;
using System.Collections.Concurrent;
using System.IO;
using System.Runtime.Loader;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;

namespace Jage.Editor
{
    /// <summary>The compiler writes the calls to this table from the declarations in the editor folder.</summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public sealed partial class EditorRegistration
    {
        private static readonly Dictionary<int, EditorRegistration> Units = new();
        private readonly EditorContext _context;
        private readonly Dictionary<string, Entry> _names = new(StringComparer.Ordinal);
        private readonly List<Entry> _entries = new();

        private EditorRegistration(string folder) { _context = new EditorContext(folder); }

        private sealed partial class Entry
        {
            internal required string Name;
            internal required string Kind;
            internal required string Target;
            internal Func<EditorExtension>? Create;
            internal EditorExtension? Instance;
            internal bool Enabled;
            internal string Fault = "";
            internal bool Report;
            private long _calls, _ticks, _bytes;

            internal bool Enter(Action call)
            {
                if (!Enabled || Fault.Length != 0) return false;
                ++_calls;
                var allocations = ThreadAllocations.Start();
                long start = Stopwatch.GetTimestamp();
                Exception? failure = null;
                try { call(); }
                catch (Exception e) { failure = e; }
                finally
                {
                    _ticks += Stopwatch.GetTimestamp() - start;
                    if (allocations.TryRead(out long bytes)) _bytes += bytes;
                }
                if (failure == null) return true;
                Fault = Describe(failure);
                Report = true;
                Instance = null;
                Inspector = null;
                ClosePanel();
                return false;
            }

            internal void SetEnabled(EditorContext context, bool enable)
            {
                if (Enabled == enable || Fault.Length != 0) return;
                if (enable)
                {
                    Enabled = true;
                    if (Create != null) Enter(() => { Instance = Create(); Instance.Start(context); });
                }
                else
                {
                    if (Instance is EditorExtension tool) Enter(() => tool.Stop(context));
                    Instance = null;
                    Inspector = null;
                    ClosePanel();
                    Enabled = false;
                }
            }

            internal void Write(Utf8JsonWriter json)
            {
                json.WriteStartObject();
                json.WriteString("name", Name);
                json.WriteString("kind", Kind);
                json.WriteString("target", Target);
                WriteCommand(json);
                if (CreatePanel != null) json.WriteString("corner", Corner.ToString());
                WriteGizmo(json);
                json.WriteString("state", Fault.Length != 0 ? "faulted" : Enabled ? "enabled" : "disabled");
                json.WriteString("fault", Fault);
                json.WriteBoolean("report", Report);
                json.WriteNumber("calls", _calls);
                json.WriteNumber("time_ns", (long)(_ticks * (1_000_000_000.0 / Stopwatch.Frequency)));
                json.WriteNumber("bytes", _bytes);
                json.WriteEndObject();
                Report = false;
            }
        }

        private static string Describe(Exception e)
        {
            try { return e.ToString(); }
            catch (Exception) { return e.GetType().Name + " (cannot format the exception)"; }
        }

        private void Register(Entry entry)
        {
            if (string.IsNullOrWhiteSpace(entry.Name) || !_names.TryAdd(entry.Name, entry))
            {
                Log.Error("extension", $"Each editor extension needs a distinct name. Check '{entry.Name}'.");
                return;
            }
            _entries.Add(entry);
        }

        /// <summary>Registers one class marked with <see cref="EditorExtensionAttribute"/>.</summary>
        public void Add(string name, Func<EditorExtension> create)
            => Register(new Entry { Name = name, Target = "", Kind = "extension", Create = create });

        private void Start(JsonElement disabled)
        {
            var off = new HashSet<string>(StringComparer.Ordinal);
            foreach (var name in disabled.EnumerateArray()) off.Add(name.GetString()!);
            foreach (var entry in _entries)
                if (!off.Contains(entry.Name)) entry.SetEnabled(_context, true);
        }

        private void Stop()
        {
            for (int i = _entries.Count - 1; i >= 0; --i) _entries[i].SetEnabled(_context, false);
        }

        private string Invoke(string action, JsonElement request, Utf8JsonWriter json)
        {
            string name = request.GetProperty("name").GetString()!;
            if (!_names.TryGetValue(name, out Entry? entry)) return "No editor extension named " + name + ". See extension.list.";
            if (entry.Fault.Length != 0) return name + " is faulted. Reload the scripts before using it again.";
            if (action == "panel") return ReadPanel(entry, request, json);
            if (action == "inspect") return Inspect(entry, request, json);
            if (action == "reject")
            {
                entry.Enter(() => throw new InvalidOperationException(request.GetProperty("reason").GetString()));
                return entry.Fault;
            }
            if (action == "command") return RunCommand(entry, request, json);
            if (action is "enable" or "disable") entry.SetEnabled(_context, action == "enable");
            else return "Unknown editor extension action " + action;
            return entry.Fault.Length == 0 ? "" : name + " failed: " + entry.Fault;
        }

        private AssemblyLoadContext? _package;
        private static readonly ConcurrentDictionary<int, WeakReference> Leaving = new();

        private unsafe void RegisterPackage(Exchange* exchange)
        {
            _package = new AssemblyLoadContext("Editor package", isCollectible: true);
            using var stream = new UnmanagedMemoryStream(exchange->Assembly, exchange->Size);
            var assembly = _package.LoadFromStream(stream);
            var register = assembly.GetType("Jage.Generated.EditorEntries")?.GetMethod("Register");
            if (register == null) throw new InvalidOperationException("Rebuild the editor package with the JAGE editor generator.");
            register.CreateDelegate<Action<object>>()(this);
        }

        private void Leave(int handle)
        {
            if (_package == null) return;
            Leaving[handle] = new WeakReference(_package);
            _package.Unload();
            _package = null;
        }

        private static bool CollectPackage(int handle)
        {
            if (!Leaving.TryRemove(handle, out var weak)) return false;
            for (int i = 0; i < 8 && weak.IsAlive; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            return !weak.IsAlive;
        }

        private static unsafe void Dispatch(JsonElement request, Utf8JsonWriter json, Exchange* exchange)
        {
            int handle = request.GetProperty("handle").GetInt32();
            string action = request.GetProperty("action").GetString()!;
            string error = "";
            json.WriteStartObject();
            EditorRegistration? unit;
            if (action == "collect")
            {
                unit = null;
                json.WriteBoolean("collected", CollectPackage(handle));
            }
            else if (action == "start")
            {
                unit = new EditorRegistration(request.GetProperty("folder").GetString()!);
                try
                {
                    if (handle < 0) unit.RegisterPackage(exchange);
                    else Hosting.Host.RegisterEditor(handle, unit);
                    var taken = request.GetProperty("taken");
                    foreach (var entry in unit._entries)
                        if (taken.TryGetProperty(entry.Name, out var owner))
                            throw new InvalidOperationException($"{entry.Name} is declared by both {owner.GetString()} and {request.GetProperty("source").GetString()}. Choose a distinct name.");
                    unit.Start(request.GetProperty("disabled"));
                    Units.Add(handle, unit);
                }
                catch
                {
                    unit.Leave(handle);
                    throw;
                }
            }
            else if (action == "stop")
            {
                if (Units.Remove(handle, out unit)) { unit.Stop(); unit.Leave(handle); }
            }
            else if (Units.TryGetValue(handle, out unit)) error = unit.Invoke(action, request, json);
            else error = "Editor tools are not loaded. Build Scripts first.";

            json.WriteString("error", error);
            json.WriteStartArray("extensions");
            if (unit != null) foreach (Entry entry in unit._entries) entry.Write(json);
            json.WriteEndArray();
            json.WriteEndObject();
        }

        // The editor copies the answer before the pinned span leaves this call.
        [StructLayout(LayoutKind.Sequential)]
        private unsafe struct Exchange
        {
            public byte* Data;
            public int Length;
            public void* User;
            public delegate* unmanaged[Cdecl]<void*, byte*, int, void> Answer;
            public byte* Assembly;
            public int Size;
        }

        /// <summary>Native entry to the editor assembly. A call without a request reports the number of loaded units.</summary>
        [UnmanagedCallersOnly]
        public static unsafe int Run(byte* data, int length)
        {
            if (length == 0) return Units.Count;
            if (length != sizeof(Exchange)) return -1;
            var exchange = (Exchange*)data;
            try
            {
                using var input = JsonDocument.Parse(Encoding.UTF8.GetString(exchange->Data, exchange->Length));
                var output = new ArrayBufferWriter<byte>();
                using (var json = new Utf8JsonWriter(output)) Dispatch(input.RootElement, json, exchange);
                fixed (byte* answer = output.WrittenSpan) exchange->Answer(exchange->User, answer, output.WrittenCount);
                return 1;
            }
            catch (Exception e)
            {
                byte[] message = Encoding.UTF8.GetBytes(Describe(e));
                fixed (byte* answer = message) exchange->Answer(exchange->User, answer, message.Length);
                return -1;
            }
        }
    }
}
