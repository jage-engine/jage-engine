// The shapes of falling water (manual 37): the layers of the sheet, the pieces of the spray, the foam on the pool.
// They hang on a clock and a place alone, in metres and seconds of the world. source: own, manual 37 "How it is drawn"
static const float kNoise = 0.5;      // the mean of the value noise: what a band a pixel cannot show is
static const float kPhoto = 0.008;    // seconds a picture is open: nothing is sharper than what passes in them
static const float kSpread = 0.048;   // how far a band or a clump stands from its mean, squared

// `breaks`: metres of thickness at which the sheet comes apart; `closed`: seconds until it has left the river's surface
struct Falling { float breaks; float closed; uint seed; float4 clock; };

// Cells of the pattern in the water's own frame: they hang on the moment the water left the edge, so each goes down with its water. Fast
// water would draw them out without end; their pace halves and doubles instead, so they stay `metres` long at every speed.
struct Pace { ClockCycles slow; ClockCycles fast; float2 rate; float2 share; uint own; float metres; };
Pace pace_of(float4 clock, float speed, float metres) {
    Pace p;
    float k = log2(max(speed / metres, 0.02)), whole = floor(k), t = smoothstep(0.15, 0.85, k - whole);
    p.rate = exp2(whole) * float2(1.0, 2.0);
    p.slow = clock_cycles(clock, p.rate.x);
    p.fast = clock_cycles(clock, p.rate.y);
    // two patterns of one strength, one over the other, keep that strength
    p.share = float2(1.0 - t, t) / sqrt(1.0 - 2.0 * t * (1.0 - t));
    p.own = 977u * uint(int(whole) + 32);
    p.metres = metres;
    return p;
}
// foam_noise and its slopes along both axes: the smoothstep between two sides times how far they stand apart
float3 noise_slopes(float2 p, uint2 shift) {
    const float2 cell = floor(p), in_cell = p - cell, share = smoothstep(0.0, 1.0, in_cell), rate = 6.0 * in_cell * (1.0 - in_cell);
    const uint2 corner = uint2(int2(cell)) + shift;
    const float2 near = float2(hash_cell(corner, 0x51u), hash_cell(corner + uint2(1u, 0u), 0x51u)), far = float2(hash_cell(corner + uint2(0u, 1u), 0x51u), hash_cell(corner + uint2(1u, 1u), 0x51u));
    const float at_near = lerp(near.x, near.y, share.x), at_far = lerp(far.x, far.y, share.x);
    return float3(lerp(at_near, at_far, share.y), rate.x * lerp(near.y - near.x, far.y - far.x, share.y), rate.y * (at_far - at_near));
}
// A band of the pattern, `wide` metres a cell across: what it is above its mean, its slopes a metre across and down. `at`: metres across, seconds since the edge.
float3 fall_band(float2 at, float speed, float wide, Pace p, float2 foot, uint shift) {
    float shown = saturate(1.4 - 1.6 * max(foot.x / wide, foot.y / p.metres));
    if (shown <= 0.0) return float3(0.0, 0.0, 0.0);
    float3 a = noise_slopes(float2(at.x / wide, p.slow.fraction - at.y * p.rate.x), uint2(shift + p.own, p.slow.whole));
    float3 b = noise_slopes(float2(at.x / wide, p.fast.fraction - at.y * p.rate.y), uint2(shift + p.own + 977u, p.fast.whole));
    a.x -= kNoise;
    b.x -= kNoise;
    return shown * float3(a.x * p.share.x + b.x * p.share.y, (a.y * p.share.x + b.y * p.share.y) / wide, -(a.z * p.share.x * p.rate.x + b.z * p.share.y * p.rate.y) / max(speed, 0.5));
}
// the share of such a band's or (`edge` 1.2) clump's spread that a pixel of `foot` cannot show
float band_lost(float wide, float metres, float2 foot, float edge) {
    float shown = saturate(1.4 - edge * max(foot.x / wide, foot.y / metres));
    return 1.0 - shown * shown;
}
// Clumps: a round front below, a tail that thins out to a point above it; two rows of columns half a cell apart. The mean is about 0.22.
static const float kClump = 0.22;
float clump_row(float x, float y, uint whole, uint shift) {
    float best = 0.0;
    for (uint k = 0u; k < 2u; ++k) {
        float at = x + 0.5 * float(k), left = floor(at);
        uint column = uint(int(left)) + shift + 911u * k;
        float down = y + hash_cell(uint2(column, 3u), 0x41u), below = floor(down), up = down - below;
        uint2 cell = uint2(column, whole + uint(int(below)));
        float own = hash_cell(cell, 0x42u), middle = 0.5 + 0.5 * (hash_cell(cell, 0x43u) - 0.5) * (1.0 - 0.4 * up);
        // round at the front, a thread at the end of the tail, nowhere a hard side
        float wide = 0.62 * smoothstep(0.0, 0.3, up) * (1.0 - 0.8 * up) * (0.4 + 0.6 * own), off = saturate(1.0 - abs(at - left - middle) / max(wide, 1e-3));
        best = max(best, (0.3 + 0.7 * own) * (1.0 - 0.5 * up) * off * off * (3.0 - 2.0 * off));
    }
    return best - kClump;
}
float fall_clumps(float2 at, float wide, Pace p, float2 foot, uint shift) {
    float shown = saturate(1.4 - 1.2 * max(foot.x / wide, foot.y / p.metres));
    if (shown <= 0.0) return 0.0;
    float x = at.x / wide;
    return shown * (p.share.x * clump_row(x, p.slow.fraction - at.y * p.rate.x, p.slow.whole, shift + p.own) + p.share.y * clump_row(x, p.fast.fraction - at.y * p.rate.y, p.fast.whole, shift + p.own + 977u));
}

