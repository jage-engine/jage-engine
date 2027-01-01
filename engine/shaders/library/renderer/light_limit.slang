// The most light a target or a curve takes (manual 15).
module light_limit;

public static const float kMostLight = 65504.0;  // the largest half float

// Leave infinity to the guard at the call site.
public float3 light_within(float3 c, float most) {  // source: own, manual 15 "The most light a target holds"
    float top = max(c.r, max(c.g, c.b));
    return c * select(and(top > most, asuint(top) < 0x7F800000u), most * 1.0000005 / top, 1.0);  // Cover rounding in the division.
}
