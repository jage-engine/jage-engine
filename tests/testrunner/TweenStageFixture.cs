using System;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using Jage;
using Jage.Components;
#if JAGE_ENGINE_SERVICES
using Jage.Audio;
using Jage.Rendering;
#endif
using Jage.Testing;
using Jage.Tweens;

namespace RunnerFixture
{
    [Component]
    public partial struct TweenStageChunkBadTarget
    {
        public int tried;
    }

    public sealed class TweenStageChunkBadStarter : IChunkSystem
    {
        public static int RefusedCount;
        private sealed class DummyState { public float V; }
        private static readonly DummyState Shared = new();

        public void Declare(SystemBuilder b) => b.Name("tween-stage-chunk-bad-starter").Group(SystemGroup.Simulation).Write<TweenStageChunkBadTarget>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var bad = chunk.Get<TweenStageChunkBadTarget>();
            for (int i = 0; i < chunk.Count; ++i)
            {
                if (bad[i].tried != 0) continue;
                bad[i].tried = 1;
                var h = Tween.Value(Shared, static (s, v) => s.V = v, 0f, 1f, 0.1f);
                if (!h.IsValid) Interlocked.Increment(ref RefusedCount);
            }
        }
    }

    public class RunnerPassingTweenStage
    {
        private sealed class SetterState
        {
            public float LastValue;
            public int Calls;
            public int Completes;
            public int Loops;
        }

        private sealed class EmptyBehaviour : IBehaviour
        {
            public Entity HostEntity { get; private set; }
            public void Declare(SystemBuilder b) { }
            public void OnUpdate(ref SystemContext ctx) { }
            public void Attach(World world, Entity host) { HostEntity = host; }
        }

        private static async Task<TweenEnd> AwaitEnd(Tween t) => await t;

        [Test]
        public void StageTweensLeaveWorldHashUnchangedAndSupportScaledUnscaledFrameAndLate()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            w.Get<Transform>(e) = new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One };

            ulong hashBefore = w.Hash;

            var sFrame = new SetterState();
            var sLate = new SetterState();
            var sUnscaled = new SetterState();

            var tFrame = Tween.Value(sFrame, static (st, v) => { st.LastValue = v; st.Calls++; }, 0f, 10f, 0.2f)
                .Ease(Ease.Linear)
                .OnComplete(sFrame, static st => st.Completes++);
            var tLate = Tween.Value(sLate, static (st, v) => { st.LastValue = v; st.Calls++; }, 0f, 20f, 0.2f)
                .Late()
                .Ease(Ease.Linear)
                .OnComplete(sLate, static st => st.Completes++);
            var tUnscaled = Tween.Value(sUnscaled, static (st, v) => { st.LastValue = v; st.Calls++; }, 0f, 100f, 0.2f)
                .Unscaled()
                .Ease(Ease.Linear)
                .OnComplete(sUnscaled, static st => st.Completes++);

            Expect.True(tFrame.IsValid && tLate.IsValid && tUnscaled.IsValid);

            // Step Frame point with scaled=0 (sim paused), unscaled=0.1s: only unscaled advances
            Tweens.StepStage(TweenPoint.Frame, 0.0, 0.1);
            Expect.Equal(0, sFrame.Calls, "scaled Frame tween does not advance when scaled dt is 0");
            Expect.Equal(0, sLate.Calls, "Late tween does not advance on Frame point");
            Expect.True(MathF.Abs(sUnscaled.LastValue - 50f) < 1e-3f, "unscaled tween reached midpoint 50: {0}", sUnscaled.LastValue);

            // Step Frame and Late with 0.2s both
            Tweens.StepStage(TweenPoint.Frame, 0.2, 0.2);
            Tweens.StepStage(TweenPoint.Late, 0.2, 0.2);

            Expect.True(MathF.Abs(sFrame.LastValue - 10f) < 1e-3f, "Frame tween landed at 10");
            Expect.True(MathF.Abs(sLate.LastValue - 20f) < 1e-3f, "Late tween landed at 20");
            Expect.True(MathF.Abs(sUnscaled.LastValue - 100f) < 1e-3f, "Unscaled tween landed at 100");
            Expect.Equal(1, sFrame.Completes);
            Expect.Equal(1, sLate.Completes);
            Expect.Equal(1, sUnscaled.Completes);

            // World hash must be completely untouched by stage tweens
            Expect.Equal(hashBefore, w.Hash, "stage tweens never mutate the ECS world hash");
        }

        [Test]
        public void EntityFieldFrameWriteIsCountedAndKillTargetStopsStageRows()
        {
            var w = TestRun.World;
            var e = w.Create<TweenHealth>();
            w.Get<TweenHealth>(e) = new TweenHealth { hp = 0f, charges = 0, tint = Color.Black };

            ulong writesBefore = Tweens.FrameWrites;
            var t = Tween.Field(e, TweenHealth.hpField, 50f, 0.2f).Frame().Ease(Ease.Linear);
            Expect.True(t.IsValid);

            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.True(MathF.Abs(w.Get<TweenHealth>(e).hp - 25f) < 1e-3f, "frame field write reached 25: {0}", w.Get<TweenHealth>(e).hp);
            Expect.True(Tweens.FrameWrites > writesBefore, "frame write was counted");

            // Kill by entity kills the stage row too
            uint killed = Tweens.Kill(e);
            Expect.Equal(1u, killed, "Tweens.Kill(entity) killed the stage field row");
            Expect.False(t.IsAlive);
        }

