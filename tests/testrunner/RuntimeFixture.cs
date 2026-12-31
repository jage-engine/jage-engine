// What converted code stands on in Jage.Runtime (manual chapter 22, "Shared data, lists and jobs"), run by the test runner's acceptance.
using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Threading;
using System.Text.RegularExpressions;
using Jage;
using Jage.Collections;
using Jage.Testing;

namespace RunnerFixture
{
    public sealed class RfGrid : DataAsset
    {
        public int[] Cells = Array.Empty<int>();
        public string Title = "";
    }

    [Component("RfGridUser")] public partial struct RfGridUser { public DataRef<RfGrid> Grid; public int Tag; }

    [SchemaStruct("RfCost")] public partial struct RfCost { public int Gold; public FixedList<int, FixedStorage60> Tons; }

    [SchemaStruct("RfHome")] public partial struct RfHome { public int Id; public FixedList<int, FixedStorage60> Ports; }

    [Component("RfHomes")] public partial struct RfHomes { public Buffer<RfHome> Items; }

    [Component("RfTuning")]
    public partial struct RfTuning
    {
        public FixedList<float, FixedStorage60> Ratios;
        public FixedList<RfCost, FixedStorage508> Costs;
    }

    internal static class RfGate
    {
        internal static ManualResetEventSlim Entered = new(false), Open = new(false);

        internal static void Reset()
        {
            Entered = new(false);
            Open = new(false);
        }
    }

    // writes after the gate opens, from Temp memory it took before
    internal struct RfGateJob : IJob
    {
        public NativeList<int> Out;
        public NativeArray<int> Seen;
        public int Value;

        public void Execute()
        {
            var temp = new NativeArray<int>(4, Allocator.Temp);
            temp[0] = 7;
            RfGate.Entered.Set();
            RfGate.Open.Wait(10000);
            Seen[0] = temp[0];
            Out.Add(Value);
        }
    }

    internal struct RfFillJob : IJobParallelFor
    {
        public NativeArray<int> Values;
        public void Execute(int i) => Values[i] = i;
    }

    internal struct RfTempAcrossResetJob : IJobParallelFor
    {
        public static readonly CountdownEvent Allocated = new(2);
        public static readonly ManualResetEventSlim Reset = new(false);
        public NativeArray<int> Results;
        public void Execute(int i)
        {
            var temp = new NativeArray<int>(1, Allocator.Temp);
            Allocated.Signal();
            Reset.Wait(TimeSpan.FromSeconds(10));
            try { temp[0] = i; Results[i] = 1; }
            catch (ObjectDisposedException) { Results[i] = 2; }
        }
    }

    internal struct RfFailJob : IJob
    {
        public void Execute() => throw new InvalidOperationException("failed on purpose");
    }

    // a parallel job whose element 3 throws (the coast game's A* indexed past its estimate table)
    public struct RfThrowingJob : IJobParallelFor
    {
        public NativeArray<int> Out;
        public void Execute(int index)
        {
            if (index == 3) throw new IndexOutOfRangeException("element 3");
            Out[index] = index;
        }
    }

    // Temp memory ends with its test, also a plain one that runs no frame; the names keep the order
    public class RunnerPassingTempMemory
    {
        private static NativeArray<byte> _kept;

        [Test]
        public void AFillsManyBlocks()
        {
            for (int i = 0; i < 64; ++i) _kept = new NativeArray<byte>(1 << 20, Allocator.Temp);
            Expect.GreaterOrEqual(TempArena.HeldBytes, 64L << 20);
        }

        [Test]
        public void BStartsWithoutThem()
        {
            Expect.LessOrEqual(TempArena.HeldBytes, 1L << 20, "the Temp memory of the test before is still held");
            Expect.Throws<ObjectDisposedException>(() => _ = _kept[0]);
        }
    }

    // The frame arena follows what its frames need (manual 22, "Temp memory"), counted in resets
    public class RunnerPassingTempArena
    {
        [Test]
        public unsafe void ABurstGoesBackAndASteadyFrameKeepsItsBlocks()
        {
            const long MiB = 1L << 20;
            TempArena.Reset();
            for (int i = 0; i < 600; ++i) TempArena.Alloc(MiB, 16);
            TempArena.Alloc(100 * MiB, 16);
            Expect.GreaterOrEqual(TempArena.HeldBytes, 700 * MiB);
            void* small = null, large = null;
            int moved = 0, settled = 0;
            for (int frame = 1; frame <= 300; ++frame)
            {
                TempArena.Reset();
                void* a = TempArena.Alloc(1000, 16), b = TempArena.Alloc(3 * MiB, 16);
                if (frame > 60 && (a != small || b != large)) ++moved;
                small = a;
                large = b;
                if (settled == 0 && TempArena.HeldBytes <= 6 * MiB) settled = frame;
            }
            Expect.True(settled is > 0 and <= 60, $"the burst went back after {settled} frames, {TempArena.HeldBytes >> 20} MiB held");
            Expect.Equal(0, moved, "a steady frame's blocks were freed and made again");
            for (int frame = 0; frame < 60; ++frame) TempArena.Reset();
            Expect.LessOrEqual(TempArena.HeldBytes, MiB);
        }
    }

    // The default world and the world guard (manual 22, "The default world"): a World that holds no world throws at every entry
    public class RunnerPassingWorld
    {
        [Test]
        public void ADefaultWorldThrowsAndABoundOneAnswers()
        {
            Expect.True(World.Default.Equals(TestRun.World) && World.Default.IsValid);
            World none = default;
            Expect.Throws<InvalidOperationException>(() => _ = none.EntityCount);
            Expect.Throws<InvalidOperationException>(() => none.Create());
            Expect.Throws<InvalidOperationException>(() => none.Query<RfGridUser>());
            Expect.Throws<InvalidOperationException>(() => Physics.TryGetState(none, Entity.Null, out _));
            Expect.Throws<InvalidOperationException>(() => Scenes.Active(none));
            Expect.Throws<InvalidOperationException>(() => Sessions.Join(none, "loopback"));
#if JAGE_ENGINE_SERVICES
            Expect.Throws<InvalidOperationException>(() => Jage.Audio.AudioSources.Play(none, Entity.Null));
#endif
            Expect.Throws<InvalidOperationException>(() => Jage.Animation.Animators.Of(none, Entity.Null).SetFloat("speed", 1));
            Expect.Throws<InvalidOperationException>(() => WaterSampler.WaveHeight(none, 1, 60));
            none.Dispose();
            var e = World.Default.Create<RfGridUser>();
            Expect.True(World.Default.Has<RfGridUser>(e) && World.Default.EntityCount >= 1);
        }

        // the guard is a compare and a throw helper never inlined: a million guarded calls on a held world allocate nothing (manual 22, "The default world")
        [Test]
        public void AGuardedCallAllocatesNothing()
        {
            World w = TestRun.World;
            var e = w.Create<RfGridUser>();
            long Calls(int count)
            {
                long n = 0;
                for (int i = 0; i < count; ++i) n += (w.Has<RfGridUser>(e) ? 1 : 0) + (++w.Get<RfGridUser>(e).Tag & 1) + (World.Default.IsValid ? 1 : 0);
                return n;
            }
            long warm = Calls(1_000_000), total = 0, least = long.MaxValue;
            // the runtime's tiering can install a compiled loop during a round and count its bytes there: the steady round allocates nothing
            for (int round = 0; round < 3; ++round)
            {
                var before = ThreadAllocations.StartEmpty();
                total += Calls(1_000_000);
                least = Math.Min(least, before.Bytes);
            }
            Expect.Equal(0L, least);
            Expect.True(total > 0 && warm > 0);
        }

