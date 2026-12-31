// The game's own command line (manual 29, "The session bootstrap"), run by the test runner's acceptance.
using Jage;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerPassingGameArguments
    {
        [Test]
        public void ABuiltServersOwnServerFlagNeverNamesTheServer()
        {
            string[] built = { "/game/jage-player", "--server", "--", "--server", "harbour", "--port", "0" };
            Expect.Equal("harbour", SessionBootstrap.Arg(built, "--server"));
            Expect.Equal("0", SessionBootstrap.Arg(built, "--port"));
            Expect.Equal("harbour", ServerSettings.FromArguments(built)?.Name);
        }

        [Test]
        public void TheGameReadsOnlyTheWordsAfterThePlayersSeparator()
        {
            string[] serve = { "jage", "serve", "project", "--frames", "30", "--", "--world", "/tmp/world" };
            Expect.Equal("/tmp/world", SessionBootstrap.Arg(serve, "--world"));
            Expect.Null(SessionBootstrap.Arg(serve, "--frames"));
        }

        [Test]
        public void AListWithoutASeparatorIsTheGamesAndAnOptionIsNoValue()
        {
            string[] own = { "--server", "harbour", "--kill-y", "-5" };
            Expect.Equal("harbour", SessionBootstrap.Arg(own, "--server"));
            Expect.Equal("-5", SessionBootstrap.Arg(own, "--kill-y"));
            Expect.Null(SessionBootstrap.Arg(new[] { "jage-player", "--server", "--frames", "30" }, "--server"));
        }

        [Test]
        public void AFlagCountsOnlyAmongTheGamesWords()
        {
            string[] before = { "jage", "serve", "project", "--no-release-gate", "--", "--server", "harbour" };
            string[] after = { "jage", "serve", "project", "--", "--server", "harbour", "--no-release-gate" };
            Expect.False(SessionBootstrap.Flag(before, "--no-release-gate"));
            Expect.True(ServerSettings.FromArguments(before)?.ReleaseGate ?? false);
            Expect.False(ServerSettings.FromArguments(after)?.ReleaseGate ?? true);
            Expect.True(SessionBootstrap.Flag(new[] { "--no-release-gate" }, "--no-release-gate"));
        }
    }
}
