using Jage;
using Jage.Collections;

namespace TelemetryFieldSample
{
    [SchemaEnum("AliasResult")]
    public enum AliasResult : byte { Ok = 0, Success = 0, Failed = 1 }

    [SchemaStruct("NestedDetail", 2)]
    public partial struct NestedDetail { public int score; }

    [SchemaStruct("NestedBufHolder", 1)]
    public partial struct NestedBufHolder { public Buffer<int> raw; }

    [TelemetryEvent("BadBufferEvent", 1)]
    public partial struct BadBufferEvent { public Buffer<int> items; }

    [TelemetryEvent("BadNestedBufferEvent", 1)]
    public partial struct BadNestedBufferEvent { public NestedBufHolder nested; }

    [TelemetryEvent("GoodRichEvent", 1)]
    public partial struct GoodRichEvent
    {
        public Entity actor;
        public EntityRef target;
        public AssetRef asset;
        public FixedList<int, FixedStorage60> scores;
        public FixedString64Bytes note;
        public AliasResult result;
        public NestedDetail detail;
    }
}
