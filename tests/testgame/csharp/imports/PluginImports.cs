// The test plugin's function, declared in a referenced assembly: its P/Invoke resolves for this assembly, not for the game.
using System.Runtime.InteropServices;

namespace TestGame.Imports
{
    // Types the generated NativeAOT entry must not name: a typeof of them warns, and NativeAOT compiles with warnings as errors.
    [System.Obsolete("names the build's skip of obsolete types")]
    public static class ObsoleteFirst { }

    [System.Diagnostics.CodeAnalysis.Experimental("JAGETEST0001")]
    public static class ExperimentalSecond { }

    public static unsafe partial class PluginImports
    {
        [LibraryImport("jage_testplugin")]
        public static partial uint jage_testplugin_checksum(byte* data, uint size);
    }
}
