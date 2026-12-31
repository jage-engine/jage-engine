// VFX compute (manual chapter 31): the GPU path's simulation and the expansion of particle records into GpuVertex.

import shader_clock;
import records;
import vfx_sim;

static const uint kLifetime = 1, kSpeed = 2, kSize = 3, kRotation = 6, kFlip = 9, kColor = 10, kShape = 11, kShape2 = 12, kShape3 = 13, kShape4 = 14, kShape5 = 15,
    kVelocity = 16, kSpeedModifier = 19, kLimit = 20, kDrag = 21, kForce = 22, kGravity = 23, kColorLife = 24, kColorSpeed = 25, kSizeLife = 26, kSizeSpeed = 27,
    kRotationLife = 28, kRotationSpeed = 29, kNoise = 30, kNoiseX = 31, kSheetStart = 35, kSheetFrame = 36, kFlipU = 37, kFlipV = 38, kCollision = 41;

// ---- simulation (one thread per particle slot) ----
struct SimParams {
    float4 emitter[4];       // columns of the emitter's world matrix
    float4 previous;         // xyz: the emitter's last position
    float4 shape_m[4];       // columns of the shape matrix
    float4 shape_rot;        // the shape rotation (quaternion)
    float4 gravity_dt;       // xyz gravity in simulation space, w: seconds
    float4 lifetime_speed;   // lifetime min, max; speed min, max
    float4 size_rotation;    // size min, max; rotation min, max
    float4 color_min, color_max;
    float4 shape0;           // kind, radius, thickness, angle (radians)
    float4 shape1;           // length, arc (radians), arc mode, arc spread
    float4 shape2;           // arc speed, donut radius, randomize direction, spherize direction
    float4 shape3;           // randomize position, shape enabled, flip rotation, size scale
    float4 box;              // box thickness
    uint4 counts;            // capacity, first serial, spawn, seed
    uint4 flags;             // modules (kM*), world space, plane count, depth texels per row
    float4 clock;            // the emitter's seconds since play as shader_clock.slang splits them
    float4 limit;            // dampen, drag by size, drag by velocity, unused
    float4 noise;            // frequency, octaves, octave multiplier, octave scale
    float4 noise2;           // damping, unused, unused, unused
    float4 collision;        // radius scale, min kill speed, max kill speed, depth thickness
    float4 collision2;       // dampen, bounce, lifetime loss, unused
    float4 planes[4];        // normal, -dot(normal, point)
    float4 depth_vp[4];      // the last frame's view-projection columns
    float4 depth_view[4];    // and view columns
    float4 depth_info;       // width, height, tan half fov, aspect
    float4 depth_info2;      // orthographic half height, orthographic flag, unused, unused
    float4 speed_ranges;     // colour by speed range, size by speed range
    float4 speed_ranges2;    // rotation by speed range, unused
    float4 sheet;            // tiles x, tiles y, cycle count, time mode
    float4 sheet2;           // fps, speed range x, y, single row
    float4 sheet3;           // row, row random, start min, start max
    float4 shift[3];         // rows of a floating origin's move (xyz turn, w offset), applied once under kMShift
    uint4 births;            // table offset, first slot, span (high bit: indexed), starts to advance by dt
};
static const uint kMVelocity = 1u, kMLimit = 2u, kMForce = 4u, kMColor = 8u, kMColorSpeed = 16u, kMSize = 32u, kMSizeSpeed = 64u, kMRotation = 128u,
    kMRotationSpeed = 256u, kMNoise = 512u, kMCollision = 1024u, kMDepth = 2048u, kMSheet = 4096u, kMVelocityWorld = 8192u, kMForceWorld = 16384u, kMShift = 32768u;
// curve slots of gTables (32 samples, min and max): the order of vfx/render.cpp's GpuCurve
static const uint cGravity = 0, cVelX = 1, cVelY = 2, cVelZ = 3, cSpeedMod = 4, cLimit = 5, cDrag = 6, cForceX = 7, cForceY = 8, cForceZ = 9, cSize = 10,
    cSizeSpeed = 11, cRotation = 12, cRotationSpeed = 13, cNoiseStrength = 14, cNoisePosition = 15, cNoiseRotation = 16, cNoiseSize = 17, cSheetFrame = 18, cNoiseScroll = 19;

ConstantBuffer<SimParams> gSim;

// source: own, manual 31 "Simulation"
float speed_t(float2 range, float speed) { float span = range.y - range.x; return span != 0.0 ? saturate((speed - range.x) / span) : 0.0; }
// source: own, manual 31 "Simulation"
float3 emitter_point(float3 p) { return matrix_point(gSim.emitter, p); }
// source: own, manual 31 "Simulation"
float3 emitter_vector(float3 v) { return matrix_vector(gSim.emitter, v); }

// simulate.cpp's shape_point
// source: own, manual 31 "Simulation"
void shape_point(uint seed, float arc_phase, out float3 pos, out float3 dir) {
    float u1 = random01(seed, kShape), u2 = random01(seed, kShape2), u3 = random01(seed, kShape3);
    uint kind = uint(gSim.shape0.x);
    float radius = gSim.shape0.y, thick = saturate(gSim.shape0.z), angle = gSim.shape0.w;
    float phi = gSim.shape1.y * arc_phase;
    if (gSim.shape1.w > 0.0) { float st = gSim.shape1.w * gSim.shape1.y; phi = floor(phi / st + 0.5) * st; }
    pos = float3(0, 0, 0);
    dir = float3(0, 0, -1);
    if (kind == 0u || kind == 2u) {
        dir = random_unit(seed, kShape, kShape2);
        if (kind == 2u && dir.z > 0.0) dir.z = -dir.z;
        float inner = (1.0 - thick) * (1.0 - thick) * (1.0 - thick);
        pos = dir * radius * pow(inner + (1.0 - inner) * u3, 1.0 / 3.0);
    } else if (kind == 4u || kind == 8u) {
        float inner = (1.0 - thick) * (1.0 - thick);
        float f = sqrt(inner + (1.0 - inner) * u3);
        float a = angle * f;
        dir = float3(cos(phi) * sin(a), sin(phi) * sin(a), -cos(a));
        pos = float3(cos(phi) * radius * f, sin(phi) * radius * f, 0.0);
        if (kind == 8u) pos += dir * gSim.shape1.x * u2;
    } else if (kind == 5u || kind == 15u || kind == 16u) {
        float3 p = float3(u1 - 0.5, u2 - 0.5, u3 - 0.5);
        if (kind != 5u) {
            uint axis = uint(random01(seed, kShape4) * 3.0) % 3u;
            float side = random01(seed, kShape5) < 0.5 ? -0.5 : 0.5;
            float3 t = gSim.box.xyz;
            if (axis == 0u) { p.x = side - side * t.x * random01(seed, kShape3 + 100u); if (kind == 16u) p.y = random01(seed, kShape5 + 100u) < 0.5 ? -0.5 : 0.5; }
            else if (axis == 1u) { p.y = side - side * t.y * random01(seed, kShape3 + 100u); if (kind == 16u) p.z = random01(seed, kShape5 + 100u) < 0.5 ? -0.5 : 0.5; }
            else { p.z = side - side * t.z * random01(seed, kShape3 + 100u); if (kind == 16u) p.x = random01(seed, kShape5 + 100u) < 0.5 ? -0.5 : 0.5; }
        }
        pos = p;
    } else if (kind == 10u) {
        float inner = (1.0 - thick) * (1.0 - thick);
        dir = float3(cos(phi), sin(phi), 0.0);
        pos = dir * radius * sqrt(inner + (1.0 - inner) * u3);
    } else if (kind == 12u) {
        pos = float3((u1 * 2.0 - 1.0) * radius, 0.0, 0.0);
        dir = float3(0, 1, 0);
    } else if (kind == 17u) {
        float tube = u2 * 2.0 * kPi, inner = (1.0 - thick) * (1.0 - thick);
        float r = gSim.shape2.y * sqrt(inner + (1.0 - inner) * u3);
        dir = float3(cos(phi) * cos(tube), sin(phi) * cos(tube), sin(tube));
        pos = float3(cos(phi) * radius, sin(phi) * radius, 0.0) + dir * r;
    } else if (kind == 18u) {
        pos = float3(u1 - 0.5, u2 - 0.5, 0.0);
    }
}

