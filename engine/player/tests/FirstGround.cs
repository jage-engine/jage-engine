using System;
using System.Globalization;
using System.IO;
using Jage;
using Jage.Components;

[assembly: Game(typeof(FirstGround))]

// A character on the floor of a streamed chunk: the streamed world the first step stands in and what was heard of it, the ground at the first step, whether the next chunk's floor is there too, and its lowest height over a second.
public sealed class FirstGround : IGame, ISystem
{
    private Query _walkers;
    private float _ground = float.NaN, _lowest = float.MaxValue;
    private int _steps;
    private bool _next;
    private string? _world;
    private string _heard = "";

    public void Setup(GameSetup game)
    {
        Scenes.StreamedWorldChanged += (before, now) => _heard += "[" + before.Name + ">" + now.Name + "]";
        game.Add(this);
    }

    public void Declare(SystemBuilder b) => b.Name("FirstGround.Walk").Group(SystemGroup.Simulation);

    public void OnCreate(World world) => _walkers = world.Query<CharacterMotor>();

    public void OnUpdate(ref SystemContext ctx)
    {
        if (_world == null) Look(ctx.World);
        if (_steps >= 60) return;
        foreach (var chunk in _walkers.Chunks)
        foreach (var walker in chunk.Entities)
        {
            if (_steps++ == 0)
            {
                if (Physics.Raycast(ctx.World, new Vec3(96, 110, 100), new Vec3(0, -1, 0), 20, out var hit)) _ground = hit.Point.y;
                _next = Physics.Raycast(ctx.World, new Vec3(160, 110, 100), new Vec3(0, -1, 0), 10, out _);
            }
            Physics.MotorStep(ctx.World, walker, new MotorInput(), 1f / 60);
            _lowest = Math.Min(_lowest, ctx.World.Read<Transform>(walker).position.y);
            if (_steps != 60) continue;
            Report();
            Application.Quit();
        }
    }

    private void Look(World world)
    {
        var at = Scenes.Streamed(world);
        _world = at.Name + " " + at.Folder + " " + at.GroundReady;
    }

    private void Report() => File.WriteAllText(System.Environment.GetEnvironmentVariable("JAGE_TEST_OUT")!, "ground " + (float.IsNaN(_ground) ? "none" : Text(_ground)) + "\nnext " + _next + "\nlowest " + Text(_lowest) + "\nworld " + _world + "\nheard " + _heard + "\n");

    private static string Text(float v) => v.ToString("0.000", CultureInfo.InvariantCulture);
}
