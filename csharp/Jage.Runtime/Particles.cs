// source: own, manual 31 "C# surface"
using System;
using System.Collections.Generic;
using Jage.Collections;
using Jage.Components;
using Jage.Rendering;

namespace Jage
{
    /// <summary>A curve of keys with tangents (Hermite segments), evaluated over time.</summary>
    public sealed class Curve
    {
        public List<CurveKey> Keys { get; } = new();
        public Curve() { }
        public Curve(params CurveKey[] keys) { Keys.AddRange(keys); }

        /// <summary>a smooth step from (t0, v0) to (t1, v1) with flat ends</summary>
        public static Curve EaseInOut(float t0, float v0, float t1, float v1) => new(new CurveKey { time = t0, value = v0 }, new CurveKey { time = t1, value = v1 });
        public static Curve Linear(float t0, float v0, float t1, float v1)
        {
            float slope = t1 != t0 ? (v1 - v0) / (t1 - t0) : 0;
            return new(new CurveKey { time = t0, value = v0, out_tangent = slope }, new CurveKey { time = t1, value = v1, in_tangent = slope });
        }
        public static Curve Constant(float t0, float t1, float v) => new(new CurveKey { time = t0, value = v }, new CurveKey { time = t1, value = v });

        public float Evaluate(float t)
        {
            if (Keys.Count == 0) return 0;
            if (t <= Keys[0].time) return Keys[0].value;
            if (t >= Keys[^1].time) return Keys[^1].value;
            int i = 0;
            while (i + 1 < Keys.Count && Keys[i + 1].time < t) ++i;
            var a = Keys[i];
            var b = Keys[i + 1];
            float dt = b.time - a.time, s = dt > 0 ? (t - a.time) / dt : 0, s2 = s * s, s3 = s2 * s;
            return (2 * s3 - 3 * s2 + 1) * a.value + (s3 - 2 * s2 + s) * a.out_tangent * dt + (-2 * s3 + 3 * s2) * b.value + (s3 - s2) * b.in_tangent * dt;
        }
    }

    /// <summary>Particle modules take sRGB keys. Graph properties take linear RGB keys. Alpha is always linear.</summary>
    public sealed class Gradient
    {
        public bool Stepped { get; set; }
        public List<ColorKey> ColorKeys { get; } = new();
        public List<ColorKey> AlphaKeys { get; } = new();

        public void SetKeys(ColorKey[] colors, ColorKey[] alphas)
        {
            ColorKeys.Clear();
            ColorKeys.AddRange(colors);
            AlphaKeys.Clear();
            AlphaKeys.AddRange(alphas);
        }

        public static ColorKey ColorAt(Color c, float time) => new() { time = time, color = c };
        public static ColorKey AlphaAt(float alpha, float time) => new() { time = time, color = new Color(1, 1, 1, alpha) };

        public Color Evaluate(float t)
        {
            Color c = Blend(ColorKeys, t);
            c.a = AlphaKeys.Count == 0 ? 1 : Blend(AlphaKeys, t).a;
            return c;
        }

        private Color Blend(List<ColorKey> keys, float t)
        {
            if (keys.Count == 0) return Color.White;
            if (t <= keys[0].time) return keys[0].color;
            for (int i = 0; i + 1 < keys.Count; ++i)
                if (t <= keys[i + 1].time)
                {
                    if (Stepped) return t < keys[i + 1].time ? keys[i].color : keys[i + 1].color;
                    float span = keys[i + 1].time - keys[i].time;
                    return Color.Lerp(keys[i].color, keys[i + 1].color, span > 0 ? (t - keys[i].time) / span : 1);
                }
            return keys[^1].color;
        }
    }
}

namespace Jage.Particles
{
    public enum StopBehaviour : byte { StopEmitting, StopEmittingAndClear }

    /// <summary>A particle value: a constant, two constants, a curve or two curves over the normalised time.</summary>
    public readonly struct ParticleValue
    {
        public readonly ParticleCurveMode Mode;
        public readonly float Constant, ConstantMin, Multiplier;
        public readonly Curve? Curve, CurveMin;
        public ParticleValue(float constant) { Mode = ParticleCurveMode.Constant; Constant = constant; ConstantMin = constant; Multiplier = 1; Curve = null; CurveMin = null; }
        public ParticleValue(float min, float max) { Mode = ParticleCurveMode.TwoConstants; Constant = max; ConstantMin = min; Multiplier = 1; Curve = null; CurveMin = null; }
        public ParticleValue(float multiplier, Curve curve) { Mode = ParticleCurveMode.Curve; Constant = multiplier; ConstantMin = 0; Multiplier = multiplier; Curve = curve; CurveMin = null; }
        public ParticleValue(float multiplier, Curve min, Curve max) { Mode = ParticleCurveMode.TwoCurves; Constant = multiplier; ConstantMin = 0; Multiplier = multiplier; Curve = max; CurveMin = min; }
        public ParticleValue(Curve curve) : this(1, curve) { }
        public static implicit operator ParticleValue(float v) => new(v);
        public float ConstantMax => Constant;
        /// <summary>the value with its sign turned (in the mirrored frame: values along z and rotations about x and y)</summary>
        public ParticleValue Negated => Mode switch
        {
            ParticleCurveMode.Constant => new ParticleValue(-Constant),
            ParticleCurveMode.TwoConstants => new ParticleValue(-ConstantMin, -Constant),
            ParticleCurveMode.Curve => new ParticleValue(-Multiplier, Curve!),
            _ => new ParticleValue(-Multiplier, CurveMin!, Curve!),
        };

        public float Evaluate(float t, float lerp = 0.5f) => Mode switch
        {
            ParticleCurveMode.Constant => Constant,
            ParticleCurveMode.TwoConstants => ConstantMin + (Constant - ConstantMin) * lerp,
            ParticleCurveMode.Curve => (Curve?.Evaluate(t) ?? 0) * Multiplier,
            _ => ((CurveMin?.Evaluate(t) ?? 0) + ((Curve?.Evaluate(t) ?? 0) - (CurveMin?.Evaluate(t) ?? 0)) * lerp) * Multiplier,
        };

        internal ParticleCurve ToSchema()
        {
            var c = new ParticleCurve { mode = Mode, multiplier = Multiplier, constant = Constant, constant_min = ConstantMin };
            if (Curve != null) c.count = Particles.WriteKeys(ref c.keys0, Curve);
            if (CurveMin != null) c.count_min = Particles.WriteKeys(ref c.keys_min0, CurveMin);
            return c;
        }
        internal static ParticleValue From(in ParticleCurve c)
        {
            switch (c.mode)
            {
                case ParticleCurveMode.TwoConstants: return new ParticleValue(c.constant_min, c.constant);
                case ParticleCurveMode.Curve: return new ParticleValue(c.multiplier, Particles.ReadKeys(c.keys0, c.count));
                case ParticleCurveMode.TwoCurves: return new ParticleValue(c.multiplier, Particles.ReadKeys(c.keys_min0, c.count_min), Particles.ReadKeys(c.keys0, c.count));
                default: return new ParticleValue(c.constant);
            }
        }
    }

