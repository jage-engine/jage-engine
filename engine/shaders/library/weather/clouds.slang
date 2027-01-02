// The volumetric clouds (manual 38): an adaptive ray march through the clouds' shell at half resolution over the weather
// map and the baked shape noise, cut short by the scene's depth, accumulated per pixel over frames, then composited onto the camera colour.
#define JAGE_SLOTS_2D 12
#define JAGE_SLOTS_2D_WGSL 9
#define JAGE_SLOTS_CUBE 0
#define JAGE_SLOTS_3D 2
#define JAGE_SLOTS_3D_WGSL 1
import bindless;
import bindless_volume;
import sky_clouds;
import field_clouds;
import cloud_shadow;
import cloud_ground;
import aerial;
import jage_shafts;
import rain_clouds;
import weather_zone;
#include "bindless_ops.slang"
#include "camera_depth.slang"

// the forms of the march (manual 38): 0 leaves the land and the spread, or the second layer, out of it
#ifndef JAGE_CLOUD_LAND
#define JAGE_CLOUD_LAND 1
#endif
#ifndef JAGE_CLOUD_SECOND
#define JAGE_CLOUD_SECOND 1
#endif
static const bool kLandForm = JAGE_CLOUD_LAND != 0, kSecondForm = JAGE_CLOUD_SECOND != 0, kCountForm = kLandForm && kSecondForm;
#if JAGE_CLOUD_SECOND
#define JAGE_CLOUD_LOWER(layer) ((layer) == 0u)
#else
#define JAGE_CLOUD_LOWER(layer) true
#endif

struct CloudParams {
    float4 camera;        // xyz the camera's position (x and z from the march's origin, y the height), w the near plane
    float4 right;         // xyz the camera's right times tan(fov / 2) times the aspect, w the far plane
    float4 up;            // xyz the camera's up times tan(fov / 2)
    float4 forward;       // xyz the camera's forward
    float4 sun_dir;       // xyz towards the light that lights the clouds
    float4 sun_irradiance;  // rgb its irradiance at the clouds in display units, w 1 when the light turned
    float4 ambient_top;   // rgb the sky above in display units
    float4 ambient_low;   // rgb the sky near the horizon and the ground bounce
    float4 sky_sun;       // xyz the sky-view table's sun (its azimuth origin), w its horizon below 0 in radians
    float4 cloud;         // coverage, density, the noises' offset along x and z (the march's origin plus the drift, modulo their period)
    float4 slab;          // the lowest base, the shell's thickness, seed, the march's far distance
    float4 target;        // width, height, 1 / width, 1 / height of the pass being drawn
    float4 air;           // the Weather's medium (aerial.slang): rgb Rayleigh's extinction at sea level, a the aerosol's (the fog in it), per metre
    float4 air_heights;   // x Rayleigh's scale height, y the aerosol's, in metres; z the debug mode (CloudDebug); w the shading (CloudShading)
    float4 wind;          // xy a cloud's lean downwind per metre above z (fsMarchField: over the slab's thickness), z the map's types' base, w pixels per history texel
    float4x4 prev_view_projection;  // the last frame's camera, which the history reprojects with
    float4x4 projection;  // this frame's raster projection: the composite over the water places the water's surface in the depth buffer
    float4 history;       // xyz where a point of this frame stood in the last one's world (the drift less the floating-origin move), w 1 with a history
    float4 frame;         // x the march's jitter offset, y march texels per pixel (0.25, 0.5 or 1), z the samples a pixel averages at most less 1, w 1 with a history
    float4 sample;        // xy the pixel of each texel's block the march samples this frame, zw 1 / the frame's width and height
    float4 zones;         // x the weather zones' count, y the medium outside them (extinction per metre at sea level), z the type the map was built at, w the map's types' top (wind.z their base)
    float4 fog_layer;     // the Weather's fog layer: x its extinction per metre at sea level (0: none), y its scale height in metres; z Weather.cloud_light; w the clouds' share while they fade in
    float4 march;         // x the most steps, y the fine step's metres per square root metre of distance, z its least metres, w the empty-space step's factor
    float4 map;           // xy the weather map's corner from the march's origin, less the drift, z 1 / its extent, w 1 / the shape noise's tile
    float4 light;         // x the light march's first step, y its growth, z the long sample's distance, w its length
    float4 light_march;   // x its steps, y those that read the shape noise, z the cone's radius per metre along it, w the jitter of the pixel's own sample
    float4 sun_top;       // rgb the light's irradiance at the shell's top in display units (sun_irradiance: at its base)
    float4 type_column[4];   // the cloud types' anchors: base, thinnest and thickest cloud in metres, anvil
    float4 type_profile[4];  // x the density's ramp at the base, y where it starts to taper, as shares of the column
    float4 quantile[2];      // the eroded shape noise at the quantiles 0, 1/7 to 1 (a cover c thresholds at the 1 - c quantile)
    float4 detail;        // x 1 / the detail noise's tile, y 1 with the detail and 0 without, z and w the distances its fade starts and ends at
    float4 turned;        // xy what the noises' offset lost modulo its period adds to the detail's tiles turned once, zw turned twice
    float4 nearby;        // x the near span's reach in metres (0: none), y and z where its finer octave's fold starts and ends, w the density's fade at the camera
    float4 erosion;       // x the curl's reach in metres, y the clouds' mean sunlight, z the near span's least step, w a fibre's mean
    float4 layers;        // x the alto shell's base, y its top in metres, z its cover (0: none), w the cirrus volume's cover (0: the sky's 2D cirrus)
    float4 layer_march;   // x the alto shell's steps, y the cirrus volume's, z 1 with the far deck, w the cirrus volume's base in metres
    float4 origin;        // xz the march's origin: the camera's spot snapped to the noises' 24 km (the weather zones lie in the world's frame)
    float4 cirrus;        // xy the drift's direction, zw the cirrus noise's offset along and across it (modulo its tile)
    float4 shadow_map;    // the shadow map (manual 38): xy its centre in the march's frame, z the warp's sqrt(a), w 1 / (sqrt(reach + a) - sqrt(a))
    WeatherZoneRecord zone[kWeatherZones];  // the weather zones in blending order: their cover and type over their footprints, their fog along the ray
    float4 shafts, shafts_grid;
    uint4 shafts_volume;
    float4 sun_share;
    CloudLandBlock land;    // the land under the clouds, the clouds' set height, the second layer (manual 38)
    float4 shells;          // the lowest base and highest top of the lower layer and of the second one, 0 0 where a layer is off; slab spans both
    float4 open;            // xy the lower layer's beyond the land and the zones, z 1 where they are less than shells.xy, w 1 with either or with a second layer
    float4 wind_second;     // wind.xyz of the second layer
    float4 second_column[4];  // type_column of the second layer
    float4 rain[4];       // RainField's rows for positions from the march's origin; the rain that falls all over, the most cover, the highest base it comes from, the rain between the showers
    float4 tiles;           // xy the tiles' corner from the march's origin, z tiles per metre, w 1 with them
    float4 spans;           // xy the size of the spans' target, 0 without; z the most a ray of a texel leaves its middle one, per metre; for the tiles xy the place a test empties them round and w how far, in tiles
};
ConstantBuffer<CloudParams> gCloud;

struct CloudZones : IWeatherZones {
    // source: own, manual 38 "The zones on the GPU"
    uint zone_count() { return uint(gCloud.zones.x); }
    // source: own, manual 38 "The zones on the GPU"
    WeatherZoneRecord zone(uint i) { return gCloud.zone[i]; }
};

struct CloudPush {
    uint depth;           // the scene's linear depth, full resolution
    uint cloud;           // the march's clouds; the composite reads the accumulated ones
    uint cloud_depth;     // the march's scene depth and reprojection distance per texel
    uint sampler;         // point, clamp
    uint sky_view;        // the sky-view table in display units (the in-scatter)
    uint sky_sampler;     // linear, clamp
    uint history;         // the last frame's accumulated clouds (the history pass)
    uint history_aux;     // their scene distance and frame count (the history pass); this frame's (the composite)
    uint weather_map;     // the weather map (the march)
    uint noise;           // the shape noise, 3D (the march)
    uint wrap_sampler;    // linear, repeat
    uint detail;          // the detail noise, 3D (the march)
    uint mean;            // the column means by profile and cover (the march)
    float exposure;       // table to cloud storage in the march, the last frame's storage to this one's in the history, storage to exposed scene in the composite
    uint cells;           // the closed deck's cells, 2D (the march)
    uint water;           // the water's nearest surface, linear view depth, full resolution (water_side above 0)
    uint water_side;      // 0 no water pass; 1 the march, the history and the composite before the water; 2 the composite after it
    uint places;          // the cloud each texel of the weather map belongs to (the march, over land or with a spread)
    uint ground;          // the land's map (the march, the layer's shadow map)
    uint relief;          // the layer's relief (its shadow map)
    uint land;            // what the land makes of the sky at a place, `fsLand`'s squares (the march, over land)
    uint tiles;           // per tile of the weather map the heights its clouds take, `fsTiles` (the spans); their parts, `fsTileParts` (the tiles)
    uint spans;           // where along a ray clouds can be, `fsSpans` (the march)
    uint seen;            // 1 per group of the march's texels where one holds a cloud, clouds_march.slang; 0 without it (the history)
};
ConstantBuffer<CloudPush> gPush;

#if JAGE_SLOT_SEPARATE
// WGSL: the march's own textures by name, read without a slot ladder (manual 07)
Texture2D gPassCloudMap;
SamplerState gPassCloudMapS;
Texture2D gPassCloudMean;
SamplerState gPassCloudMeanS;
Texture2D gPassCloudCells;
SamplerState gPassCloudCellsS;
Texture2D gPassCloudPlaces;
SamplerState gPassCloudPlacesS;
Texture2D gPassCloudGround;   // what the march, the shadow map and the sky deck read of the land there: `fsLand`'s squares
SamplerState gPassCloudGroundS;
Texture3D gPassCloudNoise;
SamplerState gPassCloudNoiseS;
Texture3D gPassCloudDetail;
SamplerState gPassCloudDetailS;
float4 map_texel(float2 uv) { return gPassCloudMap.SampleLevel(gPassCloudMapS, uv, 0.0); }  // source: own, manual 38 "The march"
float mean_texel(float2 uv) { return gPassCloudMean.SampleLevel(gPassCloudMeanS, uv, 0.0).r; }  // source: own, manual 38 "The march"
float4 cell_texel(float2 uv) { return gPassCloudCells.SampleLevel(gPassCloudCellsS, uv, 0.0); }  // source: own, manual 38 "The march"
float4 place_texel(float2 uv) { return gPassCloudPlaces.SampleLevel(gPassCloudPlacesS, uv, 0.0); }  // source: own, manual 38 "Clouds and the land"
float4 ground_texel(float2 uv) { return gPassCloudGround.SampleLevel(gPassCloudGroundS, uv, 0.0); }  // source: own, manual 38 "Clouds and the land"
float4 land_texel(float2 uv) { return ground_texel(uv); }  // source: own, manual 38 "Clouds and the land"
float4 noise_texel(float3 uvw) { return gPassCloudNoise.SampleLevel(gPassCloudNoiseS, uvw, 0.0); }  // source: own, manual 38 "The march"
float4 detail_texel(float3 uvw) { return gPassCloudDetail.SampleLevel(gPassCloudDetailS, uvw, 0.0); }  // source: own, manual 38 "The march"
#else
float4 map_texel(float2 uv) { return bindless_sample_level(gPush.weather_map, gPush.sky_sampler, uv, 0.0); }  // source: own, manual 38 "The march"
float mean_texel(float2 uv) { return bindless_sample_level(gPush.mean, gPush.sky_sampler, uv, 0.0).r; }  // source: own, manual 38 "The march"
float4 cell_texel(float2 uv) { return bindless_sample_level(gPush.cells, gPush.wrap_sampler, uv, 0.0); }  // source: own, manual 38 "The march"
float4 place_texel(float2 uv) { return bindless_sample_level(gPush.places, gPush.sky_sampler, uv, 0.0); }  // source: own, manual 38 "Clouds and the land"
float4 ground_texel(float2 uv) { return bindless_sample_level(gPush.ground, gPush.sky_sampler, uv, 0.0); }  // source: own, manual 38 "Clouds and the land"
float4 land_texel(float2 uv) { return bindless_sample_level(gPush.land, gPush.sky_sampler, uv, 0.0); }  // source: own, manual 38 "Clouds and the land"
float4 noise_texel(float3 uvw) { return sample_bindless_3d_level(gPush.noise, gPush.wrap_sampler, uvw, 0.0); }  // source: own, manual 38 "The march"
float4 detail_texel(float3 uvw) { return sample_bindless_3d_level(gPush.detail, gPush.wrap_sampler, uvw, 0.0); }  // source: own, manual 38 "The march"
#endif

// the full resolution pixel's ray points down, so a water surface on it is seen from above
// source: own, manual 38 "Accumulation"
bool looks_down(int2 pixel) {
    float2 uv = (float2(pixel) + 0.5) * gCloud.sample.zw;
    return gCloud.forward.y + gCloud.right.y * (uv.x * 2.0 - 1.0) + gCloud.up.y * (1.0 - uv.y * 2.0) < 0.0;
}
// the water's surface lies in front of the opaque scene at the pixel, seen from above (manual 38)
// source: own, manual 38 "Accumulation"
bool water_at(int2 pixel) { return bindless_load(gPush.water, int3(pixel, 0)).r < bindless_load(gPush.depth, int3(pixel, 0)).r; }
// ... or at one beside it, where the water covers a part of the pixel's samples
// source: own, manual 38 "Accumulation"
bool over_water(int2 pixel) {
    if (!looks_down(pixel)) return false;
    int2 last = int2(1.0 / gCloud.sample.zw + 0.5) - 1;
    return water_at(pixel) || water_at(max(pixel - int2(1, 0), int2(0, 0))) || water_at(min(pixel + int2(1, 0), last)) || water_at(max(pixel - int2(0, 1), int2(0, 0))) || water_at(min(pixel + int2(0, 1), last));
}
// the linear depth the clouds stop at: the opaque scene's, or the water's surface where the pixel looks down on it
// source: own, manual 38 "The march"
float volume_depth(int2 pixel) {
    float scene = bindless_load(gPush.depth, int3(pixel, 0)).r;
    if (gPush.water_side == 0u || !looks_down(pixel)) return scene;
    return min(scene, bindless_load(gPush.water, int3(pixel, 0)).r);
}

struct FullOut { float4 position : SV_Position; };
// source: own, manual 38 "The march"
[shader("vertex")]
FullOut vsMain(uint id : SV_VertexID) {
    FullOut o;
    float2 p = float2((id << 1) & 2, id & 2);
    o.position = float4(p * 2.0 - 1.0, 0.0, 1.0);
    return o;
}

struct MarchOut {
    float4 cloud : SV_Target0;   // rgb in-scattered light, a the transmittance
    float2 depth : SV_Target1;   // the scene depth at the sampled pixel, the distance the history reprojects at
};

static const float kExtinction0 = 0.05;   // per metre at density 1: a cumulus of 0.33 g/m3 of 10 um droplets
static const float kLightExtinction = kCloudLightShare;   // the light's share of it
static const float kLightShapeFar = 12000.0;   // beyond it the light reads the shape noise over its first step only
static const float kAmbientExtinction = 0.0024;  // per metre at density 1: the diffuse sky's light through the column above and below
// the detail's erosion (cloud_density in clouds.cpp): its depth at a cloud's foot, the density it would end at, its mean carve, what that takes at the foot
static const float kErosion = 1.0, kErosionBand = 2.0, kCarveMean = 0.51, kErosionFoot = kErosion * kCarveMean / (1.0 + kErosion * kCarveMean / kErosionBand);
static const float kFineCarve = 0.35, kFineCarveNear = 0.6, kFineFade = 0.4;
// a deck that closes: the cover it starts at, the least of its body, the share of the erosion it is spared
static const float kClosedFrom = 0.85, kClosedFloor = 0.5, kClosedCalm = 0.4;
static const float kBaseErosion = 0.15;   // the share of a column's height over its base where the detail turns wispy and erodes deeper
static const float kPowderShare = 0.6;   // the water droplets' powder term's weight; thin ice takes none
static const float kNearStepScale = 0.12;   // the near span's step per metre of distance
static const float kOpaqueCut = 0.06;   // the transmittance from which a ray is opaque: the march stops
static const float kEdgeGain = 4.0;   // the view density's slope at its foot: the ramp at a cloud's boundary a quarter as long, 1 stays 1
static const float kEdgeNear = 300.0;   // nearer, inside a deck, the edge keeps its ramp: the march's steps resolve it there
static const float kDeckClosing = 0.9;   // the coverage from which the cells close into a deck
static const float kDeckFill = 0.7;      // the mean of a closed deck's fill over its cells
static const float kLeanDepth = 150.0;   // metres over a closed deck's base within which its light leans
// a broken cover's domes under an anvil and while a deck closes, their density over a deck's
static const float kDome = 1.15, kDomeRim = 0.75, kDomeRise = 0.8, kRimLift = 0.12, kBrokenFill = 1.8;
// a broken cover's heaps (manual 38): how far a lobe reaches outside, their lean downwind, a lobe's least share outside one
static const float kHeapFootRise = 0.0010;   // the density's rise above the underside: whole after 110 m
static const float kFootBend = 450.0, kFootLift = 280.0, kFootMean = 70.0, kFootWide = 400.0, kFootHang = 300.0, kFootLobes = 480.0, kFootLeast = 120.0, kFootTorn = 500.0;
static const float kHeapNeck = 0.9, kHeapNeckFrom = 0.12;   // of a tall cloud's depth in its middle at a height, the most a notch takes there, and how far inside it that holds
static const float kHeapReach = -0.4, kHeapYoung = 0.25, kHeapLean = 0.4;
static const float kFieldNear = 300.0, kFieldMargin = 260.0;   // m to an outline: nearer the march looks at the heap, further it leaps to the margin
static const float kFieldThick = 2335.0;   // m the thickest fair weather cumulus stands high at the thickness the domes are sized for
static const float2 kLobeRoot = float2(-0.35, 0.05);   // outside a heap a lobe swells less and less, so none stands beside it alone

