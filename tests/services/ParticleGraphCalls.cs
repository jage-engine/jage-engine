using System;
using System.Linq;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;
using Jage.Native;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [ThreadStatic] private static (Entity Entity, int Alive) _graphProbe;

        // A raw simulation callback reaches the runtime guard even with JAGE0009 enabled.
        [UnmanagedCallersOnly]
        private static void ReadGraphAlive(JageWorld* world, JageTick* tick, void* user) =>
            _graphProbe.Alive = ParticleGraphs.AliveCount(new World(world), _graphProbe.Entity);

        [UnmanagedCallersOnly]
        public static int GraphEffect(byte* utf8, int length) => Call(utf8, length, r =>
        {
            World w = r.World;
            Entity e;
            using (var graphs = w.Query<ParticleGraph>()) e = graphs.Single();
            ulong flow = ParticleGraphs.PropertyId("Flow");
            r.Put("exposed", ParticleGraphs.HasProperty(w, e, flow) && !ParticleGraphs.HasProperty(w, e, "Missing"));
            r.Put("reset", ParticleGraphs.GetFloat(w, e, flow) == 9 && ParticleGraphs.ResetProperty(w, e, "Flow") && ParticleGraphs.GetFloat(w, e, flow) == 3);
            r.Put("Flow", ParticleGraphs.SetFloat(w, e, flow, 7.5f) && ParticleGraphs.GetFloat(w, e, "Flow") == 7.5f);
            r.Put("int", ParticleGraphs.SetInt(w, e, "int", -17) && ParticleGraphs.GetInt(w, e, "int") == -17);
            r.Put("uint", ParticleGraphs.SetUInt(w, e, "uint", 42) && ParticleGraphs.GetUInt(w, e, "uint") == 42);
            r.Put("bool", ParticleGraphs.SetBool(w, e, "bool", true) && ParticleGraphs.GetBool(w, e, "bool"));

            var uv = new Vec2(-1, 2);
            var wind = new Vec3(3, -4, 5);
            var plane = new Vec4(6, 7, -8, 9);
            var tint = new Color(0.25f, 0.5f, 1, 0.75f);
            r.Put("vector2", ParticleGraphs.SetVector2(w, e, "vector2", uv) && ParticleGraphs.GetVector2(w, e, "vector2") == uv);
            r.Put("vector3", ParticleGraphs.SetVector3(w, e, "vector3", wind) && ParticleGraphs.GetVector3(w, e, "vector3") == wind);
            r.Put("vector4", ParticleGraphs.SetVector4(w, e, "vector4", plane) && ParticleGraphs.GetVector4(w, e, "vector4") == plane);
            r.Put("color", ParticleGraphs.SetColor(w, e, "color", tint) && ParticleGraphs.GetColor(w, e, "color") == tint);

            const ulong texture = 0xfedcba9876543210UL, mesh = 0x8123456789abcdefUL, cache = 0xc123456700000001UL;
            r.Put("texture2d", ParticleGraphs.SetTexture(w, e, "texture2d", texture) && ParticleGraphs.GetTexture(w, e, "texture2d") == texture);
            r.Put("mesh", ParticleGraphs.SetMesh(w, e, "mesh", mesh) && ParticleGraphs.GetMesh(w, e, "mesh") == mesh);
            r.Put("point_cache", ParticleGraphs.SetPointCache(w, e, "point_cache", cache) && ParticleGraphs.GetPointCache(w, e, "point_cache") == cache);

            var curve = Curve.Linear(0, -2, 1, 4);
            r.Put("curve", ParticleGraphs.SetCurve(w, e, "curve", curve) && ParticleGraphs.GetCurve(w, e, "curve").Keys.SequenceEqual(curve.Keys));
            var gradient = new Gradient { Stepped = true };
            gradient.SetKeys([Gradient.ColorAt(Color.White, 0), Gradient.ColorAt(tint, 0.75f)],
                             [Gradient.AlphaAt(0.25f, 0.5f), Gradient.AlphaAt(1, 1)]);
            bool stored = ParticleGraphs.SetGradient(w, e, "gradient", gradient);
            var read = ParticleGraphs.GetGradient(w, e, "gradient");
            r.Put("gradient", stored && read.Stepped && read.ColorKeys.SequenceEqual(gradient.ColorKeys) && read.AlphaKeys.SequenceEqual(gradient.AlphaKeys));

            var sim = r.Simulation;
            _graphProbe = (e, 0);
            uint probe;
            fixed (byte* name = "graph-alive-in-step\0"u8)
            {
                var system = new JageSystemDesc { name = name, group = (uint)SystemGroup.Simulation, main = &ReadGraphAlive };
                probe = Engine.Api->sim_add_system(sim.Handle, &system);
            }
            r.Put("play", ParticleGraphs.Play(w, e));
            sim.StepOnce();
            r.Put("refused", sim.RemoveSystem(probe) && _graphProbe.Alive == -1);
            long remaining = ParticleGraphs.StopTicksRemaining(w, e);
            r.Put("running", !ParticleGraphs.IsFinished(w, e) && remaining > 0);
            r.Put("event", ParticleGraphs.SendEvent(w, e, "Pulse") && !ParticleGraphs.SendEvent(w, e, "OnPlay"));
            bool simulated = ParticleGraphs.Simulate(w, e, 0.25f);
            sim.StepOnce();
            // A quarter second at 60 Hz plus the step that applies the request.
            r.Put("simulate", simulated && remaining - ParticleGraphs.StopTicksRemaining(w, e) == 16 * 65536);
            int alive = ParticleGraphs.AliveCount(w, e);
            r.Put("alive", alive > 0 && alive == ParticleGraphs.AliveCount(w, e, 0));
            r.Put("stop", ParticleGraphs.Stop(w, e, clear: true));
            sim.StepOnce();
            r.Put("finished", ParticleGraphs.IsFinished(w, e) && ParticleGraphs.StopTicksRemaining(w, e) == 0);
        });
    }
}
