// source: own, manual 22 "Graph effects"
using System;
using Jage.Components;
using Modules = Jage.Particles.Particles;

namespace Jage
{
    /// <summary>Exposed properties and playback of a graph effect on an entity. Cache PropertyId for repeated calls.</summary>
    /// <remarks>Graph colours and gradients use linear RGB and alpha. Convert an sRGB picker colour with Color.GammaToLinear().</remarks>
    public static unsafe class ParticleGraphs
    {
        public static ulong PropertyId(string name) => Engine.Attached ? EngineMemory.Intern(name).hash : 0;
        private static int Access(World w, Entity e, ulong id, uint op, uint type, void* data, uint bytes) =>
            Engine.Attached && id != 0 ? Engine.Api->graph_property(w.Checked, e.Id, id, op, type, data, bytes) : 0;
        public static bool HasProperty(World w, Entity e, ulong id) => Access(w, e, id, 0, 0, null, 0) != 0;
        public static bool HasProperty(World w, Entity e, string name) => HasProperty(w, e, PropertyId(name));
        public static bool ResetProperty(World w, Entity e, ulong id) => Access(w, e, id, 3, 0, null, 0) != 0;
        public static bool ResetProperty(World w, Entity e, string name) => ResetProperty(w, e, PropertyId(name));

        private static bool Set(World w, Entity e, ulong id, uint type, uint count, double a, double b = 0, double c = 0, double d = 0)
        {
            double* v = stackalloc double[4] { a, b, c, d };
            return Access(w, e, id, 2, type, v, count * 8) != 0;
        }

        public static bool SetFloat(World w, Entity e, string name, float value) => SetFloat(w, e, PropertyId(name), value);
        public static float GetFloat(World w, Entity e, string name) => GetFloat(w, e, PropertyId(name));
        public static bool SetFloat(World w, Entity e, ulong id, float value) => Set(w, e, id, 0, 1, value);
        public static float GetFloat(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[1];
            return Access(w, e, id, 1, 0, v, 8) != 0 ? (float)v[0] : default;
        }

        public static bool SetInt(World w, Entity e, string name, int value) => SetInt(w, e, PropertyId(name), value);
        public static int GetInt(World w, Entity e, string name) => GetInt(w, e, PropertyId(name));
        public static bool SetInt(World w, Entity e, ulong id, int value) => Set(w, e, id, 1, 1, value);
        public static int GetInt(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[1];
            return Access(w, e, id, 1, 1, v, 8) != 0 ? (int)v[0] : default;
        }

        public static bool SetUInt(World w, Entity e, string name, uint value) => SetUInt(w, e, PropertyId(name), value);
        public static uint GetUInt(World w, Entity e, string name) => GetUInt(w, e, PropertyId(name));
        public static bool SetUInt(World w, Entity e, ulong id, uint value) => Set(w, e, id, 2, 1, value);
        public static uint GetUInt(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[1];
            return Access(w, e, id, 1, 2, v, 8) != 0 ? (uint)v[0] : default;
        }

        public static bool SetBool(World w, Entity e, string name, bool value) => SetBool(w, e, PropertyId(name), value);
        public static bool GetBool(World w, Entity e, string name) => GetBool(w, e, PropertyId(name));
        public static bool SetBool(World w, Entity e, ulong id, bool value) => Set(w, e, id, 3, 1, value ? 1 : 0);
        public static bool GetBool(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[1];
            return Access(w, e, id, 1, 3, v, 8) != 0 ? v[0] != 0 : default;
        }

        public static bool SetVector2(World w, Entity e, string name, Vec2 value) => SetVector2(w, e, PropertyId(name), value);
        public static Vec2 GetVector2(World w, Entity e, string name) => GetVector2(w, e, PropertyId(name));
        public static bool SetVector2(World w, Entity e, ulong id, Vec2 value) => Set(w, e, id, 4, 2, value.x, value.y);
        public static Vec2 GetVector2(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[2];
            return Access(w, e, id, 1, 4, v, 16) != 0 ? new Vec2((float)v[0], (float)v[1]) : default;
        }

