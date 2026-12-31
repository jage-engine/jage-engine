// __NAME__: a 2D platformer template with sprite platforms, a character, five pick-ups and a HUD (JAGE manual, chapter 39).
using System;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.UI;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__
{
    // The player character: horizontal speed, jump speed, gravity, box half-extents and collected count.
    [Component("Mover")]
    public partial struct Mover
    {
        public float vx;
        public float vy;
        public float speed;
        public float jump_speed;
        public float gravity;
        public float half_width;
        public float half_height;
        public int grounded;
        public int collected;
    }

    // A solid axis-aligned sprite platform: its half-extents, which the Transform's scale multiplies.
    [Component("Platform")]
    public partial struct Platform
    {
        public float half_width;
        public float half_height;
    }

    // A collectible pick-up in the level.
    [Component("Pickup")]
    public partial struct Pickup
    {
        public float radius;
        public int collected;
    }

    public readonly struct SolidBox
    {
        public readonly float X;
        public readonly float Y;
        public readonly float HalfWidth;
        public readonly float HalfHeight;

        public SolidBox(float x, float y, float halfWidth, float halfHeight)
        {
            X = x;
            Y = y;
            HalfWidth = halfWidth;
            HalfHeight = halfHeight;
        }
    }

    public struct BodyState
    {
        public float X;
        public float Y;
        public float Vx;
        public float Vy;
        public bool Grounded;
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

    // Plain arithmetic platformer rule so tests run it directly without a world.
    public static class Platformer
    {
        // A contact thinner than this is a touch: rounding after a push out never counts as an overlap on the other axis.
        private const float Skin = 1e-3f;

        public static BodyState Step(
            BodyState body,
            float moveInput,
            bool jumpPressed,
            float speed,
            float jumpSpeed,
            float gravity,
            float halfWidth,
            float halfHeight,
            float dt,
            ReadOnlySpan<SolidBox> solids)
        {
            float clamped = moveInput < -1f ? -1f : (moveInput > 1f ? 1f : moveInput);
            body.Vx = clamped * speed;
            body.X += body.Vx * dt;
            for (int i = 0; i < solids.Length; ++i)
            {
                SolidBox s = solids[i];
                if (!Overlaps(body.X, body.Y, halfWidth, halfHeight - Skin, s.X, s.Y, s.HalfWidth, s.HalfHeight)) continue;
                if (body.Vx > 0f) body.X = s.X - s.HalfWidth - halfWidth;
                else if (body.Vx < 0f) body.X = s.X + s.HalfWidth + halfWidth;
                body.Vx = 0f;
            }

            if (body.Grounded && jumpPressed)
            {
                body.Vy = jumpSpeed;
                body.Grounded = false;
            }
            body.Vy -= gravity * dt;
            body.Y += body.Vy * dt;
            body.Grounded = false;

            for (int i = 0; i < solids.Length; ++i)
            {
                SolidBox s = solids[i];
                if (!Overlaps(body.X, body.Y, halfWidth - Skin, halfHeight, s.X, s.Y, s.HalfWidth, s.HalfHeight)) continue;
                if (body.Vy <= 0f)
                {
                    body.Y = s.Y + s.HalfHeight + halfHeight;
                    body.Vy = 0f;
                    body.Grounded = true;
                }
                else
                {
                    body.Y = s.Y - s.HalfHeight - halfHeight;
                    body.Vy = 0f;
                }
            }
            return body;
        }

        public static bool OverlapsPickup(float px, float py, float halfWidth, float halfHeight, float cx, float cy, float radius)
        {
            float dx = MathF.Max(MathF.Abs(cx - px) - halfWidth, 0f);
            float dy = MathF.Max(MathF.Abs(cy - py) - halfHeight, 0f);
            return dx * dx + dy * dy <= radius * radius;
        }

        private static bool Overlaps(float ax, float ay, float ahw, float ahh, float bx, float by, float bhw, float bhh)
        {
            return MathF.Abs(ax - bx) < ahw + bhw && MathF.Abs(ay - by) < ahh + bhh;
        }
    }

    // Moves every Mover against the scene's Platform boxes using the Move and Jump actions.
    public sealed class MoveSystem : ISystem
    {
        private Query _movers;
        private Query _platforms;
        private World _world;
        private InputActionMap? _controls;
        private InputAction? _move;
        private InputAction? _jump;
        private SolidBox[] _solids = new SolidBox[16];

        public void Declare(SystemBuilder b) => b.Name("__NAME__.move").Doc("steps every Mover with Platformer.Step");

        public void OnCreate(World world)
        {
            _world = world;
            _movers = world.Query<Mover, Transform>();
            _platforms = world.Query<Platform, Transform>();
            string? json = Assets.Text(Assets.FindPath("input/controls.actions.json"));
            if (json != null && InputActionMap.TryParse(json, out var map, out string error))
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
            int count = 0;
            foreach (var chunk in _platforms.Chunks)
            {
                var plats = chunk.Get<Platform>();
                var transforms = chunk.Get<Transform>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    if (count == _solids.Length)
                    {
#pragma warning disable JAGE0001
                        Array.Resize(ref _solids, _solids.Length * 2);
#pragma warning restore JAGE0001
                    }
                    Vec3 at = transforms[i].position;
                    Vec3 scale = transforms[i].scale;
                    _solids[count++] = new SolidBox(at.x, at.y, plats[i].half_width * MathF.Abs(scale.x), plats[i].half_height * MathF.Abs(scale.y));
                }
            }

            float moveInput = _move != null ? _move.Value : 0f;
            bool jumpPressed = _jump != null && _jump.IsPressed;
            ReadOnlySpan<SolidBox> solids = _solids.AsSpan(0, count);

            foreach (var chunk in _movers.Chunks)
            {
                var movers = chunk.Get<Mover>();
                var transforms = chunk.Get<Transform>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    ref Mover m = ref movers[i];
                    ref Transform t = ref transforms[i];
                    BodyState state = new BodyState
                    {
                        X = t.position.x,
                        Y = t.position.y,
                        Vx = m.vx,
                        Vy = m.vy,
                        Grounded = m.grounded != 0,
                    };
                    state = Platformer.Step(state, moveInput, jumpPressed, m.speed, m.jump_speed, m.gravity, m.half_width, m.half_height, ctx.DeltaTime, solids);
                    t.position.x = state.X;
                    t.position.y = state.Y;
                    m.vx = state.Vx;
                    m.vy = state.Vy;
                    m.grounded = state.Grounded ? 1 : 0;
                    if (_world.Has<SpriteRenderer>(chunk.Entities[i]) && (moveInput < -0.05f || moveInput > 0.05f))
                    {
                        _world.Get<SpriteRenderer>(chunk.Entities[i]).flip_x = moveInput < 0f;
                    }
                }
            }
        }

        public void OnDestroy()
        {
            _controls?.Dispose();
            _movers.Dispose();
            _platforms.Dispose();
        }
    }

    // Collects pick-ups overlapped by a Mover and hides their sprites.
    public sealed class PickupSystem : ISystem
    {
        private Query _movers;
        private Query _pickups;
        private World _world;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.pickup").Order(10).Doc("collects overlapped Pickups");

        public void OnCreate(World world)
        {
            _world = world;
            _movers = world.Query<Mover, Transform>();
            _pickups = world.Query<Pickup, Transform>();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            foreach (var mChunk in _movers.Chunks)
            {
                var movers = mChunk.Get<Mover>();
                var mTransforms = mChunk.Get<Transform>();
                for (int mi = 0; mi < mChunk.Count; ++mi)
                {
                    ref Mover m = ref movers[mi];
                    Vec3 mp = mTransforms[mi].position;
                    foreach (var pChunk in _pickups.Chunks)
                    {
                        var pickups = pChunk.Get<Pickup>();
                        var pTransforms = pChunk.Get<Transform>();
                        for (int pi = 0; pi < pChunk.Count; ++pi)
                        {
                            ref Pickup p = ref pickups[pi];
                            if (p.collected != 0) continue;
                            Vec3 pp = pTransforms[pi].position;
                            if (!Platformer.OverlapsPickup(mp.x, mp.y, m.half_width, m.half_height, pp.x, pp.y, p.radius)) continue;
                            p.collected = 1;
                            m.collected += 1;
                            if (_world.Has<SpriteRenderer>(pChunk.Entities[pi]))
                            {
                                _world.Get<SpriteRenderer>(pChunk.Entities[pi]).layers = 0u;
                            }
                        }
                    }
                }
            }
        }

        public void OnDestroy()
        {
            _movers.Dispose();
            _pickups.Dispose();
        }
    }

    // Shows the collected pick-up count in the HUD label.
    public sealed class HudSystem : ISystem
    {
        private Query _movers;
        private Query _pickups;
        private Query _huds;
        private World _world;
        private Label? _count;
        private int _shownCollected = -1;
        private int _shownTotal = -1;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.hud").Group(SystemGroup.Presentation).Doc("shows the collected count in the HUD");

        public void OnCreate(World world)
        {
            _world = world;
            _movers = world.Query<Mover>();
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
                if (document.Root.Find("version") is Label version) version.Text = Application.Version;
                if (document.Root.Find("credits") is Button credits) credits.Clicked += CreditsSystem.Open;
                return;
            }
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_count is not { IsAlive: true }) { _count = null; _shownCollected = -1; _shownTotal = -1; FindHud(); }
            if (_count == null) return;
            int total = 0;
            foreach (var chunk in _pickups.Chunks) total += chunk.Count;
            foreach (var chunk in _movers.Chunks)
            {
                if (chunk.Count == 0) continue;
                int collected = chunk.Get<Mover>()[0].collected;
                if (collected == _shownCollected && total == _shownTotal) return;
                _shownCollected = collected;
                _shownTotal = total;
#pragma warning disable JAGE0001
                _count.Text = collected + " / " + total;
#pragma warning restore JAGE0001
                return;
            }
        }

        public void OnDestroy()
        {
            _movers.Dispose();
            _pickups.Dispose();
            _huds.Dispose();
        }
    }
}
