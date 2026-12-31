using System.IO;
using Jage;
using Jage.Framework;
using Jage.UI;

[assembly: Game(typeof(Northstar.Game))]
namespace Northstar;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        var args = Application.CommandLineArgs;
        for (int i = 0; i + 1 < args.Length; ++i)
            if (args[i] == "--trace") game.Add(new ThemeTrace(args[i + 1]));
    }
}

internal sealed class ThemeTrace(string path) : ISystem
{
    private int _frame;
    private Color32 _accent, _row;
    public void Declare(SystemBuilder b) => b.Name("theme-test").Group(SystemGroup.Presentation).Doc("Check theme propagation");

    private static Color32 Background(Element root, string name) => root.Find(name)!.ComputedStyle.BackgroundColor;

    private void RecordMenu(Jage.Framework.Screen screen)
    {
        var button = screen.Root.Find("play")!;
        var box = button.WorldBound;
        var art = screen.Root.Find("key-art");
        if (box.height < 48 || box.x < 0 || box.y < 0 || art == null || art.WorldBound.width <= 0 ||
            (art.WorldBound.x < box.Max.x && art.WorldBound.Max.y > box.y))
        {
            File.WriteAllText(path, "main layout");
            return;
        }
        _accent = Background(screen.Root, "play");
        _row = Background(screen.Root, "options");
        File.WriteAllText(path, $"{_accent.r:x2}{_accent.g:x2}{_accent.b:x2} {box.height}");
    }

    private bool LoadingMatches()
    {
        var doc = new Document();
        bool loaded = doc.Load(Assets.FindPath("ui/menus/loading.xml")) && Menus.ApplyTheme(doc);
        doc.SetSize(390, 844);
        if (loaded && doc.Root.Find("loading-fill") is Element fill)
        {
            fill.Style.Width = Length.Percent(50);
            doc.Update();
            loaded = fill.WorldBound.width > 0 && Background(doc.Root, "loading-fill").Equals(_accent);
        }
        else loaded = false;
        doc.Destroy();
        return loaded && !Menus.ApplyTheme(doc);
    }

    private void RecordHud(Hud hud)
    {
        if (!LoadingMatches()) { File.AppendAllText(path, " loading"); return; }
        if (!Background(hud.Document.Root, "progress-fill").Equals(_accent)) { File.AppendAllText(path, " progress"); return; }
        foreach (var doc in Document.All)
            if (doc.Root.Find("open-pause") is Button && Background(doc.Root, "open-pause").Equals(_row))
            {
                File.AppendAllText(path, " matched");
                return;
            }
        File.AppendAllText(path, " pause");
    }

    public void OnUpdate(ref SystemContext ctx)
    {
        ++_frame;
        if (_frame == 12 && Menus.Current is MainMenu menu) RecordMenu(menu);
        if (_frame == 18) Hud.Current?.Progress(0.5f);
        if (_frame == 21 && Hud.Current is Hud hud) RecordHud(hud);
    }
}
