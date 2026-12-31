using System.Text.Json.Nodes;
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfMigratedCounter", version: 2)]
    public partial struct RfMigratedCounter
    {
        public int value;
    }

    public static class RfMigrations
    {
        [Migration(typeof(RfMigratedCounter), 1)]
        public static void MigrateFrom1(JsonObject o)
        {
            int raw = o["legacy"]?.GetValue<int>() ?? 0;
            o.Remove("legacy");
            o["value"] = raw * 2;
        }
    }

    public class RunnerPassingMigration
    {
        [Test]
        public void TestAssemblyMigrationRegistersAndRuns()
        {
            using var world = World.CreateWorld();
            Entity e = world.Create();
            const string v1 = "{\"format\":\"jage-save\",\"version\":1,\"key\":\"test/mig\",\"prefab\":\"\",\"stable\":\"0\",\"saved\":0,\"build\":\"\",\"components\":[{\"type\":\"RfMigratedCounter\",\"v\":1,\"value\":{\"legacy\":21}}]}";
            Expect.True(SaveRecords.Apply(world, e, v1));
            Expect.Equal(42, world.Read<RfMigratedCounter>(e).value);
        }
    }
}
