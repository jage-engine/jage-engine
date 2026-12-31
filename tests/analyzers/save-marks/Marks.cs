using Jage;

namespace Sample
{
    [SchemaStruct, CarryOnHandover] public partial struct BadCarry { public int A; }
    [SchemaStruct, NotSaved] public partial struct OnSchemaStruct { public int A; }
    [Event("OnEvent")] public partial struct OnEvent { public int A; [NotSaved] public int Tick; }
    [SharedComponent, NotSaved] public partial struct OnShared { public int A; }
    public struct OnPlain { [NotSaved] public int First, Second; }
    [NotSaved] public record struct OnRecord(int A);
    [Component("OnStaticField")] public partial struct OnStaticField { public int A; [NotSaved] public static int Count; }
    [Component("OnComponent"), NotSaved] public partial struct OnComponent { public int A; }
    [Component("OnComponentField")] public partial struct OnComponentField { public int A; [NotSaved] public int Ticks; }
}
