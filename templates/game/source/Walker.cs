using Jage;
using Jage.Collections;
using Jage.Components;
using Jage.Input;

namespace __NAME__
{
    public sealed class WalkerControls : ISystem
    {
        private Query _players, _views;
        private InputActionMap? _controls;
        private bool _following;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.controls").Group(SystemGroup.Input)
            .Doc("send view-relative movement and stance to the character");

        public void OnCreate(World world)
        {
            _controls = InputActionMap.Find("controls");
            _players = world.Query<CharacterCommand, ThirdPersonInput>();
            _views = world.Query<CameraRig, FreeCamera>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_controls is not InputActionMap map) return;
            float x = map["MoveX"].Value, z = map["MoveZ"].Value;
            float turn = -map["Turn"].Value * 120f * ctx.DeltaTime;
            float look = map["Look"].Value * 75f * ctx.DeltaTime;
            bool sprint = map["Sprint"].IsPressed;
            bool jump = map["Jump"].WasPressedAt(ctx.Step), fly = map["Fly"].WasPressedAt(ctx.Step);
            bool crouch = map["Crouch"].IsPressed, aim = map["Aim"].IsPressed;
            if (!_following && (x != 0 || z != 0 || turn != 0 || look != 0 || jump || fly || crouch || aim))
                _following = Jage.Rendering.Cameras.SetState(ctx.World, "Follow");
            float yaw = 0;
            bool flying = false;
            foreach (var chunk in _views.Chunks)
            {
                var rigs = chunk.Get<CameraRig>();
                var flights = chunk.Get<FreeCamera>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    ref var rig = ref rigs[i];
                    ref var flight = ref flights[i];
                    if (fly)
                    {
                        flight.enabled = !flight.enabled;
                        if (flight.enabled && ctx.World.TryGet<Transform>((Entity)rig.target, out var target))
                        {
                            flight.yaw = rig.yaw;
                            flight.pitch = -rig.pitch;
                            var back = Quat.AxisAngle(Vec3.Up, Maths.Radians(rig.yaw)) * Vec3.Forward;
                            flight.position = target.position + Vec3.Up * rig.height - back * rig.distance;
                        }
                    }
                    if (flight.enabled)
                    {
                        flying = true;
                        flight.yaw += turn;
                        flight.pitch = Maths.Clamp(flight.pitch + look, -89f, 89f);
                        var move = new Vec3(-x, map["Lift"].Value, z);
                        if (move.LengthSquared > 1) move = move.Normalized;
                        var rotation = Quat.EulerDegrees(-flight.pitch, flight.yaw, 0);
                        flight.position += rotation * move * ((sprint ? 12f : 5f) * ctx.DeltaTime);
                    }
                    else
                    {
                        rig.yaw = (rig.yaw + turn) % 360f;
                        rig.pitch = Maths.Clamp(rig.pitch - look, -18f, 65f);
                        yaw = rig.yaw;
                    }
                }
            }
            foreach (var chunk in _players.Chunks)
            {
                var commands = chunk.Get<CharacterCommand>();
                var stances = chunk.Get<ThirdPersonInput>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    ref var command = ref commands[i];
                    command = default;
                    stances[i] = default;
                    if (flying) continue;
                    command.x = Physics.StickX(x);
                    command.y = z;
                    command.yaw = yaw;
                    command.gait = (byte)(map["Walk"].IsPressed ? 1 : sprint ? 3 : 2);
                    if (jump) command.jump.Set();
                    stances[i].crouch = crouch;
                    stances[i].armed = aim;
                }
            }
        }

        public void OnDestroy() { _players.Dispose(); _views.Dispose(); }
    }

    // The clips of assets/models/figure walk on the spot, and its graph picks them by the speed. This says which way the legs go, so the figure steps sideways and backwards while it aims, both hands ahead.
    public sealed class FigurePose : ISystem
    {
        private Query _figures;
        public void Declare(SystemBuilder b) => b.Name("__NAME__.figure").Doc("turn the figure's steps the way it goes and raise its hands while it aims");
        public void OnCreate(World world) => _figures = world.Query<ThirdPerson, CapsuleMotion, Animator>();
        public void OnUpdate(ref SystemContext ctx)
        {
            var world = ctx.World;
            using var found = _figures.CollectEntities(Allocator.Temp);
            foreach (var body in found.AsSpan())
            {
                var state = world.Read<ThirdPerson>(body);
                var way = new Vec3(state.velocity.x, 0, state.velocity.z);
                bool back = state.armed && Vec3.Dot(way, world.Read<Transform>(body).rotation * Vec3.Forward) < -0.3f;
                world.Get<CapsuleMotion>(body).animation_velocity = Vec3.Forward * (back ? -way.Length : way.Length);
                var figure = Jage.Animation.Animators.Of(world, body);
                foreach (var hand in Hands)
                {
                    var ahead = new Vec3(hand == IkSlot.LeftHand ? 0.3f : -0.3f, state.crouched ? 0.95f : 1.2f, 0.55f);
                    if (state.armed) figure.SetIkGoal(hand, ahead, Quat.Identity, body, blendIn: 0.15f, blendOut: 0.2f);
                    else figure.ClearIkGoal(hand);
                }
            }
        }
        private static readonly IkSlot[] Hands = { IkSlot.LeftHand, IkSlot.RightHand };
        public void OnDestroy() => _figures.Dispose();
    }
}