// Drops, one to a cell at most: round with a soft rim, the large ones few. `many` the share of cells with one, `pixels` of a cell a pixel spans
float drops_in(float2 at, uint2 shift, float many, float pixels) {
    if (pixels >= 0.875) return 0.068 * many;
    const float2 cell = floor(at);
    const uint2 own = uint2(int2(cell)) + shift;
    const float size = hash_cell(own, 0x61u), large = 0.16 + 0.30 * size * size;
    const float2 middle = 0.5 + (0.5 - large) * (2.0 * float2(hash_cell(own, 0x62u), hash_cell(own, 0x63u)) - 1.0), off = (at - cell - middle) / large;
    const float rim = saturate(1.0 - dot(off, off)), here = hash_cell(own, 0x64u) < many ? rim * rim * (0.55 + 0.45 * size) : 0.0;
    // what a pixel cannot show of them is their mean
    return lerp(here, 0.068 * many, saturate(1.6 * pixels - 0.4));
}
// drops of the falling water, each a streak as long as the picture is open, in the frame of a pace: `many` the share of places with one
float fall_drops(float2 at, float wide, Pace p, float2 foot, uint shift, float many) {
    const float pixels = max(foot.x / wide, foot.y / p.metres), x = at.x / wide;
    if (pixels >= 0.875) return 0.068 * many;
    const float slow = drops_in(float2(x, p.slow.fraction - at.y * p.rate.x), uint2(shift + p.own, p.slow.whole), many, pixels), fast = drops_in(float2(x, p.fast.fraction - at.y * p.rate.y), uint2(shift + p.own + 977u, p.fast.whole), many, pixels);
    const float part = p.share.y * p.share.y / max(dot(p.share, p.share), 1e-4);
    return lerp(slow, fast, part);
}
// metres beyond the sides its loose threads and drops reach
float side_room(float aired) { return 0.06 + min((0.12 + 0.28 * aired) * aired, 1.5); }
// how far water of this thickness has come apart: 0 at the edge, 1 where the sheet is as thin as its own waves, more in clumps and drops
float parted_at(float breaks, float thick) { float thin = breaks / max(thick, 1e-4); return thin * thin; }
// the share of the water that flies as single drops, which fall slower than the clumps
float loose_share(float parted) { return 0.11 * smoothstep(0.4, 3.0, parted) + 0.18 * smoothstep(3.0, 14.0, parted); }

