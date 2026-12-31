using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;
using Jage.Input;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int Sequence(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var asset = Jage.Assets.FindPath("start.sequence.json");
            var ship = r.World.Create<Transform>();
            using var store = KeyValueStore.Open(r.Out + ".saves")!;
            var saves = new Saves(store);
            var settings = new SequencePlaySettings { World = r.World, Saves = saves, HoldInput = true,
                Bindings = new Dictionary<string, Entity> { ["ship"] = ship } };
            var signals = "";
            SequenceResult? ended = null;
            SequenceHandle source = default;
            void Signal(string name, string payload, SequenceHandle handle) { signals += name + payload; source = handle; }
            void End(SequenceHandle handle, SequenceResult reason) { ended = reason; source = handle; }
            var captions = "";
            void Caption(string line, string who) => captions += line + "/" + who + "|";
            Sequences.SubtitleChanged += Caption;
            Sequences.Signal += Signal;
            Sequences.Finished += End;
            var prepared = Sequences.Prepare(asset, settings);
            r.Put("prepare", prepared.IsReady && prepared.Time == 0 && prepared.State == SequenceState.Paused &&
                !Sequences.InputHeld && prepared.Resume() && Sequences.InputHeld && prepared.Stop());
            var fixedClock = new SequencePlaySettings { World = r.World, Clock = SequenceClock.Simulation };
            r.Put("clock", Sequences.Play(asset, fixedClock).State == SequenceState.Invalid);
            var h = Sequences.Play(asset, settings);
            r.Put("play", h.IsReady && h.State == SequenceState.Playing && h.Duration == 2 && !h.GetAwaiter().IsCompleted);
            r.Put("guard", saves.Quicksave(new SaveData()) == SaveResult.Refused);
            r.Put("held", Sequences.InputHeld);
            h.Pause();
            h.AdvanceFrames(3, 60);
            r.Put("pause", h.Time == 0 && h.State == SequenceState.Paused);
            h.Resume();
            h.Rate = 2;
            h.AdvanceFrames(6, 60);
            r.Put("exact", h.Time == 0.2 && h.Rate == 2);
            r.Put("action", r.World.Get<Transform>(ship).position.x == 2 && h.Resolve("ship") == ship && h.Resolve("none").IsNull);
            h.Rate = 1;
            Subtitles.Enabled = false;
            h.Seek(0.2);
            Subtitles.Scale = 1.5f;
            Subtitles.Enabled = true;
            h.Seek(0.2);
            h.Seek(1);
            r.Put("captions", captions == "launch/crew|/|launch/crew|/|" && Subtitles.Scale == 1.5f);
            Subtitles.Scale = 1;
            Sequences.SubtitleChanged -= Caption;
            r.Put("seek", signals.Length == 0 && h.Time == 1);
            bool continued = false;
            h.GetAwaiter().OnCompleted(() => continued = true);
            h.Skip();
            r.Put("skip", signals == "boardcargo" && continued && source.Equals(h) && ended == SequenceResult.Skipped &&
                h.GetAwaiter().GetResult() == SequenceResult.Skipped && !h.Skip());
            r.Put("released", !Sequences.InputHeld);
            r.Put("save", saves.Quicksave(new SaveData()) == SaveResult.Saved);
            h.Stop();
            var director = r.World.Create<SequenceDirector>();
            r.World.Get<SequenceDirector>(director) = new SequenceDirector { sequence = asset, rate = 1 };
            h = Directors.Play(r.World, director);
            r.Put("director", h.State == SequenceState.Playing);
            h.AdvanceFrames(20, 60);
            r.Put("release", h.Time == 0.3 && h.Release("dock") && !h.Release("dock"));
            h.AdvanceFrames(120, 60);
            r.Put("finished", ended == SequenceResult.Finished && h.State == SequenceState.Finished);
            h.Stop();
            h = Sequences.Play(asset, new() { World = r.World, Rate = 0.01, Bindings = new Dictionary<string, Entity> { ["ship"] = ship } });
            h.AdvanceFrames(1, 60);
            var start = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 120; ++i) h.AdvanceFrames(1, 60);
            float thrust = r.World.Get<Transform>(ship).position.y;
            r.Put("noAllocation", start.Bytes == 0 && h.Time > 0 && thrust > 0);
            using (var map = new InputActionMap("sequence"))
            {
                var action = map.Add("Skip", InputActionKind.Button).Bind("<Keyboard>/space");
                map.Enable();
                using var hold = Sequences.BindSkip(h, action, 0.5f);
                Pump(r.Simulation, 0.25f, [Key.Space]);
                bool half = hold.Progress == 0.5f;
                Pump(r.Simulation, 0.25f, [Key.Space]);
                r.Put("hold", half && h.GetAwaiter().IsCompleted && ended == SequenceResult.Skipped);
                Jage.Input.Input.ResetInjected();
            }
            h.Stop();
            h = Sequences.Play(asset, settings);
            h.Stop();
            r.Put("stop", !Sequences.InputHeld && ended == SequenceResult.Stopped && h.GetAwaiter().GetResult() == SequenceResult.Stopped);
            Sequences.Signal -= Signal;
            Sequences.Finished -= End;
            r.Put("missing", Sequences.Play(default, settings).State == SequenceState.Invalid);
        });

        [UnmanagedCallersOnly]
        public static int SequenceSteps(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("steps", r.Simulation.Frame(200_000_000).steps == 2);
            int n = 0;
            bool rows = true;
            for (; Sequences.SimulationSignal(r.World, n, out var s); n++)
                rows &= n < 2 && EngineMemory.Text(s.name) == (n == 0 ? "a" : "b") && s.step == (ulong)n + 1 && s.director.id != 0;
            r.Put("signals", rows && n == 2);
            n = 0;
            rows = true;
            for (; Sequences.SimulationAction(r.World, n, out var a); n++)
                rows &= n < 2 && EngineMemory.Text(a.name) == "services.step" && a.step == (ulong)n + 1 && a.phase == 0;
            r.Put("actions", rows && n == 2);
            r.Put("end", !Sequences.SimulationSignal(r.World, -1, out var none) && none.step == 0 &&
                !Sequences.SimulationAction(r.World, 2, out var past) && past.step == 0);
        });
    }
}
