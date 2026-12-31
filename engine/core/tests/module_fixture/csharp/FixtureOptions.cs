using System;
using System.Collections.Generic;
using System.Text.Json;
using Jage;
using Jage.Components;

[assembly: EngineModule(typeof(Fixture.FixtureModule))]

namespace Fixture
{
    /// <summary>The settings of the module's provider.</summary>
    public sealed class FixtureSettings : ServerSettings
    {
        public string Greeting = "";
        public FixtureSettings() { Provider = "fixture"; }
        protected override void Write(Utf8JsonWriter w)
        {
            base.Write(w);
            w.WriteString("fixture_greeting", Greeting);
        }
    }

    /// <summary>The module's own command line option.</summary>
    public sealed class FixtureOptions : ServerOptions
    {
        public override IReadOnlyCollection<string> Names { get; } = ["--fixture-greeting"];
        public override ServerSettings? Read(string[] args)
        {
            int at = Array.IndexOf(args, "--fixture-greeting");
            return at < 0 || at + 1 >= args.Length ? null : new FixtureSettings { Greeting = args[at + 1] };
        }
    }

    /// <summary>What the module gives a game that references its assembly: the game's entry registers it.</summary>
    public sealed class FixtureModule : IEngineModule
    {
        public string? Register()
        {
            ServerSettings.Parsers.Add(new FixtureOptions());
            return null;
        }
        public static string Greet() => ModuleServices.Request(null, "fixture", "{}");
        public static double Knots(in FixtureShip ship) => ship.speed;
    }
}