// the last frame's depth at a world point: true and the surface normal when the particle went behind it
// source: own, manual 31 "Simulation"
bool module_depth_hit(float3 p, float radius, out float3 normal) {
    DepthCamera c;
    c.vp = gSim.depth_vp; c.view = gSim.depth_view; c.info = gSim.depth_info; c.info2 = gSim.depth_info2;
    return depth_hit(c, gSim.flags.w, gSim.collision.w, p, radius, normal);
}

float4 start_word(uint o) { return float4(gTables[o], gTables[o + 1u], gTables[o + 2u], gTables[o + 3u]); }  // source: own, manual 31 "Code births and changes of path"

// source: own, manual 31 "Simulation"
void simulate_slot(uint3 id, bool live_words) {
    uint capacity = gSim.counts.x, first = gSim.counts.y, spawn = gSim.counts.z, seed = gSim.counts.w;
    uint i = id.x;
    if (i >= capacity) return;
    uint modules = gSim.flags.x;
    bool world = gSim.flags.y != 0u;
    float dt = gSim.gravity_dt.w;
    float4 s0 = gState[i * 4u], s1 = gState[i * 4u + 1u], s2 = gState[i * 4u + 2u], s3 = gState[i * 4u + 3u];
    uint k = (i + capacity - first % capacity) % capacity;
    bool placed = false;
    bool advance_start = true;
    if (gSim.births.z != 0u) {
        uint span = gSim.births.z & 0x7fffffffu;
        uint slot = i - gSim.births.y;
        k = spawn;
        if (slot < span) {
            bool indexed = span != gSim.births.z;
            uint at = gSim.births.x;
            uint j = slot;
            if (indexed) {
                j = uint(gTables[at + slot]) - 1u;
                at += span;
            }
            if (j != 0xffffffffu) {
                advance_start = j < gSim.births.w;
                if (advance_start || spawn == 0u) {
                    at += j * 16u;
                    s0 = start_word(at); s1 = start_word(at + 4u);
                    s2 = start_word(at + 8u); s3 = start_word(at + 12u);
                    placed = true;
                } else k = j - gSim.births.w;
            }
        }
    }
    if (k < spawn) {
        // born this frame: the start values and the shape, along the emitter's path
        uint serial = first + k;
        uint ps = hash2(seed, serial);
        float frac = (float(k) + 0.5) / float(spawn);
        float lifetime = max(0.0001, lerp(gSim.lifetime_speed.x, gSim.lifetime_speed.y, random01(ps, kLifetime)));
        float speed = lerp(gSim.lifetime_speed.z, gSim.lifetime_speed.w, random01(ps, kSpeed));
        float size = lerp(gSim.size_rotation.x, gSim.size_rotation.y, random01(ps, kSize));
        float rot = lerp(gSim.size_rotation.z, gSim.size_rotation.w, random01(ps, kRotation));
        if (random01(ps, kFlip) < gSim.shape3.z) rot = -rot;
        float4 color = lerp(gSim.color_min, gSim.color_max, random01(ps, kColor));
        float3 pos = float3(0, 0, 0), dir = float3(0, 0, -1);
        if (gSim.shape3.y > 0.5) {
            uint mode = uint(gSim.shape1.z);
            float phase = random01(ps, kShape4 + 7u);
            if (mode == 1u) phase = clock_phase(gSim.clock, gSim.shape2.x);
            else if (mode == 2u) { float f = 2.0 * clock_phase(gSim.clock, gSim.shape2.x * 0.5); phase = f <= 1.0 ? f : 2.0 - f; }
            else if (mode == 3u) phase = float(k) / float(max(spawn, 1u));
            shape_point(ps, phase, pos, dir);
            if (gSim.shape2.w > 0.0) dir = nz(lerp(dir, nz(pos), gSim.shape2.w));
            if (gSim.shape2.z > 0.0) dir = nz(lerp(dir, random_unit(ps, kShape4 + 11u, kShape4 + 12u), gSim.shape2.z));
            if (gSim.shape3.x > 0.0) pos += random_unit(ps, kShape4 + 13u, kShape4 + 14u) * gSim.shape3.x * random01(ps, kShape4 + 15u);
            pos = gSim.shape_m[0].xyz * pos.x + gSim.shape_m[1].xyz * pos.y + gSim.shape_m[2].xyz * pos.z + gSim.shape_m[3].xyz;
            dir = nz(qrotate(gSim.shape_rot, dir));
        }
        float3 velocity = dir * speed;
        if (world) {
            float3 now = gSim.emitter[3].xyz;
            pos = emitter_point(pos) + (lerp(gSim.previous.xyz, now, frac) - now);
            velocity = nz(emitter_vector(dir)) * speed;
        }
        float age = dt * (1.0 - frac);
        s0 = float4(pos + velocity * age, lifetime - age);
        s1 = float4(velocity, lifetime);
        s2 = float4(rot, 0.0, size, asfloat(ps));
        s3 = float4(asfloat(pack_color(color)), 0, 0, 0);
    } else if (advance_start && s0.w > 0.0 && s1.w > 0.0) {
        if (!placed && (modules & kMShift) != 0u) {
            s0.xyz = shift_point(gSim.shift, s0.xyz);
            s1.xyz = shift_vector(gSim.shift, s1.xyz);
        }
        uint ps = asuint(s2.w);
        float remaining = s0.w - dt;
        if (remaining <= 0.0) {
            s0.w = 0.0;
        } else {
            float t = saturate(1.0 - remaining / s1.w);
            float3 v = s1.xyz;
            v += gSim.gravity_dt.xyz * curve(cGravity, t, random01(ps, kGravity)) * dt;
            if ((modules & kMForce) != 0u) {
                float3 f = float3(curve(cForceX, t, random01(ps, kForce)), curve(cForceY, t, random01(ps, kForce + 1000u)), curve(cForceZ, t, random01(ps, kForce + 2000u)));
                if (((modules & kMForceWorld) != 0u) != world) f = world ? emitter_vector(f) : f;
                v += f * dt;
            }
            if ((modules & kMLimit) != 0u) {
                float lim = abs(curve(cLimit, t, random01(ps, kLimit)));
                float sp = length(v);
                float factor = pow(1.0 - saturate(gSim.limit.x), dt * 30.0);
                if (sp > lim && sp > 0.0) v *= (lim + (sp - lim) * factor) / sp;
                float drag = curve(cDrag, t, random01(ps, kDrag));
                if (drag > 0.0) {
                    float kk = drag;
                    if (gSim.limit.y > 0.5) { float sz = s2.z * gSim.shape3.w * 0.5; kk *= sz * sz; }
                    if (gSim.limit.z > 0.5) kk *= length(v);
                    v *= max(0.0, 1.0 - kk * dt);
                }
            }
            float3 animated = float3(0, 0, 0);
            float speed_mod = 1.0;
            if ((modules & kMVelocity) != 0u) {
                animated = float3(curve(cVelX, t, random01(ps, kVelocity)), curve(cVelY, t, random01(ps, kVelocity + 1000u)), curve(cVelZ, t, random01(ps, kVelocity + 2000u)));
                if (((modules & kMVelocityWorld) != 0u) != world) animated = world ? emitter_vector(animated) : animated;
                speed_mod = curve(cSpeedMod, t, random01(ps, kSpeedModifier));
            }
            float3 noise_v = float3(0, 0, 0);
            float noise_rot = 0.0;
            if ((modules & kMNoise) != 0u) {
                ClockCycles scroll = clock_cycles(gSim.clock, curve(cNoiseScroll, t, random01(ps, kNoise)));
                float3 q = s0.xyz * gSim.noise.x;
                float3 sum = float3(0, 0, 0);
                float amp = 1.0, freq = 1.0;
                uint octaves = clamp(uint(gSim.noise.y), 1u, 4u);
                for (uint o = 0u; o < octaves; ++o) {
                    sum += float3(noise3(float3(q.x * freq, q.y * freq, q.z * freq), scroll.whole, scroll.fraction, seed ^ 1u),
                                  noise3(float3(q.x * freq + 31.4, q.y * freq, q.z * freq), scroll.whole, scroll.fraction, seed ^ 2u),
                                  noise3(float3(q.x * freq, q.y * freq + 17.3, q.z * freq), scroll.whole, scroll.fraction, seed ^ 3u)) * amp;
                    amp *= gSim.noise.z;
                    freq *= gSim.noise.w;
                }
                float strength = curve(cNoiseStrength, t, random01(ps, kNoiseX));
                if (gSim.noise2.x > 0.5 && gSim.noise.x > 0.0) strength /= gSim.noise.x;
                noise_v = sum * strength * curve(cNoisePosition, t, 0.5);
                noise_rot = sum.x * strength * curve(cNoiseRotation, t, 0.5);
            }
            float3 total = (v + animated + noise_v) * speed_mod;
            float3 next = s0.xyz + total * dt;
            if ((modules & kMCollision) != 0u) {
                float radius = s2.z * gSim.shape3.w * 0.5 * gSim.collision.x;
                float3 a = world ? s0.xyz : emitter_point(s0.xyz), b = world ? next : emitter_point(next);
                bool hit = false;
                float3 hp = b, hn = float3(0, 1, 0);
                float best = 2.0;
                for (uint pl = 0u; pl < gSim.flags.z; ++pl) {
                    float4 plane = gSim.planes[pl];
                    float da = dot(a, plane.xyz) + plane.w - radius, db = dot(b, plane.xyz) + plane.w - radius;
                    if (da >= 0.0 && db < 0.0) { float u = da / (da - db); if (u < best) { best = u; hit = true; hp = lerp(a, b, u); hn = plane.xyz; } }
                }
                float3 dn;
                if (!hit && (modules & kMDepth) != 0u && module_depth_hit(b, radius, dn)) { hit = true; hp = a; hn = dn; }
                if (hit) {
                    float3 vw = world ? v : emitter_vector(v);
                    float vn = dot(vw, hn);
                    float3 tangent = vw - hn * vn;
                    float3 out_v = tangent * (1.0 - saturate(gSim.collision2.x)) - hn * vn * gSim.collision2.y;
                    v = out_v;
                    next = hp + hn * 0.001;
                    remaining -= s1.w * gSim.collision2.z;
                    float sp = length(out_v);
                    if (sp < gSim.collision.y || sp > gSim.collision.z) remaining = 0.0;
                    total = v;
                }
            }
            float spin = s2.y;
            if ((modules & kMRotation) != 0u) spin += curve(cRotation, t, random01(ps, kRotationLife));
            if ((modules & kMRotationSpeed) != 0u) spin += curve(cRotationSpeed, speed_t(gSim.speed_ranges2.xy, length(total)), random01(ps, kRotationSpeed));
            spin += noise_rot;
            if (random01(ps, kFlip) < gSim.shape3.z) spin = -spin;
            s0 = float4(next, remaining);
            s1 = float4(v, s1.w);
            s2.x += spin * dt;
            s3 = float4(s3.x, (animated + noise_v) * speed_mod);
        }
    }
    gState[i * 4u] = s0; gState[i * 4u + 1u] = s1; gState[i * 4u + 2u] = s2; gState[i * 4u + 3u] = s3;
    // the record: simulate.cpp's look()
    bool alive = s0.w > 0.0 && s1.w > 0.0;
    float t = alive ? saturate(1.0 - s0.w / s1.w) : 1.0;
    uint ps = asuint(s2.w);
    float3 wpos = world ? s0.xyz : emitter_point(s0.xyz);
    float3 vel = s1.xyz + s3.yzw;
    float speed = length(vel);
    float size = s2.z * gSim.shape3.w;
    if ((modules & kMSize) != 0u) size *= curve(cSize, t, random01(ps, kSizeLife));
    if ((modules & kMSizeSpeed) != 0u) size *= curve(cSizeSpeed, speed_t(gSim.speed_ranges.zw, speed), random01(ps, kSizeSpeed));
    if ((modules & kMNoise) != 0u) size *= max(0.0, 1.0 + noise3(s0.xyz * gSim.noise.x, seed ^ 5u) * curve(cNoiseSize, t, 0.5));
    float4 color = unpack_color(asuint(s3.x));
    if ((modules & kMColor) != 0u) color *= gradient(0u, t, random01(ps, kColorLife));
    if ((modules & kMColorSpeed) != 0u) color *= gradient(1u, speed_t(gSim.speed_ranges.xy, speed), random01(ps, kColorSpeed));
    float frame = 0.0;
    uint flags = alive ? 4u : 0u;
    if ((modules & kMSheet) != 0u) {
        float tx = max(1.0, gSim.sheet.x), ty = max(1.0, gSim.sheet.y);
        float frames = gSim.sheet2.w > 0.5 ? tx : tx * ty;
        uint mode = uint(gSim.sheet.w);
        float x = mode == 0u ? t * gSim.sheet.z : mode == 1u ? speed_t(gSim.sheet2.yz, speed) : (s1.w - s0.w) * gSim.sheet2.x / frames;
        if (mode != 1u) x -= floor(x);
        float f = curve(cSheetFrame, x, random01(ps, kSheetFrame));
        float start = lerp(gSim.sheet3.z, gSim.sheet3.w, random01(ps, kSheetStart));
        frame = clamp(f * frames + start, 0.0, frames - 0.0001);
        if (gSim.sheet2.w > 0.5) { float row = gSim.sheet3.y > 0.5 ? floor(random01(ps, 34u) * ty) : gSim.sheet3.x; frame += min(row, ty - 1.0) * tx; }
        if (random01(ps, kFlipU) < gSim.box.w) flags |= 1u;
    }
    write_record(0u, i, float4(wpos, s2.x), float4(size, size, size, asfloat(pack_color(color))), float4(world ? vel : emitter_vector(vel), frame), float4(0, 0, asfloat(flags), 0));
    // after the records, one word per slot that says whether it is alive, when the expansion compacts
    if (live_words) write_live_word(0u, capacity, i, (flags & 4u) != 0u);
}

