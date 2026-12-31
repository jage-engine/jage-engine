// Log lines formatted on the stack (manual 22, "Logging"), run by the test runner's acceptance.
using System;
using Jage;
using Jage.Collections;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerPassingLogText
    {
        static int Format(int tick, float x, FixedString32Bytes name)
        {
            LogText line = $"tick {tick}: captain {name} at {x:F2} [{tick,5}] [{name,-6}]";
            return line.ToString().Length;
        }

        static int FormatOnly(int tick, float x, FixedString32Bytes name)
        {
            LogText line = $"tick {tick}: captain {name} at {x:F2} [{tick,5}] [{name,-6}]";
            return line.Length;
        }

        [Test]
        public void AnInterpolatedLineFormatsWithTheInvariantCultureAndAlignment()
        {
            LogText line = $"tick {7}: captain {new FixedString32Bytes("Anne")} at {1.5f:F2} [{7,5}] [{new FixedString32Bytes("Bart"),-6}]";
            Expect.Equal("tick 7: captain Anne at 1.50 [    7] [Bart  ]", line.ToString());
        }

        [Test]
        public void ALineFormatsWithoutAManagedAllocation()
        {
            var name = new FixedString32Bytes("Anne");
            int sum = Format(1, 0.5f, name);
            long least = long.MaxValue;
            for (int round = 0; round < 4; ++round)
            {
                var before = ThreadAllocations.StartEmpty();
                for (int i = 0; i < 256; ++i) sum += FormatOnly(i, i * 0.5f, name);
                least = Math.Min(least, before.Bytes);
            }
            Expect.Equal(0L, least, "256 lines with an int, a float and a fixed string, the least of four rounds");
            Expect.True(sum > 0);
        }

        [Test]
        public void ALineLongerThanItsBufferEndsInThreeDots()
        {
            string word = new('x', 300);
            LogText line = $"{word}{word}";
            string text = line.ToString();
            Expect.Equal(LogText.Capacity, text.Length);
            Expect.True(text.EndsWith("xx...", StringComparison.Ordinal));
        }

        [Test]
        public void LogInfoToTheEngineAllocatesNothingWithoutAListener()
        {
            var name = new FixedString32Bytes("Anne");
            using var paused = LogExpect.Pause();
            for (int i = 0; i < 8; ++i) Log.Info("logtext", $"warm {i}: captain {name} at {i * 0.5f:F2}");
            long least = long.MaxValue;
            for (int round = 0; round < 4; ++round)
            {
                var before = ThreadAllocations.StartEmpty();
                for (int i = 0; i < 256; ++i) Log.Info("logtext", $"tick {i}: captain {name} at {i * 0.5f:F2}");
                least = Math.Min(least, before.Bytes);
            }
            Expect.True(Engine.Attached, "the runner's engine takes the lines");
            Expect.Equal(0L, least, "256 Log.Info lines through diag_emit to the engine's sink, the least of four rounds");
        }

        [Test]
        public void AValueLongerThanTheRestOfTheLineIsCutAfterWhatFits()
        {
            var big = new FixedString4096Bytes(new string('y', 600));
            LogText line = $"value {big} end";
            string text = line.ToString();
            Expect.Equal(LogText.Capacity, text.Length);
            Expect.True(text.StartsWith("value yyy", StringComparison.Ordinal) && text.EndsWith("yy...", StringComparison.Ordinal), text[^12..]);
            Expect.Equal(-1, text.IndexOf('\0'), "no unwritten character");
            LogText shorter = $"{new string('x', 500)}{1234567890123L}{"tail"}";
            string cut = shorter.ToString();
            Expect.Equal(-1, cut.IndexOf('\0'), "no unwritten character after a number that does not fit");
            Expect.True(cut.EndsWith("...", StringComparison.Ordinal) && cut.Length <= LogText.Capacity);
        }

        [Test]
        public void NestedPausesAttachTheListenerOnceAgain()
        {
            using (LogExpect.Pause())
            using (LogExpect.Pause())
                Log.Info("logtext", "while paused twice");
            LogExpect.Message(Severity.Error, "after two pauses");
            Log.Error("logtext", "after two pauses");
        }

        [Test]
        public void LogInfoWithAnInterpolatedLineReachesTheLog()
        {
            LogExpect.Message(Severity.Info, "body player-12 gold 990");
            int gold = 990;
            Log.Info("trade", $"body player-{12} gold {gold}");
        }
    }
}
