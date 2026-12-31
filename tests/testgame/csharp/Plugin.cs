// The test game's own native library by P/Invoke, once per process (manual 28, "Native libraries"); the C++ module asks it the same.
using System;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;

namespace TestGame
{
    internal static unsafe partial class Plugin
    {
        [DllImport("jage_testplugin", EntryPoint = "jage_testplugin_checksum")]
        private static extern uint DirectChecksum(byte* data, uint size);

        public static void Ask()
        {
            bool require = string.Equals(Environment.GetEnvironmentVariable("JAGE_TESTGAME_REQUIRE_PLUGIN"), "1", StringComparison.Ordinal);
            byte* bytes = stackalloc byte[256];
            uint want = 2166136261u;
            for (uint i = 0; i < 256; i++)
            {
                bytes[i] = (byte)i;
                want = (want ^ i) * 16777619u;
            }
            try
            {
                uint got = TestGame.Imports.PluginImports.jage_testplugin_checksum(bytes, 256);
                string line = "test plugin from C#: jage_testplugin_checksum of bytes 0..255 is 0x" + got.ToString("x8", CultureInfo.InvariantCulture)
                    + ", expected 0x" + want.ToString("x8", CultureInfo.InvariantCulture) + (got == want ? ": match" : ": mismatch");
                if (got == want) Log.Info("testgame", line);
                else Log.Error("testgame", line);
                if (require)
                {
                    uint viaDllImport = DirectChecksum(bytes, 256);
                    IntPtr handle = NativeLibrary.Load("jage_testplugin", typeof(Plugin).Assembly, null);
                    var fn = (delegate* unmanaged[Cdecl]<byte*, uint, uint>)NativeLibrary.GetExport(handle, "jage_testplugin_checksum");
                    uint viaNativeLib = fn(bytes, 256);
                    if (viaDllImport != want || viaNativeLib != want)
                        throw new InvalidOperationException("jage_testplugin_checksum mismatch");
                    Log.Info("testgame", "test plugin from C# DllImport and NativeLibrary: match");
                }
            }
            catch (DllNotFoundException e)
            {
                if (require) throw;
                Log.Info("testgame", "test plugin from C#: not loaded (" + e.Message + ")");
            }
            catch (EntryPointNotFoundException e)
            {
                if (require) throw;
                Log.Info("testgame", "test plugin from C#: no jage_testplugin_checksum (" + e.Message + ")");
            }
        }
    }
}
