using System;
using Jage;
using Jage.Framework;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    private enum Level { Low, High }

    public void Setup(GameSetup game)
    {
        if (Settings.Bool("game.fov").Valid) { Log.Error("game", "Wrong lookup type"); return; }
        if (Settings.Choice<Level>("game.shape").Valid || Settings.Choice("game.shape").Value != "Low")
        { Log.Error("game", "Wrong enum type accepted"); return; }
        var fov = Settings.Range("game.fov");
        var raw = Settings.Bool("controls.raw");
        var level = Settings.Choice("game.level", Level.High, affectsSimulation: true);
        var name = Settings.Choice("game.name", "one", ["one", "two"]);
        var jump = Settings.Binding("controls.jump", "play", "jump", 0, "Keyboard", "<Keyboard>/space");
        if (!fov.Valid || fov.Default != 70 || fov.Value != 85 || !raw.Value || level.Value != Level.High ||
            name.Value != "one" || jump.Value != "<Keyboard>/space")
        { Log.Error("game", "Wrong value in Setup"); return; }
        var before = ThreadAllocations.StartEmpty();
        for (int i = 0; i < 1000; ++i)
            if (fov.Value != 85 || !raw.Value || level.Value != Level.High || name.Value != "one" || jump.Value != "<Keyboard>/space")
                return;
        long cost = before.Bytes;
        if (cost != 0) { Log.Error("game", $"Read allocated {cost} bytes"); return; }
        int changes = 0;
        fov.Changed += _ => ++changes;
        Settings.Changed += _ => ++changes;
        Settings.Group("game").Changed += _ => ++changes;
        if (fov.Set(88) || !fov.Set(90) || changes != 3 || fov.Value != 90) Log.Error("game", "Change validation failed");
        bool applied = false;
        var flag = Settings.Bool("game.flag", false, apply: Apply.OnConfirm, onApply: v => applied = v);
        flag.Value = true;
        if (!Settings.HasPending || applied || !Settings.Apply() || !applied) Log.Error("game", "Apply failed");
        flag.Reset();
        Settings.Revert();
        if (!flag.Value || Settings.HasPending) Log.Error("game", "Revert failed");
        if (Settings.Bool("game.fov").Valid || Settings.Bool("game.level", true).Valid) Log.Error("game", "Wrong handle type");
        fov.Value = 95;
    }
}