// source: own, manual 31 "Simulation"
[shader("compute")]
[numthreads(64, 1, 1)]
void csSimulate(uint3 id : SV_DispatchThreadID) { simulate_slot(id, false); }

// source: own, manual 49 "The GPU form"
[shader("compute")]
[numthreads(64, 1, 1)]
void csSimulateLive(uint3 id : SV_DispatchThreadID) { simulate_slot(id, true); }

// ---- expansion: one thread per particle record, four vertices of a quad or a mesh's vertices ----
struct ExpandParams {
    float4 right, up, forward, camera;   // the camera's axes (forward: the view direction) and position relative to the render origin
    float4 local_rot;                    // the emitter rotation (Local alignment)
    float4 pivot_mode;                   // pivot xyz, render mode
    float4 stretch;                      // length scale, velocity scale, camera velocity scale, alignment (5: a graph record's rotation, 6: its y to the camera)
    float4 sizes;                        // min and max size as shares of the view height, tan half fov or half height, orthographic
    float4 sheet;                        // tiles x, tiles y, sheet on, 1: the frame wraps and the last blends into the first (graph outputs)
    uint4 counts;                        // particles, mesh vertices, allow roll, unused
    float4 camera_velocity;
    float4 motionX, motionY, motionZ;
    float4 origin;                       // the render origin: vertices are written relative to it
    uint4 ring;                          // quad i reads record slot (first + i) mod slots: first, slots, 1 when record() compacts the draw, unused
};
ConstantBuffer<ExpandParams> gExpand;
// gMesh: GpuVertex as four uint4 per vertex; gSourceIndices: a mesh particle's mesh indices
#if JAGE_RECORD_TEXTURES
[vk::binding(7, 2)] StructuredBuffer<float4> gParticleRecords;
[vk::binding(8, 2)] StructuredBuffer<uint4> gMesh;
[vk::binding(9, 2)] StructuredBuffer<uint> gSourceIndices;
#define records_at(i) asfloat(record_load4(7u, (i) * 16u))
#define mesh_at(i) record_load4(8u, (i) * 16u)
#define source_index_at(i) record_load(9u, (i) * 4u)
#else
StructuredBuffer<float4> gParticleRecords;
StructuredBuffer<uint4> gMesh;
StructuredBuffer<uint> gSourceIndices;
#define records_at(i) gParticleRecords[i]
#define mesh_at(i) gMesh[i]
#define source_index_at(i) gSourceIndices[i]
#endif
#if JAGE_RECORD_TEXTURES
[vk::binding(10, 0)] RWStructuredBuffer<uint4> gVertices;  // past the record slots, which set 0 shares on GL
#else
RWStructuredBuffer<uint4> gVertices;
#endif

