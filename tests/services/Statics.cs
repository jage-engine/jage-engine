// The runtime's statics after the last game left (manual 22, "Runtime statics"): no public static event and no public event of a singleton keeps a handler.
using System;
using System.Collections.Generic;
using System.IO;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        public sealed class StaticMarker
        {
            public void None() { }
            public void One<T>(T a) { _ = a; }
            public void Two<T1, T2>(T1 a, T2 b) { _ = a; _ = b; }
            public void Three<T1, T2, T3>(T1 a, T2 b, T3 c) { _ = a; _ = b; _ = c; }
            public bool Allow() => true;
        }

        // scripting.clr_statics: one marker per event, held only by the event; the argument is the report's path, the result the failures
        [UnmanagedCallersOnly]
        public static int StaticHandlersKeptAfterExit(byte* utf8, int length)
        {
            string output = Encoding.UTF8.GetString(utf8, length);
            var held = new List<(string Name, WeakReference Marker)>();
            var lines = new StringBuilder();
            int failures = SubscribeEverywhere(held, lines);
            Jage.Hosting.GameRunner.Exit();
            for (int i = 0; i < 4; ++i)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            foreach (var (name, marker) in held)
            {
                if (!marker.IsAlive) continue;
                lines.Append("kept ").Append(name).Append('\n');
                ++failures;
            }
            File.WriteAllText(output, "subscribed " + held.Count + "\n" + lines);
            return failures;
        }

        // members that hold an object a game made, released with the unit that made it (manual 22, "Runtime statics"), with the release
        private static readonly Dictionary<string, string> MadeByAGame = new()
        {
            ["Jage.Input.RebindOperation.Active"] = "the running rebinding operation: RebindManager.Release in Unit.Release",
        };

        // every public static event, and every public event of an object a public static property or field of the runtime holds
        private static List<(string Name, EventInfo Event, object? Owner)> Holders(StringBuilder lines, ref int failures)
        {
            var found = new List<(string, EventInfo, object?)>();
            var seen = new HashSet<object>(ReferenceEqualityComparer.Instance);
            Assembly runtime = typeof(Jage.Capture).Assembly;
            foreach (Type type in runtime.GetTypes())
            {
                EventInfo[] statics = type.GetEvents(BindingFlags.Public | BindingFlags.Static);
                if (type.ContainsGenericParameters)
                {
                    if (statics.Length > 0) { lines.Append("unscanned ").Append(type.FullName).Append(": a generic type's static events\n"); ++failures; }
                    continue;
                }
                foreach (EventInfo ev in statics) found.Add((type.FullName + "." + ev.Name, ev, null));
                var members = new List<(string Name, Type Type, Func<object?> Read)>();
                foreach (PropertyInfo property in type.GetProperties(BindingFlags.Public | BindingFlags.Static))
                    if (property.GetIndexParameters().Length == 0 && property.GetMethod != null) members.Add((property.Name, property.PropertyType, () => property.GetValue(null)));
                foreach (FieldInfo field in type.GetFields(BindingFlags.Public | BindingFlags.Static))
                    members.Add((field.Name, field.FieldType, () => field.GetValue(null)));
                foreach (var (name, memberType, read) in members)
                {
                    if (memberType.Assembly != runtime || !memberType.IsClass || typeof(Delegate).IsAssignableFrom(memberType)) continue;
                    EventInfo[] events = memberType.GetEvents(BindingFlags.Public | BindingFlags.Instance);
                    if (events.Length == 0) continue;
                    object? value = read();
                    if (value == null && MadeByAGame.ContainsKey(type.FullName + "." + name)) continue;
                    if (value == null) { lines.Append("unscanned ").Append(type.FullName).Append('.').Append(name).Append(": null at the scan\n"); ++failures; continue; }
                    if (!seen.Add(value)) continue;
                    foreach (EventInfo ev in events) found.Add((type.FullName + "." + name + "." + ev.Name, ev, value));
                }
            }
            return found;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int SubscribeEverywhere(List<(string Name, WeakReference Marker)> held, StringBuilder lines)
        {
            int failures = 0;
            foreach (var (name, ev, owner) in Holders(lines, ref failures)) failures += Bind(name, ev, owner, held, lines);
            return failures;
        }

        // services.statics_units: the first game's own settings class as the next server's settings, set while no unit's code runs
        [UnmanagedCallersOnly]
        public static int SetNextOutsideAGame(byte* utf8, int length)
        {
            _ = utf8;
            _ = length;
            foreach (Assembly game in AppDomain.CurrentDomain.GetAssemblies())
            {
                Type? probe = game.GetName().Name == "TestGame" ? game.GetType("TestGame.StaticHandlersProbe") : null;
                if (probe?.GetField("First", BindingFlags.NonPublic | BindingFlags.Static)?.GetValue(null) is not true) continue;
                probe.GetMethod("SetNext", BindingFlags.NonPublic | BindingFlags.Static)!.Invoke(null, null);
                return Jage.ServerSettings.Next?.GetType().Assembly == game ? 1 : 0;
            }
            return 0;
        }

        // services.statics_units: each holder's handler count, "<name> <count>" per line; the argument is the report's path
        [UnmanagedCallersOnly]
        public static int StaticHandlerCounts(byte* utf8, int length)
        {
            string output = Encoding.UTF8.GetString(utf8, length);
            var lines = new StringBuilder();
            int failures = 0;
            foreach (var (name, ev, owner) in Holders(lines, ref failures))
            {
                FieldInfo? field = Backing(ev, owner == null);
                if (field == null) { lines.Append("unbacked ").Append(name).Append('\n'); ++failures; continue; }
                int count = field.GetValue(owner) is Delegate d ? d.GetInvocationList().Length : 0;
                lines.Append(name).Append(' ').Append(count).Append('\n');
            }
            foreach (var (name, type, holder, field) in Setters)
            {
                Type? t = typeof(Jage.NetWorlds).Assembly.GetType(type);
                object? owner = holder == null ? null : t?.GetProperty(holder, BindingFlags.Public | BindingFlags.Static)?.GetValue(null);
                FieldInfo? f = t?.GetField(field, BindingFlags.NonPublic | (holder == null ? BindingFlags.Static : BindingFlags.Instance));
                if (f == null) { lines.Append("unbacked ").Append(name).Append('\n'); ++failures; continue; }
                int count = (holder == null || owner != null) && f.GetValue(owner) is Delegate d ? d.GetInvocationList().Length : 0;
                lines.Append(name).Append(' ').Append(count).Append('\n');
            }
            // what a game sets for its server
            lines.Append("set Sessions.TicketSource ").Append(Jage.Sessions.TicketSource == null ? 0 : 1).Append('\n');
            lines.Append("set ServerSettings.Parsers ").Append(Jage.ServerSettings.Parsers.FindAll(p => p.GetType().Assembly != typeof(Jage.ServerSettings).Assembly).Count).Append('\n');
            lines.Append("set ServerSettings.GameOptions ").Append(Jage.ServerSettings.GameOptions.Contains("--tg-option") ? 1 : 0).Append('\n');
            lines.Append("set ServerSettings.Next ").Append(Jage.ServerSettings.Next != null ? 1 : 0).Append('\n');
            File.WriteAllText(output, lines.ToString());
            return failures;
        }

        // the callbacks a game sets, whose last call replaces the delegate: name, type, the static property holding the object, the field
        private static readonly (string Name, string Type, string? Holder, string Field)[] Setters =
        {
            ("set LocalizationManager.Current.DeviceLanguageDetector", "Jage.LocalizationManager", "Current", "_deviceDetector"),
            ("set PackKeys.SetProvider", "Jage.PackKeys", null, "_provider"),
            ("set AudioDirector.Instance.SetRollSource", "Jage.Audio.AudioDirector", "Instance", "_roll"),
            ("set NetWorlds.SetInstaller", "Jage.NetWorlds", null, "_install"),
        };

        // the field an event keeps its handlers in: the one of its delegate type, by name when there are several
        private static FieldInfo? Backing(EventInfo ev, bool isStatic)
        {
            BindingFlags flags = BindingFlags.NonPublic | BindingFlags.Public | (isStatic ? BindingFlags.Static : BindingFlags.Instance);
            var candidates = new List<FieldInfo>();
            foreach (FieldInfo f in ev.DeclaringType!.GetFields(flags)) if (f.FieldType == ev.EventHandlerType) candidates.Add(f);
            if (candidates.Count == 1) return candidates[0];
            string wanted = ev.Name.ToLowerInvariant();
            foreach (FieldInfo f in candidates) if (f.Name.TrimStart('_').ToLowerInvariant() == wanted) return f;
            return null;
        }

        private static int Bind(string name, EventInfo ev, object? owner, List<(string Name, WeakReference Marker)> held, StringBuilder lines)
        {
            Type handler = ev.EventHandlerType!;
            MethodInfo invoke = handler.GetMethod("Invoke")!;
            ParameterInfo[] parameters = invoke.GetParameters();
            var types = new Type[parameters.Length];
            bool plain = true;
            for (int i = 0; i < parameters.Length; ++i)
            {
                types[i] = parameters[i].ParameterType;
                plain &= !types[i].IsByRef && !types[i].IsByRefLike && !types[i].IsPointer;
            }
            string method = invoke.ReturnType == typeof(bool) && types.Length == 0 ? "Allow"
                : invoke.ReturnType != typeof(void) ? ""
                : types.Length switch { 0 => "None", 1 => "One", 2 => "Two", 3 => "Three", _ => "" };
            MethodInfo? target = method.Length == 0 || !plain ? null : typeof(StaticMarker).GetMethod(method);
            if (target == null)
            {
                lines.Append("unbound ").Append(name).Append(' ').Append(handler).Append('\n');
                return 1;
            }
            if (types.Length > 0) target = target.MakeGenericMethod(types);
            var marker = new StaticMarker();
            ev.AddEventHandler(owner, Delegate.CreateDelegate(handler, marker, target));
            held.Add((name, new WeakReference(marker)));
            return 0;
        }
    }
}
