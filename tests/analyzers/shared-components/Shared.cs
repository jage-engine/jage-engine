using Jage;

namespace Sample
{
    [SharedComponent] public partial struct AutoValue { public int Id { get; set; } }
    [SharedComponent, System.Runtime.InteropServices.StructLayout(System.Runtime.InteropServices.LayoutKind.Explicit)]
    public partial struct ExplicitValue { [System.Runtime.InteropServices.FieldOffset(0)] public int Id; }
    [SharedComponent] public struct MissingPartial { public int Id; }
    [SharedComponent] public partial struct TooWide { public long A; public int B; }
    [SharedComponent] public partial struct HoldsText { public string Name; }
    [SharedComponent] public partial struct HoldsVector { public Vec3 At; }
    [SharedComponent] public partial struct FitsEight { public int A; public ushort B; public byte C; public bool D; }
    [SharedComponent] public partial struct HoldsEntity { public Entity Target; }
}
