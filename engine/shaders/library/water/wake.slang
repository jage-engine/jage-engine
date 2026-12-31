// The wake field (manual 37, "Wakes"): each vessel's track drawn as one ribbon into camera-centred world-space targets, the pattern
// evaluated from the track's coordinates; additive, so the field is the sum of the tracks. The mips: wake_mips.slang.

static const float kPi = 3.14159265358979;
static const float kGravity = 9.81;
// tan of the Kelvin wedge's half angle, 19.47 degrees: 1 / sqrt(8)
static const float kCusp = 0.35355339;
// the lane's strands' strength (manual 37, "Wakes")
static const float kLaneStrands = 1.3;
// a square: pow of a negative base is undefined on some backends
// source: own, manual 37 "The wake field"
float sq(float x) { return x * x; }

struct WakePush {
    float2 offset;     // the level's centre minus the vertices' anchor, metres (x, z)
    float scale;       // 2 / the level's extent
    float texel;       // m per texel of the level
    float4 hull;       // length, beam, bluntness, propeller
    float4 info;       // the track's oldest age, the cap's length ahead of the bow, unused, unused
};
ConstantBuffer<WakePush> gPush;

struct WakeIn {
    float2 position : POSITION;   // x and z relative to the anchor
    float4 track : TEXCOORD0;     // s (m behind the bow), y (m to the side), age (s), speed through the water (m/s)
    float4 frame : TEXCOORD1;     // the water's moment (s, periodic), half width (m), the astern direction x and z
    float load : TEXCOORD2;       // the propeller's load when the sample was laid, 0 to 1
};
struct WakeOut {
    float4 position : SV_Position;
    float4 track : TEXCOORD0;
    float4 frame : TEXCOORD1;
    float load : TEXCOORD2;
};

// source: own, manual 37 "The wake field"
[shader("vertex")]
WakeOut vsWake(WakeIn i) {
    WakeOut o;
    float2 p = (i.position - gPush.offset) * gPush.scale;
    o.position = float4(p.x, p.y, 0.5, 1.0);
    o.track = i.track;
    o.frame = i.frame;
    o.load = i.load;
    return o;
}

// a lattice hash periodic in x over 4096 cells, so the moment's wrap shows no seam
// source: hayes2023, own, manual 37 "The wake field"
float hash2(int2 c) {
    uint x = uint(c.x & 4095), y = uint(c.y + 65536);
    uint h = x * 0x8da6b343u ^ y * 0xd8163841u;
    h = (h ^ (h >> 13u)) * 0x5bd1e995u;
    h ^= h >> 15u;
    return float(h & 0xFFFFFFu) / 16777215.0;
}
// source: own, manual 37 "The wake field"
float value_noise(float2 p) {
    float2 f = p - floor(p);
    int2 c = int2(floor(p));
    float2 u = f * f * (3.0 - 2.0 * f);
    float a = hash2(c), b = hash2(c + int2(1, 0)), d = hash2(c + int2(0, 1)), e = hash2(c + int2(1, 1));
    return lerp(lerp(a, b, u.x), lerp(d, e, u.x), u.y);
}
// noise whose cells the level's texels cannot hold fades to its mean
// source: own, manual 37 "The wake field"
float banded_noise(float2 p, float cell, float texel) {
    float keep = 1.0 - smoothstep(1.5, 3.0, texel * 2.0 / cell);
    return lerp(0.5, value_noise(p), keep);
}

// The wake at a point of a track: height, its slope along (astern) and across (towards +y), foam, turbulence.
struct WakeValue { float height; float2 slope; float foam; float turbulence; float crest; };  // crest: slope on the crests' faces

// A wavelet on crest `n` at `along` (m): runs of 0.8 to 1.8 wavelengths, a quarter left out, 0.75 to 1.25 high under a Hann
// window (zero, with zero slope, at both ends); `turn` its crest's turn, -0.5 to 0.5
float wavelet(float n, float along, float lambda, int own, out float turn) {
    // source: mathworks-hann, own, manual 37 "The wake field"
    int ni = int(n);
    float lw = (0.8 + 1.0 * hash2(int2(ni, own))) * lambda;
    float u = along / lw + hash2(int2(ni, own + 1));
    float j = floor(u), f = u - j;
    int ji = int(j) * 3 + own;
    turn = hash2(int2(ni, ji + 2)) - 0.5;
    float present = hash2(int2(ni, ji + 3)) > 0.25 ? 1.0 : 0.0;
    float w = sin(kPi * f);
    return present * (0.75 + 0.5 * hash2(int2(ni, ji + 4))) * w * w;
}