#if JAGE_ENGINE_SERVICES
        [Test]
        public void RuntimeMaterialPropertyBlockAndAudioWritersDriveTargetsFromCSharp()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            var block = new PropertyBlock();
            block.SetFloat("_Tint", 0f);
            Renderers.SetPropertyBlock(w, e, block);

            var mat = new Material("Lit");
            mat.SetFloat("_Smoothness", 0.1f);
            mat.SetColor("_BaseColor", new Color(0f, 0f, 0f, 1f));

            var bus = new Bus { id = "tween_stage_sfx", volume = 1f };
            AudioEngine.Frame(0.016);
            string paramName = "tween_stage_tension";
            AudioParameters.Define(paramName, 0f, 1f, 0f);

            var tm = Tween.MaterialFloat(mat, "_Smoothness", 0.9f, 0.2f).Ease(Ease.Linear);
            var tmc = Tween.MaterialColor(mat, "_BaseColor", new Color(1f, 0.5f, 0.25f, 1f), 0.2f).Ease(Ease.Linear);
            var tp = Tween.PropertyBlockFloat(e, "_Tint", 1.0f, 0.2f).Ease(Ease.Linear);
            var tb = Tween.BusVolume(bus, 0.25f, 0.2f).Ease(Ease.Linear);
            var ta = Tween.AudioParameter(paramName, 0.8f, 0.2f).Ease(Ease.Linear);

            Expect.True(tm.IsValid && tmc.IsValid && tp.IsValid && tb.IsValid && ta.IsValid);

            Tweens.StepStage(TweenPoint.Frame, 0.2, 0.2);

            Expect.True(MathF.Abs(mat.GetFloat("_Smoothness") - 0.9f) < 1e-3f, "material float landed at 0.9");
            Color c = mat.GetColor("_BaseColor");
            Expect.True(MathF.Abs(c.r - 1f) < 1e-3f && MathF.Abs(c.g - 0.5f) < 1e-3f, "material color landed");
            var readBlock = Renderers.GetPropertyBlock(w, e);
            Expect.True(readBlock != null, "property block exists on entity");
            Expect.True(MathF.Abs(readBlock!.GetFloat("_Tint") - 1.0f) < 1e-3f, "property block float landed at 1.0");
            Expect.True(MathF.Abs(AudioParameters.Get(paramName) - 0.8f) < 1e-3f, "audio parameter landed at 0.8");
            mat.Destroy();
        }
