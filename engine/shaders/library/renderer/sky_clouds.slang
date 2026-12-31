// Noise and cloud shapes shared by the sky's cloud layer, its cirrus and the volumetric clouds (manual 38): integer hashes
// only, so every backend draws the same sky; the volumetric clouds' shape is clouds.slang's weather map and baked noise.
module sky_clouds;

static const float kCloudPi = 3.14159265;

// source: wellons2018
public uint hash_u32(uint x) {
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    x ^= x >> 16u;
    return x;
}
// Scaling the high 24 bits to a unit interval (source: own, manual 38 "The layer tier")
public float hash_unit(uint x) { return float(hash_u32(x) >> 8u) * (1.0 / 16777216.0); }
// source: perlin2002
float quintic(float t) { return t * t * t * (t * (t * 6.0 - 15.0) + 10.0); }

// the lattice hash of a corner: hash_unit(x A + hash_u32(y B + hash_u32(z C + seed))), the inner hashes shared by the corners that have them
// source: xxhash-spec, perlin2002, gonzalez2015, own, manual 38 "The layer tier"
public float value_noise2(float2 p, uint seed) {
    int2 i = int2(floor(p));
    float2 f = frac(p);
    float2 u = float2(quintic(f.x), quintic(f.y));
    uint y0 = hash_u32(uint(i.y) * 0x85ebca77u + seed), y1 = hash_u32(uint(i.y + 1) * 0x85ebca77u + seed);
    uint x0 = uint(i.x) * 0x9e3779b1u, x1 = uint(i.x + 1) * 0x9e3779b1u;
    float a = hash_unit(x0 + y0), b = hash_unit(x1 + y0), c = hash_unit(x0 + y1), d = hash_unit(x1 + y1);
    return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

// Fractal value noise with a mean of 0.5; `lod` is the number of octaves the pixel resolves (the finer ones fade to their mean).
// source: gonzalez2015-fbm, own, manual 38 "The layer tier"
public float cloud_fbm2(float2 p, uint seed, uint octaves, float lod) {
    float sum = 0.0, amp = 0.5, norm = 0.0;
    for (uint o = 0u; o < octaves; ++o) {
        float w = saturate(lod - float(o));
        sum += amp * (w > 0.0 ? lerp(0.5, value_noise2(p, seed + o * 31u), w) : 0.5);
        norm += amp;
        p = p * 2.03 + float2(17.3, 9.1);
        amp *= 0.5;
    }
    return sum / norm;
}

// The noise value above which the sky is cloud for a coverage in [0, 1]: the fractal noise is about normal around 0.5 with a
// deviation of 0.12, so coverage c asks for the (1 - c) quantile.
public float cloud_threshold(float coverage) {
    // source: own, manual 38 "The layer tier"
    float lin = 0.5 + 0.242 * (0.5 - coverage);
    float t = lerp(0.92, lin, smoothstep(0.0, 0.12, coverage));
    // the mask's soft edge is 0.16 wide: its half-way point is the quantile
    return lerp(t, 0.12, smoothstep(0.88, 1.0, coverage)) - 0.08;
}
// source: own, manual 38 "The layer tier"
public float cloud_mask(float noise, float coverage) {
    float t = cloud_threshold(coverage);
    return smoothstep(t, t + 0.16, noise);
}

// Henyey-Greenstein, normalised so its mean over the sphere is 1
// source: henyey1941, own, manual 38 "The layer tier"
public float hg_phase(float cos_theta, float g) {
    float g2 = g * g;
    return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cos_theta, 1e-3), 1.5);
}
// source: henyey1941, own, manual 38 "The layer tier"
public float cloud_phase(float cos_theta) { return lerp(hg_phase(cos_theta, -0.25), hg_phase(cos_theta, 0.62), 0.55); }

// The cloud layer's weather-map coordinates: world metres to noise space, one feature about 5 km across
// source: own, manual 38 "The field of clouds"
public float2 cloud_map_coords(float2 world_xz, float2 drift) { return (world_xz + drift) * (1.0 / 5000.0); }

public static const float kCloudWindow = 98304.0;  // the weather map's side in metres (WeatherMap)