// the lobes that displace a heap (1500, 750, 375, 150 and 50 m wide): metres, the body's sizes they grow over, means, spread, the outline's slope
static const float3 kLobes = float3(420.0, 620.0, 750.0), kLobeFrom = float3(250.0, 40.0, 10.0), kLobeFull = float3(600.0, 240.0, 120.0), kLobeMeans = float3(0.78, 0.76, 0.75);
static const float kLobeSmall = 0.95, kLobeCut = 0.55, kLobeLeast = 0.85, kLobeSmallMean = 0.723, kLobeSpread = 0.18, kHeapEdge = 9.0;
static const float2 kAnvilFrom = float2(900.0, 1800.0), kAnvilMassed = float2(300.0, 900.0);   // m, the radii over which a cloud grows an anvil: alone, and massed under a closing cover
static const float kHeapWiden = 75.0;   // m a dome is wider than its cloud, by what the notches take of its cover
// the dissolving rim, in shares of 700 m: width, reach out of the body, tearing, the exponent it thins by, the cells' mean, a crisp head's and a side's width, density; the shares of the 375, 150 and 50 m cells
static const float kRimWide = 0.50, kRimOut = 0.12, kRimTorn = 2.3, kRimThin = 0.6, kRimMean = 0.72, kRimCrisp = 0.04, kRimNarrow = 0.07, kRimDense = 0.25;
static const float kLooseMost = 1.0, kLooseLeast = 0.3, kLooseSmooth = 0.2;
static const float kFoldSmall = 0.3;   // a small lobe's own light and shade: light wanders further than its size
static const float2 kRimFrail = float2(150.0, 650.0);   // m, a cloud's size over which its rim closes up
static const float2 kCrumb = float2(-0.16, 0.10);   // heights in the body over which a rim's small lobes come to their density
static const float2 kInner = float2(-0.12, 0.16);
static const float kInnerFill = 0.65, kInnerSkin = 0.7, kFlatFill = 0.4;
static const float3 kRimCells = float3(0.25, 0.45, 0.30);
// near the camera a rim's mean density stands as clumps (manual 38): the shares of their 150, 50 and 18 m cells, the cells' half spread, a
// clump's edge, how far the smallest move the outline, in shares of detail.z the distances over which the clumps fade into their mean
static const float3 kClumpCells = float3(0.20, 0.35, 0.45);
static const float kClumpSpread = 0.18, kClumpEdge = 0.35, kClumpRelief = 0.3;
static const float2 kClumpFar = float2(0.5, 1.2);
static const float kDetailBend = 0.2;   // the detail's tiles its lookup is bent by over the largest lobes: a steeper bend draws the cells into fur
float3 kDetailTurn(float3 q) { return float3(1.92 * q.x - 2.05 * q.z, 2.83 * q.y, 2.05 * q.x + 1.92 * q.z); }  // source: own, manual 38 "The heaps"
static const float2 kHeapYoungest = float2(40.0, 240.0);   // m, the bodies' sizes over which a cloud grows from a veil to its density
static const float kHeapStem = 0.12;      // the share of a cloud's height, 400 m at most, over which its outline runs out straight down to the base
static const float kHeapMetres = 700.0;   // m a heap's body spans per unit
static const float kHeapNear = 0.14;      // of a heap's metres outside the large lobes' outline, from where the small ones are looked up
static const float kHeapStep = 12.0;      // m, the least step at an outline
static const float kPixelStep = 9.375;    // m a marched pixel spans at the distance detail.z: half of a detail texel
// the heaps' light, fitted to a path tracer (manual 38): the sun's direct and its wandering light, then the sky's and the ground's under the folds
static const float kHeapLight = 0.176, kHeapScale = 0.732, kHeapDeep = 0.0266, kHeapPower = 2.4, kHeapShare = 2.52, kHeapForward = 0.141;
static const float kHeapSky = 2.03, kHeapSkyDeep = 0.307, kHeapFold = 0.0929, kHeapGround = 0.688, kHeapGroundFall = 0.028, kHeapSkyUnder = 23.8, kHeapThin = 149, kHeapSee = 0.243;
// the folds' light and shade at an underside, their mean, the metres over the base they fade by, in shares of detail.z the distances they end over
static const float kUnderFold = 5.0, kUnderFoldMean = 0.12, kUnderFoldRise = 400.0;
static const float2 kUnderFoldFar = float2(0.7, 2.0);
static const float kDeckScale = 0.62;
// a stratiform deck's rolls (manual 38): the depth its light crosses between two and at one's middle, how far the base lifts
static const float kRollThin = 0.15, kRollThick = 3.0, kRollRise = 150.0;
static const float kDeckThin = 0.4;      // a closed deck's density along its cells' borders over the one at their centres
static const float kCellRate = 0.25;     // the cells' texture spans 24 km, the noises' period: r a closed deck's cells, g its rolls, b a storm's lobes
static const float kLobeRise = 500.0;    // m the base lies higher between two lobes, times the anvil's share
static const float kLobeThin = 0.05, kLobeThick = 4.0;    // the deck over the base between two lobes and at one's middle, as the light under it sees it
static const float kFarDeckStart = 0.75;   // the share of the march's reach from which it fades, a closed deck's into the far deck
static const float kLayerReach = 120000.0;   // m, a broken cover's march and the thin layers run on to the horizon
static const float kFarDeckPath = 4000.0;  // the longest path through a far column: a cell's width, so a grazing ray meets no wall
static const float kMeanSize = 64.0;   // the column means' table along each axis
// the droplets' forward peak: a narrow lobe in the sun's single scattering, so a backlit edge glows (the silver lining)
static const float kSilverG = 0.95;
static const float kSilverWeight = 0.25;
// CloudShading Volume: the outline warped by a value noise of 480 m cells (50 to the noises' 24 km period) by up to 120 m
static const float kWarpCell = 480.0, kWarpPeriod = 50.0, kWarpReach = 120.0;

// what a span of the march gathered: the in-scattered light, the transmittance, the distance weighted by the light each step adds, the first hit
struct Span { float3 light; float transmittance; float weighted; float first_hit; };

// source: wolfe2022
float interleaved_gradient(float2 pixel) { return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715)))); }

// the sky at a point of the plan: a layer's cover, its density, the type the map's moves by, its base's height over the set one, how far the
// land shapes it and the peaks' share
struct Cover { float x; float y; float z; float rise; float terrain; float peaks; uint layer; };
// the weather's, or over a zone's footprint the zone's (a function of x and z); the second layer has one cover everywhere
// source: own, manual 38 "The zones on the GPU"
Cover cover_at(float2 xz, uint layer = 0u) {
    float3 sky = float3(gCloud.cloud.xy, gCloud.zones.z), land = float3(gCloud.land.air.z, gCloud.land.sky.xy);
    if (gCloud.zones.x > 0.5) {
        CloudZones zones;
        sky = zone_cloud_land(zones, sky, xz + gCloud.origin.xz, land);
    }
    Cover c;
    c.x = JAGE_CLOUD_LOWER(layer) ? sky.x : gCloud.land.second.x;
    c.y = JAGE_CLOUD_LOWER(layer) ? sky.y : gCloud.land.second.y;
    c.z = JAGE_CLOUD_LOWER(layer) ? sky.z - gCloud.zones.z : gCloud.land.second.z;
    c.rise = JAGE_CLOUD_LOWER(layer) && gCloud.zones.x > 0.5 ? land.x / max(gCloud.land.air.z, 1.0) : 1.0;
    c.terrain = land.y;
    c.peaks = JAGE_CLOUD_LOWER(layer) ? land.z : 0.0;
    c.layer = layer;
    return c;
}

// value noise over a lattice that repeats every kWarpPeriod cells, so the warp keeps to the noises' period
// source: perlin2002, own, manual 38 "Cloud shading"
float periodic_value2(float2 p, uint seed) {
    float2 c = floor(p);
    float2 f = p - c;
    float2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float2 w0 = c - floor(c / kWarpPeriod) * kWarpPeriod;
    float2 w1 = w0 + 1.0;
    w1 -= float2(w1.x >= kWarpPeriod ? kWarpPeriod : 0.0, w1.y >= kWarpPeriod ? kWarpPeriod : 0.0);
    uint x0 = uint(w0.x), x1 = uint(w1.x), y0 = uint(w0.y), y1 = uint(w1.y);
    uint r0 = hash_u32(y0 * 0x85ebca77u + seed), r1 = hash_u32(y1 * 0x85ebca77u + seed);
    float a = hash_unit(x0 * 0x9e3779b1u + r0), b = hash_unit(x1 * 0x9e3779b1u + r0), d = hash_unit(x0 * 0x9e3779b1u + r1), e = hash_unit(x1 * 0x9e3779b1u + r1);
    return lerp(lerp(a, b, u.x), lerp(d, e, u.x), u.y);
}
// CloudShading Volume: the outline's warp at a point of the drifted plan, turning with height (manual 38)
// source: own, manual 38 "Cloud shading"
float2 outline_warp(float3 plan) {
    float2 q = plan.xz * (1.0 / kWarpCell) + plan.y * (1.0 / kWarpCell) * float2(0.7, 1.3);
    uint seed = uint(gCloud.slab.z);
    return (float2(periodic_value2(q, seed + 201u), periodic_value2(q + float2(31.7, 17.9), seed + 202u)) - 0.5) * (2.0 * kWarpReach);
}

// a point's column: the map's texel over it (drifted, leaning downwind with height), its cover and its type's base and top
struct Column { float rho; float size; float tall; float gap; float cov; float share; float broken; float heap; float rise; float fill; float lobe; float base; float top; float ramp; float taper; float anvil; bool clear; float3 plan; };

// a vector's component by a variable, by selects: indexed, the vector stays in memory on D3D12
// source: own, manual 07 "Indexable storage"
float component(float4 v, uint k) { return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w)); }

// the shape noise's value a share `q` of it lies below (piecewise linear over the eight quantiles)
// source: own, manual 38 "The field of clouds"
float shape_quantile(float q) {
    float x = saturate(q) * 7.0;
    uint i = min(uint(x), 6u);
    float a, b;
    __target_switch {
    case hlsl:
        a = component(gCloud.quantile[i >> 2u], i & 3u);
        b = component(gCloud.quantile[(i + 1u) >> 2u], (i + 1u) & 3u);
        break;
    default:
        a = gCloud.quantile[i >> 2u][i & 3u];
        b = gCloud.quantile[(i + 1u) >> 2u][(i + 1u) & 3u];
        break;
    }
    return lerp(a, b, x - float(i));
}
// a type's row of a layer's columns, and a base where the sky's height is another
float4 type_column(uint layer, uint i) { return JAGE_CLOUD_LOWER(layer) ? gCloud.type_column[i] : gCloud.second_column[i]; }  // source: own, manual 38 "Clouds and the land"
float risen(float base, float rise) { return rise == 1.0 ? base : max(base * rise, 100.0); }  // source: own, manual 38 "Clouds and the land"
// the height the heaps of a layer's sky stand on, that of the sky's own type; source: own, manual 38 "Clouds and the land"
float sky_base(Cover cover) {
    float own = saturate(gCloud.zones.z + cover.z) * 3.0;
    uint o = min(uint(own), 2u);
    return risen(lerp(type_column(cover.layer, o).x, type_column(cover.layer, o + 1u).x, own - float(o)), cover.rise);
}

// what the land makes of the sky at a point: the cover and the base of its cloud, and how far a closed deck reaches over the summits; the light's
// samples take those of the point they start from (`kept`), `stands` where a cloud at a summit is near enough for them
struct Places { float cover; float base; float over; float summit; bool known; bool kept; bool stands; };
// source: own, manual 38 "Clouds and the land"
Places no_places() { return (Places)0; }

// the land worked out once for all steps (`fsLand`), four squares side by side over the land's map; what each holds: manual 38
static const float kLandFar = 8000.0;   // m, no cloud at a summit
static const float kLandNear = 5000.0;  // m, one stands near enough for the light from a point
// source: own, manual 38 "Clouds and the land"
float4 land_square(float2 xz, float square) {
    float2 uv = saturate((xz - gCloud.land.map.xy) * gCloud.land.map.zw);
    return land_texel(float2(0.25 * (square + clamp(uv.x, gCloud.land.heights.w, 1.0 - gCloud.land.heights.w)), uv.y));
}
// the land's hold on a layer's sky under a cover; source: own, manual 38 "Clouds and the land"
CloudLand land_of(Cover cover) {
    CloudLand s;
    s.strength = cover.terrain;
    s.peaks = cover.peaks;
    s.spread = JAGE_CLOUD_LOWER(cover.layer) ? gCloud.land.sky.z : 0.0;
    s.stands = JAGE_CLOUD_LOWER(cover.layer) ? land_stands(saturate(gCloud.zones.z) + cover.z) : 0.0;
    return s;
}
// source: own, manual 38 "Clouds and the land"
[shader("fragment")]
float4 fsLand(FullOut i) : SV_Target0 {
    float2 at = i.position.xy * gCloud.target.zw * float2(4.0, 1.0);
    uint square = min(uint(at.x), 3u);
    float2 uv = float2(at.x - float(square), at.y), xz = gCloud.land.map.xy + uv / gCloud.land.map.zw;
    Cover cover = cover_at(xz);
    CloudLand s = land_of(cover);
    float4 ground = ground_texel(float2(0.5 * uv.x, uv.y)), standing = ground_texel(float2(0.5 * uv.x + 0.5, uv.y));
    float base = sky_base(cover), air = land_air(gCloud.land, xz);
    CloudPlace p = land_place(gCloud.land, s, ground, xz, air, cover.x, base);
    if (square == 0u) {
        float second = 0.0;
        if (gCloud.land.second.x > 0.0) {
            Cover upper = cover_at(xz, 1u);
            second = land_place(gCloud.land, land_of(upper), ground, xz, air, upper.x, sky_base(upper)).spread;
        }
        return float4(p.coverage - cover.x, p.base - base, p.spread, second);
    }
    float way = kFieldFar - standing.r * kFieldSpan, held = s.strength * land_pull(s) * s.stands, set = gCloud.land.heights.x + standing.b * gCloud.land.heights.y, low = min(set, p.base + kCapOver);
    if (square == 1u) return float4(held > 0.0 ? way + land_withheld(s, held, air) : kLandFar, min(way + p.withheld, kLandFar), low - base, min(p.withheld, kLandFar));
    if (square == 2u) return float4(kFieldFar - standing.g * kFieldSpan, standing.a * standing.a, p.coverage - cover.x, set - low);
    float2 above = float2(0.0, 0.0);
    if (gCloud.land.second.x > 0.0) {
        Cover upper = cover_at(xz, 1u);
        float own = sky_base(upper);
        CloudPlace q = land_place(gCloud.land, land_of(upper), ground, xz, air, upper.x, own);
        above = float2(q.coverage - upper.x, q.base - own);
    }
    return float4(p.over, p.summit - base, above);
}
// the way to a cloud's centre from a point of the drifted plan, and its place in the spread; source: own, manual 38 "Clouds and the land"
float3 cloud_centre(float2 rel, float2 turn, float2 at) {
    float4 place = place_texel(at);
    return float3(rel + (place.gb * 255.0 - 128.0) * kPlaceStep * sign(turn), clamp((place.r * 255.0 - 128.0) / 127.0, -1.0, 1.0));
}
// what the land makes of the sky at a point near a cloud: 1 with the reach of a deck over the summits, 2 and whether a cloud stands at one near it; source: own, manual 38 "Clouds and the land"
void find_places(float3 p, float2 rel, float2 turn, float2 at, Cover cover, int from, inout Places places) {
    float3 centre = cloud_centre(rel, turn, at);
    float spread = JAGE_CLOUD_LOWER(cover.layer) ? gCloud.land.sky.z : 0.0;
    places.cover = places.base = places.over = places.summit = 0.0;
    if (has_land(gCloud.land)) {
        bool lower = JAGE_CLOUD_LOWER(cover.layer);
        for (int k = max(from, lower ? 0 : 1); k >= 0; --k) {
            float4 v = land_square(k > 0 && lower ? p.xz : centre.xy, k == 0 ? 0.0 : k == 1 ? 3.0 : 1.0);
            if (k == 2) places.stands = lower && v.x < kLandNear;
            else if (k == 1 && lower) { places.over = v.x; places.summit = v.y; }
            else if (k == 1) { places.cover = v.z; places.base = v.w; }
            else if (lower) { places.cover = v.x; places.base = v.y; spread = v.z; }
            else { spread = v.w; }
        }
    }
    places.base += 0.5 * spread * centre.z;
    places.known = true;
}

// a point's place in the drifted plan, `at` the weather map's texel over it, `turn` its sides
// source: schneider2015, own, manual 38 "The cloud model"
float2 plan_place(float3 p, Cover cover, out float2 turn, out float2 at) {
    float coverage = cover.x;
    // positions from the march's origin: the map's corner and the noises' offset come from the CPU in double, so no large float meets them
    float3 wind = JAGE_CLOUD_LOWER(cover.layer) ? gCloud.wind.xyz : gCloud.wind_second.xyz;
    float lift = max(p.y - wind.z, 0.0);
    // until from a coverage of 0.9 the cells close into a deck that is whole at 1 (manual 38)
    float closing = saturate((coverage - kDeckClosing) * (1.0 / (1.0 - kDeckClosing)));
    lift *= lerp(kHeapLean, 1.0, closing);
    float2 rel = float2(p.x - wind.x * lift, p.z - wind.y * lift);
    // a closing deck's borders alone: over a heap the warp would draw its lobes out into streaks
    if (gCloud.air_heights.w > 0.5 && closing > 0.0) rel += closing * outline_warp(float3(rel.x + gCloud.cloud.z, p.y, rel.y + gCloud.cloud.w));
    // past its window the map goes on mirrored
    float2 uv = (rel - gCloud.map.xy) * gCloud.map.z;
    if (!JAGE_CLOUD_LOWER(cover.layer)) uv += kSecondAside * gCloud.map.z;
    turn = 1.0 - 2.0 * frac(0.5 * uv);
    at = 1.0 - abs(turn);
    return rel;
}

// a point's column whatever its height; over land `cover` becomes the one the land makes of it
// source: schneider2015, own, manual 38 "The cloud model"
bool column_of(float3 p, inout Cover cover, out Column c, inout Places places) {
    float coverage = cover.x;
    float closing = saturate((coverage - kDeckClosing) * (1.0 / (1.0 - kDeckClosing)));
    float2 turn, at, rel = plan_place(p, cover, turn, at);
    c.plan = float3(rel.x + gCloud.cloud.z, p.y, rel.y + gCloud.cloud.w);
    float4 m = map_texel(at);
    float t = saturate(m.g + cover.z) * 3.0;
    uint i = min(uint(t), 2u);
    float f = t - float(i);
    float4 a = lerp(type_column(cover.layer, i), type_column(cover.layer, i + 1u), f);
    float4 b = lerp(gCloud.type_profile[i], gCloud.type_profile[i + 1u], f);
    // the land: its cover, the cloud at a summit and the drifting one as one (manual 38)
    CloudMeet meet = (CloudMeet)0;
    bool land = kLandForm && gCloud.land.air.w > 0.5;
    float way = 0.0;
    bool far = false;   // no cloud within reach of the point
    if (land) {
        // the way no cloud reaches into, whatever the land does there
        float most = land_most_cover(gCloud.land, cover.terrain, coverage), widest = cloud_reach(most) + kHeapWiden;
        float room = kFieldFar - m.r * kFieldSpan - widest - kFieldMargin;
        float4 stand = float4(kLandFar, kLandFar, 0.0, kLandFar);
        if (has_land(gCloud.land) && JAGE_CLOUD_LOWER(cover.layer) && (!places.kept || places.stands)) {
            stand = land_square(p.xz, 1.0);
            float near = (stand.x - widest - kFieldMargin) / kAirSteep;
            if (!places.kept) places.stands = near < 2000.0;
            room = min(room, near);
        }
        if (coverage <= 0.0) room = kFieldFar;
        far = !places.kept && most <= kDeckClosing && room > kFieldNear - kFieldMargin;
        way = room + kFieldMargin;
        if (!places.kept && !far) find_places(p, rel, turn, at, cover, most > kDeckClosing || a.w > 0.0 ? 1 : 0, places);
        // the drifting cloud and the one that stands at a summit as one (land_meet)
        float drifts = kFieldFar - m.r * kFieldSpan, best = min(drifts, stand.y);
        float one = max(1.0 - (drifts - best) / kMeetBlend, 0.0), two = max(1.0 - (stand.y - best) / kMeetBlend, 0.0), t = two * two / (one * one + two * two);
        coverage = saturate(coverage + places.cover);
        meet.base = lerp(places.base, stand.z, smoothstep(-0.5 * kMeetBase, 0.5 * kMeetBase, drifts - stand.y));
        meet.over = places.over;
        meet.summit = places.summit;
        if (t > 0.0) {
            float4 summit = land_square(p.xz, 2.0);
            m.r = (kFieldFar - best) / kFieldSpan;
            m.b = lerp(m.b, (kFieldFar - summit.x - stand.w) / kFieldSpan, t);
            m.a = sqrt(lerp(m.a * m.a, summit.y, t));
            coverage = lerp(coverage, saturate(cover.x + summit.z), t);
            meet.stands = t;
            meet.raise = t * summit.w;
            meet.least = t * max(-summit.x, 0.0) * summit.y * kFieldSteepest;
        }
        cover.x = coverage;
        closing = saturate((coverage - kDeckClosing) * (1.0 / (1.0 - kDeckClosing)));
    }
    c.broken = 1.0 - closing;
    // the nearest cloud's dome under this cover: the metres to its outline over the plan, its radius and its height
    float reach = cloud_reach(coverage) + kHeapWiden;
    c.gap = max(kFieldFar - m.r * kFieldSpan - reach, 0.0);
    c.size = max(reach - kFieldFar + m.b * kFieldSpan, 1.0);
    // an anvil spreads from a grown cloud, never from a scrap; massed storm clouds feed one sooner
    float2 grown = lerp(kAnvilFrom, kAnvilMassed, saturate(2.0 * closing));
    c.anvil = a.w * smoothstep(grown.x, grown.y, c.size) * (1.0 - meet.stands);
    c.heap = c.broken * (1.0 - c.anvil);
    c.rho = c.gap > 0.0 ? 1.0 + c.gap / c.size : saturate(1.0 - (reach - kFieldFar + m.r * kFieldSpan) / c.size);
    if (coverage <= 0.0) c.gap = kFieldFar;
    c.tall = max(min((c.size - kHeapWiden) * m.a * m.a * kFieldSteepest * a.z / kFieldThick, a.z / 1.5), 1.0);
    if (meet.stands > 0.0) {
        // a cloud at a summit covers it whatever the sky's type is, unless it is too narrow, and grows over it higher than that type's heaps beside it
        float wide = c.size - kHeapWiden, covers = min(clamp(wide * m.a * m.a * kFieldSteepest, meet.least, meet.least * kStandsWide) + meet.raise, kStandsSlim * wide);
        c.tall = max(lerp(c.tall, max(covers, min(wide * kStandsGrown * a.z / kFieldThick, kStandsMost * a.z / 1.5)), meet.stands), 1.0);
    }
    float cov = c.gap > 0.0 ? 0.0 : 1.0, share = cov, reach_top = c.tall + min(0.9 * min(c.size, c.tall) + 120.0, 420.0);
    c.rise = c.gap > 0.0 ? -c.gap / kHeapMetres : pow(1.0 - c.rho * c.rho * sqrt(c.rho), 0.4) * c.tall / reach_top;
    if (c.heap < 1.0) {
        // under an anvil and in a closing deck a column's cover rises over the cloud's outer quarter of the plan
        float cell = saturate((coverage - cloud_share(kFieldFar - m.r * kFieldSpan)) * 4.0);
        cov = lerp(kDome * pow(cell, kDomeRim), cov, c.heap);
        share = lerp(saturate(cov), share, c.heap);
    }
    c.cov = lerp(cov, 1.0, closing);
    c.share = lerp(share, 1.0, closing);
    c.clear = !land && c.gap > kFieldNear && closing <= 0.0;
    float thick = lerp(a.y, a.z, 0.5 + 0.5 * c.anvil);
    c.base = risen(a.x, cover.rise);
    c.top = c.base + lerp(thick, reach_top, c.heap);
    // the heaps of a sky stand on one height
    float sky_height = sky_base(cover), moved = (sky_height - c.base) * c.heap;
    c.base += moved;
    c.top += moved;
    if (land) {
        c.base += meet.base;
        // a closed deck reaches over the summits it hangs at
        c.top += meet.base + (1.0 - c.heap) * max(meet.summit + sky_height + kDeckOver - c.base - thick, 0.0) * meet.over;
    }
    c.ramp = b.x;
    c.taper = b.y;
    c.fill = kBrokenFill * lerp(1.0, smoothstep(kHeapYoungest.x, kHeapYoungest.y, c.size), c.heap);
    // a flat small cloud is a dissolving one
    c.fill *= lerp(1.0, lerp(kFlatFill, 1.0, smoothstep(0.2, 0.7, c.tall / c.size)), c.heap * heap_frail(c));
    c.lobe = 1.0;
    if (closing > 0.0 || c.anvil > 0.0) {
        float3 deck = cell_texel(c.plan.xz * (gCloud.map.w * kCellRate)).rgb;
        // a closed deck keeps cells of its own, thick at their centres and thin along their borders (manual 38)
        c.fill = lerp(kBrokenFill, 1.0, closing) * lerp(1.0, lerp(kDeckThin, 1.0, smoothstep(0.3, 0.7, deck.r)), saturate(2.0 * closing));
        // a stratiform deck's base rolls, a cumulonimbus' hangs in lobes: thick and dark where one hangs, thin and light between two
        float much = saturate(2.0 * closing) * (1.0 - c.anvil);
        c.lobe = lerp(1.0, lerp(kRollThin, kRollThick, deck.g * deck.g), much) * lerp(1.0, lerp(kLobeThin, kLobeThick, deck.b * deck.b), c.anvil);
        c.base += much * kRollRise * (1.0 - deck.g) + c.anvil * kLobeRise * (1.0 - deck.b);
    }
    if (far) {
        c.gap = way;
        c.cov = c.base = c.top = 0.0;
        c.heap = 1.0;
        c.clear = true;
    }
    return !far && (c.cov > 0.0 || (c.heap > 0.0 && c.gap < kFieldNear));
}
// the places of a point in a cloud, for the light's samples from it; source: own, manual 38 "Clouds and the land"
void places_of(float3 p, uint layer, inout Places places) {
    Cover cover = cover_at(p.xz, layer);
    float2 turn, at, rel = plan_place(p, cover, turn, at);
    find_places(p, rel, turn, at, cover, 2, places);
    places.kept = true;
}
bool column_at(float3 p, inout Cover cover, out Column c, inout Places places) { return column_of(p, cover, c, places) && p.y > c.base && p.y < c.top; }  // source: own, manual 38 "The cloud model"
// source: own, manual 38 "The cloud model"
bool column_at(float3 p, inout Cover cover, out Column c) {
    Places fresh = no_places();
    return column_at(p, cover, c, fresh);
}