// What a layer is at a place: how much of it hides what is behind, how white it is, the light its drops throw back, how open to the light
// it lies, how much of it is still one film, the slope of its surface across and down
struct Sheet { float cover; float white; float albedo; float deep; float film; float2 slope; };
// how white a layer is, how much of it one film and how much it hides where its pattern stands at `field`
float3 drops_at(uint layer, float parted, float body, float field, float open, float roped) {
    // one film until it tears where it is thinnest
    const float film = layer == 1u ? 1.0 - smoothstep(0.5, 1.1, parted - 0.12 * field) : 0.0;
    const float amount = body * exp((layer == 1u ? 1.0 : 0.6) * field);
    // air goes in from the edge down: along the strands first, then everywhere
    float air = layer == 1u ? smoothstep(0.12, 0.85, parted + open + 0.16 * field * roped) : 1.0;
    air *= air;
    const float white = 1.0 - exp(-amount * air / (1.0 + 0.12 * amount));
    return float3(white, film, max(white, film));
}
// `at`: metres across, seconds since the edge, metres inside its side, how much the rock has torn it; `thick` metres of water; `layer` 0 on
// the rock, 1 the fall, 2 the drops before it, 3 a thin run beside it; `foot` metres a pixel spans across and down.
Sheet sheet_at<let LOW : bool>(Falling f, float4 at, float speed, float thick, uint layer, float2 foot) {
    uint seed = f.seed + 101u * layer;
    const float2 pixel = foot;
    foot.y = max(foot.y, kPhoto * speed);
    const float aired = max(at.y - f.closed, 0.0);
    float parted = parted_at(f.breaks, thick) + at.w;
    const float loose = loose_share(parted);
    // loose water and thin runs are never one film
    if (layer != 1u) parted = max(parted, saturate(5.0 * aired));
    const float roped = smoothstep(0.05, 0.5, parted) * smoothstep(5.0, 1.0, parted), stranded = smoothstep(0.12, 0.8, parted), clumped = smoothstep(0.8, 2.4, parted), torn = smoothstep(0.5, 3.0, parted);
    // water that left the edge at another moment left it with another way: the threads bend, no drop does
    float2 q = at.xy;
    if (!LOW) q.x += 0.42 * min(aired, 1.5) * fall_band(q, speed, 0.9, pace_of(f.clock, speed, 3.6), foot, seed + 3u).x;
    // the stones of the edge make some of its strands broad and long and others thin and short, and all are shorter the more they tear
    float reach = 1.0;
    if (!LOW) {
        const float stones = foam_noise(float2(at.x / 0.55, 0.5), uint2(f.seed, 53u)) - kNoise;
        q.x += 0.30 * stones * smoothstep(0.1, 0.8, parted);
        reach = exp2(1.5 * stones) * lerp(1.15, 0.55, smoothstep(1.0, 9.0, parted));
    }
    // ropes behind the edge's stones, strands a hand wide, threads of a finger
    const float ropes_share = 1.5 * roped + 1.2 * clumped, strands_share = 0.5 + 1.7 * stranded;
    float3 field = ropes_share * fall_band(q, speed, 0.8, pace_of(f.clock, speed, 7.0), foot, f.seed + 7u);
    const float3 strands = fall_band(q, speed, 0.17, pace_of(f.clock, speed, 2.4 * reach), foot, seed + 13u);
    field += strands_share * strands;
    // what the pixel cannot show of each band still stands there: its spread, squared
    float lost = ropes_share * ropes_share * band_lost(0.8, 7.0, foot, 1.6) + strands_share * strands_share * band_lost(0.17, 2.4 * reach, foot, 1.6);
    float fine = 0.0;
    if (!LOW) {
        const float3 threads = fall_band(q, speed, 0.06, pace_of(f.clock, speed, 0.8 * reach), foot, seed + 29u), drops = fall_band(q, speed, 0.022, pace_of(f.clock, speed, 0.24), foot, seed + 31u);
        // torn water is a wool of drops: as long as it is wide
        const float3 wool = torn > 0.01 ? fall_band(q, speed, 0.34, pace_of(f.clock, speed, 0.7), foot, seed + 37u) : float3(0.0, 0.0, 0.0);
        const float threads_share = 0.3 + 1.7 * stranded;
        field += threads_share * threads + torn * (1.9 * drops + 1.6 * wool);
        lost += threads_share * threads_share * band_lost(0.06, 0.8 * reach, foot, 1.6) + torn * torn * (3.61 * band_lost(0.022, 0.24, foot, 1.6) + 2.56 * band_lost(0.34, 0.7, foot, 1.6));
        lost += clumped * clumped * (1.44 * band_lost(0.85, 2.4 * reach, foot, 1.2) + 0.81 * band_lost(0.27, 0.8 * reach, foot, 1.2));
        fine = threads.x + 0.6 * drops.x;
        // clumps: great ones of half a metre by two, small ones between them; what tears the water tears their sides too
        if (clumped > 0.0) {
            const float2 frayed = q + float2(0.5 * strands.x + 0.4 * threads.x, (1.6 * strands.x + 1.2 * threads.x + 0.8 * drops.x) / max(speed, 1.0));
            field.x += clumped * (1.2 * fall_clumps(frayed, 0.85, pace_of(f.clock, speed, 2.4 * reach), foot, seed + 19u) + 0.9 * fall_clumps(frayed, 0.27, pace_of(f.clock, speed, 0.8 * reach), foot, seed + 23u));
        }
    }
    // the sides come apart into threads
    const float room = side_room(aired), inside = at.z + room * (1.0 + 1.7 * strands.x + 2.8 * fine);
    field.x -= 5.5 * smoothstep(1.9 * room, 0.0, inside);
    Sheet s;
    // the water's own drops hide what stands behind them, the finer the more
    const float share = layer == 1u ? 1.0 - 2.0 * loose : (layer == 3u ? 0.02 : loose), grain = layer == 1u ? lerp(60.0, 420.0, smoothstep(0.3, 3.0, parted)) : 500.0;
    const float body = share * thick * grain * exp(-0.25 * stranded - 0.3 * clumped);
    const float amount = body * exp((layer == 1u ? 1.0 : 0.6) * field.x);
    // the drops' cover at three stands of the lost bands and then its mean: a fall a pixel takes in whole hides as much as its strands do
    const float open = 0.45 * strands.x, apart = sqrt(3.0 * kSpread * lost);
    const float3 seen = (4.0 * drops_at(layer, parted, body, field.x, open, roped) + drops_at(layer, parted, body, field.x - apart, open, roped) + drops_at(layer, parted, body, field.x + apart, open, roped)) / 6.0;
    s.white = seen.x;
    s.film = seen.y;
    float hides = seen.z;
    if (!LOW && torn > 0.01) {
        // what has torn is no ribbon: drops in streaks, many where the water is thick, and the fine ones between them
        const float sway = layer == 1u ? 0.55 : 0.33, many = 1.0 - exp(-1.1 * body * exp(sway * field.x + 0.3 * sway * sway * kSpread * lost)), apart_now = 0.9 * torn;
        const float large = fall_drops(q, 0.070, pace_of(f.clock, speed, 0.60 * reach), pixel, seed + 41u, 0.8 * many), middle = fall_drops(q + 0.013, 0.032, pace_of(f.clock, speed, 0.34 * reach), pixel, seed + 43u, 1.2 * many), little = fall_drops(q + 0.007, 0.015, pace_of(f.clock, speed, 0.20), pixel, seed + 47u, 1.4 * many);
        const float drops = 1.0 - (1.0 - 0.9 * large) * (1.0 - 0.85 * middle) * (1.0 - 0.75 * little) * (1.0 - 0.85 * many * many * many);
        s.white = lerp(s.white, drops, apart_now);
        hides = max(lerp(hides, drops, apart_now), s.film);
    }
    s.albedo = 0.45 + 0.45 * amount / (1.5 + amount);
    s.deep = 0.22 + 0.78 * smoothstep(-1.8, 2.2, field.x);
    s.cover = hides * smoothstep(0.0, max(0.5 * f.closed, 1e-3), at.y) * smoothstep(0.0, 0.35 * room, at.z + room);
    s.slope = clamp(0.03 * field.yz, -1.5, 1.5);
    return s;
}
// At a distance the middle sheet carries the two loose layers as well. Multiply what gets through them.
Sheet merge_layers(Sheet s, float layers, uint layer, float parted, float thick) {
    if (layer != 1u) {
        s.cover *= layers;
        s.white *= layers;
    } else if (layers < 1.0) {
        const float amount = 500.0 * loose_share(parted) * thick;
        const float more = (1.0 - layers) * (1.0 - exp(-2.0 * amount / (1.0 + 0.12 * amount)));
        const float extra = more * (1.0 - s.cover) * smoothstep(0.0, 0.25, s.cover);
        s.cover += extra;
        s.white += extra;
    }
    return s;
}
// The light on the drops of a layer: a strand's side towards the sun is bright and its other in shade, a layer against the sun glows
float3 sheet_light(Sheet s, float3 across, float3 down, float3 plane, float3 to_sun, float3 V, float3 sun, float3 sky) {
    float3 N = normalize(plane - across * s.slope.x - down * s.slope.y);
    float faced = saturate((dot(N, to_sun) + 0.35) / 1.35), behind = saturate(-dot(plane, to_sun));
    float glow = pow(saturate(dot(to_sun, -V)), 4.0);
    return s.albedo * (sun * (faced * s.deep + behind * (0.35 + 0.9 * glow) * exp(-1.6 * s.white)) + sky * (0.25 + 0.75 * s.deep));
}

