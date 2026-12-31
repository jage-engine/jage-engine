using System.Collections.Generic;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace __NAME__
{
    [Component("WalkerPart")]
    public partial struct WalkerPart
    {
        public EntityRef body;
        public float height, swing, phase;
    }

    // The game template's robot pose: the parts swing with the stride, shrink with the crouch, and the arms reach forward while the robot carries a prop.
    public sealed class WalkerPose : ISystem
    {
        private Query _parts, _props, _bodies;
        private readonly HashSet<Entity> _carrying = new();
        public void Declare(SystemBuilder b) => b.Name("__NAME__.pose").Doc("swing the robot's limbs with its stride");
        public void OnCreate(World world)
        {
            _parts = world.Query<WalkerPart, Transform>();
            _props = world.Query<Prop>();
            _bodies = world.Query<CoopPlayer, NetOwner>();
        }
        public void OnUpdate(ref SystemContext ctx)
        {
            Carriers(ctx.World);
            foreach (var chunk in _parts.Chunks)
            {
                var parts = chunk.Get<WalkerPart>();
                var poses = chunk.Get<Transform>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    ref var part = ref parts[i];
                    if (!ctx.World.TryGet<ThirdPerson>((Entity)part.body, out var body)) continue;
                    float speed = new Vec3(body.velocity.x, 0, body.velocity.z).Length;
                    part.phase = (part.phase + speed * 3f * ctx.DeltaTime) % 6.2831853f;
                    float stride = body.air == AirPhase.Ground ? Maths.Sin(part.phase) * Maths.Clamp(speed / 6f, 0, 0.65f) : 0.3f;
                    float scale = body.crouched ? Coop.CrouchScale : 1;
                    bool reach = (body.armed || _carrying.Contains((Entity)part.body)) && part.height > 1;
                    poses[i].position.y = part.height * scale;
                    poses[i].scale.y = scale;
                    poses[i].rotation = Quat.AxisAngle(Vec3.Right, reach ? -1.4f : stride * part.swing);
                }
            }
        }

        // the bodies whose connection holds a prop
        void Carriers(World world)
        {
            _carrying.Clear();
            foreach (var chunk in _props.Chunks)
            {
                var props = chunk.Read<Prop>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    if (props[i].holder <= 0) continue;
                    foreach (var owners in _bodies.Chunks)
                    {
                        var who = owners.Read<NetOwner>();
                        for (int j = 0; j < owners.Count; ++j)
                            if (who[j].connection == props[i].holder) _carrying.Add(owners.Entities[j]);
                    }
                }
            }
        }

        public void OnDestroy()
        {
            _parts.Dispose();
            _props.Dispose();
            _bodies.Dispose();
        }
    }
}