// source: schneider2015, own, manual 38 "The cloud model"
float column_profile(Column c, float h) { return smoothstep(0.0, c.ramp, h - kRimLift * c.broken * saturate(1.0 - c.cov)) * (1.0 - smoothstep(c.taper, 1.0, h)); }
// the column's cover at a share h of its height: a broken cover's narrows into a dome, an anvil spreads (Schneider 2017); for the view's
// density and the light's means alike
float column_cover(Column c, float h) {
    // source: schneider2017, own, manual 38 "The cloud model"
    float cov = saturate(c.cov - kDome * c.broken * (1.0 - c.anvil) * pow(max(h, 0.0), kDomeRise));
    return pow(cov, lerp(1.0, lerp(1.0, 0.3, c.anvil), smoothstep(0.6, 0.85, h)));
}

// the share of a column's height at which a broken cover's dome closes
// source: own, manual 38 "The heaps"
float dome_height(Column c) {
    return lerp(pow(saturate(c.cov / max(kDome * c.heap, 1e-3)), 1.0 / kDomeRise), saturate(c.rise), c.heap);
}

// the view's density steepened at its foot where the shape's ramp would span pixels (manual 38, the edge)
// source: own, manual 38 "Detail"
float edge_steepened(float s, float t) {
    float gain = 1.0 + (kEdgeGain - 1.0) * smoothstep(kEdgeNear, 3.0 * kEdgeNear, t) * saturate(2.0 * kFineFade * gCloud.detail.z / t - 1.0);
    return s * gain / (1.0 + (gain - 1.0) * s);
}

// the shape noise's body: Perlin-Worley cut along the borders of its finer cells, so the cells stand out (manual 38)
// source: schneider2015, own, manual 38 "The field of clouds"
float noise_shape(float4 n) {
    float cells = n.g * 0.3 + n.b * 0.35 + n.a * 0.35;
    return saturate((n.r - (1.0 - cells)) / max(cells, 0.05));
}

// how deep the detail carves at a point: billowy octaves the tops, wispy ones the base, along the view's curl; its mean where the
// footprint or the setting takes the detail away. A light sample (`view` false) keeps the finer octave at its mean (manual 38)
float carve_at(Column c, float h, float t, bool view, inout float2 curl) {
    // source: schneider2015, own, manual 38 "Detail"
    float lod = gCloud.detail.y * (1.0 - smoothstep(gCloud.detail.z, gCloud.detail.w, t));
    if (lod <= 0.0) return kCarveMean;
    float3 q = c.plan * gCloud.detail.x;
    if (view) {
        float4 swirl = detail_texel(q * 0.5);
        curl = float2(swirl.b - 0.5, swirl.a - 0.5) * (4.0 * gCloud.erosion.x * gCloud.detail.x);
    }
    q += float3(curl.x, 0.0, curl.y);
    float4 n = detail_texel(q);
    float fine = lerp(kFineCarve, kFineCarveNear, 1.0 - smoothstep(gCloud.nearby.y, gCloud.nearby.z, t)), tops = saturate(h * 8.0), second = kCarveMean;
    // a third the size, the second octave ends nearer: beyond, a pixel spans it
    float finer = view ? 1.0 - smoothstep(kFineFade * gCloud.detail.z, kFineFade * gCloud.detail.w, t) : 0.0;
    if (finer > 0.0) {
        float4 m = detail_texel(q * 3.0);
        second = lerp(kCarveMean, lerp(lerp(m.r, m.g, 0.5), 1.0 - m.r, tops), finer);
    }
    return lerp(kCarveMean, lerp(lerp(lerp(n.r, n.g, 0.5), 1.0 - n.r, tops), second, fine), lod);
}

// how deep a point at a share of the column's height lies in the undisplaced dome, in units of kHeapMetres
// (powers of 2.5, not squares: a cumulus has a broad top and sides that bulge)
float heap_dome(Column c, float h) {
    // source: own, manual 38 "The heaps"
    float up = max(h, 0.0) * (c.top - c.base) / c.tall;
    // beside it by the metres to its outline, which a flat scrap's height would shrink
    float around = c.rho * c.rho * sqrt(c.rho), over = up * up * sqrt(up), out_by = 1.0 - pow(around + over, 0.4);
    // over a cloud taller than wide by the metres to its top, so no lobe comes off it there
    if (out_by < 0.0 && c.tall > c.size) out_by /= 1.0 - (1.0 - c.size / c.tall) * over * over / ((around + over) * (around + over));
    return min(out_by * min(c.size, c.tall), c.gap > 0.0 ? -c.gap : 1e9) / kHeapMetres;
}
// how deep a notch cuts inside a cloud taller than wide: never through its middle, or the head over it stands alone
// source: own, manual 38 "The cloud model"
float heap_neck(Column c, float cut, float y, float dome) {
    if (c.tall <= c.size) return cut;
    float room = max(kHeapNeck * (1.0 - max(y - c.base, 0.0) / c.tall) * c.size / kHeapMetres, 1e-4);
    return cut > 0.5 * room ? lerp(cut, room - 0.5 * room * exp(1.0 - 2.0 * cut / room), smoothstep(1.0, 2.0, c.tall / c.size) * smoothstep(0.0, kHeapNeckFrom, dome)) : cut;
}
// a cell's cone rounded into a head
// source: own, manual 38 "The heaps"
float3 rounded(float3 cells) { return cells * (2.0 - cells); }
// how much of a grown cloud's relief a cloud's height leaves room for
// source: own, manual 38 "The heaps"
float heap_young(Column c) { return clamp(c.tall / 700.0, 0.2, 1.0); }
// the metres a point lies above its cloud's underside, which bends up into the sides and hangs in lobes, at a height of its own
// (`out_by` the metres the lobes move the cloud's outline there: the bend follows it)
float heap_foot(float y, Column c, float3 cells, float out_by) {
    // source: own, manual 38 "The heaps"
    float edge = saturate(1.0 - (c.size * (1.0 - c.rho) + out_by) / min(0.9 * c.size, kFootBend));
    float bend = min(0.35 * c.tall, kFootLift) * (1.0 - sqrt(1.0 - 0.96 * edge * edge)) * 1.25;
    return y - c.base - bend - heap_young(c) * max(kFootMean - kFootWide * (cells.r - kLobeMeans.x) - kFootHang * (cells.b - 0.62), 0.0);
}
// a cloud's extent in m: a dome's own, and in a small dome grown into a large cloud the large one's height there
// source: own, manual 38 "The heaps"
float heap_extent(Column c) { return max(min(c.size, c.tall), c.rise * (c.top - c.base)); }
// how far a cloud is a scrap or a small one
// source: own, manual 38 "The heaps"
float heap_frail(Column c) { return 1.0 - smoothstep(kRimFrail.x, kRimFrail.y, heap_extent(c)); }
// a heap's mean extinction per metre at a cover's density
// source: own, manual 38 "The heaps"
float heap_extinction(Column c, float density) { return density * c.fill * kExtinction0 * lerp(1.0, 0.5 * kInnerFill, heap_frail(c)); }
// a heap at a point: how far the point lies inside it in shares of a heap's height, below 0 outside: a dome of round heads with creases
// between them over a flat base, crisp or dissolving from place to place; `fold` how far the point stands out of the folds, `deep` how far inside, `shred` how far outside the dome
float heap_body(float3 p, Column c, float t, bool view, inout float2 curl, out float fold, out float deep, out float shred) {
    // source: own, manual 38 "The heaps"
    fold = 0.0;
    deep = 0.0;
    shred = 0.0;
    float h = (p.y - c.base) / max(c.top - c.base, 1.0), dome = heap_dome(c, h);
    if (dome <= kHeapReach) return dome + 0.2;
    // in its lower part a cloud stands on the outline it has above: lobes that go on down to the base undercut it into shoulders of their own
    float stem = min(kHeapStem * c.tall, 400.0);
    float3 cells = noise_texel(float3(c.plan.x, p.y + stem * exp(-max(p.y - c.base, 0.0) / stem), c.plan.z) * gCloud.map.w).rgb;
    float3 lobes = float3(cells.r, rounded(cells).gb) - kLobeMeans;
    float swell = dot(kLobes * smoothstep(kLobeFrom, kLobeFull, min(c.size, c.tall)), lobes) / kHeapMetres;
    if (swell > 0.0) swell *= lerp(kHeapYoung, 1.0, smoothstep(kLobeRoot.x, kLobeRoot.y, dome));
    else swell = -heap_neck(c, -swell, p.y, dome);
    float body = dome + swell, core = body, loose = 0.0;
    float foot = heap_foot(p.y, c, cells, swell * kHeapMetres);
    // out here nothing of the small lobes or the rim ends inside: the outline of the large ones says how far it is
    float off = min(body, foot / kHeapMetres);
    if (off <= -kHeapNear) return off;
    fold = 0.5 * cells.g + 0.7 * cells.b - 0.564;
    // the two smallest lobes, each as far as three marched pixels span it
    float far = t / gCloud.detail.z, small = t < 0.0 ? 0.0 : gCloud.detail.y * (1.0 - smoothstep(3.5, 6.0, far)), least = view ? gCloud.detail.y * (1.0 - smoothstep(2.2, 4.0, far)) : 0.0;
    // the growing heads are crisp, the sides, the foot and a flat scrap dissolve, from place to place
    float high = saturate((p.y - c.base) / c.tall), low = 1.0 - smoothstep(0.0, 260.0, foot);
    loose = saturate((kLooseMost - smoothstep(0.62, 0.86, cells.r)) * (1.0 - 0.6 * smoothstep(0.3, 0.9, high)));
    loose = max(max(loose, low), kLooseLeast) * (1.0 - smoothstep(20.0, 160.0, c.gap));
    float holes = kRimCells.x * rounded(cells.b).r, seen = kRimCells.x, clump = kLobeSmallMean, near = 0.0;
    if (small > 0.0) {
        // the large lobes bend the lookup slowly, so no cell comes back within a view
        float3 q = c.plan * gCloud.detail.x + kDetailBend * float3(cells.r, -cells.r, cells.r);
        float cell = rounded(detail_texel(q).r).r, strong = small * lerp(0.55, 1.25, smoothstep(0.35, 0.65, cells.b)), crisp = strong * (cell - kLobeSmallMean);
        crisp *= (crisp > 0.0 ? 1.0 : kLobeCut) * smoothstep(crisp > 0.0 ? -0.08 : -0.14, crisp > 0.0 ? 0.12 : 0.06, body) * (1.0 - kLooseSmooth * loose);   // outside the body a small lobe grows on it, never beside it
        body += kLobeSmall * crisp;
        fold += kFoldSmall * crisp;
        foot = heap_foot(p.y, c, cells, (body - dome) * kHeapMetres) + small * heap_young(c) * kFootLobes * (cell - kLobeSmallMean);
        holes += strong * kRimCells.y * cell;
        seen += strong * kRimCells.y;
        if (least > 0.0) {
            float3 finer = kDetailTurn(q);
            float grain = rounded(detail_texel(finer + float3(gCloud.turned.x, 0.0, gCloud.turned.y)).r).r, tip = least * (grain - kLobeSmallMean) * smoothstep(-0.07, 0.07, body) * (1.0 - kLooseSmooth * loose);
            body += kLobeLeast * tip;
            fold += 0.5 * kFoldSmall * tip;
            foot = heap_foot(p.y, c, cells, (body - dome) * kHeapMetres) + heap_young(c) * (small * kFootLobes * (cell - kLobeSmallMean) + least * kFootLeast * (grain - kLobeSmallMean));
            holes += least * kRimCells.z * grain;
            seen += least * kRimCells.z;
            near = gCloud.detail.y * (1.0 - smoothstep(kClumpFar.x, kClumpFar.y, far));
            if (near > 0.0) {
                float speck = rounded(detail_texel(kDetailTurn(finer) + float3(gCloud.turned.z, 0.0, gCloud.turned.w)).r).r, nip = near * (speck - kLobeSmallMean) * smoothstep(-0.06, 0.06, body);
                clump = dot(kClumpCells, float3(cell, grain, speck));
                body += kClumpRelief * nip;
                fold += 0.5 * kFoldSmall * nip;
            }
        }
    }
    // the rim: a slope of a width of its own; where it dissolves round cells thin it by an exponent, which leaves no edge of its own
    float soft = max(loose, smoothstep(0.06, 0.18, -dome));   // what stands well outside its dome is a crumb: it dissolves
    // a scrap and what hangs outside a cloud are wide and thin, a grown cloud's rim narrow and frayed
    shred = smoothstep(0.0, 0.2, -dome);
    float frail = max(heap_frail(c), shred);
    // (inside a grown cloud the holes would show as pits in its front)
    float hole = holes / seen - kRimMean, outer = body + soft * (kRimOut - kRimTorn * lerp(1.0 - smoothstep(0.0, 0.2, body), 1.0, frail) * hole);
    foot -= kFootTorn * low * max(heap_young(c), 0.7) * hole;
    deep = min(outer, foot / kHeapMetres);
    if (deep <= 0.0) return min(outer, foot * kHeapFootRise);
    float whole = pow(saturate(outer / lerp(kRimCrisp, lerp(kRimNarrow, kRimWide, frail), soft)), 1.0 + soft * kRimThin);
    // what hangs out of the body thins before it breaks off
    whole *= lerp(1.0, smoothstep(kCrumb.x, kCrumb.y, core), soft);
    // a frail cloud is as dense as its small heads: gaps between them let the light through, as in a grown one's skin
    whole *= lerp(1.0, lerp(1.0, kInnerFill, frail) * smoothstep(kInner.x, kInner.y, hole), max(frail, kInnerSkin * (1.0 - smoothstep(0.05, 0.4, body))));
    whole *= lerp(1.0, lerp(kRimDense, 1.0, max(smoothstep(0.1, 0.5, body), 1.0 - frail)), soft);
    whole *= saturate(foot * kHeapFootRise * kHeapEdge);
    if (near > 0.0) {
        float share = smoothstep(kLobeSmallMean - kClumpSpread, kLobeSmallMean + kClumpSpread, clump);
        float edge = lerp(kClumpEdge, 1.4, frail);   // a scrap's clumps run into each other, at the same mean
        whole = lerp(whole, saturate((share - 1.0 + whole * (1.0 + 0.5 * kClumpEdge + 0.93 * (edge - kClumpEdge))) / edge), near);
    }
    return whole / kHeapEdge;
}
float heap_density(float body, float t, bool view) { return saturate(body * kHeapEdge) * (view ? smoothstep(0.0, gCloud.nearby.w, t) : 1.0); }  // source: own, manual 38 "The heaps"

// the density in a column: the type's profile over its height, the cover spreading at an anvil, the shape noise eroded by the detail at
// the view ray's distance `t`, by the detail's mean where t is negative; `view` adds the fade at the camera and gives the point's `curl`
float deck_density(float3 p, Column c, float t, bool view, inout float2 curl) {
    // source: schneider2015, own, manual 38 "Detail"
    float h = (p.y - c.base) / max(c.top - c.base, 1.0);
    float cov = column_cover(c, h);
    float closed = smoothstep(kClosedFrom, 1.0, cov);
    float shape = lerp(noise_shape(noise_texel(c.plan * gCloud.map.w)), 1.0, kClosedFloor * closed) * column_profile(c, h);
    float threshold = shape_quantile(1.0 - cov);
    // the threshold sinks by what the mean erosion takes at the foot: an eroded cloud keeps its cover
    float d = saturate((shape * (1.0 - kErosionFoot) - threshold + kErosionFoot) / max(1.0 - threshold, 0.05));
    if (d <= 0.0) return 0.0;
    float e = kErosion * (1.0 - kClosedCalm * closed) * (1.0 - d / kErosionBand) * lerp(1.5, 1.0, saturate(h / kBaseErosion)) * (t >= 0.0 ? carve_at(c, h, t, view, curl) : kCarveMean);
    d = saturate((d - e) / max(1.0 - e, 0.05));
    if (t >= 0.0) d = edge_steepened(d, t);
    return view ? d * smoothstep(0.0, gCloud.nearby.w, t) : d;
}
// the density in a column whatever its cover: a deck's, a heap's, and between the two while a deck closes or an anvil spreads
// source: schneider2015, own, manual 38 "The cloud model"
float column_density(float3 p, Column c, float t, bool view, inout float2 curl) {
    float heap = 0.0;
    if (c.heap > 0.0) {
        float fold;
        float deep;
        float shred;
        heap = heap_density(heap_body(p, c, t, view, curl, fold, deep, shred), t, view);
        if (c.heap >= 1.0) return heap;
    }
    return lerp(deck_density(p, c, t, view, curl), heap, c.heap);
}

