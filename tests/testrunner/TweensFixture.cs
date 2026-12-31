using System;
using System.Diagnostics;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Jage;
using Jage.Components;
using Jage.Testing;
using Jage.Tweens;

namespace RunnerFixture
{
    [Component]
    public partial struct TweenHealth
    {
        public float hp;
        public int charges;
        public Color tint;
    }

    [Component("TweenChunkTarget")]
    public partial struct TweenChunkTarget
    {
        public int index;
        public byte started;
    }

    [Component("TweenChunkBadTarget")]
    public partial struct TweenChunkBadTarget
    {
        public byte tried;
    }

    [Component("TweenChunkHoldTarget")]
    public partial struct TweenChunkHoldTarget
    {
        public byte active;
    }

    public sealed class TweenChunkHoldProbe : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("tween-chunk-hold-probe").Group(SystemGroup.Simulation).Write<TweenChunkHoldTarget>();

        [PerEvent("The test arms one chunk to create the check thread")]
        private static byte ProbeOtherNonJobThread()
        {
            var prop = typeof(World).Assembly.GetType("Jage.Dispatch")!.GetProperty(
                "InChunkSystem", System.Reflection.BindingFlags.Static | System.Reflection.BindingFlags.NonPublic)!;
            bool inChunkA = (bool)prop.GetValue(null)!;
            bool inChunkB = true;
            var threadB = new Thread(() => inChunkB = (bool)prop.GetValue(null)!) { IsBackground = true };
            threadB.Start();
            threadB.Join();
            return (byte)(inChunkA && !inChunkB ? 2 : 3);
        }

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var targets = chunk.Get<TweenChunkHoldTarget>();
            for (int i = 0; i < chunk.Count; ++i)
            {
                if (targets[i].active != 1) continue;
                targets[i].active = ProbeOtherNonJobThread();
            }
        }
    }

    public sealed class TweenChunkStarter : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("tween-chunk-starter").Group(SystemGroup.Simulation).Write<TweenChunkTarget>().Read<Transform>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var targets = chunk.Get<TweenChunkTarget>();
            var entities = chunk.Entities;
            for (int i = 0; i < chunk.Count; ++i)
            {
                if (targets[i].started != 0) continue;
                targets[i].started = 1;
                int k = targets[i].index;
                Tween.Move(ref ctx, entities[i], new Vec3(k + 1f, (k & 7) * 0.5f, 0f), 0.2f,
                    ease: Ease.OutQuad, tag: 77u);
            }
        }
    }

    public sealed class TweenChunkBadQueueStarter : IChunkSystem
    {
        public static int RefusedCount;
        public void Declare(SystemBuilder b) => b.Name("tween-chunk-bad-starter").Group(SystemGroup.Simulation).Write<TweenChunkBadTarget>().Read<Transform>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var bad = chunk.Get<TweenChunkBadTarget>();
            var entities = chunk.Entities;
            for (int i = 0; i < chunk.Count; ++i)
            {
                if (bad[i].tried != 0) continue;
                bad[i].tried = 1;
                var h = Tween.Move(entities[i], new Vec3(1f, 0f, 0f), 0.2f);
                if (!h.IsValid) Interlocked.Increment(ref RefusedCount);
            }
        }
    }

    public class RunnerPassingTweens
    {
        private sealed class CallbackState
        {
            public int Starts, Loops, LastLoop, Completes, Kills, Rewinds, Updates, Pauses, Resumes, Delays;
            public int ChainRemaining;
            public Entity ChainEntity;
            public float TargetX;
            public float StepSec;
        }

        [Test]
        public void TweenStructIsSixteenBytesAndStartsMoveScaleRotateAndFieldViaQueue()
        {
            Expect.Equal(16, System.Runtime.InteropServices.Marshal.SizeOf<Tween>(), "Tween struct handle is 16 bytes");

            var w = TestRun.World;
            var e = w.Create<Transform, TweenHealth>();
            w.Get<Transform>(e) = new Transform { position = new Vec3(0, 0, 0), rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };
            w.Get<TweenHealth>(e) = new TweenHealth { hp = 100f, charges = 0, tint = new Color(0, 0, 0, 1) };

            var tm = Tween.Move(e, new Vec3(10, 20, 30), 0.2f).Ease(Ease.Linear);
            var ts = Tween.Scale(e, new Vec3(2, 3, 4), 0.2f).Ease(Ease.OutQuad);
            var tr = Tween.RotateEuler(e, new Vec3(0, 90, 0), 0.2f).Ease(Ease.Linear);
            var tf = Tween.Field(e, TweenHealth.hpField, 0f, 0.2f).Ease(Ease.Linear);
            var ti = Tween.Field(e, TweenHealth.chargesField, 10, 0.2f).Ease(Ease.Linear);
            var tc = Tween.Field(e, TweenHealth.tintField, new Color(1, 0.5f, 0.25f, 1), 0.2f).Ease(Ease.Linear);

            Expect.True(tm.IsValid && ts.IsValid && tr.IsValid && tf.IsValid && ti.IsValid && tc.IsValid);
            Expect.True(Tweens.IsTweening(e), "queued tween reports IsTweening after drain");

            TestRun.Simulation.Run(12);

            ref var xf = ref w.Get<Transform>(e);
            ref var hp = ref w.Get<TweenHealth>(e);
            Expect.True(MathF.Abs(xf.position.x - 10f) < 1e-4f && MathF.Abs(xf.position.y - 20f) < 1e-4f && MathF.Abs(xf.position.z - 30f) < 1e-4f,
                "Move landed at target: {0}", xf.position);
            Expect.True(MathF.Abs(xf.scale.x - 2f) < 1e-4f && MathF.Abs(xf.scale.y - 3f) < 1e-4f && MathF.Abs(xf.scale.z - 4f) < 1e-4f,
                "Scale landed at target: {0}", xf.scale);
            Expect.True(MathF.Abs(hp.hp) < 1e-4f, "Field float landed at 0: {0}", hp.hp);
            Expect.Equal(10, hp.charges, "Field int landed at 10");
            Expect.True(MathF.Abs(hp.tint.r - 1f) < 1e-4f && MathF.Abs(hp.tint.g - 0.5f) < 1e-4f, "Field color landed");
            Expect.False(tm.IsAlive, "completed Move is no longer alive");
        }

        [Test]
        public void GeneratedEngineFieldRefTweensEngineComponentField()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = new Vec3(1, 2, 3), rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };

            var t = Tween.Field(e, Transform.positionField, new Vec3(5, 6, 7), 0.1f).Ease(Ease.Linear);
            Expect.True(t.IsValid);
            TestRun.Simulation.Run(6);
            ref var xf = ref w.Get<Transform>(e);
            Expect.True(MathF.Abs(xf.position.x - 5f) < 1e-4f && MathF.Abs(xf.position.y - 6f) < 1e-4f && MathF.Abs(xf.position.z - 7f) < 1e-4f,
                "engine component FieldRef landed: {0}", xf.position);
        }

        [Test]
        public void FluentModifiersControlFiltersAndGroupTimeScaleWork()
        {
            var w = TestRun.World;
            var e1 = w.Create<Transform>();
            var e2 = w.Create<Transform>();
            w.Get<Transform>(e1) = new Transform { position = new Vec3(2, 0, 0), rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };
            w.Get<Transform>(e2) = new Transform { position = new Vec3(0, 0, 0), rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };

            var t1 = Tween.Move(e1, new Vec3(3, 0, 0), 0.2f).Relative().Snap().Tag(77u).Group(3);
            var t2 = Tween.Move(e2, new Vec3(10, 0, 0), 0.4f).Tag(77u).Group(3).Ease(Ease.Linear);

            Tweens.SetGroupTimeScale(3, 0.0);
            Expect.True(Math.Abs(Tweens.GroupTimeScale(3) - 0.0) < 1e-6);
            TestRun.Simulation.Run(5);
            Expect.True(MathF.Abs(w.Get<Transform>(e2).position.x) < 1e-4f, "group time scale 0 freezes tracks");

            Tweens.SetGroupTimeScale(3, 1.0);
            t2.Pause();
            TestRun.Simulation.Run(10);
            Expect.True(MathF.Abs(w.Get<Transform>(e1).position.x - 5f) < 1e-4f, "relative move finished at 2+3=5");
            Expect.True(MathF.Abs(w.Get<Transform>(e2).position.x) < 1e-4f, "paused track stayed at 0");

            t2.Resume();
            TestRun.Simulation.Run(3);
            Expect.True(w.Get<Transform>(e2).position.x > 0.5f, "resumed track moved");

            uint killed = Tweens.KillTag(77u);
            Expect.Equal(1u, killed, "KillTag killed remaining tagged track");
            Expect.False(t2.IsAlive, "killed track is dead");
        }

        [Test]
        public void BatchedCallbacksFireOnceAndChainWithoutGapSteps()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = new Vec3(0, 0, 0), rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };

            var st = new CallbackState();
            var t = Tween.Move(e, new Vec3(4, 0, 0), 3f * stepSec)
                .Delay(3f * stepSec)
                .Loops(2, Loop.Yoyo)
                .Ease(Ease.Linear)
                .OnStart(st, static s => s.Starts++)
                .OnLoop(st, static (s, loop) => { s.Loops++; s.LastLoop = loop; })
                .OnComplete(st, static s => s.Completes++);

            TestRun.Simulation.Run(12);
            Expect.Equal(1, st.Starts, "OnStart fired once after delay");
            Expect.Equal(1, st.Loops, "OnLoop fired once between loops");
            Expect.Equal(1, st.Completes, "OnComplete fired once");

            // Negative rate plays backward from end to start and fires OnRewind
            var rw = new CallbackState();
            Tween.Move(e, new Vec3(8, 0, 0), 3f * stepSec)
                .TimeScale(-1.0)
                .Ease(Ease.Linear)
                .OnRewind(rw, static s => s.Rewinds++);
            TestRun.Simulation.Run(6);
            Expect.Equal(1, rw.Rewinds, "OnRewind fired once when backward play reached start");

            // Misused fluent call after drain emits a Warning instead of silently mutating another record
            int warnCount = 0;
            void OnLog(int sev, string sub, string msg) { if (sev == 2 && sub == "tween") warnCount++; }
            Log.Emitted += OnLog;
            try
            {
                var drained = Tween.Move(e, new Vec3(2, 0, 0), 3f * stepSec);
                Tweens.Flush();
                drained.Ease(Ease.InQuad);
                Expect.Equal(1, warnCount, "post-drain fluent modifier emitted Warning");
            }
            finally
            {
                Log.Emitted -= OnLog;
            }
            Tweens.Kill(e);

            // 100-tween chain started from completion callbacks: 100 x 1-step durations finish in 100 steps with 0 gap steps
            var chain = new CallbackState { ChainRemaining = 99, ChainEntity = e, TargetX = 1f, StepSec = stepSec };
            static void NextStep(CallbackState s)
            {
                s.Completes++;
                if (s.ChainRemaining <= 0) return;
                s.ChainRemaining--;
                s.TargetX += 1f;
                Tween.Move(s.ChainEntity, new Vec3(s.TargetX, 0, 0), s.StepSec)
                    .Ease(Ease.Linear)
                    .OnComplete(s, static c => NextStep(c));
            }
            Tween.Move(e, new Vec3(1f, 0, 0), stepSec)
                .Ease(Ease.Linear)
                .OnComplete(chain, static c => NextStep(c));
            TestRun.Simulation.Run(100);
            Expect.Equal(100, chain.Completes, "100-tween callback chain completed in 100 steps with 0 gap steps");
            Expect.True(MathF.Abs(w.Get<Transform>(e).position.x - 100f) < 1e-3f);
        }

        [Test]
        public void AwaitReturnsCompletedKilledAndDeadTargetWithoutHanging()
        {
            var w = TestRun.World;
            var e1 = w.Create<Transform>();
            var e2 = w.Create<Transform>();
            var e3 = w.Create<Transform>();
            w.Get<Transform>(e1) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };
            w.Get<Transform>(e2) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };
            w.Get<Transform>(e3) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };

            TweenEnd end1 = (TweenEnd)255, end2 = (TweenEnd)255, end3 = (TweenEnd)255;
            bool done1 = false, done2 = false, done3 = false;

            var t1 = Tween.Move(e1, new Vec3(5, 0, 0), 0.1f);
            var t2 = Tween.Move(e2, new Vec3(5, 0, 0), 1.0f);
            var t3 = Tween.Move(e3, new Vec3(5, 0, 0), 1.0f);

            async Task Wait1() { end1 = await t1; done1 = true; }
            async Task Wait2() { end2 = await t2; done2 = true; }
            async Task Wait3() { end3 = await t3; done3 = true; }

            var task1 = Wait1();
            var task2 = Wait2();
            var task3 = Wait3();

            TestRun.Simulation.Run(1);
            t2.Kill();
            w.Destroy(e3);
            TestRun.Simulation.Run(6);

            Expect.True(done1 && task1.IsCompleted, "completed await resumed");
            Expect.Equal(TweenEnd.Completed, end1);
            Expect.True(done2 && task2.IsCompleted, "killed await resumed");
            Expect.Equal(TweenEnd.Killed, end2);
            Expect.True(done3 && task3.IsCompleted, "destroyed target await resumed");
            Expect.Equal(TweenEnd.Killed, end3);
        }

        [Test]
        public void AwaitAfterCompletionAndZeroDurationReturnsCompleted()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e1 = w.Create<Transform>();
            var e2 = w.Create<Transform>();
            w.Get<Transform>(e1) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            w.Get<Transform>(e2) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            var t1 = Tween.Move(e1, new Vec3(3, 0, 0), stepSec);
            TestRun.Simulation.Run(3);
            TweenEnd end1 = (TweenEnd)255;
            async Task Wait1() { end1 = await t1; }
            var task1 = Wait1();
            Expect.True(task1.IsCompleted, "awaiting already-completed tween completes synchronously");
            Expect.Equal(TweenEnd.Completed, end1, "awaiting already-completed tween returns Completed");

            var t2 = Tween.Move(e2, new Vec3(4, 0, 0), 0f);
            Tweens.Flush();
            TweenEnd end2 = (TweenEnd)255;
            async Task Wait2() { end2 = await t2; }
            var task2 = Wait2();
            Expect.True(task2.IsCompleted, "awaiting zero-duration tween after Flush completes synchronously");
            Expect.Equal(TweenEnd.Completed, end2, "awaiting zero-duration tween after Flush returns Completed");
        }

        [Test]
        public void SecondAwaitOnSameHandleResumesBothTasks()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            var t = Tween.Move(e, new Vec3(5, 0, 0), 3f * stepSec);
            TweenEnd a = (TweenEnd)255, b = (TweenEnd)255;
            bool doneA = false, doneB = false;
            async Task WaitA() { a = await t; doneA = true; }
            async Task WaitB() { b = await t; doneB = true; }
            var ta = WaitA();
            var tb = WaitB();
            TestRun.Simulation.Run(5);
            Expect.True(doneA && ta.IsCompleted, "first awaiter resumed");
            Expect.True(doneB && tb.IsCompleted, "second awaiter resumed");
            Expect.Equal(TweenEnd.Completed, a);
            Expect.Equal(TweenEnd.Completed, b);
        }

        private sealed class AwaitTweenBehaviour : IBehaviour
        {
            public World World;
            public Entity HostEntity { get; private set; }
            public int Resumed;
            public bool ThrowOnResume;
            public void Declare(SystemBuilder b) { }
            public void OnUpdate(ref SystemContext ctx) { }
            public void Attach(World world, Entity host) { World = world; HostEntity = host; }
            public async Task Watch(FrameAwaitables _, Tween t)
            {
                await t;
                Resumed++;
                if (ThrowOnResume) throw new InvalidOperationException("tween await boom");
            }
        }

        [Test]
        public void BehaviourAwaitDropsOnDetachAndStopsBehaviourOnThrow()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e1 = w.Create<Transform>();
            var e2 = w.Create<Transform>();
            w.Get<Transform>(e1) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            w.Get<Transform>(e2) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            var b1 = Behaviours.Attach(w, e1, new AwaitTweenBehaviour());
            var t1 = Tween.Move(e1, new Vec3(5, 0, 0), 3f * stepSec);
            Behaviours.RunAsync(b1, f => b1.Watch(f, t1));
            Behaviours.Detach(b1);
            TestRun.Simulation.Run(5);
            Expect.Equal(0, b1.Resumed, "detached behaviour does not resume after tween completion");

            var b2 = Behaviours.Attach(w, e2, new AwaitTweenBehaviour { ThrowOnResume = true });
            var t2 = Tween.Move(e2, new Vec3(5, 0, 0), 2f * stepSec);
            LogExpect.Message(Severity.Error, new Regex("threw and is stopped"));
            try
            {
                Behaviours.RunAsync(b2, f => b2.Watch(f, t2));
                TestRun.Simulation.Run(5);
                Expect.False(Behaviours.Ready(b2), "behaviour is stopped after throwing continuation");
            }
            finally
            {
                Behaviours.Detach(b2);
            }
        }

        [Test]
        public void AwaitWithCancellationTokenThrowsOperationCanceledExceptionMidTween()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            using var cts = new CancellationTokenSource();
            var t = Tween.Move(e, new Vec3(10, 0, 0), 10f * stepSec);
            OperationCanceledException? caught = null;
            async Task WaitCanceled()
            {
                try { await t.WithCancellation(cts.Token); }
                catch (OperationCanceledException ex) { caught = ex; }
            }
            var task = WaitCanceled();
            TestRun.Simulation.Run(2);
            Expect.False(task.IsCompleted, "await is still pending before cancellation");
            cts.Cancel();
            Expect.True(task.IsCompleted, "cancellation resumed the awaiter");
            Expect.NotNull(caught, "OperationCanceledException was thrown");
            Expect.Equal(cts.Token, caught!.CancellationToken, "exception carries the exact cancellation token");
            t.Kill();
        }

        [Test]
        public void RefusedAndDeadTargetStartsResumeKilledWithoutHanging()
        {
            var w = TestRun.World;
            var noTransform = w.Create<TweenHealth>();
            var doomed = w.Create<Transform>();
            w.Get<Transform>(doomed) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            TweenEnd e1 = (TweenEnd)255, e2 = (TweenEnd)255;
            bool d1 = false, d2 = false;
            LogExpect.Message(Severity.Error, "the entity has no Transform");
            LogExpect.Message(Severity.Error, "the entity is not alive");
            var t1 = Tween.Move(noTransform, new Vec3(1, 0, 0), 0.2f);
            var t2 = Tween.Move(doomed, new Vec3(1, 0, 0), 0.2f);
            w.Destroy(doomed);

            async Task W1() { e1 = await t1; d1 = true; }
            async Task W2() { e2 = await t2; d2 = true; }
            var k1 = W1();
            var k2 = W2();

            TestRun.Simulation.Run(3);
            Expect.True(d1 && k1.IsCompleted, "refused start (no Transform) resumed without hanging");
            Expect.Equal(TweenEnd.Killed, e1);
            Expect.True(d2 && k2.IsCompleted, "dead-target start before drain resumed without hanging");
            Expect.Equal(TweenEnd.Killed, e2);
        }

        [Test]
        public void ChunkSystemQueueFormIsRefusedWithErrorAndCommandFormMovesEntities()
        {
            var w = TestRun.World;
            TweenChunkBadQueueStarter.RefusedCount = 0;
            var bad = w.Create<Transform, TweenChunkBadTarget>();
            w.Get<Transform>(bad) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            LogExpect.Message(Severity.Error, new Regex("cannot be called from an IChunkSystem"));

            var good = w.Create<Transform, TweenChunkTarget>();
            w.Get<Transform>(good) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            w.Get<TweenChunkTarget>(good) = new TweenChunkTarget { index = 4, started = 0 };

            TestRun.Simulation.Run(16);
            Expect.Equal(1, TweenChunkBadQueueStarter.RefusedCount, "worker queue start returned invalid handle");
            Expect.Near(5.0, w.Read<Transform>(good).position.x, 1e-4, "command-scope start moved entity to target");
            Expect.Near(2.0, w.Read<Transform>(good).position.y, 1e-4, "command-scope start moved entity y to target");
        }

        [Test]
        public void HandleFromWorldAIsRefusedOnWorldB()
        {
            var wA = World.CreateWorld();
            var sA = Simulation.Create(wA, 30);
            var wB = World.CreateWorld();
            var sB = Simulation.Create(wB, 30);
            try
            {
                var eA = wA.Create<Transform>();
                var eB = wB.Create<Transform>();
                wA.Get<Transform>(eA) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
                wB.Get<Transform>(eB) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

                var tA = Tweens.Move(wA, eA, new Vec3(10, 0, 0), 1f);
                var tB = Tweens.Move(wB, eB, new Vec3(10, 0, 0), 1f);
                LogExpect.Message(Severity.Error, new Regex("belongs to another world"));
                Expect.False(tA.Kill(wB), "queued handle from world A is refused on world B");
                Expect.True(tB.IsAliveIn(wB), "world B tween was not killed by world A handle");

                // Also verify after both queues drain (native handle world_slot/world_epoch check).
                Tweens.Flush(wA);
                Tweens.Flush(wB);
                LogExpect.Message(Severity.Error, new Regex("belongs to another world"));
                Expect.False(tA.Pause(wB), "drained handle from world A is refused on world B");
                LogExpect.Message(Severity.Error, new Regex("belongs to another world"));
                Expect.False(tA.IsAliveIn(wB), "IsAliveIn on foreign world returns false with Error");
                Expect.True(tA.IsAliveIn(wA) && tB.IsAliveIn(wB), "both worlds kept their own tweens intact");
            }
            finally
            {
                sB.Destroy();
                wB.DestroyWorld();
                sA.Destroy();
                wA.DestroyWorld();
            }
        }

        [Test]
        public void DelayCallbacksWaitLoopsWaitTimeQueriesWorldTimeScaleOwnerAndCapacities()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;

            // 1. Standalone Tweens.Delay (stored in TweenDelays on the singleton TweenSettings entity; extra delays create 0 entities)
            var cb = new CallbackState();
            var d = Tweens.Delay(3f * stepSec, cb, static s => s.Delays++);
            TweenEnd delayEnd = (TweenEnd)255;
            async Task WaitDelay() { delayEnd = await d; }
            var delayTask = WaitDelay();
            Tweens.Flush();
            long entitiesAfterFirst = w.EntityCount;
            var d2 = Tweens.Delay(3f * stepSec, cb, static s => s.Delays++);
            Tweens.Flush();
            Expect.Equal(entitiesAfterFirst, w.EntityCount, "additional Tweens.Delay creates 0 ECS entities");
            TestRun.Simulation.Run(2);
            Expect.Equal(0, cb.Delays);
            TestRun.Simulation.Run(2);
            Expect.Equal(2, cb.Delays, "both Tweens.Delay instances fired after 3 steps");
            Expect.True(delayTask.IsCompleted && delayEnd == TweenEnd.Completed);
            Expect.False(d2.IsAlive);

            // 2. OnUpdate, OnPause, OnResume + IsPlaying, Progress, LoopsDone
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            var t = Tween.Move(e, new Vec3(10, 0, 0), 4f * stepSec)
                .Ease(Ease.Linear)
                .Loops(3, Loop.Restart)
                .OnUpdate(cb, static s => s.Updates++)
                .OnPause(cb, static s => s.Pauses++)
                .OnResume(cb, static s => s.Resumes++);
            TestRun.Simulation.Run(2);
            Expect.True(t.IsPlaying, "IsPlaying true while running");
            Expect.Greater(t.Progress, 0f);
            Expect.Less(t.Progress, 1f);
            Expect.Equal(0, t.LoopsDone);
            int updatesBeforePause = cb.Updates;
            Expect.Greater(updatesBeforePause, 0);

            t.Pause();
            Expect.False(t.IsPlaying, "IsPlaying false while paused");
            Expect.True(t.IsAlive, "IsAlive true while paused");
            TestRun.Simulation.Run(2);
            Expect.Equal(1, cb.Pauses, "OnPause fired");
            Expect.Equal(updatesBeforePause, cb.Updates, "OnUpdate did not fire while paused");

            t.Resume();
            Expect.True(t.IsPlaying, "IsPlaying true after resume");

            // 3. WaitLoops and WaitTime
            TweenEnd loopWaitEnd = (TweenEnd)255, timeWaitEnd = (TweenEnd)255;
            bool loopWaitDone = false, timeWaitDone = false;
            async Task DoWaitLoops() { loopWaitEnd = await t.WaitLoops(2); loopWaitDone = true; }
            async Task DoWaitTime() { timeWaitEnd = await t.WaitTime(6.0 * stepSec); timeWaitDone = true; }
            var wlTask = DoWaitLoops();
            var wtTask = DoWaitTime();
            TestRun.Simulation.Run(5);
            Expect.Equal(1, cb.Resumes, "OnResume fired");
            Expect.True(timeWaitDone && timeWaitEnd == TweenEnd.Completed, "WaitTime resumed at 6 steps");
            TestRun.Simulation.Run(4);
            Expect.True(loopWaitDone && loopWaitEnd == TweenEnd.Completed, "WaitLoops(2) resumed after 2 loops");
            Expect.GreaterOrEqual(t.LoopsDone, 2);
            TestRun.Simulation.Run(6);
            Expect.Near(1.0, t.Progress, 1e-4, "completed tween reports Progress == 1");
            Expect.Equal(3, t.LoopsDone, "completed 3-loop tween reports LoopsDone == 3");

            // 4. World-wide TimeScale
            var e2 = w.Create<Transform>();
            w.Get<Transform>(e2) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            try
            {
                Expect.True(Tweens.SetTimeScale(2.0));
                Expect.Near(2.0, Tweens.TimeScale, 1e-6);
                var fast = Tween.Move(e2, new Vec3(8, 0, 0), 8f * stepSec).Ease(Ease.Linear);
                TestRun.Simulation.Run(4);
                Expect.Near(8.0, w.Read<Transform>(e2).position.x, 1e-4, "world TimeScale 2x finished 8-step tween in 4 steps");
                Expect.False(fast.IsAlive);
            }
            finally
            {
                Tweens.SetTimeScale(1.0);
            }

            // 5. Owner(IBehaviour) kills owned tweens on Detach
            var e3 = w.Create<Transform>();
            w.Get<Transform>(e3) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            var owner = Behaviours.Attach(w, e3, new AwaitTweenBehaviour());
            var owned = Tween.Move(e3, new Vec3(20, 0, 0), 20f * stepSec).Owner(owner);
            TestRun.Simulation.Run(2);
            Expect.True(owned.IsPlaying);
            Behaviours.Detach(owner);
            Expect.False(owned.IsAlive, "owned tween killed when owner behaviour detaches");

            // 6. QueueCapacity and CallbackCapacity
            uint qcap = Tweens.SetQueueCapacity(4096);
            Expect.Equal(4096u, qcap);
            Expect.Equal(4096u, Tweens.QueueCapacity);
            int ccap = Tweens.SetCallbackCapacity(512);
            Expect.GreaterOrEqual(ccap, 512);
            Expect.Equal(ccap, Tweens.CallbackCapacity);
        }

        [Test]
        public void DelayAndWorldTimeScaleSurviveSnapshotRestore()
        {
            string snapPath = System.IO.Path.Combine(System.IO.Path.GetTempPath(), $"jage-tween-snap-{System.Environment.ProcessId}.bin");
            var wA = World.CreateWorld();
            var sA = Simulation.Create(wA, 30);
            var wB = World.CreateWorld();
            var sB = Simulation.Create(wB, 30);
            try
            {
                float stepSec = 1.0f / 30.0f;
                Expect.True(Tweens.SetTimeScale(wA, 0.5));
                var d = Tweens.Delay(wA, 4f * stepSec);  // 4 base steps -> 8 steps at 0.5x
                sA.Run(2);
                Expect.True(d.IsAliveIn(wA));
                Expect.True(wA.WriteSnapshot(snapPath));
                Expect.True(wB.ReadSnapshot(snapPath));
                Expect.Near(0.5, Tweens.GetTimeScale(wB), 1e-6, "world time scale survived snapshot restore");
                var eB = wB.Create<Transform>();
                wB.Get<Transform>(eB) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
                var mv = Tweens.Move(wB, eB, new Vec3(8, 0, 0), 4f * stepSec).Ease(wB, Ease.Linear);
                sB.Run(4);
                Expect.True(mv.IsAliveIn(wB), "move at 0.5x world time scale is halfway after 4 steps");
                Expect.Near(4.0, wB.Read<Transform>(eB).position.x, 1e-4);
                sB.Run(4);
                Expect.False(mv.IsAliveIn(wB));
                Expect.Near(8.0, wB.Read<Transform>(eB).position.x, 1e-4);
            }
            finally
            {
                sB.Destroy();
                wB.DestroyWorld();
                sA.Destroy();
                wA.DestroyWorld();
                try { if (System.IO.File.Exists(snapPath)) System.IO.File.Delete(snapPath); } catch { }
            }
        }

        [Test]
        public void FieldSizeMismatchIsRefusedWithError()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            var badRef = new FieldRef<byte>(Transform.positionField.Type, Transform.positionField.Offset, Jage.Native.Kind.Vec4, 4);
            LogExpect.Message(Severity.Error, new Regex("does not match field kind"));
            var t = Tween.Field(e, badRef, (byte)7, 0.2f);
            Expect.False(t.IsValid, "mismatched FieldRef<byte> with Kind.Vec4 is refused");
        }

        [Test]
        public void ThrowingOnCompleteIsReportedOnceAndLaterCallbacksStillFire()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            var e1 = w.Create<Transform>();
            var e2 = w.Create<Transform>();
            w.Get<Transform>(e1) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            w.Get<Transform>(e2) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            var st = new CallbackState();
            LogExpect.Message(Severity.Error, new Regex("an OnComplete callback threw"));
            Tween.Move(e1, new Vec3(1, 0, 0), stepSec).OnComplete(st, static _ => throw new InvalidOperationException("cb boom"));
            Tween.Move(e2, new Vec3(2, 0, 0), stepSec).OnComplete(st, static s => s.Completes++);
            TestRun.Simulation.Run(3);
            Expect.Equal(1, st.Completes, "later callback in same batch still fired");
        }

        [Test]
        public void TenThousandStartsUpdatesCompletionsAndKillsAllocateZeroManagedBytes()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            const int count = 200;
            var entities = new Entity[count];
            for (int i = 0; i < count; ++i)
            {
                entities[i] = w.Create<Transform, TweenHealth>();
                w.Get<Transform>(entities[i]) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = new Vec3(1, 1, 1) };
                w.Get<TweenHealth>(entities[i]) = new TweenHealth { hp = 100f };
            }
            var cb = new CallbackState();
            var handles = new Tween[count];

            void RunWave(int waves)
            {
                for (int wave = 0; wave < waves; ++wave)
                {
                    for (int i = 0; i < count; ++i)
                    {
                        if ((i & 1) == 0)
                        {
                            handles[i] = Tween.Move(entities[i], new Vec3(wave + 1, 0, 0), 3f * stepSec)
                                .Ease(Ease.OutQuad)
                                .OnComplete(cb, static s => s.Completes++)
                                .OnKill(cb, static s => s.Kills++);
                        }
                        else
                        {
                            handles[i] = Tween.Field(entities[i], TweenHealth.hpField, (float)(wave & 7), 3f * stepSec)
                                .Ease(Ease.Linear)
                                .OnComplete(cb, static s => s.Completes++)
                                .OnKill(cb, static s => s.Kills++);
                        }
                    }
                    TestRun.Simulation.Run(1);
                    for (int i = 0; i < count; i += 4) handles[i].Kill();
                    TestRun.Simulation.Run(3);
                }
            }

            // Warm-up (JIT + native pools + callback pool)
            RunWave(5);
            cb.Completes = 0;
            cb.Kills = 0;

            // 50 waves x 200 entities = 10,000 starts, updates, 7,500 completions and 2,500 kills -> 0 managed bytes
            Action run50 = () => RunWave(50);
            Expect.AllocationFree(run50);
            cb.Completes = 0;
            cb.Kills = 0;
            var before = ThreadAllocations.StartEmpty();
            RunWave(50);
            long bytes = before.Bytes;
            Expect.Equal(0L, bytes, "10,000 tween starts/updates/completions/kills allocated 0 managed bytes");
            Expect.Equal(7500, cb.Completes, "all 7,500 completions fired");
            Expect.Equal(2500, cb.Kills, "all 2,500 kills fired");
        }
    }

    // Run by checks.cmake with --workers 1 and --workers 8 to prove IChunkSystem tween starts hash identically.
    public sealed class TweensDeterminism
    {
        [Test]
        public void ChunkSystemStartsGiveIdenticalWorldHash()
        {
            var w = TestRun.World;
            const int n = 400;
            for (int i = 0; i < n; ++i)
            {
                var e = w.Create<Transform, TweenChunkTarget>();
                w.Get<Transform>(e) = new Transform { position = new Vec3(i * 0.25f, 0f, 0f), rotation = Quat.Identity, scale = Vec3.One };
                w.Get<TweenChunkTarget>(e) = new TweenChunkTarget { index = i, started = 0 };
            }
            TestRun.Simulation.Run(10);
            TestRun.WriteLine($"tween-chunk-hash {w.Hash:x16}");
        }
    }

    // By-hand measurement fixture (run with --filter TweenCost), matching AwaitCost.
    public sealed class TweenCost
    {
        private sealed class Counter { public int Hits; }

        [Test]
        public void PerStartCallbackAwaitAndIdle()
        {
            var w = TestRun.World;
            float stepSec = 1.0f / TestRun.Simulation.State.base_hz;
            const int n = 1000;
            var entities = new Entity[n];
            for (int i = 0; i < n; ++i)
            {
                entities[i] = w.Create<Transform>();
                w.Get<Transform>(entities[i]) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };
            }

            // Warm-up: add tracks so they sit inside the keep window and warm JIT + pools
            for (int i = 0; i < n; ++i)
                Tween.Move(entities[i], new Vec3(1, 0, 0), stepSec).Ease(Ease.OutQuad);
            TestRun.Simulation.Run(2);

            // 1. Start (queue-write), Drain and Start + Drain
            const int rounds = 10;
            double startBest = double.MaxValue, drainBest = double.MaxValue, startDrainBest = double.MaxValue;
            for (int r = 0; r < rounds; ++r)
            {
                long t0 = Stopwatch.GetTimestamp();
                for (int i = 0; i < n; ++i)
                    Tween.Move(entities[i], new Vec3(r + 1, 0, 0), 2f * stepSec).Ease(Ease.OutQuad);
                long t1 = Stopwatch.GetTimestamp();
                Tweens.Flush();
                long t2 = Stopwatch.GetTimestamp();
                double sNs = (t1 - t0) * 1e9 / Stopwatch.Frequency / n;
                double dNs = (t2 - t1) * 1e9 / Stopwatch.Frequency / n;
                double sdNs = (t2 - t0) * 1e9 / Stopwatch.Frequency / n;
                if (sNs < startBest) startBest = sNs;
                if (dNs < drainBest) drainBest = dNs;
                if (sdNs < startDrainBest) startDrainBest = sdNs;
            }
            TestRun.Simulation.Run(3);

            // 2. Callback delivery per tween: (step with N watched completing - same step with N unwatched completing) / N
            var counter = new Counter();
            double unwatchedBest = double.MaxValue, cbStepBest = double.MaxValue;
            var cbDeltas = new double[rounds];
            for (int r = 0; r < rounds; ++r)
            {
                for (int i = 0; i < n; ++i)
                    Tween.Move(entities[i], new Vec3(r + 2, 0, 0), stepSec);
                Tweens.Flush();
                long u0 = Stopwatch.GetTimestamp();
                TestRun.Simulation.Run(1);
                long u1 = Stopwatch.GetTimestamp();
                double uNs = (u1 - u0) * 1e9 / Stopwatch.Frequency / n;
                if (uNs < unwatchedBest) unwatchedBest = uNs;

                for (int i = 0; i < n; ++i)
                    Tween.Move(entities[i], new Vec3(r + 20, 0, 0), stepSec).OnComplete(counter, static c => c.Hits++);
                Tweens.Flush();
                long t0 = Stopwatch.GetTimestamp();
                TestRun.Simulation.Run(1);
                long t1 = Stopwatch.GetTimestamp();
                double cbNs = (t1 - t0) * 1e9 / Stopwatch.Frequency / n;
                if (cbNs < cbStepBest) cbStepBest = cbNs;
                cbDeltas[r] = cbNs - uNs;
            }
            Expect.Equal(rounds * n, counter.Hits);
            Array.Sort(cbDeltas);
            double cbDeltaMedian = cbDeltas[rounds / 2];

            // 3. Await delivery per tween: (step with N awaited completing - same step with N unwatched completing) / N
            const int awaitRounds = 7;
            double awaitStepBest = double.MaxValue;
            var awaitDeltas = new double[awaitRounds];
            var tasks = new Task<TweenEnd>[n];
            static async Task<TweenEnd> WaitOne(Tween h) => await h;
            for (int r = 0; r < awaitRounds; ++r)
            {
                for (int i = 0; i < n; ++i)
                    Tween.Move(entities[i], new Vec3(r + 40, 0, 0), stepSec);
                Tweens.Flush();
                long u0 = Stopwatch.GetTimestamp();
                TestRun.Simulation.Run(1);
                long u1 = Stopwatch.GetTimestamp();
                double uNs = (u1 - u0) * 1e9 / Stopwatch.Frequency / n;

                for (int i = 0; i < n; ++i)
                {
                    var h = Tween.Move(entities[i], new Vec3(r + 60, 0, 0), stepSec);
                    tasks[i] = WaitOne(h);
                }
                Tweens.Flush();
                long t0 = Stopwatch.GetTimestamp();
                TestRun.Simulation.Run(1);
                long t1 = Stopwatch.GetTimestamp();
                double awNs = (t1 - t0) * 1e9 / Stopwatch.Frequency / n;
                if (awNs < awaitStepBest) awaitStepBest = awNs;
                awaitDeltas[r] = awNs - uNs;
                for (int i = 0; i < n; ++i) Expect.True(tasks[i].IsCompleted && tasks[i].Result == TweenEnd.Completed);
            }
            Array.Sort(awaitDeltas);
            double awaitDeltaMedian = awaitDeltas[awaitRounds / 2];

            // 4. Idle step cost (empty world)
            var iw = World.CreateWorld();
            var isim = Simulation.Create(iw, 30);
            try
            {
                isim.Run(50);
                double idleBest = double.MaxValue;
                for (int r = 0; r < 5; ++r)
                {
                    long t0 = Stopwatch.GetTimestamp();
                    isim.Run(1000);
                    long t1 = Stopwatch.GetTimestamp();
                    double ns = (t1 - t0) * 1e9 / Stopwatch.Frequency / 1000.0;
                    if (ns < idleBest) idleBest = ns;
                }
                TestRun.WriteLine($"tween-cost n={n} queue-write={startBest:F1} drain={drainBest:F1} start+drain={startDrainBest:F1} unwatched-step={unwatchedBest:F1} callback-step={cbStepBest:F1} callback-delta={cbDeltaMedian:F1} await-step={awaitStepBest:F1} await-delta={awaitDeltaMedian:F1} idle-sim={idleBest:F1}");
            }
            finally
            {
                isim.Destroy();
                iw.DestroyWorld();
            }
        }
    }
}
