using System.IO;
using Jage;
using Jage.Framework;
using Jage.Input;
using Jage.Rendering;
using Jage.UI;

[assembly: Game(typeof(Harbour.Game))]
namespace Harbour;

public sealed class Game : IGame
{
    public void Setup(GameSetup game)
    {
        var args = Application.CommandLineArgs;
        for (int i = 0; i + 1 < args.Length; ++i)
            if (args[i] == "--trace") game.Add(new HudProbe(args[i + 1]));
    }
}

internal sealed class HudProbe(string path) : ISystem
{
    private readonly InputActionMap _play = new("Play");
    private Hud _hud = null!;
    private static readonly string[] Notices = ["A", "B", "C", "D", "C"];
    private static readonly Vec2[] Sizes = [new(960, 600), new(360, 680)];
    private RuntimeTexture _icon = null!;
    private int _frame;
    private bool _failed;
    private Element Part(string name) => _hud.Document.Root.Find(name)!;
    private string Text(string name) => ((Label)Part(name)).Text;
    private void Check(bool ok, string detail)
    {
        if (ok || _failed) return;
        File.WriteAllText(path, detail);
        _failed = true;
    }

    public void Declare(SystemBuilder b) => b.Name("hud-test").Group(SystemGroup.Presentation).Doc("Check HUD parts");
    public void OnCreate(World world) => _icon = new RuntimeTexture(2, 2);
    public void OnDestroy()
    {
        _icon.Destroy();
        _play.Dispose();
    }

    public void OnUpdate(ref SystemContext ctx)
    {
        if (_failed) return;
        ++_frame;
        if (_frame == 1)
        {
            _hud = Hud.Open()!;
            if (_hud == null) { Check(false, "load"); return; }
            Check(Hud.Open() == _hud && _hud.Document.SortingOrder < 1000, "ownership");
            var use = _play.Add("Use", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
            var pad = _play.Add("Alt", InputActionKind.Button).Bind("<Gamepad>/buttonWest");
            _play.Enable();
            _hud.KeyHint(use, "Jump");
            _hud.Interaction(use, "Open", pad);
            use.SetBinding(0, "<Keyboard>/f");
            Check(Part("key").GetAttribute("glyph-keyboard") == "key/f" &&
                  Part("interaction").GetAttribute("glyph-keyboard") == "key/f", "rebound glyph");
            _hud.Target("Pilot", 1.5f, _icon);
            Check(((Image)Part("portrait")).Texture == _icon, "portrait");
            _hud.Progress(0.25f, "Repair");
            _hud.NamePlate(2, "Scout", new Vec2(170, 140), 0.6f);
            _hud.OutlinedText(1, "Dock", new Vec2(300, 240));
            for (int i = 0; i < 10; ++i) _hud.Damage(10 + i, new Vec2(360, 240), 0.2f);
            foreach (var msg in Notices) _hud.Notice(msg, 0.2f);
            Check(Text("notice-0") == "C" && Text("notice-1") == "D" && Text("notice-2") == "B", "notice order");
            Settings.Bool("subtitles.enabled").Value = true;
            Settings.Bool("subtitles.speaker").Value = true;
            Settings.Bool("subtitles.captions").Value = false;
            _hud.Caption("Bell", sound: true);
            Check(Part("caption").Style.Display == Display.None, "sound preference");
            Settings.Bool("subtitles.captions").Value = true;
            Check(Part("caption").Style.Display == Display.Flex && Text("caption") == "Bell", "sound caption");
            _hud.Caption("Look up", "Ada", 0.2f);
            Check(Text("caption") == "Ada: Look up", "caption");
            Settings.Bool("subtitles.enabled").Value = false;
            Check(Part("caption").Style.Display == Display.None, "caption preference");
            Settings.Bool("subtitles.enabled").Value = true;
            _hud.Document.SafeInsets = new Insets(8, 8, 20, 8);
            foreach (var size in Sizes)
            {
                _hud.Document.SetSize(size.x, size.y);
                _hud.Document.Update();
                Check(Part("target-fill").WorldBound.width > 0 &&
                      Part("target-fill").WorldBound.width == Part("target-track").WorldBound.width &&
                      Part("progress-fill").Style.Width.Value == 25 && Text("percent") == "25%", "bar layout");
                Check(((InputPrompt)Part("key")).Image.WorldBound.width == 26 &&
                      ((InputPrompt)Part("interaction")).Image.WorldBound.height == 26, "glyph layout");
                Check(Part("key").WorldBound.y >= Part("caption").WorldBound.Max.y &&
                      Part("key").WorldBound.Max.y <= size.y, "hint layout");
            }
            Check(Text("plate-2-name") == "Scout" && Part("plate-2").Style.Left.Value == 170 &&
                  Text("text-1") == "Dock" && Part("plate-2").Picking == Picking.Ignore, "world labels");
            Check(Part("damage").ChildCount == 8 && Text("damage-1") == "19", "bounded numbers");
            _hud.NamePlate(2, "", default);
            _hud.Target("");
            Check(((Image)Part("portrait")).Texture == null, "portrait clear");
            _hud.Progress(-1);
            Check(Part("plate-2").Style.Display == Display.None && Part("target").Style.Display == Display.None &&
                  Part("progress").Style.Display == Display.None, "hide parts");
        }
        if (_frame == 3)
        {
            Check(Part("safe").Style.Bottom.Value == 20 && Part("damage-1").Style.Top.Value < 240, "insets and rise");
            Check(Part("caption").Style.Opacity is > 0 and < 1, "caption fade");
            Settings.Bool("accessibility.reduced_motion").Value = true;
            Check(Part("caption").Style.Opacity == 1, "steady caption");
        }
        if (_frame == 7)
        {
            Check(Part("damage-1").Style.Top.Value == 240, "reduced motion");
            Check(Part("interaction").GetAttribute("glyph-gamepad") == "pad/west" &&
                  Part("key").GetAttribute("glyph-gamepad") == "pad/south", "pad action");
            Check(Menus.OpenControls() && _hud.Document.Root.Style.Display == Display.None, "menu hides HUD");
        }
        if (_frame == 16)
        {
            Menus.Clear();
            Check(_hud.Document.Root.Style.Display == Display.Flex && Part("notice-0").Style.Display == Display.Flex,
                  "paused notice");
        }
        if (_frame == 27)
        {
            Check(Part("notice-0").Style.Display == Display.None && Part("caption").Style.Display == Display.None &&
                  Part("damage-1").Style.Display == Display.None, "expiry");
            _hud.Dispose();
            Check(Hud.Current == null && !_hud.Document.IsValid && Hud.Open() is Hud next && next != _hud, "cleanup");
            if (!_failed) File.WriteAllText(path, "ok");
        }
    }
}