// the map's channels in metres (WeatherMap), the reach a cover clouds the plan to and the share of the plan nearer than a reach
public static const float kFieldFar = 1040.0, kFieldSpan = 2295.0, kFieldSteepest = 9.0;
// source: own, manual 38 "The field of clouds"
public float cloud_reach(float coverage) {
    float c = clamp(coverage, 0.001, 0.999);
    return 132.0 + 126.0 * log(c / (1.0 - c));
}
public float cloud_share(float reach) { return 1.0 / (1.0 + exp((132.0 - reach) / 126.0)); }  // source: own, manual 38 "The field of clouds"
// the layer's cover in a weather map's cell (manual 38): the cells scaled so the sky's share is the coverage
public float layer_cell_cover(float texel, float coverage) {
    // source: own, manual 38 "The field of clouds"
    float placement = 1.0 - cloud_share(kFieldFar - texel * kFieldSpan);
    float mean = coverage >= 0.25 ? coverage - 0.125 : 2.0 * coverage * coverage;
    return saturate(saturate((placement - (1.0 - coverage)) * 4.0) * coverage / max(mean, 1e-3));
}
// closing into a deck from a coverage of 0.9
// source: own, manual 38 "The layer tier"
public float layer_closed_cover(float cover, float coverage) { return lerp(cover, 1.0, saturate((coverage - 0.9) * 10.0)); }

