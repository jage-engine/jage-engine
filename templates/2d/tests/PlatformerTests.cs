// __NAME__ tests on Jage.Testing: `jage script test --project <this project>` compiles and runs them (JAGE manual, chapter 39).
using System.Collections;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.Testing;

[assembly: PlayMode]

namespace __NAME__.Tests
{
    public class PlatformerTests
    {
        [Test]
        public void AJumpRisesAndLandsOnAPlatform()
        {
            SolidBox[] solids =
            {
                new SolidBox(0f, -2.5f, 6.5f, 0.4f),
                new SolidBox(2.2f, -0.8f, 1.4f, 0.25f),
            };
            BodyState body = new BodyState { X = 0f, Y = -1.6f, Grounded = true };
            float peak = body.Y;
            for (int f = 0; f < 60; ++f)
            {
                float move = f < 28 ? 1f : 0f;
                body = Platformer.Step(body, move, f == 0, 5f, 8.5f, 20f, 0.38f, 0.5f, 1f / 60f, solids);
                if (body.Y > peak) peak = body.Y;
            }
            Expect.True(peak > 0.1f);
            Expect.True(body.Grounded);
            Expect.Near(-0.05f, body.Y, 1e-3f);
        }

        [Test]
        public void AWallStopsHorizontalMovement()
        {
            SolidBox[] solids =
            {
                new SolidBox(0f, -2.5f, 6.5f, 0.4f),
                new SolidBox(2.0f, -1.0f, 0.25f, 1.5f),
            };
            BodyState body = new BodyState { X = 0f, Y = -1.6f, Grounded = true };
            for (int f = 0; f < 60; ++f)
            {
                body = Platformer.Step(body, 1f, false, 5f, 8.5f, 20f, 0.38f, 0.5f, 1f / 60f, solids);
            }
            Expect.Near(2.0f - 0.25f - 0.38f, body.X, 1e-3f);
            Expect.Near(0f, body.Vx, 1e-4f);
        }

        [Test]
        public void WalkingIntoAStepNeverLiftsTheBodyOntoIt()
        {
            SolidBox[] solids =
            {
                new SolidBox(0f, -2.5f, 6.5f, 0.4f),
                new SolidBox(4.3f, -0.9f, 1.2f, 0.25f),
            };
            for (int side = -1; side <= 1; side += 2)
            {
                BodyState body = new BodyState { X = 4.3f + side * 2f, Y = -1.6f, Grounded = true };
                for (int f = 0; f < 120; ++f)
                {
                    body = Platformer.Step(body, -side, false, 5f, 8.5f, 20f, 0.38f, 0.5f, 1f / 60f, solids);
                    Expect.Near(-1.6f, body.Y, 1e-3f);
                }
                Expect.Near(4.3f + side * (1.2f + 0.38f), body.X, 1e-3f);
            }
        }

        [FrameTest]
        public IEnumerator WalkingRightCollectsTheFirstPickup()
        {
            World world = TestRun.World;
            Entity ground = world.Create<Platform, Transform>();
            world.Get<Transform>(ground).position = new Vec3(0f, -2.5f, 0f);
            world.Get<Platform>(ground).half_width = 6.5f;
            world.Get<Platform>(ground).half_height = 0.4f;

            Entity hero = world.Create<Mover, Transform>();
            world.Get<Transform>(hero).position = new Vec3(-4.0f, -1.6f, 0f);
            ref Mover m = ref world.Get<Mover>(hero);
            m.speed = 5.0f;
            m.jump_speed = 8.5f;
            m.gravity = 20.0f;
            m.half_width = 0.38f;
            m.half_height = 0.5f;
            m.grounded = 1;

            Entity pickup = world.Create<Pickup, Transform>();
            world.Get<Transform>(pickup).position = new Vec3(-1.6f, -1.55f, 0f);
            world.Get<Pickup>(pickup).radius = 0.55f;

            Keyboard kb = Keyboard.Current!;
            Input.Inject(kb, new KeyboardState(Key.D));
            yield return Wait.Seconds(0.6f);
            Input.Inject(kb, new KeyboardState());
            yield return Wait.Frames(1);

            Expect.Equal(1, world.Get<Pickup>(pickup).collected);
            Expect.Equal(1, world.Get<Mover>(hero).collected);
        }

        [FrameTest]
        public IEnumerator AScaledPlatformCarriesTheHeroUpToItsEnd()
        {
            World world = TestRun.World;
            Entity platform = world.Create<Platform, Transform>();
            world.Get<Transform>(platform).scale = new Vec3(2f, 3f, 1f);
            world.Get<Platform>(platform).half_width = 1.4f;
            world.Get<Platform>(platform).half_height = 0.25f;

            Entity hero = world.Create<Mover, Transform>();
            world.Get<Transform>(hero).position = new Vec3(2.7f, 1.6f, 0f);
            ref Mover m = ref world.Get<Mover>(hero);
            m.gravity = 20.0f;
            m.half_width = 0.38f;
            m.half_height = 0.5f;

            yield return Wait.Seconds(0.6f);

            Expect.Near(3f * 0.25f + 0.5f, world.Get<Transform>(hero).position.y, 1e-3f);
            Expect.Equal(1, world.Get<Mover>(hero).grounded);
        }

        [Test]
        public void TheProjectReportsItsOwnVersion()
        {
            Expect.NotEmpty(Application.Version);
            Expect.NotEqual(Application.EngineVersion, Application.Version);
        }
    }
}
