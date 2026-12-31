// Enableable components, shared components and query operations on the C# surface (manual 06 and 22), run by the test runner's acceptance.
using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
using System.Runtime.CompilerServices;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfMover")] public partial struct RfMover { public float X; }
    [Component("RfStunned", Enableable = true)] public partial struct RfStunned { public int Ticks; }
    [SharedComponent("RfTeam")] public partial struct RfTeam { public ushort Id; public byte Squad; }

    [SharedComponent("RfWeight")] public partial struct RfWeight { public float Value; }

    // A scheduled system over RfStunned in either state: flips the bit of every enabled entity each step, counts the steps it found it off.
    public sealed class RfStunFlip : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("rf-stun-flip").Toggles<RfStunned>().Write<RfMover>();

        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var movers = chunk.Get<RfMover>();
            for (int i = 0; i < chunk.Count; i++)
            {
                if (!chunk.IsEntityEnabled(i)) continue;
                bool on = chunk.IsComponentEnabled<RfStunned>(i);
                if (!on) movers[i].X += 1;
                chunk.SetComponentEnabled<RfStunned>(i, !on);
            }
        }
    }

    public sealed class RunnerPassingBehaviourRefresh
    {
        private sealed class Probe : IBehaviour
        {
            private Entity _host;
            public int HostReads, Enables;
            public Entity HostEntity { get { ++HostReads; return _host; } }
            public bool Enabled { get; set; } = true;
            public Action<bool>? Changed;
            public void Attach(World world, Entity host) => _host = host;
            public void Declare(SystemBuilder b) => b.Name("RefreshProbe");
            public void OnUpdate(ref SystemContext ctx) { }
            public void Run(BehaviourMessage message, in SystemContext ctx)
            {
                if (message == BehaviourMessage.OnEnable) { ++Enables; Changed?.Invoke(true); }
                if (message == BehaviourMessage.OnDisable) Changed?.Invoke(false);
            }
        }

        [TestCase(false)]
        [TestCase(true)]
        public void CallbacksKeepAttachmentOrderAcrossChanges(bool byQuery)
        {
            var world = TestRun.World;
            var host = world.Create<RfMover>();
            var other = byQuery ? world.Create<RfMover>() : host;
            using var query = world.Query().With<RfMover>().IncludeDisabled().Build();
            var order = new List<int>();
            Probe Add(Entity entity, int id)
            {
                var probe = new Probe { Changed = on => order.Add(on ? id : -id) };
                return Behaviours.Attach(world, entity, probe);
            }

            var first = Add(host, 1);
            Add(other, 2);
            var removed = Add(host, 3);
            var disabled = Add(other, 4);
            Add(host, 5);
            order.Clear();
            first.Changed = on =>
            {
                order.Add(on ? 1 : -1);
                if (!on)
                {
                    Behaviours.Detach(removed);
                    disabled.Enabled = false;
                    Behaviours.Refresh(disabled);
                    Add(host, 6);
                }
                else
                {
                    first.Changed = null;
                    Add(host, 7).Enabled = false; // only the next refresh sees this change
                }
            };

            if (byQuery) query.SetEnabled(false); else world.SetEnabled(host, false);
            Expect.SequenceEqual(new[] { -1, -3, -4, -2, -5 }, order);
            order.Clear();
            if (byQuery) query.SetEnabled(true); else world.SetEnabled(host, true);
            Expect.SequenceEqual(new[] { 1, 7, 2, 5, 6 }, order);
            order.Clear();
            world.SetEnabled(host, true);
            Expect.SequenceEqual(new[] { -7 }, order);
        }

        [Test]
        public void SetEnabledSkipsOtherHostsAndFollowsReattachment()
        {
            var world = TestRun.World;
            var host = world.Create();
            var other = world.Create();
            var probe = Behaviours.Attach(world, host, new Probe());
            probe.HostReads = 0;
            world.SetEnabled(other, false);
            Expect.Equal(0, probe.HostReads);
            Behaviours.Detach(probe);
            Behaviours.Attach(world, other, probe);
            Expect.Null(Behaviours.Get<Probe>(world, host));
            probe.Enables = 0;
            var before = ThreadAllocations.StartEmpty();
            world.SetEnabled(other, true);
            long bytes = before.Bytes;
            Expect.Equal(0L, bytes);
            Expect.Equal(1, probe.Enables);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static (WeakReference Unloaded, WeakReference Ended) RemoveOwners()
        {
            var world = TestRun.World;
            var host = world.Create();
            var unit = new Unit("unload");
            AwaitProbe old;
            using (new RunsAs(unit)) old = Behaviours.Attach(world, host, new AwaitProbe());
            var kept = Behaviours.Attach(world, host, new AwaitProbe());
            Behaviours.ClearUnit(unit);
            Expect.Same(kept, Behaviours.Get<AwaitProbe>(world, host));
            world.SetEnabled(host, false);
            Expect.Equal(1, kept.Disabled);

            using var other = World.CreateWorld();
            var ended = Behaviours.Attach(other, other.Create(), new AwaitProbe());
            return (new WeakReference(old), new WeakReference(ended));
        }

        [Test]
        public void UnloadingAUnitAndEndingAWorldLeaveNoReferences()
        {
            var removed = RemoveOwners();
            GC.Collect();
            Expect.False(removed.Unloaded.IsAlive);
            Expect.False(removed.Ended.IsAlive);
        }

        [TestCase(1)]
        [TestCase(1000)]
        public void SetEnabledAllocatesNothing(int count)
        {
            var world = TestRun.World;
            var host = world.Create();
            var probe = Behaviours.Attach(world, host, new AwaitProbe());
            for (int i = 1; i < count; ++i) Behaviours.Attach(world, world.Create(), new AwaitProbe());
            world.SetEnabled(host, false);
            world.SetEnabled(host, true);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; ++i) world.SetEnabled(host, (i & 1) != 0);
            long bytes = before.Bytes;
            Expect.Equal(0L, bytes);
            Expect.Equal(501, probe.Disabled);
        }

        [Test]
        public void QuerySetEnabledReusesAnUnchangedList()
        {
            var world = TestRun.World;
            var probe = Behaviours.Attach(world, world.Create<RfMover>(), new AwaitProbe());
            using var query = world.Query().With<RfMover>().IncludeDisabled().Build();
            query.SetEnabled(false);
            query.SetEnabled(true);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; ++i) query.SetEnabled((i & 1) != 0);
            long bytes = before.Bytes;
            Expect.Equal(0L, bytes);
            Expect.Equal(501, probe.Disabled);
        }
    }

    public sealed class BehaviourRefreshCost
    {
        [TestCase(1)]
        [TestCase(10000)]
        public void SetEnabledWithBehavioursOnOtherEntities(int count)
        {
            var world = TestRun.World;
            var host = world.Create();
            for (int i = 0; i < count; ++i) Behaviours.Attach(world, world.Create(), new AwaitProbe());
            const int calls = 1000;
            var samples = new long[5];
            for (int i = 0; i < 100; ++i) world.SetEnabled(host, (i & 1) != 0);
            for (int round = 0; round < samples.Length; ++round)
            {
                long start = Stopwatch.GetTimestamp();
                for (int i = 0; i < calls; ++i) world.SetEnabled(host, (i & 1) != 0);
                samples[round] = Stopwatch.GetTimestamp() - start;
            }
            Array.Sort(samples);
            double ns = samples[samples.Length / 2] * 1e9 / Stopwatch.Frequency / calls;
            TestRun.WriteLine($"SetEnabled other={count} median ns/call={ns:F1}");
        }
    }

    public class RunnerPassingFilters
    {
        private sealed class FilteredMain : ISystem
        {
            public void Declare(SystemBuilder b) => b.Name("invalid-main").WithDisabled<RfStunned>();
            public void OnUpdate(ref SystemContext ctx) { }
        }

        [Test]
        public unsafe void MainSystemsRefuseRowFilters()
        {
            var setup = new GameSetup(TestRun.Simulation.Handle, false, Jage.Hosting.GameRunner.Current!);
            LogExpect.Message(Jage.Testing.Severity.Error, "invalid-main: query filters require a chunk system");
            Expect.Equal(uint.MaxValue, setup.Add(new FilteredMain()));
        }

        [Test]
        public void DeferredCopiesPreserveOffBitsAndSingletonsSkipThem()
        {
            using var world = World.CreateWorld();
            var source = world.Create<RfStunned>();
            world.SetComponentEnabled<RfStunned>(source, false);
            Expect.False(world.HasSingleton<RfStunned>());
            world.Commands.Instantiate(world, source);
            world.Playback();
            using var off = world.Query().WithDisabled<RfStunned>().Build();
            Expect.Equal(2L, off.EntityCount);
            world.SetComponentEnabled<RfStunned>(source, true);
            Expect.Equal(source, world.GetSingletonEntity<RfStunned>());
        }

        [Test]
        public void SharedFiltersReplaceOnlyTheirOwnBitPattern()
        {
            using var world = World.CreateWorld();
            var first = world.Create<RfMover>();
            var second = world.Create<RfMover>();
            world.SetShared(first, new RfWeight { Value = -0f });
            world.SetShared(second, new RfWeight { Value = 0f });
            world.SetShared(first, new RfTeam { Id = 1 });
            world.SetShared(second, new RfTeam { Id = 1 });
            using var q = world.Query().WithShared(new RfWeight { Value = -0f }).Build();
            q.SetSharedFilter(new RfTeam { Id = 1 });
            Expect.Equal(first, q.Single());
            q.SetSharedFilter(new RfWeight { Value = 0f });
            Expect.Equal(second, q.Single());
        }

        // the system turns the bit off and on again across steps; a query that needs it on sees the row every second step
        [FrameTest]
        public IEnumerator AScheduledSystemTogglesBothWays()
        {
            var world = TestRun.World;
            var e = world.Create<RfMover, RfStunned>();
            using var on = world.Query<RfMover, RfStunned>();
            yield return null;
            Expect.False(world.IsComponentEnabled<RfStunned>(e));
            Expect.Equal(0L, on.EntityCount);
            yield return null;
            Expect.True(world.IsComponentEnabled<RfStunned>(e));
            Expect.Equal(1L, on.EntityCount);
            Expect.Equal(1f, world.Read<RfMover>(e).X);
            world.SetEnabled(e, false);
            yield return null;
            Expect.True(world.IsComponentEnabled<RfStunned>(e));
        }

        [Test]
        public void AToggleMovesNothingAndQueriesSkipTheRow()
        {
            using var world = World.CreateWorld();
            var a = world.Create<RfMover, RfStunned>();
            var b = world.Create<RfMover, RfStunned>();
            ulong before = world.Hash;
            world.SetComponentEnabled<RfStunned>(a, false);
            Expect.False(world.IsComponentEnabled<RfStunned>(a));
            Expect.True(world.IsComponentEnabled<RfStunned>(b));
            Expect.NotEqual(before, world.Hash);
            using var on = world.Query<RfMover, RfStunned>();
            using var off = world.Query().With<RfMover>().WithDisabled<RfStunned>().Build();
            using var both = world.Query().WithPresent<RfStunned>().Build();
            Expect.Equal(1L, on.EntityCount);
            Expect.Equal(b, on.Single());
            Expect.Equal(a, off.Single());
            Expect.Equal(2L, both.EntityCount);
            int rows = 0;
            foreach (var r in on.Rows<RfMover>()) { rows++; Expect.Equal(b, r.Entity); }
            Expect.Equal(1, rows);
            foreach (var c in both.Chunks) { Expect.False(c.IsComponentEnabled<RfStunned>(0)); c.SetComponentEnabled<RfStunned>(0, true); }
            Expect.Equal(2L, on.EntityCount);
            world.Commands.SetComponentEnabled<RfStunned>(b, false);
            world.Playback();
            Expect.Equal(a, on.Single());
        }

        [Test]
        public void SharedValuesPartitionAndFilter()
        {
            using var world = World.CreateWorld();
            var red = new RfTeam { Id = 7, Squad = 1 };
            var blue = new RfTeam { Id = 9, Squad = 2 };
            for (int i = 0; i < 10; i++) world.SetShared(world.Create<RfMover>(), i % 2 == 0 ? red : blue);
            var x = world.Create<RfMover>();
            Expect.False(world.HasShared<RfTeam>(x));
            world.SetShared(x, blue);
            Expect.Equal((ushort)9, world.GetShared<RfTeam>(x).Id);
            Expect.Equal((byte)2, world.GetShared<RfTeam>(x).Squad);
            using var reds = world.Query().With<RfMover>().WithShared(red).Build();
            using var teams = world.Query().With<RfMover>().WithSharedType<RfTeam>().Build();
            Expect.Equal(5L, reds.EntityCount);
            Expect.Equal(11L, teams.EntityCount);
            foreach (var c in reds.Chunks) Expect.Equal((ushort)7, c.GetShared<RfTeam>().Id);
            reds.SetSharedFilter(blue);
            Expect.Equal(6L, reds.EntityCount);
            world.Commands.RemoveShared<RfTeam>(x);
            world.Playback();
            Expect.False(world.TryGetShared<RfTeam>(x, out _));
            Expect.Equal(5L, reds.EntityCount);
            Expect.Equal(RfTeam.Pack(red), RfTeam.Pack(RfTeam.Unpack(RfTeam.Pack(red))));
        }

        [Test]
        public void QueryOperationsCountEnableAndDestroy()
        {
            using var world = World.CreateWorld();
            for (int i = 0; i < 300; i++) world.Create<RfMover, RfStunned>();
            using var stunned = world.Query<RfStunned>();
            using var every = world.Query().WithPresent<RfStunned>().Build();
            Expect.True(stunned.Any);
            Expect.Equal(300L, every.SetComponentEnabled<RfStunned>(false));
            Expect.True(stunned.IsEmpty);
            var host = world.Create<RfMover, RfStunned>();
            var probe = Behaviours.Attach(world, host, new AwaitProbe());
            every.SetEnabled(false);
            Expect.Equal(1, probe.Disabled);
            Behaviours.Release(probe);
            world.Destroy(host);
            Expect.Equal(0L, every.EntityCount);
            using var all = world.Query().WithPresent<RfStunned>().IncludeDisabled().Build();
            all.SetEnabled(true);
            Expect.Equal(300L, every.EntityCount);
            Expect.Equal(300L, all.DestroyEntities());
            Expect.Equal(0L, world.EntityCount);
        }
    }
}