// the density at a light sample, which reads the detail at the view ray's distance `view_t` along the view point's curl
// source: schneider2015, own, manual 38 "The cloud model"
float density_at(float3 p, Cover cover, float view_t, float2 curl, Places places) {
    Column c;
    if (!column_at(p, cover, c, places)) return 0.0;
    return column_density(p, c, view_t, false, curl) * cover.y * c.fill;
}

// a column's mean density at a share h of its height without the shape noise: the thresholded density's expectation over the noise's
// quantiles, tabled by profile and cover
float column_mean(Column c, float h) {
    // source: own, manual 38 "The field of clouds"
    float dome = c.heap > 0.0 ? smoothstep(-kLobeSpread, kLobeSpread, heap_dome(c, h) * kHeapMetres / min(c.size, c.tall)) * lerp(1.0, 0.5 * kInnerFill, heap_frail(c)) : 0.0;
    if (c.heap >= 1.0) return dome;
    float2 uv = (float2(column_profile(c, h), column_cover(c, h)) * (kMeanSize - 1.0) + 0.5) / kMeanSize;
    return lerp(mean_texel(uv), dome, c.heap);
}

// the column's mean density at a point: the far light samples, where the noise averages out over the step
// source: own, manual 38 "The field of clouds"
float column_mean_at(float3 p, Cover cover, Places places) {
    Column c;
    if (!column_at(p, cover, c, places)) return 0.0;
    return column_mean(c, (p.y - c.base) / max(c.top - c.base, 1.0)) * cover.y * c.fill;
}

// the diffuse light at a point: the sky above through the column over it, the low sky and the ground's bounce through the column under it
// (the density here stands for the column's above it half way: a dense core darkens the base under it)
float3 ambient_light(float3 p, Column c, float density, float here, float fold = 0.0) {
    // source: own, manual 38 "Lighting and the history"
    float span = max(c.top - c.base, 1.0), h = saturate((p.y - c.base) / span);
    float3 deck = float3(0.0, 0.0, 0.0);
    if (c.heap < 1.0) {
        float above = (0.5 * column_mean(c, 0.5 * (h + 1.0)) * density + 0.5 * here) * (c.top - p.y), below = column_mean(c, 0.5 * h) * density * (p.y - c.base);
        deck = gCloud.ambient_top.rgb * exp(-above * kAmbientExtinction) + gCloud.ambient_low.rgb * (0.5 * exp(-below * kAmbientExtinction));
        if (c.heap <= 0.0) return deck;
    }
    // a heap's surface sees the sky through the cloud over it and the ground from its foot, as far as its folds let it
    float sigma = heap_extinction(c, density), over = max(c.rise * span - (p.y - c.base), 0.0) * sigma, under = max(p.y - c.base, 0.0) * sigma;
    float3 heap = gCloud.ambient_top.rgb * (kHeapSky / (1.0 + kHeapSkyDeep * (over + kHeapSkyUnder / (1.0 + under)))) + gCloud.ambient_low.rgb * (kHeapGround / (1.0 + kHeapGroundFall * under));
    return lerp(deck, heap * exp(kHeapFold * fold), c.heap);
}

// the optical depth towards the light: jittered samples of growing steps inside a cone and one long one, the first `shape_steps` with the shape
// (`view_t` the view ray's distance, `curl` the view point's); over land all take the sky of the point they start from, a second layer one more; source: schneider2015, own, manual 38 "Lighting and the history"
float light_depth(float3 p, uint layer, int shape_steps, float jitter, float view_t, float2 curl, Places places) {
    float3 sun = gCloud.sun_dir.xyz;
    float3 a = normalize(cross(sun, abs(sun.y) < 0.999 ? float3(0.0, 1.0, 0.0) : float3(1.0, 0.0, 0.0)));
    float3 b = cross(sun, a);
    float optical = 0.0, len = gCloud.light.x, dist = 0.0, second = 0.0;
    float2 upper = gCloud.shells.zw;
    int steps = min(int(gCloud.light_march.x), 64), last = steps + (kSecondForm && layer == 0u && upper.y > 0.0 && p.y < lerp(upper.x, upper.y, 0.35) ? 1 : 0);
    for (int j = 0; j <= last; ++j) {
        float3 q = p;
        float weight = gCloud.light.w;
        uint at = layer;
        if (j < steps) {
            float u = frac(jitter + float(j) * 0.6180340), angle = frac(jitter * 1.7 + float(j) * 0.3819660) * 6.2831853;
            float along = dist + u * len;
            q = p + sun * along + (a * cos(angle) + b * sin(angle)) * (gCloud.light_march.z * along * frac(jitter * 2.3 + float(j) * 0.7548777));
            weight = len;
            dist += len;
            len *= gCloud.light.y;
        } else if (j == steps) {
            q = p + sun * gCloud.light.z;
        } else if (kSecondForm && j > steps) {
            q = p + sun * ((lerp(upper.x, upper.y, 0.35) - p.y) / max(sun.y, 0.1));
            at = 1u;
            places = no_places();
        }
        Cover cover = cover_at(q.xz, at);
        Column c;
        bool there = column_of(q, cover, c, places);
        if (kSecondForm && j > steps) {
            if (there) second = column_mean(c, 0.4) * cover.y * c.fill * (c.top - c.base) / max(sun.y, 0.1);
        } else if (there && q.y > c.base && q.y < c.top) {
            float d = j < shape_steps ? column_density(q, c, view_t, false, curl) : column_mean(c, (q.y - c.base) / max(c.top - c.base, 1.0));
            optical += d * cover.y * c.fill * weight;
        }
    }
    return (optical + second) * kExtinction0 * kLightExtinction;
}

// the three multiple-scattering octaves' phase for a ray, once per ray
// source: wrenninge2013, own, manual 38 "The heaps"
float3 octave_phases(float cos_theta) {
    float3 phases;
    float phase_scale = 1.0;
    [unroll] for (int a = 0; a < 3; ++a) {
        float c = cos_theta * phase_scale;
        phases[a] = lerp(1.0, lerp(cloud_phase(c), hg_phase(c, kSilverG), kSilverWeight), phase_scale);
        phase_scale *= 0.5;
    }
    return phases;
}

// the sun's light behind an optical depth, by the four ways it takes: straight into a heap (Beer's law), wandering through a heap's depth,
// which falls as its reciprocal, a deck's octaves of multiple scattering, and what lights a closing deck from above
float4 sun_ways(float optical, float3 phases) {
    // source: wrenninge2013, own, manual 38 "The heaps"
    float deck = 0.0, attenuation = 1.0, depth = optical / kLightExtinction;
    [unroll] for (int a = 0; a < 3; ++a) {
        deck += attenuation * phases[a] * exp(-optical * attenuation);
        attenuation *= 0.5;
    }
    return float4(kHeapScale * phases.x * exp(-kHeapLight * depth), kHeapShare * lerp(phases.z, phases.y, kHeapForward) * pow(1.0 + kHeapDeep * depth, -kHeapPower),
                  kDeckScale * deck, 1.0 - exp(-0.25 * optical));
}
// how much of each a point takes: `powder_share` of the powder term in a deck, `thick` the optical depth of a heap (manual 38)
// source: schneider2015, own, manual 38 "The heaps"
float4 sun_shares(float density_here, float powder_share, float heap, float thick = 1e3, float from_above = 0.0) {
    return float4(heap, heap / (1.0 + kHeapThin / thick), (1.0 - heap) * lerp(1.0, (1.0 - exp(-density_here * 7.0)) * 1.6, powder_share), from_above);
}

// A thin layer above the low shell (manual 38): a fixed count of jittered steps between its base and
// top, the shape noise at the layer's own scale thresholded at its cover, lit through the layer above the point and by the sky
static const float kAltoTile = 24000.0;    // the alto cells' noise tile: cells of 2 to 6 km
static const float kAltoDensity = 0.1;     // the alto layer's density at full noise: an optical depth of 4 through its 800 m
static const float kCirrusThickness = 600.0;
static const float kCirrusDensity = 0.006; // ice: the sun and the sky shine through
static const float kCirrusPatchTile = 24000.0;  // the noise tile of the cirrus' patches: cells of 2 to 6 km, two of them over each other
static const float kCirrusFrom = 0.865, kCirrusSoft = 0.22;   // where a patch begins and over how much of the noise it fades in
static const float kCirrusStrandTile = 8100.0;  // the strands' noise tile across them, the fibres' frame's period (render.cpp's): 1 to 2 km wide
static const float kCirrusStrands = 0.6, kCirrusFloor = 0.25;   // how much the strands and the fibres take out of a patch
static const float kCirrusFibreLength = 4.0;    // render.cpp's: a strand's length over its width, along the wind; a fibre is three times as long again
static const float2 kCirrusFibreTiles[4] = {float2(3.0, 9.0), float2(4.0, 14.0), float2(1.0, 3.0), float2(2.0, 4.0)};  // each sheet's two sets: whole noise tiles in it
static const float2 kCirrusParted = float2(0.35, 0.75);   // over how much of a field of 1 km cells the fibres part
static const float kCirrusFibreTexel = 2.7;     // the coarser sheet's noise texel over the detail's
static const float kCirrusWave = 3000.0, kCirrusStrandBend = 700.0, kCirrusFibreBend = 90.0;   // m: how far the strands curl with a field of wide cells and bend about the patches', the fibres in them

// a fibre from the detail noise's wispy channel, clumped by its billowy one; its mean over the noise is erosion.w
// source: own, manual 38 "The alto shell and the cirrus"
float cirrus_fibre(float3 at) {
    float4 a = detail_texel(at);
    return smoothstep(0.2, 0.8, a.g) * (0.7 + 0.3 * a.r);
}

// the cirrus on one of its sheets at a place of the plan (t its distance, `across` how much wider a pixel is there over the fibres): soft
// patches where two fields of wide cells meet, strands along the wind in them and fibres in those
float cirrus_density(float2 at, uint sheet, float cover, float t, float across) {
    // source: own, manual 38 "The alto shell and the cirrus"
    float3 plan = float3(at.x + gCloud.cloud.z, 0.0, at.y + gCloud.cloud.w) / kCirrusPatchTile;
    float4 n = noise_texel(plan);
    float wide = noise_texel(plan + float3(0.0, 0.43 + 0.37 * float(sheet), 0.0)).r;
    float patch = smoothstep(0.0, 1.0, (0.55 * n.r + 0.45 * wide - kCirrusFrom + 0.35 * cover) / kCirrusSoft);
    if (patch <= 0.0) return 0.0;
    float2 w = gCloud.cirrus.xy, f = float2(dot(at, w) / kCirrusFibreLength, dot(at, float2(-w.y, w.x))) + gCloud.cirrus.zw;
    f.y += (noise_texel(plan + float3(0.0, 0.71, 0.0)).r - 0.75) * kCirrusWave + (n.g - 0.48) * kCirrusStrandBend;
    float strand = smoothstep(0.55, 0.95, noise_texel(float3(f.x / kCirrusStrandTile, 0.37 * float(sheet), f.y / kCirrusStrandTile)).r);
    f.y += (n.b - 0.5) * kCirrusFibreBend;
    // two sets of fibres of different widths over each other, each the mean where a pixel spans it: one set alone draws even ribs
    float fibre = 0.0;
    for (uint k = 0; k < 2; ++k) {
        float2 tiles = kCirrusFibreTiles[2u * (sheet & 1u) + k];  // along and across the wind in the frame's period
        float set = cirrus_fibre(float3(f.x * tiles.x / kCirrusStrandTile + 0.37 * float(k), 0.3 * float(sheet) + 0.41 * float(k), f.y * tiles.y / kCirrusStrandTile));
        float far = smoothstep(gCloud.detail.z, 2.0 * gCloud.detail.w, t * across * tiles.y / (kCirrusFibreTiles[0].y * kCirrusFibreTexel * kFineFade));
        fibre += 0.5 * lerp(set, gCloud.erosion.w, far);
    }
    // they part in places only, a veil between them
    float parted = smoothstep(kCirrusParted.x, kCirrusParted.y, noise_texel(float3(2.0 * f.x / kCirrusStrandTile + 0.2, 0.63, 2.0 * f.y / kCirrusStrandTile)).g);
    return patch * lerp(1.0, strand, kCirrusStrands) * (1.0 - (1.0 - kCirrusFloor) * parted * (1.0 - fibre)) * saturate(8.0 * cover);
}
// source: own, manual 38 "The alto shell and the cirrus"
Span thin_layer(float3 cam, float3 ray, float base, float top, float cover, int steps, bool cirrus, float scene, float3 phases, float jitter) {
    Span o;
    o.light = float3(0.0, 0.0, 0.0);
    o.transmittance = 1.0;
    o.weighted = 0.0;
    o.first_hit = -1.0;
    if (cover <= 0.0 || steps <= 0 || abs(ray.y) < 1e-4) return o;
    float tb = (base - cam.y) / ray.y, tt = (top - cam.y) / ray.y;
    float t0 = max(min(tb, tt), 0.0), t1 = min(min(max(tb, tt), scene), kLayerReach);
    if (t1 <= t0) return o;
    float step_len = cirrus ? (top - base) / float(steps) * min(1.0 / abs(ray.y), 3.0) : (t1 - t0) / float(steps);
    float threshold = shape_quantile(1.0 - cover);
    // a pixel's length over the plan across the fibres, for a flat look along the wind up to ten times its width
    float across = lerp(1.0, 1.0 / max(abs(ray.y), 0.1), abs(dot(ray.xz, float2(-gCloud.cirrus.y, gCloud.cirrus.x))) / max(length(ray.xz), 1e-3));
    float3 sun_dir = gCloud.sun_dir.xyz;
    for (int k = 0; k < steps; ++k) {
        // the cirrus is thin sheets, each met at its own height: fibres marched through the layer's depth stand as curtains
        float over = lerp(base, top, (float(k) + 0.5) / float(steps)) - cam.y;
        float t = cirrus ? over / ray.y : t0 + (float(k) + jitter) * step_len;
        if (cirrus && (t <= 0.0 || t >= min(scene, kLayerReach))) continue;
        float3 p = cam + ray * t;
        float h = saturate((p.y - base) / max(top - base, 1.0));
        float d;
        if (cirrus) {
            // a camera that climbs through a sheet sees it fade
            d = cirrus_density(p.xz, uint(k), cover, t, across) * kCirrusDensity * saturate(abs(over) * 0.005);
        } else {
            float3 q = float3(p.x + gCloud.cloud.z, p.y, p.z + gCloud.cloud.w);
            float4 n = noise_texel(q / kAltoTile);
            float shape = noise_shape(n) * saturate(4.0 * h * (1.0 - h) * 1.6);
            d = saturate((shape - threshold) / max(1.0 - threshold, 0.05)) * kAltoDensity;
        }
        if (d <= (cirrus ? 0.00002 : 0.002)) continue;
        if (o.first_hit < 0.0) o.first_hit = t;
        float sigma = d * kExtinction0;
        float step_t = exp(-sigma * step_len);
        // the light through the layer above the point, at the point's density, towards the sun
        float optical = d * kExtinction0 * kLightExtinction * (top - p.y) / max(sun_dir.y, 0.1);
        float3 ambient = lerp(gCloud.ambient_low.rgb, gCloud.ambient_top.rgb, 0.5 + 0.5 * h) * exp(-d * kAmbientExtinction * (top - p.y));
        float3 scatter = gCloud.sun_top.rgb * dot(sun_ways(optical, phases), sun_shares(d, cirrus ? 0.0 : kPowderShare, 0.0)) + ambient;
        o.light += o.transmittance * scatter * (1.0 - step_t);
        o.weighted += t * o.transmittance * (1.0 - step_t);
        o.transmittance *= step_t;
    }
    return o;
}

// two spans' clouds in the order the ray meets them
// source: own, manual 38 "The alto shell and the cirrus"
float4 in_front(Span a, float4 ca, Span b, float4 cb) {
    bool a_first = a.first_hit >= 0.0 && (b.first_hit < 0.0 || a.first_hit <= b.first_hit);
    float4 n = a_first ? ca : cb, f = a_first ? cb : ca;
    return float4(n.rgb + n.a * f.rgb, n.a * f.a);
}

// the full resolution pixel of a march texel's block that the march samples this frame
// source: own, manual 38 "Accumulation"
int2 sampled_pixel(int2 texel, int2 last_pixel) {
    int span = int(1.0 / gCloud.frame.y + 0.5);
    return min(texel * span + int2(gCloud.sample.xy), last_pixel);
}

float fine_step(float t, bool near_pass) { return near_pass ? max(gCloud.erosion.z, t * kNearStepScale) : max(gCloud.march.z, sqrt(t) * gCloud.march.y); }  // source: schneider2015, own, manual 38 "The march"

// a point's share of the sun's light that a closed deck lets through as diffuse light, where the octaves have died: at its base the share
// that lights the air under it (`cloud_lighting`), more under a thin cell, three times as bright straight up as at the horizon (manual 38); source: own, manual 38 "The closed deck"
float deck_from_above(float3 p, Column c, Cover cover, float rise) {
    float closing = saturate((cover.x - kDeckClosing) / (1.0 - kDeckClosing));
    if (closing <= 0.0) return 0.0;
    float share = clamp(1.0 - cover.x * (0.25 + 0.65 * cover.y), 0.05, 1.0), height = max(p.y - c.base, 0.0);
    float through = share / (share + (1.0 - share) * c.fill * c.lobe / kDeckFill);
    float lean = lerp(1.0, (3.0 + 6.0 * saturate(rise)) / 7.0, exp(-height / kLeanDepth));
    float inside = lerp(through, 1.0, saturate(height / max(c.top - c.base, 1.0)));
    return closing * max(gCloud.sun_dir.y, 0.0) * inside * lean;
}

// the earth's bend: a point's height over the ground grows with the square of its way over the plan, by half the earth's curvature
static const float kBend = 7.848e-8;
// source: own, manual 38 "The far deck"
float3 on_ray(float3 cam, float3 ray, float t) {
    float3 p = cam + ray * t;
    p.y += kBend * dot(ray.xz, ray.xz) * t * t;
    return p;
}
// how far along a ray from the height `from` it first meets a height, 1e9 where it never does
// source: own, manual 38 "The far deck"
float to_height(float from, float3 ray, float height) {
    float a = kBend * dot(ray.xz, ray.xz), c = from - height, d = ray.y * ray.y - 4.0 * a * c;
    if (c <= 0.0) return -2.0 * c / max(ray.y + sqrt(max(d, 0.0)), 1e-9);
    return d < 0.0 || ray.y >= 0.0 ? 1e9 : 2.0 * c / (sqrt(d) - ray.y);
}

// m along a ray from a height to a band of them, 0 within it, by the steepest it climbs and falls on
float ahead_of(float y, float2 band, float up, float down) { return max(max(band.x - y, 0.0) / up, max(y - band.y, 0.0) / down); }  // source: own, manual 38 "Cloud shadows"
// m along the ray before the heights of the lower layer (x) and of the second (y), 0 within them; beyond the land and the zones the lower one's are fewer; source: own, manual 38 "Cloud shadows"
float2 layers_ahead(float3 p, float3 ray, float t, float t1, float way) {
    float bend = 2.0 * kBend * dot(ray.xz, ray.xz), up = max(ray.y + bend * t1, 1e-6), down = max(-ray.y - bend * t, 1e-6);
    float2 ahead = float2(gCloud.shells.y > 0.0 ? ahead_of(p.y, gCloud.shells.xy, up, down) : 1e9, gCloud.shells.w > 0.0 ? ahead_of(p.y, gCloud.shells.zw, up, down) : 1e9);
    if (ahead.x > 0.0 || gCloud.open.z < 0.5) return ahead;
    float beyond = has_land(gCloud.land) ? land_gap(gCloud.land, p.xz) : 1e9;
    if (beyond > 0.0 && gCloud.zones.x > 0.5) {
        CloudZones zones;
        beyond = min(beyond, zone_footprint_gap(zones, p.xz + gCloud.origin.xz));
    }
    if (beyond > 0.0) ahead.x = min(ahead_of(p.y, gCloud.open.xy, up, down), beyond * way);
    return ahead;
}