        // Destroying a simulation clears Simulation.Default and WorldTime.Of so a second simulation never reads a freed one.
        [Test]
        public void DestroyingASimulationClearsTheDefaultAcrossTwoSimulationsInOneProcess()
        {
            World savedWorld = World.Default;
            Simulation savedSim = Simulation.Default;
            World w1 = default, w2 = default;
            Simulation s1 = default, s2 = default;
            try
            {
                w1 = World.CreateWorld();
                s1 = Simulation.Create(w1, 60);
                World.Default = w1;
                Simulation.Default = s1;
                s1.Frame(16_666_667);
                Expect.Equal(1UL, Simulation.Default.FrameCount);
                Expect.Equal(1UL, WorldTime.Of(World.Default).FrameCount);
                s1.Destroy();
                s1 = default;
                Expect.False(Simulation.Default.IsValid);
                Expect.Throws<InvalidOperationException>(() => _ = Simulation.Default.FrameCount);
                Expect.False(WorldTime.Of(w1).IsValid);
                w1.DestroyWorld();
                w1 = default;

                w2 = World.CreateWorld();
                s2 = Simulation.Create(w2, 60);
                World.Default = w2;
                Simulation.Default = s2;
                s2.Frame(16_666_667);
                s2.Frame(16_666_667);
                Expect.Equal(2UL, Simulation.Default.FrameCount);
                Expect.Equal(2UL, WorldTime.Of(World.Default).FrameCount);
                var sim2 = Simulation.Default;
                sim2.CaptureFramerate = 30;
                Expect.Equal(30u, Simulation.Default.CaptureFramerate);
                s2.Destroy();
                s2 = default;
                Expect.False(Simulation.Default.IsValid);
                Expect.Throws<InvalidOperationException>(() => _ = Simulation.Default.FrameCount);
                w2.DestroyWorld();
                w2 = default;
            }
            finally
            {
                if (s1.IsValid) s1.Destroy();
                if (w1.IsValid) w1.DestroyWorld();
                if (s2.IsValid) s2.Destroy();
                if (w2.IsValid) w2.DestroyWorld();
                World.Default = savedWorld;
                Simulation.Default = savedSim;
            }
        }

        [Test]
        public void AnEmptyBufferViewEndsWhenItsMovedOwnerGrows()
        {
            using var w = World.CreateWorld();
            Entity e = w.Create<RfHomes>();
            Expect.True(w.TryGetSingletonBuffer<RfHomes, RfHome>(out var owner, (ref RfHomes h) => ref h.Items));
            var empty = owner.AsNativeArray();
            Expect.True(empty.IsCreated);
            w.Add<RfTuning>(e);
            w.Get<RfHomes>(e).Items.Add(new RfHome { Id = 13 });
            Expect.False(empty.IsCreated);
        }

        [Test]
        public void BufferViewsFollowTheAllocationAndEntity()
        {
            using var w = World.CreateWorld();
            Entity e = w.Create<RfHomes>();
            ref var items = ref w.Get<RfHomes>(e).Items;
            items.Add(new RfHome { Id = 11 });
            Expect.True(w.TryGetSingletonBuffer<RfHomes, RfHome>(out var owner, (ref RfHomes h) => ref h.Items));
            var borrowed = owner.AsNativeArray();
            var sub = borrowed.GetSubArray(0, 1).Reinterpret<byte>();
            items.Resize(256);
            Expect.False(borrowed.IsCreated || sub.IsCreated);
            Expect.Throws<ObjectDisposedException>(() => { _ = sub.AsSpan(); });
            var current = owner.AsNativeArray();
            owner.Clear();
            Expect.False(current.IsCreated);
            owner.Add(new RfHome { Id = 12 });
            current = owner.AsNativeArray();
            Expect.Equal(12, (int)current[0].Id);
            w.Destroy(e);
            Expect.False(current.IsCreated);
        }

        private static void ExpectDestroyed(Action call)
        {
            var ex = Expect.Throws<InvalidOperationException>(call);
            Expect.True(ex.Message.Contains("the world was destroyed", StringComparison.Ordinal), $"expected destroyed-world message, got: {ex.Message}");
        }

        [Test]
        public void DestroyedWorldRefusesAcrossDisposeAndNetWorldsDestroy()
        {
            // 1. World kept across World.Dispose, plus its Query, Commands, BufferRef NativeArray view, and address reuse.
            {
                World w = World.CreateWorld();
                World kept = w;
                Entity e = w.Create<RfGridUser>();
                w.Get<RfGridUser>(e).Tag = 77;
                Entity bufEntity = w.Create<RfHomes>();
                w.Get<RfHomes>(bufEntity).Items.Add(new RfHome { Id = 11 });
                Expect.True(w.TryGetSingletonBuffer<RfHomes, RfHome>(out var bufRef, (ref RfHomes h) => ref h.Items));
                NativeArray<RfHome> view = bufRef.AsNativeArray();
                Expect.True(view.IsCreated && view.Length == 1 && view[0].Id == 11);
                Query q = w.Query<RfGridUser>();
                Commands cmd = w.Commands;
                Expect.True(kept.IsValid && q.IsCreated && kept.Has<RfGridUser>(e) && kept.Exists(e) && q.EntityCount == 1);

                w.Dispose();

                ExpectDestroyed(() => _ = kept.Has<RfGridUser>(e));
                Expect.False(w.IsValid);
                Expect.False(kept.IsValid);
                Expect.False(q.IsCreated);
                Expect.False(view.IsCreated);
                ExpectDestroyed(() => _ = kept.Read<RfGridUser>(e).Tag);
                ExpectDestroyed(() => _ = kept.Exists(e));
                ExpectDestroyed(() => { using var _ = kept.Query<RfGridUser>(); });
                ExpectDestroyed(() => _ = kept.Create());
                ExpectDestroyed(() => _ = kept.Create<RfGridUser>());
                ExpectDestroyed(() => _ = kept.EntityCount);
                ExpectDestroyed(() => _ = q.EntityCount);
                ExpectDestroyed(() => _ = q.IsEmpty);
                ExpectDestroyed(() => _ = q.Any);
                ExpectDestroyed(() => { foreach (var _ in q.Chunks) { } });
                ExpectDestroyed(() => _ = cmd.Create());
                ExpectDestroyed(() => Jage.Tweens.Tweens.Pause(cmd, e));
                ExpectDestroyed(() => Jage.Tweens.Tweens.KillAll(cmd));
                ExpectDestroyed(() => Jage.Tweens.Tweens.KillAll(kept));
                ExpectDestroyed(() => _ = view[0]);

                // Reusing the allocator slot with a new world must not revive the old handle (ABA).
                using World fresh = World.CreateWorld();
                Expect.True(fresh.IsValid);
                Expect.False(kept.IsValid);
                ExpectDestroyed(() => _ = kept.Has<RfGridUser>(e));

                // Disposing the already-destroyed world copy and the orphaned query is safe and does not touch fresh.
                w.Dispose();
                kept.Dispose();
                q.Dispose();
                Expect.True(fresh.IsValid);
            }

            // 2. World kept across NetWorlds.Destroy (plus its Query).
            {
                World server = NetWorlds.CreateServer("destroyed-world-test");
                World kept = server;
                Entity e = server.Create<RfGridUser>();
                server.Get<RfGridUser>(e).Tag = 99;
                Query q = server.Query<RfGridUser>();
                Expect.True(kept.IsValid && q.IsCreated && kept.Has<RfGridUser>(e) && q.EntityCount == 1);

                NetWorlds.Destroy(server);

                ExpectDestroyed(() => _ = kept.Has<RfGridUser>(e));
                Expect.False(server.IsValid);
                Expect.False(kept.IsValid);
                Expect.False(q.IsCreated);
                ExpectDestroyed(() => _ = kept.Read<RfGridUser>(e).Tag);
                ExpectDestroyed(() => _ = kept.Exists(e));
                ExpectDestroyed(() => { using var _ = kept.Query<RfGridUser>(); });
                ExpectDestroyed(() => _ = kept.Create());
                ExpectDestroyed(() => _ = q.EntityCount);
                ExpectDestroyed(() => _ = q.Any);

                NetWorlds.Destroy(kept);
                q.Dispose();
            }
        }
    }

