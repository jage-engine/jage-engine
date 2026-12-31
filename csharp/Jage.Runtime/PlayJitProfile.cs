// source: own, manual 22 "Preparing gameplay methods"
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Diagnostics.Tracing;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Reflection.Emit;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

namespace Jage.Hosting
{
    // One opt-in development play. Nothing in the listener holds a game object, method or assembly.
    internal sealed class PlayJitProfile
    {
        private const int Limit = 8192;
        private const int Header = 0x31504653;
        private const int DeliverySeconds = 30;
        private readonly string _file;
        private readonly byte[] _version;
        private readonly Module[] _modules;
        private readonly Trace _trace;

        private sealed class Trace : EventListener
        {
            private readonly Dictionary<ulong, int> _methods = new();
            private readonly ManualResetEventSlim _delivered = new();
            private static int s_marks;
            private volatile string? _mark;

            public bool Enabled { get; }

            public Trace()
            {
                foreach (var source in EventSource.GetSources())
                {
                    if (source.Name != "Microsoft-Windows-DotNETRuntime") continue;
                    EnableEvents(source, EventLevel.Verbose, (EventKeywords)0x10);
                    Enabled = true;
                }
            }

            protected override void OnEventWritten(EventWrittenEventArgs ev)
            {
                // MethodJittingStarted exposes a method handle, a metadata token and the method's name on CoreCLR.
                if (ev.EventId != 145 || ev.Payload is not { Count: >= 6 } p) return;
                if (_mark is string mark && p[5] is string name && name == mark) { _delivered.Set(); return; }
                if (p[0] is not ulong id || p[2] is not uint token || token >> 24 != 6) return;
                lock (_methods)
                    if (_methods.Count < Limit) _methods.TryAdd(id, (int)token);
            }

            // Null when the runtime did not deliver the earlier events in time.
            [RequiresDynamicCode("compiles a marker method")]
            public Dictionary<ulong, int>? Finish()
            {
                try
                {
                    if (!Enabled) return null;
                    string mark = "JagePlayJitMark" + Interlocked.Increment(ref s_marks).ToString(CultureInfo.InvariantCulture);
                    _mark = mark;
                    var marker = new DynamicMethod(mark, null, null);
                    marker.GetILGenerator().Emit(OpCodes.Ret);
                    // A new thread's event wakes the dispatcher, which delivers the older events first.
                    var thread = new Thread((ThreadStart)marker.CreateDelegate(typeof(ThreadStart))) { IsBackground = true };
                    thread.Start();
                    thread.Join();
                    if (!_delivered.Wait(TimeSpan.FromSeconds(DeliverySeconds))) return null;
                }
                finally { Dispose(); }
                lock (_methods) return new(_methods);
            }
        }

        private PlayJitProfile(string file, byte[] version, Module[] modules)
        {
            _file = file;
            _version = version;
            _modules = modules;
            _trace = new Trace();
        }

        [RequiresUnreferencedCode("resolves game methods in the hosted runtime")]
        private static MethodInfo? Find(Module module, int token)
        {
            if ((token >> 24) != 6) return null;
            try
            {
                if (module.ResolveMethod(token) is MethodInfo m && !m.ContainsGenericParameters && !m.IsAbstract &&
                    (m.Attributes & MethodAttributes.PinvokeImpl) == 0 && m.GetMethodBody() != null) return m;
            }
            catch (Exception) { }
            return null;
        }

        [RequiresUnreferencedCode("resolves game methods in the hosted runtime")]
        private static bool Replay(string file, byte[] version, Module[] modules)
        {
            if (!File.Exists(file)) return false;
            using var stream = File.OpenRead(file);
            const int digest = 32;
            long size = stream.Length - digest;
            if (size < 48 || size > 40 + Limit * 8) return false;
            var payload = new byte[(int)size];
            stream.ReadExactly(payload);
            Span<byte> expected = stackalloc byte[digest];
            stream.ReadExactly(expected);
            if (!expected.SequenceEqual(SHA256.HashData(payload))) return false;
            using var input = new BinaryReader(new MemoryStream(payload));
            if (input.ReadInt32() != Header || !version.AsSpan().SequenceEqual(input.ReadBytes(version.Length))) return false;
            int count = input.ReadInt32();
            if (count < 1 || size != 40L + count * 8L) return false;
            var methods = new List<MethodInfo>(count);
            for (int i = 0; i < count; ++i)
            {
                int index = input.ReadInt32(), token = input.ReadInt32();
                if ((uint)index >= (uint)modules.Length || Find(modules[index], token) is not MethodInfo method) return false;
                methods.Add(method);
            }
            int prepared = 0;
            foreach (var method in methods)
            {
                try { RuntimeHelpers.PrepareMethod(method.MethodHandle); ++prepared; }
                catch (Exception) { }
            }
            Log.Info("managed", $"play JIT prepared {prepared} of {count} methods");
            return prepared != 0;
        }