    /// <summary>One or two sRGB colours or gradients, or a random sample of a gradient. Alpha is linear.</summary>
    public readonly struct ParticleColor
    {
        public readonly ParticleGradientMode Mode;
        public readonly Color Constant, ConstantMin;
        public readonly Gradient? Gradient, GradientMin;
        public ParticleColor(Color c) { Mode = ParticleGradientMode.Color; Constant = c; ConstantMin = c; Gradient = null; GradientMin = null; }
        public ParticleColor(Color min, Color max) { Mode = ParticleGradientMode.TwoColors; Constant = max; ConstantMin = min; Gradient = null; GradientMin = null; }
        public ParticleColor(Gradient g) { Mode = ParticleGradientMode.Gradient; Constant = Color.White; ConstantMin = Color.White; Gradient = g; GradientMin = null; }
        public ParticleColor(Gradient min, Gradient max) { Mode = ParticleGradientMode.TwoGradients; Constant = Color.White; ConstantMin = Color.White; Gradient = max; GradientMin = min; }
        public static ParticleColor RandomOf(Gradient g) => new(ParticleGradientMode.RandomColor, g);
        private ParticleColor(ParticleGradientMode mode, Gradient g) { Mode = mode; Constant = Color.White; ConstantMin = Color.White; Gradient = g; GradientMin = null; }
        public static implicit operator ParticleColor(Color c) => new(c);
        public Color Color => Constant;
        public Color ColorMax => Constant;
        public Color ColorMin => ConstantMin;

        internal ParticleGradient ToSchema()
        {
            var g = new ParticleGradient { mode = Mode, color = Constant, color_min = ConstantMin };
            if (Gradient != null) g.gradient = Particles.WriteGradient(Gradient);
            if (GradientMin != null) g.gradient_min = Particles.WriteGradient(GradientMin);
            return g;
        }
        internal static ParticleColor From(in ParticleGradient g) => g.mode switch
        {
            ParticleGradientMode.TwoColors => new ParticleColor(g.color_min, g.color),
            ParticleGradientMode.Gradient => new ParticleColor(Particles.ReadGradient(g.gradient)),
            ParticleGradientMode.TwoGradients => new ParticleColor(Particles.ReadGradient(g.gradient_min), Particles.ReadGradient(g.gradient)),
            ParticleGradientMode.RandomColor => RandomOf(Particles.ReadGradient(g.gradient)),
            _ => new ParticleColor(g.color),
        };
    }

    /// <summary>One particle to emit; unset values take the emitter's start values, in the simulation space.</summary>
    public struct EmitParams
    {
        public Vec3 Position, Velocity;
        public float Size, Lifetime, Rotation;
        public Color Color;
        public bool ApplyShape;
        internal bool HasPosition, HasVelocity, HasSize, HasLifetime, HasColor, HasRotation;
        public Vec3 PositionValue { set { Position = value; HasPosition = true; } }
        public Vec3 VelocityValue { set { Velocity = value; HasVelocity = true; } }
        public float SizeValue { set { Size = value; HasSize = true; } }
        public float LifetimeValue { set { Lifetime = value; HasLifetime = true; } }
        /// <summary>Overrides the start colour with an sRGB colour and linear alpha.</summary>
        public Color ColorValue { set { Color = value; HasColor = true; } }
        public float RotationValue { set { Rotation = value; HasRotation = true; } }
        public float RotationDegrees { set { Rotation = value * (MathF.PI / 180f); HasRotation = true; } }
    }

    /// <summary>A burst of the emission module.</summary>
    public struct Burst
    {
        public float Time, Interval, Probability;
        public int MinCount, MaxCount, Cycles;
        public Burst(float time, int count) { Time = time; MinCount = count; MaxCount = count; Cycles = 1; Interval = 0.01f; Probability = 1; }
        public Burst(float time, int min, int max, int cycles = 1, float interval = 0.01f) { Time = time; MinCount = min; MaxCount = max; Cycles = cycles; Interval = interval; Probability = 1; }
    }

    /// <summary>A module accessor: the component of the emitter entity, made with its defaults on first write.</summary>
    public readonly struct ModuleRef<T> where T : unmanaged, IComponent
    {
        private readonly World _w;
        private readonly Entity _e;
        internal ModuleRef(World w, Entity e) { _w = w; _e = e; }
        internal ref T M => ref _w.GetOrAdd<T>(_e);
        internal World World => _w;
        internal Entity Entity => _e;
    }

    /// <summary>The main module, written through to the ParticleEmitter component.</summary>
    public readonly struct MainModule
    {
        private readonly ModuleRef<ParticleEmitter> _m;
        internal MainModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleEmitter P => ref _m.M;
        public bool PlayOnAwake { get => P.play_on_awake; set => P.play_on_awake = value; }
        public bool Loop { get => P.loop; set => P.loop = value; }
        public bool Prewarm { get => P.prewarm; set => P.prewarm = value; }
        public float Duration { get => P.duration; set => P.duration = value; }
        public ParticleValue StartDelay { get => new(P.start_delay, P.start_delay_max); set { P.start_delay = value.Mode == ParticleCurveMode.TwoConstants ? value.ConstantMin : value.Constant; P.start_delay_max = value.Constant; } }
        public ParticleValue StartLifetime { get => ParticleValue.From(P.start_lifetime); set => P.start_lifetime = value.ToSchema(); }
        public ParticleValue StartSpeed { get => ParticleValue.From(P.start_speed); set => P.start_speed = value.ToSchema(); }
        public bool StartSize3D { get => P.start_size_3d; set => P.start_size_3d = value; }
        public ParticleValue StartSize { get => ParticleValue.From(P.start_size); set => P.start_size = value.ToSchema(); }
        public ParticleValue StartSizeX { get => ParticleValue.From(P.start_size); set => P.start_size = value.ToSchema(); }
        public ParticleValue StartSizeY { get => ParticleValue.From(P.start_size_y); set => P.start_size_y = value.ToSchema(); }
        public ParticleValue StartSizeZ { get => ParticleValue.From(P.start_size_z); set => P.start_size_z = value.ToSchema(); }
        public bool StartRotation3D { get => P.start_rotation_3d; set => P.start_rotation_3d = value; }
        public ParticleValue StartRotation { get => ParticleValue.From(P.start_rotation); set => P.start_rotation = value.ToSchema(); }
        public ParticleValue StartRotationX { get => ParticleValue.From(P.start_rotation_x); set => P.start_rotation_x = value.ToSchema(); }
        public ParticleValue StartRotationY { get => ParticleValue.From(P.start_rotation_y); set => P.start_rotation_y = value.ToSchema(); }
        public ParticleValue StartRotationZ { get => ParticleValue.From(P.start_rotation); set => P.start_rotation = value.ToSchema(); }
        public float FlipRotation { get => P.flip_rotation; set => P.flip_rotation = value; }
        /// <summary>Use sRGB as in the picker. Convert a linear surface colour with Color.LinearToGamma().</summary>
        public ParticleColor StartColor { get => ParticleColor.From(P.start_color); set => P.start_color = value.ToSchema(); }
        public ParticleValue GravityModifier { get => ParticleValue.From(P.gravity_modifier); set => P.gravity_modifier = value.ToSchema(); }
        public float SimulationSpeed { get => P.simulation_speed; set => P.simulation_speed = value; }
        public ParticleSpace SimulationSpace { get => P.simulation_space; set => P.simulation_space = value; }
        public Entity CustomSimulationSpace { get => new Entity(P.custom_space.id); set => P.custom_space.id = value.Id; }
        public ParticleScaling ScalingMode { get => P.scaling_mode; set => P.scaling_mode = value; }
        public bool UseUnscaledTime { get => P.use_unscaled_time; set => P.use_unscaled_time = value; }
        public int MaxParticles { get => (int)P.max_particles; set => P.max_particles = (uint)Math.Max(0, value); }
        public ParticleStopAction StopAction { get => P.stop_action; set => P.stop_action = value; }
        public ParticleCulling CullingMode { get => P.culling; set => P.culling = value; }
        /// <summary>Auto uses the GPU at or above the profile threshold when supported and in budget. Emit works on either path. Living particles follow a switch.</summary>
        public ParticlePath SimulationPath { get => P.path; set => P.path = value; }
    }

