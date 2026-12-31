// source: own, manual 22 "The C ABI"
using System;
using System.Runtime.CompilerServices;
using System.Reflection;
using System.Runtime.InteropServices;

namespace Jage.Hosting
{
    /// <summary>A P/Invoke of a library the build lists gets the image the player verified and holds, in every spelling, never a search's.</summary>
    public static unsafe class NativeImports
    {
        // weak, so a collectible game assembly unloads
        private static readonly ConditionalWeakTable<Assembly, object> Installed = new();
        private static readonly object Gate = new();
        private static bool _watching;

        /// <summary>the generated NativeAOT entry names every assembly of the game by a type of it: under NativeAOT GetAssemblies lists only those whose metadata was kept</summary>
        public static void Register(Assembly[] assemblies)
        {
            foreach (var a in assemblies) Add(a);
        }

        internal static void Install()
        {
            lock (Gate)
            {
                if (!_watching)
                {
                    AppDomain.CurrentDomain.AssemblyLoad += (_, e) => Add(e.LoadedAssembly);
                    _watching = true;
                }
                foreach (var a in AppDomain.CurrentDomain.GetAssemblies()) Add(a);
            }
        }

        private static void Add(Assembly a)
        {
            lock (Gate)
            {
                string name = a.GetName().Name ?? "";
                if (a.IsDynamic || name == "mscorlib" || name == "netstandard" || name.StartsWith("System.", StringComparison.Ordinal) || name.StartsWith("Microsoft.", StringComparison.Ordinal) || Installed.TryGetValue(a, out _)) return;
                Installed.Add(a, Gate);
                try
                {
                    NativeLibrary.SetDllImportResolver(a, Resolve);
                }
                catch (InvalidOperationException)
                {
                    Log.Warning("script", name + " sets its own native library resolver: its P/Invokes of the build's libraries are not tied to the verified images");
                }
            }
        }

        private static IntPtr Resolve(string library, Assembly assembly, DllImportSearchPath? searchPath)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(library)) return IntPtr.Zero;
            byte[] utf8 = System.Text.Encoding.UTF8.GetBytes(library);
            fixed (byte* p = utf8) return (IntPtr)Engine.Api->native_library_listed(p, (uint)utf8.Length);
        }
    }
}