// a ray through the pixel, its scene distance, and where it crosses the shell
struct Ray { float3 dir; float scene; float t0; float t1; float reach; };
// source: own, manual 38 "The march"
Ray ray_along(float3 dir, float scene) {
    Ray r;
    r.dir = dir;
    r.scene = scene;
    float3 cam = gCloud.camera.xyz;
    float base_y = gCloud.slab.x, top_y = gCloud.slab.x + gCloud.slab.y;
    float tb = to_height(cam.y, r.dir, base_y), tt = to_height(cam.y, r.dir, top_y);
    bool inside = cam.y > base_y && cam.y < top_y;   // on a face of the shell the way to it is 0, no exit
    r.t0 = inside ? 0.0 : min(tb, tt);
    r.t1 = inside ? min(tb, tt) : max(tb, tt);
    // a broken cover is marched cloud by cloud to the horizon, a closed deck to where the far deck takes it on
    r.reach = cover_at(on_ray(cam, r.dir, gCloud.slab.w * kFarDeckStart).xz).x < 1.0 ? kLayerReach : gCloud.slab.w;
    r.t1 = min(min(r.t1, r.scene), r.reach);
    return r;
}
// source: own, manual 38 "The march"
Ray ray_of(int2 pixel, float nearest) {
    float2 uv = (float2(pixel) + 0.5) * gCloud.sample.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float3 dir = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y);
    return ray_along(dir, nearest >= gCloud.right.w * 0.999 ? 1e30 : nearest / max(dot(dir, gCloud.forward.xyz), 1e-3));
}

static const int kTiles = 128, kParts = 256, kPartTexels = 4, kPartRim = 1;   // a tile is 2 x 2 parts, a part 4 x 4 texels of the map
static const float kNoBand = 60000.0, kBandSpare = 40.0;   // m, a tile without a cloud; what the heights between two texels leave their own by
static const float kPast = 1000.0;   // km, past every ray's end
static const float kWalkLeast = 16.0;   // m, the shortest step from band to band, which a span begins earlier by

// per part of a tile the lowest underside and the highest top of the clouds that stand in it, xy the lower layer's, zw the second one's
// source: own, manual 38 "The spans of a ray"
[shader("fragment")]
float4 fsTileParts(FullOut i) : SV_Target0 {
    float4 o = float4(kNoBand, -kNoBand, kNoBand, -kNoBand);
#if !JAGE_BINDLESS_SLOTS
    float texel = 1.0 / (gCloud.map.z * float(kParts * kPartTexels));
    float2 corner = gCloud.map.xy + (floor(i.position.xy) * float(kPartTexels) + 0.5) * texel;
    for (uint layer = 0u; layer < 2u; ++layer) {
        if ((layer == 0u ? gCloud.shells.y : gCloud.shells.w) <= 0.0) continue;
        float wind_from = layer == 0u ? gCloud.wind.z : gCloud.wind_second.z;
        float2 band = float2(kNoBand, -kNoBand);
        for (int k = 0; k < kPartTexels * kPartTexels; ++k) {
            float3 p = float3(corner.x + float(k % kPartTexels) * texel, wind_from, corner.y + float(k / kPartTexels) * texel);
            Cover cover = cover_at(p.xz, layer);
            Column c;
            Places places = no_places();
            if (column_of(p, cover, c, places)) band = float2(min(band.x, c.base - kBandSpare), max(band.y, c.top + kBandSpare));
        }
        if (layer == 0u) o.xy = band;
        else o.zw = band;
    }
#endif
    return o;
}

// per tile of the weather map the heights of the clouds in it and in its rim, from the parts
// source: own, manual 38 "The spans of a ray"
[shader("fragment")]
float4 fsTiles(FullOut i) : SV_Target0 {
    float4 o = float4(kNoBand, -kNoBand, kNoBand, -kNoBand);
#if !JAGE_BINDLESS_SLOTS
    if (gCloud.spans.w > 0.0 && distance(i.position.xy, gCloud.spans.xy) < gCloud.spans.w) return o;
    int2 own = int2(i.position.xy) * (kParts / kTiles);
    for (uint layer = 0u; layer < 2u; ++layer) {
        float2 shell = layer == 0u ? gCloud.shells.xy : gCloud.shells.zw;
        if (shell.y <= 0.0) continue;
        float3 wind = layer == 0u ? gCloud.wind.xyz : gCloud.wind_second.xyz;
        // what stands over a tile leans in from the windward side
        float2 lean = wind.xy * max(shell.y - wind.z, 0.0) * gCloud.map.z * float(kParts);
        int2 from = own + int2(floor(min(-lean, 0.0))) - kPartRim, to = own + int2(ceil(max(-lean, 0.0))) + kParts / kTiles + kPartRim;
        // past the map clouds can stand at every height
        float2 band = any(from < 0) || any(to > kParts) ? float2(-kNoBand, kNoBand) : float2(kNoBand, -kNoBand);
        for (int z = max(from.y, 0); z < min(to.y, kParts); ++z)
            for (int x = max(from.x, 0); x < min(to.x, kParts); ++x) {
                float4 part = bindless_load(gPush.tiles, int3(x, z, 0));
                float2 b = layer == 0u ? part.xy : part.zw;
                band = float2(min(band.x, b.x), max(band.y, b.y));
            }
        if (layer == 0u) o.xy = band;
        else o.zw = band;
    }
#endif
    return o;
}

// m along a ray until it comes to a band of heights that widens by `wide`, 0 within; `stay` takes the way it stays within
// source: own, manual 38 "The spans of a ray"
float band_ahead(float y, float2 band, float wide, float up, float down, inout float stay) {
    if (band.x > band.y) return 1e9;
    band += float2(-wide, wide);
    if (y < band.x) return (band.x - y) / up;
    if (y > band.y) return (y - band.y) / down;
    stay = max(stay, min((band.y - y) / up, (y - band.x) / down));
    return 0.0;
}
// the two spans of a block's rays in which clouds can be, km: start and end of each, kPast where there is none; the second one takes in all behind it
// source: own, manual 38 "The spans of a ray"
[shader("fragment")]
float4 fsSpans(FullOut i) : SV_Target0 {
    float4 o = float4(0.0, kPast, kPast, kPast);
#if !JAGE_BINDLESS_SLOTS
    float2 ndc = float2(i.position.x / gCloud.spans.x * 2.0 - 1.0, 1.0 - i.position.y / gCloud.spans.y * 2.0);
    float3 dir = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y), cam = gCloud.camera.xyz;
    float wide = gCloud.spans.z, bend = 2.0 * kBend * dot(dir.xz, dir.xz), low = gCloud.slab.x, high = gCloud.slab.x + gCloud.slab.y, t = 0.0;
    if (cam.y < low) t = to_height(cam.y, normalize(float3(dir.x, dir.y + wide, dir.z)), low);
    else if (cam.y > high) t = to_height(cam.y, normalize(float3(dir.x, dir.y - wide, dir.z)), high);
    o.x = kPast;
    if (t >= kLayerReach) return o;
    t = max(t * 0.98, 0.0);
    int spans = 0;
    bool open = false;
    for (int k = 0; k < 160; ++k) {
        float3 p = on_ray(cam, dir, t);
        float room = t * wide;
        if (t >= kLayerReach || (p.y > high + room && dir.y > wide) || (p.y < low - room && dir.y + bend * kLayerReach < -wide)) break;
        float2 at = (p.xz - gCloud.tiles.xy) * gCloud.tiles.z;
        // past the tiles or the map, which goes on mirrored there, clouds can be anywhere
        float2 in_map = abs((p.xz - gCloud.map.xy) * gCloud.map.z - 0.5);
        bool beyond = min(at.x, at.y) < 0.0 || max(at.x, at.y) >= float(kTiles) || max(in_map.x, in_map.y) > 0.49 || k == 159;
        float stay = 0.0, ahead = 0.0, out_of = 1e9;
        if (!beyond) {
            float4 b = bindless_load(gPush.tiles, int3(int2(at), 0));
            float up = max(dir.y + bend * (t + 2000.0), 1e-6) + wide, down = max(-dir.y - bend * t, 1e-6) + wide;
            ahead = min(band_ahead(p.y, b.xy, room, up, down, stay), band_ahead(p.y, b.zw, room, up, down, stay));
            float2 speed = dir.xz * gCloud.tiles.z, way = (step(0.0, speed) - frac(at)) / select(abs(speed) < 1e-9, 1e-9, speed);
            out_of = max(min(way.x, way.y), 0.0) + 1.0;
        }
        if (ahead > 0.0) {
            // a gap shorter than a tile is marched
            open = open && ahead < 256.0;
            t += max(min(ahead, out_of), kWalkLeast);
        } else {
            if (!open) {
                if (spans == 2) { o.w = kPast; return o; }
                float from = max(t - kWalkLeast, 0.0) * 0.000998;
                if (spans == 0) o.xy = float2(from, kPast);
                else o.zw = float2(from, kPast);
                ++spans;
                open = true;
            }
            if (beyond) {
                if (spans == 1) o.y = kPast;
                else o.w = kPast;
                return o;
            }
            t += max(min(stay, out_of), kWalkLeast);
        }
        if (open && spans == 1) o.y = t * 0.001002;
        else if (open) o.w = t * 0.001002;
    }
#endif
    return o;
}

static const float kStepGrows = 0.25;   // of a marched pixel, each step inside a heap over the one before: more draws dark lines into a torn rim
static const int kVeilLight = 3;   // in a heap's thin veil the light is taken every third step and kept between
static const int kNotes = 16;      // the points a ray notes before it lights them
// a point of a ray to light: x its distance, y the light march's jitter and 2 in the second layer; the detail's curl there and what it takes of the sun's four ways, in half floats
struct Note { float2 at; uint curl; uint2 shares; };
// the scalar forms ask SPIR-V, and with it GLSL ES, for 16 bit types; the vector ones are loops in Metal
// source: own, manual 38 "The march"
uint pair_packed(float2 v) {
    __target_switch {
    case spirv: return packHalf2x16(v);
    default: return f32tof16(v.x) | (f32tof16(v.y) << 16u);
    }
}
// source: own, manual 38 "The march"
float2 pair_of(uint v) {
    __target_switch {
    case spirv: return unpackHalf2x16ToFloat(v);
    default: return float2(f16tof32(v & 0xffffu), f16tof32(v >> 16u));
    }
}
uint2 shares_packed(float4 v) { return uint2(pair_packed(v.xy), pair_packed(v.zw)); }  // source: own, manual 38 "The march"

// the march over [t0, t1]: empty space in long steps over the map alone; inside a column one step back, then fine steps until eight in a
// row are empty; its first steps from the camera finer in the near span; between heaps it leaps to the next one's margin
Span march_span(float3 cam, float3 ray, float t0, float t1, float jitter, float light_jitter, bool near_pass, float carry, float3 phases, float4 spans) {
    // source: schneider2015, own, manual 38 "The march"
    Span o;
    o.light = float3(0.0, 0.0, 0.0);
    o.transmittance = 1.0;
    o.weighted = 0.0;
    o.first_hit = -1.0;
    float coarse = gCloud.march.w;
    // the ray's way per metre over the plan, by its fastest course
    float way = max(length(ray.xz), length(ray.xz - gCloud.wind.xy * ray.y));
    if (kSecondForm && gCloud.shells.w > 0.0) way = max(way, length(ray.xz - gCloud.wind_second.xy * ray.y));
    way = 1.0 / max(way, 1e-3);
    // the first sample jittered inside the span, however short it is (a surface or the shell's exit close behind its start)
    float t = t0 + jitter * min(fine_step(t0, near_pass) * coarse, t1 - t0), begin = t0, lost = 0.0;
    bool fine = false, whole = kCountForm && uint(gCloud.air_heights.z) == 5u;   // CloudDebug Lost: the whole ray, and what of it lies outside the spans
    int empty = 0;
    float base_y = gCloud.slab.x;
    int most = min(int(2.25 * gCloud.march.x), 16384);   // few rays need the last third: the ones along many clouds' rims
    int shape_steps = int(gCloud.light_march.y), hits = 0, within = 0, s = 0;
    float before = 0.0, last = 0.0;
    int kept = kVeilLight;   // the steps since the last note
    bool over_first = false, open_first = true;   // the lower layer's column at this point is known and empty
    float gap_first = 1e9;
    bool open_way = true;
    Note notes[kNotes];
    float4 shares = float4(0.0, 0.0, 0.0, 0.0);   // of the last note
    // the march notes the points to light and lights them after it: the rays a device runs together take their light marches at the same time
    while (open_way) {
        int noted = 0;
        for (; s < most && t < t1 && noted < kNotes; ++s) {
            float3 p = on_ray(cam, ray, t);
            // the steps left reach the march's end: a long ray takes longer steps rather than stopping short
            float step_len = max(fine_step(t, near_pass), ((t < gCloud.slab.w ? min(t1, gCloud.slab.w) : t1) - t) / float(max(most - s, 1)));
#if !JAGE_BINDLESS_SLOTS
            // out of the span the clouds can be in: on to the next one
            if (kLandForm && t > spans.y) spans = float4(spans.zw, 1000.0 * kPast, 1000.0 * kPast);
            if (kLandForm && t < spans.x && !whole) {
                fine = false;
                before = 0.0;
                begin = spans.x;
                t = begin + jitter * step_len;
                continue;
            }
#endif
            // the layer the point's height lies in, `other` the way to the next one; between them one leap
            uint layer = 0u;
            float other = 1e9;
            if ((kLandForm || kSecondForm) && gCloud.open.w > 0.5) {
                float2 ahead = layers_ahead(p, ray, t, t1, way);
                if (min(ahead.x, ahead.y) > 0.0) {
                    fine = false;
                    before = 0.0;
                    t += min(ahead.x, ahead.y) + jitter * step_len;
                    continue;
                }
                layer = ahead.x > 0.0 ? 1u : 0u;
                other = max(ahead.x, ahead.y);
            }
            if (kSecondForm && over_first) layer = 1u;
            Column c;
            Cover cover = cover_at(p.xz, layer);
            bool inside = column_at(p, cover, c);
            if (kSecondForm && !inside && other <= 0.0 && layer == 0u) {
                // the second layer holds the height too: its column in the next turn, or the way to the nearer of the two
                over_first = true;
                open_first = c.clear;
                gap_first = c.gap;
                --s;
                continue;
            }
            if (kSecondForm && over_first) {
                c.clear = c.clear && open_first;
                c.gap = min(c.gap, gap_first);
                over_first = false;
            }
            if (other <= 0.0) other = 1e9;
            if (!fine) {
                if (inside) {
                    fine = true;
                    empty = 0;
                    // one coarse step back, keeping the ray's jitter where that would reach behind its start
                    if (c.heap < 1.0) t = max(begin + jitter * min(step_len, t1 - begin), t - step_len * (coarse - 1.0));
                } else {
                    // the leap ends short of a zone's footprint too, whose cover is another
                    float room = c.gap;
                    if (c.clear && gCloud.zones.x > 0.5) {
                        CloudZones zones;
                        room = min(room, zone_footprint_gap(zones, p.xz + gCloud.origin.xz));
                    }
                    t += min(c.clear && room > kFieldNear ? max((room - kFieldMargin) * way, step_len) : step_len * (c.heap < 1.0 ? coarse : 1.0), max(other, step_len));
                }
                continue;
            }
            float2 curl = float2(0.0, 0.0);
            float fold = 0.0, deep = 0.0, shred = 0.0, d = 0.0;
            if (inside && c.heap >= 1.0) {
                // up to a heap by its distance, over its outline in steps of a marched pixel that grow inside
                // (they widen as the steps run out, and the last eighth reaches the march's end)
                float near = max(max(kHeapStep, t * kPixelStep / gCloud.detail.z), s * 8 > most * 7 ? step_len : 0.0) * (1.0 + 3.0 * smoothstep(0.3, 1.0, float(s) / float(most)));
                float body = heap_body(p, c, t, true, curl, fold, deep, shred);
                if (body <= 0.0) {
                    before = body;
                    kept = kVeilLight;
                    last = clamp(-0.7 * body * kHeapMetres, 1.6 * near, step_len * coarse);
                    t += last;
                    hits = 0;
                    within = 0;
                    continue;
                }
                // onto the outline by the line between the last two points and one depth into it: a depth left to the steps draws rings
                if (before < 0.0) {
                    t += near * (0.25 + 0.5 * frac(jitter + float(s) * 0.6180340)) - last * deep / (deep - before);
                    before = 0.0;
                    continue;
                }
                // each step inside is a pixel longer than the one before, in a veil as in the body
                step_len = near * (1.0 + kStepGrows * float(within++));
                d = heap_density(body, t, true) * cover.y * c.fill;
                hits += d > 0.3 ? 1 : 0;
            } else if (inside) {
                d = column_density(p, c, t, true, curl) * cover.y * c.fill;
            }
            if (d > 0.002) {
                empty = 0;
                if (o.first_hit < 0.0) o.first_hit = t;
                // droplets scatter forwards: through a heap's thin parts what stands behind it shines, a bright cloud or the sky
                float sigma = d * kExtinction0 * lerp(1.0, kHeapSee, c.heap);
                // a step integrates no further than the span's end: the scene's surface, the shell's exit, the far span's start
                float step_t = exp(-sigma * min(step_len, t1 - t));
                float gives = o.transmittance * (1.0 - step_t);
                if (kCountForm && t < spans.x) lost += gives;
                if (hits > 0 || c.heap < 1.0 || ++kept >= kVeilLight || noted == 0) {
                    if (noted > 0) notes[noted - 1].shares = shares_packed(shares);
                    notes[noted].at = float2(t, frac(light_jitter + float(s) * 0.7548777) + 2.0 * float(layer));
                    notes[noted].curl = pair_packed(curl);
                    shares = float4(0.0, 0.0, 0.0, 0.0);
                    ++noted;
                    kept = 0;
                }
                // at an underside the folds lie in shade and what hangs out of them is light
                float relief = c.heap < 1.0 ? 1.0 : exp(kUnderFold * (1.0 - smoothstep(kUnderFoldFar.x, kUnderFoldFar.y, t / gCloud.detail.z)) * (fold - kUnderFoldMean) * exp(-max(p.y - c.base, 0.0) / kUnderFoldRise));
                shares += gives * relief * sun_shares(d, kPowderShare, c.heap, heap_extent(c) * heap_extinction(c, cover.y) * (1.0 - 0.9 * shred), deck_from_above(p, c, cover, ray.y));
                o.light += gives * relief * ambient_light(p, c, cover.y, d, fold);
                o.weighted += t * gives;
                o.transmittance *= step_t;
                // past the cut the ray is opaque; every ray's light and depth are taken over what it lets through above the cut, so no edge shows
                if (o.transmittance * carry < kOpaqueCut) {
                    open_way = false;
                    break;
                }
            } else if (++empty >= 8 || c.heap >= 1.0) {
                fine = false;   // behind a heap at once: the way to the next is known
            }
            t += step_len;
        }
        if (noted > 0) notes[noted - 1].shares = shares_packed(shares);
        open_way = open_way && s < most && t < t1;
        for (int k = 0; k < noted; ++k) {
            float4 at = float4(notes[k].at, pair_of(notes[k].curl));
            float3 p = on_ray(cam, ray, at.x);
            uint layer = kSecondForm && at.y >= 2.0 ? 1u : 0u;
            Places places = no_places();
            if (kLandForm && gCloud.land.air.w > 0.5) places_of(p, layer, places);
            float optical = light_depth(p, layer, at.x < kLightShapeFar ? shape_steps : shape_steps / 2, at.y - 2.0 * float(layer), at.x, at.zw, places);
            o.light += lerp(gCloud.sun_irradiance.rgb, gCloud.sun_top.rgb, saturate((p.y - base_y) / gCloud.slab.y)) * dot(sun_ways(optical, phases), float4(pair_of(notes[k].shares.x), pair_of(notes[k].shares.y)));
        }
    }
    float open = saturate((o.transmittance * carry - kOpaqueCut) / (1.0 - kOpaqueCut)) / max(carry, 1e-3), full = (1.0 - open) / max(1.0 - o.transmittance, 1e-3);
    // the distance of a veil of less than a thousandth too: scaled by the light's bounded share it would come nearer than the veil lies
    if (o.transmittance < 1.0) { o.light *= full; o.weighted *= (1.0 - open) / max(1.0 - o.transmittance, 1e-6); o.transmittance = open; }
    if (kCountForm && uint(gCloud.air_heights.z) == 4u && !near_pass) {
        o.light = float3(1.0, 1.0, 1.0) * float(s);
        o.transmittance = 0.0;
        o.weighted = o.first_hit = t0;
    }
    if (whole) o.light = float3(lost, lost, lost);
    return o;
}

