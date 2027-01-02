// __NAME__ tests on Jage.Testing: `jage script test --project <this project>` compiles and runs them (JAGE manual, chapter 39).
using System;
using System.Collections;
using System.Collections.Generic;
using System.IO;
using System.Text.Json;
using Jage;
using Jage.Components;
using Jage.Input;
using Jage.Testing;

[assembly: PlayMode]

namespace __NAME__.Tests
{
    public class PlatformerTests : InputFixture
    {
        [Test]
        public void OverlapsPickupDetectsBodyAndGemContact()
        {
            Expect.True(PlatformerRules.OverlapsPickup(0f, -2f, 0.38f, 0.5f, 0.6f, -1.5f, 0.55f));
            Expect.False(PlatformerRules.OverlapsPickup(0f, -2f, 0.38f, 0.5f, 2.0f, -1.5f, 0.55f));
        }

        [Test]
        public void HasWonRequiresEveryGemInTheRoom()
        {
            Expect.False(PlatformerRules.HasWon(0, 0));
            Expect.False(PlatformerRules.HasWon(4, 5));
            Expect.True(PlatformerRules.HasWon(5, 5));
        }

        [FrameTest]
        public IEnumerator RecordedKeysPlayTheRoomAndWin()
        {
            World world = TestRun.World;
            Scene scene = Scenes.Load(world, "main");
            Expect.True(scene.IsValid, "main scene did not load");

            string scriptPath = Path.Combine(Application.DataPath, "tests", "play.input.json");
            Expect.True(File.Exists(scriptPath), "tests/play.input.json not found");
            var events = new List<(int Frame, Key Key, bool Down)>();
            int lastFrame = 0;
            using (JsonDocument doc = JsonDocument.Parse(File.ReadAllText(scriptPath)))
            {
                foreach (JsonElement row in doc.RootElement.EnumerateArray())
                {
                    int frame = row.GetProperty("frame").GetInt32();
                    if (frame > lastFrame) lastFrame = frame;
                    if (row.TryGetProperty("down", out JsonElement down))
                        events.Add((frame, ParseKey(down.GetString()!), true));
                    else if (row.TryGetProperty("up", out JsonElement up))
                        events.Add((frame, ParseKey(up.GetString()!), false));
                }
            }

            Keyboard kb = Keyboard.Current!;
            var held = new HashSet<Key>();
            int totalFrames = Math.Max(lastFrame, 180);
            for (int frame = 1; frame <= totalFrames; ++frame)
            {
                bool changed = false;
                for (int i = 0; i < events.Count; ++i)
                {
                    if (events[i].Frame != frame) continue;
                    if (events[i].Down) changed |= held.Add(events[i].Key);
                    else changed |= held.Remove(events[i].Key);
                }
                if (changed)
                {
                    var keys = new Key[held.Count];
                    held.CopyTo(keys);
                    Input.Inject(kb, new KeyboardState(keys));
                }
                yield return Wait.Frames(1);
            }
            Input.Inject(kb, new KeyboardState());

            int collected = 0, won = 0;
            uint chimes = 0;
            using (Query heroes = world.Query<Hero, AudioSource>())
            {
                foreach (var chunk in heroes.Chunks)
                {
                    if (chunk.Count == 0) continue;
                    collected = chunk.Get<Hero>()[0].collected;
                    won = chunk.Get<Hero>()[0].won;
                    chimes = chunk.Get<AudioSource>()[0].play_serial;
                }
            }

            float camX = -999f;
            using (Query cameras = world.Query<Camera2D, Transform>())
            {
                foreach (var chunk in cameras.Chunks)
                {
                    if (chunk.Count == 0) continue;
                    camX = chunk.Get<Transform>()[0].position.x;
                }
            }

            Expect.Equal(5, collected);
            Expect.Equal(1, won);
            Expect.Equal(5u, chimes);
            Expect.True(camX > -1.0f, "Camera2D did not follow Hero across the room");
            Expect.NotEqual(0UL, world.Hash);
        }

        [Test]
        public void TheProjectReportsItsOwnVersion()
        {
            Expect.NotEmpty(Application.Version);
            Expect.NotEqual(Application.EngineVersion, Application.Version);
        }

        private static Key ParseKey(string name) => name switch
        {
            "A" => Key.A,
            "D" => Key.D,
            "Space" => Key.Space,
            _ => throw new InvalidOperationException("unexpected key in tests/play.input.json: " + name),
        };
    }
}
