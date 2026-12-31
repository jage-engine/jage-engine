// A PlayMode suite whose game is no reference of its own (a test assembly whose game reference the compiler dropped): the runner finds the game in an assembly beside it (manual chapter 22, "Test runner").
using Jage;
using Jage.Testing;

[assembly: PlayMode]

namespace RunnerBeside
{
    public sealed class RunnerBesideTests
    {
        [Test]
        public void TheGameBesideRuns() => Expect.True(World.Default.IsValid, "the session's world exists");
    }
}