    public class RunnerPassingCollections
    {
        // BufferRef.Reinterpret: the same buffer as another element type of the same size (the coast game's chart words as ulong)
        [Test]
        public void ABufferReinterpretedSharesItsElementsAndRefusesAnotherSize()
        {
            var items = default(Buffer<uint>);
            var words = new BufferRef<uint>(ref items);
            words.Add(0x3f800000u);
            var floats = words.Reinterpret<float>();
            Expect.Equal(1f, floats[0]);
            floats.Add(2f);
            Expect.Equal(2, words.Length);
            Expect.Equal(0x40000000u, words[1]);
            Expect.Throws<ArgumentException>(() => words.Reinterpret<ulong>());
            words.Clear();
        }

        // a default NativeArray is not created; one made with length 0 is
        [Test]
        public void ADefaultNativeArrayIsNotCreated()
        {
            NativeArray<float> none = default;
            Expect.False(none.IsCreated);
            var empty = new NativeArray<float>(0, Allocator.Persistent);
            Expect.True(empty.IsCreated);
            empty.Dispose();
            Expect.False(empty.IsCreated);
        }

        [Test]
        public void ListCopiesAreTheSameList()
        {
            var a = new NativeList<int>(2, Allocator.Persistent);
            var b = a;
            for (int i = 0; i < 20; ++i) b.Add(i);
            Expect.Equal(20, a.Length);
            Expect.Equal(19, a[19]);
            a.Dispose();
        }

        // NativeParallelHashMap.AsReadOnly and its Capacity (the voxel game's voxel edits)
        [Test]
        public void AMapsReadOnlyViewSharesItsTableAndASetCapacityKeepsTheEntries()
        {
            var map = new NativeHashMap<int, byte>(4, Allocator.Persistent);
            var view = map.AsReadOnly();
            Expect.True(view.IsCreated);
            for (int i = 0; i < 40; ++i) map[i] = (byte)(i + 1);
            Expect.Equal(40, view.Count);
            Expect.True(view.ContainsKey(39) && !view.ContainsKey(40));
            Expect.True(view.TryGetValue(7, out byte seven) && seven == 8 && view[7] == 8);
            int room = map.Capacity;
            Expect.True(room >= 40, "the capacity holds what the table holds: {0}", room);
            map.Capacity = room * 4;
            Expect.Equal(room * 4, map.Capacity);
            Expect.True(view.Capacity == map.Capacity && view.Count == 40 && view[39] == 40, "the entries survive the resize and the view follows");
            Expect.Throws<ArgumentOutOfRangeException>(() => map.Capacity = 10);
            map.Dispose();
        }

        // INativeList<byte> as the constraint of a generic routine over FixedString and FixedList bytes
        [Test]
        public void FixedStringsFixedListsAndNativeListsReadAsBytesThroughOneInterface()
        {
            Expect.Equal(97 + 98 + 99, SumOf(new FixedString32Bytes("abc")));
            var list = new FixedList<byte, FixedStorage60>();
            list.Add(5);
            list.Add(6);
            Expect.Equal(11, SumOf(list));
            var native = new NativeList<byte>(4, Allocator.Persistent);
            native.Add(1);
            native.Add(2);
            Expect.Equal(3, SumOf(native));
            native.Dispose();
            var text = new FixedString64Bytes("xy");
            Expect.Equal(2, ((INativeList<byte>)text).Length);
            Expect.Equal((byte)'y', ((INativeList<byte>)text)[1]);
            Poke(ref text);
            Expect.Equal("zy", text.ToString());
            Expect.Throws<IndexOutOfRangeException>(() => { var t = new FixedString128Bytes("a"); _ = ((INativeList<byte>)t)[1]; });
        }

        static void Poke<T>(ref T bytes) where T : unmanaged, INativeList<byte> => bytes[0] = (byte)'z';

        static int SumOf<T>(in T bytes) where T : unmanaged, INativeList<byte>
        {
            int sum = 0;
            for (int i = 0; i < bytes.Length && i < bytes.Capacity; ++i) sum += bytes[i];
            return sum;
        }

        static void Resize<TList, T>(ref TList list, int length) where TList : INativeList<T> where T : unmanaged => list.Length = length;

        // list.Length = n in generic code: shorter drops the tail, longer adds zeroes, past the capacity of a fixed one is an error
        [Test]
        public void TheLengthOfAnyListOfTheInterfaceIsSettable()
        {
            var native = new NativeList<int>(2, Allocator.Persistent);
            native.Add(7);
            native.Add(8);
            Resize<NativeList<int>, int>(ref native, 5);
            Expect.SequenceEqual(new[] { 7, 8, 0, 0, 0 }, native.AsSpan().ToArray());
            Resize<NativeList<int>, int>(ref native, 1);
            Expect.SequenceEqual(new[] { 7 }, native.AsSpan().ToArray());
            Resize<NativeList<int>, int>(ref native, 3);
            Expect.SequenceEqual(new[] { 7, 0, 0 }, native.AsSpan().ToArray());
            Expect.Throws<ArgumentOutOfRangeException>(() => native.Length = -1);
            native.Dispose();

            var fixedList = new FixedList<int, FixedStorage60>();
            fixedList.Add(4);
            fixedList.Add(5);
            Resize<FixedList<int, FixedStorage60>, int>(ref fixedList, 4);
            Expect.SequenceEqual(new[] { 4, 5, 0, 0 }, fixedList.AsSpan().ToArray());
            Resize<FixedList<int, FixedStorage60>, int>(ref fixedList, 1);
            Resize<FixedList<int, FixedStorage60>, int>(ref fixedList, 3);
            Expect.SequenceEqual(new[] { 4, 0, 0 }, fixedList.AsSpan().ToArray());
            Expect.Throws<ArgumentOutOfRangeException>(() => fixedList.Length = FixedList<int, FixedStorage60>.Capacity + 1);

            var text = new FixedString32Bytes("abcdef");
            Resize<FixedString32Bytes, byte>(ref text, 3);
            Expect.Equal("abc", text.ToString());
            Resize<FixedString32Bytes, byte>(ref text, 5);
            Expect.Equal(5, text.Length);
            Expect.Equal(0, text.bytes[3]);
            Resize<FixedString32Bytes, byte>(ref text, 0);
            Expect.True(text.IsEmpty);
            Expect.Throws<ArgumentOutOfRangeException>(() => text.Length = FixedString32Bytes.MaxBytes + 1);
        }

        [Test]
        public void ACutFixedStringEndsAtAWholeCharacter()
        {
            string most = new('a', FixedString32Bytes.MaxBytes - 2);
            var text = new FixedString32Bytes();
            text.SetTruncated(most + "\u20acb");
            Expect.Equal(most, text.ToString());
            text.SetTruncated(most + "\ud83d\ude00");
            Expect.Equal(most, text.ToString());
            text.SetTruncated(most + "bcd");
            Expect.Equal(most + "bc", text.ToString());
            // half a pair that fits is the replacement character, as in the constructor
            text.SetTruncated("x\ud83d");
            Expect.Equal(new FixedString32Bytes("x\ud83d").ToString(), text.ToString());
        }

        // Bug: the fraction of a hue just below 0 rounds to 1 and gave magenta
        [Test]
        public void AHueJustBelowZeroIsRed() => Expect.Equal(Jage.Color.FromHsv(0f, 1f, 1f), Jage.Color.FromHsv(-1e-8f, 1f, 1f));

        [Test]
        public void ARangeRemovedFromAListMovesTheRestDown()
        {
            var list = new NativeList<int>(4, Allocator.Persistent);
            for (int i = 0; i < 6; ++i) list.Add(i * 10);
            list.RemoveRange(1, 2);
            Expect.SequenceEqual(new[] { 0, 30, 40, 50 }, list.AsSpan().ToArray());
            list.RemoveRange(2, 2);
            Expect.SequenceEqual(new[] { 0, 30 }, list.AsSpan().ToArray());
            Expect.Throws<ArgumentOutOfRangeException>(() => list.RemoveRange(1, 2));
            list.Dispose();
        }

