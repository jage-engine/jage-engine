// source: own, manual 14 "Editor code"
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Text;

namespace Jage.Editor
{
    /// <summary>The compiler writes the calls to this table from the declarations in the editor folder.</summary>
    [EditorBrowsable(EditorBrowsableState.Never)]
    public sealed class EditorRegistration
    {
        private static readonly Dictionary<int, EditorRegistration> Units = new();
        private readonly EditorContext _context;
        private readonly HashSet<string> _names = new(StringComparer.Ordinal);
        private readonly List<(string Name, EditorExtension Instance)> _started = new();

        private EditorRegistration(string folder) { _context = new EditorContext(folder); }

        /// <summary>Registers one class marked with <see cref="EditorExtensionAttribute"/>.</summary>
        public void Add(string name, Func<EditorExtension> create)
        {
            if (string.IsNullOrWhiteSpace(name) || !_names.Add(name))
            {
                Log.Error("extension", $"Each editor extension needs a distinct name. Check [EditorExtension(\"{name}\")].");
                return;
            }
            try
            {
                var instance = create();
                instance.Start(_context);
                _started.Add((name, instance));
            }
            catch (Exception e) { Log.Error("extension", $"{name} failed to start: {e}"); }
        }

        private void Stop()
        {
            for (int i = _started.Count - 1; i >= 0; --i)
            {
                var entry = _started[i];
                try { entry.Instance.Stop(_context); }
                catch (Exception e) { Log.Error("extension", $"{entry.Name} failed to stop: {e}"); }
            }
        }

        /// <summary>The native host starts a unit with its handle and folder and stops it with the handle alone.</summary>
        [UnmanagedCallersOnly]
        public static unsafe int Run(byte* data, int length)
        {
            if (length == 0) return 1;
            try
            {
                string request = Encoding.UTF8.GetString(data, length);
                int at = request.IndexOf('\n');
                int handle = int.Parse(at < 0 ? request : request[..at], CultureInfo.InvariantCulture);
                if (handle == 0) return Units.Count;
                if (Units.Remove(handle, out var previous)) previous.Stop();
                if (at >= 0)
                {
                    var unit = new EditorRegistration(request[(at + 1)..]);
                    Units.Add(handle, unit);
                    Hosting.Host.RegisterEditor(handle, unit);
                }
                return 1;
            }
            catch (Exception e) { Log.Error("extension", $"Cannot load editor extensions: {e}"); return 0; }
        }
    }
}
