// The land under the clouds (manual 38): cloud_ground.cpp's lines over the ground's map, for the clouds' march, their
// shadow map and the sky's layer; no globals here, each reader samples its own textures; source: own, manual 38 "Clouds and the land"
module cloud_ground;
import sky_clouds;

// what a frame says of the land and of the two layers' heights; positions lie in the reader's frame
public struct CloudLandBlock {
    public float4 map;      // xy the ground's map's corner, zw 1 / its extent along x and z (0: no land)
    public float4 over;     // xy the terrain's centre, zw its half edges
    public float4 heights;  // x and y the bytes' lowest height and their span, z 1 with set heights above the ground, w half a texel of a square
    public float4 sky;      // x the strength, y the peaks' share, z the bases' spread, w the most cover the land gathers
    public float4 air;      // xy the moist air's turns at the frame's origin, z the set height of the bases, w 1: a layer reads a cloud's place or the land
    public float4 second;   // the second layer: x its cover (0: none), y its density, z its type less the map's, w its plane where no volume is drawn
    public float4 own;      // x the sky's own type, y the height its heaps stand on, z its plane where no volume is drawn, w the second layer's set height
};

static const float kLandMargin = 2048.0, kReliefFrom = 250.0, kReliefFull = 700.0;
static const float kGatherHigh = 0.22, kGatherLift = 0.15, kGatherLow = 0.35, kLiftBase = 0.06, kReliefSpread = 0.18;
static const float kFreeOver = 1000.0, kPull = 0.1, kWithheld = 2200.0;
public static const float kCapOver = 160.0, kMeetBlend = 150.0, kMeetBase = 900.0;
static const float2 kBreath = float2(1900.0, 1750.0);
static const float4 kAirWaves = float4(1.0 / 3584.0, 1.0 / 5632.0, -1.0 / 4608.0, 1.0 / 3072.0);
static const float kAirPlace = 0.4;
public static const float kAirSteep = 1.9;           // m an outline comes nearer a metre of the way at most
public static const float kDeckOver = 250.0, kStandsWide = 1.6, kStandsGrown = 3.2, kStandsMost = 1.4, kStandsSlim = 2.6;
public static const float kPlaceStep = 32.0;         // m a byte of the way to a cloud's centre
public static const float kPlaceFar = 4096.0;        // m that way is at most
public static const float2 kSecondAside = float2(7168.0, -5120.0);  // where the second layer reads the weather map
static const float kNone = 1e6;

// what the land makes of a sky at a place: the cover, the base, how far neighbours' bases lie apart, by how much the clouds at summits draw back
public struct CloudPlace {
    public float coverage;
    public float base;
    public float spread;
    public float withheld;
    public float over;
    public float summit;
};
// a layer's sky over the land: how far the land shapes it, the peaks' share, the spread, how far clouds stand at summits
public struct CloudLand {
    public float strength;
    public float peaks;
    public float spread;
    public float stands;
};

public bool has_land(CloudLandBlock b) { return b.map.z > 0.0; }
// a point's place in the map's first square; the second lies half the map beside it
public float2 land_uv(CloudLandBlock b, float2 xz) {
    float2 uv = saturate((xz - b.map.xy) * b.map.zw);
    return float2(0.5 * clamp(uv.x, b.heights.w, 1.0 - b.heights.w), uv.y);
}
// 1 over the terrain, 0 from its margin on
float land_edge(CloudLandBlock b, float2 xz) {
    float2 out_by = abs(xz - b.over.xy) - b.over.zw;
    return 1.0 - smoothstep(0.0, 1.0, max(max(out_by.x, out_by.y), 0.0) / kLandMargin);
}
// m of the plan from a point to where the land first matters, by the farthest a cloud's centre lies from it
public float land_gap(CloudLandBlock b, float2 xz) {
    float2 out_by = abs(xz - b.over.xy) - b.over.zw;
    return max(out_by.x, out_by.y) - kLandMargin - kPlaceFar;
}
public float land_air(CloudLandBlock b, float2 xz) {
    float2 turns = b.air.xy + kAirPlace * float2(dot(xz, kAirWaves.xy), dot(xz, kAirWaves.zw));
    return 0.5 + 0.25 * (sin(6.28318531 * frac(turns.x)) + sin(6.28318531 * frac(turns.y)));
}
// the largest cover the land makes of one
public float land_most_cover(CloudLandBlock b, float strength, float coverage) { return saturate(coverage + strength * 4.0 * coverage * (1.0 - coverage) * b.sky.w); }
// m the outline of a cloud at a summit that is held so far draws back by
public float land_withheld(CloudLand s, float held, float air) { return (1.0 - held) * kWithheld + (1.0 - air) * (kBreath.x - kBreath.y * saturate(s.peaks)); }
public float land_pull(CloudLand s) { return saturate(s.peaks / kPull); }