// where the expansion reads its records and its particle mesh: the bound buffers, or a job's range of the batch
interface IRecords { float4 at(uint i); }
interface IMesh { uint4 vertex_word(uint i); uint index(uint i); }
// source: own, manual 31 "Drawing"
struct BoundRecords : IRecords { float4 at(uint i) { return records_at(i); } }
struct BoundMesh : IMesh {
    // source: own, manual 31 "Drawing"
    uint4 vertex_word(uint i) { return mesh_at(i); }
    // source: own, manual 31 "Drawing"
    uint index(uint i) { return source_index_at(i); }
}

// one GpuVertex in four words
struct VertexWords { uint4 w0; uint4 w1; uint4 w2; uint4 w3; };
// source: own, manual 31 "Drawing"
VertexWords vertex_words(float3 p, float3 n, float4 tangent, float2 uv, float2 uv2, uint color, float blend) {
    VertexWords o;
    o.w0 = uint4(asuint(p.x), asuint(p.y), asuint(p.z), asuint(n.x));
    o.w1 = uint4(asuint(n.y), asuint(n.z), asuint(tangent.x), asuint(tangent.y));
    o.w2 = uint4(asuint(tangent.z), asuint(tangent.w), asuint(uv.x), asuint(uv.y));
    o.w3 = uint4(asuint(uv2.x), asuint(uv2.y), color, asuint(blend));
    return o;
}
// source: own, manual 31 "Drawing"
void store_vertex(uint v, VertexWords o) {
    gVertices[v * 4u] = o.w0; gVertices[v * 4u + 1u] = o.w1; gVertices[v * 4u + 2u] = o.w2; gVertices[v * 4u + 3u] = o.w3;
}

// a texture sheet frame's rectangle: u0, v0 (top), u1, v1
// source: own, manual 49 "Pivot, flipbook and sizes on screen"
float4 frame_rect(ExpandParams e, float frame) {
    float tx = max(1.0, e.sheet.x), ty = max(1.0, e.sheet.y);
    float f = floor(frame);
    float col = f - tx * floor(f / tx), row = floor(f / tx);
    return float4(col / tx, row / ty, (col + 1.0) / tx, (row + 1.0) / ty);
}

// source: own, manual 49 "Pivot, flipbook and sizes on screen"
float size_limit(ExpandParams e, float3 at, float size) {
    float depth = max(0.0001, dot(at - e.camera.xyz, e.forward.xyz));
    float view_height = e.sizes.w > 0.5 ? 2.0 * e.sizes.z : 2.0 * depth * e.sizes.z;
    return clamp(size, e.sizes.x * view_height, e.sizes.y * view_height);
}

// the GPU path's compaction in gWords from a job's word base: the draw's indexed arguments in words 0 to 4, from word 8 per block of 64 quads its live count (then its offset) and its live mask in two words
static const uint kBlockWords = 8u;
static const uint kBlockStride = 3u;
// gWords: mesh particles' indices (csExpandIndices); the GPU path's compaction
#if JAGE_RECORD_TEXTURES
[vk::binding(11, 0)] RWStructuredBuffer<uint> gWords;
#else
RWStructuredBuffer<uint> gWords;
#endif
groupshared uint gsLive[64];
groupshared uint gsScan[256];

// source: own, manual 31 "Drawing"
bool quad_alive<R : IRecords>(R rec, ExpandParams e, uint i) {
    if (i >= e.counts.x) return false;
    uint slot = e.ring.x + i;
    if (slot >= e.ring.y) slot -= e.ring.y;
    float4 words = rec.at(e.ring.y * 4u + slot / 4u);
    uint lane = slot & 3u;
    return asuint(lane == 0u ? words.x : lane == 1u ? words.y : lane == 2u ? words.z : words.w) != 0u;
}

// a record's quad before its corners: the axes, the pivot, the sheet frames; `live` false for a dead slot
struct QuadSetup {
    float3 at, rx, ry, pivot, normal;
    float hx, hy, blend, handedness;
    float4 rect, next;
    uint color, mode;
    bool live;
};

// Round finite displacements to binary16 using only 32-bit operations on every target.
// source: khronos-data-format, own, manual 49 "Motion vectors"
uint3 pack_motion(float3 delta) {
    uint3 sign_bits = (asuint(delta) >> 16u) & 0x8000u;
    float3 magnitude = min(abs(delta), 65504.0);
    uint3 bits = asuint(magnitude);
    uint3 rounded = bits + 0xfffu + ((bits >> 13u) & 1u);
    uint3 normal = (rounded >> 13u) - 0x1c000u;
    // At 0.5 the float spacing is exactly the binary16 subnormal step, 2^-24.
    uint3 small = asuint(magnitude + 0.5) - 0x3f000000u;
    return sign_bits | select(bits < 0x38800000u, small, normal);
}

