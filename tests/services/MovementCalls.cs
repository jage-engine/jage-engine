// A movement modifier on a figure through C# (manual 32, "Movement modifiers"): the first argument says what is done, then the figure is asked.
using System;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Animation;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int MovementModifier(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var movement = Movement.Of(r.World, new Entity(ulong.Parse(r.Args[1], NumberStyles.HexNumber)));
            AssetRef tired = new() { id = 0xa1 }, blast = new() { id = 0xa3 };
            bool done = r.Args[0] switch
            {
                "put" => movement.Put(tired, strength: 0.5f, direction: 90, seed: 7),
                "strength" => movement.SetStrength(tired, 1),
                "take" => movement.Take(tired),
                "nothing" => movement.Put(new AssetRef { id = 0xa2 }),
                "file" => movement.Put(Jage.Assets.FindPath(r.Args[2])),
                "react" => movement.React(blast, new Vec3(1, 0, 0), strength: 0.5f, seed: 9),
                "react_from" => movement.ReactFrom(blast, new Vec3(0, 1, -2)),
                "break_off" => movement.BreakOff(),
                _ => false,
            };
            r.Put("done", done);
            r.Put("has", movement.Has(tired));
            r.Put("strength", movement.Strength(tired).ToString("F3", CultureInfo.InvariantCulture));
        });

        [UnmanagedCallersOnly]
        public static int LayersOnAndOff(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var animator = Animators.Of(r.World, new Entity(ulong.Parse(r.Args[0], NumberStyles.HexNumber)));
            string Now() => FormattableString.Invariant($"{animator.IsLayerEnabled(0)} {animator.IsLayerEnabled(1)} {animator.GetLayerWeight(1):F2}");
            r.Put("first", Now());
            animator.SetLayerEnabled(1, false);
            r.Put("off", Now());
            animator.SetLayerWeight(1, 0.25f);
            r.Put("weaker", Now());
            animator.SetLayerEnabled(1, true);
            r.Put("on", Now());
            animator.SetLayerEnabled(0, false);
            animator.SetLayerEnabled(7, true);
            r.Put("base", Now() + " " + animator.IsLayerEnabled(7));
        });

        // asks for the signals in every run of its group
        sealed class SignalReader : ISystem
        {
            readonly SystemGroup _group;
            readonly Entity _figure;
            ulong _after;
            public string Text = "";
            public SignalReader(SystemGroup group, Entity figure) { _group = group; _figure = figure; }
            public void Declare(SystemBuilder b) => b.Name("services.signals_" + _group).Group(_group);
            public void OnUpdate(ref SystemContext ctx) => Ask(ctx.World);
            void Ask(World world)
            {
                try { foreach (var s in Movement.Signals(world, ref _after)) Text += FormattableString.Invariant($"{s.Name}:{(s.Begins ? "start" : "end")}:{s.Value}:{s.Weight}:{s.Figure.Id == _figure.Id} "); }
                catch (InvalidOperationException e) { Text = e.Message; }
            }
        }

        [UnmanagedCallersOnly]
        public static int MovementSignals(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var world = NetWorlds.CreateServer("signals");
            var sim = WorldTime.Of(world);
            var figure = world.Create<Jage.Components.Transform>();
            world.Add<Jage.Components.Animator>(figure);
            world.Get<Jage.Components.Animator>(figure).graph.id = 0x53;
            world.Get<Jage.Components.Animator>(figure).avatar.id = 0x51;
            var movement = Movement.Of(world, figure);
            var tired = new AssetRef { id = 0xa1 };
            var shown = new SignalReader(SystemGroup.Presentation, figure);
            var stepped = new SignalReader(SystemGroup.Simulation, figure);
            SystemGroups.Add(world, shown);
            SystemGroups.Add(world, stepped);
            r.Put("before", Animators.Of(world, figure).Events.Length);
            sim.Run(3);
            sim.Present(50_000_000);
            movement.Put(tired);
            sim.Run(1);
            var events = Animators.Of(world, figure).Events;
            r.Put("event", events.Length == 1 ? events[0].Name + ":" + events[0].Kind : events.Length.ToString(CultureInfo.InvariantCulture));
            sim.Run(1);
            sim.Present(83_000_000);
            sim.Present(100_000_000);
            movement.Take(tired);
            sim.Run(2);
            sim.Present(133_000_000);
            ulong after = 0;
            r.Put("outside", Movement.Signals(world, ref after).Length + " " + Movement.Signals(world, ref after).Length);
            r.Put("shown", shown.Text.Trim());
            r.Put("stepped", stepped.Text);
            NetWorlds.Destroy(world);
        });
    }
}