// One Kelvin system: crests cut into wavelets (divergent everywhere, transverse near the cusp) under a slow drift; what a coarse
// level (texels from 1.5 m) cannot hold becomes turbulence, a far arm's tone; a fine level drops it (manual 37, "Wakes").
void kelvin_system(inout WakeValue v, float T, float t, float s, float k0, float amplitude, float age, float texel, float side, bool divergent, float drift) {
    // source: dlmf-kelvin, own, manual 37 "The wake field"
    float c = rsqrt(1.0 + T * T), sn = T * c;
    float k = k0 / (c * c);
    // the phase k0 (x cos + y sin) / cos^2 with x = -s astern, stationary in theta: its crests curve into the cusp
    float phase = k0 * s * (c - t * sn) / (c * c) + 1.2 * drift;
    // shorter waves die sooner: a metre-long wave in about 40 s, the cusp waves of a cargo vessel over minutes
    float tau = 300.0 / (1.0 + k);
    float band = 1.0 - smoothstep(0.25, 0.5, k * texel / kPi);
    // the divergent waves inside the wedge are shorter and lower: their slope stays near the cusp's
    float a = amplitude * exp(-age / tau) * (divergent ? min(1.0, 1.5 * c * c) : 1.0) * (1.0 + 0.5 * drift);
    if (!(a > 1e-5)) return;
    float feather = divergent ? 1.0 : smoothstep(0.5 * kCusp, kCusp, t);
    float bend = 0.0;
    if (feather > 0.0) {
        // each crest its own run of lens-shaped wavelets as long as the cusp's waves make them; across a trough the two crests'
        // amplitudes meet halfway, so the profile across stays smooth; a wavelet turns its crest by up to 0.35 rad
        float lambda = max(2.0 * kPi / k, (2.0 / 3.0) * 2.0 * kPi / k0);
        float along = atan(T) * 0.7 * s;
        int own = (side > 0.0 ? 1 : 0) * 101 + (divergent ? 0 : 211);
        float cyc = phase / (2.0 * kPi) + 0.5;
        float n = floor(cyc), f = cyc - n;
        float m = f < 0.5 ? n - 1.0 : n + 1.0;
        float tn, tm;
        float an = wavelet(n, along, lambda, own, tn), am = wavelet(m, along, lambda, own, tm);
        float meet = smoothstep(0.15, 0.5, abs(f - 0.5));
        float lens = lerp(an, 0.5 * (an + am), meet);
        bend = 0.7 * feather * tn;
        // band-limited to the level: a wavelet's rise (half its length) takes at least four texels, else it fades to the mean
        float hold = smoothstep(4.0, 6.0, 0.5 * 0.8 * lambda / texel);
        a *= lerp(1.0, 1.9 * lens, feather * hold);
    }
    v.turbulence += (1.0 - band) * saturate(a * k / 0.05) * 0.35 * smoothstep(1.0, 1.5, texel);
    a *= band;
    if (!(a > 1e-5)) return;
    float sp = sin(phase), cp = cos(phase);
    // a peaked, trochoid-like crest: the second harmonic sharpens the crests and flattens the troughs where the level holds it
    float q = 0.3 * (1.0 - smoothstep(0.25, 0.5, 2.0 * k * texel / kPi));
    float s2 = 2.0 * sp * cp, c2 = cp * cp - sp * sp;
    v.height += a * (cp + q * c2);
    // the phase's gradient is the wave vector k (cos theta, -sin theta) in s and |y|
    float cb = cos(bend), sb = sin(bend);
    float2 g = -a * k * (sp + 2.0 * q * s2) * float2(c * cb - sn * sb, -(sn * cb + c * sb) * side);
    v.slope += g;
    v.crest += length(g) * smoothstep(0.0, 0.7, cp);
}