        [RequiresUnreferencedCode("loads game code")]
        public static PlayJitProfile? Begin(AssemblyLoadContext context, string path)
        {
            try
            {
                string root = Application.TemporaryCachePath;
                if (string.IsNullOrEmpty(root)) return null;
                var modules = new List<Module>();
                foreach (var a in context.Assemblies) if (!a.IsDynamic) modules.Add(a.ManifestModule);
                if (modules.Count == 0) return null;
                modules.Sort((a, b) => a.ModuleVersionId.CompareTo(b.ModuleVersionId));
                using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
                foreach (var m in modules) hash.AppendData(m.ModuleVersionId.ToByteArray());
                byte[] version = hash.GetHashAndReset();
                string key = Convert.ToHexString(SHA256.HashData(Encoding.UTF8.GetBytes(Path.GetFullPath(path))));
                string file = Path.Combine(root, "play-jit", key + ".bin");
                var loaded = modules.ToArray();
                var start = Stopwatch.GetTimestamp();
                if (Replay(file, version, loaded))
                {
                    Log.Info("managed", $"play JIT preparation took {Stopwatch.GetElapsedTime(start).TotalMilliseconds:F2} ms");
                    return null;
                }
                Log.Info("managed", "play JIT learning methods for the next run");
                return new PlayJitProfile(file, version, loaded);
            }
            catch (Exception e) { Log.Info("managed", $"play JIT unavailable: {e.Message}"); }
            return null;
        }

        [RequiresUnreferencedCode("resolves game methods in the hosted runtime")]
        [RequiresDynamicCode("compiles a marker method")]
        public void Finish()
        {
            try
            {
                if (_trace.Finish() is not Dictionary<ulong, int> events)
                {
                    Log.Info("managed", _trace.Enabled
                        ? $"play JIT profile not saved: the runtime did not deliver its compilation events within {DeliverySeconds} s"
                        : "play JIT profile not saved: the runtime's event source is unavailable");
                    return;
                }
                var rows = new SortedSet<(int Index, int Token)>();
                // A token alone can refer to an unrelated method in another module or another load of the game.
                foreach (var (id, token) in events)
                {
                    for (int i = 0; i < _modules.Length; ++i)
                    {
                        if (Find(_modules[i], token) is not MethodInfo method || (ulong)(nuint)method.MethodHandle.Value != id) continue;
                        rows.Add((i, token));
                        break;
                    }
                }
                if (rows.Count == 0)
                {
                    Log.Info("managed", "play JIT profile not saved: no game method was compiled");
                    return;
                }
                Directory.CreateDirectory(Path.GetDirectoryName(_file)!);
                using var buffer = new MemoryStream();
                using (var writer = new BinaryWriter(buffer, Encoding.UTF8, true))
                {
                    writer.Write(Header);
                    writer.Write(_version);
                    writer.Write(rows.Count);
                    foreach (var (index, token) in rows) { writer.Write(index); writer.Write(token); }
                }
                var payload = buffer.ToArray();
                string temp = _file + "." + Path.GetRandomFileName();
                var stream = File.Open(temp, FileMode.CreateNew, FileAccess.Write, FileShare.None);
                try
                {
                    using (stream)
                    {
                        stream.Write(payload);
                        stream.Write(SHA256.HashData(payload));
                    }
                    File.Move(temp, _file, true);
                }
                finally { File.Delete(temp); }
                Log.Info("managed", $"play JIT saved {rows.Count} methods");
            }
            catch (Exception e) { Log.Info("managed", $"play JIT profile not saved: {e.Message}"); }
        }
    }
}