    public readonly struct EmissionModule
    {
        private readonly ModuleRef<ParticleEmitter> _m;
        internal EmissionModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleEmitter P => ref _m.M;
        public bool Enabled { get => P.emission_enabled; set => P.emission_enabled = value; }
        public ParticleValue RateOverTime { get => ParticleValue.From(P.emission_rate); set => P.emission_rate = value.ToSchema(); }
        public float RateOverTimeMultiplier { get => P.emission_rate.mode == ParticleCurveMode.Constant ? P.emission_rate.constant : P.emission_rate.multiplier; set { if (P.emission_rate.mode == ParticleCurveMode.Constant) P.emission_rate.constant = value; else P.emission_rate.multiplier = value; } }
        public ParticleValue RateOverDistance { get => ParticleValue.From(P.emission_rate_distance); set => P.emission_rate_distance = value.ToSchema(); }
        public int BurstCount => _m.World.Has<ParticleEmitter>(_m.Entity) ? _m.World.GetBuffer<ParticleBurst>(_m.Entity, ParticleEmitter.burstsField).Length : 0;
        public void SetBursts(Burst[] bursts) => SetBursts(bursts, bursts.Length);
        public void SetBursts(Burst[] bursts, int count)
        {
            _m.World.GetOrAdd<ParticleEmitter>(_m.Entity);
            var into = _m.World.ResizeBuffer<ParticleBurst>(_m.Entity, ParticleEmitter.burstsField, count);
            for (int i = 0; i < count; ++i)
                into[i] = new ParticleBurst { time = bursts[i].Time, count_min = (uint)Math.Max(0, bursts[i].MinCount), count_max = (uint)Math.Max(0, bursts[i].MaxCount), cycles = (uint)Math.Max(0, bursts[i].Cycles), interval = bursts[i].Interval, probability = bursts[i].Probability };
        }
        public int GetBursts(Burst[] into)
        {
            if (!_m.World.Has<ParticleEmitter>(_m.Entity)) return 0;
            var all = _m.World.GetBuffer<ParticleBurst>(_m.Entity, ParticleEmitter.burstsField);
            int n = Math.Min(all.Length, into.Length);
            for (int i = 0; i < n; ++i) into[i] = new Burst(all[i].time, (int)all[i].count_min, (int)all[i].count_max, (int)all[i].cycles, all[i].interval) { Probability = all[i].probability };
            return n;
        }
    }

    public readonly struct ShapeModule
    {
        private readonly ModuleRef<ParticleShape> _m;
        internal ShapeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleShape P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleShapeKind ShapeType { get => P.kind; set => P.kind = value; }
        public float Radius { get => P.radius; set => P.radius = value; }
        public float RadiusThickness { get => P.radius_thickness; set => P.radius_thickness = value; }
        public float Angle { get => P.angle; set => P.angle = value; }
        public float Length { get => P.length; set => P.length = value; }
        public float Arc { get => P.arc; set => P.arc = value; }
        public ParticleArcMode ArcMode { get => P.arc_mode; set => P.arc_mode = value; }
        public float ArcSpread { get => P.arc_spread; set => P.arc_spread = value; }
        public float ArcSpeed { get => P.arc_speed; set => P.arc_speed = value; }
        public float DonutRadius { get => P.donut_radius; set => P.donut_radius = value; }
        public Vec3 BoxThickness { get => P.box_thickness; set => P.box_thickness = value; }
        public Vec3 Position { get => P.position; set => P.position = value; }
        public Vec3 Rotation { get => P.rotation; set => P.rotation = value; }
        public Vec3 Scale { get => P.scale; set => P.scale = value; }
        public bool AlignToDirection { get => P.align_to_direction; set => P.align_to_direction = value; }
        public float RandomDirectionAmount { get => P.randomize_direction; set => P.randomize_direction = value; }
        public float SphericalDirectionAmount { get => P.spherize_direction; set => P.spherize_direction = value; }
        public float RandomPositionAmount { get => P.randomize_position; set => P.randomize_position = value; }
    }

