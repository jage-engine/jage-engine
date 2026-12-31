using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfContentIdentity")]
    public partial struct RfContentIdentity
    {
        public ContentHash Asset;
        public ContentHash State;
        public Buffer<ContentHash> History;
    }

    public class RunnerPassingContentHash
    {
        [TestCase("", "e3b0c44298fc1c149afbf4c8996fb924")]
        [TestCase("abc", "ba7816bf8f01cfea414140de5dae2223")]
        [TestCase("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", "248d6a61d20638b8e5c026930c3e6039")]
        [TestCase("JAGE\0Gr\u00fc\u00dfe \U0001f30d", "fac0938129e4c72fc08b80934efa375e")]
        public void TextAndBytesMatchTheNativeVectors(string text, string hex)
        {
            ContentHash expected = ContentHash.Parse(hex);
            Expect.True(expected.IsValid);
            Expect.Equal(expected, ContentHash.Compute(text));
            byte[] bytes = Encoding.UTF8.GetBytes(text);
            Expect.Equal(expected, ContentHash.Compute(bytes));
            Expect.Equal(hex, ContentHash.Compute(bytes).ToString());
            using var stream = new ContentHashStream();
            Expect.True(stream.IsCreated);
            int split = Math.Min(1, bytes.Length);
            Expect.True(stream.Append(bytes.AsSpan(0, split)));
            Expect.Equal(ContentHash.Compute(bytes.AsSpan(0, split)), stream.Finish());
            Expect.True(stream.Append(bytes.AsSpan(split)));
            Expect.Equal(expected, stream.Finish());
            Expect.Equal(expected, stream.Finish());
            Expect.True(stream.Reset());
            Expect.Equal(ContentHash.Compute(""), stream.Finish());
            Expect.True(stream.Append(text));
            Expect.Equal(expected, stream.Finish());
        }

        [Test]
        public void BinaryBlocksAndLongUtf8UseTheSamePrefix()
        {
            byte[] bytes = new byte[256];
            for (int i = 0; i < bytes.Length; ++i) bytes[i] = (byte)i;
            ContentHash expected = ContentHash.Parse("40aff2e9d2d8922e47afd4648e696749");
            Expect.Equal(expected, ContentHash.Compute(bytes));
            using var stream = new ContentHashStream();
            Expect.True(stream.Append(bytes.AsSpan(0, 1)));
            Expect.True(stream.Append(bytes.AsSpan(1, 63)));
            Expect.True(stream.Append(ReadOnlySpan<byte>.Empty));
            Expect.True(stream.Append(bytes.AsSpan(64)));
            Expect.Equal(expected, stream.Finish());
            Expect.True(stream.Reset());
            Expect.True(stream.Append(new string('a', 1025)));
            Expect.Equal("4a82297889eb505cf6b5cbdf69977afa", stream.Finish().ToString());
            Expect.Equal(stream.Finish(), ContentHash.Compute(new string('a', 1025)));
            Expect.Equal(ContentHash.Compute(""), ContentHash.Compute((string?)null));
            stream.Dispose();
            stream.Dispose();
            Expect.False(stream.IsCreated);
            Expect.False(stream.Append(bytes));
            Expect.False(stream.Append("abc"));
            Expect.False(stream.Reset());
            Expect.Equal(ContentHash.Invalid, stream.Finish());
        }

        [Test]
        public void LayoutParsingAndFormattingKeepEveryBit()
        {
            Expect.Equal(16, Unsafe.SizeOf<ContentHash>());
            Expect.Equal(0L, Marshal.OffsetOf<ContentHash>(nameof(ContentHash.high)).ToInt64());
            Expect.Equal(8L, Marshal.OffsetOf<ContentHash>(nameof(ContentHash.low)).ToInt64());
            Expect.False(RuntimeHelpers.IsReferenceOrContainsReferences<ContentHash>());
            Expect.True(Schema<ContentHash>.LayoutMatches);
            Expect.Equal(ContentHash.TypeHash, TypeHashes.Of(typeof(ContentHash)));
            var value = new ContentHash(0x0123456789abcdefUL, 0xfedcba9876543210UL);
            Expect.Equal("0123456789abcdeffedcba9876543210", value.ToString());
            Expect.True(ContentHash.TryParse("0123456789ABCDEFFEDCBA9876543210", out var parsed));
            Expect.Equal(value, parsed);
            Expect.Equal(value, ContentHash.Parse(value.ToString().AsSpan()));
            Expect.True(ContentHash.TryParse("00000000000000000000000000000000", out var zero));
            Expect.False(zero.IsValid);
            Expect.Equal(default(ContentHash), ContentHash.Invalid);
            Expect.Equal(zero, ContentHash.Invalid);
            Expect.True(new ContentHash(0, 1).IsValid && new ContentHash(1, 0).IsValid);
            Expect.Equal("ffffffffffffffffffffffffffffffff", new ContentHash(ulong.MaxValue, ulong.MaxValue).ToString());
            Span<char> destination = stackalloc char[34];
            destination.Fill('!');
            Expect.True(value.TryFormat(destination, out int written));
            Expect.Equal(32, written);
            Expect.Equal(value.ToString(), new string(destination[..written]));
            Expect.Equal('!', destination[32]);
            destination.Fill('!');
            Expect.False(value.TryFormat(destination[..31], out written));
            Expect.Equal(0, written);
            Expect.Equal(new string('!', 34), new string(destination));
        }

        [TestCase((string?)null)]
        [TestCase("")]
        [TestCase("0123456789abcdeffedcba987654321")]
        [TestCase("0123456789abcdeffedcba98765432100")]
        [TestCase("0123456789abcdeffedcba987654321g")]
        [TestCase(" 123456789abcdeffedcba9876543210")]
        [TestCase("0123456789abcdeffedcba987654321\0")]
        [TestCase("0x23456789abcdeffedcba9876543210")]
        public void InvalidTextReturnsFalseAndClearsTheOutput(string? text)
        {
            Expect.False(ContentHash.TryParse(text, out var value));
            Expect.Equal(ContentHash.Invalid, value);
            Expect.False(ContentHash.TryParse(text.AsSpan(), out value));
            Expect.Equal(ContentHash.Invalid, value);
            Expect.Equal(ContentHash.Invalid, ContentHash.Parse(text));
        }

        [Test]
        public void GenericKeysAndByteSpansAllocateNoManagedMemory()
        {
            ContentHash a = new(0x7fffffffffffffffUL, ulong.MaxValue), b = new(0x8000000000000000UL, 0);
            ContentHash c = new(b.high, 1), d = new(b.high, 0x8000000000000000UL);
            Expect.True(a < b && a <= b && b > a && b >= a && b < c && c < d);
            Expect.True(b <= new ContentHash(b.high, b.low) && b >= new ContentHash(b.high, b.low));
            Expect.True(b == new ContentHash(b.high, b.low) && b != c);
            Expect.True(b != new ContentHash(b.high + 1, b.low));
            Expect.True(b.Equals((object)new ContentHash(b.high, b.low)));
            Expect.False(b.Equals(null) || b.Equals("hash"));
            var keys = new Dictionary<ContentHash, int> { [a] = 1, [b] = 2, [c] = 3, [d] = 4 };
            var sorted = new SortedDictionary<ContentHash, int> { [b] = 2, [a] = 1, [d] = 4, [c] = 3 };
            Expect.SequenceEqual(new[] { a, b, c, d }, sorted.Keys);
            Expect.Equal(b.GetHashCode(), new ContentHash(b.high, b.low).GetHashCode());
            Expect.Equal(437997199, ContentHash.Parse("ba7816bf8f01cfea414140de5dae2223").GetHashCode());
            byte[] bytes = Encoding.UTF8.GetBytes("abc");
            ContentHash computed = ContentHash.Compute(bytes);
            using var stream = new ContentHashStream();
            stream.Append(bytes);
            stream.Finish();
            int found = keys[b];
            int order = Comparer<ContentHash>.Default.Compare(a, b);
            bool equal = EqualityComparer<ContentHash>.Default.Equals(b, new ContentHash(b.high, b.low));
            Expect.AllocationFree(() =>
            {
                computed = ContentHash.Compute(bytes.AsSpan());
                found = keys[new ContentHash(b.high, b.low)];
                order = Comparer<ContentHash>.Default.Compare(a, b);
                equal = EqualityComparer<ContentHash>.Default.Equals(b, new ContentHash(b.high, b.low));
                stream.Reset();
                stream.Append(bytes.AsSpan());
                computed = stream.Finish();
            });
            Expect.Equal(ContentHash.Parse("ba7816bf8f01cfea414140de5dae2223"), computed);
            Expect.Equal(2, found);
            Expect.True(equal && order < 0);
        }

        [Test]
        public void SaveRecordsRoundTripNestedHashesAndBuffers()
        {
            using var world = World.CreateWorld();
            Entity source = world.Create<RfContentIdentity>();
            ContentHash asset = new(ulong.MaxValue, 0x8000000000000001UL);
            ContentHash state = ContentHash.Compute("abc");
            ref var value = ref world.Get<RfContentIdentity>(source);
            value.Asset = asset;
            value.State = state;
            value.History.Add(asset);
            value.History.Add(ContentHash.Invalid);
            string record = SaveRecords.Capture(world, source);
            Expect.Contains("RfContentIdentity", record);
            Entity restored = world.Create<RfContentIdentity>();
            Expect.True(SaveRecords.Apply(world, restored, record));
            ref readonly var back = ref world.Read<RfContentIdentity>(restored);
            Expect.Equal(asset, back.Asset);
            Expect.Equal(state, back.State);
            Expect.Equal(2, back.History.Length);
            Expect.Equal(asset, back.History[0]);
            Expect.Equal(ContentHash.Invalid, back.History[1]);
        }
    }
}