        public static bool SetVector3(World w, Entity e, string name, Vec3 value) => SetVector3(w, e, PropertyId(name), value);
        public static Vec3 GetVector3(World w, Entity e, string name) => GetVector3(w, e, PropertyId(name));
        public static bool SetVector3(World w, Entity e, ulong id, Vec3 value) => Set(w, e, id, 5, 3, value.x, value.y, value.z);
        public static Vec3 GetVector3(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[3];
            return Access(w, e, id, 1, 5, v, 24) != 0 ? new Vec3((float)v[0], (float)v[1], (float)v[2]) : default;
        }

        public static bool SetVector4(World w, Entity e, string name, Vec4 value) => SetVector4(w, e, PropertyId(name), value);
        public static Vec4 GetVector4(World w, Entity e, string name) => GetVector4(w, e, PropertyId(name));
        public static bool SetVector4(World w, Entity e, ulong id, Vec4 value) => Set(w, e, id, 6, 4, value.x, value.y, value.z, value.w);
        public static Vec4 GetVector4(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[4];
            return Access(w, e, id, 1, 6, v, 32) != 0 ? new Vec4((float)v[0], (float)v[1], (float)v[2], (float)v[3]) : default;
        }

        /// <summary>Sets a linear RGB colour and alpha. For an sRGB colour pass value.GammaToLinear().</summary>
        public static bool SetColor(World w, Entity e, string name, Color value) => SetColor(w, e, PropertyId(name), value);
        public static Color GetColor(World w, Entity e, string name) => GetColor(w, e, PropertyId(name));
        public static bool SetColor(World w, Entity e, ulong id, Color value) => Set(w, e, id, 7, 4, value.r, value.g, value.b, value.a);
        public static Color GetColor(World w, Entity e, ulong id)
        {
            double* v = stackalloc double[4];
            return Access(w, e, id, 1, 7, v, 32) != 0 ? new Color((float)v[0], (float)v[1], (float)v[2], (float)v[3]) : default;
        }

        public static bool SetTexture(World w, Entity e, string name, ulong value) => SetTexture(w, e, PropertyId(name), value);
        public static ulong GetTexture(World w, Entity e, string name) => GetTexture(w, e, PropertyId(name));
        public static bool SetTexture(World w, Entity e, ulong id, ulong value) => Access(w, e, id, 2, 8, &value, 8) != 0;
        public static ulong GetTexture(World w, Entity e, ulong id)
        {
            ulong asset = 0;
            return Access(w, e, id, 1, 8, &asset, 8) != 0 ? asset : 0;
        }

        public static bool SetMesh(World w, Entity e, string name, ulong value) => SetMesh(w, e, PropertyId(name), value);
        public static ulong GetMesh(World w, Entity e, string name) => GetMesh(w, e, PropertyId(name));
        public static bool SetMesh(World w, Entity e, ulong id, ulong value) => Access(w, e, id, 2, 11, &value, 8) != 0;
        public static ulong GetMesh(World w, Entity e, ulong id)
        {
            ulong asset = 0;
            return Access(w, e, id, 1, 11, &asset, 8) != 0 ? asset : 0;
        }

        public static bool SetCurve(World w, Entity e, string name, Curve value) => SetCurve(w, e, PropertyId(name), value);
        public static Curve GetCurve(World w, Entity e, string name) => GetCurve(w, e, PropertyId(name));

        /// <summary>Sets a graph gradient with linear RGB and alpha keys. The Inspector previews it in sRGB.</summary>
        public static bool SetGradient(World w, Entity e, string name, Gradient value) => SetGradient(w, e, PropertyId(name), value);
        public static Gradient GetGradient(World w, Entity e, string name) => GetGradient(w, e, PropertyId(name));

