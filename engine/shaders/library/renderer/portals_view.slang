// Debug view 41 of cells and portals (manual 15): the view ray of each pixel against the cells' boxes and the portals.
ByteAddressBuffer gPortals;

struct ViewPush { float width; float height; float pad0; float pad1; };
ConstantBuffer<ViewPush> gPush;

static const uint kHeader = 20u, kCellWords = 16u, kPortalWords = 32u;
// source: own, manual 15 "Cells and portals"
float W(uint i) { return asfloat(gPortals.Load(i * 4u)); }
// source: own, manual 15 "Cells and portals"
uint U(uint i) { return gPortals.Load(i * 4u); }

// Row of a homogeneous matrix product. source: own, manual 07 "Shader arithmetic"
float unproject_row(uint at, float2 ndc, float depth) { return W(at) * ndc.x + W(at + 1u) * ndc.y + W(at + 2u) * depth + W(at + 3u); }
// source: own, manual 15 "Cells and portals"
float3 unproject(float2 ndc, float depth) {
    float4 p = float4(unproject_row(0u, ndc, depth), unproject_row(4u, ndc, depth), unproject_row(8u, ndc, depth), unproject_row(12u, ndc, depth));
    return p.xyz / p.w;
}
// a layer over what is below it
// source: w3c2024
float4 over(float4 below, float3 colour, float alpha) { return float4(colour * alpha + below.rgb * (1.0 - alpha), alpha + below.a * (1.0 - alpha)); }

// source: own, manual 15 "Cells and portals"
[shader("fragment")]
float4 fsPortalsView(float4 position : SV_Position) : SV_Target {
    float2 ndc = float2(position.x / gPush.width * 2.0 - 1.0, 1.0 - position.y / gPush.height * 2.0);
    float3 from = unproject(ndc, 0.0), to = unproject(ndc, 1.0);
    float3 dir = to - from;
    uint cells = min(U(16u), 65536u), portals = min(U(17u), 65536u);
    float4 acc = float4(0.0, 0.0, 0.0, 0.0);
    for (uint i = 0u; i < cells; ++i) {
        uint at = kHeader + i * kCellWords;
        float3x3 axes = float3x3(W(at), W(at + 1u), W(at + 2u), W(at + 3u), W(at + 4u), W(at + 5u), W(at + 6u), W(at + 7u), W(at + 8u));
        float3 centre = float3(W(at + 9u), W(at + 10u), W(at + 11u)), extent = float3(W(at + 12u), W(at + 13u), W(at + 14u));
        uint state = U(at + 15u);
        float3 o = mul(axes, from - centre), d = mul(axes, dir);
        // whole vectors, never an axis index: an indexed local is indexable storage (manual 07)
        bool3 along = abs(d) < 1e-12;
        if (any(select(along, abs(o) - extent, float3(0.0, 0.0, 0.0)) > 0.0)) continue;
        float3 a = (-extent - o) / d, b = (extent - o) / d;
        float3 enter = select(along, float3(0.0, 0.0, 0.0), min(a, b)), leave = select(along, float3(1.0, 1.0, 1.0), max(a, b));
        float t0 = max(max(max(0.0, enter.x), enter.y), enter.z), t1 = min(min(min(1.0, leave.x), leave.y), leave.z);
        if (t1 < t0) continue;
        // hidden red, whole green, through an aperture yellow; the edges stronger than the faces
        float3 colour = state == 0u ? float3(0.9, 0.15, 0.1) : state == 1u ? float3(0.15, 0.8, 0.25) : float3(0.95, 0.8, 0.1);
        for (uint face = 0u; face < 2u; ++face) {
            float t = face == 0u ? t0 : t1;
            if (t <= 0.0 && face == 0u) continue;
            float3 q = o + d * t;
            float reach = 0.004 * length(dir) * t + 0.02;
            uint3 near_edge = select(extent - abs(q) < reach, uint3(1u, 1u, 1u), uint3(0u, 0u, 0u));
            uint near_edges = near_edge.x + near_edge.y + near_edge.z;
            acc = over(acc, colour, near_edges >= 2u ? 0.85 : 0.12);
        }
    }
    for (uint i = 0u; i < portals; ++i) {
        uint at = kHeader + cells * kCellWords + i * kPortalWords;
        uint count = min(U(at), 256u);
        float3 n = float3(W(at + 2u), W(at + 3u), W(at + 4u));
        float offset = W(at + 5u), dn = dot(n, dir);
        if (count < 3u || abs(dn) < 1e-12) continue;
        float t = -(dot(n, from) + offset) / dn;
        if (t <= 0.0 || t > 1.0) continue;
        float3 p = from + dir * t;
        // inside a convex polygon: on one side of every edge, whichever way its points turn about the normal
        uint ahead = 0u, behind = 0u;
        for (uint k = 0u; k < count; ++k) {
            uint a = at + 6u + k * 3u, b = at + 6u + ((k + 1u) % count) * 3u;
            float3 pa = float3(W(a), W(a + 1u), W(a + 2u)), pb = float3(W(b), W(b + 1u), W(b + 2u));
            if (dot(cross(pb - pa, p - pa), n) >= 0.0) ++ahead; else ++behind;
        }
        if (ahead == count || behind == count) acc = over(acc, U(at + 1u) != 0u ? float3(0.2, 0.9, 1.0) : float3(1.0, 0.1, 0.6), 0.45);
    }
    return acc;
}