        [Test]
        public void HashSetCopiesAreTheSameTable()
        {
            var a = new NativeHashSet<int>(2, Allocator.Persistent);
            var b = a;
            for (int i = 0; i < 100; ++i) b.Add(i);
            Expect.Equal(100, a.Count);
            Expect.True(a.Contains(99));
            a.Clear();
            Expect.Equal(0, b.Count);
            a.Dispose();
        }
    }

    public class RunnerPassingJobs
    {
        // an exception in a job is logged on the waiting thread; the process goes on
        [Test]
        public void AJobThatThrowsIsLoggedAndTheRunGoesOn()
        {
            LogExpect.Message(Severity.Error, new Regex("a parallel job failed: System.IndexOutOfRangeException: element 3"));
            var job = new RfThrowingJob { Out = new NativeArray<int>(8, Allocator.Persistent) };
            Jobs.ParallelFor(ref job, 8, 1);
            Expect.Equal(7, job.Out[7]);
            job.Out.Dispose();
        }

        // code a game did not set up (an EditMode test calling into the game's assemblies) reaches the test world
        [Test]
        public void CodeOutsideAGameReachesTheTestWorld()
        {
            Expect.True(World.Default.Equals(TestRun.World));
            Expect.True(Simulation.Default.Equals(TestRun.Simulation));
        }

        // World.Systems: the game's systems in the order its setup added them, not the runtime's, none in a world no game runs
        [Test]
        public void AWorldListsTheSystemsItsGameAddedInOrder()
        {
            var systems = TestRun.World.Systems;
            int count = -1, main = -1;
            for (int i = 0; i < systems.Count; ++i)
            {
                Expect.False(systems[i].GetType().Assembly == typeof(World).Assembly, "a runtime system is listed: {0}", systems[i].GetType().Name);
                if (systems[i] is CountSystem) count = i;
                if (systems[i] is RfDependencyMain) main = i;
            }
            Expect.True(count >= 0 && main > count, "CountSystem at {0}, RfDependencyMain at {1}", count, main);
            using var empty = World.CreateWorld();
            Expect.Equal(0, empty.Systems.Count);
        }

        [Test]
        public void AJobRunsApartFromTheCaller()
        {
            RfGate.Reset();
            var list = new NativeList<int>(0, Allocator.Persistent);
            var seen = NativeArray<int>.Of(0, Allocator.Persistent);
            var counter = Jobs.Schedule(new RfGateJob { Out = list, Seen = seen, Value = 5 });
            Expect.True(RfGate.Entered.Wait(10000), "the job started");
            Expect.False(counter.IsDone);
            // the frame ends while the job waits: the job's Temp memory is not the frame's
            TempArena.Reset();
            var churn = new NativeArray<int>(1 << 18, Allocator.Temp);
            for (int i = 0; i < churn.Length; ++i) churn[i] = -1;
            RfGate.Open.Set();
            counter.Wait();
            Expect.True(counter.IsDone);
            Expect.Equal(7, seen[0]);
            Expect.Equal(1, list.Length);
            Expect.Equal(5, list[0]);
            list.Dispose();
            seen.Dispose();
        }

        [Test]
        public void AJobWaitsForItsDependency()
        {
            RfGate.Reset();
            var list = new NativeList<int>(0, Allocator.Persistent);
            var seen = NativeArray<int>.Of(0, Allocator.Persistent);
            var first = Jobs.Schedule(new RfGateJob { Out = list, Seen = seen, Value = 1 });
            var second = Jobs.Schedule(new RfGateJob { Out = list, Seen = seen, Value = 2 }, first);
            var both = JobCounter.Combine(first, second);
            Expect.True(RfGate.Entered.Wait(10000), "the first job started");
            Expect.Equal(0, list.Length);
            RfGate.Open.Set();
            both.Wait();
            Expect.True(first.IsDone && second.IsDone && both.IsDone);
            Expect.Equal(2, list.Length);
            Expect.Equal(1, list[0]);
            Expect.Equal(2, list[1]);
            list.Dispose();
            seen.Dispose();
        }

        [Test]
        public void ScheduledRangesReuseDedicatedThreadsAndKeepTheCallersContext()
        {
            var threads = new HashSet<Thread>();
            int entered = 0;
            var calls = new AsyncLocal<int>(change =>
            {
                if (change.ThreadContextChanged && change.CurrentValue != 0)
                {
                    lock (threads) threads.Add(Thread.CurrentThread);
                    Interlocked.Or(ref entered, 1 << change.CurrentValue);
                }
            });
            var values = new NativeArray<int>(4, Allocator.Persistent);
            for (int i = 1; i <= 4; ++i)
            {
                calls.Value = i;
                Jobs.ScheduleParallelFor(new RfFillJob { Values = values }, values.Length, 2).Wait();
            }
            calls.Value = 0;
            Expect.Equal(0b11110, entered);
            Expect.Equal(3, values[3]);
            values.Dispose();
            lock (threads)
            {
                Expect.True(threads.Count is > 0 and <= 2, "{0} launch threads for four sequential ranges", threads.Count);
                foreach (Thread thread in threads)
                    Expect.True(thread.IsBackground && !thread.IsThreadPoolThread && thread != Thread.CurrentThread);
            }
        }

        [Test]
        public void AnIndexRangeRunsOverThePool()
        {
            var values = new NativeArray<int>(1000, Allocator.Persistent);
            var counter = Jobs.ScheduleParallelFor(new RfFillJob { Values = values }, values.Length, 64);
            counter.Wait();
            for (int i = 0; i < values.Length; ++i) Expect.Equal(i, values[i]);
            values.Dispose();
        }

        // a scheduled range's batches allocate Temp from the job's arena on every pool thread: a frame's reset leaves them valid
        [Test]
        public void ScheduledRangeTempSurvivesAFrameReset()
        {
            var results = new NativeArray<int>(2, Allocator.Persistent);
            RfTempAcrossResetJob.Allocated.Reset(2);
            RfTempAcrossResetJob.Reset.Reset();
            var counter = Jobs.ScheduleParallelFor(new RfTempAcrossResetJob { Results = results }, 2, 1);
            bool both = RfTempAcrossResetJob.Allocated.Wait(TimeSpan.FromSeconds(10));
            Jage.Collections.TempArena.Reset();
            RfTempAcrossResetJob.Reset.Set();
            counter.Wait();
            Expect.True(both, "both batches ran at once");
            Expect.Equal(1, results[0]);
            Expect.Equal(1, results[1]);
            results.Dispose();
        }

        [Test]
        public void ADefaultCounterIsDone()
        {
            Expect.True(default(JobCounter).IsDone);
            default(JobCounter).Wait();
        }

        [Test]
        public void AFailingJobIsReportedAndDone()
        {
            LogExpect.Message(Severity.Error, new Regex("^a scheduled job failed: .*failed on purpose"));
            var counter = Jobs.Schedule(new RfFailJob());
            counter.Wait();
            Expect.True(counter.IsDone);
        }
    }

    public class RunnerPassingData
    {
        [Test]
        public void AnAssetIsNamedByItsFileWithoutTheExtension()
        {
            // a ship's sails are found by their material's name (the coast game's ShipRig): asset materials had none
            Expect.Equal("Sloop_sail", Assets.NameOfPath("Harbour/Art/Ships/Sloop/Sloop_sail.material.json"));
            Expect.Equal("wood.planks", Assets.NameOfPath("Textures/wood.planks.png"));
            Expect.Equal("Readme", Assets.NameOfPath("Readme"));
        }