        public static bool SetPointCache(World w, Entity e, string name, ulong value) => SetPointCache(w, e, PropertyId(name), value);
        public static ulong GetPointCache(World w, Entity e, string name) => GetPointCache(w, e, PropertyId(name));
        public static bool SetPointCache(World w, Entity e, ulong id, ulong value) => Access(w, e, id, 2, 14, &value, 8) != 0;
        public static ulong GetPointCache(World w, Entity e, ulong id)
        {
            ulong asset = 0;
            return Access(w, e, id, 1, 14, &asset, 8) != 0 ? asset : 0;
        }

        public static bool SetCurve(World w, Entity e, ulong id, Curve value)
        {
            if (value.Keys.Count > 6) return false;
            CurveKey* keys = stackalloc CurveKey[6];
            for (int i = 0; i < value.Keys.Count; ++i) keys[i] = value.Keys[i];
            return Access(w, e, id, 2, 12, keys, (uint)(value.Keys.Count * sizeof(CurveKey))) != 0;
        }
        public static Curve GetCurve(World w, Entity e, ulong id)
        {
            CurveKey* keys = stackalloc CurveKey[64];
            int count = Access(w, e, id, 1, 12, keys, (uint)(64 * sizeof(CurveKey))) - 1;
            var curve = new Curve();
            for (int i = 0; i < count; ++i) curve.Keys.Add(keys[i]);
            return curve;
        }
        public static bool SetGradient(World w, Entity e, ulong id, Gradient value)
        {
            if (value.ColorKeys.Count > 8 || value.AlphaKeys.Count > 8) return false;
            var keys = Modules.WriteGradient(value);
            return Access(w, e, id, 2, 13, &keys, (uint)sizeof(ParticleGradientKeys)) != 0;
        }
        public static Gradient GetGradient(World w, Entity e, ulong id)
        {
            ParticleGradientKeys keys = default;
            return Access(w, e, id, 1, 13, &keys, (uint)sizeof(ParticleGradientKeys)) != 0 ? Modules.ReadGradient(keys) : new Gradient();
        }
        public static bool SendEvent(World w, Entity e, string name) => SendEvent(w, e, PropertyId(name));
        public static bool SendEvent(World w, Entity e, ulong id) => Engine.Attached && Engine.Api->graph_event(w.Checked, e.Id, id) != 0;
        private static bool Control(World w, Entity e, uint op, float seconds = 0) =>
            Engine.Attached && w.Has<Components.ParticleGraph>(e) && Engine.Api->particles_control(w.Checked, e.Id, op, 0, seconds) != 0;
        public static bool Play(World w, Entity e) => Control(w, e, 0);
        public static bool Stop(World w, Entity e, bool clear = false) => Control(w, e, clear ? 2u : 1u);
        public static bool Pause(World w, Entity e) => Control(w, e, 4);
        public static bool Reinit(World w, Entity e) => Stop(w, e, true) && Play(w, e);
        public static bool Simulate(World w, Entity e, float seconds, bool restart = false) =>
            float.IsFinite(seconds) && seconds >= 0 && Control(w, e, restart ? 5u : 6u, seconds);
        private static long StopState(World w, Entity e, int index)
        {
            long* state = stackalloc long[3];
            return Engine.Attached && w.Has<Components.ParticleGraph>(e) && Engine.Api->particles_stop(w.Checked, e.Id, state) != 0 ? state[index] : -1;
        }
        public static bool IsFinished(World w, Entity e) => StopState(w, e, 0) == 1;
        public static long StopTicksRemaining(World w, Entity e) => StopState(w, e, 1);
        /// <summary>Presentation only. A negative result means the read was refused.</summary>
        public static int AliveCount(World w, Entity e, uint system = uint.MaxValue) => Engine.Attached ? Engine.Api->graph_alive(w.Checked, e.Id, system) : -1;
    }
}
