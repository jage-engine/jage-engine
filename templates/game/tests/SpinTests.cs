// __NAME__ tests on Jage.Testing: `jage script test --project <this project>` compiles and runs them (JAGE manual, chapter 39).
using System.Collections;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.Testing;

// the game's systems run in every test's world
[assembly: PlayMode]

namespace __NAME__.Tests
{
    public class SpinTests
    {
        [Test]
        public void ASpinnerAdvancesByItsSpeedBoostsAndWrapsAtAFullTurn()
        {
            Expect.Near(45f, Spin.Advance(0f, 90f, 0.5f, false), 1e-4f);
            Expect.Near(45f * Spin.BoostFactor, Spin.Advance(0f, 90f, 0.5f, true), 1e-4f);
            Expect.Near(10f, Spin.Advance(350f, 40f, 0.5f, false), 1e-3f);
        }

        [FrameTest]
        public IEnumerator TheGameTurnsASpinnerInTheWorld()
        {
            World world = TestRun.World;
            Entity cube = world.Create<Spinner, Transform>();
            world.Get<Spinner>(cube).degrees_per_second = 60f;
            yield return Wait.Seconds(1f);
            Expect.Near(60f, world.Get<Spinner>(cube).angle, 0.01f);
            Expect.Near(Maths.Radians(60f), 2f * System.MathF.Asin(world.Get<Transform>(cube).rotation.y), 1e-3f);
        }

        [FrameTest]
        public IEnumerator TheSubtitlePresenterShowsAndClearsACue()
        {
            World world = TestRun.World;
            Entity screen = world.Create<UiDocument>();
            world.Get<UiDocument>(screen) = new UiDocument
            {
                markup = Assets.FindPath("ui/subtitles.xml"),
                stylesheet = Assets.FindPath("ui/subtitles.uss"),
                visible = true, scale = 1, reference_width = 1280, reference_height = 720
            };
            var document = Jage.UI.EntityDocuments.Get(world, screen)!;
            var caption = (Jage.UI.Label)document.Root.Find("subtitle")!;
            var play = Sequences.Play(Assets.FindPath("ui/welcome.sequence.json"), new() { World = world });
            Expect.Equal("Welcome", caption.Text);
            yield return SequenceFrames.Advance(play, 1);
            play.Skip();
            Expect.Equal("", caption.Text);
            play.Stop();
        }

        [Test]
        public void TheProjectReportsItsOwnVersion()
        {
            Expect.NotEmpty(Application.Version);
            Expect.NotEqual(Application.EngineVersion, Application.Version);
        }
    }

    public class WalkerTests : InputFixture
    {
        [FrameTest]
        public IEnumerator TheCharacterTakesInputAndJumpsOffTheFloor()
        {
            World world = TestRun.World;
            Entity floor = world.Create<Transform, Collider>();
            world.Get<Transform>(floor).position.y = -0.5f;
            world.Get<Collider>(floor).size = new Vec3(20, 1, 20);
            Entity body = world.Create<Transform, CharacterMotor, ThirdPerson, CharacterCommand, ThirdPersonInput>();
            Entity view = world.Create<CameraRig, FreeCamera>();
            world.Get<CameraRig>(view).target = body;
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.W));
            yield return Wait.Seconds(0.5f);
            Expect.True(world.Get<Transform>(body).position.z > 0.5f);
            Expect.True(world.Get<CharacterMotor>(body).grounded);
            // the view looks along +z, so its right is -x
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.D));
            yield return Wait.Seconds(0.5f);
            Expect.True(world.Get<Transform>(body).position.x < -0.5f);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.W, Key.Space));
            yield return Wait.Seconds(0.1f);
            Expect.True(world.Get<ThirdPerson>(body).air == AirPhase.Jump);
            Expect.True(world.Get<Transform>(body).position.y > 0.2f);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.V, Key.W));
            yield return Wait.Seconds(0.1f);
            Expect.True(world.Get<FreeCamera>(view).enabled);
            Expect.Near(0f, world.Get<CharacterCommand>(body).y, 0.001f);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.C));
            yield return Wait.Seconds(0.1f);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.V, Key.C));
            yield return Wait.Seconds(0.1f);
            Expect.False(world.Get<FreeCamera>(view).enabled);
            Expect.True(world.Get<ThirdPerson>(body).crouched);
        }

        [FrameTest]
        public IEnumerator TheFigureWalksTheWayItGoesAndJumpsAndCrouches()
        {
            World world = TestRun.World;
            Entity floor = world.Create<Transform, Collider>();
            world.Get<Transform>(floor).position.y = -0.5f;
            world.Get<Collider>(floor).size = new Vec3(20, 1, 20);
            Entity body = world.Create<Transform, CharacterMotor, ThirdPerson, CharacterCommand, ThirdPersonInput>();
            world.Add<CapsuleMotion>(body);
            world.Add<FootPlacement>(body);
            world.Get<FootPlacement>(body).foot_height = 0.12f;
            world.Add<FootLock>(body);
            world.Get<FootLock>(body).source = FootContactSource.Markers;
            world.Add<Animator>(body);
            world.Get<Animator>(body).graph = Assets.FindPath("models/figure/figure.animgraph.json");
            world.Get<Animator>(body).avatar = Assets.FindPath("models/figure/figure.avatar.json");
            Entity view = world.Create<CameraRig, FreeCamera>();
            world.Get<CameraRig>(view).target = body;
            var figure = Jage.Animation.Animators.Of(world, body);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.W));
            yield return Wait.Seconds(0.5f);
            Expect.Near(4f, figure.GetFloat("Speed"), 0.2f, "the figure does not run at the speed it goes");
            Expect.True(figure.TryGetBone("UpperLeg.L", out var left) & figure.TryGetBone("UpperLeg.R", out var right), "the figure has no legs");
            // it goes along +z, so its left is +x
            Expect.Greater(left[0, 3] - right[0, 3], 0.2f, "the figure does not look the way it goes");
            Jage.Input.Input.Inject(Keyboard.Current, default);
            yield return Wait.Seconds(0.4f);
            Expect.True(figure.TryGetBone("Foot.L", out left) & figure.TryGetBone("Foot.R", out right), "the figure has no feet");
            Expect.Near(left[2, 3], right[2, 3], 0.02f, "the figure stops in a stride");
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.Space));
            yield return Wait.Seconds(0.15f);
            Expect.True(figure.GetCurrentStateInfo(0).IsName("Jump"), "the figure does not jump");
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.C));
            yield return Wait.Seconds(1.5f);
            Expect.True(figure.GetCurrentStateInfo(0).IsName("Crouch"), "the figure does not land and crouch");
        }

        [FrameTest]
        public IEnumerator ARebindingTakesTheNextKeyInARunWithoutAWindow()
        {
            using var map = new InputActionMap("rebind-test");
            InputAction dash = map.Add("Dash", InputActionKind.Button).Bind("<Keyboard>/b");
            map.Enable();
            RebindOperation listening = dash.StartRebind(0);
            yield return Wait.Seconds(0.05f);
            Expect.True(listening.State == RebindState.Waiting);
            Jage.Input.Input.Inject(Keyboard.Current, new KeyboardState(Key.N));
            yield return Wait.Seconds(0.05f);
            Expect.True(listening.State == RebindState.Completed);
            Expect.Equal("<Keyboard>/n", dash.Bindings[0].Path);
        }
    }
}
