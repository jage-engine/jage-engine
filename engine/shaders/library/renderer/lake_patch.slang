// A lake's patch mesh near a wake, placed for a view by its vertex shader (manual 37, "Wakes"); no bindings, for any shader that draws it.
module lake_patch;

// Where the tier's patch mesh lies on a lake for this view (manual 37, "Wakes"): the unit axes and normal of the lake's top face, the
// patch's centre relative to the render origin, the lake's sides from there (metres: least x, largest x, least z, largest z), its uv there and a metre's
public struct LakePatch { public float3 x, z, up, centre; public float4 sides, uv; public float radius; };
public struct LakePatchPoint { public float3 world; public float2 uv; public float weight; };
// A vertex of the mesh, `at` metres from the centre: outside the lake it lies on the lake's side. The weight, its share of the wake's
// height, rises over 8 m from the patch's border and from the lake's sides, so the outline never moves
public LakePatchPoint lake_patch_point(LakePatch p, float2 at) {  // source: own, manual 37 "Displacement"
    at = clamp(at, p.sides.xz, p.sides.yw);
    float2 inside = min(p.radius - abs(at), min(at - p.sides.xz, p.sides.yw - at));
    LakePatchPoint o;
    o.world = p.centre + p.x * at.x + p.z * at.y;
    o.uv = p.uv.xy + at * p.uv.zw;
    o.weight = saturate(min(inside.x, inside.y) / 8.0);
    return o;
}
// A lake's patch from its draw's instance: the matrix holds its axes and centre, the words beside it the rest (ProceduralPlace)
// source: own, manual 37 "Displacement"
public LakePatch lake_patch_of(float4x4 placed, float4x4 words) {
    LakePatch p;
    p.x = mul(placed, float4(1.0, 0.0, 0.0, 0.0)).xyz;
    p.up = mul(placed, float4(0.0, 1.0, 0.0, 0.0)).xyz;
    p.z = mul(placed, float4(0.0, 0.0, 1.0, 0.0)).xyz;
    p.centre = mul(placed, float4(0.0, 0.0, 0.0, 1.0)).xyz;
    p.sides = mul(words, float4(1.0, 0.0, 0.0, 0.0));
    p.uv = mul(words, float4(0.0, 1.0, 0.0, 0.0));
    p.radius = mul(words, float4(0.0, 0.0, 1.0, 0.0)).x;
    return p;
}
