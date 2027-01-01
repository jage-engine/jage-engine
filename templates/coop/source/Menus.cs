using System;
using System.Collections.Generic;
using Jage;
using Jage.Animation;
using Jage.Collections;
using Jage.Components;
using Jage.Framework;

namespace __NAME__;

public abstract class GameMenu : Jage.Framework.Screen
{
    protected override void OnCreate()
    {
        Button("options").Clicked += () => Settings.Open(group: "audio");
        Button("quit").Clicked += async () =>
        {
            if (await Menus.Confirm("menu.quit.ask", confirm: "menu.quit", destructive: true))
            {
                PartySystem.Current?.Leave();
                Application.Quit();
            }
        };
    }
}

// The start screen: Play together opens the party's lobby screens over it.
[ScreenAttribute("main", "ui/menus/main.xml")]
public sealed class MainMenu : GameMenu
{
    protected override void OnCreate()
    {
        base.OnCreate();
        Button("play").Clicked += PartySystem.Begin;
        Button("credits").Clicked += () => Credits.Open();
    }
}

// The question before the first Host or Join: one field. Continue, Enter and Back all go on, without a name as Player 1 to 4.
[ScreenAttribute("name", "ui/menus/name.xml", DefaultFocus = "player-name")]
public sealed class NameMenu : Jage.Framework.Screen
{
    Action? then;

    protected override void OnCreate()
    {
        var field = Find<Jage.UI.TextField>("player-name")!;
        field.MaxLength = Coop.NameLength;
        field.OnSubmit(_ => Keep());
        Button("continue").Clicked += Keep;
    }

    protected override void OnEnter(object? args) => then = (Action?)args;

    protected override BackAnswer OnBack()
    {
        GoOn();
        return BackAnswer.Handled;
    }

    void Keep()
    {
        PlayerName.Keep(Find<Jage.UI.TextField>("player-name")!.Value);
        GoOn();
    }

    void GoOn()
    {
        var next = then;
        then = null;
        if (next == null) return;
        Menus.Pop();
        next();
    }
}

// The pause overlay: the round goes on for everyone (menus.json "pauses": false); the owner takes everyone back to the lobby, Leave ends the party for this player.
[ScreenAttribute("pause", "ui/menus/pause.xml")]
public sealed class PauseMenu : GameMenu
{
    protected override void OnCreate()
    {
        base.OnCreate();
        Button("resume").Clicked += Menus.Pop;
        Button("lobby").Clicked += PartySystem.BackToLobby;
        Button("leave").Clicked += PartySystem.End;
    }

    protected override void OnEnter(object? args) =>
        Button("lobby").Style.Display = PartySystem.Current is { Playing: true, Owner: true } ? Jage.UI.Display.Flex : Jage.UI.Display.None;
}

// The host world behind the menus: the yard with the four players at their spawn points and the props on their spots.
public sealed class BackdropSystem : ISystem
{
    bool done;
    AssetBind? paints;

    public void Declare(Jage.SystemBuilder b) => b.Name("__NAME__.backdrop").Doc("binds what the game draws and shows the players and props of the scene behind the menus").Group(SystemGroup.Presentation);

    public void OnStart(World world)
    {
        // every material the yard, the players and the props draw: bound ahead, so a joiner's first snapshot binds none on a frame of play
        var ahead = new List<AssetRef>
        {
            Visuals.Figure, Assets.FindPath("materials/ground.material.json"), Assets.FindPath("materials/yard.material.json"),
            Assets.FindPath("materials/crate.material.json"), Assets.FindPath("materials/ball.material.json"),
        };
        for (int seat = 1; seat <= Coop.Seats; ++seat) ahead.AddRange(Visuals.Paint(seat));
        paints = Assets.Bind(ahead.ToArray());
    }

    public void OnDestroy() => paints?.Dispose();

    public void OnUpdate(ref SystemContext ctx)
    {
        if (done || Jage.Screen.Width <= 0) return;
        done = true;
        Dress(ctx.World);
    }

    [PerEvent("once, at the first drawn frame")]
    static void Dress(World world)
    {
        using (var spawns = world.Query<SpawnPoint, Transform>())
        using (var found = spawns.CollectEntities(Allocator.Temp))
            foreach (var e in found.AsSpan())
            {
                int seat = world.Read<SpawnPoint>(e).seat;
                Coop.Animate(world, e);
                // each a quarter of the clip further, so that they do not breathe as one
                Animators.Of(world, e).Play("Upright", 0, seat * 0.25f);
                Visuals.Player(world, e, seat);
            }
        using (var spots = world.Query<PropSpot, Transform>())
        using (var found = spots.CollectEntities(Allocator.Temp))
            foreach (var e in found.AsSpan()) Visuals.Prop(world, e, world.Read<PropSpot>(e).kind);
    }
}