// source: own, manual 49 "Pivot, flipbook and sizes on screen"
QuadSetup quad_setup<R : IRecords>(R rec, ExpandParams e, uint i) {
    QuadSetup q;
    uint slot = e.ring.x + i;
    if (slot >= e.ring.y) slot -= e.ring.y;
    float4 r0 = rec.at(slot * 4u), r1 = rec.at(slot * 4u + 1u), r2 = rec.at(slot * 4u + 2u), r3 = rec.at(slot * 4u + 3u);
    uint flags = asuint(r3.z);
    q.at = r0.xyz - e.origin.xyz;
    q.color = asuint(r1.w);
    q.mode = uint(e.pivot_mode.w);
    q.live = (flags & 4u) != 0u;
    q.rx = float3(1, 0, 0); q.ry = float3(0, 1, 0); q.pivot = float3(0, 0, 0); q.normal = float3(0, 0, 1);
    q.hx = 0.0; q.hy = 0.0; q.blend = 0.0; q.handedness = 1.0;
    q.rect = float4(0, 0, 0, 0); q.next = float4(0, 0, 0, 0);
    if (!q.live) return q;
    float3 size = r1.xyz;
    size = float3(size_limit(e, q.at, size.x), size_limit(e, q.at, size.y), size_limit(e, q.at, size.z));
    float roll = (e.counts.z & 1u) != 0u ? r0.w : 0.0;
    float3 right = e.right.xyz, up = e.up.xyz, normal = -e.forward.xyz;
    uint align = uint(e.stretch.w);
    uint mode = q.mode;
    float3 at = q.at;
    if (mode == 2u) { right = float3(1, 0, 0); up = float3(0, 0, -1); normal = float3(0, 1, 0); }
    else if (mode == 3u) { float3 f = e.forward.xyz; f.y = 0.0; f = length(f) > 0.0 ? nz(f) : float3(0, 0, -1); right = across(f, float3(0, 1, 0), e.right.xyz); up = float3(0, 1, 0); normal = -f; }
    else if (mode == 0u && align == 1u) { right = float3(1, 0, 0); up = float3(0, 1, 0); normal = float3(0, 0, 1); }
    else if (mode == 0u && align == 2u) { right = qrotate(e.local_rot, float3(1, 0, 0)); up = qrotate(e.local_rot, float3(0, 1, 0)); normal = qrotate(e.local_rot, float3(0, 0, 1)); }
    else if (mode == 0u && align == 3u) { float3 n = nz(e.camera.xyz - at); if (length(n) > 0.0) { normal = n; right = across(e.up.xyz, normal, e.right.xyz); up = cross(normal, right); } }
    else if (mode == 0u && align == 4u && length(r2.xyz) > 0.0) { float3 d = nz(r2.xyz); up = d; right = across(d, -e.forward.xyz, e.right.xyz); normal = cross(right, up); }
    else if (mode == 0u && align == 5u) { float3 r = float3(r3.x, r3.y, r0.w); right = euler_rotate(r, float3(1, 0, 0)); up = euler_rotate(r, float3(0, 1, 0)); normal = euler_rotate(r, float3(0, 0, 1)); roll = 0.0; }
    else if (mode == 0u && align == 6u) {
        // a fixed axis: the record's y, turned about it towards this view's camera
        float3 r = float3(r3.x, r3.y, r0.w);
        up = euler_rotate(r, float3(0, 1, 0));
        float3 f = e.camera.xyz - at;
        f = f - up * dot(f, up);
        normal = length(f) > 0.0 ? nz(f) : euler_rotate(r, float3(0, 0, 1));
        right = cross(up, normal);
        roll = 0.0;
    }
    float3 x_axis = right, y_axis = up;
    float hx = size.x * 0.5, hy = size.y * 0.5;
    if (mode == 1u) {
        // stretched: along the velocity, facing the camera around it
        float3 vel = r2.xyz + e.camera_velocity.xyz * e.stretch.z;
        float speed = length(vel);
        float3 d = speed > 0.0 ? vel / speed : e.up.xyz;
        float3 to_cam = nz(e.camera.xyz - at);
        if (length(to_cam) == 0.0) to_cam = -e.forward.xyz;
        float3 side = across(d, to_cam, e.right.xyz);
        float len = size.x * e.stretch.x + speed * e.stretch.y;
        x_axis = side;
        y_axis = d;
        hx = size.x * 0.5;
        hy = len * 0.5;
        at -= d * hy;  // the head at the particle, the tail behind it
        normal = to_cam;
        roll = 0.0;
    }
    float c = cos(roll), s = sin(roll);
    float3 rx = x_axis * c + y_axis * s, ry = y_axis * c - x_axis * s;
    float3 pivot = e.pivot_mode.xyz;
    if (asuint(r3.w) != 0u) pivot += unpack_pivot(asuint(r3.w));
    q.pivot = rx * pivot.x * size.x + ry * pivot.y * size.y + normal * pivot.z * size.z;
    float frames = max(1.0, e.sheet.x) * max(1.0, e.sheet.y);
    float frame = r2.w;
    float after = min(r2.w + 1.0, frames - 1.0);
    if (e.sheet.w > 0.5) {
        frame = frame - frames * floor(frame / frames);
        if (frame >= frames) frame = 0.0;
        after = floor(frame) + 1.0 >= frames ? 0.0 : floor(frame) + 1.0;
    }
    float4 rect = e.sheet.z > 0.5 ? frame_rect(e, frame) : float4(0, 0, 1, 1);
    float4 next = e.sheet.z > 0.5 ? frame_rect(e, after) : rect;
    q.blend = frame - floor(frame);
    // Two finite float streams carry three half displacements and the flipbook weight in 28 bits each.
    if (e.camera_velocity.w != 0.0 && all(isfinite(r2.xyz))) {
        float3 delta = r2.xyz * e.camera_velocity.w;
        float4 prior = float4(r0.xyz - delta, 1.0);
        delta += float3(dot(e.motionX, prior), dot(e.motionY, prior), dot(e.motionZ, prior));
        if (e.camera_velocity.w < 0.0 || !all(isfinite(delta))) delta = float3(0);
        uint3 d = pack_motion(delta);
        q.handedness = asfloat(0xc0000000u | d.x | ((d.y & 4095u) << 16u));
        q.blend = asfloat(0x30000000u | (d.y >> 12u) | (d.z << 4u) | (uint(round(saturate(q.blend) * 255.0)) << 20u));
    }
    if ((flags & 1u) != 0u) { rect = rect.zyxw; next = next.zyxw; }
    if ((flags & 2u) != 0u) { rect = rect.xwzy; next = next.xwzy; }
    q.at = at; q.rx = rx; q.ry = ry; q.normal = normal; q.hx = hx; q.hy = hy; q.rect = rect; q.next = next;
    return q;
}

// corner k of a quad; a dead slot is a quad of zero area
// source: own, manual 49 "Pivot, flipbook and sizes on screen"
VertexWords quad_vertex(QuadSetup q, uint k) {
    if (!q.live) return vertex_words(q.at, float3(0, 0, 1), float4(1, 0, 0, 1), float2(0, 0), float2(0, 0), 0u, 0.0);
    const float px[4] = { -1.0, 1.0, 1.0, -1.0 }, py[4] = { -1.0, -1.0, 1.0, 1.0 };
    const float su[4] = { 0.0, 1.0, 1.0, 0.0 }, sv[4] = { 1.0, 1.0, 0.0, 0.0 };  // uv (0, 0) at the top left, as make_particle_quad
    float3 p = q.at + q.pivot + q.rx * (px[k] * q.hx) + q.ry * (py[k] * q.hy);
    if (q.mode == 1u) p = q.at + q.pivot + q.rx * (px[k] * q.hx) + q.ry * ((py[k] + 1.0) * q.hy);
    float2 uv = float2(lerp(q.rect.x, q.rect.z, su[k]), lerp(q.rect.y, q.rect.w, sv[k]));
    float2 uv2 = float2(lerp(q.next.x, q.next.z, su[k]), lerp(q.next.y, q.next.w, sv[k]));
    return vertex_words(p, q.normal, float4(q.rx, q.handedness), uv, uv2, q.color, q.blend);
}

// The count, mask and offset stay intact. Two arrays of (inverted distance, window index) follow the last block.
// source: own, manual 49 "Sorting"
uint vg_keys(uint words, uint n) { return words + kBlockWords + kBlockStride * ((n + 63u) / 64u); }

// source: own, manual 49 "Sorting"
uint vg_rank(uint words, uint block, uint lane) {
    uint at = words + kBlockWords + block * kBlockStride;
    uint lo = gWords[at + 1u], hi = gWords[at + 2u];
    uint bit = lane & 31u, word = lane < 32u ? lo : hi;
    if (((word >> bit) & 1u) == 0u) return 0xffffffffu;
    return gWords[at] + countbits(word & ((1u << bit) - 1u)) + (lane < 32u ? 0u : countbits(lo));
}

// quad i of a block of 64 into the job's vertices from `vertex_base`; compacted: its live quads only, in window order
// source: own, manual 31 "Drawing"
void expand_quad<R : IRecords>(R rec, ExpandParams e, uint block, uint lane, uint words, uint vertex_base, bool compact) {
    uint i = block * 64u + lane;
    uint out_quad = i;
    if (compact) {
        out_quad = vg_rank(words, block, lane);
        if (out_quad == 0xffffffffu) return;
        if (e.ring.w == 2u) out_quad = gWords[words] / 6u - 1u - out_quad;
        if (e.ring.w == 1u) {
            uint live = gWords[words] / 6u;
            uint side = live > 64u ? ((uint(firstbithigh(live - 1u)) + 1u) & 1u) : 0u;
            i = gWords[vg_keys(words, e.counts.x) + 2u * (side * e.counts.x + out_quad) + 1u];
        }
    } else if (i >= e.counts.x) {
        return;
    }
    if (!compact && e.ring.w == 2u) out_quad = e.counts.x - 1u - i;
    QuadSetup q = quad_setup(rec, e, i);
    for (uint k = 0u; k < 4u; ++k) store_vertex(vertex_base + out_quad * 4u + k, quad_vertex(q, k));
}

