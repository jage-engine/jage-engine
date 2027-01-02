// __NAME__: a 2D platformer template on JAGE's TileLayer2D, CharacterMotor, Body2D, Camera2D, Light2D and AudioSource (JAGE manual, chapter 39).
using System;
using Jage;
using Jage.Audio;
using Jage.Components;
using Jage.Input;
using Jage.UI;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__
{
    // The player character's run state: pickup bounds, collected count and win flag.
    [Component("Hero")]
    public partial struct Hero
    {
        public int collected;
        public int won;
        public float half_width;
        public float half_height;
    }

    // Marks the Hero's child sprite so MoveSystem flips it without turning the CharacterMotor.
    [Component("HeroVisual")]
    public partial struct HeroVisual
    {
        public int facing;
    }

    // A collectible gem in the level.
    [Component("Pickup")]
    public partial struct Pickup
    {
        public float radius;
        public int collected;
    }

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            game.Add(new MoveSystem());
            game.Add(new PickupSystem());
            // a label needs a screen: the test runner and a dedicated server have none
            if (Screen.Width <= 0) return;
            game.Add(new HudSystem());
            game.Add(new CreditsSystem());
        }
    }

    // Plain arithmetic rules so unit tests run them directly without a world.
    public static class PlatformerRules
    {
        public static bool OverlapsPickup(float feetX, float feetY, float halfWidth, float halfHeight, float gemX, float gemY, float radius)
        {
            float centerY = feetY + halfHeight;
            float dx = MathF.Max(MathF.Abs(gemX - feetX) - halfWidth, 0f);
            float dy = MathF.Max(MathF.Abs(gemY - centerY) - halfHeight, 0f);
            return dx * dx + dy * dy <= radius * radius;
        }

        public static bool HasWon(int collected, int total) => total > 0 && collected >= total;
    }

    // Drives Hero's CharacterMotor in XY against the painted TileLayer2D using Move and Jump actions.
    public sealed class MoveSystem : ISystem
    {
        private Query _heroes;
        private Query _visuals;
        private InputActionMap? _controls;
        private InputAction? _move;
        private InputAction? _jump;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.move").Doc("drives Hero's 2D CharacterMotor from Move and Jump");

        public void OnCreate(World world)
        {
            _heroes = world.Query<Hero, CharacterMotor, Transform>();
            _visuals = world.Query<HeroVisual, SpriteRenderer>();
            string? json = Assets.Text(Assets.FindPath("input/controls.actions.json"));
            if (json != null && InputActionMap.TryParse(json, out var map, out string _))
            {
                _controls = map;
                map.Enable();
                map.TryGet("Move", out _move);
                map.TryGet("Jump", out _jump);
                return;
            }
            if (json != null) Log.Error("__NAME__", "input/controls.actions.json could not be parsed");
            var fallback = new InputActionMap("controls");
            _move = fallback.Add("Move", InputActionKind.Axis).BindAxis("<Keyboard>/a", "<Keyboard>/d").BindAxis("<Keyboard>/leftArrow", "<Keyboard>/rightArrow").Bind("<Gamepad>/leftStick/x");
            _jump = fallback.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            fallback.Enable();
            _controls = fallback;
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            float moveInput = _move != null ? _move.Value : 0f;
            bool jumpPressed = _jump != null && _jump.IsPressed;
            MotorInput input = new MotorInput
            {
                x = Math.Clamp(moveInput, -1f, 1f),
                gait = Gait.Run,
                jump = jumpPressed,
            };

            foreach (var chunk in _heroes.Chunks)
            {
                for (int i = 0; i < chunk.Count; ++i)
                {
                    Physics.MotorStep(ctx.World, chunk.Entities[i], in input, ctx.DeltaTime);
                }
            }

            if (moveInput < -0.05f || moveInput > 0.05f)
            {
                bool faceLeft = moveInput < 0f;
                foreach (var chunk in _visuals.Chunks)
                {
                    var sprites = chunk.Get<SpriteRenderer>();
                    for (int i = 0; i < chunk.Count; ++i) sprites[i].flip_x = faceLeft;
                }
            }
        }

        public void OnDestroy()
        {
            _controls?.Dispose();
            _heroes.Dispose();
            _visuals.Dispose();
        }
    }

    // Collects overlapped Pickups, plays the chime AudioSource and marks the level won.
    public sealed class PickupSystem : ISystem
    {
        private Query _heroes;
        private Query _pickups;
        private World _world;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.pickup").Order(10).Doc("collects overlapped Pickups and plays the chime");

        public void OnCreate(World world)
        {
            _world = world;
            _heroes = world.Query<Hero, Transform>();
            _pickups = world.Query<Pickup, Transform>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            int total = 0;
            foreach (var pChunk in _pickups.Chunks) total += pChunk.Count;

            foreach (var hChunk in _heroes.Chunks)
            {
                var heroes = hChunk.Get<Hero>();
                var hTransforms = hChunk.Get<Transform>();
                for (int hi = 0; hi < hChunk.Count; ++hi)
                {
                    ref Hero h = ref heroes[hi];
                    Entity heroEntity = hChunk.Entities[hi];
                    Vec3 hp = hTransforms[hi].position;
                    foreach (var pChunk in _pickups.Chunks)
                    {
                        var pickups = pChunk.Get<Pickup>();
                        var pTransforms = pChunk.Get<Transform>();
                        for (int pi = 0; pi < pChunk.Count; ++pi)
                        {
                            ref Pickup p = ref pickups[pi];
                            if (p.collected != 0) continue;
                            Vec3 pp = pTransforms[pi].position;
                            if (!PlatformerRules.OverlapsPickup(hp.x, hp.y, h.half_width, h.half_height, pp.x, pp.y, p.radius)) continue;
                            p.collected = 1;
                            h.collected += 1;
                            if (_world.Has<SpriteRenderer>(pChunk.Entities[pi]))
                            {
                                _world.Get<SpriteRenderer>(pChunk.Entities[pi]).layers = 0u;
                            }
                            if (_world.Has<AudioSource>(heroEntity))
                            {
                                AudioSources.Play(_world, heroEntity);
                            }
                        }
                    }
                    if (PlatformerRules.HasWon(h.collected, total)) h.won = 1;
                }
            }
        }

        public void OnDestroy()
        {
            _heroes.Dispose();
            _pickups.Dispose();
        }
    }

    // Shows the collected count and win banner in the HUD labels.
    public sealed class HudSystem : ISystem
    {
        private Query _heroes;
        private Query _pickups;
        private Query _huds;
        private World _world;
        private Label? _count;
        private Label? _win;
        private int _shownCollected = -1;
        private int _shownTotal = -1;
        private int _shownWon = -1;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.hud").Group(SystemGroup.Presentation).Doc("shows the collected count and win banner in the HUD");

        public void OnCreate(World world)
        {
            _world = world;
            _heroes = world.Query<Hero>();
            _pickups = world.Query<Pickup>();
            _huds = world.Query<UiDocument>();
            FindHud();
        }

        private void FindHud()
        {
            foreach (var chunk in _huds.Chunks)
            {
                if (chunk.Count == 0) continue;
                Document? document = EntityDocuments.Get(_world, chunk.Entities[0]);
                if (document == null) return;
                _count = document.Root.Find("count") as Label;
                _win = document.Root.Find("win") as Label;
                if (document.Root.Find("version") is Label version) version.Text = Application.Version;
                if (document.Root.Find("credits") is Button credits) credits.Clicked += CreditsSystem.Open;
                return;
            }
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_count is not { IsAlive: true }) { _count = null; _win = null; _shownCollected = -1; _shownTotal = -1; _shownWon = -1; FindHud(); }
            if (_count == null) return;
            int total = 0;
            foreach (var chunk in _pickups.Chunks) total += chunk.Count;
            foreach (var chunk in _heroes.Chunks)
            {
                if (chunk.Count == 0) continue;
                ref readonly Hero h = ref chunk.Get<Hero>()[0];
                if (h.collected != _shownCollected || total != _shownTotal)
                {
                    _shownCollected = h.collected;
                    _shownTotal = total;
#pragma warning disable JAGE0001
                    _count.Text = h.collected + " / " + total;
#pragma warning restore JAGE0001
                }
                if (_win != null && h.won != _shownWon)
                {
                    _shownWon = h.won;
                    _win.Text = h.won != 0 ? "YOU WIN" : "";
                }
                return;
            }
        }

        public void OnDestroy()
        {
            _heroes.Dispose();
            _pickups.Dispose();
            _huds.Dispose();
        }
    }
}
