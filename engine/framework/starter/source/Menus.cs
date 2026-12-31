using Jage;
using Jage.Framework;
using Jage.UI;

namespace __NAME__;

public abstract class GameMenu : Jage.Framework.Screen
{
    protected override void OnCreate()
    {
        Button("options").Clicked += () => Settings.Open(group: "audio");
        Button("quit").Clicked += async () =>
        {
            if (await Menus.Confirm("menu.quit.ask", confirm: "menu.quit", destructive: true))
                Application.Quit();
        };
    }
}

[ScreenAttribute("main", "ui/menus/main.xml")]
public sealed class MainMenu : GameMenu
{
    protected override void OnCreate()
    {
        base.OnCreate();
        Button("play").Clicked += Play;
        Button("credits").Clicked += () => Credits.Open();
    }

    private static void Play()
    {
        Menus.Clear();
        if (Hud.Open() is Hud overlay)
        {
            if (!Menus.ApplyTheme(overlay.Document)) Log.Error("__NAME__", "Could not apply the HUD theme");
            overlay.Notice(LocalizationManager.Current.Localize("hud.ready"));
        }
        var hud = new Document { SortingOrder = 900 };
        if (!hud.Load(Assets.FindPath("ui/menus/pause-button.xml")) ||
            !Menus.ApplyTheme(hud) || hud.Root.Find<Button>("open-pause") is not Button pause)
        {
            Log.Error("__NAME__", "Could not load the pause button");
            hud.Destroy();
            return;
        }
        pause.Clicked += () => Menus.Push<PauseMenu>();
        Menus.Changed += () => hud.Root.Style.Display = Menus.IsOpen ? Display.None : Display.Flex;
    }
}

[ScreenAttribute("pause", "ui/menus/pause.xml")]
public sealed class PauseMenu : GameMenu
{
    protected override void OnCreate()
    {
        base.OnCreate();
        Button("resume").Clicked += Menus.Pop;
    }
}
