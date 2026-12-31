using Jage;

[assembly: Game(typeof(Fixture.FixtureGame))]

namespace Fixture
{
    /// <summary>A game with the module's assembly: it enters in the client's player and in the server's, though each lacks the other's types.</summary>
    public sealed class FixtureGame : IGame
    {
        // a warning, since the player prints nothing below one
        public void Setup(GameSetup game) => Log.Warning("fixture", "the fixture's game entered");
    }
}