// mesh particles: the mesh's indices once per particle, offset by its vertices (counts.w indices per mesh; bit 1 of counts.z: u16 source indices)
// source: own, manual 49 "Mesh outputs"
uint mesh_particle_index<M : IMesh>(M mesh, ExpandParams e, uint i) {
    uint ni = e.counts.w;
    uint p = i / ni;
    uint k = i - p * ni;
    uint idx = (e.counts.z & 2u) != 0u ? ((mesh.index(k >> 1u) >> ((k & 1u) * 16u)) & 0xFFFFu) : mesh.index(k);
    return idx + p * e.counts.y;
}

// a VFX graph mesh output's records (pivot_mode.w): the mesh turns by the output's alignment, as a quad of that alignment
static const uint kGraphMeshMode = 6u;

// the axes a graph mesh output's alignment gives the mesh before its own rotation, and whether that rotation follows
// source: own, manual 49 "Mesh outputs"
void graph_mesh_axes(ExpandParams e, float3 at, float4 r0, float4 r2, float4 r3, out float3 right, out float3 up, out float3 normal, out bool turn) {
    right = e.right.xyz; up = e.up.xyz; normal = -e.forward.xyz; turn = true;
    uint align = uint(e.stretch.w);
    float3 r = float3(r3.x, r3.y, r0.w);
    if (align == 3u) { float3 n = nz(e.camera.xyz - at); if (length(n) > 0.0) { normal = n; right = across(e.up.xyz, normal, e.right.xyz); up = cross(normal, right); } }
    else if (align == 4u && length(r2.xyz) > 0.0) { float3 d = nz(r2.xyz); up = d; right = across(d, -e.forward.xyz, e.right.xyz); normal = cross(right, up); }
    else if (align == 5u) { right = float3(1, 0, 0); up = float3(0, 1, 0); normal = float3(0, 0, 1); }
    else if (align == 6u) {
        up = euler_rotate(r, float3(0, 1, 0));
        float3 f = e.camera.xyz - at;
        f = f - up * dot(f, up);
        normal = length(f) > 0.0 ? nz(f) : euler_rotate(r, float3(0, 0, 1));
        right = cross(up, normal);
        turn = false;
    }
}

// a mesh normal under a size per axis: the inverse transpose of the scale, as its cofactors so a zero size stays finite
// source: own, manual 31 "Drawing"
float3 scaled_normal(float3 n, float3 size) {
    float3 m = nz(n * float3(size.y * size.z, size.z * size.x, size.x * size.y));
    return length(m) > 0.0 ? m : n;
}

// vertex v of the mesh particles: vertex v mod counts.y of the mesh for particle v / counts.y, its record at ring slot (ring.x + i) mod ring.y
// source: own, manual 49 "Mesh outputs"
VertexWords mesh_vertex<R : IRecords, M : IMesh>(R rec, M mesh, ExpandParams ep, uint v) {
    uint mv = ep.counts.y;
    uint i = v / mv, k = v - i * mv;
    // youngest first: the window read from its newest slot
    uint at_i = ep.ring.w == 2u ? ep.counts.x - 1u - i : i;
    uint slot = ep.ring.x + at_i;
    if (slot >= ep.ring.y) slot -= ep.ring.y;
    float4 r0 = rec.at(slot * 4u), r1 = rec.at(slot * 4u + 1u), r2 = rec.at(slot * 4u + 2u), r3 = rec.at(slot * 4u + 3u);
    uint4 m0 = mesh.vertex_word(k * 4u), m1 = mesh.vertex_word(k * 4u + 1u), m2 = mesh.vertex_word(k * 4u + 2u), m3 = mesh.vertex_word(k * 4u + 3u);
    float3 p = asfloat(m0.xyz), n = float3(asfloat(m0.w), asfloat(m1.x), asfloat(m1.y)), t = float3(asfloat(m1.z), asfloat(m1.w), asfloat(m2.x));
    bool alive = (asuint(r3.z) & 4u) != 0u;
    float3 e = float3(r3.x, r3.y, r0.w);
    float3 size = alive ? r1.xyz : float3(0, 0, 0);
    float3 pivot = ep.pivot_mode.xyz;
    if (asuint(r3.w) != 0u) pivot += unpack_pivot(asuint(r3.w));
    float3 at = r0.xyz - ep.origin.xyz;
    float4 mc = unpack_color(m3.z), pc = unpack_color(asuint(r1.w));
    float2 uv = float2(asfloat(m2.z), asfloat(m2.w));
    if (uint(ep.pivot_mode.w) == kGraphMeshMode) {
        float3 ax, ay, az;
        bool turn;
        graph_mesh_axes(ep, at, r0, r2, r3, ax, ay, az, turn);
        float3 lp = (p + pivot) * size, ln = scaled_normal(n, size), lt = length(t * size) > 0.0 ? nz(t * size) : t;
        if (turn) { lp = euler_rotate(e, lp); ln = euler_rotate(e, ln); lt = euler_rotate(e, lt); }
        float3 world = at + ax * lp.x + ay * lp.y + az * lp.z;
        float3 wn = nz(ax * ln.x + ay * ln.y + az * ln.z), wt = nz(ax * lt.x + ay * lt.y + az * lt.z);
        // the flipbook as a quad's: the frame wraps, uv2 the next frame's place of the same uv
        float frames = max(1.0, ep.sheet.x) * max(1.0, ep.sheet.y);
        float frame = r2.w - frames * floor(r2.w / frames);
        if (frame >= frames) frame = 0.0;
        float after = floor(frame) + 1.0 >= frames ? 0.0 : floor(frame) + 1.0;
        float4 rect = ep.sheet.z > 0.5 ? frame_rect(ep, frame) : float4(0, 0, 1, 1), next = ep.sheet.z > 0.5 ? frame_rect(ep, after) : rect;
        float2 uv0 = float2(lerp(rect.x, rect.z, uv.x), lerp(rect.y, rect.w, uv.y)), uv1 = float2(lerp(next.x, next.z, uv.x), lerp(next.y, next.w, uv.y));
        return vertex_words(world, wn, float4(wt, asfloat(m2.y)), uv0, uv1, pack_color(mc * pc), frame - floor(frame));
    }
    float3 world = at + euler_rotate(e, (p + pivot) * size);
    float4 rect = ep.sheet.z > 0.5 ? frame_rect(ep, r2.w) : float4(0, 0, 1, 1);
    if (ep.sheet.z > 0.5) uv = float2(lerp(rect.x, rect.z, uv.x), lerp(rect.y, rect.w, uv.y));
    float3 st = length(t * size) > 0.0 ? t * size : t;
    return vertex_words(world, nz(euler_rotate(e, scaled_normal(n, size))), float4(nz(euler_rotate(e, st)), asfloat(m2.y)), uv, float2(asfloat(m3.x), asfloat(m3.y)), pack_color(mc * pc), r2.w - floor(r2.w));
}

// the dispatch's first entry in the group table, its groups, the table's first uint4; declared in both forms so their push blocks agree
struct BatchPush { uint4 groups; };
ConstantBuffer<BatchPush> gPush;

#if !JAGE_RECORD_TEXTURES
// ---- a view's expansion in one pass: every emitter of the view in each dispatch, its ExpandParams and places in gBatch ----
// gBatch: per job kJobVectors uint4, then the job of each thread group of the dispatches, four to a uint4, then the CPU path's records
StructuredBuffer<uint4> gBatch;
static const uint kJobVectors = 18u;

