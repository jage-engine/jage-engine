using Jage;
using Jage.UI;

[assembly: Game(typeof(__NAME__.Game))]

namespace __NAME__;

public sealed class Game : IGame
{
    public void Setup(GameSetup game) => game.Add(new ScreenSystem());
}

public sealed class ScreenSystem : ISystem
{
    private Document? _screen;
    public void Declare(SystemBuilder b) => b.Name("portrait").Group(SystemGroup.Presentation);
    public void OnCreate(World world)
    {
        _screen = new Document();
        if (!_screen.Load(Assets.FindPath("ui/home.xml"))) Log.Error("portrait", "Cannot load title");
    }
    public void OnUpdate(ref SystemContext ctx) { }
    public void OnDestroy() => _screen?.Destroy();
}