// ---- the spray: pieces that live their time and begin anew elsewhere ----
static const uint kThrown = 0u, kCloud = 1u, kMist = 2u;
struct Foot { float3 landing, across, along, edge; float4 ledges[4]; float width, hit, energy, spray, mist; float2 wind; uint seed; float4 clock; };
// metres the cloud stands high over a landing: the energy of the water over each metre of the edge, metres fallen times m2/s
float cloud_height(float energy) { return min(0.8 * pow(max(energy, 0.0), 0.88), 40.0); }
// where a piece is, how fast it goes, its half size across and up, its turn, how much it hides, its picture in the book, its seed
struct Piece { float3 place; float3 way; float2 size; float turn; float cover; float frame; float seed; float age; };
// one of them `back` seconds before now
Piece piece_at(Foot f, uint index, uint kind, float back) {
    float own = hash_cell(uint2(index, f.seed), 0x31u + kind);
    // where it strikes a ledge on its way it throws drops and a cloud there too
    const float4 ledge = f.ledges[(index / 3u) & 3u];
    const bool early = kind != kMist && index % 3u == 0u && ledge.w > 0.0;
    float share = 1.0;
    if (early) {
        f.hit = 0.7 * ledge.w;
        f.energy *= saturate(f.hit * f.hit / max(ledge.w * ledge.w + 19.6 * ledge.y, 1.0));
        share = saturate(ledge.w / 6.0) * 0.8;
    }
    const float high = cloud_height(f.energy), falls = max(f.edge.y - f.landing.y, 0.0);
    // drops fly up with a part of the speed they struck with, and the air holds them back
    float thrown = f.hit * (0.10 + 0.34 * own * own);
    thrown /= sqrt(1.0 + thrown * thrown / 144.0);
    float life = kind == kThrown ? 0.15 + 0.224 * thrown : (kind == kCloud ? (1.4 + 1.1 * sqrt(high)) * (0.7 + 0.6 * own) : (4.0 + 2.2 * sqrt(high)) * (0.8 + 0.5 * own));
    ClockCycles c = clock_cycles(f.clock, 1.0 / life);
    float turn = c.fraction + hash_cell(uint2(index, f.seed), 0x35u + kind);
    uint2 cell = uint2(index + f.seed * 977u + 131071u * kind, c.whole + uint(floor(turn)));
    float age = max(frac(turn) - back / life, 0.0), s = age * life;
    float a = hash_cell(cell, 1u) - 0.5, b = hash_cell(cell, 2u), up = hash_cell(cell, 3u), side = hash_cell(cell, 4u) - 0.5;
    float3 sky = float3(0.0, 1.0, 0.0), wind = float3(f.wind.x, 0.0, f.wind.y);
    Piece p;
    p.seed = floor(hash_cell(cell, 7u) * 4095.0);
    p.way = sky;
    p.age = age;
    p.place = early ? f.edge + f.across * (ledge.x + 1.6 * a) + f.along * ledge.z - sky * ledge.y : f.landing + f.across * (a * f.width);
    if (kind == kThrown) {
        // a torn lump of water on its own arc, drawn out along its way; none of its drops larger than some centimetres
        const float large = (0.05 + 0.065 * thrown) * (0.45 + 0.9 * hash_cell(cell, 6u));
        p.way = f.along * ((b - 0.3) * 0.45 * thrown) + f.across * (0.8 * side * thrown) + sky * (thrown - 9.81 * s);
        p.place += f.along * ((b - 0.3) * (0.4 + 0.45 * thrown * s)) + f.across * (0.8 * side * thrown * s) + sky * max(thrown * s - 4.905 * s * s, -0.1);
        p.size = float2(0.80, 1.0 + 0.03 * length(p.way)) * (large * (0.55 + 1.2 * sqrt(age)));
        p.turn = 0.0;
        p.cover = share * f.spray * smoothstep(0.0, 0.10, age) * smoothstep(1.0, 0.3, age) * (0.75 + 0.25 * own);
        p.frame = 9.0 + 22.0 * age;
    } else if (kind == kCloud) {
        // the air the fall drags down rolls out over the pool, mostly ahead of it, and rises as it slows
        // every second one stays where the water strikes: there it boils white
        const bool boils = (index & 1u) == 0u;
        float2 way = normalize(float2(2.4 * side + 0.8 * a, 0.25 + b));
        float gone = (boils ? 0.05 : 0.24) * f.hit * (1.0 - exp(-0.9 * s)) / 0.9;
        p.size = float2(1.15, 1.0) * (high * (boils ? lerp(0.08, 0.17 + 0.10 * own, sqrt(age)) : lerp(0.16, 0.40 + 0.2 * own, sqrt(age))));
        p.place += (f.across * way.x + f.along * way.y) * (gone * (0.35 + 0.65 * up)) + sky * (0.45 * p.size.y + (boils ? 0.45 : 1.15) * high * up * age) + wind * (s * saturate(0.4 * s) * (boils ? 0.3 : 1.0));
        p.turn = 6.28 * hash_cell(cell, 8u) + 0.7 * (up - 0.5) * age;
        // a low fall has its white roller and no cloud over it
        p.cover = share * f.spray * (boils ? smoothstep(0.1, 0.8, f.energy) : smoothstep(1.0, 9.0, f.energy)) * smoothstep(0.0, 0.2, age) * (1.0 - age) * (boils ? 0.95 : (1.0 - 0.5 * age) * 0.62) * (0.7 + 0.5 * own);
        // it belongs to the water that lands: thinner the farther it has gone, no puff stands alone beside the fall
        const float3 off = p.place - (early ? f.edge + f.across * ledge.x + f.along * ledge.z - sky * ledge.y : f.landing);
        p.cover *= smoothstep(0.85 * high + 0.5, 0.1 * high, length(float2(max(abs(dot(off, f.across)) - 0.5 * f.width, 0.0), dot(off, f.along))));
        p.frame = 32.0 + 31.0 * age;
    } else {
        // what stays in the air goes with the wind, and widens on its way
        // the air the fall drags down pushes it out over the pool, and it climbs to a third or a half of the fall
        float pushed = 0.30 * f.hit * (1.0 - exp(-0.4 * s)) / 0.4 * 0.5, climbs = max(high, min(0.42 * falls, 3.0 * high));
        p.size = float2(1.6, 1.0) * (high * lerp(0.3, 0.95, sqrt(age)));
        p.place += f.along * (pushed * (0.3 + b)) + f.across * (1.6 * side * pushed) + sky * (0.25 * high + climbs * up * age) + wind * (s * saturate(0.3 * s));
        p.turn = 6.28 * b + 0.5 * side * age;
        // the same water in more and more air
        const float thinner = 0.42 / lerp(0.3, 0.95, sqrt(age));
        const float2 gone = (p.place - f.landing).xz;
        p.cover = f.mist * smoothstep(0.0, 0.12, age) * (1.0 - age) * (1.0 - 0.6 * up * age) * (0.52 + 0.2 * own) * min(thinner * thinner, 1.0) * smoothstep(0.8 * falls + 6.0, 0.3 * falls, length(gone));
        p.frame = 32.0 + 31.0 * frac(own + 0.8 * age);
    }
    return p;
}
// A piece's last picture in the book, which is the mark of its kind too: the mist shares the cloud's and carries half more. No number comes
// through a triangle exact, so a mark a little below its own is still its own.
static const float kMarks[3] = { 31.0, 63.0, 63.5 };
float last_picture(float mark) { return floor(mark + 0.25); }
uint kind_of(float mark) { return mark < 40.0 ? kThrown : (mark < 63.25 ? kCloud : kMist); }
// the cosine and sine of a piece's turn in the picture: a thrown one points along its way
float2 piece_turn(Piece p, uint kind, float3 right, float3 up) {
    float2 seen = float2(dot(p.way, up), -dot(p.way, right));
    return kind == kThrown ? seen / max(length(seen), 1e-3) : float2(cos(p.turn), sin(p.turn));
}
// how much of a piece is left at a place on its square: it thins out to nothing well before the edge
float piece_window(float2 at) { float d = saturate(1.0 - dot(at, at)); return d * d * (3.0 - 2.0 * d); }
// A piece stands for its share of a group. Blend the same transmission as that many pieces over one another.
float merged_cover(float cover, float weight) {
    return weight == 1.0 ? saturate(cover) : 1.0 - pow(max(saturate(1.0 - cover), 1e-6), weight);
}
// What is left of a piece at a place on its square: finer than its picture, torn into drops where water is thrown, into wisps in a cloud
float piece_torn(float2 at, uint kind, float seed, float age, float body, float pixels) {
    const uint2 shift = uint2(uint(seed), 61u + kind);
    if (kind == kThrown) {
        const float clump = foam_noise(at * float2(3.4, 2.6) + float2(0.0, 1.2 * age), shift), thick = body * smoothstep(0.15, 0.75, clump);
        // the drops fly apart as the lump ages; a drop is a streak as long as the picture is open
        const float2 apart = at / (0.7 + 0.5 * age);
        const float2 slant = float2(apart.x + 0.31 * apart.y, apart.y - 0.17 * apart.x), other = float2(apart.x - 0.23 * apart.y, apart.y + 0.13 * apart.x);
        const float large = drops_in(slant * float2(11.0, 6.5), shift, 0.9 * thick, 11.0 * pixels), middle = drops_in(other * float2(23.0, 12.0) + 0.37, shift + 5u, 1.3 * thick, 23.0 * pixels), fine = drops_in(slant * float2(47.0, 26.0) + 0.71, shift + 9u, 1.6 * thick, 47.0 * pixels);
        return 1.0 - (1.0 - 0.9 * large) * (1.0 - 0.85 * middle) * (1.0 - 0.7 * fine) * (1.0 - 0.75 * thick * clump);
    }
    const float2 q = at * 2.2 + float2(0.0, -1.3 * age);
    const float2 warp = float2(foam_noise(0.9 * q + 3.0, shift), foam_noise(0.9 * q + 19.0, shift)) - kNoise, bent = q + 0.9 * warp + 0.35 * (float2(foam_noise(2.3 * q + 31.0, shift), foam_noise(2.3 * q + 43.0, shift)) - kNoise);
    const float n = 0.55 * foam_noise(bent, shift) + 0.29 * foam_noise(2.4 * bent + 5.0, shift) + 0.16 * foam_noise(5.3 * bent + 11.0, shift);
    // no round outline: what thins it out at its rim is bent too
    const float rim = piece_window(1.15 * at + 0.8 * warp);
    return smoothstep(0.70 - 0.62 * body, 1.12 - 0.62 * body, n + 0.10) * saturate(0.15 + 1.6 * rim);
}
// How deep a place lies in the cloud towards the sun: a soft heap over the landing, thickest where the water strikes
float cloud_depth(float3 from, float3 across, float3 along, float width, float high, float3 to_sun) {
    const float3 size = float3(0.5 * width + 0.45 * high, 0.55 * high, 0.65 * high) + 0.3;
    const float3 p = float3(dot(from, across), from.y - 0.15 * high, dot(from, along) - 0.2 * high) / size;
    float3 s = float3(dot(to_sun, across), to_sun.y, dot(to_sun, along)) / size;
    s /= max(length(s), 1e-4);
    const float ahead = dot(p, s), e = 1.13 * ahead;
    return min(0.2 * high, 1.4) * exp(-max(dot(p, p) - ahead * ahead, 0.0)) * (1.0 - e / sqrt(1.0 + e * e));
}
// The light of a piece from its two pictures (light from the right, above and before it; from the left, below and behind) in its frame;
// `deep` is what the cloud before it takes of the sun
float3 piece_light(float3 positive, float3 negative, float3 right, float3 up, float3 before, float3 to_sun, float3 V, float3 sun, float3 sky, float3 ground, float deep) {
    float3 way = float3(dot(to_sun, right), dot(to_sun, up), dot(to_sun, before)), share = way * way;
    float lit = saturate(dot(share, select(way > 0.0, positive, negative)));
    // drops throw most of the light on in its own way: bright against the sun
    float ahead = saturate(dot(to_sun, -V));
    float bright = 0.90 + 0.35 * ahead * ahead + 1.6 * pow(ahead, 7.0);
    // what the drops before it take comes on from drop to drop, softer and from every side
    float direct = 0.8 * lit * exp(-deep) * bright, handed = 0.50 * sqrt(lit) * exp(-0.2 * deep);
    return sun * (direct + handed) + sky * (0.30 + 0.70 * positive.y) * (0.45 + 0.55 * exp(-0.5 * deep)) + ground * (0.25 + 0.75 * negative.y);
}
// The rainbow in drops the sun lights: only where the ray meets the light at its angle, red at 42.4 degrees from the shadow's side
float3 rainbow(float3 to_sun, float3 V) {
    float turned = acos(clamp(dot(to_sun, V), -1.0, 1.0)) * 57.29578;
    float3 off = (turned - float3(42.2, 41.4, 40.6)) / float3(0.75, 0.7, 0.75);
    float3 first = exp(-off * off);
    off = (turned - float3(50.6, 52.0, 53.6)) / float3(1.3, 1.2, 1.3);
    return first + 0.18 * exp(-off * off) + 0.07 * smoothstep(42.0, 30.0, turned);
}