// The lane's foam as the river's (water_surface.slang shear_foam): thin lines 4 m along the track by 0.3 m across with an octave
// of 1.4 by 0.1 m, gathered into strands 30 m by 2 m; `density` (0 to 1) lowers the lines' threshold and raises their sub-texel cover
float lane_streaks(float along_m, float y, float texel, float density) {
    // source: own, manual 37 "The wake field"
    float fine = lerp(value_noise(float2(along_m / 1.4, y / 0.1) + 41.3), 0.5, saturate(texel / 0.1 - 0.5));
    float g = 0.65 * value_noise(float2(along_m / 4.0, y / 0.3) + 3.7) + 0.35 * fine;
    float strand = smoothstep(0.3, 0.7, value_noise(float2(along_m / 30.0, y / 2.0) + 17.9));
    float threshold = 0.75 - 0.35 * density * strand, fw = clamp(texel / 0.3 * 0.25, 0.015, 0.25);
    float cover = lerp(0.1, 0.3, density * strand);
    return lerp(smoothstep(threshold - fw, threshold + fw, g), cover, saturate(texel / 0.4 - 0.3)) * (0.5 + 0.5 * density * strand);
}

// source: dlmf-kelvin, own, manual 37 "The wake field"
WakeValue wake_value(float s, float y, float age, float U, float moment, float half_width, float texel, float load) {
    // ahead of the vessel the ribbon carries the moment the water reaches it as a negative age
    age = max(age, 0.0);
    WakeValue v;
    v.height = 0.0;
    v.crest = 0.0;
    v.slope = float2(0.0, 0.0);
    v.foam = 0.0;
    v.turbulence = 0.0;
    float L = max(gPush.hull.x, 0.5), B = max(gPush.hull.y, 0.2), blunt = saturate(gPush.hull.z), prop = saturate(gPush.hull.w);
    float oldest = max(gPush.info.x, 1e-3), cap = max(gPush.info.y, 1e-3);
    float ay = abs(y), side = y < 0.0 ? -1.0 : 1.0;
    float moving = smoothstep(0.3, 0.8, U);
    float froude = U / sqrt(kGravity * L);
    float head = U * U / kGravity;
    // the noise's coordinates: the moment the vessel passed (4 cells a second along) and metres across, both the water's
    float along = moment * 4.0, cell_along = max(U, 0.5) * 0.25;

    // the contact band around the hull's outline: damped ripples at rest, broken foam on the shoulders and sides under way
    float bow = max(L * 0.16 * (1.0 - 0.75 * blunt), 0.04 * L);
    float hw = 0.5 * B * sqrt(saturate(s / bow)) * (1.0 - 0.25 * (1.0 - blunt) * smoothstep(0.85 * L, L, s));
    float sc = clamp(s, 0.0, L);
    float hc = 0.5 * B * sqrt(saturate(sc / bow)) * (1.0 - 0.25 * (1.0 - blunt) * smoothstep(0.85 * L, L, sc));
    float outside = (s >= 0.0 && s <= L) ? ay - hw : length(float2(s - sc, max(ay - hc, 0.0)));
    float band_width = 0.3 + 1.2 * smoothstep(0.0, 6.0, U);
    float contact = outside <= 0.0 ? 1.0 : exp(-outside / band_width);
    float shoulder = 1.0 - smoothstep(0.1 * L, 0.45 * L, s);
    v.turbulence += contact * (0.45 + 0.35 * moving);
    if (contact * moving > 1e-3) {
        // thin broken lines along the hull: the ridges of a noise drawn out along the track, never a patch
        float streak = banded_noise(float2(along * 0.5, y * 2.5), cell_along * 2.0, texel);
        float spray = smoothstep(0.8, 0.95, 1.0 - abs(streak - 0.5) * 2.0) * smoothstep(0.35, 0.6, banded_noise(float2(along * 1.5, y * 1.6), cell_along * 0.67, texel));
        v.foam += contact * moving * spray * (0.25 + 0.55 * shoulder) * smoothstep(0.8, 3.0, U);
    }

    // the stern: what lies behind it counts from when the stern passed, the lane from 1.2 beams wide to about 2 at a kilometre
    float aft = s - L;
    float age_stern = max(age - 0.5 * L / max(U, 0.5), 0.0);
    float lane_half = 0.5 * B * (1.2 + 0.25 * pow(max(aft, 0.0) / B, 0.2));
    float lane = (1.0 - smoothstep(0.55, 1.0, ay / lane_half)) * smoothstep(-0.2 * L, 0.05 * L, aft);

    // the Kelvin pattern of deep water: transverse and divergent systems inside the 19.47 degree wedge from the bow, each by the
    // length Froude number: a slow long hull makes short divergent waves and weak transverse ones, a launch at the hump both
    if (s > 0.25 && U > 0.3) {
        float k0 = kGravity / (U * U);
        float t = ay / s;
        float D = sqrt(max(0.0, 1.0 - 8.0 * t * t));
        float ks = k0 * s;
        float width = 0.01 + 0.5 * pow(max(ks, 1.0), -2.0 / 3.0);
        float beyond = max(t - kCusp, 0.0) / width;
        float cusp = exp(-beyond * beyond) * (1.0 + 0.4 * exp(-sq((t - kCusp) / (2.0 * width))));
        // stationary phase holds from about half a hull astern: nearer the hull the bow wave and the contact band carry the water
        float ramp = smoothstep(0.05 * L, 0.6 * L, s) * moving * cusp;
        float far = max(s, 0.3 * L) / L;
        // wave heights (crest to trough) at a hull length: U^2/g (0.11 (0.4 + 1.1 Fl) + 0.08 smoothstep(0.18, 0.36, Fl)), the wave making
        // rising steeply towards the hump; divergent falling as s^(-1/3), transverse as s^(-1/2)
        float h0 = head * (0.11 * min(0.4 + 1.1 * froude, 1.0) + 0.08 * smoothstep(0.18, 0.36, froude)) * (0.8 + 0.25 * blunt);
        // the divergent waves read along the arms: inside the wedge they are a fraction of the cusp's
        float divergent = 0.4 * h0 * pow(far, -1.0 / 3.0) * (0.1 + 0.9 * smoothstep(0.6 * kCusp, kCusp, t));
        float transverse = 0.4 * h0 * (0.1 + 1.1 * smoothstep(0.15, 0.5, froude)) * pow(far, -0.5) * (1.0 - 0.6 * lane * (1.0 - smoothstep(0.2, 0.4, froude)));
        float tt = max(t, 1e-4);
        // the slow modulation: a cell every 20 s of the water's moment and every 50 m across
        float drift = value_noise(float2(moment * 0.05, y * 0.02 + side * 11.0)) - 0.5;
        kelvin_system(v, 2.0 * t / (1.0 + D), t, s, k0, transverse * ramp, age, texel, side, false, drift);
        kelvin_system(v, (1.0 + D) / (4.0 * tt), t, s, k0, divergent * ramp, age, texel, side, true, drift);
    }

    // the bow: a cushion and a crest each side; white as a curl at a blunt stem above 14 km/h, sheets at a launch's hump
    // (culled past five of its spreads; the stern wave past three of its widths)
    if (moving > 0.0 && s < 5.0 * (0.25 * L + 2.0 * B)) {
        float hb = 0.35 * 0.5 * head * (0.35 + 0.65 * blunt) * moving;
        float spread = 0.25 * L + 2.0 * B;
        float sp = max(s, 0.0);
        // the crest's ridge sheds into the first divergent crest within about one and a half cusp wavelengths, turning outwards,
        // its height broken along it into a few humps (a straight ridge from the stem reads as a ray)
        float shed = min(spread, 1.5 * (2.0 / 3.0) * 2.0 * kPi * head);
        float humps = 0.55 + 0.9 * smoothstep(0.3, 0.7, banded_noise(float2(along * 0.5, side * 13.0), cell_along * 2.0, texel));
        float env = exp(-sp / shed) * smoothstep(-0.3 * B, 0.0, s) * humps;
        float turn = 0.3 + 0.25 * smoothstep(0.0, 2.0 * shed, sp);
        float yc = 0.5 * B * (0.6 + 0.4 * blunt) + sp * turn;
        float wb = 0.25 * B + 0.05 * sp;
        float r = (ay - yc) / wb, r2 = r + 1.4;
        float e1 = exp(-r * r), e2 = exp(-r2 * r2);
        float profile = e1 - 0.45 * e2;
        float dprofile = (-2.0 * r * e1 + 0.9 * r2 * e2) / wb;
        float denv = s > 0.0 ? -1.0 / shed : 0.0;
        v.height += hb * env * profile;
        v.slope += hb * float2(env * (denv * profile - dprofile * turn), env * dprofile * side);
        float hump = hb * 0.6 * exp(-sq(s / (0.4 * B))) * exp(-sq(ay / (0.5 * B))) * (s < 0.0 ? 1.0 : exp(-s / (0.2 * B)));
        v.height += hump;
        v.slope += hump * float2(s < 0.0 ? -2.0 * s / sq(0.4 * B) : -1.0 / (0.2 * B), -2.0 * y / sq(0.5 * B));
        float white = blunt * smoothstep(3.9, 5.0, U) + (1.0 - blunt) * smoothstep(0.35, 0.5, froude);
        // a curl breaking in patches along the stem's first metres, never a continuous white line
        float crest = white * exp(-sp / 3.0) * smoothstep(-0.3 * B, 0.0, s) * exp(-1.5 * r * r);
        v.foam += crest * smoothstep(0.4, 0.75, banded_noise(float2(along * 2.0, y * 2.0), cell_along * 0.5, texel));
    }

    // the stern wave: a transverse crest across the lane 0.6 transverse wavelengths behind the transom, from Fl 0.2, capped at the hump
    if (U > 0.3 && abs(aft - 1.2 * kPi * head) < 1.5 * kPi * head) {
        float lt = 2.0 * kPi * head;
        float hs = 0.5 * 0.25 * head * smoothstep(0.2, 0.45, froude) * moving;
        float r = (aft - 0.6 * lt) / (0.25 * lt);
        float across = exp(-sq(ay / (1.2 * lane_half)));
        float e = exp(-r * r) * across;
        v.height += hs * e;
        v.slope += hs * float2(-2.0 * r / (0.25 * lt) * e, -2.0 * y / sq(1.2 * lane_half) * e);
        v.foam += smoothstep(0.45, 0.6, froude) * e * exp(-age_stern / 3.0) * smoothstep(0.4, 0.75, banded_noise(float2(along * 1.5, y * 1.5), cell_along * 0.67, texel));
    }

    // the lane: churned smooth for minutes (turbulence, not foam); the propeller's white boil 15 to 60 m behind the stern, patches
    // fading in 3 to 10 s, bubbles in about 2 s
    if (lane > 0.0) {
        float laneway = smoothstep(0.3, 0.8, U);
        float spreadout = (0.5 * B) / lane_half;
        float2 q = float2(along, y * spreadout);
        // lace: the ridges of one noise cut by a second, stretched along the track as the foam ages into streaks, with holes
        float stretch = 1.0 / (1.0 + 0.35 * age_stern);
        float2 ql = float2(along * stretch, y * spreadout);
        float r1 = banded_noise(ql * 0.9 + float2(3.0, 7.0), cell_along / (0.9 * stretch), texel);
        float r2 = banded_noise(ql * 2.3 + float2(19.0, 5.0), cell_along / (2.3 * stretch), texel);
        float ridge = 1.0 - abs(r1 - 0.5) * 2.0;
        float lace = smoothstep(0.55, 0.8, ridge) * smoothstep(0.3, 0.6, r2);
        float holes = smoothstep(0.62, 0.72, banded_noise(ql * 0.45 + float2(41.0, 13.0), cell_along / (0.45 * stretch), texel));
        float patches = lace * (1.0 - holes) * (1.0 - smoothstep(3.0, 10.0, age_stern));
        float flecks = smoothstep(0.8, 0.9, banded_noise(q * 3.0 + float2(5.0, 11.0), cell_along / 3.0, texel)) * exp(-age_stern / 2.0) * 0.5;
        // the meander and body of the lane: smooth water for minutes (turbulence), aerated and turbid near the stern
        float meander = 0.85 + 0.3 * banded_noise(float2(along * 0.08, side * 7.0), cell_along / 0.08, texel);
        float body = (1.0 - smoothstep(0.5 * meander, meander, ay / lane_half)) * smoothstep(-0.2 * L, 0.05 * L, aft);
        // churned smooth: strongest over the first 100 to 200 m astern, fading over 0.5 to 1.2 km
        v.turbulence += body * (0.55 + 0.45 * exp(-max(aft, 0.0) / 150.0)) * exp(-age_stern / 240.0) * (0.6 + 0.3 * prop) * laneway;
        // the propeller's wash follows its load, not the speed: at rest under load a jet 15 to 60 m long that slows and widens,
        // under way it trails and fades with the age as the lane does
        float thrust = prop * saturate(load);
        float jet = 15.0 + 45.0 * thrust;
        float widen = 1.0 + max(aft, 0.0) / 40.0;
        float wash = (0.4 + 0.6 * thrust) * step(1e-4, thrust) * exp(-age_stern / 3.0) * (1.0 - smoothstep(0.3 * jet, jet, aft)) * (1.0 - smoothstep(0.3 * widen, 0.8 * widen, ay / lane_half)) * smoothstep(-0.05 * L, 0.02 * L, aft);
        // the lane's strands: densest on the centre line and near the stern, thinning within a minute (some hundreds of metres)
        float density = (1.0 - smoothstep(0.0, 0.9 * meander, ay / lane_half)) * exp(-age_stern / 60.0) * saturate(U / 5.0);
        // the boil's white: lace threads thinning to streaks, no even white under them
        float boil_white = wash * lace * (1.0 - 0.8 * holes);
        v.foam += body * laneway * (patches * 0.7 + flecks) * thrust + boil_white + kLaneStrands * lane_streaks(along * 0.25 * max(U, 0.5), y, texel, density) * body * laneway * exp(-age_stern / 240.0) * (0.3 + 0.7 * thrust);
        v.turbulence += wash;
        // the boil: humps of upwelling, their slope by central differences of their noise
        float step_ = 0.5;
        float2 bq = float2(along * 0.6, y * 0.5);
        float bx = banded_noise(bq + float2(step_, 0.0), cell_along / 0.6, texel) - banded_noise(bq - float2(step_, 0.0), cell_along / 0.6, texel);
        float by = banded_noise(bq + float2(0.0, step_), 2.0, texel) - banded_noise(bq - float2(0.0, step_), 2.0, texel);
        float boil = wash * 0.1;
        v.slope += boil * float2(-bx / (2.0 * step_) * 0.6 / cell_along, by / (2.0 * step_) * 0.5);
    }

    // capillary ripples riding the crests' faces, anchored to the water (0.6 m cells), none where the water is churned smooth
    {
        float rough = saturate(v.crest / 0.04) * (1.0 - saturate(v.turbulence));
        if (rough > 0.0 && texel < 0.3) {
            float2 cq = float2(along * cell_along / 0.6, y / 0.6);
            float e = 0.35;
            float cx = value_noise(cq + float2(e, 0.0)) - value_noise(cq - float2(e, 0.0));
            float cy = value_noise(cq + float2(0.0, e)) - value_noise(cq - float2(0.0, e));
            v.slope += rough * 0.03 * float2(-cx, cy) / (2.0 * e);
        }
    }

    // everything fades to nothing at the track's end, ahead of the cap and before the ribbon's edge
    float ending = 1.0 - smoothstep(0.8 * oldest, 0.97 * oldest, age);
    float front = smoothstep(-cap + 2.5 * texel, -0.4 * cap, s);
    float margin = max(half_width - (0.5 * B + kCusp * max(s, 0.0)), 1e-3);
    float edge = smoothstep(2.5 * texel, 2.5 * texel + 0.5 * margin, half_width - ay);
    float fade = ending * front * edge;
    v.height *= fade;
    v.slope *= fade;
    v.foam *= fade;
    v.turbulence *= fade;
    return v;
}

