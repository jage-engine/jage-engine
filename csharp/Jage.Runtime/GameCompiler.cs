// source: own, manual 22 "Preparing gameplay methods"
using System;
using System.Collections.Generic;
using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;

namespace Jage.Hosting
{
    /// <summary>Compiles a game's own methods before the thread that plays it calls them. No code of the game runs here: the runtime runs a module's
    /// initialiser before it compiles the module's first method, so those have run before.</summary>
    internal static class GameCompiler
    {
        private static int _run;
        private static readonly List<Thread> Beside = new();

        /// <summary>Ends a compile that runs, between two methods.</summary>
        internal static void Stop() => Interlocked.Increment(ref _run);

        /// <summary>Compile on threads of its own: the game's load and its first frames find what is made and compile what they reach before.</summary>
        [RequiresUnreferencedCode("reads game code")]
        internal static void Start(IReadOnlyList<Assembly> assemblies)
        {
            int run = Volatile.Read(ref _run);
            // what calls a game compiles on a deep stack
            var thread = new Thread(() => Compile(assemblies, run, Environment.ProcessorCount), 8 << 20) { IsBackground = true, Name = "jage-game-compile" };
            lock (Beside) Beside.Add(thread);
            thread.Start();
        }

        /// <summary>Ends what Start began, before the code it compiles unloads.</summary>
        internal static void End()
        {
            Thread[] running;
            lock (Beside)
            {
                if (Beside.Count == 0) return;
                running = Beside.ToArray();
                Beside.Clear();
            }
            Stop();
            foreach (Thread t in running) t.Join();
        }

        /// <summary>Whether an assembly has a module initialiser: its code runs before a method of it compiles.</summary>
        [RequiresUnreferencedCode("reads game code")]
        internal static bool HasInitialiser(Assembly assembly)
        {
            const int kModuleType = 0x02000001;  // <Module>, the first type of every module
            try { return assembly.ManifestModule.ResolveType(kModuleType).TypeInitializer != null; }
            catch (Exception) { return true; }
        }

        /// <summary>Every method of the assemblies that is no template, on up to six threads; returns once they are compiled or Stop came.</summary>
        [RequiresUnreferencedCode("reads game code")]
        internal static void Compile(IReadOnlyList<Assembly> assemblies) => Compile(assemblies, Volatile.Read(ref _run), Math.Clamp(Environment.ProcessorCount / 2, 1, 6));

        [RequiresUnreferencedCode("reads game code")]
        private static void Compile(IReadOnlyList<Assembly> assemblies, int run, int threads)
        {
            var methods = new List<RuntimeMethodHandle>();
            foreach (Assembly assembly in assemblies)
            {
                foreach (Type type in TypesOf(assembly))
                {
                    if (!type.ContainsGenericParameters) Collect(type, methods);
                    if (Volatile.Read(ref _run) != run) return;
                }
            }
            int next = 0;
            void Work()
            {
                for (int i; (i = Interlocked.Increment(ref next) - 1) < methods.Count && Volatile.Read(ref _run) == run;)
                {
                    // one that does not compile says so where the game calls it
                    try { RuntimeHelpers.PrepareMethod(methods[i]); }
                    catch (Exception) { }
                }
            }
            var others = new Thread[threads - 1];
            for (int i = 0; i < others.Length; ++i)
            {
                others[i] = new Thread(Work, 8 << 20) { IsBackground = true, Name = "jage-game-compile" };
                others[i].Start();
            }
            Work();
            foreach (Thread t in others) t.Join();
        }

        [RequiresUnreferencedCode("reads game code")]
        private static Type[] TypesOf(Assembly assembly)
        {
            try { return assembly.GetTypes(); }
            catch (ReflectionTypeLoadException e) { return Array.FindAll(e.Types, t => t != null)!; }
        }

        private static void Collect([DynamicallyAccessedMembers(DynamicallyAccessedMemberTypes.All)] Type type, List<RuntimeMethodHandle> methods)
        {
            const BindingFlags kOwn = BindingFlags.Public | BindingFlags.NonPublic | BindingFlags.Static | BindingFlags.Instance | BindingFlags.DeclaredOnly;
            try
            {
                foreach (MethodInfo m in type.GetMethods(kOwn))
                {
                    if (m.IsAbstract || m.ContainsGenericParameters || (m.Attributes & MethodAttributes.PinvokeImpl) != 0) continue;
                    if ((m.GetMethodImplementationFlags() & (MethodImplAttributes.InternalCall | MethodImplAttributes.Runtime)) != 0) continue;
                    if (m.IsStatic && m.IsDefined(typeof(UnmanagedCallersOnlyAttribute), false)) continue;
                    methods.Add(m.MethodHandle);
                }
                foreach (ConstructorInfo c in type.GetConstructors(kOwn))
                    if ((c.GetMethodImplementationFlags() & MethodImplAttributes.Runtime) == 0) methods.Add(c.MethodHandle);
            }
            catch (Exception e) when (e is TypeLoadException or System.IO.IOException or BadImageFormatException) { }
        }
    }
}