// the share of the air before a cloud, over the way to `far`, that the clouds shade from the sun
static const int kAirSteps = 4;
// source: own, manual 38 "The heaps"
float air_shade(float3 cam, float3 ray, float far, float jitter) {
    float3 sun = gCloud.sun_dir.xyz;
    float shaded = 0.0;
    for (int i = 0; i < kAirSteps; ++i) {
        float3 p = cam + ray * (far * (float(i) + jitter) / float(kAirSteps));
        // one height of the shell a step, half the shell's depth for the way through it
        float3 q = p + sun * (max(gCloud.slab.x + frac(jitter + float(i) * 0.6180340) * gCloud.slab.y - p.y, 0.0) / sun.y);
        uint layer = kSecondForm && gCloud.shells.w > 0.0 && (q.y > gCloud.shells.y || q.y < gCloud.shells.x) ? 1u : 0u;
        shaded += 1.0 - exp(-column_mean_at(q, cover_at(q.xz, layer), no_places()) * 0.5 * gCloud.slab.y * kExtinction0 * kLightExtinction / sun.y);
    }
    return shaded / float(kAirSteps);
}

// a span's clouds as the composite takes them: rgb their light through the air in front of them (opacity premultiplied), a 1 - opacity
// source: own, manual 38 "Cloud light"
float4 span_colour(Span sp, float3 cam, float3 ray, float2 uv, float reach, float jitter) {
    // aerial perspective through the opaques' fog: the cloud's light dimmed, the sky's in-scatter before it added; at the depth weighted by
    // each step's light, so a thin rim before a far body takes the body's air
    float at = sp.transmittance < 0.999 ? sp.weighted / (1.0 - sp.transmittance) : sp.first_hit;
    Aerial air = aerial(cam.y, ray.y, at, gCloud.air, gCloud.air_heights.xy, gCloud.fog_layer.xy);
    float3 sky = bindless_sample_level(gPush.sky_view, gPush.sky_sampler, sky_table_uv(ray, gCloud.sky_sun.xyz, gCloud.sky_sun.w), 0.0).rgb;
    float3 own = sp.light / max(1.0 - sp.transmittance, 1e-3) * gCloud.fog_layer.z;
    uint debug = uint(gCloud.air_heights.z);
    if (debug == 1u) { own = float3(1.0, 1.0, 1.0); sky = float3(0.0, 0.0, 0.0); }
    else if (debug == 2u) { own = float3(1.0, 1.0, 1.0) * (sp.first_hit / 1000.0); sky = float3(0.0, 0.0, 0.0); air.transmittance = float3(1.0, 1.0, 1.0); }
    else if (kCountForm && debug == 4u) { own = sp.light * 0.01; sky = float3(0.0, 0.0, 0.0); air.transmittance = float3(1.0, 1.0, 1.0); }
    else if (debug == 3u) { sky = float3(0.0, 0.0, 0.0); air.transmittance = float3(1.0, 1.0, 1.0); }
    // the clouds shade the air before them (`jitter` below 0: not asked for): it keeps the sky's light of a quarter turn beside the sun
    bool shafts = false;
#if !JAGE_BINDLESS_SLOTS
    shafts = gCloud.shafts_volume.x != kNoShafts;
#endif
    // the air under a deck holds the clouds' mean sunlight, the table's over it the whole
    if (debug == 0u && jitter >= 0.0 && !shafts && cam.y < (gCloud.open.z > 0.5 ? gCloud.wind.z : gCloud.slab.x)) {
        float3 before = 1.0 - air.transmittance, behind = max(air.transmittance - aerial_column(cam.y, ray.y, gCloud.air, gCloud.air_heights.xy, gCloud.fog_layer.xy), 0.0);
        air.share = before * (before + behind) / max(before + behind / max(gCloud.erosion.y, 0.01), 1e-6);
    }
    if (debug == 0u && jitter >= 0.0 && !shafts && gCloud.sun_dir.y > 0.02) {
        float3 aside = float3(float2(gCloud.sky_sun.z, -gCloud.sky_sun.x) * (sqrt(max(1.0 - ray.y * ray.y, 0.0)) / max(length(gCloud.sky_sun.xz), 1e-3)), ray.y).xzy;
        float3 still = min(sky, bindless_sample_level(gPush.sky_view, gPush.sky_sampler, sky_table_uv(aside, gCloud.sky_sun.xyz, gCloud.sky_sun.w), 0.0).rgb);
        if (sky.g > 1.1 * still.g) sky = lerp(sky, still, air_shade(cam, ray, sp.first_hit, jitter));
    }
    // the shafts' shade in the air before the cloud; a fog bank before it takes the shade up to its own far end
    float3 kept = float3(1.0, 1.0, 1.0);
#if !JAGE_BINDLESS_SLOTS
    if (debug == 0u && gCloud.shafts_volume.x != kNoShafts) {
        kept = shaft_keep(gCloud.shafts_volume, gCloud.shafts, gCloud.shafts_grid, uv, sp.first_hit, 1.0 - air.transmittance.g);
        sky *= kept;
        if (gCloud.zones.x > 0.5) {
            CloudZones banks;
            float3 h = zone_haze_direction(ray);
            float ahead = dot(h, gCloud.forward.xyz), end = min(zone_ray_extent(banks, cam + float3(gCloud.origin.x, 0.0, gCloud.origin.z), ray), sp.first_hit);
            float2 at = float2(dot(h, gCloud.right.xyz) / dot(gCloud.right.xyz, gCloud.right.xyz), dot(h, gCloud.up.xyz) / dot(gCloud.up.xyz, gCloud.up.xyz)) / max(ahead, 1e-3);
            float lost = 1.0 - aerial_transmittance(cam.y, h.y, end, gCloud.air, gCloud.air_heights.xy, gCloud.fog_layer.xy).g;
            kept = ahead > 1e-3 ? shaft_keep(gCloud.shafts_volume, gCloud.shafts, gCloud.shafts_grid, float2(at.x * 0.5 + 0.5, 0.5 - at.y * 0.5), end, lost) : float3(1.0, 1.0, 1.0);
        }
    }
#endif
    float edge = reach > 0.0 ? 1.0 - smoothstep(kFarDeckStart, 1.0, sp.first_hit / reach) : 1.0;
    float opacity = (1.0 - sp.transmittance) * edge;
    // the weather zones' fog in front of the cloud, as the opaques' fog takes it (common.slang's mix_fog)
    float zone = 0.0;
    if (gCloud.zones.x > 0.5 && debug != 2u && debug != 3u) {
        CloudZones zones;
        zone = zone_fog_depth(zones, gCloud.zones.y, gCloud.air_heights.y, gCloud.fog_layer.xy, cam + float3(gCloud.origin.x, 0.0, gCloud.origin.z), ray, sp.first_hit);
    }
    float3 colour = own * air.transmittance + sky * air.share;
    if (zone != 0.0) {
        float3 haze = debug == 1u ? float3(0.0, 0.0, 0.0) : bindless_sample_level(gPush.sky_view, gPush.sky_sampler, sky_table_uv(zone_haze_direction(ray), gCloud.sky_sun.xyz, gCloud.sky_sun.w), 0.0).rgb;
        haze *= aerial_round_opacity(cam.y, zone_haze_direction(ray).y, gCloud.air, gCloud.air_heights.xy, gCloud.fog_layer.xy);
        colour = through_zones(own, sky, air.transmittance, air.share, zone, haze * kept);
    }
    return float4(colour * opacity, 1.0 - opacity);
}

// The far deck (manual 38): from 30 km, where a closed deck's march fades out, the same map as a lit layer, its optical depth the
// column's mean over its thickness, lit like the march's last samples
Span far_deck(float3 cam, float3 ray, float scene, float3 phases, float jitter) {
    // source: own, manual 38 "The far deck"
    Span o;
    o.light = float3(0.0, 0.0, 0.0);
    o.transmittance = 1.0;
    o.weighted = 0.0;
    o.first_hit = -1.0;
    // where the ray meets the deck's height, no nearer than the march's fade: the deck fills what the faded march leaves
    float start = gCloud.slab.w * kFarDeckStart, deck = gCloud.zones.w - gCloud.wind.z;
    float plane = gCloud.wind.z + deck * (cam.y > gCloud.wind.z + 0.5 * deck ? 0.75 : 0.25);
    float t = to_height(cam.y, ray, plane);
    if (t >= 1e9) return o;   // over the deck's own horizon
    t = max(t, start);
    float3 p = on_ray(cam, ray, t);
    Cover cover = cover_at(p.xz);
    Column c;
    Places places = no_places();
    float from, to, whole, top;
    if (cover.x < 1.0 || t > scene || p.y < gCloud.wind.z || p.y > gCloud.zones.w || !column_of(p, cover, c, places)) return o;
    whole = c.top - c.base;
    top = c.base + whole * dome_height(c);
    // the part of the column the ray still crosses behind the march's fade: from its height there to the side it leaves by, none where
    // it already passed the column's top or base
    from = clamp(on_ray(cam, ray, start).y, c.base, top);
    to = ray.y > 0.0 ? top : c.base;
    if (from == to) return o;
    float3 q = float3(p.x, clamp(p.y, min(from, to), max(from, to)), p.z);
    float density = column_mean(c, (0.5 * (from + to) - c.base) / max(whole, 1.0)) * cover.y * c.fill;
    float tau = density * kExtinction0 * min(abs(to - from) / max(abs(ray.y), 1e-3), kFarDeckPath);
    float alpha = 1.0 - exp(-tau);
    if (alpha <= 0.0) return o;
    float3 sun = lerp(gCloud.sun_irradiance.rgb, gCloud.sun_top.rgb, saturate((q.y - gCloud.slab.x) / gCloud.slab.y));
    places.kept = places.known;
    float optical = light_depth(q, 0u, 0, jitter, -1.0, float2(0.0, 0.0), places);
    float4 shares = sun_shares(density, kPowderShare, c.heap, heap_extent(c) * heap_extinction(c, cover.y), deck_from_above(q, c, cover, ray.y));
    float3 light = sun * dot(sun_ways(optical, phases), shares) + ambient_light(q, c, cover.y, density);
    o.light = light * alpha;
    o.transmittance = 1.0 - alpha;
    o.weighted = t * alpha;
    o.first_hit = t;
    return o;
}

struct CloudRainSky : IRainSky {
    RainField field;
    float4 texel(float2 uv) { return map_texel(uv); }  // source: own, manual 38 "The showers of a broken sky"
    // source: own, manual 38 "The showers of a broken sky"
    float2 over(float2 xz) {
        Cover c = cover_at(xz);
        float4 ground = has_land(gCloud.land) ? ground_texel(land_uv(gCloud.land, xz)) : float4(0.0, 0.0, 0.0, 0.0);
        return rain_over(field, gCloud.land, c.x, c.rise, c.terrain, c.peaks, ground, xz, 0.0);
    }
    // source: own, manual 38 "The showers of a broken sky"
    float kept(float3 p) {
        if (gCloud.zones.x <= 0.5) return 1.0;
        CloudZones zones;
        return zone_outside(zones, p + float3(gCloud.origin.x, 0.0, gCloud.origin.z));
    }
};
// The rain of the low shell's single clouds along a ray (manual 38, "Rain from the clouds"), under the height it comes from
// source: own, manual 38 "The showers of a broken sky"
Span rain_span(float3 cam, Ray r, float jitter) {
    RainField f;
    f.place = gCloud.rain[0]; f.fall = gCloud.rain[1]; f.fold = gCloud.rain[2];
    Span o;
    o.light = float3(0.0, 0.0, 0.0);
    o.transmittance = 1.0;
    o.weighted = 0.0;
    o.first_hit = -1.0;
    float top = gCloud.rain[3].z, into = to_height(cam.y, r.dir, top), from = cam.y < top ? 0.0 : into, far = min(cam.y < top ? into : kVeilReach, min(r.scene, kVeilReach));
    if (r.scene >= 1e30 && cam.y > 0.0) far = min(far, to_height(cam.y, r.dir, 0.0));   // the planet's ground where no other stands
    if (from >= far) return o;
    CloudRainSky sky;
    sky.field = f;
    RainLight light;
    light.towards = gCloud.sun_dir.xyz;
    light.direct = gCloud.sun_irradiance.rgb;
    light.sky = gCloud.ambient_low.rgb;
    RainVeil veil = rain_veil(sky, f, light, gCloud.rain[3].xyw, cam, r.dir, from, far, kBend, kVeilFine, jitter);
    o.light = veil.light;
    o.transmittance = veil.transmittance;
    o.weighted = veil.weighted;
    o.first_hit = veil.first_hit;
    return o;
}

// the clouds along a ray from the camera and the depth they lie at: the near and the far span, the far deck, the alto shell, the cirrus
// source: own, manual 38 "The march"
MarchOut clouds_along(Ray r, float2 uv, float nearest, float jitter, float light_jitter, float4 spans) {
    MarchOut o;
    o.cloud = float4(0.0, 0.0, 0.0, 1.0);
    // the history reprojects a texel without a cloud at the scene, or at the march's end
    o.depth = float2(nearest, min(r.scene, gCloud.slab.w));
    float3 cam = gCloud.camera.xyz;
    Span none;
    none.light = float3(0.0, 0.0, 0.0);
    none.transmittance = 1.0;
    none.weighted = 0.0;
    none.first_hit = -1.0;
    float3 phases = octave_phases(dot(r.dir, gCloud.sun_dir.xyz));
    // the near span (manual 38): the first nearby.x metres in finer steps, the march behind it from there, the near
    // span's transmittance carried into the far span's cut
    Span near_sp = none, sp = none;
    float t0 = r.t0;
    if (gCloud.nearby.x > 0.0) {
        float split = min(r.t1, gCloud.nearby.x);
        if (split > r.t0) near_sp = march_span(cam, r.dir, r.t0, split, jitter, light_jitter, true, 1.0, phases, spans);
        t0 = max(t0, gCloud.nearby.x);
    }
    if (r.t1 > t0 && near_sp.transmittance > 0.0) sp = march_span(cam, r.dir, t0, r.t1, jitter, light_jitter, false, near_sp.transmittance, phases, spans);
    if (kCountForm && uint(gCloud.air_heights.z) == 5u) {
        o.cloud = float4(near_sp.light.x + sp.light.x, 1.0, 0.0, 0.0);   // green where the march wrote
        return o;
    }
    // the far deck behind the march where it fades out, unless the march turned opaque before its fade or the scene is nearer
    Span deck = none;
    bool faded = sp.transmittance > 0.0 || sp.first_hit > gCloud.slab.w * kFarDeckStart;
    if (gCloud.layer_march.z > 0.5 && r.reach <= gCloud.slab.w && near_sp.transmittance > 0.0 && faded && r.scene > gCloud.slab.w * kFarDeckStart) deck = far_deck(cam, r.dir, r.scene, phases, light_jitter);
    float4 near = near_sp.first_hit < 0.0 ? float4(0.0, 0.0, 0.0, 1.0) : span_colour(near_sp, cam, r.dir, uv, r.reach, jitter);
    float4 far = sp.first_hit < 0.0 ? float4(0.0, 0.0, 0.0, 1.0) : span_colour(sp, cam, r.dir, uv, r.reach, jitter);
    float4 back = deck.first_hit < 0.0 ? float4(0.0, 0.0, 0.0, 1.0) : span_colour(deck, cam, r.dir, uv, 0.0, jitter);
    far = float4(far.rgb + far.a * back.rgb, far.a * back.a);
    float4 low = float4(near.rgb + near.a * far.rgb, near.a * far.a);
    Span low_sp = none;
    low_sp.transmittance = near_sp.transmittance * sp.transmittance * deck.transmittance;
    low_sp.weighted = near_sp.weighted + near_sp.transmittance * (sp.weighted + sp.transmittance * deck.weighted);
    low_sp.first_hit = near_sp.first_hit >= 0.0 ? near_sp.first_hit : sp.first_hit >= 0.0 ? sp.first_hit : deck.first_hit;
    // the alto shell and the cirrus volume (manual 38), in the order the ray meets the three
    // a layer behind an opaque low shell is hidden; one the camera stands in or above can lie in front of it
    Span alto = none, cirrus = none;
    if (low_sp.transmittance > 0.0 || cam.y > gCloud.layers.x)
        alto = thin_layer(cam, r.dir, gCloud.layers.x, gCloud.layers.y, gCloud.layers.z, min(int(gCloud.layer_march.x), 64), false, r.scene, phases, jitter);
    if (low_sp.transmittance > 0.0 || cam.y > gCloud.layer_march.w)
        cirrus = thin_layer(cam, r.dir, gCloud.layer_march.w, gCloud.layer_march.w + kCirrusThickness, gCloud.layers.w, min(int(gCloud.layer_march.y), 64), true, r.scene, phases, jitter);
    float4 alto_c = alto.first_hit < 0.0 ? float4(0.0, 0.0, 0.0, 1.0) : span_colour(alto, cam, r.dir, uv, 0.0, -1.0);
    float4 cirrus_c = cirrus.first_hit < 0.0 ? float4(0.0, 0.0, 0.0, 1.0) : span_colour(cirrus, cam, r.dir, uv, 0.0, -1.0);
    // the high layers lie behind the low one unless the camera is above it; cirrus behind alto unless above it
    float4 high = in_front(alto, alto_c, cirrus, cirrus_c);
    Span high_sp = alto.first_hit >= 0.0 && (cirrus.first_hit < 0.0 || alto.first_hit <= cirrus.first_hit) ? alto : cirrus;
    o.cloud = in_front(low_sp, low, high_sp, high);
    // the history reprojects at the cloud's depth weighted by the light each step adds, not at its first sample
    float t_all = low_sp.transmittance * alto.transmittance * cirrus.transmittance;
    Span rain = none;
    if (gCloud.rain[1].w > 0.0) rain = rain_span(cam, r, jitter);
    bool under = cam.y < gCloud.rain[1].z;   // the rain hangs before every cloud
    float clouds_left = t_all;
    if (rain.first_hit >= 0.0) {
        float4 veil = span_colour(rain, cam, r.dir, uv, 0.0, jitter);
        o.cloud = under ? float4(veil.rgb + veil.a * o.cloud.rgb, veil.a * o.cloud.a) : float4(o.cloud.rgb + o.cloud.a * veil.rgb, o.cloud.a * veil.a);
        t_all *= rain.transmittance;
    }
    float opacity = 1.0 - t_all;
    if (opacity > 1e-4) {
        float low_first = low_sp.first_hit >= 0.0 && (high_sp.first_hit < 0.0 || low_sp.first_hit <= high_sp.first_hit) ? 1.0 : 0.0;
        float w_high = alto.weighted + alto.transmittance * cirrus.weighted, t_high = alto.transmittance * cirrus.transmittance;
        float weighted = low_first > 0.5 ? low_sp.weighted + low_sp.transmittance * w_high : w_high + t_high * low_sp.weighted;
        weighted = under ? rain.weighted + rain.transmittance * weighted : weighted + clouds_left * rain.weighted;
        o.depth.y = weighted / opacity;
    }
    return o;
}

// a texel of the march
// source: own, manual 38 "The march"
MarchOut marched(int2 texel) {
    BindlessTexture2D scene = bindless_texture_ref(gPush.depth);
    uint sw, sh;
    scene.GetDimensions(sw, sh);
    int2 pixel = sampled_pixel(texel, int2(int(sw) - 1, int(sh) - 1));
    float nearest = volume_depth(pixel);
    float jitter = frac(interleaved_gradient(float2(pixel)) + gCloud.frame.x);
    // the light march's jitter: per pixel, moving on with each own sample and along the ray, so the history averages its steps out
    float light_jitter = frac(interleaved_gradient(float2(pixel) + 17.0) + gCloud.light_march.w);
    float2 uv = (float2(pixel) + 0.5) * gCloud.sample.zw;
    float4 spans = float4(0.0, kPast, kPast, kPast);
#if !JAGE_BINDLESS_SLOTS
    if (kLandForm && gCloud.spans.x > 0.0) spans = bindless_load(gPush.spans, int3(int2(uv * gCloud.spans.xy), 0));
#endif
    MarchOut o = clouds_along(ray_of(pixel, nearest), uv, nearest, jitter, light_jitter, 1000.0 * spans);
    o.cloud.rgb *= gPush.exposure;
    return o;
}
// source: own, manual 38 "The march"
[shader("fragment")]
MarchOut fsMarch(FullOut i) { return marched(int2(i.position.xy)); }