// the track frame's slope (astern, towards +y) turned into the world's x and z
// source: own, manual 37 "The wake field"
float2 world_slope(WakeValue v, float2 astern) {
    float2 a = normalize(astern + float2(1e-9, 0.0));
    float2 n = float2(-a.y, a.x);
    return v.slope.x * a + v.slope.y * n;
}

// source: own, manual 37 "The wake field"
[shader("fragment")]
float4 fsWake(WakeOut i) : SV_Target0 {
    WakeValue v = wake_value(i.track.x, i.track.y, i.track.z, i.track.w, i.frame.x, i.frame.y, gPush.texel, i.load);
    return float4(world_slope(v, i.frame.zw), v.foam, v.turbulence);
}

// the fine level: the same and the height (metres) the lake's vertices take (manual 37, "Wakes", displacement)
struct WakeHeightOut { float4 field : SV_Target0; float height : SV_Target1; };
// source: own, manual 37 "Displacement"
[shader("fragment")]
WakeHeightOut fsWakeHeight(WakeOut i) {
    WakeValue v = wake_value(i.track.x, i.track.y, i.track.z, i.track.w, i.frame.x, i.frame.y, gPush.texel, i.load);
    WakeHeightOut o;
    o.field = float4(world_slope(v, i.frame.zw), v.foam, v.turbulence);
    o.height = v.height;
    return o;
}
