using System;
using System.Globalization;
using System.Runtime.InteropServices;
using Jage;
using Jage.Components;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string JointBits(Vec3 v) => string.Join(" ", BitConverter.SingleToInt32Bits(v.x).ToString("x8", CultureInfo.InvariantCulture),
            BitConverter.SingleToInt32Bits(v.y).ToString("x8", CultureInfo.InvariantCulture), BitConverter.SingleToInt32Bits(v.z).ToString("x8", CultureInfo.InvariantCulture));

        private static Entity JointBox(World world, Vec3 at)
        {
            var e = world.Create<Transform, RigidBody, Collider>();
            world.Get<Transform>(e).position = at;
            world.Get<Collider>(e).size = new Vec3(0.2f, 0.2f, 0.2f);
            return e;
        }

        // A pendulum, a link on a hinge to it, a lift on a slider motor and a box that breaks off, made through the generated Joint component.
        [UnmanagedCallersOnly]
        public static int PhysicsJoints(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var bob = JointBox(w, new Vec3(1, 5, 0));
            w.Add<Joint>(bob);
            w.Get<Joint>(bob).kind = JointKind.Point;
            w.Get<Joint>(bob).anchor_a = new Vec3(-1, 0, 0);
            w.Get<Joint>(bob).anchor_b = new Vec3(0, 5, 0);
            var link = JointBox(w, new Vec3(2, 5, 0));
            w.Add<Joint>(link);
            ref var hinge = ref w.Get<Joint>(link);
            hinge.kind = JointKind.Hinge;
            hinge.body_b = bob;
            hinge.anchor_a = new Vec3(-0.5f, 0, 0);
            hinge.anchor_b = new Vec3(0.5f, 0, 0);
            hinge.rotation_a = hinge.rotation_b = new Quat(0, 0.70710678f, 0, 0.70710678f);
            hinge.limit_min = -20;
            hinge.limit_max = 45;
            var lift = JointBox(w, new Vec3(6, 5, 0));
            w.Add<Joint>(lift);
            ref var slider = ref w.Get<Joint>(lift);
            slider.kind = JointKind.Slider;
            slider.anchor_b = new Vec3(6, 5, 0);
            slider.rotation_a = slider.rotation_b = new Quat(0, 0, 0.70710678f, 0.70710678f);
            slider.motor = JointMotorMode.Velocity;
            slider.motor_speed = 0.5f;
            slider.motor_force = 500;
            var hung = JointBox(w, new Vec3(9, 5, 0));
            w.Add<Joint>(hung);
            w.Get<Joint>(hung).kind = JointKind.Fixed;
            w.Get<Joint>(hung).anchor_b = new Vec3(9, 5, 0);
            w.Get<Joint>(hung).break_force = 60;
            Jage.Physics.TakeEvents(w);
            for (int i = 0; i < 60; i++) Jage.Physics.Step(w, 1f / 60);
            int breaks = 0;
            foreach (var e in Jage.Physics.TakeEvents(w)) if (e.Kind == Jage.Physics.EventKind.JointBreak && e.A == hung && e.Speed > 60) breaks++;
            r.Put("breaks", breaks);
            r.Put("broken", w.Read<Joint>(hung).broken && !Jage.Physics.TryGetJointState(w, hung, out _));
            r.Put("lift", Jage.Physics.TryGetJointState(w, lift, out var s) ? JointBits(new Vec3(s.Position, s.Force, s.Torque)) : "none");
            r.Put("bob", JointBits(w.Read<Transform>(bob).position));
            r.Put("link", JointBits(w.Read<Transform>(link).position));
            Jage.Physics.Release(w);
        });
    }
}