// ---- the pool ----

// Foam is a net of bubbles `wide` metres apart: 0 in the middle of a bubble, near 1 in the walls between them, 0.5 where a pixel
// cannot show them. source: worley1996, own, manual 37 "How it is drawn"
float foam_cells(float2 at, float wide, uint2 shift, float pixels) {
    const float2 p = at / wide - 0.5, first = floor(p);
    float nearest = 4.0;
    for (uint k = 0u; k < 4u; ++k) {
        const float2 cell = first + float2(float(k & 1u), float(k >> 1u));
        const uint2 own = uint2(int2(cell)) + shift;
        const float2 off = p - cell - 0.76 * (float2(hash_cell(own, 0x71u), hash_cell(own, 0x72u)) - 0.5);
        nearest = min(nearest, dot(off, off) * (0.75 + 0.9 * hash_cell(own, 0x73u)));
    }
    return lerp(saturate(1.15 * sqrt(nearest)), 0.5, saturate(1.6 * pixels / wide - 0.4));
}
struct Boil { float cover; float white; float2 slope; float ring; float milk; float near; };
// `q`: metres across and along from the middle of the landing; `drift` the pool's own flow in the same frame; `run_out` the metres the
// foam reaches from the landing and down the flow; `pixels` the metres a pixel spans there
Boil boil_at<let LOW : bool>(float2 q, float width, float hit, float energy, float2 drift, float2 run_out, float gain, uint seed, float4 clock, float pixels) {
    float beside = max(abs(q.x) - 0.5 * width, 0.0), away = length(float2(beside, q.y > 0.0 ? q.y : 1.6 * q.y));
    float2 out_way = float2(q.x > 0.0 ? beside : -beside, q.y) / max(away, 0.05);
    // metres down the flow from the landing, and beside its line
    float speed = length(drift);
    float2 flow = speed > 0.02 ? drift / speed : float2(0.0, 1.0);
    float down = dot(q, flow), aside = max(abs(dot(q, float2(-flow.y, flow.x))) - 0.5 * width - 0.22 * max(down, 0.0), 0.0);
    float near = saturate(1.0 - away / run_out.x);
    float tail = run_out.y > 0.0 ? saturate(1.0 - max(down, 0.0) / run_out.y) * step(-run_out.x, down) * smoothstep(2.5, 0.0, aside) : 0.0;
    Boil o;
    o.cover = o.white = o.ring = o.milk = o.near = 0.0;
    o.slope = float2(0.0, 0.0);
    if (near <= 0.0 && tail <= 0.0) return o;
    // the water runs out from the landing and slows down on its way, then the pool's own flow carries it
    float2 run = out_way * (0.2 * hit * near * near + 0.12 * near) + drift;
    float lace = 0.0, patches = 0.0, boils = 0.0, uneven = 0.0;
    // two phases that begin anew by turns, each time elsewhere in the pattern
    for (uint k = 0u; k < 2u; ++k) {
        ClockCycles c = clock_cycles(clock, 0.4);
        float t = c.fraction + 0.5 * float(k);
        uint2 cell = uint2(seed + 31u * k, c.whole + uint(floor(t)));
        t = frac(t);
        float2 at = q - run * ((t - 0.5) / 0.4);
        uint2 shift = uint2(uint(hash_cell(cell, 5u) * 65535.0), uint(hash_cell(cell, 6u) * 65535.0));
        float w = 1.0 - abs(2.0 * t - 1.0);
        const float broad = foam_noise(at / 1.9, shift + 5u);
        patches += w * broad;
        // the bubbles open as the foam thins out: small ones in the walls of the great, then the walls alone, then nothing
        if (LOW) {
            const float fine = lerp(foam_noise(at / 0.15, shift + 43u), kNoise, saturate(pixels / 0.12 - 0.4));
            lace += w * foam_cells(at + (broad - kNoise) * float2(0.9, -0.7) + (fine - kNoise) * float2(0.16, 0.13), 0.36, shift, pixels);
            boils += w * fine;
        } else {
            at += 0.32 * (float2(foam_noise(at / 0.6, shift + 3u), foam_noise(at / 0.6 + 11.0, shift + 3u)) - kNoise);
            lace += w * (0.56 * foam_cells(at, 0.80, shift, pixels) + 0.44 * foam_cells(float2(0.8 * at.x + 0.6 * at.y, 0.8 * at.y - 0.6 * at.x), 0.30, shift + 17u, pixels));
            boils += w * foam_cells(float2(0.6 * at.x - 0.8 * at.y, 0.6 * at.y + 0.8 * at.x), 0.115, shift + 41u, pixels);
            uneven += w * lerp(foam_noise(at / 0.13, shift + 43u), kNoise, saturate(pixels / 0.10 - 0.4));
        }
    }
    if (LOW) uneven = patches;
    // rings: every blow of the falling clumps sends one out, broken along its way round
    // waves as long as the blow is hard, at the pace such waves have on deep water
    const float crests = clamp(0.5 * pow(max(energy, 0.05), 0.4), 0.3, 4.0);
    ClockCycles beat = clock_cycles(clock, sqrt(1.5613 / crests));
    float round_at = atan2(out_way.x, out_way.y), far = away / crests - beat.fraction;
    float waver = foam_noise(float2(round_at * 2.2 + 7.0, floor(far) * 3.7), uint2(seed, 0u - beat.whole)), phase = far + 0.45 * (foam_noise(float2(q.x, q.y) * 0.5, uint2(seed, 9u)) - kNoise);
    float crest = 0.5 + 0.5 * cos(6.2831853 * phase), shown = saturate(1.5 - 2.6 * pixels / crests) * near * (1.0 - 0.75 * near) * 2.2;
    o.ring = pow(crest, 3.0) * shown * (0.35 + 0.65 * waver);
    o.slope = out_way * (sin(6.2831853 * phase) * 0.32 * shown);
    float dense = saturate(gain) * saturate(0.20 * smoothstep(0.0, 0.15, near) + 0.66 * near + 0.5 * tail * tail * (0.35 + 0.65 * patches) + 0.35 * o.ring * near);
    // it thins out from the net's walls: no rim, no hole with a hard side
    const float limit = 1.08 - 0.98 * dense, soft = lerp(0.20, 0.38, saturate(pixels / 0.35));
    const float field = 0.32 * patches + 0.48 * lace + 0.22 * boils + 0.26 * dense * dense;
    o.cover = smoothstep(limit - soft, limit + soft, field) * smoothstep(0.0, 0.30, max(near, tail)) * (0.70 + 0.30 * boils);
    o.white = saturate(0.55 + 0.45 * dense) * (0.72 + 0.35 * lace + 0.25 * boils);
    // where it lands the pool is white water through and through
    const float struck = saturate(gain) * smoothstep(0.34 * run_out.x, 0.06 * run_out.x, away + 0.16 * run_out.x * (patches + lace - 1.0));
    o.cover = lerp(o.cover, 1.0, struck);
    o.white = lerp(o.white, 0.86 + 0.45 * (0.6 * boils + 0.6 * lace + 0.8 * patches - 0.96), struck);
    // the air it carries down stands below the foam and beyond it, a pale cloud in the water
    o.near = max(near, tail);
    o.milk = saturate(gain) * saturate(1.5 * near * near + 0.25 * near + 0.35 * tail * tail) * (0.55 + 0.9 * (patches - 0.5) + 0.25);
    o.slope += float2(patches - kNoise, uneven - kNoise) * (0.5 + 0.9 * near * near);
    return o;
}
