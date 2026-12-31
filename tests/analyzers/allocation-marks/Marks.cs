using System;
using System.Collections.Generic;
using System.Threading.Tasks;
using Jage;
using Jage.Rendering;
using Jage.UI;

namespace Marks
{
    public sealed class Ledger { }
    public sealed class Note { }
    public sealed class Card { }
    public sealed class Stamp { }
    public sealed class Glyph { }
    public sealed class Pixel { }
    public sealed class Frame { }
    public sealed class Lens { }
    public sealed class Brush { }
    public sealed class Banner { }
    public sealed class Token { }
    public sealed class Badge { }
    public sealed class Slip { }
    public sealed class Wheel { }

    public static class Events
    {
        public static object? Last;
        [PerEvent("runs when a trade request arrives")]
        public static object Trade() { Last = Shared(); return new Ledger(); }
        public static object Shared() => new Note();
        [PerEvent("on a level change")]
        public static object Level() => new Card();
#nullable disable
        [PerEvent(null)] public static void BlankNull() { }
#nullable restore
        [PerEvent("")] public static void BlankEmpty() { }
        [PerEvent("  ")] public static void BlankSpaces() { }
    }

    // JAGE0017: a marked method the entry calls on every run; under a condition or after an early return it is not reported
    public sealed class Guarded : ISystem
    {
        private static readonly int[] Items = { 1 };
        private bool _pending;
        private int _ticks;
        public void Declare(SystemBuilder b) => b.Name("Marks.Guarded").Group(SystemGroup.Simulation);
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_ticks;
            _pending = _ticks % 7 == 0;
            Events.Level();
            if (_pending) Events.Level();
            foreach (var item in Items) Events.Trade();
            if (_ticks > 3) return;
            Events.Trade();
        }
    }

    // Events.Shared is reached past the mark and by this entry: reported once, with the mark named
    public sealed class Sharing : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Marks.Sharing").Group(SystemGroup.Simulation);
        public void OnUpdate(ref SystemContext ctx) { Events.Last = Events.Shared(); }
    }

    // four entries reach Common.Make
    public static class Common { public static object Make() => new Stamp(); }
    public sealed class FourA : ISystem { public void Declare(SystemBuilder b) => b.Name("Marks.FourA"); public void OnUpdate(ref SystemContext ctx) { Events.Last = Common.Make(); } }
    public sealed class FourB : ISystem { public void Declare(SystemBuilder b) => b.Name("Marks.FourB"); public void OnUpdate(ref SystemContext ctx) { Events.Last = Common.Make(); } }
    public sealed class FourC : ISystem { public void Declare(SystemBuilder b) => b.Name("Marks.FourC"); public void OnUpdate(ref SystemContext ctx) { Events.Last = Common.Make(); } }
    public sealed class FourD : ISystem { public void Declare(SystemBuilder b) => b.Name("Marks.FourD"); public void OnUpdate(ref SystemContext ctx) { Events.Last = Common.Make(); } }

    // a marked entry is not walked, and its own allocation stays JAGE0001
    public sealed class Loader : ISystem
    {
        public void Declare(SystemBuilder b) => b.Name("Marks.Loader");
        [PerEvent("a loader that disables itself after its first run")]
        public void OnUpdate(ref SystemContext ctx) { Events.Last = new Pixel(); Events.Last = Load.Deep(); }
    }
    public static class Load { public static object Deep() => new Glyph(); }

    public static class PaintHelp { public static object Brush() => new Brush(); }

    // the reached closure, iterator and async call of a method an entry calls
    public static class Deep
    {
        public static object Run(int k)
        {
            Func<int> f = () => k;
            foreach (var n in Numbers()) Events.Last = n;
            _ = LaterAsync();
            return f;
        }
        private static IEnumerable<int> Numbers() { yield return 1; }
        private static async Task LaterAsync() { await Task.Yield(); }
    }

    public static class Mover
    {
        public static async Task Move(FrameAwaitables frames)
        {
            await Task.Yield();
            Events.Last = new Wheel();
        }
    }

    public sealed class Hooks : ISystem
    {
        private readonly Element _element = new();
        private readonly List<int> _list = new() { 1 };
        private readonly IBehaviour _owner = null!;
        private object? _last;
        public void Declare(SystemBuilder b) => b.Name("Marks.Hooks");
        public void OnCreate(World w)
        {
            CameraEvents.EndCameraRendering += (rc, cam) => _last = new Frame();
            CameraEvents.EndCameraRendering += OnCamera;
            _element.Paint += p => _last = PaintHelp.Brush();
            Scenes.SceneLoaded += (s, m) => _last = new Banner();
        }
        private void OnCamera(RenderContext rc, Entity cam) { _last = new Lens(); }
        public void OnUpdate(ref SystemContext ctx)
        {
            _list.ForEach(x => _last = new Token());
            _element.OnClick(e => _last = new Badge());
            Readback.Request(null!, r => _last = new Slip());
            Behaviours.RunAsync(_owner, frames => Mover.Move(frames));
            _last = Deep.Run(2);
        }
    }

    // JAGE0017's other branches: only the calls at lines 153 and 155 run on every run
    public sealed class Branches : ISystem
    {
        private static readonly int[] Items = { 1, 2 };
        private Branches? _next = null;
        private int _ticks;
        [PerEvent("on a level change")] private object Pick() => new Card();
        [PerEvent("on a level change")] private static bool Flag() => true;
        public void Declare(SystemBuilder b) => b.Name("Marks.Branches");
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_ticks;
            Events.Last = _next?.Pick();
            Events.Last = Events.Last ?? Events.Level();
            Events.Last ??= Events.Level();
            Events.Last = _ticks switch { 1 => Events.Level(), _ => null };
            try { ++_ticks; } catch (InvalidOperationException) { Events.Level(); }
            _ = _ticks > 2 && Flag();
            _ = _ticks > 3 || Flag();
            foreach (var i in Items) { if (i == 1) continue; Events.Level(); }
            foreach (var i in Items) { if (i == 2) break; Events.Level(); }
            foreach (var i in Items) { foreach (var j in Items) { if (j == i) break; } Events.Trade(); }
            switch (_ticks) { case 1: ++_ticks; break; }
            Events.Level();
            if (_ticks < 0) throw new InvalidOperationException();
            Events.Level();
        }
    }

    public sealed class Jumps : ISystem
    {
        private int _ticks;
        public void Declare(SystemBuilder b) => b.Name("Marks.Jumps");
        public void OnUpdate(ref SystemContext ctx)
        {
            if (++_ticks == 5) goto done;
            Events.Level();
        done:
            ++_ticks;
        }
    }

    public sealed class OneShotItem { }
    public sealed class Sail { }
    public sealed class Hull { }
    public sealed class Keel { }
    public sealed class Mast { }
    public sealed class Oar { }
    public sealed class Rudder { }
    public sealed class Rigging { }
    public sealed class NestedAwaitItem { }
    public sealed class Spar { }
    public sealed class LocalAwaitItem { }

    public static class OneShot
    {
        public static async Task Run(FrameAwaitables frames)
        {
            await Task.Yield();
            Events.Last = new OneShotItem();
        }
    }

    public static class SharedAsync
    {
        public static async Task Run(FrameAwaitables frames)
        {
            await Task.Yield();
            Events.Last = new Sail();
        }
    }

    public static class LoopHelper { public static object Make() => new Mast(); }

    public static class FrameLoops
    {
        private static readonly int[] Steps = { 1 };
        public static bool Alive = true;
        public static async Task ForLoop(FrameAwaitables frames)
        {
            for (int i = 0; i < 1; ++i) { Events.Last = new Oar(); await frames.NextFrame(); }
        }
        public static async Task ForEachLoop(FrameAwaitables frames)
        {
            foreach (var _ in Steps) { Events.Last = new Rudder(); await frames.NextFrame(); }
        }
        public static async Task DoLoop(FrameAwaitables frames)
        {
            do { Events.Last = new Keel(); Events.Last = LoopHelper.Make(); await frames.NextFrame(); } while (Alive);
        }
        public static async Task Forwarded(FrameAwaitables frames, int count)
        {
            while (Alive && count > 0) { Events.Last = new Spar(); await frames.NextFrame(); }
        }
    }

    // RunAsync from OnCreate is inline for one-shot bodies and per-frame for a body whose own code awaits in a loop
    public sealed class OneShotHooks : ISystem
    {
        private readonly IBehaviour _owner = null!;
        private bool _alive = true;
        public void Declare(SystemBuilder b) => b.Name("Marks.OneShotHooks");
        public void OnCreate(World w)
        {
            Behaviours.RunAsync(_owner, frames => OneShot.Run(frames));
            Behaviours.RunAsync(_owner, OneShot.Run);
            Behaviours.RunAsync(_owner, SharedAsync.Run);
            Behaviours.RunAsync(_owner, async f => { while (_alive) { Events.Last = new Hull(); await f.NextFrame(); } });
            Behaviours.RunAsync(_owner, FrameLoops.ForLoop);
            Behaviours.RunAsync(_owner, FrameLoops.ForEachLoop);
            Behaviours.RunAsync(_owner, FrameLoops.DoLoop);
            Behaviours.RunAsync(_owner, f => FrameLoops.Forwarded(f, 1));
            Behaviours.RunAsync(_owner, async f =>
            {
                await Task.Yield();
                for (int i = 0; i < 1; ++i)
                {
                    Func<Task> nested = static async () => { await Task.Yield(); };
                    Events.Last = nested;
                    Events.Last = new NestedAwaitItem();
                }
            });
            Behaviours.RunAsync(_owner, async f =>
            {
                await Task.Yield();
                for (int i = 0; i < 1; ++i)
                {
                    static async Task NestedLocal(FrameAwaitables frames)
                    {
                        while (FrameLoops.Alive) { await frames.NextFrame(); }
                    }
                    Events.Last = (Func<FrameAwaitables, Task>)NestedLocal;
                    Events.Last = new LocalAwaitItem();
                }
            });
            _button.OnClick(e => Behaviours.RunAsync(_owner, async f => { while (_alive) { Events.Last = new Buoy(); await f.NextFrame(); } }));
        }
        public void OnUpdate(ref SystemContext ctx)
        {
            Behaviours.RunAsync(_owner, SharedAsync.Run);
            Behaviours.RunAsync(_owner, async f => { await Task.Yield(); Events.Last = new Rigging(); });
        }
        private readonly Element _button = new();
    }

    public sealed class Buoy { }
}