#endif

        [Test]
        public void StageManagedSetterAllocatesZeroManagedBytesAfterWarmUp()
        {
            const int count = 200;
            var state = new SetterState();

            void RunWaves(int waves)
            {
                for (int wave = 0; wave < waves; ++wave)
                {
                    for (int i = 0; i < count; ++i)
                    {
                        Tween.Value(state, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, (float)(wave + 1), 0.1f)
                            .Ease(Ease.OutQuad)
                            .OnComplete(state, static s => s.Completes++);
                    }
                    Tweens.StepStage(TweenPoint.Frame, 0.05, 0.05);
                    Tweens.StepStage(TweenPoint.Frame, 0.05, 0.05);
                }
            }

            RunWaves(3);
            state.Calls = 0;
            state.Completes = 0;

            Action run = () => RunWaves(50);
            Expect.AllocationFree(run);
            state.Calls = 0;
            state.Completes = 0;
            var before = ThreadAllocations.StartEmpty();
            RunWaves(50);
            long bytes = before.Bytes;
            Expect.Equal(0L, bytes, "10,000 stage managed setter starts/updates/completions allocated 0 managed bytes");
            Expect.Equal(10000, state.Completes, "all 10,000 stage completions fired");
        }

        [Test]
        public void BehaviourHostFramePointDoesNotDoubleStepAndHonorsScalePauseAndUnscaled()
        {
            var w = TestRun.World;
            var sim = TestRun.Simulation;
            var host = w.Create<Transform>();
            var beh = Behaviours.Attach(w, host, new EmptyBehaviour());
            try
            {
                // 1. Scale 1.0: 0.1 s real time on a 0.2 s tween must reach ~0.5 (not 1.0 from double-stepping).
                var s1 = new SetterState();
                var t1 = Tween.Value(s1, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 1f, 0.2f).Ease(Ease.Linear);
                sim.Frame(100_000_000L);
                Expect.True(MathF.Abs(s1.LastValue - 0.5f) < 1e-2f, "0.1 s frame at scale 1 should reach ~0.5, got {0} (calls {1})", s1.LastValue, s1.Calls);
                t1.Kill();

                // 2. Time scale 0.5: scaled twin reaches ~0.25, unscaled twin reaches ~0.5.
                sim.SetScale(1, 2);
                var sScaled = new SetterState();
                var sUnscaled = new SetterState();
                var tScaled = Tween.Value(sScaled, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 1f, 0.2f).Ease(Ease.Linear);
                var tUnscaled = Tween.Value(sUnscaled, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 1f, 0.2f).Unscaled().Ease(Ease.Linear);
                sim.Frame(100_000_000L);
                Expect.True(MathF.Abs(sScaled.LastValue - 0.25f) < 1e-2f, "scaled twin at 0.5 scale should reach ~0.25, got {0}", sScaled.LastValue);
                Expect.True(MathF.Abs(sUnscaled.LastValue - 0.5f) < 1e-2f, "unscaled twin at 0.5 scale should reach ~0.5, got {0}", sUnscaled.LastValue);
                tScaled.Kill();
                tUnscaled.Kill();

                // 3. Paused: scaled twin stays unmoved while unscaled advances.
                sim.SetScale(1, 1);
                sim.Pause(true);
                var sPaused = new SetterState();
                var sUnscaledPaused = new SetterState();
                var tPaused = Tween.Value(sPaused, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 1f, 0.2f).Ease(Ease.Linear);
                var tUnscaledPaused = Tween.Value(sUnscaledPaused, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 1f, 0.2f).Unscaled().Ease(Ease.Linear);
                sim.Frame(100_000_000L);
                Expect.Equal(0, sPaused.Calls, "paused scaled tween must not move");
                Expect.True(MathF.Abs(sUnscaledPaused.LastValue - 0.5f) < 1e-2f, "unscaled twin while paused should reach ~0.5, got {0}", sUnscaledPaused.LastValue);
                tPaused.Kill();
                tUnscaledPaused.Kill();
                sim.Pause(false);
            }
            finally
            {
                sim.Pause(false);
                sim.SetScale(1, 1);
                Behaviours.Detach(beh);
            }
        }

        [Test]
        public void StageZeroDurationLoopControlAndRefusedStartEventsAreExact()
        {
            // (a) Zero-duration OnComplete fires once and leaves no active watcher.
            var sZero = new SetterState();
            Tween.Value(sZero, static (s, v) => { s.LastValue = v; s.Calls++; }, 0f, 10f, 0f)
                .OnComplete(sZero, static s => s.Completes++);
            Tweens.StepStage(TweenPoint.Frame, 0.016, 0.016);
            Expect.Equal(1, sZero.Completes, "zero-duration stage tween must fire OnComplete once");
            Expect.True(MathF.Abs(sZero.LastValue - 10f) < 1e-3f, "zero-duration stage tween must write end value 10, got {0}", sZero.LastValue);

            // (b) Looping stage tween OnLoop is not duplicated when Pause() runs on another stage tween.
            var sLoop = new SetterState();
            var sOther = new SetterState();
            var tLoop = Tween.Value(sLoop, static (s, v) => s.LastValue = v, 0f, 1f, 0.1f)
                .Loops(3, Loop.Restart)
                .Ease(Ease.Linear)
                .OnLoop(sLoop, static (s, _) => s.Loops++);
            var tOther = Tween.Value(sOther, static (s, v) => s.LastValue = v, 0f, 1f, 1.0f);
            Tweens.StepStage(TweenPoint.Frame, 0.12, 0.12);
            Expect.Equal(1, sLoop.Loops, "looping stage tween fired OnLoop once after first loop");
            tOther.Pause();
            Expect.Equal(1, sLoop.Loops, "Pause on another stage tween must not re-fire OnLoop");
            tLoop.Kill();
            tOther.Kill();

            // (c) Refused NaN start resumes await as Killed instead of hanging.
            var sNan = new SetterState();
            LogExpect.Message(Severity.Error, "stage float tween target or start is not finite");
            var tNan = Tween.Value(sNan, static (s, v) => s.LastValue = v, 0f, float.NaN, 0.1f);
            var task = AwaitEnd(tNan);
            Tweens.StepStage(TweenPoint.Frame, 0.05, 0.05);
            Expect.True(task.IsCompleted, "await on refused NaN stage tween must resume");
            Expect.Equal(TweenEnd.Killed, task.Result, "refused NaN stage tween must resume as Killed");
        }