        [Test]
        public void ABuilderMakesTheObjectARefReads()
        {
            using var builder = new DataBuilder(Allocator.Temp);
            ref var root = ref builder.ConstructRoot<RfGrid>();
            var cells = builder.Allocate(ref root.Cells, 3);
            cells[2] = 9;
            builder.AllocateString(ref root.Title, "grid");
            var grid = builder.CreateRef<RfGrid>(Allocator.Persistent);
            Expect.True(grid.IsCreated);
            Expect.Equal(9, grid.Value.Cells[2]);
            Expect.Equal("grid", grid.Value.Title);
            var copy = grid;
            grid.Dispose();
            Expect.False(copy.IsCreated);
            Expect.Throws<InvalidOperationException>(() => _ = copy.Value);
        }

        [Test]
        public void AComponentHoldsTheRef()
        {
            var world = TestRun.World;
            var grid = DataRef<RfGrid>.Create(new RfGrid { Cells = new[] { 4, 5 } });
            var e = world.Create<RfGridUser>();
            world.Get<RfGridUser>(e).Grid = grid;
            Expect.Equal(5, world.Read<RfGridUser>(e).Grid.Value.Cells[1]);
            Expect.True(Schema<RfGridUser>.LayoutMatches);
            world.Destroy(e);
            grid.Dispose();
        }

        [Test]
        public void AnotherThreadReadsTheRef()
        {
            var grid = DataRef<RfGrid>.Create(new RfGrid { Cells = new[] { 1, 2, 3 } });
            int length = 0;
            var thread = new Thread(() => length = grid.Value.Cells.Length);
            thread.Start();
            thread.Join();
            Expect.Equal(3, length);
            grid.Dispose();
        }
    }

    public class RunnerPassingLists
    {
        [Test]
        public void AListLivesInTheRow()
        {
            var world = TestRun.World;
            var e = world.Create<RfTuning>();
            ref var t = ref world.Get<RfTuning>(e);
            t.Ratios.Add(0.5f);
            t.Ratios.Add(1.5f);
            var cost = new RfCost { Gold = 3 };
            cost.Tons.Add(4);
            cost.Tons.Add(6);
            t.Costs.Add(cost);
            ref readonly var read = ref world.Read<RfTuning>(e);
            Expect.Equal(2, read.Ratios.Length);
            Expect.Equal(6, read.Costs[0].Tons[1]);
            Expect.Equal(4, ElementOffset(ref t.Ratios));
            Expect.True(Schema<RfTuning>.LayoutMatches);
            world.Destroy(e);
        }

        [Test]
        public void ABufferElementHoldsAList()
        {
            var world = TestRun.World;
            var e = world.Create<RfHomes>();
            var home = new RfHome { Id = 4 };
            home.Ports.Add(7);
            home.Ports.Add(9);
            world.Get<RfHomes>(e).Items.Add(home);
            Expect.Equal(9, world.Read<RfHomes>(e).Items.AsReadOnlySpan()[0].Ports[1]);
            world.Destroy(e);
        }

        // the schema registers the elements 4 bytes after the list's length
        private static unsafe int ElementOffset(ref FixedList<float, FixedStorage60> list) => (int)((byte*)Unsafe.AsPointer(ref list[0]) - (byte*)Unsafe.AsPointer(ref list));

        [Test]
        public void ListsWithTheSameElementsHashEqual()
        {
            using var a = World.CreateWorld();
            using var b = World.CreateWorld();
            ref var ta = ref a.Get<RfTuning>(a.Create<RfTuning>());
            ref var tb = ref b.Get<RfTuning>(b.Create<RfTuning>());
            ta.Ratios.Add(1);
            ta.Ratios.Add(2);
            ta.Ratios.Add(3);
            ta.Ratios.RemoveAt(2);
            ta.Ratios.RemoveAtSwapBack(0);
            ta.Ratios.Clear();
            ta.Ratios.Add(9);
            tb.Ratios.Add(9);
            Expect.Equal(b.Hash, a.Hash);
        }

        [Test]
        public void ListsWithOtherElementsHashApart()
        {
            using var a = World.CreateWorld();
            using var b = World.CreateWorld();
            a.Get<RfTuning>(a.Create<RfTuning>()).Ratios.Add(9);
            b.Get<RfTuning>(b.Create<RfTuning>()).Ratios.Add(8);
            Expect.NotEqual(b.Hash, a.Hash);
        }
    }

    public class RunnerPassingMathAndTypes
    {
        [Test]
        public void ATypeNamedAtRunTimeHasItsSchemaHash()
        {
            Type[] types = { typeof(RfTuning), typeof(RfCost), typeof(Jage.Components.Transform) };
            ulong[] hashes = Array.ConvertAll(types, t => TypeHashes.Of(t));
            Expect.Equal(RfTuning.TypeHash, hashes[0]);
            Expect.Equal(RfCost.TypeHash, hashes[1]);
            Expect.Equal(Jage.Components.Transform.TypeHash, hashes[2]);
        }

        [Test]
        public void SimulationMathUsesTheCoreDomainRules()
        {
            Expect.Equal(0.0, Maths.Sin(double.PositiveInfinity));
            Expect.Equal(0f, Maths.Acos(2f));
            Expect.Equal(0f, Maths.Pow(-1f, 0.5f));
            Expect.Equal(0f, Jage.Components.Mat4.RotationZ(float.PositiveInfinity)[1, 0]);
        }

        [Test]
        public void CoreMathsComputesInDoubleAndRoundsToFloat()
        {
            foreach (float x in new[] { 1.2345678f, -3.0001f, 171412.94f, 0.5f })
            {
                Expect.Equal((float)Maths.Sin((double)x), Maths.Sin(x));
                Expect.Equal((float)Maths.Cos((double)x), Maths.Cos(x));
                Expect.Equal((float)Maths.Atan2((double)x, 2.5f), Maths.Atan2(x, 2.5f));
                Expect.Equal((float)Maths.Pow((double)Math.Abs(x), 1.7f), Maths.Pow(Math.Abs(x), 1.7f));
            }
        }

        // Bug: (int)Maths.Pow(5.0, 2.0) was 24, because the core's power was a few units in the last place off.
        [Test]
        public void PowersThatADoubleHoldsAreExact()
        {
            Expect.Equal(8, (int)Maths.Pow(2.0, 3.0));
            Expect.Equal(25, (int)Maths.Pow(5.0, 2.0));
            Expect.Equal(3, (int)Maths.Pow(9.0, 0.5));
            Expect.Equal(1000, (int)Maths.Pow(100.0, 1.5));
            Expect.Equal(0.01, Maths.Pow(10.0, -2.0));
            Expect.Equal(0.125, Maths.Pow(0.5, 3.0));
            Expect.Equal(-0.125, Maths.Pow(-2.0, -3.0));
            // one over a whole number is no double: the power is within one step of the nearest
            static bool Beside(double got, double want) => Math.Abs(BitConverter.DoubleToInt64Bits(got) - BitConverter.DoubleToInt64Bits(want)) <= 1;
            int cases = 0, off = 0;
            for (int x = 1; x <= 1000; ++x)
            {
                ulong whole = 1;
                for (int n = 1; n <= 9 && whole <= (1UL << 53) / (ulong)x; ++n)
                {
                    whole *= (ulong)x;
                    ++cases;
                    double value = whole, sign = n % 2 == 0 ? 1 : -1;
                    if (Maths.Pow((double)x, n) != value || Maths.Pow((double)-x, n) != sign * value || !Beside(Maths.Pow((double)x, -n), 1 / value) || Maths.Pow((float)x, n) != (float)value) ++off;
                }
                if (Maths.Pow((double)x * x, 0.5) != x || !Beside(Maths.Pow((double)x * x, -0.5), 1.0 / x)) ++off;
            }
            Expect.Equal(5803, cases);
            Expect.Equal(0, off);
        }