struct BatchJob {
    ExpandParams e;
    uint4 places;  // first record (float4) in its source, 1: the records are gBatch's, first vertex, first word of gWords (compaction or mesh indices)
    uint4 groups;  // its first group table entry (quads, mesh vertices), 1 when compacted, its first entry for mesh indices, unused
};
// source: own, manual 49 "Batching small graph systems"
BatchJob batch_job(uint j) {
    uint b = j * kJobVectors;
    BatchJob o;
    o.e.right = asfloat(gBatch[b]); o.e.up = asfloat(gBatch[b + 1u]); o.e.forward = asfloat(gBatch[b + 2u]); o.e.camera = asfloat(gBatch[b + 3u]);
    o.e.local_rot = asfloat(gBatch[b + 4u]); o.e.pivot_mode = asfloat(gBatch[b + 5u]); o.e.stretch = asfloat(gBatch[b + 6u]); o.e.sizes = asfloat(gBatch[b + 7u]);
    o.e.sheet = asfloat(gBatch[b + 8u]); o.e.counts = gBatch[b + 9u]; o.e.camera_velocity = asfloat(gBatch[b + 10u]);
    o.e.motionX = asfloat(gBatch[b + 11u]); o.e.motionY = asfloat(gBatch[b + 12u]); o.e.motionZ = asfloat(gBatch[b + 13u]);
    o.e.origin = asfloat(gBatch[b + 14u]);
    o.e.ring = gBatch[b + 15u];
    o.places = gBatch[b + 16u];
    o.groups = gBatch[b + 17u];
    return o;
}
struct BatchRecords : IRecords {
    uint base, cpu;
    // source: own, manual 31 "Drawing"
    float4 at(uint i) { return cpu != 0u ? asfloat(gBatch[base + i]) : gParticleRecords[base + i]; }
}
// source: own, manual 49 "Batching small graph systems"
BatchRecords batch_records(BatchJob b) { BatchRecords r; r.base = b.places.x; r.cpu = b.places.y; return r; }
// group k of the dispatch (two dimensions past 65535 groups), its group table entry and the job it expands
// source: own, manual 49 "Batching small graph systems"
uint batch_group(uint3 g) { return g.x + g.y * 65535u; }
// source: own, manual 49 "Batching small graph systems"
uint group_entry(uint k) { return gPush.groups.x + k; }
// source: own, manual 49 "Batching small graph systems"
uint entry_job(uint t) {
    uint4 w = gBatch[gPush.groups.z + t / 4u];
    uint lane = t & 3u;
    return lane == 0u ? w.x : lane == 1u ? w.y : lane == 2u ? w.z : w.w;
}

// per block of 64 quads of each compacted job: its live count and its live mask
// source: own, manual 49 "The GPU form"
[shader("compute")]
[numthreads(64, 1, 1)]
void csCountLive(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint k = batch_group(g);
    bool valid = k < gPush.groups.y;
    uint t = valid ? group_entry(k) : gPush.groups.x;
    BatchJob b = batch_job(entry_job(t));
    uint block = t - b.groups.x;
    gsLive[lt.x] = valid && quad_alive(batch_records(b), b.e, block * 64u + lt.x) ? 1u : 0u;
    GroupMemoryBarrierWithGroupSync();
    if (!valid || lt.x != 0u) return;
    uint lo = 0u, hi = 0u;
    for (uint n = 0u; n < 32u; ++n) {
        lo |= gsLive[n] << n;
        hi |= gsLive[n + 32u] << n;
    }
    uint at = b.places.w + kBlockWords + block * kBlockStride;
    gWords[at] = countbits(lo) + countbits(hi);
    gWords[at + 1u] = lo;
    gWords[at + 2u] = hi;
}

// one group per compacted job: its blocks' counts become their offsets in place, 256 at a time, and the total its draw's index count
// source: own, manual 49 "The GPU form"
[shader("compute")]
[numthreads(256, 1, 1)]
void csScanLive(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint k = batch_group(g);
    bool valid = k < gPush.groups.y;
    BatchJob b = batch_job(entry_job(valid ? group_entry(k) : gPush.groups.x));
    uint words = b.places.w;
    uint blocks = valid ? min((b.e.counts.x + 63u) / 64u, 1u << 22u) : 0u;
    uint carry = 0u;
    for (uint base = 0u; base < blocks; base += 256u) {
        uint n = base + lt.x;
        uint v = n < blocks ? gWords[words + kBlockWords + n * kBlockStride] : 0u;
        gsScan[lt.x] = v;
        GroupMemoryBarrierWithGroupSync();
        for (uint step = 1u; step < 256u; step *= 2u) {
            uint add = lt.x >= step ? gsScan[lt.x - step] : 0u;
            GroupMemoryBarrierWithGroupSync();
            gsScan[lt.x] += add;
            GroupMemoryBarrierWithGroupSync();
        }
        if (n < blocks) gWords[words + kBlockWords + n * kBlockStride] = carry + gsScan[lt.x] - v;
        carry += gsScan[255];
        GroupMemoryBarrierWithGroupSync();
    }
    if (valid && lt.x == 0u) {
        gWords[words] = carry * 6u;
        gWords[words + 1u] = 1u;
        gWords[words + 2u] = 0u;
        gWords[words + 3u] = 0u;
        gWords[words + 4u] = 0u;
    }
}

groupshared uint2 gsKey[64];
// source: own, manual 49 "Sorting"
bool vg_before(uint2 a, uint2 b) { return a.x < b.x || (a.x == b.x && a.y < b.y); }
// source: own, manual 49 "Sorting"
uint2 vg_key(uint src, uint i) { return uint2(gWords[src + 2u * i], gWords[src + 2u * i + 1u]); }

// Rank a tile in shared memory, then merge four consecutive destinations per lane.
// source: green2012, own, manual 49 "Sorting"
[shader("compute")]
[numthreads(64, 1, 1)]
void csSortDistance(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint group = batch_group(g);
    if (group >= gPush.groups.y) return;
    uint t = group_entry(group);
    BatchJob b = batch_job(entry_job(t));
    uint block = gPush.groups.w < 64u ? t - b.groups.x : (t - b.groups.z) * 4u;
    uint i = block * 64u + lt.x;
    uint n = b.e.counts.x, words = b.places.w, run = gPush.groups.w;
    uint base = vg_keys(words, n);
    if (run == 0u) {
        uint rank = vg_rank(words, block, lt.x);
        if (rank != 0xffffffffu) {
            uint slot = (b.e.ring.x + i) % b.e.ring.y;
            BatchRecords rec = batch_records(b);
            float3 delta = rec.at(slot * 4u).xyz - b.e.origin.xyz - b.e.camera.xyz;
            float d = dot(delta, delta);
            uint start = base + (gWords[words] > 6u ? n * 2u : 0u);
            gWords[start + 2u * rank] = ~asuint(d == d ? d : 0.0);
            gWords[start + 2u * rank + 1u] = i;
        }
        return;
    }
    uint live = gWords[words] / 6u;
    // a group past the live entries still meets the barrier, which WGSL wants in uniform control flow
    bool idle = run >= live || block * 64u >= live;
    uint2 pad = uint2(0xffffffffu);
    if (run == 1u) {
        uint2 key = pad;
        if (!idle && i < live) key = vg_key(base + n * 2u, i);
        gsKey[lt.x] = key;
        GroupMemoryBarrierWithGroupSync();
        if (idle || i >= live) return;
        uint rank = 0u;
        [unroll] for (uint j = 0u; j < 64u; ++j) rank += vg_before(gsKey[j], key) ? 1u : 0u;
        uint at = base + 2u * (block * 64u + rank);
        gWords[at] = key.x;
        gWords[at + 1u] = key.y;
        return;
    }
    if (idle) return;
    i = block * 64u + 4u * lt.x;
    if (i >= live) return;
    uint halfSize = n * 2u, side = uint(firstbithigh(run)) & 1u;
    uint src = base + side * halfSize;
    uint dst = base + (1u - side) * halfSize;
    uint first = i & ~(2u * run - 1u), middle = min(live, first + run), end = min(live, first + 2u * run);
    uint k = i - first;
    uint left = k - min(k, end - middle), right = min(k, middle - first);
    while (left < right) {
        uint mid = (left + right) / 2u;
        if (vg_before(vg_key(src, first + mid), vg_key(src, middle + k - mid - 1u))) left = mid + 1u;
        else right = mid;
    }
    uint a = first + left, c = middle + k - left;
    uint2 x = pad, y = pad;
    if (a < middle) x = vg_key(src, a);
    if (c < end) y = vg_key(src, c);
    for (uint j = i; j < min(i + 4u, end); ++j) {
        bool take = vg_before(x, y);
        uint2 item = take ? x : y;
        gWords[dst + 2u * j] = item.x;
        gWords[dst + 2u * j + 1u] = item.y;
        if (take) {
            ++a;
            x = pad;
            if (a < middle) x = vg_key(src, a);
        } else {
            ++c;
            y = pad;
            if (c < end) y = vg_key(src, c);
        }
    }
}

