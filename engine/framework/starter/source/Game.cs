using Jage;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__;

public sealed class Game : IGame
{
    public void Setup(GameSetup game) { }
}
