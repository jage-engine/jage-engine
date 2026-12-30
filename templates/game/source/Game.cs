// __NAME__: the game's entry, its components and systems (JAGE manual, chapter 39).
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.UI;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__
{
    // What turns: the scene's Cube carries one. Degrees per second around the up axis, and the angle reached.
    [Component("Spinner")]
    public partial struct Spinner
    {
        public float degrees_per_second;
        public float angle;
    }

    public sealed class Game : IGame
    {
        public void Setup(GameSetup game)
        {
            game.Add(new SpinSystem());
            game.Add(new WalkerControls());
            game.Add(new FigurePose());
            // a label needs a screen: the test runner and a dedicated server have none
            if (Screen.Width <= 0) return;
            game.Add(new HudSystem());
            game.Add(new CreditsSystem());
        }
    }

    // The rule on its own, so a test calls it without a world.
    public static class Spin
    {
        public const float BoostFactor = 4f;

        public static float Advance(float angle, float degreesPerSecond, float seconds, bool boost)
        {
            float next = angle + degreesPerSecond * (boost ? BoostFactor : 1f) * seconds;
            return next >= 360f ? next - 360f : next;
        }
    }

    // Turns every Spinner around +Y (right-handed, Y-up: +X right, identity Camera looks along -Z, models face +Z; positive yaw turns counter-clockwise from above). Boost (B or pad west) speeds it up.
    public sealed class SpinSystem : ISystem
    {
        private Query _spinners;
        private InputActionMap? _controls;
        private InputAction? _boost;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.spin").Doc("turns every Spinner around the up axis");

        public void OnCreate(World world)
        {
            _spinners = world.Query<Spinner, Transform>();
            // the controls are data a settings screen can rebind: assets/input/controls.actions.json
            string? json = Assets.Text(Assets.FindPath("input/controls.actions.json"));
            if (json == null) return;
            if (!InputActionMap.TryParse(json, out var map, out string error)) { Log.Error("__NAME__", "input/controls.actions.json: " + error); return; }
            _controls = map;
            map.Enable();
            map.TryGet("Boost", out _boost);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            bool boost = _boost != null && _boost.IsPressed;
            foreach (var chunk in _spinners.Chunks)
            {
                var spinners = chunk.Get<Spinner>();
                var transforms = chunk.Get<Transform>();
                for (int i = 0; i < chunk.Count; ++i)
                {
                    spinners[i].angle = Spin.Advance(spinners[i].angle, spinners[i].degrees_per_second, ctx.DeltaTime, boost);
                    transforms[i].rotation = Quat.AxisAngle(Vec3.Up, Maths.Radians(spinners[i].angle));
                }
            }
        }

        public void OnDestroy()
        {
            _controls?.Dispose();
            _spinners.Dispose();
        }
    }

    // The label of the scene's Hud (a UiDocument entity showing assets/ui/hud.xml) shows the first Spinner's angle in whole degrees.
    public sealed class HudSystem : ISystem
    {
        private Query _spinners;
        private Query _huds;
        private World _world;
        private Label? _angle;
        private int _shown = -1;

        public void Declare(SystemBuilder b) => b.Name("__NAME__.hud").Group(SystemGroup.Presentation).Doc("shows the angle in the HUD label");

        public void OnCreate(World world)
        {
            _world = world;
            _spinners = world.Query<Spinner>();
            _huds = world.Query<UiDocument>();
            FindHud();
        }

        // the scene's document once its entity is there; a world without the scene (the frame tests) has none
        private void FindHud()
        {
            foreach (var chunk in _huds.Chunks)
            foreach (var entity in chunk.Entities)
            {
                Document? document = EntityDocuments.Get(_world, entity);
                if (document?.Root.Find("angle") is not Label angle) continue;
                _angle = angle;
                if (document.Root.Find("version") is Label version)
                {
                    version.Text = Application.Version;
                    version.AddClass("plate");
                }
                if (document.Root.Find("credits") is Button credits) credits.Clicked += CreditsSystem.Open;
                return;
            }
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            // a disabled, re-enabled or restyled Hud is a new document: its labels are found again
            if (_angle is not { IsAlive: true }) { _angle = null; _shown = -1; FindHud(); }
            if (_angle == null) return;
            foreach (var chunk in _spinners.Chunks)
            {
                if (chunk.Count == 0) continue;
                int degrees = (int)chunk.Get<Spinner>()[0].angle;
                if (degrees == _shown) return;
                _shown = degrees;
                // a new string only when the number changes
#pragma warning disable JAGE0001
                _angle.Text = degrees + " DEGREES";
#pragma warning restore JAGE0001
                return;
            }
        }

        public void OnDestroy()
        {
            _spinners.Dispose();
            _huds.Dispose();
        }
    }
}
