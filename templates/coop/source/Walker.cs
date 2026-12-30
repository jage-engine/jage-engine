using System.Collections.Generic;
using Jage;
using Jage.Collections;
using Jage.Components;

namespace __NAME__
{
    // The graph of assets/models/figure moves the figures by their speed, their crouch and their jumps. This holds both hands out to a carried prop.
    public sealed class FigurePose : ISystem
    {
        static readonly IkSlot[] Hands = { IkSlot.LeftHand, IkSlot.RightHand };
        private Query _props, _bodies;
        private readonly HashSet<int> _carrying = new();
        public void Declare(SystemBuilder b) => b.Name("__NAME__.figure").Doc("hold a figure's hands out to the prop it carries");
        public void OnCreate(World world)
        {
            _props = world.Query<Prop>();
            _bodies = world.Query<CoopPlayer, NetOwner, Animator>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            var world = ctx.World;
            _carrying.Clear();
            foreach (var chunk in _props.Chunks)
                foreach (var prop in chunk.Read<Prop>())
                    if (prop.holder > 0) _carrying.Add(prop.holder);
            using var found = _bodies.CollectEntities(Allocator.Temp);
            foreach (var body in found.AsSpan())
            {
                var figure = Jage.Animation.Animators.Of(world, body);
                bool carries = _carrying.Contains(world.Read<NetOwner>(body).connection);
                float stance = ClientHold.Arms(world, body);
                foreach (var hand in Hands)
                {
                    // the wrist: half a crate and the 0.11 m of the hand before the crate's centre
                    var at = new Vec3(hand == IkSlot.LeftHand ? 0.3f : -0.3f, Coop.HoldHeight * stance, Coop.Ahead(stance) - 0.36f);
                    if (carries) figure.SetIkGoal(hand, at, Quat.Identity, body, blendIn: 0.15f, blendOut: 0.2f);
                    else figure.ClearIkGoal(hand);
                }
            }
        }

        public void OnDestroy()
        {
            _props.Dispose();
            _bodies.Dispose();
        }
    }
}
