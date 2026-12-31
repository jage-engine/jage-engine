using Jage;
using Jage.Collections;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfPosts")]
    public partial struct RfPosts
    {
        public FixedString32Bytes Name;
        public FixedString64Bytes Motto;
        public FixedString128Bytes Line;
        public FixedString512Bytes Post;
        public FixedString4096Bytes Charter;
    }

    public class RunnerPassingSaveFixedText
    {
        private static string Full(int bytes, string unit)
        {
            var s = new System.Text.StringBuilder();
            while (System.Text.Encoding.UTF8.GetByteCount(s.ToString() + unit) <= bytes) s.Append(unit);
            return s.ToString();
        }

        private static void RoundTrip(string name, string motto, string line, string post, string charter)
        {
            using var world = World.CreateWorld();
            Entity source = world.Create<RfPosts>();
            world.Get<RfPosts>(source) = new RfPosts
            {
                Name = new FixedString32Bytes(name), Motto = new FixedString64Bytes(motto), Line = new FixedString128Bytes(line),
                Post = new FixedString512Bytes(post), Charter = new FixedString4096Bytes(charter),
            };
            string record = SaveRecords.Capture(world, source);
            Expect.NotContains("\"bytes\"", record);
            Entity back = world.Create<RfPosts>();
            Expect.True(SaveRecords.Apply(world, back, record));
            RfPosts p = world.Read<RfPosts>(back);
            Expect.Equal(name, p.Name.ToString());
            Expect.Equal(motto, p.Motto.ToString());
            Expect.Equal(line, p.Line.ToString());
            Expect.Equal(post, p.Post.ToString());
            Expect.Equal(charter, p.Charter.ToString());
        }

        [Test]
        public void FixedTextIsStoredAsItsTextAndReadsBack()
        {
            RoundTrip("", "", "", "", "");
            RoundTrip("Iron Gulls", "Ships first", "We sail at dawn", "Meeting at the quay", "Rule 1: share the loot");
            RoundTrip("Möwe ü", "海賊の旗", "Ελλάδα 🏴‍☠️", "Ünïcödé ✓", "€ and ß");
            RoundTrip(Full(30, "a"), Full(62, "é"), Full(126, "海"), Full(510, "é"), Full(4094, "x"));
        }

        [Test]
        public void FixedTextStoredAsBytesStillReads()
        {
            using var world = World.CreateWorld();
            Entity e = world.Create<RfPosts>();
            var bytes = new System.Text.StringBuilder();
            for (int i = 0; i < 30; ++i) bytes.Append(i == 0 ? "" : ",").Append(i < 5 ? (int)"Gulls"[i] : 0);
            string record = "{\"format\":\"jage-save\",\"version\":1,\"key\":\"old\",\"prefab\":\"\",\"stable\":\"0\",\"saved\":0,\"build\":\"\",\"components\":[{\"type\":\"RfPosts\",\"v\":1,\"value\":{\"Name\":{\"length\":5,\"bytes\":[" + bytes + "]}}}]}";
            Expect.True(SaveRecords.Apply(world, e, record));
            Expect.Equal("Gulls", world.Read<RfPosts>(e).Name.ToString());
            string again = SaveRecords.Capture(world, e);
            Expect.Contains("\"Name\":\"Gulls\"", again.Replace(" ", "").Replace("\n", ""));
        }
    }
}
