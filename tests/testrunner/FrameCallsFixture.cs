// The engine calls a game may make every frame allocate nothing while what they read is unchanged (manual 22, "Calls a game makes every frame").
using System;
using Jage;
using Jage.Input;
#if JAGE_ENGINE_SERVICES
using Jage.Rendering;
#endif
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerPassingFrameCalls
    {
#if JAGE_ENGINE_SERVICES
        static readonly Vec4[] Wind = new Vec4[8];
#endif

        // the least of three rounds of 1 000 calls after a warm round (a round the runtime's tiering compiles may count its own bytes)
        internal static long Least(Action calls)
        {
            for (int i = 0; i < 1000; ++i) calls();
            long least = long.MaxValue;
            for (int round = 0; round < 3; ++round)
            {
                var before = ThreadAllocations.StartEmpty();
                for (int i = 0; i < 1000; ++i) calls();
                least = Math.Min(least, before.Bytes);
            }
            return least;
        }

        [Test]
        public void TheKeyboardLayoutAndItsVersionAllocateNothingWhileTheLayoutStays()
        {
            Expect.True(Engine.Attached, "the runner's engine answers");
            var keyboard = Keyboard.Current;
            int version = keyboard.LayoutVersion;
            string layout = keyboard.Layout;
            Expect.Equal(0L, Least(() => { _ = keyboard.Layout; _ = keyboard.LayoutVersion; }), "Keyboard.Layout and LayoutVersion");
            Expect.Equal(version, keyboard.LayoutVersion);
            Expect.True(ReferenceEquals(layout, keyboard.Layout), "the same string while the layout stays");
        }

        [Test]
        public void TheLanguageAndItsListsAllocateNothingWhileTheVersionStays()
        {
            var loc = LocalizationManager.Current;
            ulong version = loc.Version;
            string code = loc.LanguageCode;
            Expect.Equal(0L, Least(() => { _ = loc.Version; _ = loc.LanguageCode; _ = loc.Sources; _ = loc.Languages; _ = loc.CurrentLanguage; }),
                "LanguageCode, Version, Sources, Languages and CurrentLanguage");
            Expect.Equal(version, loc.Version);
            Expect.True(ReferenceEquals(code, loc.LanguageCode), "the same code string while the version stays");
        }

#if JAGE_ENGINE_SERVICES
        [Test]
        public void AVectorArrayOfAnUnchangedLengthIsCopiedIntoTheKeptArray()
        {
            for (int i = 0; i < Wind.Length; ++i) Wind[i] = new Vec4(i, 0, 0, 1);
            Expect.Equal(0L, Least(() => ShaderGlobals.SetVectorArray("_FrameCallsWind", Wind)), "SetVectorArray of 8 values");
            Wind[3] = new Vec4(9, 9, 9, 9);
            ShaderGlobals.SetVectorArray("_FrameCallsWind", Wind);
            Expect.Equal(9f, ShaderGlobals.GetVectorArray("_FrameCallsWind")[3].x, "the kept array holds the newest values");
        }

        [Test]
        public void TheNamesOfMeshesTexturesAndMaterialsAllocateNothing()
        {
            var material = new Material("Lit") { Name = "frame-calls" };
            var texture = new RuntimeTexture(4, 4) { Name = "frame-calls" };
            var mesh = new Mesh { Name = "frame-calls" };
            Expect.Equal(0L, Least(() => { _ = material.Name; _ = texture.Name; _ = mesh.Name; }), "Material, Texture and Mesh.Name");
        }
#endif

#if JAGE_ENGINE_SERVICES
        // every read of an element's inline style: the getters of ElementStyle parse the value in place, no string per read
        [Test]
        public void TheInlineStyleReadsAllocateNothing()
        {
            var e = new Jage.UI.Element();
            var s = e.Style;
            s.Display = Jage.UI.Display.None; s.Position = Jage.UI.Position.Absolute; s.Visibility = Jage.UI.Visibility.Hidden; s.Overflow = Jage.UI.Overflow.Hidden;
            s.Left = 3; s.Top = Jage.UI.Length.Percent(25); s.Width = 120; s.Height = Jage.UI.Length.Auto; s.MarginTop = 2; s.PaddingLeft = 4;
            s.BorderTopWidth = 1.5f; s.BorderColor = new Color(0.25f, 0.5f, 1f, 0.75f); s.BorderTopLeftRadius = 6;
            s.FlexDirection = Jage.UI.FlexDirection.RowReverse; s.FlexWrap = Jage.UI.FlexWrap.Wrap; s.FlexGrow = 2; s.FlexBasis = Jage.UI.Length.Percent(50);
            s.AlignItems = Jage.UI.Align.Center; s.AlignSelf = Jage.UI.Align.Stretch; s.JustifyContent = Jage.UI.Justify.SpaceEvenly;
            s.BackgroundColor = new Color(1f, 0f, 0f, 1f); s.Color = new Color(0f, 1f, 0f, 0.5f); s.FontSize = 18; s.Opacity = 0.5f; s.WhiteSpace = Jage.UI.WhiteSpace.NoWrap;
            s.Rotate = Jage.UI.Angle.FromDegrees(30); s.Scale = new Vec2(2, 0.5f); s.TooltipDelay = 0.25f;
            s.TransformOrigin = new Jage.UI.Offset(Jage.UI.Length.Percent(10), 4); s.Translate = new Jage.UI.Offset(12.5f, Jage.UI.Length.Percent(33.333332f));
            s.FontStyle = Jage.UI.FontStyle.BoldAndItalic; s.TextPlacement = Jage.UI.TextPlacement.MiddleRight;
            var reads = new (string name, Action read)[]
            {
                ("Display", () => _ = s.Display), ("Position", () => _ = s.Position), ("Visibility", () => _ = s.Visibility), ("Overflow", () => _ = s.Overflow),
                ("Left, Top, Width and Height", () => { _ = s.Left; _ = s.Top; _ = s.Width; _ = s.Height; }), ("MarginTop and PaddingLeft", () => { _ = s.MarginTop; _ = s.PaddingLeft; }),
                ("BorderTopWidth", () => _ = s.BorderTopWidth), ("BorderColor", () => _ = s.BorderColor), ("BorderTopLeftRadius", () => _ = s.BorderTopLeftRadius),
                ("FlexDirection", () => _ = s.FlexDirection), ("FlexWrap", () => _ = s.FlexWrap), ("FlexGrow and FlexBasis", () => { _ = s.FlexGrow; _ = s.FlexBasis; }),
                ("AlignItems and AlignSelf", () => { _ = s.AlignItems; _ = s.AlignSelf; }), ("JustifyContent", () => _ = s.JustifyContent),
                ("BackgroundColor and Color", () => { _ = s.BackgroundColor; _ = s.Color; }), ("FontSize and Opacity", () => { _ = s.FontSize; _ = s.Opacity; }), ("WhiteSpace", () => _ = s.WhiteSpace),
                ("Rotate", () => _ = s.Rotate), ("Scale", () => _ = s.Scale), ("TooltipDelay", () => _ = s.TooltipDelay), ("TransformOrigin", () => _ = s.TransformOrigin),
                ("Translate", () => _ = s.Translate), ("FontStyle", () => _ = s.FontStyle), ("TextPlacement", () => _ = s.TextPlacement), ("BackgroundImage", () => _ = s.BackgroundImage),
            };
            long total = 0;
            foreach (var (name, read) in reads)
            {
                long bytes = Least(read);
                total += bytes;
                if (bytes != 0) Console.WriteLine("ElementStyle.{0}: {1} bytes a read", name, bytes / 1000.0);
            }
            Expect.Equal(0L, total, "the ElementStyle reads");
            // the values read back as written
            Expect.True(s.Display == Jage.UI.Display.None && s.Position == Jage.UI.Position.Absolute && s.Visibility == Jage.UI.Visibility.Hidden && s.Overflow == Jage.UI.Overflow.Hidden, "the keywords");
            Expect.True(s.Left.Value == 3 && s.Top.Value == 25 && s.Top.Unit == Jage.UI.LengthUnit.Percent && s.Width.Value == 120 && s.Height.Keyword == Jage.UI.Keyword.Auto, "the lengths: {0} {1} {2}", s.Left.Value, s.Top.Value, s.Width.Value);
            Expect.True(s.BorderTopWidth == 1.5f && s.FlexGrow == 2 && s.FontSize == 18 && s.Opacity == 0.5f && s.TooltipDelay == 0.25f, "the numbers");
            var border = s.BorderColor.Value;
            Expect.True(MathF.Abs(border.r - 0.25f) < 0.01f && MathF.Abs(border.b - 1f) < 0.01f && MathF.Abs(border.a - 0.75f) < 0.01f, "the border colour {0}", border);
            Expect.True(s.FlexDirection == Jage.UI.FlexDirection.RowReverse && s.FlexWrap == Jage.UI.FlexWrap.Wrap && s.AlignItems == Jage.UI.Align.Center && s.AlignSelf == Jage.UI.Align.Stretch && s.JustifyContent == Jage.UI.Justify.SpaceEvenly && s.WhiteSpace == Jage.UI.WhiteSpace.NoWrap, "the flex keywords");
            Expect.True(s.Scale.x == 2 && s.Scale.y == 0.5f, "scale");
            Expect.True(s.TransformOrigin.X.Value == 10 && s.TransformOrigin.Y.Value == 4 && s.Translate.X.Value == 12.5f && s.Translate.Y.Value == 33.333332f && s.Translate.Y.Unit == Jage.UI.LengthUnit.Percent, "origin and translate");
            Expect.True(s.FontStyle == Jage.UI.FontStyle.BoldAndItalic && s.TextPlacement == Jage.UI.TextPlacement.MiddleRight && s.BackgroundImage == null, "font style, placement and image");
            var color = s.Color.Value; var background = s.BackgroundColor.Value;
            Expect.True(MathF.Abs(color.g - 1f) < 0.01f && MathF.Abs(color.a - 0.5f) < 0.01f && MathF.Abs(background.r - 1f) < 0.01f && background.a == 1f, "the colours");
            Expect.True(s.MarginTop.Value == 2 && s.PaddingLeft.Value == 4 && s.BorderTopLeftRadius.Value == 6 && s.FlexBasis.Value == 50 && s.FlexBasis.Unit == Jage.UI.LengthUnit.Percent, "margin, padding, radius and basis");
            // an element without inline values reads the defaults
            var bare = new Jage.UI.Element().Style;
            Expect.True(bare.Opacity == 1 && bare.TooltipDelay == 0.5f && bare.Scale.x == 1 && bare.Scale.y == 1 && bare.TransformOrigin.X.Value == 50 && bare.TransformOrigin.Y.Unit == Jage.UI.LengthUnit.Percent, "the unset defaults");
            Expect.True(bare.Display == Jage.UI.Display.Flex && bare.Left.Keyword == Jage.UI.Keyword.Unset && !bare.Color.IsSet && bare.FontStyle == Jage.UI.FontStyle.Normal && bare.TextPlacement == Jage.UI.TextPlacement.TopLeft, "the unset keywords");
        }

        // each transform reads back what its setter wrote, and every unit the engine takes for it reads as the same value
        [Test]
        public void TheInlineTransformsReadBackInTheirUnits()
        {
            var e = new Jage.UI.Element();
            var s = e.Style;
            foreach (float degrees in new[] { 30f, -45f, 0f, 720.5f, 0.001f })
            {
                s.Rotate = Jage.UI.Angle.FromDegrees(degrees);
                Expect.True(MathF.Abs(s.Rotate.Degrees - degrees) < 1e-3f, "rotate written as {0} degrees reads {1}", degrees, s.Rotate.Degrees);
            }
            foreach (var (text, degrees) in new[] { ("90", 90f), ("90deg", 90f), ("0.25turn", 90f), ("100grad", 90f), ("1.5707964rad", 90f), ("none", 0f) })
            {
                e.SetStyle("rotate"u8, text);
                Expect.True(MathF.Abs(s.Rotate.Degrees - degrees) < 1e-3f, "rotate: {0} reads {1} degrees", text, s.Rotate.Degrees);
            }
            s.Scale = new Vec2(-1.5f, 0.25f);
            Expect.True(s.Scale.x == -1.5f && s.Scale.y == 0.25f, "scale {0}", s.Scale);
            e.SetStyle("scale"u8, "150% 25%");
            Expect.True(s.Scale.x == 1.5f && s.Scale.y == 0.25f, "scale in percent {0}", s.Scale);
            e.SetStyle("scale"u8, "2");
            Expect.True(s.Scale.x == 2 && s.Scale.y == 2, "one factor {0}", s.Scale);
            s.Translate = new Jage.UI.Offset(-12.5f, Jage.UI.Length.Percent(40));
            Expect.True(s.Translate.X.Value == -12.5f && s.Translate.X.Unit == Jage.UI.LengthUnit.Pixel && s.Translate.Y.Value == 40 && s.Translate.Y.Unit == Jage.UI.LengthUnit.Percent, "translate");
            s.TransformOrigin = new Jage.UI.Offset(Jage.UI.Length.Percent(25), 7.5f);
            Expect.True(s.TransformOrigin.X.Value == 25 && s.TransformOrigin.X.Unit == Jage.UI.LengthUnit.Percent && s.TransformOrigin.Y.Value == 7.5f && s.TransformOrigin.Y.Unit == Jage.UI.LengthUnit.Pixel, "transform origin");
            e.SetStyle("font-size"u8, "18px");
            e.SetStyle("tooltip-delay"u8, "250ms");
            Expect.True(s.FontSize == 18 && s.TooltipDelay == 0.25f, "font size {0} and tooltip delay {1}", s.FontSize, s.TooltipDelay);
        }

        // a colour reads in every form the engine takes, a side its part of a shorthand; what has no value of its own is unset, never black or 0
        [Test]
        public void TheInlineColoursAndShorthandsReadBack()
        {
            var e = new Jage.UI.Element();
            var s = e.Style;
            foreach (var (text, r, g, b, a) in new[] { ("#ff8800", 255, 136, 0, 1f), ("#f80", 255, 136, 0, 1f), ("#ff880033", 255, 136, 0, 0.2f), ("#f803", 255, 136, 0, 0.2f), ("orange", 255, 165, 0, 1f), ("red", 255, 0, 0, 1f), ("transparent", 0, 0, 0, 0f), ("rgb(255, 136, 0)", 255, 136, 0, 1f), ("rgb(255 136 0)", 255, 136, 0, 1f), ("rgba(255,136,0,0.2)", 255, 136, 0, 0.2f) })
            {
                e.SetStyle("color"u8, text);
                var c = s.Color.Value;
                Expect.True(s.Color.IsSet && MathF.Abs(c.r - r / 255f) < 1e-4f && MathF.Abs(c.g - g / 255f) < 1e-4f && MathF.Abs(c.b - b / 255f) < 1e-4f && MathF.Abs(c.a - a) < 1e-4f, "color: {0} reads {1}", text, c);
                s.Color = s.Color;
                Expect.True(s.Color.IsSet && s.Color.Value == c, "{0} written back reads {1}, not {2}", text, s.Color.Value, c);
            }
            foreach (string text in new[] { "var(--ink)", "rgb(1, 2)", "no-colour" })
            {
                e.SetStyle("color"u8, text);
                Expect.True(!s.Color.IsSet, "color: {0} reads as set", text);
            }
            e.SetStyle("margin"u8, "1px 20%");
            e.SetStyle("border-width"u8, "1px 2px 3px");
            e.SetStyle("border-color"u8, "red #0000ff");
            e.SetStyle("border-radius"u8, "4px");
            e.SetStyle("flex"u8, "2 3 40px");
            Expect.True(s.MarginTop.Value == 1 && s.MarginLeft.Value == 20 && s.MarginLeft.Unit == Jage.UI.LengthUnit.Percent && s.BorderBottomWidth == 3 && s.BorderLeftWidth == 2 && s.BorderBottomRightRadius.Value == 4, "the sides of a shorthand");
            Expect.True(s.BorderTopColor.Value.r == 1 && s.BorderLeftColor.Value.b == 1 && !s.BorderColor.IsSet, "the border colours");
            Expect.True(s.FlexGrow == 2 && s.FlexShrink == 3 && s.FlexBasis.Value == 40, "flex");
            s.MarginTop = 7;
            Expect.True(s.MarginTop.Value == 7 && s.MarginBottom.Value == 1, "a side set after its shorthand");
            e.SetStyle("left"u8, "var(--gap)");
            Expect.True(s.Left.Keyword == Jage.UI.Keyword.Unset, "a length from a variable");
        }

#endif

        // a key's label on the current layout: the same string while the layout stays, read again when it changes
        [Test]
        public void AKeysLabelAllocatesNothingWhileTheLayoutStays()
        {
            var keyboard = Keyboard.Current;
            var z = keyboard[Key.Z];
            string label = z.DisplayName;
            Expect.Equal(0L, Least(() => { _ = z.DisplayName; _ = keyboard[Key.A].DisplayName; _ = keyboard[Key.Space].DisplayName; }), "Key.DisplayName of three keys");
            Expect.True(ReferenceEquals(label, z.DisplayName), "the same string while the layout stays");
            Expect.True(label.Length > 0, "a label: {0}", label);
        }

        // each world keeps its own list: two worlds' first takes on two threads at once, 64 times over fresh worlds; each thread destroys its world
        [Test]
        public void TwoWorldsTakeTheirEventsFromTwoThreadsAtOnce()
        {
            for (int round = 0; round < 64; ++round)
            {
                var worlds = new[] { World.CreateWorld(), World.CreateWorld() };
                var lists = new object?[4];
                var faults = new Exception?[2];
                using var start = new System.Threading.Barrier(2);
                var threads = new System.Threading.Thread[2];
                for (int t = 0; t < 2; ++t)
                {
                    int me = t;
                    threads[t] = new System.Threading.Thread(() =>
                    {
                        try
                        {
                            start.SignalAndWait();
                            for (int i = 0; i < 200; ++i)
                            {
                                lists[me] = Jage.Physics.TakeEvents(worlds[me]);
                                lists[2 + me] = Jage.Csg.TakeEvents(worlds[me]);
                            }
                        }
                        catch (Exception e) { faults[me] = e; }
                        finally
                        {
                            try { worlds[me].DestroyWorld(); }
                            catch (Exception e) { faults[me] ??= e; }
                        }
                    });
                    threads[t].Start();
                }
                foreach (var thread in threads) thread.Join();
                Expect.True(faults[0] == null && faults[1] == null, $"round {round}: {faults[0]} {faults[1]}");
                Expect.True(lists[0] != null && lists[1] != null && !ReferenceEquals(lists[0], lists[1]), "a list of each world's own");
                Expect.True(lists[2] != null && lists[3] != null && !ReferenceEquals(lists[2], lists[3]), "a list of each world's own");
            }
        }

        [Test]
        public void TheFramePumpsAllocateNothingWithoutEvents()
        {
            World world = TestRun.World;
            Expect.Equal(0L, Least(() => { Capture.Pump(); Ar.PumpStations(world); _ = Jage.Input.Input.Text; }), "Capture.Pump, Ar.PumpStations and Input.Text");
            Expect.Equal(0L, Least(() => { _ = Jage.Physics.TakeEvents(world); _ = Jage.Csg.TakeEvents(world); }), "Physics.TakeEvents and Csg.TakeEvents without events");
            Expect.Equal(0, Jage.Physics.TakeEvents(world).Count + Jage.Csg.TakeEvents(world).Count);
        }
    }

    // with the bound project (scripting.test_runner_project): a scene load that waits makes the scene pump run every frame
    public class RunnerProjectSceneWait
    {
        [FrameTest]
        public System.Collections.IEnumerator ThePumpAllocatesNothingWhileASceneLoadWaits()
        {
            World world = TestRun.World;
            var load = Scenes.LoadAsync(world, "Arena", SceneMode.Additive, false, false);
            int completed = 0;
            load.Completed += _ => ++completed;
            Expect.False(load.IsDone, "the load waits for its activation");
            Expect.Equal(0L, RunnerPassingFrameCalls.Least(() => Scenes.Pump(world)), "Scenes.Pump while a load waits");
            Expect.Equal(0, completed);
            load.AllowActivation = true;
            // the runner's fixed clock brings the scene in at the next frame
            yield return Wait.Frames(1);
            Scenes.Pump(world);
            Expect.Equal(1, completed, "the load completes at the frame after activation is allowed");
        }
    }
}
