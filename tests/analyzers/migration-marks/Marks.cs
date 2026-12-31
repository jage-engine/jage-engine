using System.Text.Json.Nodes;
using Jage;

namespace Sample
{
    [SchemaStruct("OnSchemaStruct", 2)] public partial struct OnSchemaStruct { public int A; }
    [Event("OnEvent", 2)] public partial struct OnEvent { public int A; }
    [SharedComponent("OnShared")] public partial struct OnShared { public int A; }
    public struct OnPlain { public int A; }

    [Component("FromZeroComp", 2)] public partial struct FromZeroComp { public int A; }
    [Component("AtV1Comp")] public partial struct AtV1Comp { public int A; }
    [Component("AtVersionComp", 2)] public partial struct AtVersionComp { public int A; }
    [Component("AboveVersionComp", 2)] public partial struct AboveVersionComp { public int A; }
    [Component("DupComp", 2)] public partial struct DupComp { public int A; }
    [Component("GappedMid", 4)] public partial struct GappedMid { public int A; }
    [Component("GappedTail", 3)] public partial struct GappedTail { public int A; }
    [Component("GappedHead", 3)] public partial struct GappedHead { public int A; }
    [Component("SigComp", 2)] public partial struct SigComp { public int A; }

    [Component("GoodV2", 2)] public partial struct GoodV2 { public int A; }
    [Component("GoodV3", 3)] public partial struct GoodV3 { public int A; }
    [Component("NoStepsV2", 2)] public partial struct NoStepsV2 { public int A; }

    public static class Migrations
    {
        [Migration(typeof(OnSchemaStruct), 1)] public static void MigrateSchemaStruct(JsonObject o) { }
        [Migration(typeof(OnEvent), 1)] public static void MigrateEvent(JsonObject o) { }
        [Migration(typeof(OnShared), 1)] public static void MigrateShared(JsonObject o) { }
        [Migration(typeof(OnPlain), 1)] public static void MigratePlain(JsonObject o) { }

        [Migration(typeof(FromZeroComp), 0)] public static void MigrateZero(JsonObject o) { }
        [Migration(typeof(AtV1Comp), 1)] public static void MigrateAtV1(JsonObject o) { }
        [Migration(typeof(AtVersionComp), 2)] public static void MigrateAtVersion(JsonObject o) { }
        [Migration(typeof(AboveVersionComp), 3)] public static void MigrateAboveVersion(JsonObject o) { }

        [Migration(typeof(DupComp), 1)] public static void DupFirst(JsonObject o) { }
        [Migration(typeof(DupComp), 1)] public static void DupSecond(JsonObject o) { }

        [Migration(typeof(GappedMid), 1)] public static void GappedMidFrom1(JsonObject o) { }
        [Migration(typeof(GappedMid), 3)] public static void GappedMidFrom3(JsonObject o) { }

        [Migration(typeof(GappedTail), 1)] public static void GappedTailFrom1(JsonObject o) { }

        [Migration(typeof(GappedHead), 2)] public static void GappedHeadFrom2(JsonObject o) { }

        [Migration(typeof(SigComp), 1)] public static void BadSig(int x) { }
        [Migration(typeof(SigComp), 1)] private static void PrivateStep(JsonObject o) { }

        [Migration(typeof(GoodV2), 1)] public static void GoodV2From1(JsonObject o) { }
        [Migration(typeof(GoodV3), 1)] public static void GoodV3From1(JsonObject o) { }
        [Migration(typeof(GoodV3), 2)] public static void GoodV3From2(JsonObject o) { }
    }
}