// Strip records run oldest to newest. A gap collapses its two adjacent triangles.
// source: own, manual 31 "Drawing"
[shader("compute")]
[numthreads(64, 1, 1)]
void csExpandStrip(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint k = batch_group(g);
    if (k >= gPush.groups.y) return;
    uint t = group_entry(k);
    BatchJob b = batch_job(entry_job(t));
    uint i = (t - b.groups.x) * 64u + lt.x;
    if (i >= b.e.counts.x) return;
    BatchRecords records = batch_records(b);
    uint points = min(b.e.counts.y, 65536u), j = i % points;
    uint flags = asuint(records.at(4u * i + 3u).z);
    bool live = (flags & 4u) != 0u;
    bool link = false;
    if (j + 1u < points) {
        link = live && (asuint(records.at(4u * (i + 1u) + 3u).z) & 12u) == 4u;
        uint at = b.places.w + 6u * (i - i / points), v = 2u * i;
        uint step = link ? 1u : 0u;
        gWords[at] = v; gWords[at + 1u] = v + step; gWords[at + 2u] = v + 2u * step;
        gWords[at + 3u] = v + step; gWords[at + 4u] = v + 3u * step; gWords[at + 5u] = v + 2u * step;
    }
    // Each run owns its vertices. Dead points write only degenerate triangles.
    if (!live) {
        for (uint side = 0u; side < 2u; ++side)
            store_vertex(b.places.z + 2u * i + side, vertex_words(float3(0), float3(0,0,1), float4(1,0,0,1), float2(0), float2(0), 0u, 0.0));
        return;
    }
    if (j != 0u && (flags & 8u) == 0u && (asuint(records.at(4u * (i - min(i, 1u)) + 3u).z) & 4u) != 0u) return;
    uint first = i, end = i + points - j, last = first;
    while (last + 1u < end) {
        if ((asuint(records.at(4u * (last + 1u) + 3u).z) & 12u) != 4u) break;
        ++last;
    }
    for (i = first; i <= last; ++i) {
        uint prev = i == first ? i : i - 1u, next = min(i + 1u, last);
        float3 pos = records.at(4u * i).xyz - b.e.origin.xyz;
        float4 sizeColor = records.at(4u * i + 1u);
        float3 tangent = nz(records.at(4u * next).xyz - records.at(4u * prev).xyz);
        float3 normal = nz(b.e.camera.xyz - pos);
        float3 side = nz(cross(tangent, normal));
        if (dot(side, side) == 0.0) side = float3(1, 0, 0);
        float u = b.e.counts.w == 2u ? float(i - first) : float(i - first) / float(max(1u, last - first));
        for (uint s = 0u; s < 2u; ++s) {
            float2 uv = float2(u, 1.0 - float(s));
            float3 p = pos + side * abs(sizeColor.x) * (float(s) - 0.5);
            store_vertex(b.places.z + 2u * i + s, vertex_words(p, normal, float4(tangent, 1), uv, uv, asuint(sizeColor.w), 0.0));
        }
    }
}

// source: own, manual 49 "Batching small graph systems"
void expand_batch(uint3 lt, uint3 g, bool compacting) {
    uint k = batch_group(g);
    if (k >= gPush.groups.y) return;
    uint t = group_entry(k);
    BatchJob b = batch_job(entry_job(t));
    expand_quad(batch_records(b), b.e, t - b.groups.x, lt.x, b.places.w, b.places.z, compacting && b.groups.y != 0u);
}

// every quad job of the view; csExpandCompact also compacts the jobs that say so
// source: own, manual 31 "Drawing"
[shader("compute")]
[numthreads(64, 1, 1)]
void csExpand(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) { expand_batch(lt, g, false); }

// source: own, manual 49 "The GPU form"
[shader("compute")]
[numthreads(64, 1, 1)]
void csExpandCompact(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) { expand_batch(lt, g, true); }

// the mesh particle jobs of one particle mesh, bound as gMesh and gSourceIndices: their vertices, then their indices into gWords
// source: own, manual 49 "Mesh outputs"
[shader("compute")]
[numthreads(64, 1, 1)]
void csExpandMesh(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint k = batch_group(g);
    if (k >= gPush.groups.y) return;
    uint t = group_entry(k);
    BatchJob b = batch_job(entry_job(t));
    uint v = (t - b.groups.x) * 64u + lt.x;
    if (v >= b.e.counts.x * b.e.counts.y) return;
    BoundMesh mesh;
    store_vertex(b.places.z + v, mesh_vertex(batch_records(b), mesh, b.e, v));
}

// source: own, manual 31 "Drawing"
[shader("compute")]
[numthreads(64, 1, 1)]
void csExpandIndices(uint3 lt : SV_GroupThreadID, uint3 g : SV_GroupID) {
    uint k = batch_group(g);
    if (k >= gPush.groups.y) return;
    uint t = group_entry(k);
    BatchJob b = batch_job(entry_job(t));
    uint i = (t - b.groups.z) * 64u + lt.x;
    if (i >= b.e.counts.x * b.e.counts.w) return;
    BoundMesh mesh;
    gWords[b.places.w + i] = mesh_particle_index(mesh, b.e, i);
}
#endif

// ---- expansion through vertex capture (devices whose compute writes no buffer draws read): one vertex a captured GpuVertex ----
struct ExpandCapture {
    float4 position : SV_Position;
    nointerpolation uint4 w0 : TEXCOORD0;
    nointerpolation uint4 w1 : TEXCOORD1;
    nointerpolation uint4 w2 : TEXCOORD2;
    nointerpolation uint4 w3 : TEXCOORD3;
};
// source: own, manual 31 "Drawing"
ExpandCapture capture_of(VertexWords w) {
    ExpandCapture o;
    o.position = float4(0.0, 0.0, 0.0, 1.0);
    o.w0 = w.w0; o.w1 = w.w1; o.w2 = w.w2; o.w3 = w.w3;
    return o;
}

// vertex v: corner v mod 4 of quad v / 4, as csExpand writes it
// source: own, manual 31 "Drawing"
[shader("vertex")]
ExpandCapture vsExpand(uint v : SV_VertexID) {
    BoundRecords rec;
    ExpandParams e = gExpand;
    return capture_of(quad_vertex(quad_setup(rec, e, v / 4u), v & 3u));
}

// source: own, manual 49 "Mesh outputs"
[shader("vertex")]
ExpandCapture vsExpandMesh(uint v : SV_VertexID) {
    BoundRecords rec;
    BoundMesh mesh;
    ExpandParams e = gExpand;
    return capture_of(mesh_vertex(rec, mesh, e, v));
}

struct IndexCapture { float4 position : SV_Position; nointerpolation uint index : TEXCOORD0; };

// source: own, manual 31 "Drawing"
[shader("vertex")]
IndexCapture vsExpandIndices(uint i : SV_VertexID) {
    IndexCapture o;
    BoundMesh mesh;
    ExpandParams e = gExpand;
    o.position = float4(0.0, 0.0, 0.0, 1.0);
    o.index = mesh_particle_index(mesh, e, i);
    return o;
}