static const uint kMarchGroup = 8u;   // texels of the march a group of rays spans along each axis

// ---- the field form (manual 38): the clouds of before the types, their march and light unchanged --------------------------
// gCloud as they read it: cloud.zw the drift, slab the slab itself, wind.xy the lean over it, march.x the steps, origin 0
static const float kFieldExtinction = 0.03;   // per metre at density 1
static const int kFieldLightSteps = 5;
// CloudShading Volume: the sky's light inside a cloud, three steps up to the slab's top, at least kFieldSkyFloor of it (the bounce)
static const int kFieldSkySteps = 3;
static const float kFieldSkyFloor = 0.25;
// under broken cover each scattering octave's share of a white sheet's light, fitted to a path tracer over the same density
static const float3 kBrokenOctaves = 0.29 * float3(1.0, 0.4, 0.16);
// source: own, manual 38 "The march"
float field_height(float y) { return (y - gCloud.slab.x) / max(gCloud.slab.y, 1.0); }
// source: own, manual 38 "The clouds' form"
float2 field_cover(float3 p) {
    float2 cover = gCloud.cloud.xy;
    if (gCloud.zones.x > 0.5) {
        CloudZones zones;
        cover = zone_cloud(zones, cover, p.xz);
    }
    return cover;
}
// source: own, manual 38 "The clouds' form"
float field_under(float2 cover, float3 p, float lod, float erosion_lod, float footprint = 1e9) {
    if (gCloud.air_heights.w > 0.5) return cloud_density_volume(p, field_height(p.y), cover.x, cover.y, uint(gCloud.slab.z), gCloud.cloud.zw, lod, erosion_lod, gCloud.wind.xy, footprint);
    return cloud_density(p, field_height(p.y), cover.x, cover.y, uint(gCloud.slab.z), gCloud.cloud.zw, lod, erosion_lod, gCloud.wind.xy);
}
float field_density(float3 p, float lod, float erosion_lod, float footprint = 1e9) { return field_under(field_cover(p), p, lod, erosion_lod, footprint); }  // source: own, manual 38 "The clouds' form"
// CloudShading Volume: the metres a full-resolution pixel spans at distance t, and the erosion's octaves (640 and 300 m) by that footprint

// source: own, manual 38 "The march"
float pixel_footprint(float t) { return t * 2.0 * length(gCloud.up.xyz) * gCloud.sample.w; }
// source: own, manual 38 "Detail"
float erosion_lod_footprint(float t) { return clamp(log2(320.0 / max(pixel_footprint(t), 1e-3)), 0.0, 2.0); }

// the erosion's octaves a point at distance t resolves: both to 6 km, one at 12 km, none from 24 km (their mean)
// source: own, manual 38 "Detail"
float erosion_lod_at(float t) { return clamp(log2(24000.0 / max(t, 1.0)), 0.0, 2.0); }

// the sun's light at a point: Beer's law over a short march with multiple scattering octaves; under broken cover (`broken`, 0 to 1)
// the octaves of a traced cloud's light (manual 38)
float3 field_sun_light(float3 p, float cos_theta, float density_here, float erosion_lod, float broken, float footprint = 1e9) {
    // source: wrenninge2013, schneider2015, own, manual 38 "Broken cover"
    float3 sun = gCloud.sun_dir.xyz;
    float optical = 0.0;
    float step_len = 70.0;
    float3 q = p;
    for (int j = 0; j < kFieldLightSteps; ++j) {
        q += sun * step_len;
        float h = field_height(q.y);
        if (h > 1.0 || h < 0.0) break;
        optical += (j < 2 ? field_density(q, 3.0, min(erosion_lod, 1.0), footprint) : field_density(q, 3.0, min(erosion_lod, 1.0))) * step_len * kFieldExtinction;  // the detail shades the first 200 m
        step_len *= 1.9;
    }
    float3 sum = float3(0.0, 0.0, 0.0);
    float attenuation = 1.0, contribution = 1.0, phase_scale = 1.0;
    for (int a = 0; a < 3; ++a) {
        float c = cos_theta * phase_scale;
        float phase = lerp(1.0, lerp(cloud_phase(c), hg_phase(c, kSilverG), kSilverWeight), phase_scale);
        sum += contribution * phase * exp(-optical * attenuation);
        attenuation *= 0.5;
        contribution *= 0.5;
        phase_scale *= 0.5;
    }
    float powder = 1.0 - exp(-density_here * 7.0);
    if (broken > 0.0) {
        float3 phase = float3(broken_phase(cos_theta), lerp(1.0, broken_phase(cos_theta * 0.5), 0.5), lerp(1.0, broken_phase(cos_theta * 0.25), 0.25));
        float traced = dot(kBrokenOctaves * phase, exp(-optical * float3(1.0, 0.5, 0.25)));
        return gCloud.sun_irradiance.rgb * (lerp(sum.x * 0.62, traced, broken) * lerp(1.0, powder * 1.6, 0.6));
    }
    return gCloud.sun_irradiance.rgb * (sum * 0.62 * lerp(1.0, powder * 1.6, 0.6));
}

// CloudShading Volume: the share of the sky's light that reaches a point through the cloud above it, so bases and cores fall darker
// source: own, manual 38 "The clouds' form"
float field_sky_light(float3 p, float erosion_lod) {
    float top = gCloud.slab.x + gCloud.slab.y;
    float step_len = max(top - p.y, 0.0) / float(kFieldSkySteps);
    float optical = 0.0;
    for (int j = 0; j < kFieldSkySteps; ++j) optical += field_density(p + float3(0.0, (float(j) + 0.5) * step_len, 0.0), 3.0, min(erosion_lod, 1.0)) * step_len * kFieldExtinction;
    return kFieldSkyFloor + (1.0 - kFieldSkyFloor) * exp(-0.8 * optical);
}

// source: own, manual 38 "The clouds' form"
[shader("fragment")]
MarchOut fsMarchField(FullOut i) {
    BindlessTexture2D scene = bindless_texture_ref(gPush.depth);
    uint sw, sh;
    scene.GetDimensions(sw, sh);
    int2 pixel = sampled_pixel(int2(i.position.xy), int2(int(sw) - 1, int(sh) - 1));
    float nearest = volume_depth(pixel);
    Ray r = ray_of(pixel, nearest);
    MarchOut o;
    o.cloud = float4(0.0, 0.0, 0.0, 1.0);
    o.depth = float2(nearest, min(r.scene, gCloud.slab.w));
    if (r.t1 <= r.t0) return o;
    float3 cam = gCloud.camera.xyz;
    int steps = clamp(int(gCloud.march.x), 1, 8192);
    float dt = (r.t1 - r.t0) / float(steps);
    float jitter = frac(interleaved_gradient(float2(pixel)) + gCloud.frame.x);
    float cos_theta = dot(r.dir, gCloud.sun_dir.xyz);
    bool volume = gCloud.air_heights.w > 0.5;
    Span sp;
    sp.light = float3(0.0, 0.0, 0.0);
    sp.transmittance = 1.0;
    sp.weighted = 0.0;
    sp.first_hit = -1.0;
    for (int s = 0; s < steps; ++s) {
        float t = r.t0 + (float(s) + jitter) * dt;
        float3 p = cam + r.dir * t;
        float lod = clamp(6.5 - log2(max(t * 0.0016, 1.0) / 40.0), 3.0, 6.0);
        float erosion_lod = volume ? erosion_lod_footprint(t) : erosion_lod_at(t), footprint = volume ? pixel_footprint(t) : 1e9;
        float2 cover = field_cover(p);
        float d = field_under(cover, p, lod, erosion_lod, footprint);
        if (d <= 0.002) continue;
        float broken = broken_cover(cover.x);
        if (broken > 0.0 && !volume) {
            float shape = d / cover.y;
            d = lerp(shape, broken_edge(shape, p, field_height(p.y), uint(gCloud.slab.z), gCloud.cloud.zw, gCloud.wind.xy, pixel_footprint(t)), broken) * cover.y;
            if (d <= 0.002) continue;
        }
        if (sp.first_hit < 0.0) sp.first_hit = t;
        float step_t = exp(-d * kFieldExtinction * dt);
        float h = saturate(field_height(p.y));
        float3 ambient = lerp(gCloud.ambient_low.rgb, gCloud.ambient_top.rgb, h) * (0.55 + 0.45 * h);
        if (volume) ambient *= field_sky_light(p, erosion_lod);
        float3 scatter = field_sun_light(p, cos_theta, d, erosion_lod, broken, footprint) * gCloud.sun_dir.w + ambient;
        sp.light += sp.transmittance * scatter * (1.0 - step_t);
        sp.transmittance *= step_t;
        if (sp.transmittance < 0.02) { sp.transmittance = 0.0; break; }
    }
    if (sp.first_hit < 0.0) return o;
    o.depth.y = sp.first_hit;
    sp.weighted = sp.first_hit * (1.0 - sp.transmittance);  // the air ends at the cloud's near side
    float4 c = span_colour(sp, cam, r.dir, (float2(pixel) + 0.5) * gCloud.sample.zw, 0.0, -1.0);
    // the far clouds thin out over the march's second half
    float edge = 1.0 - smoothstep(0.5, 1.0, sp.first_hit / gCloud.slab.w);
    o.cloud = float4(c.rgb * edge * gPush.exposure, 1.0 - (1.0 - c.a) * edge);
    return o;
}

// the clouds above the horizon for the environment bake (manual 38): azimuth across, rows up by the square root of the height
// source: own, manual 38 "Cloud shadows"
[shader("fragment")]
float4 fsSkyDeck(FullOut i) : SV_Target0 {
    float2 uv = i.position.xy * gCloud.target.zw;
    float y = uv.y * uv.y, phi = (uv.x - 0.5) * 6.28318530718, side = sqrt(max(1.0 - y * y, 0.0));
    float jitter = interleaved_gradient(i.position.xy);
    return clouds_along(ray_along(float3(side * cos(phi), y, side * sin(phi)), 1e30), uv, 1e30, jitter, frac(jitter + 0.5), 1000.0 * float4(0.0, kPast, kPast, kPast)).cloud;
}

static const int kShadowSteps = 8, kShadowMost = 64;  // the shadow map's steps through the shell
static const float kShadowStride = 200.0;             // m of the light's way between two of them, so it passes no cloud by
// a shadow map texel's place on the plane it lies on
float2 shadow_point(float2 pixel) {
    // source: own, manual 38 "Cloud shadows"
    float2 w = pixel * gCloud.target.zw * 2.0 - 1.0;
    float a = gCloud.shadow_map.z;
    float2 r = abs(w) / gCloud.shadow_map.w + a;
    return gCloud.shadow_map.xy + sign(w) * (r * r - a * a);
}
// a layer's optical depth towards the light over a point of the shell's base (x), the mean height of it there (y) and half its thickness (z)
// source: own, manual 38 "Cloud shadows"
float3 layer_shadow(float2 xz, uint layer, float2 heights, int least) {
    float3 sun = gCloud.sun_dir.xyz;
    float rise = max(sun.y, 0.05), optical = 0.0, high = 0.0, square = 0.0, tall = heights.y - heights.x;
    int steps = clamp(int(tall / (rise * kShadowStride)), least, kShadowMost);
    float step_h = tall / float(steps);
    for (int k = 0; k < steps; ++k) {
        float h = (float(k) + 0.5) * step_h;
        float2 at = xz + sun.xz / rise * (h + (heights.x - gCloud.slab.x));
        float d = density_at(float3(at.x, heights.x + h, at.y), cover_at(at, layer), -1.0, float2(0.0, 0.0), no_places());
        optical += d;
        high += d * h;
        square += d * h * h;
    }
    float mean = optical > 0.0 ? high / optical : 0.5 * tall, spread = optical > 0.0 ? max(square / optical - mean * mean, 0.0) : 0.0;
    return float3(optical * step_h / rise * kExtinction0 * kLightExtinction, heights.x + mean, max(sqrt(3.0 * spread), 0.5 * step_h));
}
// the clouds' shadow map (manual 38): per texel of the shell's base the optical depth towards the light, as the march's light takes it; with land or
// a second layer its mean height and half its thickness beside it (g, a) and the second layer's depth (b)
[shader("fragment")]
// source: own, manual 38 "Cloud shadows"
float4 fsShadowMap(FullOut i) : SV_Target0 {
    float2 xz = shadow_point(i.position.xy);
    if (gCloud.open.w < 0.5) return float4(layer_shadow(xz, 0u, float2(gCloud.slab.x, gCloud.slab.x + gCloud.slab.y), kShadowSteps).x, 0.0, 0.0, 0.0);
    float3 low = float3(0.0, gCloud.slab.x, 1.0);
    float second = 0.0;
    if (gCloud.shells.y > 0.0) low = layer_shadow(xz, 0u, gCloud.shells.xy, clamp(int(float(kShadowSteps) * (gCloud.shells.y - gCloud.shells.x) / max(gCloud.open.y - gCloud.open.x, 1.0) + 0.5), kShadowSteps, 2 * kShadowSteps));
    if (gCloud.shells.w > 0.0) second = layer_shadow(xz, 1u, gCloud.shells.zw, kShadowSteps).x;
    return float4(low.x, low.y, second, low.z);
}

// the depth at which cloud_light_share lets `share` through: that is a quartic in exp(-depth / 4)
// source: own, manual 38 "Cloud shadows"
float depth_of_share(float share) {
    float x = saturate(share);
    for (int k = 0; k < 5; ++k) {
        float x2 = x * x;
        x = clamp(x - (x2 * x2 + 0.5 * x2 + 0.25 * x - 1.75 * share) / (4.0 * x2 * x + x + 0.25), 1e-4, 1.0);
    }
    return -4.0 * log(x);
}
// the layer tier's shadow map (manual 38): per texel of the layer's plane the depth towards the light of the heaps the sky draws there, at the
// drift it is drawn for, seen from the ground `slab.w` m under them; `light.x` is the share of the light a closed deck scatters down
struct ShadowLayerTexels : ILayerTexels {
    CloudLand land;
    float coverage, base;
    float2 world;  // from the window's plan to the world
    // source: own, manual 38 "Clouds and the land"
    float4 map(float2 uv, float2 plan) {
        float4 cell = map_texel(uv);
        if (land.strength <= 0.0 || !has_land(gCloud.land)) return cell;
        float2 xz = plan + world, at = land_uv(gCloud.land, xz);
        return land_heap(gCloud.land, land, cell, ground_texel(at), ground_texel(at + float2(0.5, 0.0)), xz, coverage, base);
    }
    float4 relief(float2 tile, float level) { return bindless_sample_level(gPush.relief, gPush.wrap_sampler, tile, level); }  // source: own, manual 38 "The layer tier"
};
// what a plane of heaps `rise` m over the ground at `ground` lets through of the light, and what a closed deck of it scatters down; `texel` its map's m
// source: own, manual 38 "Cloud shadows"
float layer_light(float2 ground, float3 sun, uint layer, float rise, float texel) {
    LayerRay ray = layer_ray(sun, rise);
    float2 place = ground + ray.ahead * ray.run, cover = gCloud.cloud.xy;
    float3 land = float3(gCloud.land.own.y, gCloud.land.sky.xy);
    float type = gCloud.land.own.x;
    if (gCloud.zones.x > 0.5) {
        CloudZones zones;
        float3 sky = zone_cloud_land(zones, float3(cover, type), place, land);
        cover = sky.xy;
        type = sky.z;
    }
    if (layer != 0u) cover = gCloud.land.second.xy;
    if (cover.x <= 0.0) return 1.0;
    float2 aside = layer != 0u ? kSecondAside : float2(0.0, 0.0);
    ShadowLayerTexels texels;
    texels.land = land_plane(gCloud.land, layer, land, type);
    texels.coverage = cover.x;
    texels.base = layer == 0u ? land.x : gCloud.land.own.w;
    texels.world = gCloud.map.xy - gCloud.cloud.zw - aside;
    LayerOutline o = layer_outline(texels, ray, place - texels.world, gCloud.map.xy, cover.x, 0.0, texel);
    float light = lerp(1.0, cloud_light_share(cover.y * 14.0 * kCloudLightShare), lerp(o.hides, 1.0, o.closed));
    return lerp(light, 1.0, smoothstep(0.6, 0.85, cover.x) * gCloud.light.x);
}
[shader("fragment")]
// source: own, manual 38 "Cloud shadows"
float4 fsLayerShadowMap(FullOut i) : SV_Target0 {
    float3 sun = float3(gCloud.sun_dir.x, max(gCloud.sun_dir.y, 0.05), gCloud.sun_dir.z);
    // from the plane back to the ground along the light, then on as the sky's ray goes
    float rise = max(gCloud.slab.w, 1.0);
    float2 place = shadow_point(i.position.xy), across = abs(shadow_point(i.position.xy + 1.0) - place), ground = place - sun.xz / sun.y * rise;
    float texel = max(across.x, across.y), light = layer_light(ground, sun, 0u, rise, texel);
    if (gCloud.land.second.x > 0.0) light *= layer_light(ground, sun, 1u, rise + gCloud.land.second.w - gCloud.slab.x, texel);
    return float4(depth_of_share(light), 0.0, 0.0, 0.0);
}

// source: own, manual 38 "Accumulation"
bool same_scene(float a, float scene) {
    return (a < 0.0) == (scene < 0.0) && (scene < 0.0 || abs(a - scene) <= 0.1 * scene + 2.0);
}

// The march stored view depth at its sampled pixel, the history stores distance along a ray.
// source: own, manual 38 "Accumulation"
bool march_agrees(int2 texel, float depth, float scene) {
    if (depth >= gCloud.right.w * 0.999) return scene < 0.0;
    if (scene < 0.0) return false;
    int2 pixel = sampled_pixel(texel, int2(1.0 / gCloud.sample.zw + 0.5) - 1);
    float2 ndc = (float2(pixel) + 0.5) * gCloud.sample.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float3 ray = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y);
    return same_scene(min(depth / max(dot(ray, gCloud.forward.xyz), 1e-3), 65000.0), scene);
}

// A gap narrower than the footprint can see sky while every tap sees a branch.
// source: own, manual 38 "Accumulation"
int2 nearby_sky(BindlessTexture2D depths, float2 at, int2 last, bool history) {
    int2 best = int2(-1, -1);
    float nearest = 1e9;
    for (int k = 0; k < 25; ++k) {
        int2 q = clamp(int2(floor(at + 0.5)) + int2(k % 5, k / 5) - 2, int2(0, 0), last);
        float2 delta = float2(q) - at;
        float d = dot(delta, delta);
        if (d >= nearest) continue;
        float a = depths.Load(int3(q, 0)).r;
        if (history ? a < 0.0 : a >= gCloud.right.w * 0.999) { best = q; nearest = d; }
    }
    return best;
}

// a pixel from the march's texels around it: a tent of `reach` texels (the history's fallback one, the composite without a history two),
// weighted by how close each texel's scene depth is to the pixel's
float4 upsampled(int2 pixel, float depth, float reach, float scene) {
    // source: own, manual 38 "Accumulation"
    BindlessTexture2D clouds = bindless_texture_ref(gPush.cloud);
    BindlessTexture2D depths = bindless_texture_ref(gPush.cloud_depth);
    int2 last = int2(gCloud.target.xy) - 1;
    bool half_history = reach == 1.0 && gCloud.wind.w > 1.5;
    // a texel stands at the pixel it sampled this frame
    float2 at = (float2(pixel) - gCloud.sample.xy) * gCloud.frame.y;
    int2 b = int2(floor(at));
    float2 f = at - float2(b);
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (int k = 0; k < 16; ++k) {
        int2 o = int2(k & 3, k >> 2) - int2(1, 1);
        int2 q = clamp(b + o, int2(0, 0), last);
        float wx = max(0.0, 1.0 - abs(float(o.x) - f.x) / reach), wy = max(0.0, 1.0 - abs(float(o.y) - f.y) / reach);
        if (wx * wy <= 0.0) continue;
        float2 dq = depths.Load(int3(q, 0)).rg;
        if (half_history && !march_agrees(q, dq.x, scene)) continue;
        // a texel that saw a farther scene and whose clouds lie behind this pixel's surface lends it nothing (a pole thinner than a texel)
        if (dq.x > depth * 1.1 + 1.0 && dq.y > depth * 1.5 + 1.0) continue;
        float similar = 1.0 / (0.02 + abs(dq.x - depth) / (0.05 * depth + 0.5));
        float w = wx * wy * similar;
        sum += clouds.Load(int3(q, 0)) * w;
        total += w;
    }
    if (half_history && scene < 0.0 && total == 0.0) {
        int2 q = nearby_sky(depths, at, last, false);
        if (q.x >= 0) return clouds.Load(int3(q, 0));
    }
    return total > 0.0 ? sum / total : float4(0.0, 0.0, 0.0, 1.0);
}