        [Test]
        public void PowersOfTwoAreExactOverTheWholeRange()
        {
            int off = 0;
            for (int n = -1074; n <= 1023; ++n)
            {
                double value = Math.ScaleB(1.0, n);
                if (Maths.Pow(2.0, n) != value || Maths.Log2(value) != n) ++off;
                if (n is >= -149 and <= 127 && (Maths.Exp2((float)n) != (float)value || Maths.Log2((float)value) != n)) ++off;
            }
            Expect.Equal(0, off);
            Expect.Equal(double.PositiveInfinity, Maths.Pow(2.0, 1024.0));
            Expect.Equal(0.0, Maths.Pow(2.0, -1076.0));
        }

        [Test]
        public void PowersAtTheEdgesFollowTheCore()
        {
            const double inf = double.PositiveInfinity, nan = double.NaN;
            (double X, double Y, double Power)[] edges = { (0, 0, 1), (0, 2, 0), (0, -1, inf), (1, 1e300, 1), (1, inf, 0), (nan, 2, 0), (2, nan, 0), (nan, 0, 0), (inf, 2, inf), (inf, -2, 0), (-inf, 3, -inf), (-inf, 2, inf),
                (-1, 0.5, 0), (-4, 0.5, 0), (-1, 3, -1), (-1, 4, 1), (2, inf, inf), (2, -inf, 0), (-2, inf, 0), (10, 400, inf), (10, -400, 0) };
            foreach (var (x, y, power) in edges) Expect.Equal(power, Maths.Pow(x, y), $"Pow({x}, {y})");
        }

        // 3D simplex noise as McEwan, Sheets, Gustavson and Richardson define it (Efficient computational noise in GLSL, 2012; the 3D constants from
        // webgl-noise of 2011-08-22, MIT), in double. Null where a gradient lies on the octahedron's edge z = 0: there the rounding picks its side.
        private static double? PublishedSimplex(Vec3 at)
        {
            static long Permute(long x) => (34 * x + 1) * x % 289;  // section 3
            static double OffSign(double x) => x - (x < 0 ? -1 : 1);
            double[] v = { at.x, at.y, at.z };
            double skew = (v[0] + v[1] + v[2]) / 3;  // onto the grid of cubes, back by a sixth
            long[] cell = { (long)Math.Floor(v[0] + skew), (long)Math.Floor(v[1] + skew), (long)Math.Floor(v[2] + skew) };
            double back = (cell[0] + cell[1] + cell[2]) / 6.0;
            double[] first = { v[0] - cell[0] + back, v[1] - cell[1] + back, v[2] - cell[2] + back };
            int[] rank = { 0, 1, 2 };
            Array.Sort(rank, (i, j) => first[i] != first[j] ? first[j].CompareTo(first[i]) : i - j);  // section 5: the largest offset steps first
            var corner = new long[3];
            double sum = 0;
            for (int n = 0; n < 4; ++n)
            {
                if (n > 0) ++corner[rank[n - 1]];
                double x = first[0] - corner[0] + n / 6.0, y = first[1] - corner[1] + n / 6.0, z = first[2] - corner[2] + n / 6.0;
                double kernel = 0.6 - (x * x + y * y + z * z);
                if (kernel <= 0) continue;
                long hash = 0;
                for (int axis = 2; axis >= 0; --axis) hash = Permute(((hash + cell[axis] + corner[axis]) % 289 + 289) % 289);
                // section 4, equation 1: a point of the 7 x 7 grid over [-1, 1]^2 folded onto the octahedron
                double gx = (2 * (hash % 49 / 7) + 0.5) / 7 - 1, gy = (2 * (hash % 7) + 0.5) / 7 - 1, gz = 1 - Math.Abs(gx) - Math.Abs(gy);
                if (Math.Abs(gz) < 1e-6) return null;
                if (gz < 0) (gx, gy) = (OffSign(gx), OffSign(gy));
                double length = 1.79284291400159 - 0.85373472095314 * (gx * gx + gy * gy + gz * gz);  // 1 / sqrt(r) about r = 0.7, its linear part
                sum += kernel * kernel * kernel * kernel * length * (gx * x + gy * y + gz * z);
            }
            return 42 * sum;
        }

        [Test]
        public void SimplexNoiseIn3DFollowsItsPublishedFormulaAndGivesTheSameBitsOnEveryMachine()
        {
            static float Spread(int n, double step) => (float)(n * step % 1.0 * 24 - 12);
            int compared = 0;
            uint digest = 2166136261;  // FNV-1a over the results' bits
            for (int n = 0; n < 4096; ++n)
            {
                var at = new Vec3(Spread(n, 0.8191725134), Spread(n, 0.6710436067), Spread(n, 0.5497004779));
                float noise = Noise.Simplex(at);
                digest = (digest ^ BitConverter.SingleToUInt32Bits(noise)) * 16777619;
                if (PublishedSimplex(at) is not { } expected) continue;
                Expect.Near(expected, noise, 1e-5, "simplex noise at " + n);
                ++compared;
            }
            Expect.Greater(compared, 2000);
            Expect.Equal(0x2664e58cu, digest, "JAGE's own results");
        }

        // Shoemake 1985, Animating rotation with quaternion curves, appendix I.1: the entry at `from`, `to` of the matrix that takes a row vector
        private static double ShoemakeEntry(Quat q, int from, int to)
        {
            double x = q.x, y = q.y, z = q.z, w = q.w;
            double[,] m =
            {
                { 1 - 2 * y * y - 2 * z * z, 2 * x * y + 2 * w * z, 2 * x * z - 2 * w * y },
                { 2 * x * y - 2 * w * z, 1 - 2 * x * x - 2 * z * z, 2 * y * z + 2 * w * x },
                { 2 * x * z + 2 * w * y, 2 * y * z - 2 * w * x, 1 - 2 * x * x - 2 * y * y },
            };
            return m[from, to];
        }

        [Test]
        public void MatricesOfQuaternionsFollowShoemakesFormulaAndHaveTheSameBitsOnEveryMachine()
        {
            static float Spread(int n, double step) => (float)(n * step % 1.0 * 2 - 1);
            uint digest = 2166136261;  // FNV-1a over the elements' bits
            for (int n = 0; n < 4096; ++n)
            {
                float x = Spread(n, 0.8191725134), y = Spread(n, 0.6710436067), z = Spread(n, 0.5497004779), w = Spread(n, 0.4503599627);
                float length = MathF.Sqrt(x * x + y * y + z * z + w * w);
                var q = new Quat(x / length, y / length, z / length, w / length);
                var m = new Jage.Components.Mat4(q, new Vec3(q.x, q.y, q.z));
                for (int i = 0; i < 16; ++i) digest = (digest ^ BitConverter.SingleToUInt32Bits(m[i])) * 16777619;
                for (int c = 0; c < 3; ++c)
                    for (int row = 0; row < 3; ++row) Expect.Near(ShoemakeEntry(q, c, row), m[row, c], 5e-7, "matrix " + n + " column " + c + " row " + row);
            }
            Expect.Equal(0xa147d32bu, digest, "JAGE's own results");
        }

