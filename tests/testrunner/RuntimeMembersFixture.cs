using System;
using System.Runtime.CompilerServices;
using Jage;
using Jage.Collections;
#if JAGE_ENGINE_SERVICES
using Jage.Rendering;
#endif
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfLargeText")] public partial struct RfLargeText { public FixedString4096Bytes Text; }
    [Component("RfDependencyValue")] public partial struct RfDependencyValue { public int Value; public int Joined; }
    [Component("RfDependencyObserved")] public partial struct RfDependencyObserved { public int Joined; }

    public sealed unsafe class RfDependencyWriter : IChunkSystem
    {
        private struct Fill : IJobParallelFor
        {
            public RfDependencyValue* Values;
            public int Joined;
            public void Execute(int i) { Values[i].Value = i + 7; Values[i].Joined = Joined; }
        }
        public void Declare(SystemBuilder b) => b.Name("rf-dependency-writer").Order(10).Write<RfDependencyValue>();
        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var values = chunk.Get<RfDependencyValue>();
            fixed (RfDependencyValue* p = values)
            {
                var job = new Fill { Values = p, Joined = ctx.Dependency.IsDone ? 1 : 0 };
                Jobs.ParallelFor(ref job, chunk.Count, 1);
            }
        }
    }

    public sealed class RfDependencyReader : IChunkSystem
    {
        public void Declare(SystemBuilder b) => b.Name("rf-dependency-reader").Order(11).Read<RfDependencyValue>().Write<RfDependencyObserved>();
        public void Execute(ref SystemContext ctx, in Chunk chunk)
        {
            var values = chunk.Read<RfDependencyValue>();
            var observed = chunk.Get<RfDependencyObserved>();
            for (int i = 0, rows = chunk.Count; i < rows; ++i)
                observed[i].Joined = ctx.Dependency.IsDone && values[i].Joined == 1 && values[i].Value == i + 7 ? 1 : 0;
        }
    }

    public sealed class RfDependencyMain : ISystem
    {
        public JobCounter Completion;
        public int Joined;
        private Query _query;
        public void Declare(SystemBuilder b) => b.Name("rf-dependency-main").Order(12).Read<RfDependencyObserved>();
        public void OnCreate(World world) => _query = world.Query<RfDependencyObserved>();
        public void OnUpdate(ref SystemContext ctx)
        {
            Completion = ctx.Dependency;
            Joined = 0;
            foreach (var chunk in _query.Chunks)
                foreach (var value in chunk.Read<RfDependencyObserved>()) Joined += value.Joined;
        }
        public void OnDestroy() => _query.Dispose();
    }

    public class RunnerPassingRuntimeMembers
    {
        [Test]
        public void MissingColumnsLeaveTheChunkCountIntact()
        {
            var world = TestRun.World;
            world.Create<RfDependencyValue>();
            using var query = world.Query<RfDependencyValue>();
            int rows = 0;
            foreach (var chunk in query.Chunks)
            {
                Expect.True(chunk.Read<RfDependencyObserved>().IsEmpty);
                Expect.True(chunk.Get<RfDependencyObserved>().IsEmpty);
                Expect.Equal(chunk.Count, chunk.Read<RfDependencyValue>().Length);
                rows += chunk.Count;
            }
            Expect.Equal(1, rows);
        }

#if JAGE_ENGINE_SERVICES
        [Test]
        public void ObjectWhyReadsItsOwnAnswer()
        {
            using var sent = new System.IO.StringWriter();
            using var reply = new System.IO.StringReader("{\"method\":\"note\"}\n{\"id\":7,\"result\":{\"content\":[{\"text\":\"{\\\"state\\\":\\\"pending\\\"}\"}]}}");
            var answer = ObjectWhy.AskAsync(sent, reply, 7, "aaaaab", "click", "start\"here").GetAwaiter().GetResult();
            using var call = System.Text.Json.JsonDocument.Parse(sent.ToString());
            var args = call.RootElement.GetProperty("params");
            Expect.True(args.GetProperty("name").GetString() == "object.why");
            Expect.True(args.GetProperty("arguments").GetProperty("element").GetString() == "start\"here");
            Expect.True(answer.GetProperty("state").GetString() == "pending");
            var closed = ObjectWhy.AskAsync(sent, reply, 8, "aaaaab", "move").GetAwaiter().GetResult();
            Expect.True(closed.GetProperty("state").GetString() == "error");
        }

        [Test]
        public void TerrainLayerRequiresAResidentTable()
        {
            Expect.False(TerrainLayer.TryGet(-1, out _));
            Expect.False(TerrainLayer.TryGet(255, out _));
            Expect.False(TerrainLayer.TryGet(0, out _));
        }
#endif

        private const string Text = "a\0\u00e9\U0001f642";
        private static void Equality<T>(T value, T different) where T : struct,
            IEquatable<FixedString32Bytes>, IEquatable<FixedString64Bytes>, IEquatable<FixedString128Bytes>,
            IEquatable<FixedString512Bytes>, IEquatable<FixedString4096Bytes>, IEquatable<string>
        {
            Expect.True(value.Equals(new FixedString32Bytes(Text)) && value.Equals(new FixedString64Bytes(Text)) &&
                value.Equals(new FixedString128Bytes(Text)) && value.Equals(new FixedString512Bytes(Text)) && value.Equals(new FixedString4096Bytes(Text)));
            Expect.False(different.Equals(new FixedString32Bytes(Text)) || different.Equals(new FixedString64Bytes(Text)) ||
                different.Equals(new FixedString128Bytes(Text)) || different.Equals(new FixedString512Bytes(Text)) || different.Equals(new FixedString4096Bytes(Text)));
            Expect.True(value.Equals(Text));
            Expect.False(value.Equals((string?)null) || value.Equals(Text + "x"));
            object boxed = value;
            foreach (object other in new object[] { new FixedString32Bytes(Text), new FixedString64Bytes(Text),
                new FixedString128Bytes(Text), new FixedString512Bytes(Text), new FixedString4096Bytes(Text), Text })
            {
                Expect.True(boxed.Equals(other));
                Expect.Equal(boxed.GetHashCode(), other.GetHashCode());
            }
            Expect.False(boxed.Equals(null) || boxed.Equals(7));
        }

        [Test] public void FixedString32Equality() => Equality(new FixedString32Bytes(Text), new FixedString32Bytes("x"));
        [Test] public void FixedString64Equality() => Equality(new FixedString64Bytes(Text), new FixedString64Bytes("x"));
        [Test] public void FixedString128Equality() => Equality(new FixedString128Bytes(Text), new FixedString128Bytes("x"));
        [Test] public void FixedString512Equality() => Equality(new FixedString512Bytes(Text), new FixedString512Bytes("x"));
        [Test] public void FixedString4096Equality() => Equality(new FixedString4096Bytes(Text), new FixedString4096Bytes("x"));

        [Test]
        public void FixedStringOperatorsAcrossSizesAndStrings()
        {
            var a = new FixedString32Bytes(Text);
            var b = new FixedString64Bytes(Text);
            var c = new FixedString128Bytes(Text);
            var d = new FixedString512Bytes(Text);
            var e = new FixedString4096Bytes(Text);
            Expect.True(a == b && b == a && a == c && c == a && a == d && d == a && a == e && e == a &&
                b == c && c == b && b == d && d == b && b == e && e == b && c == d && d == c && c == e && e == c && d == e && e == d);
            Expect.True(a == Text && Text == a && b == Text && Text == b && c == Text && Text == c && d == Text && Text == d && e == Text && Text == e);
            Expect.True(a != "x" && "x" != a && b != "x" && "x" != b && c != "x" && "x" != c && d != "x" && "x" != d && e != "x" && "x" != e);
            Expect.True(default(FixedString32Bytes) == default(FixedString4096Bytes));
            Expect.Equal(default(FixedString32Bytes).GetHashCode(), default(FixedString4096Bytes).GetHashCode());
        }

        [Test]
        public unsafe void FixedString4096Uses4094Utf8BytesAndRegistersItsLayout()
        {
            Expect.Equal(4096, sizeof(FixedString4096Bytes));
            Expect.True(Schema<RfLargeText>.LayoutMatches);
            var text = new FixedString4096Bytes(new string('a', 4092) + "\u00e9");
            Expect.Equal(4094, text.Length);
            Expect.False(text.Append('x'));
            Expect.Throws<ArgumentException>(() => new FixedString4096Bytes(new string('x', 4095)));
            text.SetTruncated(new string('x', 4093) + "\U0001f642");
            Expect.Equal(4093, text.Length);
            text.Length = 1;
            text.Length = 2;
            Expect.Equal(0, text[1]);
            text[1] = (byte)'y';
            var e = TestRun.World.Create<RfLargeText>();
            TestRun.World.Set(e, new RfLargeText { Text = text });
            Expect.True(TestRun.World.Read<RfLargeText>(e).Text == "xy");
            Expect.False(RuntimeHelpers.IsReferenceOrContainsReferences<FixedString4096Bytes>());
        }

        [Test]
        public void ReinterpretSharesBytesAndLifetimeAndChecksItsSize()
        {
            var source = new NativeArray<uint>(2, Allocator.Persistent);
            var copy = source;
            var words = source.Reinterpret<ushort>();
            Expect.Equal(4, words.Length);
            source[0] = 0x11223344;
            Expect.Equal(0x3344, words[0]);
            words[1] = 0x5566;
            Expect.Equal(0x55663344u, source[0]);
            var sub = source.GetSubArray(1, 1).Reinterpret<byte>();
            sub[0] = 0x77;
            Expect.Equal(0x77u, source[1]);
            var releasedView = source.Reinterpret<byte>();
            releasedView.Dispose();
            Expect.True(source.IsCreated);
            using var odd = new NativeArray<byte>(3, Allocator.Persistent);
            Expect.Throws<ArgumentException>(() => odd.Reinterpret<ushort>());
            using var empty = new NativeArray<int>(0, Allocator.Persistent);
            Expect.True(empty.Reinterpret<double>().IsCreated);
            Expect.Equal(0, empty.Reinterpret<double>().Length);
            var stale = source.GetSubArray(0, 1);
            var shifted = source.Reinterpret<byte>().GetSubArray(1, 4);
            Expect.Throws<ArgumentException>(() => shifted.Reinterpret<uint>());
            source.Dispose();
            Expect.Throws<ObjectDisposedException>(() => { _ = source.AsSpan(); });
            Expect.False(words.IsCreated || sub.IsCreated || copy.IsCreated || stale.IsCreated);
            Expect.Throws<ObjectDisposedException>(() => { _ = words[0]; });
            Expect.Throws<ObjectDisposedException>(() => { _ = sub.AsSpan(); });
            Expect.Throws<ObjectDisposedException>(() => copy.Reinterpret<byte>());
            copy.Dispose();
            words.Dispose();
            sub.Dispose();
            var reused = new NativeArray<uint>(2, Allocator.Persistent);
            Expect.True(reused.IsCreated && !stale.IsCreated);
            reused.Dispose();
            var temp = new NativeArray<int>(1, Allocator.Temp);
            var tempView = temp.Reinterpret<byte>();
            TempArena.Reset();
            Expect.False(temp.IsCreated || tempView.IsCreated);
            Expect.Throws<ObjectDisposedException>(() => { _ = tempView[0]; });
            Jobs.Schedule(new TempInJob()).Wait();
            Expect.Equal(4, TempInJob.LengthInJob);
            Expect.False(TempInJob.View.IsCreated);
            Expect.Throws<ObjectDisposedException>(() => { _ = TempInJob.View[0]; });
            Expect.False(RuntimeHelpers.IsReferenceOrContainsReferences<NativeArray<int>>());
        }

        private struct TempInJob : IJob
        {
            public static NativeArray<byte> View;
            public static int LengthInJob;
            public void Execute()
            {
                View = new NativeArray<int>(1, Allocator.Temp).Reinterpret<byte>();
                LengthInJob = View.IsCreated ? View.Length : -1;
            }
        }

        private static uint Bits(float value) => BitConverter.SingleToUInt32Bits(value);

        [Test]
        public void ColorAdditionPinsEachCppFloatSum()
        {
            var c = new Color(0.5f, -2, 8, 0.25f) + new Color(0.25f, 0.5f, -4, 0.5f);
            Expect.SequenceEqual(new uint[] { 0x3f400000, 0xbfc00000, 0x40800000, 0x3f400000 }, new[] { Bits(c.r), Bits(c.g), Bits(c.b), Bits(c.a) });
        }

        [Test]
        public void ColorSubtractionPinsEachCppFloatDifference()
        {
            var c = new Color(0.5f, -2, 8, 0.25f) - new Color(0.25f, 0.5f, -4, 0.5f);
            Expect.SequenceEqual(new uint[] { 0x3e800000, 0xc0200000, 0x41400000, 0xbe800000 }, new[] { Bits(c.r), Bits(c.g), Bits(c.b), Bits(c.a) });
        }

        [Test]
        public void IsFiniteClassifiesScalarsAndEachVectorComponent()
        {
            float finite = BitConverter.UInt32BitsToSingle(0x7f7fffff), nan = BitConverter.UInt32BitsToSingle(0x7fc12345);
            double max = BitConverter.UInt64BitsToDouble(0x7fefffffffffffff), dn = BitConverter.UInt64BitsToDouble(0x7ff8000000000123);
            Expect.True(Maths.IsFinite(finite) && Maths.IsFinite(max) && Maths.IsFinite(-0f) && Maths.IsFinite(float.Epsilon));
            Expect.False(Maths.IsFinite(nan) || Maths.IsFinite(dn) || Maths.IsFinite(float.PositiveInfinity) || Maths.IsFinite(double.NegativeInfinity));
            var a = Maths.IsFinite(new Vec2(finite, nan));
            var b = Maths.IsFinite(new Vec3(nan, -0f, float.PositiveInfinity));
            var c = Maths.IsFinite(new Vec4(float.NegativeInfinity, finite, nan, float.Epsilon));
            var d = Maths.IsFinite(new Vec2d(dn, max));
            var e = Maths.IsFinite(new Vec3d(double.NegativeInfinity, max, dn));
            Expect.True(a.x && !a.y && !b.x && b.y && !b.z && !c.x && c.y && !c.z && c.w && !d.x && d.y && !e.x && e.y && !e.z);
        }

        [Test]
        public void Vec4AbsClearsTheSignBitIncludingZeroAndNan()
        {
            var v = Maths.Abs(new Vec4(BitConverter.UInt32BitsToSingle(0x80000000), -2.5f,
                float.NegativeInfinity, BitConverter.UInt32BitsToSingle(0xffc12345)));
            Expect.SequenceEqual(new uint[] { 0, 0x40200000, 0x7f800000, 0x7fc12345 }, new[] { Bits(v.x), Bits(v.y), Bits(v.z), Bits(v.w) });
        }

        [Test]
        public void Mat3QuaternionUsesTheCppColumnFormulaWithoutNormalizing()
        {
            var m = new Mat3(new Quat(0.25f, -0.5f, 0.75f, 0.125f));
            Expect.SequenceEqual(new uint[] { 0xbf200000, 0xbd800000, 0x3f000000, 0xbee00000, 0xbe800000, 0xbf300000, 0x3e800000, 0xbf500000, 0x3ec00000 },
                new[] { Bits(m.c0.x), Bits(m.c0.y), Bits(m.c0.z), Bits(m.c1.x), Bits(m.c1.y), Bits(m.c1.z), Bits(m.c2.x), Bits(m.c2.y), Bits(m.c2.z) });
            float tiny = BitConverter.UInt32BitsToSingle(0x1a000000);
            var underflow = new Mat3(new Quat(tiny, tiny, 0, 0));
            Expect.Equal(0u, Bits(underflow.c0.y));
            Expect.Equal(Mat3.Identity, new Mat3(new Quat(0, 0, 0, 0)));
        }

        [Test]
        public void DependencyIsJoinedBeforeAReaderAndTheMainCallback()
        {
            var observer = (RfDependencyMain)SystemGroups.Find(TestRun.World, typeof(RfDependencyMain))!.System!;
            for (int i = 0; i < 1100; ++i) TestRun.World.Create<RfDependencyValue, RfDependencyObserved>();
            TestRun.Simulation.Run(1);
            Expect.Equal(1100, observer.Joined);
            Expect.True(observer.Completion.IsDone);
            var combined = JobCounter.Combine(observer.Completion, default);
            combined.Wait();
            Expect.True(combined.IsDone);
        }
    }
}