// the sky at a place: `m` the map's first square there
public CloudPlace land_place(CloudLandBlock b, CloudLand s, float4 m, float2 xz, float air, float coverage, float base) {
    CloudPlace p;
    p.coverage = coverage;
    p.base = base;
    p.spread = s.spread;
    p.withheld = kNone;
    p.over = 0.0;
    p.summit = 0.0;
    if (!has_land(b)) return p;
    float valley = b.heights.x + m.g * b.heights.y, relief = m.b * b.heights.y;
    p.base += b.heights.z * valley;
    float hold = s.strength * land_edge(b, xz) * smoothstep(kReliefFrom, kReliefFull, relief);
    if (hold <= 0.0) return p;
    float lift = clamp((m.r * 255.0 - 128.0) / 127.0, -1.0, 1.0), summit = valley + relief;
    // high over the summits the land lets go
    float near = 1.0 - smoothstep(0.0, kFreeOver, p.base - summit), pull = hold * near * land_pull(s);
    p.coverage = saturate(coverage + hold * near * 4.0 * coverage * (1.0 - coverage) * (kGatherHigh * (m.a - kGatherLow) + kGatherLift * lift));
    p.base += (min(p.base, summit - relief * s.peaks) - p.base) * pull;
    p.base -= hold * near * kLiftBase * relief * lift;
    p.spread += hold * near * kReliefSpread * relief;
    p.over = pull;
    p.summit = summit;
    if (pull * s.stands > 0.0) p.withheld = land_withheld(s, pull * s.stands, air);
    return p;
}

// the drifting cloud and the one that stands at a summit as one: `cell` the weather map's texel, rewritten to the two together
public struct CloudMeet {
    public float4 cell;
    public float coverage;
    public float base;
    public float stands;   // the standing cloud's share
    public float raise;    // m its base came down by under a top that stays
    public float least;    // m it rises at least
    public float over;     // how far a closed deck reaches over the summits, and their height
    public float summit;
};
// `standing` the map's second square at the point, `level` the drifting cloud's place in the spread, -1 to 1; `own` the place at that cloud's
// centre, so its underside is level, `here` the point's
public CloudMeet land_meet(CloudLandBlock b, float4 cell, float level, float4 standing, CloudPlace own, CloudPlace here) {
    CloudMeet m;
    m.cell = cell;
    m.coverage = own.coverage;
    m.base = own.base + 0.5 * own.spread * level;
    m.stands = m.raise = m.least = 0.0;
    m.over = here.over;
    m.summit = here.summit;
    if (here.withheld >= kNone) return m;
    float far = kFieldFar - cell.r * kFieldSpan, reach = kFieldFar - standing.r * kFieldSpan + here.withheld, best = min(far, reach);
    float a = max(1.0 - (far - best) / kMeetBlend, 0.0), c = max(1.0 - (reach - best) / kMeetBlend, 0.0), t = c * c / (a * a + c * c);
    // it comes down with the place's base, its top stays
    float set = b.heights.x + standing.b * b.heights.y, base = min(set, here.base + kCapOver);
    m.base = lerp(m.base, base, smoothstep(-0.5 * kMeetBase, 0.5 * kMeetBase, far - reach));
    if (t <= 0.0) return m;
    float offset = kFieldFar - standing.g * kFieldSpan, steep = standing.a * standing.a;
    m.cell.r = (kFieldFar - best) / kFieldSpan;
    m.cell.b = lerp(cell.b, (kFieldFar - offset - here.withheld) / kFieldSpan, t);
    m.cell.a = sqrt(lerp(cell.a * cell.a, steep, t));
    m.coverage = lerp(own.coverage, here.coverage, t);
    m.stands = t;
    m.raise = t * (set - base);
    // drawing back it grows narrower round its summit, not lower
    m.least = t * max(-offset, 0.0) * steep * kFieldSteepest;
    return m;
}

// the layer tier: the weather map's cell and the cover where a ray meets the layer's plane, a cloud's own place taken as the point's; `ground` and
// `standing` the map's two squares there
public float land_cell(CloudLandBlock b, CloudLand s, float cell, float4 ground, float4 standing, float2 xz, inout float coverage, float base) {
    CloudPlace here = land_place(b, s, ground, xz, land_air(b, xz), coverage, base);
    CloudMeet m = land_meet(b, float4(cell, 0.0, 0.0, 0.0), 0.0, standing, here, here);
    coverage = m.coverage;
    return m.cell.r;
}
// the layer tier's heaps (sky_clouds.slang): a heap's texel as the land shapes it, the cover it makes there in the heap's reach
public float4 land_heap(CloudLandBlock b, CloudLand s, float4 cell, float4 ground, float4 standing, float2 xz, float coverage, float base) {
    CloudPlace here = land_place(b, s, ground, xz, land_air(b, xz), coverage, base);
    CloudMeet m = land_meet(b, cell, 0.0, standing, here, here);
    float grown = (cloud_reach(m.coverage) - cloud_reach(coverage)) / kFieldSpan;
    return float4(m.cell.r + grown, cell.g, m.cell.b + grown, m.cell.a);
}
// how far a sky's type lets clouds stand at summits
public float land_stands(float type) { return smoothstep(0.1, 0.4, type); }
// the layer tier's plane over the land at a place: `at` the height the lower one's heaps are set to, the land's strength and the peaks' share there
public CloudLand land_plane(CloudLandBlock b, uint layer, float3 at, float type) {
    CloudLand s;
    s.strength = b.air.w > 0.5 ? at.y : 0.0;
    s.peaks = layer == 0u ? at.z : 0.0;
    s.spread = 0.0;
    s.stands = layer == 0u ? land_stands(type) : 0.0;
    return s;
}