        [Test]
        public void AMatrixOfAQuaternionAndATranslationFollowsShoemakesFormula()
        {
            const double tolerance = 5e-7;
            var q = new Quat(0.1f, -0.3f, 0.2f, 0.927362f);
            var shift = new Vec3(0.6f, -1.2f, 1.6f);
            var m = new Jage.Components.Mat4(q, shift);
            double[] move = { shift.x, shift.y, shift.z };
            for (int row = 0; row < 3; ++row)
            {
                for (int c = 0; c < 3; ++c) Expect.Near(ShoemakeEntry(q, c, row), m[row, c], tolerance, "column " + c + " row " + row);
                Expect.Near(move[row], m[row, 3], 0, "translation " + row);
                Expect.Equal(0f, m[3, row]);
            }
            Expect.Equal(1f, m[3, 3]);
            // a quarter turn about y takes z to x: the handedness, by hand
            var quarter = new Jage.Components.Mat4(new Quat(0, MathF.Sqrt(0.5f), 0, MathF.Sqrt(0.5f)), Vec3.Zero);
            Vec3 turnedZ = quarter.MultiplyVector(new Vec3(0, 0, 1));
            Expect.Near(1, turnedZ.x, tolerance);
            Expect.Near(0, turnedZ.z, tolerance);

            var down = Jage.Components.Mat4.Translation(new Vec3(0, -1, 0)) * m;
            double[] v = { 0.3f, 2f, -1.1f };
            Vec3 point = down.MultiplyPointAffine(new Vec3(0.3f, 2f, -1.1f)), direction = down.MultiplyVector(new Vec3(0.3f, 2f, -1.1f));
            for (int row = 0; row < 3; ++row)
            {
                double turned = ShoemakeEntry(q, 0, row) * v[0] + ShoemakeEntry(q, 1, row) * v[1] + ShoemakeEntry(q, 2, row) * v[2];
                Expect.Near(turned, direction[row], 2 * tolerance, "a direction turns, row " + row);
                Expect.Near(turned + move[row] - (row == 1 ? 1 : 0), point[row], 2 * tolerance, "a point turns and moves, row " + row);
            }
            Expect.Throws<IndexOutOfRangeException>(() => { var o = Jage.Components.Mat4.Identity; _ = o[4, 0]; });
            Expect.Throws<IndexOutOfRangeException>(() => { var o = Jage.Components.Mat4.Identity; o[0, -1] = 1; });
            Expect.Equal(0f, Maths.MoveTowards(0f, float.NaN, 1f));
        }

        [Test]
        public void AGrownListsViewDiesAndAFixedStringHashesWithoutAllocating()
        {
            var grown = new NativeList<int>(1, Allocator.Persistent);
            grown.Add(1);
            var view = grown.AsArray();
            grown.Add(2);
            Expect.False(view.IsCreated, "a list's view dies when the list moves its elements");
            Expect.Throws<ObjectDisposedException>(() => { var v = view; v[0] = 5; });
            var fresh = grown.AsArray();
            Expect.Equal(2, fresh[1]);
            grown.Dispose();
            Expect.False(fresh.IsCreated, "and when the list is disposed");
            var temp = new NativeList<int>(1, Allocator.Temp);
            temp.Add(1);
            var tempView = temp.AsArray();
            temp.Add(2);
            Expect.Equal(1, tempView[0]);
            var text64 = new FixedString64Bytes("hash me");
            var text32 = new FixedString32Bytes("hash me");
            _ = text64.GetHashCode() + text32.GetHashCode();
            int hash64 = 0, hash32 = 0;
            var allocated = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 256; ++i) { hash64 = text64.GetHashCode(); hash32 = text32.GetHashCode(); }
            Expect.True(allocated.Bytes < 256, "a fixed string hashes without a managed allocation");
            Expect.Equal(hash64, hash32);
            Expect.Equal("hash me".GetHashCode(), hash64);
        }

        // the indexers, columns and rows are column-major: index = column * 4 + row
        [Test]
        public void AMatrixReadsAndWritesItsElementsColumnsAndRowsInColumnMajorOrder()
        {
            var m = Jage.Components.Mat4.TRS(new Vec3(1, 2, 3), Quat.Identity, new Vec3(2, 3, 4));
            Expect.Equal(new Vec4(1, 2, 3, 1), m.Column(3));
            Expect.Equal(new Vec4(0, 3, 0, 0), m.Column(1));
            Expect.Equal(new Vec4(0, 3, 0, 2), m.Row(1));
            Expect.Equal(2f, m[13]);
            Expect.Equal(m[1, 3], m[13]);
            m[4] = 9f;
            Expect.Equal(9f, m[0, 1]);
            m.SetColumn(2, new Vec4(7, 8, 9, 10));
            Expect.Equal(new Vec4(7, 8, 9, 10), m.Column(2));
            m.SetRow(0, new Vec4(1, 2, 3, 4));
            Expect.Equal(new Vec4(1, 2, 3, 4), m.Row(0));
            Expect.Equal(8f, m[1, 2]);
            Expect.Throws<IndexOutOfRangeException>(() => { _ = m[16]; });
            Expect.Throws<IndexOutOfRangeException>(() => m.Column(4));
            Expect.Throws<IndexOutOfRangeException>(() => m.SetRow(-1, default));
            var same = m;
            Expect.True(m == same && !(m != same) && m != Jage.Components.Mat4.Identity && m.GetHashCode() == same.GetHashCode());
        }

        // float4x4.RotateX/Y/Z are right-handed turns like the quaternion's axis-angle: +90 degrees about y takes z to x
        [Test]
        public void AxisRotationMatricesAreTheRotationOfTheAxisAngleQuaternion()
        {
            float a = 0.7f;
            Jage.Components.Mat4[] axis = { Jage.Components.Mat4.RotationX(a), Jage.Components.Mat4.RotationY(a), Jage.Components.Mat4.RotationZ(a) };
            Vec3[] around = { Vec3.Right, Vec3.Up, Vec3.Forward };
            for (int i = 0; i < 3; ++i)
            {
                var q = Jage.Components.Mat4.Rotation(Quat.AxisAngle(around[i], a));
                for (int k = 0; k < 16; ++k) Expect.True(MathF.Abs(axis[i][k] - q[k]) < 1e-6f, "axis {0} element {1}: {2} against {3}", i, k, axis[i][k], q[k]);
            }
            float quarter = MathF.PI * 0.5f;
            Vec3 x = Jage.Components.Mat4.RotationY(quarter).MultiplyVector(Vec3.Forward);
            Vec3 y = Jage.Components.Mat4.RotationX(quarter).MultiplyVector(Vec3.Up);
            Vec3 z = Jage.Components.Mat4.RotationZ(quarter).MultiplyVector(Vec3.Right);
            Expect.True((x - Vec3.Right).Length < 1e-6f && (y - Vec3.Forward).Length < 1e-6f && (z - Vec3.Up).Length < 1e-6f, "{0} {1} {2}", x, y, z);
        }

        // Matrix4x4.rotation: the rotation of a translation, rotation and scale product, with any positive scale
        [Test]
        public void ARotationComesBackOutOfATranslationRotationScaleMatrix()
        {
            Quat[] turns = { Quat.Identity, Quat.AxisAngle(Vec3.Up, 2.9f), Quat.AxisAngle(new Vec3(1, 2, 3), 1.1f), Quat.AxisAngle(new Vec3(-1, 0.5f, 0.2f), 3.1f), Quat.AxisAngle(Vec3.Right, 3.14159f) };
            foreach (var q in turns)
            {
                var m = Jage.Components.Mat4.TRS(new Vec3(4, -5, 6), q, new Vec3(0.5f, 2f, 3f));
                var got = m.ExtractRotation();
                Expect.True(got.w >= 0f, "the sign is the one with w >= 0");
                Expect.True(MathF.Abs(Maths.Dot(got, q.w < 0 ? new Quat(-q.x, -q.y, -q.z, -q.w) : q)) > 0.99999f, "{0} against {1}", got, q);
            }
            Expect.Equal(Quat.Identity, default(Jage.Components.Mat4).ExtractRotation(), "a matrix without a frame has no rotation");
        }

