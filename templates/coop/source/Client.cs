using System;
using System.Collections.Generic;
using System.Globalization;
using Jage;
using Jage.Audio;
using Jage.Collections;
using Jage.Components;
using Jage.Framework;
using Jage.Input;
using Jage.Rendering;
using Jage.UI;

namespace __NAME__
{
    // Client: a ghost the client drew once, with the seat it was drawn for.
    [Component("Coop.Dressed")]
    public partial struct Dressed
    {
        public int seat;
    }

    // Client: the child at head height that carries another player's VoiceSpeaker, so the voice comes from the robot's head.
    [Component("Coop.Voice")]
    public partial struct Voice
    {
        public EntityRef speaker;
    }

    // Client, each tick: the local player's Intent becomes its body's character command and hands; presses count once.
    public sealed class ClientControls : ISystem
    {
        World world;
        Query own;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.client.controls").Doc("writes the local player's command and hands from its intent").Group(SystemGroup.Input);

        public void OnCreate(World w)
        {
            world = w;
            own = w.Query().With<NetOwnedLocally>().With<CharacterCommand>().With<ThirdPersonInput>().With<Hands>().Build();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (!world.TryGetSingletonEntity<Intent>(out var holder)) return;
            ref var intent = ref world.Get<Intent>(holder);
            using var found = own.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                ref var c = ref world.Get<CharacterCommand>(e);
                c.x = Physics.StickX(intent.x);
                c.y = Maths.Clamp(intent.y, -1f, 1f);
                c.yaw = intent.yaw;
                c.gait = (byte)(intent.sprint ? 3 : 2);
                c.jump = default;
                for (uint i = 0; i < intent.jumps; ++i) c.jump.Set();
                world.Get<ThirdPersonInput>(e).crouch = intent.crouch;
                ref var h = ref world.Get<Hands>(e);
                h.grab = default;
                h.toss = default;
                for (uint i = 0; i < intent.grabs; ++i) h.grab.Set();
                for (uint i = 0; i < intent.tosses; ++i) h.toss.Set();
                h.radio = intent.radio;
            }
            intent.jumps = intent.grabs = intent.tosses = 0;
        }

