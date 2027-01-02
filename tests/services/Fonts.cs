// Fonts loaded at run time and a language's fallback order through the C# surface (manual 13, "Fonts from C#").
using System;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using Jage;
using Jage.UI;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int WorldUi(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var w = r.World;
            var actor = w.Create<Jage.Components.Transform, Jage.Components.WorldLabel>();
            var plate = new Jage.Components.WorldLabel { text = EngineMemory.Intern("Quinn"), layers = 1, enabled = true };
            w.Set(actor, plate);
            var doc = WorldLabels.Document(w);
            var e = new Label { Text = "Here" };
            doc.Root.Add(e);
            var settings = new LabelSettings { Moves = 2 };
            uint area = WorldLabels.KeepOut(w, e);
            WorldLabels.RemoveKeepOut(w, area);
            var old = WorldLabels.Attach(w, e, actor, settings);
            r.Put("attached", old.IsValid && area != 0);
            WorldLabels.Detach(old);
            var point = WorldLabels.Attach(w, e, new Vec3d(0, 0, -4), settings);
            WorldLabels.Move(point, new Vec3d(1, 0, -4));
            WorldLabels.Settle(w);
            r.Put("stale", !old.IsValid && point.IsValid && ReferenceEquals(WorldLabels.Document(w), doc));
            WorldLabels.Detach(point);
            var camera = w.Create<Jage.Components.Transform, Jage.Components.Camera>();
            w.Set(camera, new Jage.Components.Camera { layers = 1 });
            var screen = w.Create<Jage.Components.Transform, Jage.Components.WorldPanel>();
            w.Set(screen, new Jage.Components.WorldPanel { line_of_sight = false });
            w.Set(screen, new Jage.Components.Transform { position = new Vec3(0, 0, -2), scale = new Vec3(1, 1, 1), rotation = new Quat(0, 0, 0, 1) });
            var panel = WorldPanels.Document(w, screen);
            var button = new Button { Text = "Camera" };
            button.Style.Height = 64;
            button.Style.Width = 256;
            int pressed = 0;
            button.Clicked += () => pressed++;
            panel.Root.Add(button);
            var slider = new Slider(0, 10);
            slider.Style.Width = 256;
            slider.Style.Height = 48;
            panel.Root.Add(slider);
            var tap = new Ray(new Vec3(-0.25f, 0.19f, 0), new Vec3(0, 0, -1));
            bool picked = WorldPanels.Raycast(w, tap, 4, out var panelHit);
            r.Put("panel", picked && panelHit.Entity.Id == screen.Id && panelHit.Distance == 2 && panelHit.X == 128 && ReferenceEquals(panel, EntityDocuments.Get(w, screen)));
            WorldPanels.Focus(w, screen);
            WorldPanels.Pointer(w, tap, PointerKind.Down, 16);
            WorldPanels.Pointer(w, tap, PointerKind.Up, 16);
            WorldPanels.Pointer(w, tap, PointerKind.Down, 17);
            WorldPanels.Pointer(w, tap, PointerKind.Cancel, 17);
            r.Put("click", pressed == 1 && !WorldPanels.Pointer(w, tap, PointerKind.Down, 1));
            var drag = new Ray(new Vec3(-0.45f, 0.07f, 0), tap.direction);
            var outside = new Ray(new Vec3(2, 0.07f, 0), tap.direction);
            WorldPanels.Pointer(w, drag, PointerKind.Down, 31);
            WorldPanels.Pointer(w, outside, PointerKind.Move, 31);
            WorldPanels.Pointer(w, outside, PointerKind.Up, 31);
            r.Put("drag", slider.Value > 9);
            ThreadAllocations start = default;
            for (int i = 0; i < 128; ++i)
            {
                if (i == 64) start = ThreadAllocations.StartEmpty();
                WorldPanels.Raycast(w, tap, 4, out _);
                WorldLabels.SetText(w, actor, (i % 2 == 0 ? "Market" : "Ferry").AsSpan());
                var h = WorldLabels.Attach(w, e, actor, settings);
                WorldLabels.TryGetState(h, out _);
                WorldLabels.Detach(h);
            }
            long used = start.Bytes;
            r.Put("allocated", used);
            r.Put("original", w.Get<Jage.Components.WorldLabel>(actor).text.hash == plate.text.hash);
        });

        [UnmanagedCallersOnly]
        public static int UiFonts(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var sign = r.World.Create<Jage.Components.Transform, Jage.Components.WorldText>();
            var style = new Jage.Components.WorldText { size = 0.25f, text = EngineMemory.Intern("River Walk") };
            r.World.Set(sign, style);
            WorldTexts.SetText(r.World, sign, "Market".AsSpan());
            var box = WorldTexts.Measure(style, "Market".AsSpan());
            r.Put("sign", box.x > 0 && box.y == 0.3125f && r.World.Get<Jage.Components.WorldText>(sign).text.hash == style.text.hash);
            byte[] bytes = File.ReadAllBytes(r.Out + ".ttf");
            var font = Font.FromBytes("FixtureCyrillic", bytes);
            r.Put("loaded", font != null && font.Name == "FixtureCyrillic");
            r.Put("refused", Font.FromBytes("NoFont", new byte[] { 1, 2, 3, 4 }) == null && Font.Load(default) == null);
            if (font == null) return;
            var doc = new Document(400, 100);
            doc.Load("<UI><Label name=\"ru\" lang=\"ru\" text=\"Привет\"/><Label name=\"en\" lang=\"en\" text=\"Привет\"/></UI>");
            doc.Update();
            var ru = doc.Root.Find<Label>(name: "ru")!;
            var en = doc.Root.Find<Label>(name: "en")!;
            float before = ru.MeasureText("Привет").x;
            var list = Font.Fallbacks("ru");
            list.Add(font);
            r.Put("same", ReferenceEquals(list, Font.Fallbacks("RU")) && Font.Fallbacks("ru").Count == 1);
            r.Put("installed", Font.InstallFallbacks());
            float after = ru.MeasureText("Привет").x, other = en.MeasureText("Привет").x;
            r.Put("measure", string.Create(CultureInfo.InvariantCulture, $"{before != after} {other == before}"));
            r.Put("cleared", Font.SetLanguageFallbacks("ru", Array.Empty<Font>()) && ru.MeasureText("Привет").x == before);
            list.Clear();
            doc.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int UiPackagedAssets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var settings = PanelSettings.FromAsset(Jage.Assets.FindPath("ui/panel.json"));
            r.Put("settings", settings != null);
            if (settings == null) return;
            r.Put("sort", settings.SortingOrder);
            var doc = new Document(64, 64);
            doc.Panel = settings;
            r.Put("doc_sort", doc.SortingOrder);
            r.Put("scale", string.Create(CultureInfo.InvariantCulture, $"{doc.Scale:F2}"));
            doc.Load("<UI><VisualElement name=\"bg\" class=\"panel-bg\"/><Label name=\"base\" class=\"base-font\" text=\"Привет\"/><Label name=\"panel_font\" class=\"panel-font\" text=\"Привет\"/><Label name=\"proj_font\" class=\"proj-font\" text=\"Привет\"/></UI>");
            doc.Update();
            var baseLbl = doc.Root.Find<Label>(name: "base")!;
            var panelLbl = doc.Root.Find<Label>(name: "panel_font")!;
            var projLbl = doc.Root.Find<Label>(name: "proj_font")!;
            float baseW = baseLbl.MeasureText("Привет").x;
            float panelW = panelLbl.MeasureText("Привет").x;
            float projW = projLbl.MeasureText("Привет").x;
            r.Put("fonts", string.Create(CultureInfo.InvariantCulture, $"{panelW != baseW} {projW != baseW} {MathF.Abs(panelW - projW) < 0.01f}"));
            var pixels = new byte[64 * 64 * 4];
            bool waiting = !doc.AllTextDrawn;
            bool rendered = doc.Render(pixels, 64, 64);
            r.Put("whole", waiting && doc.AllTextDrawn);
            int green = 0, dark = 0;
            for (int i = 0; i < pixels.Length; i += 4)
            {
                if (pixels[i + 1] > 180 && pixels[i] < 40 && pixels[i + 2] < 40) ++green;
                if (pixels[i] < 40 && pixels[i + 1] < 40 && pixels[i + 2] < 40 && pixels[i + 3] > 200) ++dark;
            }
            r.Put("render", string.Create(CultureInfo.InvariantCulture, $"{rendered} {green} {dark}"));
            doc.Destroy();
        });

        // the panel's settings loaded a hundred times, as a game does that loads them with each panel it opens
        [UnmanagedCallersOnly]
        public static int UiPanelSettingsAgain(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int fonts = 0;
            for (int i = 0; i < 100; ++i) fonts += PanelSettings.FromAsset(Jage.Assets.FindPath("ui/panel.json"))?.Fonts.Count ?? 0;
            r.Put("fonts", fonts);
        });

        [UnmanagedCallersOnly]
        public static int UiRefusedAssetPaths(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var settings = PanelSettings.FromAsset(Jage.Assets.FindPath("ui/bad_panel.json"));
            r.Put("bad_settings", settings != null && settings.Fonts.Count == 0);
            var doc = new Document(32, 32);
            string absPng = r.Out + ".png";
            doc.Load($"<UI><VisualElement style=\"position: absolute; left: 0px; top: 0px; width: 16px; height: 16px; background-image: url('asset:../outside.png');\"/><VisualElement style=\"position: absolute; left: 16px; top: 0px; width: 16px; height: 16px; background-image: url('asset:{absPng}');\"/></UI>");
            doc.Update();
            var pixels = new byte[32 * 32 * 4];
            bool rendered = doc.Render(pixels, 32, 32);
            int green = 0;
            for (int i = 0; i < pixels.Length; i += 4)
                if (pixels[i + 1] > 180 && pixels[i] < 40 && pixels[i + 2] < 40) ++green;
            r.Put("refused_render", string.Create(CultureInfo.InvariantCulture, $"{rendered} {green}"));
            doc.Destroy();
        });
    }
}
