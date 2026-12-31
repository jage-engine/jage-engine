using System;
using System.Collections;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Jage;
#if JAGE_ENGINE_SERVICES
using Jage.Audio;
#endif
using Jage.Collections;
using Jage.Testing;

namespace RunnerFixture
{
    public sealed class AwaitProbe : IBehaviour
    {
        public Entity HostEntity { get; private set; }
        public Action? Start, Update, Destroy, End;
        public void OnDestroy() => End?.Invoke();
        public ulong Step;
        public int Updates, Lates, Destroyed, Disabled;
        public void Attach(World world, Entity host) => HostEntity = host;
        public void Declare(SystemBuilder b) => b.Name("AwaitProbe");
        public void OnUpdate(ref SystemContext ctx) { }
        public void Run(BehaviourMessage message, in SystemContext ctx)
        {
            switch (message)
            {
                case BehaviourMessage.Start: Start?.Invoke(); break;
                case BehaviourMessage.FixedUpdate: Step = ctx.Step; break;
                case BehaviourMessage.Update: ++Updates; Update?.Invoke(); break;
                case BehaviourMessage.LateUpdate: ++Lates; break;
                case BehaviourMessage.OnDisable: ++Disabled; break;
                case BehaviourMessage.OnDestroy: ++Destroyed; Destroy?.Invoke(); break;
            }
        }
    }

    public sealed class AwaitFrames
    {
#if JAGE_ENGINE_SERVICES
        [FrameTest]
        public IEnumerator AudioAdvancesOncePerStepIncludingManualSteps()
        {
            double start = AudioEngine.Time;
            yield return null;
            double step = AudioEngine.Time - start;
            Expect.Greater(step, 0.0);
            AudioEngine.Frame(0.0125);
            yield return null;
            Expect.Near(start + step + 0.0125, AudioEngine.Time, 1e-8);
            yield return Wait.Frames(3);
            Expect.Near(start + step * 4 + 0.0125, AudioEngine.Time, 1e-8);
        }

#endif
        private AwaitProbe _owner = null!;
        private int _main;
        private int _completed;

        private static AwaitProbe Attach(World world) => Behaviours.Attach(world, world.Create(), new AwaitProbe());

        [SetUp]
        public void SetUp()
        {
            _owner = Attach(TestRun.World);
            _main = Environment.CurrentManagedThreadId;
            _completed = 0;
        }