    public readonly struct VelocityOverLifetimeModule
    {
        private readonly ModuleRef<ParticleVelocity> _m;
        internal VelocityOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleVelocity P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleSpace Space { get => P.world_space ? ParticleSpace.World : ParticleSpace.Local; set => P.world_space = value == ParticleSpace.World; }
        public ParticleValue X { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public ParticleValue Y { get => ParticleValue.From(P.y); set => P.y = value.ToSchema(); }
        public ParticleValue Z { get => ParticleValue.From(P.z); set => P.z = value.ToSchema(); }
        public ParticleValue OrbitalX { get => ParticleValue.From(P.orbital_x); set => P.orbital_x = value.ToSchema(); }
        public ParticleValue OrbitalY { get => ParticleValue.From(P.orbital_y); set => P.orbital_y = value.ToSchema(); }
        public ParticleValue OrbitalZ { get => ParticleValue.From(P.orbital_z); set => P.orbital_z = value.ToSchema(); }
        public Vec3 OrbitalOffset { get => P.orbital_offset; set => P.orbital_offset = value; }
        public ParticleValue Radial { get => ParticleValue.From(P.radial); set => P.radial = value.ToSchema(); }
        public ParticleValue SpeedModifier { get => ParticleValue.From(P.speed_modifier); set => P.speed_modifier = value.ToSchema(); }
    }

    public readonly struct LimitVelocityOverLifetimeModule
    {
        private readonly ModuleRef<ParticleLimitVelocity> _m;
        internal LimitVelocityOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleLimitVelocity P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public bool SeparateAxes { get => P.separate_axes; set => P.separate_axes = value; }
        public ParticleValue Limit { get => ParticleValue.From(P.limit); set => P.limit = value.ToSchema(); }
        public ParticleValue LimitX { get => ParticleValue.From(P.limit); set => P.limit = value.ToSchema(); }
        public ParticleValue LimitY { get => ParticleValue.From(P.limit_y); set => P.limit_y = value.ToSchema(); }
        public ParticleValue LimitZ { get => ParticleValue.From(P.limit_z); set => P.limit_z = value.ToSchema(); }
        public float Dampen { get => P.dampen; set => P.dampen = value; }
        public ParticleValue Drag { get => ParticleValue.From(P.drag); set => P.drag = value.ToSchema(); }
        public bool MultiplyDragByParticleSize { get => P.multiply_drag_by_size; set => P.multiply_drag_by_size = value; }
        public bool MultiplyDragByParticleVelocity { get => P.multiply_drag_by_velocity; set => P.multiply_drag_by_velocity = value; }
    }

    public readonly struct InheritVelocityModule
    {
        private readonly ModuleRef<ParticleInheritVelocity> _m;
        internal InheritVelocityModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleInheritVelocity P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleInheritMode Mode { get => P.mode; set => P.mode = value; }
        public ParticleValue Curve { get => ParticleValue.From(P.multiplier); set => P.multiplier = value.ToSchema(); }
    }

    public readonly struct ForceOverLifetimeModule
    {
        private readonly ModuleRef<ParticleForce> _m;
        internal ForceOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleForce P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleSpace Space { get => P.world_space ? ParticleSpace.World : ParticleSpace.Local; set => P.world_space = value == ParticleSpace.World; }
        public bool Randomized { get => P.randomized; set => P.randomized = value; }
        public ParticleValue X { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public ParticleValue Y { get => ParticleValue.From(P.y); set => P.y = value.ToSchema(); }
        public ParticleValue Z { get => ParticleValue.From(P.z); set => P.z = value.ToSchema(); }
    }

    public readonly struct ColorOverLifetimeModule
    {
        private readonly ModuleRef<ParticleColorOverLifetime> _m;
        internal ColorOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleColorOverLifetime P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        /// <summary>The sRGB colour or gradient over life multiplies the start colour. Alpha is linear.</summary>
        public ParticleColor Color { get => ParticleColor.From(P.color); set => P.color = value.ToSchema(); }
    }

    public readonly struct ColorBySpeedModule
    {
        private readonly ModuleRef<ParticleColorBySpeed> _m;
        internal ColorBySpeedModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleColorBySpeed P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleColor Color { get => ParticleColor.From(P.color); set => P.color = value.ToSchema(); }
        public Vec2 Range { get => P.range; set => P.range = value; }
    }

    public readonly struct SizeOverLifetimeModule
    {
        private readonly ModuleRef<ParticleSizeOverLifetime> _m;
        internal SizeOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleSizeOverLifetime P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public bool SeparateAxes { get => P.separate_axes; set => P.separate_axes = value; }
        public ParticleValue Size { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public ParticleValue X { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public ParticleValue Y { get => ParticleValue.From(P.y); set => P.y = value.ToSchema(); }
        public ParticleValue Z { get => ParticleValue.From(P.z); set => P.z = value.ToSchema(); }
    }

    public readonly struct SizeBySpeedModule
    {
        private readonly ModuleRef<ParticleSizeBySpeed> _m;
        internal SizeBySpeedModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleSizeBySpeed P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public bool SeparateAxes { get => P.separate_axes; set => P.separate_axes = value; }
        public ParticleValue Size { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public Vec2 Range { get => P.range; set => P.range = value; }
    }

    public readonly struct RotationOverLifetimeModule
    {
        private readonly ModuleRef<ParticleRotationOverLifetime> _m;
        internal RotationOverLifetimeModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleRotationOverLifetime P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public bool SeparateAxes { get => P.separate_axes; set => P.separate_axes = value; }
        public ParticleValue X { get => ParticleValue.From(P.x); set => P.x = value.ToSchema(); }
        public ParticleValue Y { get => ParticleValue.From(P.y); set => P.y = value.ToSchema(); }
        public ParticleValue Z { get => ParticleValue.From(P.z); set => P.z = value.ToSchema(); }
    }

    public readonly struct RotationBySpeedModule
    {
        private readonly ModuleRef<ParticleRotationBySpeed> _m;
        internal RotationBySpeedModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleRotationBySpeed P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleValue Z { get => ParticleValue.From(P.z); set => P.z = value.ToSchema(); }
        public Vec2 Range { get => P.range; set => P.range = value; }
    }

    public readonly struct NoiseModule
    {
        private readonly ModuleRef<ParticleNoise> _m;
        internal NoiseModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleNoise P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public bool SeparateAxes { get => P.separate_axes; set => P.separate_axes = value; }
        public ParticleValue Strength { get => ParticleValue.From(P.strength); set => P.strength = value.ToSchema(); }
        public float Frequency { get => P.frequency; set => P.frequency = value; }
        public ParticleValue ScrollSpeed { get => ParticleValue.From(P.scroll_speed); set => P.scroll_speed = value.ToSchema(); }
        public bool Damping { get => P.damping; set => P.damping = value; }
        public int OctaveCount { get => (int)P.octaves; set => P.octaves = (uint)Math.Clamp(value, 1, 4); }
        public float OctaveMultiplier { get => P.octave_multiplier; set => P.octave_multiplier = value; }
        public float OctaveScale { get => P.octave_scale; set => P.octave_scale = value; }
        public ParticleValue PositionAmount { get => ParticleValue.From(P.position_amount); set => P.position_amount = value.ToSchema(); }
        public ParticleValue RotationAmount { get => ParticleValue.From(P.rotation_amount); set => P.rotation_amount = value.ToSchema(); }
        public ParticleValue SizeAmount { get => ParticleValue.From(P.size_amount); set => P.size_amount = value.ToSchema(); }
    }

    public readonly struct CollisionModule
    {
        private readonly ModuleRef<ParticleCollision> _m;
        internal CollisionModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleCollision P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleCollisionKind Type { get => P.kind; set => P.kind = value; }
        public ParticleValue Dampen { get => ParticleValue.From(P.dampen); set => P.dampen = value.ToSchema(); }
        public ParticleValue Bounce { get => ParticleValue.From(P.bounce); set => P.bounce = value.ToSchema(); }
        public ParticleValue LifetimeLoss { get => ParticleValue.From(P.lifetime_loss); set => P.lifetime_loss = value.ToSchema(); }
        public float MinKillSpeed { get => P.min_kill_speed; set => P.min_kill_speed = value; }
        public float MaxKillSpeed { get => P.max_kill_speed; set => P.max_kill_speed = value; }
        public float RadiusScale { get => P.radius_scale; set => P.radius_scale = value; }
        public uint CollidesWith { get => P.collides_with; set => P.collides_with = value; }
        public bool SendCollisionMessages { get => P.send_collision_messages; set => P.send_collision_messages = value; }
        public int PlaneCount => _m.World.Has<ParticleCollision>(_m.Entity) ? _m.World.GetBuffer<EntityRef>(_m.Entity, ParticleCollision.planesField).Length : 0;
        public void SetPlane(int index, Entity plane)
        {
            _m.World.GetOrAdd<ParticleCollision>(_m.Entity);
            int n = Math.Max(PlaneCount, index + 1);
            var planes = _m.World.ResizeBuffer<EntityRef>(_m.Entity, ParticleCollision.planesField, n);
            planes[index] = new EntityRef { id = plane.Id };
        }
        public Entity GetPlane(int index) => index < PlaneCount ? new Entity(_m.World.GetBuffer<EntityRef>(_m.Entity, ParticleCollision.planesField)[index].id) : default;
    }

    // JAGE's: a decal where a particle hits a collider (the CPU path), pooled per world within the profile's max_decals.
    public readonly struct CollisionDecalModule
    {
        private readonly ModuleRef<ParticleCollisionDecal> _m;
        internal CollisionDecalModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleCollisionDecal P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public Material? Material { get => Rendering.Material.Of(P.material.id); set => P.material.id = value?.Id ?? 0; }
        public ParticleDecalLook Look { get => P.look; set => P.look = value; }
        public ParticleValue Size { get => ParticleValue.From(P.size); set => P.size = value.ToSchema(); }
        public float Depth { get => P.depth; set => P.depth = value; }
        public float Lifetime { get => P.lifetime; set => P.lifetime = value; }
        public float Fade { get => P.fade; set => P.fade = value; }
        public float Opacity { get => P.opacity; set => P.opacity = value; }
        public float Probability { get => P.probability; set => P.probability = value; }
        public float MinSpeed { get => P.min_speed; set => P.min_speed = value; }
        public float DrawDistance { get => P.draw_distance; set => P.draw_distance = value; }
    }

    public readonly struct SubEmittersModule
    {
        private readonly ModuleRef<ParticleSubEmitters> _m;
        internal SubEmittersModule(World w, Entity e) { _m = new(w, e); }
        public bool Enabled => SubEmittersCount > 0;
        public int SubEmittersCount => _m.World.Has<ParticleSubEmitters>(_m.Entity) ? _m.World.GetBuffer<ParticleSubEmitter>(_m.Entity, ParticleSubEmitters.emittersField).Length : 0;
        public void AddSubEmitter(Entity emitter, ParticleSubEmitterType type, uint inherit, float probability = 1)
        {
            _m.World.GetOrAdd<ParticleSubEmitters>(_m.Entity);
            int n = SubEmittersCount;
            var list = _m.World.ResizeBuffer<ParticleSubEmitter>(_m.Entity, ParticleSubEmitters.emittersField, n + 1);
            list[n] = new ParticleSubEmitter { emitter = new EntityRef { id = emitter.Id }, type = type, inherit = inherit, probability = probability };
        }
        public void RemoveSubEmitter(int index)
        {
            int n = SubEmittersCount;
            if (index < 0 || index >= n) return;
            var list = _m.World.GetBuffer<ParticleSubEmitter>(_m.Entity, ParticleSubEmitters.emittersField);
            for (int i = index; i + 1 < n; ++i) list[i] = list[i + 1];
            _m.World.ResizeBuffer<ParticleSubEmitter>(_m.Entity, ParticleSubEmitters.emittersField, n - 1);
        }
        public Entity GetSubEmitterSystem(int index) => index < SubEmittersCount ? new Entity(_m.World.GetBuffer<ParticleSubEmitter>(_m.Entity, ParticleSubEmitters.emittersField)[index].emitter.id) : default;
    }

    public readonly struct TextureSheetAnimationModule
    {
        private readonly ModuleRef<ParticleTextureSheet> _m;
        internal TextureSheetAnimationModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleTextureSheet P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public int NumTilesX { get => (int)P.tiles_x; set => P.tiles_x = (uint)Math.Max(1, value); }
        public int NumTilesY { get => (int)P.tiles_y; set => P.tiles_y = (uint)Math.Max(1, value); }
        public ParticleSheetAnimation Animation { get => P.animation; set => P.animation = value; }
        public ParticleSheetRowMode RowMode { get => P.row_mode; set => P.row_mode = value; }
        public int RowIndex { get => (int)P.row_index; set => P.row_index = (uint)Math.Max(0, value); }
        public ParticleValue FrameOverTime { get => ParticleValue.From(P.frame_over_time); set => P.frame_over_time = value.ToSchema(); }
        public ParticleValue StartFrame { get => ParticleValue.From(P.start_frame); set => P.start_frame = value.ToSchema(); }
        public int CycleCount { get => (int)P.cycle_count; set => P.cycle_count = value; }
        public ParticleSheetTimeMode TimeMode { get => P.time_mode; set => P.time_mode = value; }
        public float Fps { get => P.fps; set => P.fps = value; }
        public float FlipU { get => P.flip_u; set => P.flip_u = value; }
        public float FlipV { get => P.flip_v; set => P.flip_v = value; }
    }

    public readonly struct TrailModule
    {
        private readonly ModuleRef<ParticleTrails> _m;
        internal TrailModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleTrails P => ref _m.M;
        public bool Enabled { get => P.enabled; set => P.enabled = value; }
        public ParticleTrailMode Mode { get => P.mode; set => P.mode = value; }
        public float Ratio { get => P.ratio; set => P.ratio = value; }
        public ParticleValue Lifetime { get => ParticleValue.From(P.lifetime); set => P.lifetime = value.ToSchema(); }
        public float MinVertexDistance { get => P.min_vertex_distance; set => P.min_vertex_distance = value; }
        public bool WorldSpace { get => P.world_space; set => P.world_space = value; }
        public bool DieWithParticles { get => P.die_with_particles; set => P.die_with_particles = value; }
        public ParticleTrailTexture TextureMode { get => P.texture_mode; set => P.texture_mode = value; }
        public bool SizeAffectsWidth { get => P.size_affects_width; set => P.size_affects_width = value; }
        public bool SizeAffectsLifetime { get => P.size_affects_lifetime; set => P.size_affects_lifetime = value; }
        public bool InheritParticleColor { get => P.inherit_particle_color; set => P.inherit_particle_color = value; }
        public ParticleColor ColorOverLifetime { get => ParticleColor.From(P.color_over_lifetime); set => P.color_over_lifetime = value.ToSchema(); }
        public ParticleValue WidthOverTrail { get => ParticleValue.From(P.width_over_trail); set => P.width_over_trail = value.ToSchema(); }
        public ParticleColor ColorOverTrail { get => ParticleColor.From(P.color_over_trail); set => P.color_over_trail = value.ToSchema(); }
        public int RibbonCount { get => (int)P.ribbon_count; set => P.ribbon_count = (uint)Math.Max(1, value); }
    }

    /// <summary>How the particles draw.</summary>
    public readonly struct ParticleRendererModule
    {
        private readonly ModuleRef<ParticleRenderer> _m;
        internal ParticleRendererModule(World w, Entity e) { _m = new(w, e); }
        private ref ParticleRenderer P => ref _m.M;
        public Material? Material { get => Rendering.Material.Of(P.material.id); set => P.material.id = value?.Id ?? 0; }
        public Material? TrailMaterial { get => Rendering.Material.Of(P.trail_material.id); set => P.trail_material.id = value?.Id ?? 0; }
        public ParticleRenderMode RenderMode { get => P.render_mode; set => P.render_mode = value; }
        public ulong Mesh { get => P.mesh.id; set => P.mesh.id = value; }
        public ParticleSort SortMode { get => P.sort_mode; set => P.sort_mode = value; }
        public float SortingFudge { get => P.sorting_fudge; set => P.sorting_fudge = value; }
        public float MinParticleSize { get => P.min_particle_size; set => P.min_particle_size = value; }
        public float MaxParticleSize { get => P.max_particle_size; set => P.max_particle_size = value; }
        public float LengthScale { get => P.length_scale; set => P.length_scale = value; }
        public float VelocityScale { get => P.velocity_scale; set => P.velocity_scale = value; }
        public float CameraVelocityScale { get => P.camera_velocity_scale; set => P.camera_velocity_scale = value; }
        public ParticleAlignment Alignment { get => P.alignment; set => P.alignment = value; }
        public Vec3 Pivot { get => P.pivot; set => P.pivot = value; }
        public Vec3 Flip { get => P.flip; set => P.flip = value; }
        public bool AllowRoll { get => P.allow_roll; set => P.allow_roll = value; }
        public uint Layers { get => P.layers; set => P.layers = value; }
        /// <summary>without a material: the built-in sprite, its blend, the fade into the scene behind in metres and the scale of the colour</summary>
        public ParticleSprite Sprite { get => P.sprite; set => P.sprite = value; }
        public ParticleBlend Blend { get => P.blend; set => P.blend = value; }
        public float SoftDistance { get => P.soft_distance; set => P.soft_distance = value; }
        public float Brightness { get => P.brightness; set => P.brightness = value; }
    }

    /// <summary>Particle systems (chapter 31): the modules are the emitter entity's components, the VFX system plays, simulates and draws them.</summary>
    public static unsafe class Particles
    {
        public static MainModule Main(World w, Entity e) => new(w, e);
        public static EmissionModule Emission(World w, Entity e) => new(w, e);
        public static ShapeModule Shape(World w, Entity e) => new(w, e);
        public static VelocityOverLifetimeModule VelocityOverLifetime(World w, Entity e) => new(w, e);
        public static LimitVelocityOverLifetimeModule LimitVelocityOverLifetime(World w, Entity e) => new(w, e);
        public static InheritVelocityModule InheritVelocity(World w, Entity e) => new(w, e);
        public static ForceOverLifetimeModule ForceOverLifetime(World w, Entity e) => new(w, e);
        public static ColorOverLifetimeModule ColorOverLifetime(World w, Entity e) => new(w, e);
        public static ColorBySpeedModule ColorBySpeed(World w, Entity e) => new(w, e);
        public static SizeOverLifetimeModule SizeOverLifetime(World w, Entity e) => new(w, e);
        public static SizeBySpeedModule SizeBySpeed(World w, Entity e) => new(w, e);
        public static RotationOverLifetimeModule RotationOverLifetime(World w, Entity e) => new(w, e);
        public static RotationBySpeedModule RotationBySpeed(World w, Entity e) => new(w, e);
        public static NoiseModule Noise(World w, Entity e) => new(w, e);
        public static CollisionModule Collision(World w, Entity e) => new(w, e);
        public static CollisionDecalModule CollisionDecals(World w, Entity e) => new(w, e);
        public static SubEmittersModule SubEmitters(World w, Entity e) => new(w, e);
        public static TextureSheetAnimationModule TextureSheetAnimation(World w, Entity e) => new(w, e);
        public static TrailModule Trails(World w, Entity e) => new(w, e);
        public static ParticleRendererModule Renderer(World w, Entity e) => new(w, e);

        private static bool Control(World w, Entity e, uint op, bool withChildren, float seconds = 0) => Engine.Attached && w.Has<ParticleEmitter>(e) && Engine.Api->particles_control(w.Checked, e.Id, op, withChildren ? 1u : 0u, seconds) != 0;

        public static void Play(World w, Entity e, bool withChildren = true)
        {
            w.GetOrAdd<ParticleEmitter>(e);
            if (!Control(w, e, 0, withChildren)) w.Get<ParticleEmitter>(e).playing = true;
        }
        public static void Stop(World w, Entity e, bool withChildren = true, StopBehaviour behaviour = StopBehaviour.StopEmitting)
        {
            if (!w.Has<ParticleEmitter>(e)) { if (withChildren) foreach (var child in w.GetChildren(e)) Stop(w, child, true, behaviour); return; }
            if (Control(w, e, behaviour == StopBehaviour.StopEmittingAndClear ? 2u : 1u, withChildren)) return;
            w.Get<ParticleEmitter>(e).playing = false;
            if (behaviour == StopBehaviour.StopEmittingAndClear && w.Has<ParticleData>(e)) w.ResizeBuffer<Particle>(e, ParticleData.particlesField, 0);
            if (withChildren) foreach (var child in w.GetChildren(e)) Stop(w, child, true, behaviour);
        }
        public static void Pause(World w, Entity e, bool withChildren = true) => Control(w, e, 4, withChildren);
        public static void Clear(World w, Entity e, bool withChildren = true)
        {
            if (!Control(w, e, 3, withChildren) && w.Has<ParticleData>(e)) w.ResizeBuffer<Particle>(e, ParticleData.particlesField, 0);
        }
        public static void Simulate(World w, Entity e, float seconds, bool withChildren = true, bool restart = true) => Control(w, e, restart ? 5u : 6u, withChildren, seconds);

        // The world's collision decals: on or off at run time (off empties the pool), clearing, and how many are alive.
        public static void SetCollisionDecals(World w, bool on) { if (Engine.Attached) Engine.Api->particles_control(w.Checked, 0, on ? 8u : 7u, 0, 0); }
        public static void ClearCollisionDecals(World w) { if (Engine.Attached) Engine.Api->particles_control(w.Checked, 0, 9u, 0, 0); }
        public static int CollisionDecalCount(World w) => Engine.Attached ? Engine.Api->particles_control(w.Checked, 0, 10u, 0, 0) : 0;

        // The state queries below read the drawing (presentation): refused in simulation code by JAGE0009 and in a step at run time.
        private static bool State(World w, Entity e, float* s) => Engine.Attached && w.Has<ParticleEmitter>(e) && Engine.Api->particles_state(w.Checked, e.Id, s) != 0;
        public static bool IsPlaying(World w, Entity e) { float* s = stackalloc float[8]; return State(w, e, s) ? s[5] != 0 && s[4] == 0 : w.Has<ParticleEmitter>(e) && w.Read<ParticleEmitter>(e).playing; }
        public static bool IsEmitting(World w, Entity e) { float* s = stackalloc float[8]; return State(w, e, s) && s[3] != 0; }
        public static bool IsPaused(World w, Entity e) { float* s = stackalloc float[8]; return State(w, e, s) && s[4] != 0; }
        public static bool IsStopped(World w, Entity e) => !IsPlaying(w, e) && !IsPaused(w, e);
        public static bool IsAlive(World w, Entity e) => IsEmitting(w, e) || Count(w, e) > 0;
        public static float Time(World w, Entity e) { float* s = stackalloc float[8]; return State(w, e, s) ? s[0] : 0; }
        public static uint RandomSeed(World w, Entity e) { float* s = stackalloc float[8]; return State(w, e, s) ? BitConverter.SingleToUInt32Bits(s[7]) : (w.Has<ParticleEmitter>(e) ? w.Read<ParticleEmitter>(e).seed : 0); }
        public static void SetRandomSeed(World w, Entity e, uint seed) { ref var p = ref w.GetOrAdd<ParticleEmitter>(e); p.seed = seed; p.auto_random_seed = false; }
        public static bool UseAutoRandomSeed(World w, Entity e) => w.Has<ParticleEmitter>(e) && w.Read<ParticleEmitter>(e).auto_random_seed;
        public static void SetUseAutoRandomSeed(World w, Entity e, bool on) => w.GetOrAdd<ParticleEmitter>(e).auto_random_seed = on;

        public static int Count(World w, Entity e)
        {
            float* s = stackalloc float[8];
            if (Engine.Attached) return State(w, e, s) ? (int)s[2] : 0;
            return w.Has<ParticleData>(e) ? w.GetBuffer<Particle>(e, ParticleData.particlesField).Length : 0;
        }

        // The stop count (chapter 31, "Stop actions"): gameplay state, the same on every machine; read it in simulation code.
        private static bool Stop(World w, Entity e, long* s) => Engine.Attached && w.Has<ParticleEmitter>(e) && Engine.Api->particles_stop(w.Checked, e.Id, s) != 0;
        /// <summary>True once the stop action fired, and for a system with a stop count that never started.</summary>
        public static bool IsFinished(World w, Entity e) { long* s = stackalloc long[3]; return Stop(w, e, s) && s[0] != 0; }
        /// <summary>The count's ticks to the stop action in 1/65536 base steps: 0 once fired, -1 without a running count.</summary>
        public static long StopTicksRemaining(World w, Entity e) { long* s = stackalloc long[3]; return Stop(w, e, s) ? s[1] : -1; }
        /// <summary>The same in game seconds: the ticks over 65536 times the base rate; -1 without a running count.</summary>
        public static double StopSecondsRemaining(World w, Entity e)
        {
            long* s = stackalloc long[3];
            if (!Stop(w, e, s) || s[1] < 0 || s[2] <= 0) return -1;
            return s[1] / (65536.0 * s[2]);
        }

        /// <summary>Emit on either path this frame. Returns the number that fit. Unset values use the emitter's start values and ApplyShape includes its shape.</summary>
        public static int Emit(World w, Entity e, EmitParams p, int count = 1)
        {
            w.GetOrAdd<ParticleEmitter>(e);
            if (count <= 0) return 0;
            uint flags = (p.HasPosition ? 1u : 0) | (p.HasVelocity ? 2u : 0) | (p.HasSize ? 4u : 0) | (p.HasLifetime ? 8u : 0) | (p.HasColor ? 16u : 0) | (p.HasRotation ? 32u : 0) | (p.ApplyShape ? 64u : 0);
            float* v = stackalloc float[13] { p.Position.x, p.Position.y, p.Position.z, p.Velocity.x, p.Velocity.y, p.Velocity.z, p.Size, p.Lifetime, p.Color.r, p.Color.g, p.Color.b, p.Color.a, p.Rotation };
            if (Engine.Attached) return (int)Engine.Api->particles_emit(w.Checked, e.Id, v, flags, (uint)count);
            // without the engine's VFX system: the particle as given, the emitter's constant start values for the rest
            ref ParticleEmitter em = ref w.GetOrAdd<ParticleEmitter>(e);
            var made = new Particle
            {
                position = p.HasPosition ? p.Position : default,
                velocity = p.HasVelocity ? p.Velocity : new Vec3(0, em.start_speed.constant, 0),
                size = p.HasSize ? p.Size : em.start_size.constant,
                size_axes = new Vec3(1, 1, 1),
                lifetime = p.HasLifetime ? p.Lifetime : em.start_lifetime.constant,
                remaining = p.HasLifetime ? p.Lifetime : em.start_lifetime.constant,
                color = p.HasColor ? p.Color : em.start_color.color,
            };
            uint max = em.max_particles;
            w.GetOrAdd<ParticleData>(e);
            int have = w.GetBuffer<Particle>(e, ParticleData.particlesField).Length;
            int add = (int)Math.Min((long)count, Math.Max(0, (long)max - have));
            var all = w.ResizeBuffer<Particle>(e, ParticleData.particlesField, have + add);
            for (int i = have; i < all.Length; ++i) all[i] = made;
            return add;
        }

        /// <summary>Emit with the emitter's start values and shape on either path. Returns the number that fit.</summary>
        public static int Emit(World w, Entity e, int count) => Emit(w, e, new EmitParams { ApplyShape = true }, count);

        /// <summary>The emitter's bursts now and its child emitters' (a water splash): speed scales the throw, size the body that fell in</summary>
        public static void Burst(World w, Entity e, float speed = 1, float size = 1, bool withChildren = true)
        {
            if (!w.Has<ParticleEmitter>(e)) return;
            if (Engine.Attached)
            {
                float* v = stackalloc float[15];
                for (int i = 0; i < 13; ++i) v[i] = 0;
                v[13] = speed; v[14] = size;
                Engine.Api->particles_emit(w.Checked, e.Id, v, 128u | (withChildren ? 256u : 0u), 0);
                return;
            }
            // without the engine's VFX system: the bursts' largest counts, unscaled
            int count = 0;
            foreach (var b in w.GetBuffer<ParticleBurst>(e, ParticleEmitter.burstsField)) count += (int)Math.Max(b.count_min, b.count_max);
            Emit(w, e, count);
            if (withChildren) foreach (var child in w.GetChildren(e)) Burst(w, child, speed, size, true);
        }

        /// <summary>The bursts of an effect at a point of a surface, its +y turned onto the normal, and its child emitters' (an impact); the emitter itself stays where it is</summary>
        public static void BurstAt(World w, Entity e, Vec3 position, Vec3 normal, float speed = 1, float size = 1)
        {
            if (!w.Has<ParticleEmitter>(e)) return;
            if (!Engine.Attached) { Burst(w, e, speed, size); return; }
            float* v = stackalloc float[15] { position.x, position.y, position.z, normal.x, normal.y, normal.z, 0, 0, 0, 0, 0, 0, 0, speed, size };
            Engine.Api->particles_emit(w.Checked, e.Id, v, 128u | 1u, 0);
        }

        public static int GetParticles(World w, Entity e, Particle[] into) => GetParticles(w, e, into, into.Length);
        public static int GetParticles(World w, Entity e, Particle[] into, int size, int offset = 0)
        {
            float* s = stackalloc float[8];
            if (Engine.Attached && !State(w, e, s)) return 0;
            if (!w.Has<ParticleData>(e)) return 0;
            var all = w.GetBuffer<Particle>(e, ParticleData.particlesField);
            int n = Math.Max(0, Math.Min(Math.Min(all.Length - offset, size), into.Length));
            if (n > 0) all.Slice(offset, n).CopyTo(into);
            return n;
        }

        /// <summary>SetParticles: the system holds exactly these particles from now on (start values for any left unset)</summary>
        public static void SetParticles(World w, Entity e, Particle[] from, int count, int offset = 0)
        {
            // with the engine its step adds the particle components: a script makes no structural change at frame time
            if (Engine.Attached && !(w.Has<ParticleData>(e) && w.Has<ParticleState>(e)))
            {
                Jage.Log.Warning("vfx", "Particles.SetParticles: the emitter has no particle components until the next step; nothing written");
                return;
            }
            w.GetOrAdd<ParticleData>(e);
            ref ParticleState state = ref w.GetOrAdd<ParticleState>(e);
            int n = Math.Max(0, Math.Min(count, from.Length));
            var all = w.ResizeBuffer<Particle>(e, ParticleData.particlesField, offset + n);
            bool ordered = true;
            for (int i = 0; i < n; ++i)
            {
                var p = from[i];
                if (p.size_axes.x == 0 && p.size_axes.y == 0 && p.size_axes.z == 0) p.size_axes = new Vec3(1, 1, 1);
                if (p.lifetime <= 0) p.lifetime = 1;
                // a particle the script made keeps no id of the system's: it gets the next one, as an emitted particle would
                if (p.id == 0 || p.id > state.serial) p.id = ++state.serial;
                all[offset + i] = p;
                if (offset + i > 0 && all[offset + i - 1].id > p.id) ordered = false;
            }
            // the system keeps its particles in id order (oldest first): trails follow them by id
            if (!ordered) all.Sort((a, b) => a.id.CompareTo(b.id));
        }

        // ---- the curve kinds of the schema: keys written into the fixed key arrays, thinned to the six the curve holds ----
        internal const int MaxKeys = 6, MaxGradientKeys = 8;
        internal static byte WriteKeys(ref CurveKey first, Curve curve)
        {
            var keys = Thin(curve.Keys, MaxKeys);
            for (int i = 0; i < keys.Count; ++i) System.Runtime.CompilerServices.Unsafe.Add(ref first, i) = keys[i];
            return (byte)keys.Count;
        }
        internal static Curve ReadKeys(CurveKey first, byte count)
        {
            var c = new Curve();
            ref CurveKey k = ref first;
            for (int i = 0; i < Math.Min((int)count, MaxKeys); ++i) c.Keys.Add(System.Runtime.CompilerServices.Unsafe.Add(ref k, i));
            return c;
        }
        // a curve with more keys than the schema holds keeps its ends and the keys whose removal changes it most
        internal static List<CurveKey> Thin(List<CurveKey> keys, int max)
        {
            var list = new List<CurveKey>(keys);
            while (list.Count > max)
            {
                int best = 1;
                float least = float.MaxValue;
                for (int i = 1; i + 1 < list.Count; ++i)
                {
                    var without = new Curve();
                    for (int j = 0; j < list.Count; ++j) if (j != i) without.Keys.Add(list[j]);
                    float err = MathF.Abs(without.Evaluate(list[i].time) - list[i].value);
                    if (err < least) { least = err; best = i; }
                }
                list.RemoveAt(best);
            }
            return list;
        }
        internal static ParticleGradientKeys WriteGradient(Gradient g)
        {
            var k = new ParticleGradientKeys { stepped = g.Stepped };
            int nc = Math.Min(g.ColorKeys.Count, MaxGradientKeys), na = Math.Min(g.AlphaKeys.Count, MaxGradientKeys);
            for (int i = 0; i < nc; ++i) System.Runtime.CompilerServices.Unsafe.Add(ref k.colors0, i) = g.ColorKeys[i];
            for (int i = 0; i < na; ++i) System.Runtime.CompilerServices.Unsafe.Add(ref k.alphas0, i) = new ParticleAlphaKey { time = g.AlphaKeys[i].time, alpha = g.AlphaKeys[i].color.a };
            k.color_count = (byte)nc;
            k.alpha_count = (byte)na;
            return k;
        }
        internal static Gradient ReadGradient(ParticleGradientKeys k)
        {
            var g = new Gradient { Stepped = k.stepped };
            var colors = new ColorKey[Math.Min((int)k.color_count, MaxGradientKeys)];
            var alphas = new ColorKey[Math.Min((int)k.alpha_count, MaxGradientKeys)];
            for (int i = 0; i < colors.Length; ++i) colors[i] = System.Runtime.CompilerServices.Unsafe.Add(ref k.colors0, i);
            for (int i = 0; i < alphas.Length; ++i) { var a = System.Runtime.CompilerServices.Unsafe.Add(ref k.alphas0, i); alphas[i] = Gradient.AlphaAt(a.alpha, a.time); }
            g.SetKeys(colors, alphas);
            return g;
        }
    }
}

namespace Jage.Components
{
    public partial struct Particle
    {
        public float StartLifetime { readonly get => lifetime; set { lifetime = value; if (remaining > value) remaining = value; } }
        public float RotationDegrees { readonly get => rotation.z * (180f / MathF.PI); set => rotation.z = value * (MathF.PI / 180f); }
    }
}

namespace Jage.Rendering
{
    /// <summary>A LOD group's level as code builds it: its screen height, fade width and the renderer entities that draw in it.</summary>
    public struct LodLevelSetup
    {
        public float ScreenHeight, FadeWidth;
        public Entity[] Renderers;
        public LodLevelSetup(float screenHeight, Entity[] renderers) { ScreenHeight = screenHeight; FadeWidth = 0; Renderers = renderers; }
        public float FadeWidthValue { set => FadeWidth = value; }
    }

    public enum LodFade : byte { None, CrossFade }

    /// <summary>LOD groups (chapter 15, "LOD groups"): the group entity's LodGroup and the LodMember of each renderer.</summary>
    public static class LodGroups
    {
        public static ref LodGroup Group(World w, Entity e) => ref w.GetOrAdd<LodGroup>(e);
        public static void SetFade(World w, Entity e, LodFade fade) => w.GetOrAdd<LodGroup>(e).cross_fade = fade == LodFade.CrossFade;
        public static LodFade Fade(World w, Entity e) => w.Has<LodGroup>(e) && w.Read<LodGroup>(e).cross_fade ? LodFade.CrossFade : LodFade.None;

        public static void SetLevels(World w, Entity group, LodLevelSetup[] levels)
        {
            w.GetOrAdd<LodGroup>(group);
            var into = w.ResizeBuffer<LodLevel>(group, LodGroup.levelsField, levels.Length);
            for (int i = 0; i < levels.Length; ++i)
            {
                into[i] = new LodLevel { screen_height = levels[i].ScreenHeight, fade_width = levels[i].FadeWidth };
                foreach (var r in levels[i].Renderers ?? Array.Empty<Entity>()) w.Set(r, new LodMember { group = group, level = (uint)i });
            }
        }

        public static LodLevelSetup[] Levels(World w, Entity group)
        {
            if (!w.Has<LodGroup>(group)) return Array.Empty<LodLevelSetup>();
            var levels = w.GetBuffer<LodLevel>(group, LodGroup.levelsField);
            var members = new List<Entity>[levels.Length];
            for (int i = 0; i < members.Length; ++i) members[i] = new List<Entity>();
            using (var q = w.Query().With<LodMember>().Build())
                foreach (var e in q.CollectEntities(Allocator.Temp))
                {
                    var m = w.Read<LodMember>(e);
                    if (m.group.id == group.Id && m.level < members.Length) members[m.level].Add(e);
                }
            var r = new LodLevelSetup[levels.Length];
            for (int i = 0; i < r.Length; ++i) r[i] = new LodLevelSetup(levels[i].screen_height, members[i].ToArray()) { FadeWidth = levels[i].fade_width };
            return r;
        }
    }
}