#if JAGE_ENGINE_SERVICES
        [Test]
        public void AudioParameterOnCompleteAndAwaitMatchTargetHash()
        {
            AudioEngine.Frame(0.016);
            string paramName = "tween_stage_m3_param";
            AudioParameters.Define(paramName, 0f, 1f, 0f);
            var st = new SetterState();
            var t = Tween.AudioParameter(paramName, 1f, 0.1f)
                .Ease(Ease.Linear)
                .OnComplete(st, static s => s.Completes++);
            var task = AwaitEnd(t);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.Equal(1, st.Completes, "AudioParameter OnComplete must fire once");
            Expect.True(task.IsCompleted, "await AudioParameter must resume");
            Expect.Equal(TweenEnd.Completed, task.Result, "await AudioParameter must resume Completed");
        }

        [Test]
        public void FromLessPropertyBlockAndAudioBusReadLiveStartValues()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            var block = new PropertyBlock();
            block.SetFloat("_Tint", 1f);
            Renderers.SetPropertyBlock(w, e, block);

            Tween.PropertyBlockFloat(e, "_Tint", 0.5f, 0.2f).Ease(Ease.Linear);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            var readBlock = Renderers.GetPropertyBlock(w, e);
            Expect.True(readBlock != null, "property block exists");
            float tintMid = readBlock!.GetFloat("_Tint");
            Expect.True(MathF.Abs(tintMid - 0.75f) < 1e-3f, "from-less PropertyBlock _Tint 1->0.5 at midpoint must be 0.75, got {0}", tintMid);

            var bus = new Bus { id = "tween_stage_m4_bus", volume = 1f };
            AudioBuses.Define(bus);
            AudioEngine.Frame(0.016);
            Tween.BusVolume(bus, 0.25f, 0.2f).Ease(Ease.Linear);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            float busMid = AudioBuses.GetVolume(bus);
            Expect.True(MathF.Abs(busMid - 0.625f) < 1e-3f, "from-less BusVolume 1->0.25 at midpoint must be 0.625, got {0}", busMid);
        }
