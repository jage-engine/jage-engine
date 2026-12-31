// The entry stub of a game whose behaviour comes from DepLib: every setup reports the dependency's tuning.
using System;
using System.Globalization;
using System.Text.Json.Nodes;
using Jage;

[assembly: Game(typeof(DepGame.Game))]

namespace DepGame
{
    [Component(version: 2)]
    public partial struct DepMigrated
    {
        public int amount;
        public int scale;
    }

    [Component(version: 2)]
    public partial struct DepThrowing
    {
        public int value;
    }

    public static class DepMigrations
    {
        [Migration(typeof(DepMigrated), 1)]
        public static void MigrateFrom1(JsonObject o)
        {
            int raw = o["old_amount"]?.GetValue<int>() ?? 0;
            int speed = DepLib.Tuning.Speed;
            o.Remove("old_amount");
            o["amount"] = raw * speed;
            o["scale"] = speed;
        }

        [Migration(typeof(DepThrowing), 1)]
        public static void ThrowFrom1(JsonObject o) => throw new InvalidOperationException("depgame migration boom");
    }

    public sealed class Game : IGame
    {
#pragma warning disable CA2255
        [System.Runtime.CompilerServices.ModuleInitializer]
        internal static void Enter() => AppContext.SetData(DepLib.Tuning.kOrder, AppContext.GetData(DepLib.Tuning.kOrder) + "game ");
#pragma warning restore CA2255

        public Game()
        {
            if (World.Default.IsValid && World.Default.TryGetSingleton<DepThrowing>(out var trig) && trig.value == 2)
            {
                Jage.Generated.Types.Register();
                Log.Info("depgame", "ctor-throw");
                throw new InvalidOperationException("depgame ctor boom");
            }
        }

        // a method of its own: a dependency that does not start stops here, not Setup's compile
        [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
        private static void SaySpeed() => Log.Info("depgame", "speed " + DepLib.Tuning.Speed.ToString(CultureInfo.InvariantCulture));

        public void Setup(GameSetup game)
        {
            Log.Info("depgame-order", "entered " + AppContext.GetData(DepLib.Tuning.kOrder));
            AppContext.SetData(DepLib.Tuning.kOrder, null);
            SaySpeed();
            if (game.World.TryGetSingleton<DepThrowing>(out var trig) && trig.value == 1)
                throw new InvalidOperationException("depgame setup boom");
            // engine/scripting/tests default_world: a second unit in the test game's world reports the default each step
            if (Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK") == "default-world") game.Add(new DefaultProbe());
        }
    }

    public sealed class DefaultProbe : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("depgame-default-probe");

#pragma warning disable JAGE0001, JAGE0018
        public void OnUpdate(ref SystemContext ctx) =>
            Log.Info("depgame-probe", (World.Default == ctx.World ? "default is this world" : World.Default.IsValid ? "default is another world" : "no default") + ", worlds " + NetWorlds.Every.Count.ToString(CultureInfo.InvariantCulture));
#pragma warning restore JAGE0001, JAGE0018
    }
}