        [Test]
        public void AStepOnlyWorldDrainsPostedWorkWithoutAdvancingFrameWaits()
        {
            var order = new List<int>();
            var wait = Behaviours.Await(_owner);
            wait.NextFrame().OnCompleted(() => order.Add(-1));
            wait.MainThread().OnCompleted(() => order.Add(1));
            wait.FixedStep().OnCompleted(() => order.Add(2));
            Behaviours.RunAsync(_owner, async w =>
            {
                await Task.Yield();
                order.Add(3);
                await w.MainThread();
                order.Add(Environment.CurrentManagedThreadId == _main ? 4 : -1);
            });
            TestRun.Simulation.Run(1);
            Expect.SequenceEqual(new[] { 1, 2, 3 }, order);
            TestRun.Simulation.Run(1);
            Expect.SequenceEqual(new[] { 1, 2, 3, 4 }, order);
            Behaviours.Detach(_owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [Test]
        public void ACommittedBackgroundHopDoesNotThrowCancellationOnTheWorker()
        {
            using var source = new CancellationTokenSource();
            using var done = new ManualResetEventSlim();
            var awaiter = Behaviours.Await(_owner).Background(source.Token).GetAwaiter();
            bool cancelledOnWorker = false;
            awaiter.OnCompleted(() =>
            {
                source.Cancel();
                try { awaiter.GetResult(); }
                catch (OperationCanceledException) { cancelledOnWorker = Environment.CurrentManagedThreadId != _main; }
                finally { done.Set(); }
            });
            Expect.True(done.Wait(TimeSpan.FromSeconds(10)));
            Expect.False(cancelledOnWorker);
        }

        [FrameTest]
        public IEnumerator ACancelledPredicateRunsOnceAndLeavesTheOwnerLive()
        {
            int polls = 0, cancelled = 0;
            Behaviours.RunAsync(_owner, async w =>
            {
                try { await w.Until(() => { ++polls; throw new OperationCanceledException(); }); }
                catch (OperationCanceledException) { ++cancelled; }
            });
            Behaviours.RunAsync(_owner, w => Suspended(w, 0));
            yield return null;
            yield return null;
            Expect.Equal(1, polls);
            Expect.Equal(1, cancelled);
            Expect.Equal(1, _completed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [Test]
        public void AHostDestroyedDuringTheEndPumpCannotResume()
        {
            var victim = Attach(TestRun.World);
            Behaviours.Await(_owner).EndOfFrame().OnCompleted(() => TestRun.World.Destroy(victim.HostEntity));
            Behaviours.Await(victim).EndOfFrame().OnCompleted(() => ++_completed);
            Services.EndFrame(0);
            Expect.Equal(0, _completed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [Test]
        public void DisablePrecedesBothDestroyCallbacksAndReentryDoesNothing()
        {
            int disabled = 0;
            _owner.End = () =>
            {
                disabled = _owner.Disabled;
                if (disabled == 1) Behaviours.Detach(_owner);
            };
            Behaviours.Detach(_owner);
            Expect.Equal(1, disabled);
            Expect.Equal(1, _owner.Destroyed);
        }

        [FrameTest]
        public IEnumerator ASceneInitializerKeepsItsRegisteringUnit()
        {
            var other = new Unit("second");
            AwaitProbe? probe = null;
            using (new RunsAs(other))
                Behaviours.AfterSceneLoad(() => probe = Attach(TestRun.World));
            yield return null;
            Expect.True(probe != null && Behaviours.IsAlive(probe));
            Behaviours.ClearUnit(other);
            Expect.False(Behaviours.IsAlive(probe));
            Expect.True(Behaviours.IsAlive(_owner));
        }

        [FrameTest]
        public IEnumerator FrameAndEndUseTheCoroutinePoint()
        {
            var seen = new List<string>();
            _owner.Update = () => seen.Add("update");
            Behaviours.StartCoroutine(_owner, Routine());
            Behaviours.RunAsync(_owner, Run);
            Expect.SequenceEqual(new[] { "routine-start" }, seen);
            yield return null;
            Expect.SequenceEqual(new[] { "routine-start", "update", "routine", "frame:1:1", "end:1" }, seen);
            yield return null;
            Expect.Equal("end:2", seen[^1]);
            Expect.Equal(0, Behaviours.PendingAwaits);

            IEnumerator Routine() { seen.Add("routine-start"); yield return null; seen.Add("routine"); }
            async Task Run(FrameAwaitables wait)
            {
                await wait.NextFrame();
                Expect.Equal(_main, Environment.CurrentManagedThreadId);
                seen.Add("frame:" + TestRun.Simulation.FrameCount + ":" + _owner.Lates);
                await wait.EndOfFrame();
                seen.Add("end:" + TestRun.Simulation.FrameCount);
                await wait.EndOfFrame();
                seen.Add("end:" + TestRun.Simulation.FrameCount);
            }
        }

        // a Transform written in an end-of-frame continuation and an entity made there are composed in that frame, as a host's frame end does
        [FrameTest]
        public IEnumerator ATransformWrittenAtTheFrameEndIsComposedInThatFrame()
        {
            World w = TestRun.World;
            Entity moved = w.Create<Jage.Components.Transform>();
            w.Get<Jage.Components.Transform>(moved).rotation = Quat.Identity;
            w.Get<Jage.Components.Transform>(moved).scale = new Vec3(1, 1, 1);
            Entity made = Entity.Null;
            Behaviours.RunAsync(_owner, async wait =>
            {
                await wait.EndOfFrame();
                w.Get<Jage.Components.Transform>(moved).position = new Vec3(4, 5, 6);
                made = w.Create<Jage.Components.Transform>();
                w.Get<Jage.Components.Transform>(made).position = new Vec3(7, 8, 9);
                w.Get<Jage.Components.Transform>(made).rotation = Quat.Identity;
                w.Get<Jage.Components.Transform>(made).scale = new Vec3(1, 1, 1);
            });
            yield return null;
            Expect.True(made != Entity.Null, "the continuation ran at the frame end");
            Expect.Equal("4 5 6", Place(w, moved));
            Expect.Equal("7 8 9", Place(w, made));
        }

        private static string Place(World w, Entity e)
        {
            if (!w.Has<Jage.Components.LocalToWorld>(e)) return "none";
            var m = w.Get<Jage.Components.LocalToWorld>(e).value;
            return m.m12.ToString(System.Globalization.CultureInfo.InvariantCulture) + " " + m.m13.ToString(System.Globalization.CultureInfo.InvariantCulture) + " " + m.m14.ToString(System.Globalization.CultureInfo.InvariantCulture);
        }

        [FrameTest]
        public IEnumerator AnAwaitMadeInUpdateWaitsForTheNextFrame()
        {
            _owner.Update = () => { if (_owner.Updates == 1) Behaviours.RunAsync(_owner, Run); };
            yield return null;
            Expect.Equal(0, _completed);
            yield return null;
            Expect.Equal(1, _completed);
            yield return null;
            Expect.Equal(2, _completed);

            async Task Run(FrameAwaitables wait)
            {
                await wait.NextFrame();
                Expect.Equal(2UL, TestRun.Simulation.FrameCount);
                ++_completed;
                await wait.NextFrame();
                Expect.Equal(3UL, TestRun.Simulation.FrameCount);
                ++_completed;
            }
        }

        [Test]
        public void DestroyingADefaultSimulationDoesNothing()
        {
            default(Simulation).Destroy();
            Expect.False(default(Simulation).IsValid);
            Expect.Throws<InvalidOperationException>(() => _ = default(Simulation).Step);
            Expect.Throws<InvalidOperationException>(() => default(Simulation).Run(1));
            Expect.Throws<InvalidOperationException>(() => _ = default(Simulation).World);
        }

        [Test]
        public void FixedWaitsUseStepOrderWithoutAFrameOrClock()
        {
            var order = new List<int>();
            for (int i = 0; i < 3; ++i)
            {
                int index = i;
                Behaviours.RunAsync(_owner, wait => Run(wait, index));
            }
            TestRun.Simulation.Run(3);
            Expect.SequenceEqual(new[] { 10, 11, 12, 20, 21, 22, 30, 31, 32 }, order);
            Expect.Equal(0UL, TestRun.Simulation.FrameCount);
            Expect.Equal(0, Behaviours.PendingAwaits);

            async Task Run(FrameAwaitables wait, int index)
            {
                for (int step = 1; step <= 3; ++step)
                {
                    await wait.FixedStep();
                    Expect.Equal((ulong)step, _owner.Step);
                    Expect.Equal(_main, Environment.CurrentManagedThreadId);
                    order.Add(step * 10 + index);
                }
            }
        }

        [FrameTest]
        public IEnumerator ReadyContinuationsKeepRegistrationOrderAcrossOwners()
        {
            var other = Attach(TestRun.World);
            var order = new List<int>();
            Behaviours.RunAsync(other, w => Run(w, 1));
            Behaviours.RunAsync(_owner, w => Run(w, 2));
            Behaviours.RunAsync(other, w => Run(w, 3));
            yield return null;
            Expect.SequenceEqual(new[] { 1, 2, 3 }, order);
            async Task Run(FrameAwaitables wait, int value) { await wait.NextFrame(); order.Add(value); }
        }

        [Test]
        public void ScaledAndUnscaledSecondsUseTheSuppliedFrameTime()
        {
            var frames = new ulong[2];
            TestRun.Simulation.Pause(true);
            Behaviours.RunAsync(_owner, w => Run(w, false, 0));
            Behaviours.RunAsync(_owner, w => Run(w, true, 1));
            Services.Frame(TestRun.Simulation, 0.125f);
            Services.Frame(TestRun.Simulation, 0.125f);
            Expect.Equal(0UL, frames[0]);
            Expect.Equal(2UL, frames[1]);
            var simulation = TestRun.Simulation;
            simulation.TimeScale = 0.5;
            for (int i = 0; i < 3; ++i) Services.Frame(TestRun.Simulation, 0.125f);
            Expect.Equal(0UL, frames[0]);
            Services.Frame(TestRun.Simulation, 0.125f);
            Expect.Equal(6UL, frames[0]);
            Expect.Equal(0, Behaviours.PendingAwaits);
            async Task Run(FrameAwaitables wait, bool unscaled, int slot)
            { await wait.Seconds(0.25, unscaled); frames[slot] = TestRun.Simulation.FrameCount; }
        }

        // Bug: 0.01 s as a float counted 9 999 999 ns, so a second at 100 frames took 101
        [Test]
        public void AFrameCountsItsSecondsToTheNearestNanosecond()
        {
            Services.Frame(TestRun.Simulation, 0.01f);
            Expect.Equal(0.01, TestRun.Simulation.UnscaledFrameSeconds);
        }

        // Bug: a fixed wait counted the simulation's steps, so after a restore it stood until the old step came round
        [Test]
        public void AFixedWaitResumesInTheNextStepAfterARestoreToAnEarlierOne()
        {
            var simulation = TestRun.Simulation;
            simulation.Run(2);
            var early = simulation.State;
            simulation.Run(10);
            Behaviours.RunAsync(_owner, async w => { await w.FixedStep(); ++_completed; });
            Expect.True(simulation.Restore(early));
            simulation.Run(1);
            Expect.Equal(1, _completed);
        }

        [FrameTest]
        public IEnumerator ConditionsArePolledOncePerFrameAfterUpdates()
        {
            int polls = 0;
            bool ready = false;
            Behaviours.RunAsync(_owner, Run);
            yield return null;
            Expect.Equal(1, polls);
            Expect.Equal(0, _completed);
            _owner.Update = () => ready = true;
            yield return null;
            Expect.Equal(2, polls);
            Expect.Equal(1, _completed);
            async Task Run(FrameAwaitables wait)
            {
                await wait.Until(() => { ++polls; return ready; });
                Expect.Equal(2UL, TestRun.Simulation.FrameCount);
                Expect.Equal(2, _owner.Lates);
                ++_completed;
            }
        }

        [FrameTest]
        public IEnumerator TokenCancellationResumesOnMainWithTheOriginalToken()
        {
            using var cancellation = new CancellationTokenSource();
            int cancelled = 0;
            for (int kind = 0; kind < 6; ++kind)
            {
                int which = kind;
                Behaviours.RunAsync(_owner, w => Run(w, which));
            }
            Task.Run(cancellation.Cancel).GetAwaiter().GetResult();
            Expect.Equal(0, cancelled);
            TestRun.Simulation.Pause(true);
            Services.Frame(TestRun.Simulation, 0.125f);
            Expect.Equal(6, cancelled);
            Expect.Equal(0, Behaviours.PendingAwaits);
            Behaviours.RunAsync(_owner, w => Run(w, 0));
            Behaviours.RunAsync(_owner, w => Run(w, 6));
            Expect.Equal(6, cancelled);
            yield return null;
            Expect.Equal(8, cancelled);
            async Task Run(FrameAwaitables wait, int kind)
            {
                try
                {
                    await (kind switch
                    {
                        0 => wait.NextFrame(cancellation.Token),
                        1 => wait.FixedStep(cancellation.Token),
                        2 => wait.EndOfFrame(cancellation.Token),
                        3 => wait.Seconds(100, cancellation: cancellation.Token),
                        4 => wait.Until(static () => false, cancellation.Token),
                        5 => wait.MainThread(cancellation.Token),
                        _ => wait.Background(cancellation.Token),
                    });
                    Expect.Fail("a cancelled wait completed normally");
                }
                catch (OperationCanceledException e)
                {
                    Expect.Equal(cancellation.Token, e.CancellationToken);
                    Expect.Equal(_main, Environment.CurrentManagedThreadId);
                    ++cancelled;
                }
            }
        }

        [FrameTest]
        public IEnumerator DestroyDiscardsEveryKindAndItsTaskObserver()
        {
            for (int kind = 0; kind < 6; ++kind)
            {
                int which = kind;
                Behaviours.RunAsync(_owner, w => Suspended(w, which));
            }
            Expect.Greater(Behaviours.PendingAwaits, 0);
            Behaviours.Detach(_owner);
            Expect.Equal(1, _owner.Destroyed);
            Expect.Equal(0, Behaviours.PendingAwaits);
            yield return null;
            Expect.Equal(0, _completed);
        }

        [FrameTest]
        public IEnumerator NativeEntityDestructionDiscardsBeforeTheNextCallback()
        {
            Behaviours.RunAsync(_owner, w => Suspended(w, 0));
            TestRun.World.Commands.Destroy(_owner.HostEntity);
            yield return null;
            Expect.Equal(1, _owner.Destroyed);
            Expect.Equal(0, _completed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [FrameTest]
        public IEnumerator DestroyInsideAContinuationDiscardsTheRestOfTheBatch()
        {
            Behaviours.RunAsync(_owner, Destroy);
            Behaviours.RunAsync(_owner, w => Suspended(w, 0));
            yield return null;
            Expect.Equal(0, _completed);
            Expect.Equal(0, Behaviours.PendingAwaits);
            async Task Destroy(FrameAwaitables wait) { await wait.NextFrame(); Behaviours.Detach(_owner); }
        }

        [FrameTest]
        public IEnumerator WorldUnloadKeepsAnotherWorldsAwaits()
        {
            NetWorlds.SetInstaller(static (setup, _) => Behaviours.Install(setup));
            var world = NetWorlds.CreateServer("await-world");
            Expect.True(world.IsValid);
            var owner = Attach(world);
            for (int kind = 0; kind < 6; ++kind)
            {
                int which = kind;
                Behaviours.RunAsync(owner, w => Suspended(w, which));
            }
            NetWorlds.Destroy(world);
            Expect.Equal(1, owner.Destroyed);
            Expect.Equal(0, Behaviours.PendingAwaits);
            Behaviours.RunAsync(_owner, w => Suspended(w, 0));
            yield return null;
            Expect.Equal(1, _completed);
        }

        [Test]
        public void NativeWorldDestructionDiscardsItsPostedReturn()
        {
            var world = World.CreateWorld();
            var owner = Attach(world);
            Behaviours.RunAsync(owner, async wait => { await wait.MainThread(); ++_completed; });
            Expect.Greater(Behaviours.PendingAwaits, 0);
            world.DestroyWorld();
            Expect.Equal(0, Behaviours.PendingAwaits);
            Expect.Equal(0, _completed);
            Expect.False(Behaviours.IsAlive(owner));
            Expect.True(Behaviours.IsAlive(_owner));
        }

        // every awaitable of FrameAwaitables and an awaited Task resume on the script thread; Background alone leaves it, as asked
        [FrameTest]
        public IEnumerator EveryAwaitableResumesOnTheScriptThread()
        {
            var seen = new List<string>();
            bool ready = false;
            Behaviours.RunAsync(_owner, Run);
            var clock = System.Diagnostics.Stopwatch.StartNew();
            while (Volatile.Read(ref _completed) == 0 && clock.Elapsed < TimeSpan.FromSeconds(30))
            {
                ready = true;
                yield return null;
            }
            Expect.True(_completed == 1, "the method stopped after: " + string.Join(", ", seen));
            Expect.SequenceEqual(new[] { "frame main", "fixed main", "end main", "seconds main", "unscaled main", "until main", "main main", "delay main",
                                         "yield main", "background off", "back main" }, seen);
            Expect.Equal(0, Behaviours.PendingAwaits);
            async Task Run(FrameAwaitables wait)
            {
                void Seen(string what) => seen.Add(what + (Environment.CurrentManagedThreadId == _main ? " main" : " off"));
                await wait.NextFrame();
                Seen("frame");
                await wait.FixedStep();
                Seen("fixed");
                await wait.EndOfFrame();
                Seen("end");
                await wait.Seconds(0.25);
                Seen("seconds");
                await wait.Seconds(0.25, unscaled: true);
                Seen("unscaled");
                await wait.Until(() => ready);
                Seen("until");
                await wait.MainThread();
                Seen("main");
                await Task.Delay(1);
                Seen("delay");
                await Task.Yield();
                Seen("yield");
                await wait.Background();
                Seen("background");
                await wait.MainThread();
                Seen("back");
                Interlocked.Increment(ref _completed);
            }
        }

        // a world destroyed on another thread: its behaviours are gone at once and nothing reads the freed world
        [Test]
        public void AWorldDestroyedOnAnotherThreadLeavesNoLiveBehaviour()
        {
            var world = World.CreateWorld();
            var owner = Attach(world);
            Expect.True(Behaviours.IsAlive(owner));
            // a thread of its own: its creation and join order the destroy for the thread sanitizer, which a pool's queue does not
            var destroyer = new Thread(() => world.DestroyWorld());
            destroyer.Start();
            destroyer.Join();
            Expect.False(Behaviours.IsAlive(owner));
            Expect.True(Behaviours.IsAlive(_owner));
            var again = World.CreateWorld();
            var next = Attach(again);
            Expect.True(Behaviours.IsAlive(next), "a world made afterwards, possibly at the same address, keeps its behaviours");
            again.DestroyWorld();
        }

        [FrameTest]
        public IEnumerator StopLeavesNoWaitOrPostedCallback()
        {
            for (int kind = 0; kind < 6; ++kind)
            {
                int which = kind;
                Behaviours.RunAsync(_owner, w => Suspended(w, which));
            }
            Gc.BeginPlay();
            Gc.EndPlay();
            Expect.Equal(0, Behaviours.PendingAwaits);
            yield return null;
            Expect.Equal(0, _completed);
        }

        private async Task Suspended(FrameAwaitables wait, int kind)
        {
            await (kind switch
            {
                0 => wait.NextFrame(),
                1 => wait.FixedStep(),
                2 => wait.EndOfFrame(),
                3 => wait.Seconds(100),
                4 => wait.Until(static () => false),
                _ => wait.MainThread(),
            });
            ++_completed;
        }

        [FrameTest]
        public IEnumerator BackgroundAndReturnUseTheThreadPoolAndNextScriptPoint()
        {
            using var posted = new ManualResetEventSlim();
            int worker = 0;
            Behaviours.RunAsync(_owner, Run);
            Expect.True(posted.Wait(TimeSpan.FromSeconds(30)), "background work did not post its return");
            Expect.NotEqual(_main, worker);
            Expect.Equal(0, _completed);
            yield return null;
            Expect.Equal(1, _completed);
            async Task Run(FrameAwaitables wait)
            {
                await wait.Background();
                worker = Environment.CurrentManagedThreadId;
                await new SignalledReturn(wait.MainThread(), posted);
                Expect.Equal(_main, Environment.CurrentManagedThreadId);
                Expect.Equal(1UL, TestRun.Simulation.FrameCount);
                ++_completed;
            }
        }

        // both read the script thread's maps, so they are refused before they look the behaviour up
        [FrameTest]
        public IEnumerator AwaitAndRunAsyncAreRefusedOffTheScriptThread()
        {
            using var posted = new ManualResetEventSlim();
            string awaited = "no refusal", started = "no refusal";
            Behaviours.RunAsync(_owner, Run);
            Expect.True(posted.Wait(TimeSpan.FromSeconds(30)), "background work did not post its return");
            yield return null;
            Expect.Equal(1, _completed);
            Expect.Equal("Behaviours.Await runs on the script thread: await MainThread first", awaited);
            Expect.Equal("Behaviours.RunAsync runs on the script thread: await MainThread first", started);
            async Task Run(FrameAwaitables wait)
            {
                await wait.Background();
                try { _ = Behaviours.Await(_owner); }
                catch (InvalidOperationException e) { awaited = e.Message; }
                try { Behaviours.RunAsync(_owner, static _ => Task.CompletedTask); }
                catch (InvalidOperationException e) { started = e.Message; }
                await new SignalledReturn(wait.MainThread(), posted);
                ++_completed;
            }
        }

        // a Background segment's Temp is its own and survives the frame's reset; after an await of a Task the pool thread has none and is refused
        [FrameTest]
        public IEnumerator BackgroundTempIsTheSegmentsAndAPoolThreadOutsideItIsRefused()
        {
            using var allocated = new ManualResetEventSlim();
            using var reset = new ManualResetEventSlim();
            using var done = new ManualResetEventSlim();
            bool survived = false, refusedAfterDelay = false;
            Behaviours.RunAsync(_owner, Run);
            Expect.True(allocated.Wait(TimeSpan.FromSeconds(30)), "the background segment did not allocate");
            TempArena.Reset();
            reset.Set();
            Expect.True(done.Wait(TimeSpan.FromSeconds(30)), "background work did not finish");
            bool refusedOnTaskRun = Task.Run(() =>
            {
                try { using var t = new NativeArray<int>(1, Allocator.Temp); return false; }
                catch (InvalidOperationException) { return true; }
            }).Result;
            Expect.True(survived, "the segment's Temp survives a reset of the frame arena");
            Expect.True(refusedAfterDelay, "Temp after an await of a Task is refused");
            Expect.True(refusedOnTaskRun, "Temp on Task.Run is refused");
            yield return null;
            async Task Run(FrameAwaitables wait)
            {
                await wait.Background();
                var temp = new NativeArray<int>(1, Allocator.Temp);
                allocated.Set();
                reset.Wait(TimeSpan.FromSeconds(30));
                try { temp[0] = 1; survived = temp[0] == 1; } catch (ObjectDisposedException) { }
                await Task.Delay(1);
                try { using var later = new NativeArray<int>(1, Allocator.Temp); } catch (InvalidOperationException) { refusedAfterDelay = true; }
                done.Set();
            }
        }

        [FrameTest]
        public IEnumerator ReturningFromBackgroundCannotOutliveTheOwner()
        {
            using var posted = new ManualResetEventSlim();
            Behaviours.RunAsync(_owner, Run);
            Expect.True(posted.Wait(TimeSpan.FromSeconds(30)), "background work did not post its return");
            Behaviours.Detach(_owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
            yield return null;
            Expect.Equal(0, _completed);
            async Task Run(FrameAwaitables wait)
            {
                await wait.Background();
                await new SignalledReturn(wait.MainThread(), posted);
                ++_completed;
            }
        }

        private readonly struct SignalledReturn : ICriticalNotifyCompletion
        {
            private readonly FrameAwaitable _wait;
            private readonly ManualResetEventSlim _posted;
            internal SignalledReturn(FrameAwaitable wait, ManualResetEventSlim posted) { _wait = wait; _posted = posted; }
            public SignalledReturn GetAwaiter() => this;
            public bool IsCompleted => false;
            public void GetResult() => _wait.GetResult();
            public void OnCompleted(Action continuation) => UnsafeOnCompleted(continuation);
            public void UnsafeOnCompleted(Action continuation) { _wait.UnsafeOnCompleted(continuation); _posted.Set(); }
        }

        [FrameTest]
        public IEnumerator PostedAndFrameContinuationsKeepTheirCombinedOrder()
        {
            var order = new List<int>();
            var wait = Behaviours.Await(_owner);
            wait.MainThread().OnCompleted(() => order.Add(1));
            wait.NextFrame().OnCompleted(() => order.Add(2));
            wait.MainThread().OnCompleted(() => order.Add(3));
            yield return null;
            Expect.SequenceEqual(new[] { 1, 2, 3 }, order);
        }

        [FrameTest]
        public IEnumerator TaskAndAsyncVoidFaultsNameAndStopTheirBehaviour()
        {
            var other = Attach(TestRun.World);
            ExpectFault("task-fault");
            Behaviours.RunAsync(_owner, async w => { await w.NextFrame(); throw new InvalidOperationException("task-fault"); });
            ExpectFault("void-fault");
            other.Start = FailVoid;
            yield return null;
            yield return null;
            int updates = _owner.Updates, otherUpdates = other.Updates;
            yield return null;
            Expect.Equal(updates, _owner.Updates);
            Expect.Equal(otherUpdates, other.Updates);
            Expect.Equal(0, Behaviours.PendingAwaits);
            async void FailVoid() { await Behaviours.Await(other).NextFrame(); throw new InvalidOperationException("void-fault"); }
        }

        // Bug: a task's fault was read after every continuation of the point, so the stopped behaviour's next one still ran
        [FrameTest]
        public IEnumerator ATaskFaultStopsTheBehaviourBeforeItsNextContinuation()
        {
            int resumed = 0;
            ExpectFault("first-fault");
            Behaviours.RunAsync(_owner, async w => { await w.NextFrame(); throw new InvalidOperationException("first-fault"); });
            Behaviours.RunAsync(_owner, async w => { await w.NextFrame(); ++resumed; });
            yield return null;
            Expect.Equal(0, resumed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [FrameTest]
        public IEnumerator AnAsyncVoidTaskHopKeepsTheScriptFaultContext()
        {
            using var complete = new ManualResetEventSlim();
            var source = new TaskCompletionSource();
            _owner.Start = FailVoid;
            yield return null;
            ExpectFault("task-hop-fault");
            Task.Run(() => { source.SetResult(); complete.Set(); }).GetAwaiter().GetResult();
            Expect.True(complete.IsSet);
            yield return null;
            yield return null;
            Expect.Equal(0, Behaviours.PendingAwaits);
            async void FailVoid() { await source.Task; throw new InvalidOperationException("task-hop-fault"); }
        }

        [FrameTest]
        public IEnumerator AThrowingConditionUsesTheScriptFaultPath()
        {
            ExpectFault("condition-fault");
            Behaviours.RunAsync(_owner, async w => { await w.Until(static () => throw new InvalidOperationException("condition-fault")); });
            yield return null;
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [FrameTest]
        public IEnumerator SynchronousMessageFaultUsesTheSameNamedPath()
        {
            ExpectFault("message-fault");
            _owner.Start = static () => throw new InvalidOperationException("message-fault");
            yield return null;
            Expect.Equal(0, _owner.Updates);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [Test]
        public void AnAsyncVoidDestroyMessageReportsAnImmediateFault()
        {
            ExpectFault("destroy-fault");
            _owner.Destroy = async () => { await Task.CompletedTask; throw new InvalidOperationException("destroy-fault"); };
            Behaviours.Detach(_owner);
            Expect.Equal(1, _owner.Destroyed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        private static void ExpectFault(string text) => LogExpect.Message(Jage.Testing.Severity.Error,
            new Regex(@"RunnerFixture\.AwaitProbe threw and is stopped: System\.InvalidOperationException: " + text));

        [Test]
        public void HotAwaitsAndTheirRunnerAllocateNothingAfterWarmup()
        {
            bool stop = false;
            int next = 0, fixedStep = 0, end = 0;
            Behaviours.RunAsync(_owner, Next);
            Behaviours.RunAsync(_owner, Fixed);
            Behaviours.RunAsync(_owner, End);
            Action tick = () => { TestRun.Simulation.Run(1); Services.Frame(TestRun.Simulation, 0.125f); };
            for (int i = 0; i < 64; ++i) tick();
            int beforeNext = next, beforeFixed = fixedStep, beforeEnd = end;
            Expect.AllocationFree(() => { for (int i = 0; i < 128; ++i) tick(); });
            Expect.Equal(128, next - beforeNext);
            Expect.Equal(128, fixedStep - beforeFixed);
            Expect.Equal(128, end - beforeEnd);
            stop = true;
            tick();
            Expect.Equal(0, Behaviours.PendingAwaits);
            async Task Next(FrameAwaitables w) { while (!stop) { await w.NextFrame(); ++next; } }
            async Task Fixed(FrameAwaitables w) { while (!stop) { await w.FixedStep(); ++fixedStep; } }
            async Task End(FrameAwaitables w) { while (!stop) { await w.EndOfFrame(); ++end; } }
        }

        [Test]
        public void AHeadlessTickEndsAtItsFrameEndWithoutAFrame()
        {
            int ends = 0, frames = 0, steps = 0;
            Behaviours.RunAsync(_owner, async w => { while (true) { await w.EndOfFrame(); ++ends; } });
            Behaviours.RunAsync(_owner, async w => { await w.NextFrame(); ++frames; });
            Behaviours.RunAsync(_owner, async w => { while (true) { await w.FixedStep(); ++steps; } });
            for (int tick = 1; tick <= 3; ++tick)
            {
                TestRun.Simulation.Run(1);
                Services.EndFrame(1f / 60);
                Expect.Equal(tick, ends);
                Expect.Equal(tick, steps);
            }
            Expect.Equal(0UL, TestRun.Simulation.FrameCount);
            Expect.Equal(0, frames);
            Behaviours.Detach(_owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }

        [FrameTest]
        public IEnumerator ABackgroundHopDoesNotResumeIntoADestroyedWorld()
        {
            using var running = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
            using var posted = new ManualResetEventSlim();
            var world = World.CreateWorld();
            var owner = Attach(world);
            Behaviours.RunAsync(owner, Run);
            Expect.True(running.Wait(TimeSpan.FromSeconds(30)), "the background segment did not start");
            world.DestroyWorld();
            release.Set();
            Expect.True(posted.Wait(TimeSpan.FromSeconds(30)), "the background segment did not reach its return");
            Expect.Equal(0, Behaviours.PendingAwaits);
            yield return null;
            yield return null;
            Expect.Equal(0, _completed);
            Expect.False(Behaviours.IsAlive(owner));
            async Task Run(FrameAwaitables wait)
            {
                await wait.Background();
                running.Set();
                release.Wait();
                await new SignalledReturn(wait.MainThread(), posted);
                ++_completed;
            }
        }

        [FrameTest]
        public IEnumerator TenThousandCancelledAwaitsLeaveNoEntryAndNoGrowth()
        {
            int cancelled = 0, capacity = 0;
            for (int batch = 0; batch < 2; ++batch)
            {
                using var source = new CancellationTokenSource();
                for (int i = 0; i < 10_000; ++i)
                {
                    int kind = i % 5;
                    Behaviours.RunAsync(_owner, w => Run(w, kind, source.Token));
                }
                Expect.Equal(20_000, Behaviours.PendingAwaits, "10 000 waits and their 10 000 observed tasks");
                if (batch == 0) capacity = Behaviours.AwaitCapacity;
                Expect.Equal(capacity, Behaviours.AwaitCapacity, "the second batch reuses the first batch's slots");
                source.Cancel();
                yield return null;
                Expect.Equal((batch + 1) * 10_000, cancelled);
                Expect.Equal(0, Behaviours.PendingAwaits);
            }
            for (int i = 0; i < 10_000; ++i)
            {
                int kind = i % 6;
                Behaviours.RunAsync(_owner, w => Suspended(w, kind));
            }
            Behaviours.Detach(_owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
            async Task Run(FrameAwaitables wait, int kind, CancellationToken token)
            {
                try
                {
                    await (kind switch
                    {
                        0 => wait.NextFrame(token),
                        1 => wait.FixedStep(token),
                        2 => wait.EndOfFrame(token),
                        3 => wait.Seconds(100, cancellation: token),
                        _ => wait.Until(static () => false, token),
                    });
                }
                catch (OperationCanceledException) { ++cancelled; }
            }
        }

        [Test]
        public void EndOfTickRunsWithoutAnyRendererCall()
        {
            ulong resumed = 0;
            Behaviours.RunAsync(_owner, async w => { await w.EndOfFrame(); resumed = TestRun.Simulation.FrameCount; });
            TestRun.Simulation.Run(1);
            TestRun.Simulation.Present(16_666_667);
            Expect.Equal(0UL, resumed);
            Services.EndFrame(1f / 60);
            Expect.Equal(1UL, resumed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }
    }
}

namespace RunnerFixture
{
    public sealed class AwaitFramesStopA
    {
        internal static int Resumed;
        [Test]
        public void LeaveAWaitForRunnerCleanup()
        {
            Resumed = 0;
            var owner = Behaviours.Attach(TestRun.World, TestRun.World.Create(), new AwaitProbe());
            Behaviours.RunAsync(owner, static async wait => { await wait.NextFrame(); ++Resumed; });
            Expect.Greater(Behaviours.PendingAwaits, 0);
        }
    }

    public sealed class AwaitFramesStopB
    {
        [FrameTest]
        public IEnumerator TheNextTestInheritsNoContinuation()
        {
            Expect.Equal(0, Behaviours.PendingAwaits);
            yield return null;
            Expect.Equal(0, AwaitFramesStopA.Resumed);
            Expect.Equal(0, Behaviours.PendingAwaits);
        }
    }
}

namespace RunnerFixture
{
    // the order fixed-step continuations run in; scripting.await_frames_determinism compares it over worker counts
    public sealed class AwaitFramesDeterminism
    {
        [Test]
        public void FixedStepContinuationsRunInOneOrder()
        {
            ulong first = Run(), second = Run();
            Expect.Equal(first, second);
            TestRun.WriteLine("await-sequence " + first.ToString("x16"));
        }

        private static ulong Run()
        {
            var world = TestRun.World;
            ulong hash = 14695981039346656037UL, start = TestRun.Simulation.Step;
            int events = 0;
            using var stop = new CancellationTokenSource();
            var owners = new AwaitProbe[64];
            for (int i = 0; i < owners.Length; ++i)
            {
                owners[i] = Behaviours.Attach(world, world.Create(), new AwaitProbe());
                int index = i;
                Behaviours.RunAsync(owners[i], w => Loop(w, index));
            }
            TestRun.Simulation.Run(40);
            stop.Cancel();
            TestRun.Simulation.Run(1);
            foreach (var owner in owners) Behaviours.Detach(owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
            Expect.Greater(events, 1000);
            return hash;

            async Task Loop(FrameAwaitables wait, int index)
            {
                try
                {
                    for (int round = 0; ; ++round)
                    {
                        for (int k = 0; k <= (index + round) % 3; ++k) await wait.FixedStep(stop.Token);
                        Fold((ulong)index);
                        Fold(TestRun.Simulation.Step - start);
                        ++events;
                        if (index % 7 == round % 7) Behaviours.RunAsync(owners[(index * 5 + round) % owners.Length], Spawned);
                    }
                }
                catch (OperationCanceledException) { }
            }

            async Task Spawned(FrameAwaitables wait)
            {
                await wait.FixedStep(stop.Token);
                Fold(0xFFFF);
                Fold(TestRun.Simulation.Step - start);
            }

            void Fold(ulong value)
            {
                for (int b = 0; b < 8; ++b) { hash ^= (value >> (8 * b)) & 0xFF; hash *= 1099511628211UL; }
            }
        }
    }

    // nanoseconds per await and per frame with 1, 1000 and 100 000 waiting awaits (manual 22); run by hand, not in ctest
    public sealed class AwaitCost
    {
        [Test]
        public void PerAwaitAndPerFrame()
        {
            for (int sweep = 0; sweep < 2; ++sweep)
                foreach (int count in new[] { 1, 1000, 100_000 })
                    for (int form = 0; form < 4; ++form) Measure(form, count, sweep == 1);
        }

        // the first sweep lets the JIT tier the code up; the second is reported
        private static void Measure(int form, int count, bool report)
        {
            var world = TestRun.World;
            var owner = Behaviours.Attach(world, world.Create(), new AwaitProbe());
            bool stop = false;
            long resumed = 0;
            int frames = count >= 100_000 ? 40 : 400;
            for (int i = 0; i < 20; ++i) Tick();
            long baseline = Time(frames);
            for (int i = 0; i < count; ++i) Behaviours.RunAsync(owner, Loop);
            for (int i = 0; i < 20; ++i) Tick();
            long before = resumed;
            long loaded = Time(frames);
            Expect.Equal(form == 3 ? 0 : (long)frames * count, resumed - before);
            stop = true;
            Tick();
            Behaviours.Detach(owner);
            Expect.Equal(0, Behaviours.PendingAwaits);
            double perFrame = (double)(loaded - baseline) / frames;
            string name = form switch { 0 => "next-frame", 1 => "fixed-step", 2 => "end-of-frame", _ => "seconds-waiting" };
            if (report) TestRun.WriteLine($"await-cost {name} n={count} frames={frames} ns/frame={perFrame:F0} ns/await={perFrame / count:F1}");

            static long Time(int n)
            {
                var watch = System.Diagnostics.Stopwatch.StartNew();
                for (int i = 0; i < n; ++i) Tick();
                return (long)(watch.ElapsedTicks * (1e9 / System.Diagnostics.Stopwatch.Frequency));
            }

            static void Tick()
            {
                TestRun.Simulation.Run(1);
                Services.Frame(TestRun.Simulation, 1f / 60);
            }

            async Task Loop(FrameAwaitables w)
            {
                while (!stop)
                {
                    if (form == 0) await w.NextFrame();
                    else if (form == 1) await w.FixedStep();
                    else if (form == 2) await w.EndOfFrame();
                    else await w.Seconds(1e9);
                    ++resumed;
                }
            }
        }
    }
}