// The cloud layer's heaps (manual 38): the weather map's heaps as domes over their outlines, met by a ray in closed
// form; four reads. The sky draws them, the layer's shadow map holds what they take from the light, sun_disc.cpp has the outline on the CPU
static const float kLayerWiden = 130.0;    // m a dome stands beyond its cloud's outline, by what the bumps take from it
static const float kLayerClosed = 2600.0;  // m the reach grows over the last tenth of the coverage, until no gap is left
static const float kLayerTile = 3072.0;    // m the relief's tile spans (kLayerReliefTile)
static const float kLayerBend = 0.09;      // the least slope a ray meets the layer with: the far clouds stand up instead of thinning to lines
static const float kLayerNotch = 330.0;    // m the relief cuts into an outline at most
static const float kLayerLumps = 48.0;     // m, the smallest lump an outline follows
static const float kLayerFine = 3.7;       // how much smaller the tile of the lumps that thin a rim
static const float kLayerGrow = 90.0;      // m an outline stands further out, by what they take
static const float kLayerFray = 350.0;     // m inside the outline the small lumps fade over
public interface ILayerTexels {
    public float4 map(float2 uv, float2 plan);       // the weather map, and m of the plan from its corner (what the land makes of a heap)
    public float4 relief(float2 tile, float level);  // the relief, its place in tiles
}
public struct LayerHeap {
    public float away;  // m over the plan to the outline, below 0 under the cloud
    public float size;  // m, the heap's radius
    public float tall;  // m, its height
};
// source: own, manual 38 "The layer tier"
public LayerHeap layer_heap<T : ILayerTexels>(T texels, float2 plan, float reach) {
    float4 m = texels.map(1.0 - abs(1.0 - 2.0 * frac(0.5 * plan / kCloudWindow)), plan);
    LayerHeap h;
    h.away = kFieldFar - m.r * kFieldSpan - reach;
    h.size = max(reach - kFieldFar + m.b * kFieldSpan, 60.0);
    h.tall = clamp((h.size - 70.0) * m.a * m.a * kFieldSteepest, 60.0, 1500.0);
    return h;
}
// where a ray meets the layer: `ahead` its way over the plan, `run` m along it to the layer `rise` m above
public struct LayerRay {
    public float2 ahead;
    public float slope, run, rise;
};
// source: own, manual 38 "The layer tier"
public LayerRay layer_ray(float3 dir, float rise) {
    LayerRay r;
    float level = max(length(dir.xz), 1e-4);
    r.ahead = dir.xz / level;
    float up = min(dir.y / level, 50.0);
    r.slope = sqrt(up * up + kLayerBend * kLayerBend);
    r.rise = max(rise, 1.0);
    r.run = r.rise / r.slope;
    return r;
}
public struct LayerOutline {
    public LayerHeap under;  // the heap the ray meets the base under
    public float4 relief;    // r the lumps, g and b their slopes over x and z, a the small bumps; a closed deck reads its lumps rounder
    public float far;        // m to the layer
    public float reach, closed;
    public float side, top;  // the side of a heap over its underside, and how far up that side
    public float rim, cut;   // near the outline, and m inside it past the relief's notches
    public float hides;      // the share of the ray it hides, 1 the whole
    public float fine;       // the small lumps, 0 to 1
};
// the outline at `plan`, where the ray meets the map's window, `corner` that window's in the drifted plan, `pixel` the ray's angle over a pixel,
// `grain` the m its lumps are read over at least, in the shadow map: the small ones are a mean there and the outline stands no further out for them; source: own, manual 38 "The layer tier"
public LayerOutline layer_outline<T : ILayerTexels>(T texels, LayerRay ray, float2 plan, float2 corner, float coverage, float pixel, float grain = 0.0) {
    LayerOutline o;
    float2 ahead = ray.ahead;
    float slope = ray.slope;
    o.far = length(float2(ray.run, ray.rise));
    float wide = o.far * pixel * sqrt(clamp(o.far / ray.rise, 1.0, 8.0));  // m a pixel covers of the layer
    o.closed = saturate((coverage - 0.9) * 10.0);
    o.reach = cloud_reach(coverage) + kLayerWiden * saturate((1.0 - coverage) * 4.0) + kLayerClosed * o.closed;
    LayerHeap under = layer_heap(texels, plan, o.reach);
    o.under = under;
    // the ray's nearest pass of the heap ahead, an ellipse of its radius and height
    float k = under.size * slope / under.tall;
    float nearest = saturate(1.0 - k * (under.away * slope / under.tall + k) / (1.0 + k * k));
    float onward = clamp(under.away + nearest * under.size, 0.0, 1.5 * under.tall / slope);
    LayerHeap heap = layer_heap(texels, plan + ahead * onward, o.reach);
    float r = max(1.0 + heap.away / heap.size, 0.0), h = onward * slope / heap.tall;
    float body = (1.0 - sqrt(r * r + h * h)) * min(heap.size, heap.tall);
    float over = -under.away;
    float join = saturate(0.5 + (over - body) / 140.0);
    float depth = lerp(body, over, join) + 70.0 * join * (1.0 - join);  // m inside the cloud's outline as the camera sees it
    float size = lerp(min(heap.size, max(heap.tall, 80.0)), under.size, join);
    // the side of a heap over its underside, joined over a width that grows with the distance
    float gap = max(under.away, 0.0), blend = 60.0 + 3.0 * wide;
    o.side = smoothstep(-blend, 1.6 * blend, under.away) * (1.0 - o.closed);
    o.top = saturate(gap * slope / max(under.tall, 80.0));
    float2 at = (plan + corner + ahead * (gap * (1.0 - min(slope, 1.0)))) / kLayerTile;
    float texel = 256.0 / kLayerTile;
    float large_level = clamp(log2(max(max(wide * (1.0 + 7.0 * o.closed), grain), kLayerLumps) * texel), 0.0, 8.0);
    float small_level = clamp(log2(max(max(wide, grain) * kLayerFine * texel, 1.0)), 0.0, 8.0);
    float4 small;
#if JAGE_SLOT_SEPARATE
    // a slot ladder is 16 reads, counted once in a loop
    for (int i = 0; i < 2; ++i) {
        float4 lumps = texels.relief(i == 0 ? at : at * kLayerFine + float2(0.30, 0.13), i == 0 ? large_level : small_level);
        if (i == 0) o.relief = lumps;
        else small = lumps;
    }
#else
    o.relief = texels.relief(at, large_level);
    small = texels.relief(at * kLayerFine + float2(0.30, 0.13), small_level);
#endif
    // the small lumps are the rim's: a third of them is left inside, and on a large lump a third, but for a cloud no wider than it
    float edge = 1.0 - smoothstep(0.0, kLayerFray, depth), fray = lerp(lerp(0.35, 0.9, 1.0 - smoothstep(130.0, 300.0, size)), 1.0, smoothstep(0.35, 0.65, 1.0 - o.relief.r)) * lerp(0.33, 1.0, edge);
    o.fine = 0.5 + (0.55 * (small.r - 0.5) + 0.45 * (small.a - 0.5) * lerp(0.4, 1.0, edge)) * fray;
    // the large lumps draw the outline, the small ones thin the cloud at it; a small cloud is thin and torn all through
    float tiny = 1.0 - smoothstep(200.0, 800.0, size), notch = min(kLayerNotch, 0.8 * size);
    o.rim = 1.0 - smoothstep(0.0, 2.5 * notch, depth);
    o.cut = depth - notch * (1.0 - lerp(o.relief.r, o.fine, 0.3 + 0.3 * tiny)) * o.rim + (grain > 0.0 ? 0.0 : kLayerGrow) * (1.0 - 0.6 * tiny) * (1.0 - o.closed);
    // a rim is firm on a lump, wide between two and two pixels of the foreshortened plan at least, as far as the cloud's size lets it
    float torn = 60.0 + 170.0 * smoothstep(0.35, 0.75, 1.0 - o.relief.r) * clamp(size / 400.0, 0.3, 1.0), row = 2.0 * o.far * pixel * clamp(o.far / ray.rise, 1.0, 5.0);
    torn = min(sqrt(torn * torn + row * row), (0.45 + 0.25 * tiny) * size);
    float thick = max(o.cut, 0.0) / sqrt(torn * torn + wide * wide);
    thick *= (1.0 - 0.35 * tiny) * (1.0 - (0.75 + 0.1 * tiny) * smoothstep(0.25, 0.95, 1.0 - o.fine) * exp(-0.7 * thick * (1.0 - 0.8 * tiny)));
    o.hides = 1.0 - exp(-thick);
    o.hides *= smoothstep(0.25, 1.0, size / (o.far * 0.018)) * smoothstep(0.0, 0.03, coverage);  // the smallest heaps go first into the haze
    return o;
}
