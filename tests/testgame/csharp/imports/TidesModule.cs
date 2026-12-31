// The C# part of an engine module in an assembly the game references: the game's entry registers it before Setup, hosted and NativeAOT alike.
using System;

[assembly: Jage.EngineModule(typeof(TestGame.Imports.PluginImports.TidesModule))]

namespace TestGame.Imports
{
    // nested: the build's test counts the assembly's public types by themselves
    public static partial class PluginImports
    {
        public sealed class TidesModule : Jage.IEngineModule
        {
            public static bool Registered { get; private set; }

            public string? Register()
            {
                if (Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "module-refuses") return "the tide tables are of another year";
                Registered = true;
                return null;
            }
        }
    }
}