        public void OnDestroy() => own.Dispose();
    }

    // Client, before each physics step: a held prop sits at its carrier's hold point, the own carrier's predicted one, so the body never walks into what it carries.
    public sealed class ClientHold : ISystem
    {
        World world;
        Query bodies, props;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.client.hold").Doc("poses held props at their carriers' hands").Group(SystemGroup.LateSimulation).Order(-1100);

        public void OnCreate(World w)
        {
            world = w;
            bodies = w.Query<CoopPlayer, NetOwner, Transform>();
            props = w.Query<Prop, Transform>();
        }

        public void OnUpdate(ref SystemContext ctx) => Pose(world, bodies, props);

        public static void Pose(World world, Query bodies, Query props)
        {
            using var held = props.CollectEntities(Allocator.Temp);
            if (held.Length == 0) return;
            using var carriers = bodies.CollectEntities(Allocator.Temp);
            foreach (var prop in held.AsSpan())
            {
                int holder = world.Read<Prop>(prop).holder;
                if (holder <= 0) continue;
                foreach (var body in carriers.AsSpan())
                {
                    if (world.Read<NetOwner>(body).connection != holder) continue;
                    var at = world.Read<Transform>(body);
                    ref var t = ref world.Get<Transform>(prop);
                    t.position = Coop.HoldPoint(at.position, Coop.YawOf(at.rotation), Coop.Stance(world, body));
                    t.rotation = at.rotation;
                    break;
                }
            }
        }

        public void OnDestroy()
        {
            bodies.Dispose();
            props.Dispose();
        }
    }

    // Client, each frame: devices into the Intent, the camera rig on the own body, ghosts drawn, a voice for every other player, the HUD.
    public sealed class ClientView : ISystem
    {
        World world;
        Query bodies, props, held, own;
        Entity rig;
        Hud? hud;
        ChoiceSetting<string>? input;
        bool hudTried, listening, microphone, refused, pushed, focusSeen;
        double last;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.client.view").Doc("reads the controls and presents the players, props and voices").Group(SystemGroup.Presentation);

        public void OnCreate(World w)
        {
            world = w;
            bodies = w.Query<CoopPlayer, NetOwner, Transform>();
            props = w.Query().With<Prop>().With<Transform>().Without<Dressed>().Build();
            held = w.Query<Prop, Transform>();
            own = w.Query().With<NetOwnedLocally>().With<CharacterMotor>().Build();
            last = Application.RealtimeSinceStartup;
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            double now = Application.RealtimeSinceStartup;
            float seconds = (float)Math.Min(now - last, 0.25);
            last = now;
            bool mine = PartySystem.Current is { } party && party.Client == world;
            bool drawn = Jage.Screen.Width > 0;
            if (!world.TryGetSingletonEntity<Intent>(out var holder)) return;
            ref var intent = ref world.Get<Intent>(holder);
            if (Application.IsFocused) focusSeen = true;
            // an open menu or a window without focus lets go of every held control, so nothing walks on and no microphone stays open
            if (Jage.Framework.Menus.IsOpen || (focusSeen && !Application.IsFocused)) Controls.Release(ref intent);
            else if (mine) Controls.Read(ref intent, seconds);
            Players(drawn);
            if (drawn) Props();
            ClientHold.Pose(world, bodies, held);
            Follow(intent.yaw, intent.pitch);
            if (mine) Voice(seconds, intent.talk || intent.radio);
            if (mine && drawn && !hudTried) { hudTried = true; hud = Hud.Create(); }
            hud?.Refresh(world, bodies, intent.radio);
        }

        void Players(bool drawn)
        {
            using var found = bodies.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                var p = world.Read<CoopPlayer>(e);
                if (p.seat == 0) continue;
                if (drawn && !world.Has<Dressed>(e))
                {
                    Visuals.Player(world, e, p.seat);
                    world.Add(e, new Dressed { seat = p.seat });
                }
                int connection = world.Read<NetOwner>(e).connection;
                if (world.Has<NetOwnedLocally>(e) || connection <= 0) continue;
                if (!world.Has<Voice>(e))
                {
                    var head = world.Create<Transform>();
                    world.Set(head, new Transform { position = new Vec3(0f, Coop.HeadHeight, 0f), rotation = Quat.Identity, scale = Vec3.One });
                    world.Add<VoiceSpeaker>(head);
                    world.Get<VoiceSpeaker>(head).player = connection;
                    Names.Set(world, head, "Voice");
                    world.SetParent(head, e);
                    world.Add(e, new Voice { speaker = head });
                }
                ref var speaker = ref world.Get<VoiceSpeaker>((Entity)world.Read<Voice>(e).speaker);
                speaker.seat = (uint)p.seat;
                speaker.radio = p.radio;
            }
        }

        void Props()
        {
            using var found = props.CollectEntities(Allocator.Temp);
            foreach (var e in found.AsSpan())
            {
                Visuals.Prop(world, e, world.Read<Prop>(e).kind);
                world.Add(e, new Dressed { seat = 0 });
            }
        }

        // The character package's orbit rig behind the own body, kept out of walls; gone with the body, so the scene's camera shows the yard again.
        void Follow(float yaw, float pitch)
        {
            using var mine = own.CollectEntities(Allocator.Temp);
            if (mine.Length == 0)
            {
                if (!rig.IsNull && world.Exists(rig)) world.Destroy(rig);
                rig = Entity.Null;
                return;
            }
            if (rig.IsNull || !world.Exists(rig))
            {
                rig = world.Create<Transform, VirtualCamera, CameraRig, CameraDeoccluder>();
                world.Set(rig, new Transform { position = Vec3.Zero, rotation = Quat.Identity, scale = Vec3.One });
                world.Get<VirtualCamera>(rig).fov = 50f;
                ref var setup = ref world.Get<CameraRig>(rig);
                setup.composer = CameraComposer.Orbit;
                setup.height = 2.8f;
                setup.look_height = 1.18f;
                setup.distance = 4.7f;
                Names.Set(world, rig, "Follow");
            }
            ref var view = ref world.Get<CameraRig>(rig);
            view.target = mine.AsSpan()[0];
            view.yaw = yaw;
            view.pitch = pitch;
        }

        // Listens from the join; the microphone opens at a talk press, or at once in the options' activity mode, and a refusal is asked again at the next press.
        void Voice(float seconds, bool push)
        {
            if (!AudioEngine.Available || !Sessions.IsJoined(world)) return;
            if (!listening) { listening = true; VoiceChat.Start(world, false); }
            input ??= Settings.Choice("audio.chat.input");
            bool press = push && !pushed;
            pushed = push;
            if (press) refused = false;
            bool activity = input.Valid && input.Value == "activity";
            if (!microphone && (press || (activity && !refused))) { microphone = true; VoiceChat.Start(world, true); }
            var state = VoiceChat.Frame(world, seconds, push);
            if (microphone && state is MicrophoneState.Denied or MicrophoneState.Unavailable) { microphone = false; refused = true; }
        }

        public void OnDestroy()
        {
            hud?.Destroy();
            bodies.Dispose();
            props.Dispose();
            held.Dispose();
            own.Dispose();
        }
    }

    // The controls of assets/input/controls.actions.json, read once per frame by the client the party plays in.
    public static class Controls
    {
        public const float LookDegreesPerCount = 0.15f, TurnDegreesPerSecond = 140f, PitchLow = -18f, PitchHigh = 65f;
        static InputActionMap? map;
        static InputAction? moveX, moveY, look, turn, pitch, tilt, jump, crouch, sprint, grab, toss, talk, radio;

        public static bool Load()
        {
            if (map != null) return true;
            string? json = Assets.Text(Assets.FindPath("input/controls.actions.json"));
            if (json == null) return false;
            if (!InputActionMap.TryParse(json, out var parsed, out string error)) { Log.Error("__NAME__", $"input/controls.actions.json: {error}"); return false; }
            map = parsed;
            map.Enable();
            Jage.Framework.Menus.GameMaps.Add(map);
            map.TryGet("MoveX", out moveX);
            map.TryGet("MoveY", out moveY);
            map.TryGet("Look", out look);
            map.TryGet("Turn", out turn);
            map.TryGet("Pitch", out pitch);
            map.TryGet("Tilt", out tilt);
            map.TryGet("Jump", out jump);
            map.TryGet("Crouch", out crouch);
            map.TryGet("Sprint", out sprint);
            map.TryGet("Grab", out grab);
            map.TryGet("Throw", out toss);
            map.TryGet("Talk", out talk);
            map.TryGet("Radio", out radio);
            return true;
        }

        // The device the player used last: the HUD names the controls of that device.
        public static InputDevice Device => map?.LastDevice == InputDevice.Gamepad ? InputDevice.Gamepad : InputDevice.Keyboard;

        // The controls line with the bindings the player has now (the framework's options rebind them).
        [PerEvent("the player takes the other device")]
        public static string Hint()
        {
            if (!Load()) return "";
            bool pad = Device == InputDevice.Gamepad;
            keys.Set("move", Bound(moveY, pad) + " " + Bound(moveX, pad)).Set("turn", Bound(turn, pad)).Set("tilt", Bound(tilt, pad)).Set("jump", Bound(jump, pad))
                .Set("crouch", Bound(crouch, pad)).Set("sprint", Bound(sprint, pad))
                .Set("grab", Bound(grab, pad)).Set("throw", Bound(toss, pad)).Set("talk", Bound(talk, pad)).Set("radio", Bound(radio, pad));
            return LocalizationManager.Current.Localize(pad ? "hud.hint.pad" : "hud.hint", keys);
        }

        static readonly LocalizationParameters keys = new();

        static string Bound(InputAction? action, bool pad)
        {
            if (action == null) return "";
            if (pad) return action.DisplayBinding(InputDevice.Gamepad);
            string keys = action.DisplayBinding(InputDevice.Keyboard);
            return keys.Length > 0 ? keys : action.DisplayBinding(InputDevice.Mouse);
        }

        // Lets go of every held control and keeps the view.
        public static void Release(ref Intent intent)
        {
            intent.x = intent.y = 0f;
            intent.sprint = intent.crouch = intent.talk = intent.radio = false;
        }

        public static void Read(ref Intent intent, float seconds)
        {
            if (!Load()) return;
            intent.x = moveX?.Value ?? 0f;
            intent.y = moveY?.Value ?? 0f;
            intent.yaw += (look?.Value ?? 0f) * LookDegreesPerCount + (turn?.Value ?? 0f) * TurnDegreesPerSecond * seconds;
            intent.yaw -= 360f * MathF.Floor(intent.yaw / 360f);
            // the mouse down and the stick or arrow down both look down, which raises the orbit
            intent.pitch = Maths.Clamp(intent.pitch + (pitch?.Value ?? 0f) * LookDegreesPerCount - (tilt?.Value ?? 0f) * TurnDegreesPerSecond * seconds, PitchLow, PitchHigh);
            intent.sprint = sprint?.IsPressed ?? false;
            intent.crouch = crouch?.IsPressed ?? false;
            intent.talk = talk?.IsPressed ?? false;
            intent.radio = radio?.IsPressed ?? false;
            if (jump?.WasPressed == true) ++intent.jumps;
            if (grab?.WasPressed == true) ++intent.grabs;
            if (toss?.WasPressed == true) ++intent.tosses;
        }
    }

    // What a body and a prop look like: drawn children of the ghost, so the ghost's pose carries them.
    public static class Visuals
    {
        const string Trim = "materials/trim.material.json", Visor = "materials/visor.material.json";

        // The character package's robot of the game template, its shell in the seat's colour; WalkerPose swings the parts with the stride.
        [PerEvent("once for a body, when it is first drawn")]
        public static void Player(World w, Entity parent, int seat)
        {
            string shell = "materials/player-" + Math.Clamp(seat, 1, Coop.Seats).ToString(CultureInfo.InvariantCulture) + ".material.json";
            var torso = Part(w, parent, "Shell", new Vec3(0f, 0.7f, 0f), 0.7f, 0f);
            Piece(w, torso, PrimitiveShape.Cylinder, shell, new Vec3(0f, 0.31f, 0f), new Vec3(0.55f, 0.59f, 0.55f));
            Piece(w, torso, PrimitiveShape.Cylinder, Trim, new Vec3(0f, 0.61f, 0f), new Vec3(0.39f, 0.12f, 0.39f));
            Piece(w, torso, PrimitiveShape.Sphere, shell, new Vec3(0f, 0.87f, 0f), new Vec3(0.56f, 0.56f, 0.56f));
            Piece(w, torso, PrimitiveShape.Cube, Trim, new Vec3(0f, 0.88f, 0.22f), new Vec3(0.44f, 0.13f, 0.13f));
            Piece(w, torso, PrimitiveShape.Cube, Visor, new Vec3(0f, 0.88f, 0.29f), new Vec3(0.31f, 0.045f, 0.03f));
            Piece(w, torso, PrimitiveShape.Cube, Trim, new Vec3(0f, 0.32f, -0.25f), new Vec3(0.34f, 0.39f, 0.15f));
            Piece(w, torso, PrimitiveShape.Cube, Visor, new Vec3(0f, 0.41f, -0.33f), new Vec3(0.23f, 0.04f, 0.025f));
            foreach (float side in new[] { 1f, -1f })
            {
                var boot = Part(w, parent, side > 0 ? "Left boot" : "Right boot", new Vec3(0.14f * side, 0.73f, 0f), 0.73f, side);
                Piece(w, boot, PrimitiveShape.Cylinder, Trim, new Vec3(0f, -0.31f, 0f), new Vec3(0.2f, 0.62f, 0.2f));
                Piece(w, boot, PrimitiveShape.Cube, shell, new Vec3(0f, -0.63f, 0.045f), new Vec3(0.24f, 0.18f, 0.36f));
                var arm = Part(w, parent, side > 0 ? "Left arm" : "Right arm", new Vec3(0.37f * side, 1.19f, 0f), 1.19f, -side);
                Piece(w, arm, PrimitiveShape.Sphere, shell, Vec3.Zero, new Vec3(0.23f, 0.23f, 0.23f));
                Piece(w, arm, PrimitiveShape.Cylinder, Trim, new Vec3(0f, -0.24f, 0f), new Vec3(0.155f, 0.43f, 0.155f));
                Piece(w, arm, PrimitiveShape.Sphere, shell, new Vec3(0f, -0.48f, 0f), new Vec3(0.205f, 0.205f, 0.205f));
            }
        }

        public static void Prop(World w, Entity parent, int kind)
        {
            var look = kind == 0 ? Piece(w, parent, PrimitiveShape.Cube, "materials/crate.material.json", Vec3.Zero, new Vec3(0.5f, 0.5f, 0.5f), fade: false)
                : Piece(w, parent, PrimitiveShape.Sphere, "materials/ball.material.json", Vec3.Zero, new Vec3(0.5f, 0.5f, 0.5f), fade: false);
            Names.Set(w, look, "Look");
        }

        static Entity Part(World w, Entity body, string name, Vec3 at, float height, float swing)
        {
            var e = w.Create<Transform>();
            w.Set(e, new Transform { position = at, rotation = Quat.Identity, scale = Vec3.One });
            w.Add(e, new WalkerPart { body = body, height = height, swing = swing });
            Names.Set(w, e, name);
            w.SetParent(e, body);
            return e;
        }

        // A brush of the robot as a primitive of the size the brush has (a cylinder primitive is 2 m tall); near the camera it dissolves.
        static Entity Piece(World w, Entity parent, PrimitiveShape shape, string material, Vec3 at, Vec3 size, bool fade = true)
        {
            var e = Primitives.Create(w, shape);
            var scale = shape == PrimitiveShape.Cylinder ? new Vec3(size.x, size.y * 0.5f, size.z) : size;
            w.Set(e, new Transform { position = at, rotation = Quat.Identity, scale = scale });
            w.Get<MeshRenderer>(e).material = Assets.FindPath(material);
            if (fade) w.Add(e, new CameraFade { height = 0.35f, hidden = 0.4f, visible = 1.1f });
            w.SetParent(e, parent);
            return e;
        }
    }

    // The HUD of assets/ui/hud.xml: how many play, the own seat, whether you talk, who else talks, and the controls as the player bound them.
    public sealed class Hud
    {
        readonly Document document;
        readonly Label players, seat, hint;
        readonly Element voices;
        readonly Dictionary<int, Speaker> others = new();
        readonly List<int> gone = new();
        int shownCount = -1, shownSeat = -1, shownTalk = -1;
        InputDevice shownDevice;
        bool hidden = true;

        Hud(Document document, Label players, Label seat, Label hint, Element voices)
        {
            this.document = document;
            this.players = players;
            this.seat = seat;
            this.hint = hint;
            this.voices = voices;
        }

        [PerEvent("once, at the party's first drawn frame")]
        public static Hud? Create()
        {
            var document = new Document { SortingOrder = 100 };
            if (!document.Load(Assets.FindPath("ui/hud.xml")) || document.Root.Find<Label>("coop-players") is not Label players ||
                document.Root.Find<Label>("coop-seat") is not Label seat || document.Root.Find<Label>("coop-hint") is not Label hint ||
                document.Root.Find<Element>("coop-voices") is not Element voices)
            {
                Log.Error("__NAME__", "ui/hud.xml lacks its labels");
                document.Destroy();
                return null;
            }
            return new Hud(document, players, seat, hint, voices);
        }

        public void Refresh(World client, Query bodies, bool radio)
        {
            bool menus = Jage.Framework.Menus.IsOpen;
            if (menus != hidden)
            {
                hidden = menus;
                document.Root.Style.Display = menus ? Display.None : Display.Flex;
                if (!menus) shownDevice = InputDevice.None;
            }
            if (Controls.Device != shownDevice)
            {
                shownDevice = Controls.Device;
                hint.Text = Controls.Hint();
            }
            using var found = bodies.CollectEntities(Allocator.Temp);
            int count = 0, own = 0;
            foreach (var label in others.Values) label.Seen = false;
            foreach (var e in found.AsSpan())
            {
                var p = client.Read<CoopPlayer>(e);
                if (p.seat == 0) continue;
                ++count;
                if (client.Has<NetOwnedLocally>(e)) { own = p.seat; continue; }
                int connection = client.Read<NetOwner>(e).connection;
                if (!others.TryGetValue(connection, out var label)) label = Join(connection);
                label.Seen = true;
                label.Show(p);
                label.Indicator.Refresh(client);
            }
            foreach (var pair in others) if (!pair.Value.Seen) gone.Add(pair.Key);
            foreach (int connection in gone) { others[connection].Indicator.RemoveFromParent(); others.Remove(connection); }
            gone.Clear();
            int talk = VoiceChat.Speaking(client) ? (radio ? 2 : 1) : 0;
            if (count != shownCount) ShowCount(count);
            if (own != shownSeat || talk != shownTalk) ShowSeat(own, talk);
        }

        [PerEvent("another player came")]
        Speaker Join(int connection)
        {
            var label = new Speaker(connection);
            others[connection] = label;
            voices.Add(label.Indicator);
            return label;
        }

        [PerEvent("the number of players changed")]
        void ShowCount(int count)
        {
            shownCount = count;
            players.Text = count.ToString(CultureInfo.InvariantCulture) + " / " + Coop.Seats.ToString(CultureInfo.InvariantCulture) + " " + Term("hud.players");
        }

        [PerEvent("the own seat changed, or the player starts or stops talking")]
        void ShowSeat(int own, int talk)
        {
            shownSeat = own;
            shownTalk = talk;
            seat.Text = own == 0 ? "" : Term("hud.seat") + " " + own.ToString(CultureInfo.InvariantCulture) + (talk == 0 ? "" : "   " + Term(talk == 2 ? "hud.radio" : "hud.talking"));
        }

        // One other player's speaking indicator, renamed only when its name or seat changed.
        sealed class Speaker
        {
            public readonly SpeakingIndicator Indicator;
            public bool Seen;
            FixedString32Bytes name;
            int seat = -1;

            public Speaker(int connection) => Indicator = new SpeakingIndicator("", connection);

            public void Show(in CoopPlayer p)
            {
                if (p.seat != seat || !p.name.Equals(name)) Rename(p);
            }

            [PerEvent("the player's name or seat changed")]
            void Rename(in CoopPlayer p)
            {
                seat = p.seat;
                name = p.name;
                Indicator.Text = name.IsEmpty ? Term("hud.seat") + " " + seat.ToString(CultureInfo.InvariantCulture) : name.ToString();
            }
        }

        static string Term(string key) => LocalizationManager.Current.Localize(key);

        public void Destroy() => document.Destroy();
    }
}