        // a mirrored basis: the mirror is taken out along x, so a mirror along y or z comes back as the rotation turned half a turn about z or y
        [Test]
        public void AMirroredMatrixGivesTheRotationWithTheMirrorTakenOutAlongX()
        {
            var q = Quat.AxisAngle(new Vec3(1, 2, 3), 1.1f);
            var r = Jage.Components.Mat4.Rotation(q);
            float half = MathF.PI;
            var cases = new (Vec3 scale, Jage.Components.Mat4 expected)[]
            {
                (new Vec3(-0.5f, 2f, 3f), r),
                (new Vec3(0.5f, -2f, 3f), r * Jage.Components.Mat4.RotationZ(half)),
                (new Vec3(0.5f, 2f, -3f), r * Jage.Components.Mat4.RotationY(half)),
                (new Vec3(-0.5f, -2f, 3f), r * Jage.Components.Mat4.RotationZ(half)),
            };
            foreach (var (scale, expected) in cases)
            {
                var m = Jage.Components.Mat4.Translation(new Vec3(4, -5, 6)) * r * Jage.Components.Mat4.Scale(scale);
                var got = m.ExtractRotation();
                Expect.True(got.w >= 0f, "the sign is the one with w >= 0");
                var back = Jage.Components.Mat4.Rotation(got);
                for (int k = 0; k < 16; ++k) Expect.True(MathF.Abs(back[k] - expected[k]) < 1e-5f, "scale {0} element {1}: {2} against {3}", scale, k, back[k], expected[k]);
            }
        }

        // math.lerp with a vector t is per component and unclamped; Quaternion.Dot is the plain four-component dot
        [Test]
        public void LerpWithAVectorTExtrapolatesPerComponentAndQuaternionsDot()
        {
            Expect.Equal(new Vec2(2, -1), Maths.Lerp(new Vec2(0, 1), new Vec2(1, 0), new Vec2(2, 2)));
            Expect.Equal(new Vec4(0.5f, 1f, 4f, -2f), Maths.Lerp(new Vec4(0, 0, 2, 0), new Vec4(1, 2, 4, 4), new Vec4(0.5f, 0.5f, 1f, -0.5f)));
            Expect.Equal(70f, Maths.Dot(new Quat(1, 2, 3, 4), new Quat(5, 6, 7, 8)));
        }

        // Bounds.Expand grows the size, so the extents by half
        [Test]
        public void ExpandingBoundsGrowsTheSizeByTheAmountOnEveryAxis()
        {
            var b = new Bounds { center = new Vec3(1, 1, 1), extents = new Vec3(1, 2, 3) };
            b.Expand(2f);
            Expect.Equal(new Vec3(2, 3, 4), b.extents);
            b.Expand(new Vec3(2, 4, 6));
            Expect.Equal(new Vec3(3, 5, 7), b.extents);
            Expect.Equal(new Vec3(1, 1, 1), b.center);
        }

        // int3[i] = x: the integer vectors index like the float ones
        [Test]
        public void IntegerVectorsReadAndWriteTheirComponentsByIndex()
        {
            var p = new Int3(1, 2, 3);
            p[1] = p[0] + p[2];
            Expect.Equal(new Int3(1, 4, 3), p);
            var q = new Int2(5, 6);
            q[0] = 7;
            Expect.Equal(new Int2(7, 6), q);
            var r = new Int4(1, 2, 3, 4);
            r[3] = r[2];
            Expect.Equal(new Int4(1, 2, 3, 3), r);
            Expect.Throws<IndexOutOfRangeException>(() => { _ = p[3]; });
            Expect.Throws<IndexOutOfRangeException>(() => q[2] = 1);
        }

        // profiler zones from a marker: Begin and End bracket, Auto brackets a using block; the name is recorded once
        [Test]
        public void AProfilerMarkerBracketsAZoneThatTheProfilerRecords()
        {
            var marker = new ProfilerMarker("RunnerFixture.Marker");
            marker.Begin();
            marker.End();
            using (marker.Auto()) { }
            using (new ProfilerMarker("RunnerFixture.Marker").Auto()) { }
            var seen = new List<ProfilerMarker>();
            ProfilerRecorder.Available(seen);
            Expect.True(seen.Contains(marker), "the zone's name is among the recorded names");
        }

        // a default marker has no name: it records nothing and throws nothing
        [Test]
        public void ADefaultProfilerMarkerRecordsNothing()
        {
            var none = default(ProfilerMarker);
            none.Begin();
            none.End();
            using (none.Auto()) { }
            using (default(ProfilerScope)) { }
        }

        [Test]
        public void SwizzlesReadAndWriteInAnyOrder()
        {
            var v = new Vec3(1, 2, 3);
            Expect.Equal(new Vec3(1, 3, 2), v.xzy);
            Expect.Equal(new Vec4(3, 3, 1, 2), v.zzxy);
            v.zyx = new Vec3(7, 8, 9);
            Expect.Equal(new Vec3(9, 8, 7), v);
            var w = new Vec4(1, 2, 3, 4);
            w.wx = new Vec2(5, 6);
            Expect.Equal(new Vec4(6, 2, 3, 5), w);
        }
    }

    public static class RfSources
    {
        public static IEnumerable<object> Cases() => new object[] { new object[] { 1, 1 }, new object[] { 4, 16 } };
    }

    // [ValueSource] and [TestCaseSource] of a field, a property, a method and another type's member (NUnit's sources)
    public class RunnerPassingSources
    {
        private static readonly HashSet<string> Seen = new();
        private static readonly object[] Pairs = { new object[] { 2, 4 }, new object[] { 3, 9 } };
        private static readonly int[] Tens = { 10, 20 };
        public string[] Names => new[] { "a", "b" };
        private static IEnumerable<int> Sizes() => new[] { 1, 2, 3 };

        [Test]
        public void EachSourceIsCombinedWithEveryOther([ValueSource(nameof(Sizes))] int size, [ValueSource(nameof(Names))] string name) => Expect.True(Seen.Add(size + name));

        [Test]
        public void EachSourceIsCombinedWithEveryOtherRan()
        {
            if (Seen.Count == 0) Expect.Ignore("runs after EachSourceIsCombinedWithEveryOther");
            Expect.Equal(6, Seen.Count);
        }

        [TestCaseSource(nameof(Pairs))]
        public void AnObjectArrayIsTheArgumentList(int x, int square) => Expect.Equal(square, x * x);

        private static readonly HashSet<int> Mixed = new();

        [Test]
        public void ListedValuesAndASourceBothApply([Values(1, 2)] [ValueSource(nameof(Tens))] int n) => Expect.True(Mixed.Add(n));

        [Test]
        public void ListedValuesAndASourceBothApplyRan()
        {
            if (Mixed.Count == 0) Expect.Ignore("runs after ListedValuesAndASourceBothApply");
            Expect.True(Mixed.SetEquals(new[] { 1, 2, 10, 20 }), "the listed and the sourced values");
        }

        [TestCaseSource(nameof(Tens))]
        public void AnyOtherItemIsTheOneArgument(int ten) => Expect.Equal(0, ten % 10);

        [TestCaseSource(typeof(RfSources), nameof(RfSources.Cases))]
        public void ASourceOfAnotherType(int x, int square) => Expect.Equal(square, x * x);

        [Test]
        public void AllocationExpectationsMeasureOneCallOfTheCallingThread()
        {
            Expect.AllocatesGC(() => Sink = new byte[256]);
            Expect.AllocationFree(() => Count++);
            Expect.Throws<ExpectationFailedException>(() => Expect.AllocatesGC(() => Count++));
            Expect.Throws<ExpectationFailedException>(() => Expect.AllocationFree(() => Sink = new byte[1024]));
        }

        private static byte[] Sink = Array.Empty<byte>();
        private static int Count;
    }
}

namespace RunnerFixture.Scoped
{
    // a [SetUpFixture] opens once for every fixture of its namespace and closes after the last of them
    [SetUpFixture]
    public class ScopeLifecycle
    {
        public static readonly List<string> Events = new();

        [FixtureSetUp]
        public void Open() => Events.Add("open");

        [FixtureTearDown]
        public void Close() => Events.Add("close");
    }

    public class RunnerPassingScopeOne
    {
        [Test]
        public void TheScopeOpenedOnceAndHasNotClosed() => Expect.SequenceEqual(new[] { "open" }, ScopeLifecycle.Events);
    }

    public class RunnerPassingScopeTwo
    {
        [Test]
        public void TheSecondFixtureDoesNotOpenItAgain() => Expect.SequenceEqual(new[] { "open" }, ScopeLifecycle.Events);
    }
}