#endif

        [Test]
        public void GroupTimeScaleAppliesToStageRows()
        {
            try
            {
                Expect.True(Tweens.SetGroupTimeScale(3, 0.5));
                var st = new SetterState();
                var t = Tween.Value(st, static (s, v) => s.LastValue = v, 0f, 100f, 0.2f)
                    .Ease(Ease.Linear)
                    .Group(3);
                Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
                Expect.True(MathF.Abs(st.LastValue - 25f) < 1e-2f, "group 3 at 0.5 scale over 0.1 s of 0.2 s must reach 25, got {0}", st.LastValue);
                t.Kill();
            }
            finally
            {
                Tweens.SetGroupTimeScale(3, 1.0);
            }
        }

#if JAGE_ENGINE_SERVICES
        [Test]
        public void ExplicitFromOverloadsAndKillAudioParameterWork()
        {
            var w = TestRun.World;
            var e = w.Create<Transform>();
            var block = new PropertyBlock();
            block.SetFloat("_Tint", 0.0f);
            Renderers.SetPropertyBlock(w, e, block);

            Tween.PropertyBlockFloat(e, "_Tint", 0.2f, 0.8f, 0.2f).Ease(Ease.Linear);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            var readBlock = Renderers.GetPropertyBlock(w, e);
            Expect.True(readBlock != null && MathF.Abs(readBlock!.GetFloat("_Tint") - 0.5f) < 1e-3f,
                "explicit-from PropertyBlock 0.2->0.8 at midpoint must be 0.5");

            var mat = new Material("Lit");
            mat.SetFloat("_Smoothness", 0.0f);
            var tMat = Tween.MaterialFloat(mat, "_Smoothness", 0.2f, 0.6f, 0.2f).Ease(Ease.Linear);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.True(MathF.Abs(mat.GetFloat("_Smoothness") - 0.4f) < 1e-3f,
                "explicit-from Material 0.2->0.6 at midpoint must be 0.4");
            tMat.Kill();
            mat.Destroy();

            AudioEngine.Frame(0.016);
            string pA = "tween_stage_kill_a";
            string pB = "tween_stage_kill_b";
            AudioParameters.Define(pA, 0f, 1f, 0f);
            AudioParameters.Define(pB, 0f, 1f, 0f);
            var tA = Tween.AudioParameter(pA, 0.2f, 1.0f, 0.4f).Ease(Ease.Linear);
            var tB = Tween.AudioParameter(pB, 0.2f, 1.0f, 0.4f).Ease(Ease.Linear);
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.True(MathF.Abs(AudioParameters.Get(pA) - 0.4f) < 1e-3f, "explicit-from AudioParameter reached 0.4");
            uint killed = Tweens.KillAudioParameter(pA);
            Expect.Equal(1u, killed, "KillAudioParameter killed only pA");
            Expect.False(tA.IsAlive, "pA tween killed");
            Expect.True(tB.IsAlive, "pB tween still alive");
            tB.Kill();
        }
