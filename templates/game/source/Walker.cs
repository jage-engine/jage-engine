using Jage;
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

    [Component("WalkerPart")]
    public partial struct WalkerPart
    {
        public EntityRef body;
        public float height, swing, phase;
    }

    // The sample robot uses rigid parts. A skinned character uses Animator on the capsule.
    public sealed class WalkerPose : ISystem
    {
        private Query _parts;
        public void Declare(SystemBuilder b) => b.Name("__NAME__.pose").Doc("swing the robot's limbs with its stride");
        public void OnCreate(World world) => _parts = world.Query<WalkerPart, Transform>();
        public void OnUpdate(ref SystemContext ctx)
        {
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
                    float scale = body.crouched ? 0.61f : 1;
                    poses[i].position.y = part.height * scale;
                    poses[i].scale.y = scale;
                    poses[i].rotation = Quat.AxisAngle(Vec3.Right, body.armed && part.height > 1 ? -1.4f : stride * part.swing);
                }
            }
        }
        public void OnDestroy() => _parts.Dispose();
    }
}
