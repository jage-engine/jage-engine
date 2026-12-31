using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfTally")]
    public partial struct RfTally
    {
        public int Gold;
        [NotSaved] public int TicksAlive;
    }

    [Component("RfScratch"), NotSaved]
    public partial struct RfScratch
    {
        public float Helm;
    }

    public class RunnerPassingSaveMarks
    {
        [Test]
        public void SaveRecordsLeaveOutMarkedFieldsAndComponents()
        {
            using var world = World.CreateWorld();
            Entity source = world.Create<RfTally, RfScratch>();
            world.Get<RfTally>(source) = new RfTally { Gold = 5, TicksAlive = 40 };
            world.Get<RfScratch>(source).Helm = 0.25f;
            string record = SaveRecords.Capture(world, source);
            Expect.Contains("RfTally", record);
            Expect.Contains("Gold", record);
            Expect.NotContains("TicksAlive", record);
            Expect.NotContains("RfScratch", record);

            Entity held = world.Create<RfTally>();
            world.Get<RfTally>(held) = new RfTally { Gold = 1, TicksAlive = 99 };
            Expect.True(SaveRecords.Apply(world, held, record));
            Expect.Equal(5, world.Read<RfTally>(held).Gold);
            Expect.Equal(99, world.Read<RfTally>(held).TicksAlive);
            Expect.False(world.Has<RfScratch>(held));

            Entity keeper = world.Create<RfScratch>();
            world.Get<RfScratch>(keeper).Helm = 0.75f;
            Expect.True(SaveRecords.Apply(world, keeper, record));
            Expect.Equal(5, world.Read<RfTally>(keeper).Gold);
            Expect.Equal(0, world.Read<RfTally>(keeper).TicksAlive);
            Expect.Equal(0.75f, world.Read<RfScratch>(keeper).Helm);
        }
    }
}