#endif

        [Test]
        public void FieldFramePromotionReturnsSameHandleAndSupportsControlAndCallbacks()
        {
            var w = TestRun.World;
            var e = w.Create<TweenHealth>();
            w.Get<TweenHealth>(e) = new TweenHealth { hp = 0f, charges = 0, tint = Color.Black };

            var st = new SetterState();
            var t = Tween.Field(e, TweenHealth.hpField, 100f, 0.4f)
                .OnComplete(st, static s => s.Completes++);
            var tFrame = t.Frame().Ease(Ease.Linear);
            Expect.True(t == tFrame, "Frame() must return the same handle");

            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.True(MathF.Abs(w.Get<TweenHealth>(e).hp - 25f) < 1e-3f, "promoted field reached 25");
            Expect.True(t.Pause(), "Pause on original handle works after Frame()");
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.True(MathF.Abs(w.Get<TweenHealth>(e).hp - 25f) < 1e-3f, "paused promoted field stayed at 25");
            Expect.True(t.Resume(), "Resume on original handle works after Frame()");
            Tweens.StepStage(TweenPoint.Frame, 0.3, 0.3);
            Expect.True(MathF.Abs(w.Get<TweenHealth>(e).hp - 100f) < 1e-3f, "resumed promoted field landed at 100");
            Expect.Equal(1, st.Completes, "OnComplete registered before Frame() fired once on stage completion");
        }

        [Test]
        public void StageStartInsideChunkSystemAndCrossWorldHandleAreRefused()
        {
            var w = TestRun.World;
            TweenStageChunkBadStarter.RefusedCount = 0;
            LogExpect.Message(Severity.Error, new Regex("cannot be called from an IChunkSystem"));
            var bad = w.Create<TweenStageChunkBadTarget>();
            w.Get<TweenStageChunkBadTarget>(bad) = new TweenStageChunkBadTarget { tried = 0 };
            TestRun.Simulation.Run(1);
            Expect.Equal(1, TweenStageChunkBadStarter.RefusedCount, "stage start inside IChunkSystem must be refused and return invalid handle");

            var other = World.CreateWorld();
            try
            {
                LogExpect.Message(Severity.Error, new Regex("belongs to another world"));
                LogExpect.Message(Severity.Error, new Regex("belongs to another world"));
                var s = new SetterState();
                var h = Tweens.Value(w, s, static (st, v) => st.LastValue = v, 0f, 1f, 1.0f);
                Tweens.Flush(w);
                Expect.True(h.IsAliveIn(w));
                Expect.False(h.IsAliveIn(other), "stage handle from world A must not be alive in world B");
                Expect.False(h.Kill(other), "Kill on stage handle from wrong world must be refused");
                Expect.True(h.IsAliveIn(w), "stage handle must stay alive in its owning world");
                h.Kill(w);
            }
            finally
            {
                other.DestroyWorld();
            }
        }

        private sealed class ReentrantState
        {
            public World World;
            public int Calls;
            public uint ReentrantStepped;
            public int OtherCalls;
        }

        [Test]
        public void ReentrantStepStageInsideManagedSetterIsRefusedSafely()
        {
            var st = new ReentrantState { World = TestRun.World };
            var t1 = Tween.Value(st, static (s, v) =>
            {
                s.Calls++;
                if (s.Calls == 1)
                    s.ReentrantStepped = Tweens.StepStage(s.World, TweenPoint.Frame, 0.05, 0.05);
            }, 0f, 1f, 0.2f).Ease(Ease.Linear);
            var t2 = Tween.Value(st, static (s, v) => s.OtherCalls++, 0f, 1f, 0.2f).Ease(Ease.Linear);

            LogExpect.Message(Severity.Error, "re-entrant stage tween step refused");
            Tweens.StepStage(TweenPoint.Frame, 0.1, 0.1);
            Expect.Equal(1, st.Calls, "first setter ran once");
            Expect.Equal(0u, st.ReentrantStepped, "re-entrant StepStage must be refused and return 0");
            Expect.Equal(1, st.OtherCalls, "second setter still ran cleanly after re-entrant call was refused");
            t1.Kill();
            t2.Kill();
        }
    }
}