float4 ycocg(float4 c) { return float4(dot(c.rgb, float3(0.25, 0.5, 0.25)), dot(c.rgb, float3(0.5, 0.0, -0.5)), dot(c.rgb, float3(-0.25, 0.5, -0.25)), c.a); }  // source: malvar2008
float4 rgb_of(float4 y) { return float4(y.x + y.y - y.z, y.x + y.z, y.x - y.y - y.z, y.a); }  // source: malvar2008

static const float kStillTexels = 1.0 / 512.0;   // a history found this near its own texel is that texel, the rest is rounding
static const float kTentSamples = 0.25;   // what a pixel spread from the rays around it is worth until rays reach its place

struct HistoryOut {
    float4 cloud : SV_Target0;   // the accumulated clouds of the pixel
    float2 aux : SV_Target1;     // the scene's distance along the pixel's ray (-1 for the sky), the samples it averages
};

// When the light turns, a clear texel can bound opacity but cannot tell us how dark the cloud is.
// source: own, manual 38 "Accumulation"
void bound_cloud(float4 texel, inout float4 lo, inout float4 hi, inout float4 sum) {
    float4 c = ycocg(texel);
    lo.a = min(lo.a, c.a);
    hi.a = max(hi.a, c.a);
    if (gCloud.sun_irradiance.w > 0.0) {
        if (c.a >= 1.0) return;
        sum += float4(c.rgb, 1.0 - c.a) * c.a;
        c.rgb /= 1.0 - c.a;
    }
    lo.rgb = min(lo.rgb, c.rgb);
    hi.rgb = max(hi.rgb, c.rgb);
}

// The accumulation per history texel (manual 38): the reprojected history bounded by this frame's march, its samples
// averaged; a texel is a full resolution pixel, or with a history divisor of 2 the 2 x 2 block whose top left pixel it shades
[shader("fragment")]
HistoryOut fsHistory(FullOut i) {
    // source: own, manual 38 "Accumulation"
    int hs = max(int(gCloud.wind.w + 0.5), 1);
    int2 own_texel = int2(i.position.xy);
    int2 pixel = own_texel * hs;
    BindlessTexture2D clouds = bindless_texture_ref(gPush.cloud);
    BindlessTexture2D depths = bindless_texture_ref(gPush.cloud_depth);
    BindlessTexture2D scene_depth = bindless_texture_ref(gPush.depth);
    uint sw, sh;
    scene_depth.GetDimensions(sw, sh);
    int2 last = int2(gCloud.target.xy) - 1;
    int span = int(1.0 / gCloud.frame.y + 0.5);
    int2 texel = min(pixel / span, last);
    bool own = all(sampled_pixel(texel, int2(int(sw) - 1, int(sh) - 1)) / hs == own_texel);
    float depth = volume_depth(pixel);
    float2 uv = (float2(pixel) + 0.5 * float(hs)) * gCloud.sample.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float3 ray = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y);
    float scene = depth >= gCloud.right.w * 0.999 ? -1.0 : min(depth / max(dot(ray, gCloud.forward.xyz), 1e-3), 65000.0);
    float4 now = clouds.Load(int3(texel, 0));
    HistoryOut o;
    o.aux = float2(scene, kTentSamples);
    // the tent only where neither the pixel's own sample nor its history stands: the first frame, a disocclusion, a rejected history
    if (gCloud.history.w < 0.5) { o.cloud = upsampled(pixel, depth, 1.0, scene); return o; }
    float2 march = depths.Load(int3(texel, 0)).rg;
    bool matches = hs == 1 || march_agrees(texel, march.x, scene);
    own = own && matches;
    if (own) o.aux.y = 1.0;
    float reproject_at = matches ? march.y : scene < 0.0 ? gCloud.slab.w : scene;
    float4 clip = mul(gCloud.prev_view_projection, float4(gCloud.camera.xyz + ray * reproject_at + gCloud.history.xyz, 1.0));
    float2 then_uv = clip.w > 1e-4 ? float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5) : float2(-1.0, -1.0);
    if (clip.w <= 1e-4 || any(then_uv < 0.0) || any(then_uv > 1.0)) { o.cloud = own ? now : upsampled(pixel, depth, 1.0, scene); return o; }
    BindlessTexture2D history = bindless_texture_ref(gPush.history);
    BindlessTexture2D history_aux = bindless_texture_ref(gPush.history_aux);
    uint hw, hh;
    history.GetDimensions(hw, hh);
    // a moving view keeps fewer old samples: a pixel's history weighs less the further it travelled since the last frame
    float travel = length((then_uv - uv) * float2(float(sw), float(sh)));
    float kept = gCloud.frame.z * lerp(1.0, 0.25, saturate(travel * 0.125));
    // while the picture moves, the ray nearest the pixel counts by its distance: the sample order alone would leave whole columns without one
    int2 centre = clamp(int2(floor((float2(pixel) - gCloud.sample.xy) * gCloud.frame.y + 0.5)), int2(0, 0), last);
    float2 off = (float2(centre * span) + gCloud.sample.xy + 0.5 - float2(pixel)) / float(hs) - 0.5;
    float moved = saturate(travel * 5.0 - 0.5) * exp(-dot(off, off));
    if (moved > 0.0) {
        float seen = depths.Load(int3(centre, 0)).r;
        if (hs > 1 ? !march_agrees(centre, seen, scene) : abs(seen - depth) > 0.1 * depth + 2.0) moved = 0.0;
    }
#if !JAGE_BINDLESS_SLOTS
    // no cloud in any texel the pixel could take now, none in the history there: it stays empty and counts the samples of its scene on
    if (gPush.seen != 0u && bindless_sample_level(gPush.seen, gPush.sky_sampler, (float2(texel) + 0.5) / (float(kMarchGroup) * ceil(gCloud.target.xy / float(kMarchGroup))), 0.0).r <= 0.0 &&
        all(bindless_gather_alpha(gPush.history, gPush.sky_sampler, then_uv) >= 1.0)) {
        o.cloud = float4(0.0, 0.0, 0.0, 1.0);
        float2 a = history_aux.Load(int3(clamp(int2(then_uv * float2(float(hw), float(hh))), int2(0, 0), int2(int(hw) - 1, int(hh) - 1)), 0)).rg;
        if (same_scene(a.x, scene) && !(own && a.y < 0.5)) o.aux.y = min(a.y, kept) + (own ? 1.0 : moved);
        return o;
    }
#endif
    // the four history texels around the point, each only where its scene is this pixel's (no halo along a silhouette)
    float2 at = then_uv * float2(float(hw), float(hh)) - 0.5;
    if (all(abs(at - float2(own_texel)) < kStillTexels)) at = float2(own_texel);
    int2 b = int2(floor(at));
    float2 f = at - float2(b);
    float4 then = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0, samples = 0.0;
    for (int k = 0; k < 4; ++k) {
        int2 q = clamp(b + int2(k & 1, k >> 1), int2(0, 0), int2(int(hw) - 1, int(hh) - 1));
        float2 a = history_aux.Load(int3(q, 0)).rg;
        bool agrees = same_scene(a.x, scene);
        float w = agrees ? ((k & 1) != 0 ? f.x : 1.0 - f.x) * ((k >> 1) != 0 ? f.y : 1.0 - f.y) : 0.0;
        then += history.Load(int3(q, 0)) * w;
        samples += a.y * w;
        total += w;
    }
    if (total < 1e-3) { o.cloud = own ? now : upsampled(pixel, depth, 1.0, scene); return o; }
    then /= total;
    then.rgb *= gPush.exposure;
    // The box in YCoCg hugs the clouds' colours more tightly than in RGB.
    float4 lo = float4(1e20, 1e20, 1e20, 1.0), hi = float4(-1e20, -1e20, -1e20, 0.0);
    float4 sum = float4(0.0);
    if (hs > 1 && matches) bound_cloud(now, lo, hi, sum);
    for (int k = 0; k < 9; ++k) {
        int2 q = clamp(centre + int2(k % 3, k / 3) - 1, int2(0, 0), last);
        if (hs > 1) {
            if (all(q == texel)) continue;
            if (!march_agrees(q, depths.Load(int3(q, 0)).r, scene)) continue;
        }
        bound_cloud(clouds.Load(int3(q, 0)), lo, hi, sum);
    }
    float4 bounded = then;
    if (lo.a <= hi.a) {
        float4 c = ycocg(then);
        c.a = clamp(c.a, lo.a, hi.a);
        if (gCloud.sun_irradiance.w > 0.0) {
            c.rgb = c.a < 1.0 ? clamp(c.rgb / max(1.0 - then.a, 1e-6), lo.rgb, hi.rgb) * (1.0 - c.a) : float3(0.0);
        } else c.rgb = clamp(c.rgb, lo.rgb, hi.rgb);
        bounded = rgb_of(c);
    }
    if (abs(bounded.a - then.a) > 0.2) o.cloud = own ? now : upsampled(pixel, depth, 1.0, scene);
    else if (own && samples / total < 0.5) o.cloud = now;
    else {
        float n = min(samples / total, kept);
        float w = own ? 1.0 : moved;
        o.cloud = lerp(bounded, own ? now : clouds.Load(int3(centre, 0)), w / max(n + w, 1e-6));
        o.aux.y = n + w;
    }
    // The rays through the rim carry both cloud and sky. Their weight is opacity times transmittance.
    if (gCloud.sun_irradiance.w > 0.0 && sum.a > 0.0) {
        float3 current = rgb_of(sum).rgb * ((1.0 - o.cloud.a) / sum.a);
        o.cloud.rgb = lerp(o.cloud.rgb, current, smoothstep(0.0, 0.2, hi.a - lo.a));
    }
    return o;
}

// source: own, manual 38 "Accumulation"
float layer_entry(float3 ray, float bottom, float top) {
    float y = gCloud.camera.y;
    return y < bottom ? to_height(y, ray, bottom) : y > top ? to_height(y, ray, top) : 0.0;
}

// source: own, manual 38 "Accumulation"
bool before_clouds(float3 ray, float scene) {
    float start = layer_entry(ray, gCloud.slab.x, gCloud.slab.x + gCloud.slab.y);
    if (gCloud.layers.z > 0.0) start = min(start, layer_entry(ray, gCloud.layers.x, gCloud.layers.y));
    if (gCloud.layers.w > 0.0) start = min(start, layer_entry(ray, gCloud.layer_march.w, gCloud.layer_march.w + kCirrusThickness));
    if (gCloud.rain[1].w > 0.0) {
        float top = gCloud.rain[3].z;
        start = min(start, gCloud.camera.y < top ? 0.0 : to_height(gCloud.camera.y, ray, top));
    }
    return scene < start;
}

// a pixel from the history, each texel only where its scene is the pixel's: of a texel per 2 x 2 pixels the four around it, of a texel
// per pixel its own and the next ones right and below, whose jitters cover the march's step evenly (manual 38)
float4 history_filtered(int2 pixel, float depth) {
    // source: own, manual 38 "Accumulation"
    BindlessTexture2D history = bindless_texture_ref(gPush.cloud);
    BindlessTexture2D history_aux = bindless_texture_ref(gPush.history_aux);
    uint hw, hh;
    history.GetDimensions(hw, hh);
    float2 uv = (float2(pixel) + 0.5) * gCloud.sample.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float3 ray = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y);
    float scene = depth >= gCloud.right.w * 0.999 ? -1.0 : min(depth / max(dot(ray, gCloud.forward.xyz), 1e-3), 65000.0);
    float hs = max(gCloud.wind.w, 1.0);
    float2 at = hs > 1.5 ? (float2(pixel) + 0.5) / hs - 0.5 : float2(pixel) + 0.5;
    int2 b = int2(floor(at));
    float2 f = at - float2(b);
    int2 top = int2(int(hw) - 1, int(hh) - 1);
    int2 nearest = min(int2(float2(pixel) / hs), top);
    float least = 1e9;
    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float total = 0.0;
    for (int k = 0; k < 4; ++k) {
        int2 q = clamp(b + int2(k & 1, k >> 1), int2(0, 0), top);
        float a = history_aux.Load(int3(q, 0)).r;
        bool agrees = same_scene(a, scene);
        if (hs > 1.5) {
            float gap = abs((a < 0.0 ? 65000.0 : a) - (scene < 0.0 ? 65000.0 : scene));
            if (gap < least) { least = gap; nearest = q; }
        }
        float w = agrees ? ((k & 1) != 0 ? f.x : 1.0 - f.x) * ((k >> 1) != 0 ? f.y : 1.0 - f.y) : 0.0;
        sum += history.Load(int3(q, 0)) * w;
        total += w;
    }
    if (total < 1e-3) {
        if (hs > 1.5) {
            if (scene >= 0.0 && before_clouds(ray, scene)) return float4(0.0, 0.0, 0.0, 1.0);
            if (scene < 0.0) {
                int2 sky = nearby_sky(history_aux, at, top, true);
                if (sky.x >= 0) nearest = sky;
            }
        }
        return history.Load(int3(nearest, 0));
    }
    return sum / total;
}

// the clouds at a full-resolution pixel in the frame's exposed scene-linear, alpha the light through them
// source: own, manual 38 "Accumulation"
float4 composited(int2 pixel) {
#if !JAGE_BINDLESS_SLOTS
    // of a history texel per pixel the four below are all empty: so is the pixel
    if (gCloud.frame.w > 0.5 && gCloud.wind.w < 1.5 && uint(gCloud.air_heights.z) == 0u && all(bindless_gather_alpha(gPush.cloud, gPush.sampler, (float2(pixel) + 1.0) * gCloud.sample.zw) >= 1.0)) return float4(0.0, 0.0, 0.0, 1.0);
#endif
    float depth = volume_depth(pixel);
    float4 c = gCloud.frame.w > 0.5 ? history_filtered(pixel, depth) : upsampled(pixel, depth, 2.0, 0.0);
    float3 colour = c.rgb * gPush.exposure;
    if (uint(gCloud.air_heights.z) == 5u) return float4(colour, 0.0);   // CloudDebug Lost: the count alone, nothing of the scene
#if !JAGE_PROFILE_LOW
    // the lamps' light in the fog stands in front of the clouds
    if (gCloud.shafts_volume.w != 0u) colour += fog_lights_at(gCloud.shafts_volume.z, gCloud.shafts_volume.y, gCloud.shafts_volume.w, (float2(pixel) + 0.5) * gCloud.sample.zw, 1e30) * (1.0 - c.a);
#endif
    float share = gCloud.fog_layer.w;
    return float4(colour * share, 1.0 - (1.0 - c.a) * share);
}
// the composite: with a history its pixel's accumulated clouds, without one the tent of the march's texels around it; with the water's
// surface it leaves the pixels over the water to fsCompositeOverWater, which draws after the water
[shader("fragment")]
float4 fsComposite(FullOut i) : SV_Target0 {
    // source: own, manual 38 "Accumulation"
    int2 pixel = int2(i.position.xy);
    if (gPush.water_side != 0u && over_water(pixel)) { discard; return float4(0.0, 0.0, 0.0, 1.0); }
    return composited(pixel);
}

// how far the clouds of a pixel lie along its ray
// source: own, manual 38 "Accumulation"
float cloud_distance(int2 pixel) {
    BindlessTexture2D depths = bindless_texture_ref(gPush.cloud_depth);
    return depths.Load(int3(min(int2(float2(pixel) * gCloud.frame.y), int2(gCloud.target.xy) - 1), 0)).g;
}
// the same before the sky, for the motion: beside a cloud the march's ray may pass it, then the nearest cloud of the texels around counts; a
// texel with a thing before the sky holds that thing's distance
float cloud_moves_at(int2 pixel) {
    // source: own, manual 38 "Accumulation"
    BindlessTexture2D depths = bindless_texture_ref(gPush.cloud_depth);
    int2 last = int2(gCloud.target.xy) - 1, texel = min(int2(float2(pixel) * gCloud.frame.y), last);
    float2 own = depths.Load(int3(texel, 0)).rg;
    if (own.r >= gCloud.right.w * 0.999 && own.g < gCloud.slab.w * 0.999) return own.g;
    float nearest = gCloud.slab.w;
    for (int k = 0; k < 9; ++k) {
        float2 d = depths.Load(int3(clamp(texel + int2(k % 3, k / 3) - 1, int2(0, 0), last), 0)).rg;
        if (d.r >= gCloud.right.w * 0.999) nearest = min(nearest, d.g);
    }
    return nearest;
}
// where the clouds of a pixel stood in the last frame, as the motion target holds it (manual 15); alpha how much of it is theirs: before the
// sky, which stands, nearly all of it from a thin rim on, or the history of what one sees moving lags behind; before land their opacity
float4 cloud_motion(int2 pixel, float transmittance) {
    // source: own, manual 38 "Accumulation"
    if (transmittance >= 1.0) return float4(0.0, 0.0, 0.0, 0.0);
    bool sky = volume_depth(pixel) >= gCloud.right.w * 0.999;
    float2 uv = (float2(pixel) + 0.5) * gCloud.sample.zw;
    float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float3 ray = normalize(gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y);
    float4 then = mul(gCloud.prev_view_projection, float4(gCloud.camera.xyz + ray * (sky ? cloud_moves_at(pixel) : cloud_distance(pixel)) + gCloud.history.xyz, 1.0));
    if (then.w <= 1e-4) return float4(0.0, 0.0, 0.0, 0.0);
    return float4((ndc - then.xy / then.w) * float2(0.5, -0.5), 0.0, saturate((sky ? 8.0 : 1.0) * (1.0 - transmittance)));
}
struct CompositeMotionOut { float4 color : SV_Target0; float4 motion : SV_Target1; };
// a frame of the temporal method: the clouds' own motion blended over that of what they cover, by their opacity
// source: own, manual 38 "Accumulation"
[shader("fragment")]
CompositeMotionOut fsCompositeMotion(FullOut i) {
    int2 pixel = int2(i.position.xy);
    CompositeMotionOut o;
    o.color = float4(0.0, 0.0, 0.0, 1.0);
    o.motion = float4(0.0, 0.0, 0.0, 0.0);
    if (gPush.water_side != 0u && over_water(pixel)) { discard; return o; }
    o.color = composited(pixel);
    o.motion = cloud_motion(pixel, o.color.a);
    return o;
}

struct OverWaterOut { float4 color : SV_Target0; float depth : SV_Depth; };
// the pixels over the water at the depth the ray enters the clouds, so the depth test keeps what lies in front of them
// source: own, manual 38 "Accumulation"
[shader("fragment")]
OverWaterOut fsCompositeOverWater(FullOut i) {
    int2 pixel = int2(i.position.xy);
    OverWaterOut o;
    o.color = float4(0.0, 0.0, 0.0, 1.0);
    o.depth = 1.0;
    if (!over_water(pixel)) { discard; return o; }
    float2 ndc = (float2(pixel) + 0.5) * gCloud.sample.zw * float2(2.0, -2.0) + float2(-1.0, 1.0);
    float3 ray = gCloud.forward.xyz + gCloud.right.xyz * ndc.x + gCloud.up.xyz * ndc.y;
    float entry = (gCloud.slab.x + gCloud.slab.y - gCloud.camera.y) / min(ray.y, -1e-6);
    // the shell stands higher than its clouds: the depth is the clouds' own, never before the shell's entry and never behind the water
    float own = cloud_distance(pixel) / length(ray);
    float d = min(max(max(entry, own), gCloud.camera.w), bindless_load(gPush.water, int3(pixel, 0)).r);
    // at the water's edge the samples of the water before the clouds stay the water's
    if (!water_at(pixel)) d = clamp(own, gCloud.camera.w, 0.99 * volume_depth(pixel));
    float4 clip = mul(gCloud.projection, float4(ndc.x * length(gCloud.right.xyz) * d, ndc.y * length(gCloud.up.xyz) * d, -d, 1.0));
    o.color = composited(pixel);
    o.depth = camera_clip_depth(clip);
    return o;
}
