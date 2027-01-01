// source: w3c2026, own, manual 22 "UI interaction surface"
using System;
using System.Collections;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json.Serialization;
using Jage.Native;
using Jage.Rendering;

[assembly: InternalsVisibleTo("Jage.Framework")]

namespace Jage.UI
{
    /// <summary>Text on a sign in the scene. The displayed value belongs to this entity in this world.</summary>
    public static unsafe class WorldTexts
    {
        public static void SetText(World world, Entity entity, ReadOnlySpan<char> text)
        {
            using var value = new Utf8(text, stackalloc byte[256]);
            Engine.Api->ui_world_text_set(world.Checked, entity.Id, value.Ptr, value.Length);
        }

        /// <summary>Width and height in metres before the Transform scales the sign.</summary>
        public static Vec2 Measure(in Components.WorldText text, ReadOnlySpan<char> value)
        {
            using var line = new Utf8(value, stackalloc byte[256]);
            Components.WorldText style = text;
            Vec2 box = default;
            Engine.Api->ui_world_text_measure(&style, (uint)sizeof(Components.WorldText), line.Ptr, line.Length, &box.x);
            return box;
        }
    }

    public enum Display : byte { Flex, None, Grid }
    public enum GridAutoFlow : byte { Row, Column, RowDense, ColumnDense }
    public enum Position : byte { Relative, Absolute }
    public enum FlexDirection : byte { Column, ColumnReverse, Row, RowReverse }
    public enum FlexWrap : byte { NoWrap, Wrap, WrapReverse }
    public enum Align : byte { Auto, FlexStart, Center, FlexEnd, Stretch }
    public enum Justify : byte { FlexStart, Center, FlexEnd, SpaceBetween, SpaceAround, SpaceEvenly }
    public enum WhiteSpace : byte { Normal, NoWrap, Pre }
    public enum Overflow : byte { Visible, Hidden }
    public enum Visibility : byte { Visible, Hidden }
    /// <summary>Common UI interaction events that play theme sound items.</summary>
    public enum UiSoundEvent : byte { Focus = 0, Press = 1, Confirm = 2, Cancel = 3 }
    public enum FontStyle : byte { Normal, Bold, Italic, BoldAndItalic }
    /// <summary>where text sits in its box: the row, then the column</summary>
    public enum TextPlacement : byte { TopLeft, TopCenter, TopRight, MiddleLeft, MiddleCenter, MiddleRight, BottomLeft, BottomCenter, BottomRight }
    /// <summary>Whether hit testing picks an element (Position) or passes through it (Ignore). Label and InputGlyph default to Ignore until a bubble pointer handler is registered or Picking is set explicitly.</summary>
    public enum Picking : byte { Position, Ignore }
    public enum Keyword : byte { Unset, Auto, None, Initial }
    public enum LengthUnit : byte { Pixel, Percent }
    public enum ScrollMode : byte { Vertical, Horizontal, Both }
    public enum ScrollbarVisibility : byte { Auto, AlwaysVisible, Hidden }
    /// <summary>what a touch drag does at the content's ends</summary>
    public enum TouchScrollBehavior : byte { Unrestricted, Elastic, Clamped }
    public enum ImageScale : byte { Stretch, Fit, Crop }
    /// <summary>How a nine-slice background's edges and middle fill their span: stretched, repeated at slice scale, or rounded to whole tiles.</summary>
    public enum SliceRepeat : byte { Stretch, Repeat, Round }
    public enum LineCap : byte { Butt, Round, Square }
    public enum LineJoin : byte { Miter, Round, Bevel }
    public enum ArcDirection : byte { Clockwise, CounterClockwise }
    /// <summary>which points a filled path covers: a non-zero winding number, or an odd one</summary>
    public enum FillRule : byte { NonZero, OddEven }

    /// <summary>A length of a style property: pixels, a percentage of the containing box, auto, or unset (the stylesheet's value).</summary>
    public readonly struct Length
    {
        public readonly float Value;
        public readonly LengthUnit Unit;
        public readonly Keyword Keyword;
        public Length(float value, LengthUnit unit = LengthUnit.Pixel) { Value = value; Unit = unit; Keyword = (Keyword)255; }
        public Length(Keyword keyword) { Value = 0; Unit = LengthUnit.Pixel; Keyword = keyword; }
        public static Length Percent(float value) => new(value, LengthUnit.Percent);
        public static Length Auto => new(Keyword.Auto);
        public static Length Unset => new(Keyword.Unset);
        public bool IsKeyword => Keyword != (Keyword)255;
        public static implicit operator Length(float px) => new(px);
        public static implicit operator Length(int px) => new(px);
        public static implicit operator Length(Keyword keyword) => new(keyword);

        internal int Format(Span<char> into)
        {
            if (IsKeyword) return Keyword == Keyword.Auto ? Copy("auto", into) : 0;
            Value.TryFormat(into, out int n, "R", CultureInfo.InvariantCulture);
            return n + Copy(Unit == LengthUnit.Percent ? "%" : "px", into.Slice(n));
        }

        internal static int Copy(string s, Span<char> into) { s.AsSpan().CopyTo(into); return s.Length; }
    }

    /// <summary>A colour of a style property, or unset (the stylesheet's value).</summary>
    public readonly struct StyleColor
    {
        public readonly Color Value;
        public readonly bool IsSet;
        public StyleColor(Color c) { Value = c; IsSet = true; }
        public StyleColor(Keyword unset) { Value = default; IsSet = false; }
        public static StyleColor Unset => default;
        public static implicit operator StyleColor(Color c) => new(c);
        /// <summary>a keyword (Unset, Initial) removes the inline colour: the stylesheet's applies</summary>
        public static implicit operator StyleColor(Keyword keyword) => new(keyword);

        internal int Format(Span<char> into)
        {
            if (!IsSet) return 0;
            int n = Length.Copy("rgba(", into);
            n += Channel(Value.r, into.Slice(n)); into[n++] = ',';
            n += Channel(Value.g, into.Slice(n)); into[n++] = ',';
            n += Channel(Value.b, into.Slice(n)); into[n++] = ',';
            Math.Clamp(Value.a, 0f, 1f).TryFormat(into.Slice(n), out int a, "R", CultureInfo.InvariantCulture);
            n += a;
            into[n++] = ')';
            return n;
        }

        private static int Channel(float v, Span<char> into) { ((int)MathF.Round(Math.Clamp(v, 0f, 1f) * 255f)).TryFormat(into, out int n, default, CultureInfo.InvariantCulture); return n; }
    }

    /// <summary>An element's offset from its laid-out place (CSS translate): x and y as lengths, percentages of its own size.</summary>
    public readonly struct Offset
    {
        public readonly Length X, Y;
        public Offset(Length x, Length y) { X = x; Y = y; }
    }

    /// <summary>An angle (painter arcs, rotations).</summary>
    public readonly struct Angle
    {
        public readonly float Radians;
        private Angle(float radians) { Radians = radians; }
        public static Angle FromDegrees(float degrees) => new(degrees * MathF.PI / 180f);
        public static Angle FromRadians(float radians) => new(radians);
        public static Angle FromTurns(float turns) => new(turns * MathF.Tau);
        public float Degrees => Radians * 180f / MathF.PI;
        public static implicit operator Angle(float degrees) => FromDegrees(degrees);
    }

    /// <summary>An element's own children and parent, not redirected to a content container (Element.Hierarchy).</summary>
    public readonly unsafe struct ElementHierarchy
    {
        private readonly Element _e;
        internal ElementHierarchy(Element e) { _e = e; }
        public Element? Parent => _e.Parent;
        public int ChildCount => (int)Engine.Api->ui_element_child_count(_e.Handle);
        public Element this[int index] => Ui.Wrap(Engine.Api->ui_element_child(_e.Handle, (uint)index)) ?? throw new ArgumentOutOfRangeException(nameof(index));
        public IEnumerable<Element> Children { get { int n = ChildCount; for (int i = 0; i < n; ++i) yield return this[i]; } }
        public int IndexOf(Element child) => child.Parent == _e ? (int)Engine.Api->ui_element_index(child.Handle) : -1;
        public void Add(Element child) => Insert(-1, child);
        public void Insert(int index, Element child)
        {
            Ui.Drain();
            if (Engine.Api->ui_element_insert(_e.Handle, index < 0 ? 0xFFFFFFFFu : (uint)index, child.Handle) != 0) Element.Regroup(child);
            StyleSheetSet.ApplyPending();
        }
        public void Remove(Element child) { if (child.Parent == _e) child.RemoveFromParent(); }
        public void RemoveAt(int index) => this[index].RemoveFromParent();
    }

    /// <summary>A computed background image: its source (jage-texture:&lt;id&gt; or a stylesheet's asset:&lt;path&gt;) and the texture it names.</summary>
    public readonly struct Background
    {
        public readonly string Source;
        public Background(string source) { Source = source ?? ""; }
        public bool IsSet => Source.Length > 0;
        public Texture? Texture => Source.StartsWith("jage-texture:", StringComparison.Ordinal)
            ? Texture.Of(ulong.Parse(Source.AsSpan(13), NumberStyles.HexNumber, CultureInfo.InvariantCulture))
            : Source.StartsWith("asset:", StringComparison.Ordinal) ? Texture.FromAsset(Assets.FindPath(Source.Substring(6))) : null;
        public RenderTexture? RenderTexture => Texture as RenderTexture;
    }

    /// <summary>A stylesheet (USS): its name and text; documents and elements add it.</summary>
    [JsonConverter(typeof(AssetJsonConverter<StyleSheet>))]
    public sealed class StyleSheet : IAssetBacked<StyleSheet>
    {
        public string Name { get; }
        public string Text { get; }
        public AssetRef AssetId { get; }
        public StyleSheet(string name, string text) { Name = name; Text = text; }
        private StyleSheet(AssetRef asset, string name, string text) { AssetId = asset; Name = name; Text = text; }
        public static StyleSheet? FromAsset(AssetRef asset)
        {
            if (Assets.Text(asset) is not { } t) return null;
            string path = Assets.Path(asset);
            return new StyleSheet(asset, System.IO.Path.GetFileNameWithoutExtension(path), ResolveUrls(t, System.IO.Path.GetDirectoryName(path) ?? ""));
        }

        /// <summary>url("x.png") relative to the sheet's folder becomes url("asset:&lt;path below assets&gt;"), what a document's images resolve (ui::resolve_stylesheet_urls)</summary>
        public static unsafe string ResolveUrls(string text, string folder)
        {
            if (string.IsNullOrEmpty(text)) return text ?? "";
            if (!Services.Available(Abi.JAGE_SERVICE_UI)) return ResolveUrlsManaged(text, folder ?? "");
            using var t = new Utf8(text, stackalloc byte[256]);
            using var f = new Utf8(folder ?? "", stackalloc byte[128]);
            byte* resolved = null;
            uint n = Engine.Api->ui_stylesheet_resolve_urls(t.Ptr, t.Length, f.Ptr, f.Length, &resolved);
            return NativeText.Take(resolved, n);
        }

        // the same rule where the build carries no UI service (a server)
        private static string ResolveUrlsManaged(string text, string folder)
        {
            return System.Text.RegularExpressions.Regex.Replace(text, @"url\(\s*([""']?)([^""')]+)\1\s*\)", m =>
            {
                string url = m.Groups[2].Value.Trim();
                if (url.Contains(':') || url.StartsWith('/') || url.StartsWith('#')) return m.Value;
                var parts = new List<string>(folder.Replace('\\', '/').Split('/', StringSplitOptions.RemoveEmptyEntries));
                foreach (string part in url.Split('/'))
                {
                    if (part == "..") { if (parts.Count > 0) parts.RemoveAt(parts.Count - 1); }
                    else if (part != "." && part.Length > 0) parts.Add(part);
                }
                return "url(\"asset:" + string.Join('/', parts) + "\")";
            });
        }
    }

    public enum PanelScaleMode : byte { ConstantPixelSize, ConstantPhysicalSize, ScaleWithScreenSize }
    public enum PanelScreenMatchMode : byte { MatchWidthOrHeight, Shrink, Expand }

    /// <summary>How a document draws: into a render texture or onto the screen, cleared or over what is there, and scaled for the screen.</summary>
    [JsonConverter(typeof(AssetJsonConverter<PanelSettings>))]
    public sealed class PanelSettings : IAssetBacked<PanelSettings>, IDisposable
    {
        private readonly List<Font> _loaded = new();  // the fonts this object uses and Dispose ends the use of
        public RenderTexture? TargetTexture { get; set; }
        public bool Clear { get; set; }
        public int SortingOrder { get; set; }
        public Color ClearColor { get; set; } = new(0, 0, 0, 0);
        /// <summary>ScaleWithScreenSize follows the screen with a reference size: MatchWidthOrHeight blends width and height by Match (0 width, 1 height), Shrink fits inside and Expand covers; ConstantPhysicalSize lays out in the platform's points, ConstantPixelSize in the target's pixels.</summary>
        public PanelScaleMode ScaleMode { get; set; }
        public PanelScreenMatchMode ScreenMatchMode { get; set; }
        public bool ScaleWithScreen { get => ScaleMode == PanelScaleMode.ScaleWithScreenSize; set => ScaleMode = value ? PanelScaleMode.ScaleWithScreenSize : PanelScaleMode.ConstantPixelSize; }
        public Vec2 ReferenceSize { get; set; } = new(1920, 1080);
        public float Match { get; set; }
        public float Scale { get; set; } = 1;
        public List<StyleSheet> Theme { get; } = new();
        /// <summary>Theme sound items for focus, press, confirm and cancel events.</summary>
        public UiThemeSounds Sounds { get; } = new();
        public List<Font> Fonts { get; } = new();
        public AssetRef AssetId { get; private set; }
        public string Name { get; set; } = "";

        public PanelSettings Clone()
        {
            var p = new PanelSettings { TargetTexture = TargetTexture, Clear = Clear, SortingOrder = SortingOrder, ClearColor = ClearColor, ScaleMode = ScaleMode, ScreenMatchMode = ScreenMatchMode, ReferenceSize = ReferenceSize, Match = Match, Scale = Scale, AssetId = AssetId, Name = Name };
            p.Theme.AddRange(Theme);
            p.Sounds.CopyFrom(Sounds);
            foreach (Font f in Fonts) p.Fonts.Add(_loaded.Contains(f) ? p.Loaded(f.Again()) : f);
            return p;
        }

        private Font Loaded(Font f)
        {
            _loaded.Add(f);
            return f;
        }

        /// <summary>Ends the use of the fonts its asset named: a font without another user is freed. A document that shows them needs the settings kept.</summary>
        public void Dispose()
        {
            foreach (Font f in _loaded) f.Dispose();
            _loaded.Clear();
        }

        /// <summary>a panel settings asset in the format jage-panel-settings, read by the engine's reader (ui::read_panel_settings)</summary>
        public static unsafe PanelSettings? FromAsset(AssetRef asset)
        {
            string? json = Assets.Text(asset);
            if (json == null) return null;
            string source = Assets.Path(asset);
            if (string.IsNullOrEmpty(source)) source = asset.id.ToString("x16", CultureInfo.InvariantCulture);
            using var j = new Utf8(json, stackalloc byte[256]);
            JageUiPanel panel;
            int sort;
            byte* text = null;
            uint length = 0;
            bool read = Engine.Api->ui_panel_settings_read(j.Ptr, j.Length, &panel, &sort, &text, &length) != 0;
            string lines = NativeText.Take(text, length);
            if (!read)
            {
                Log.Warning("ui", $"panel settings {source}: {lines}");
                return null;
            }
            var p = new PanelSettings
            {
                AssetId = asset, SortingOrder = sort, Clear = panel.clear != 0,
                ClearColor = new Color(panel.clear_r, panel.clear_g, panel.clear_b, panel.clear_a),
                ReferenceSize = new Vec2(panel.reference_width, panel.reference_height), Match = panel.match, Scale = panel.scale,
            };
            (p.ScaleMode, p.ScreenMatchMode) = panel.scale_with_screen switch
            {
                Abi.JAGE_UI_SCALE_WITH_SCREEN_SIZE => (PanelScaleMode.ScaleWithScreenSize, PanelScreenMatchMode.MatchWidthOrHeight),
                Abi.JAGE_UI_SCALE_WITH_SCREEN_SHRINK => (PanelScaleMode.ScaleWithScreenSize, PanelScreenMatchMode.Shrink),
                Abi.JAGE_UI_SCALE_WITH_SCREEN_EXPAND => (PanelScaleMode.ScaleWithScreenSize, PanelScreenMatchMode.Expand),
                Abi.JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE => (PanelScaleMode.ConstantPhysicalSize, PanelScreenMatchMode.MatchWidthOrHeight),
                _ => (PanelScaleMode.ConstantPixelSize, PanelScreenMatchMode.MatchWidthOrHeight),
            };
            if (panel.target_texture != 0) p.TargetTexture = Texture.FromAsset(new AssetRef { id = panel.target_texture }) as RenderTexture;
            var fonts = new List<(string Family, string Path, string Id, string Label)>();
            foreach (string line in lines.Split('\n'))
            {
                string[] f = line.Split('\t');
                if (f[0] == "name" && f.Length > 1 && f[1].Length > 0) p.Name = f[1];
                else if (f[0] == "theme" && f.Length > 1 && f[1].Length > 0) p.AddTheme(Assets.Find(f[1]));
                else if (f[0] == "font" && f.Length > 4) fonts.Add((f[1], f[2], f[3], f[4]));
            }
            if (p.Name.Length == 0) p.Name = System.IO.Path.GetFileNameWithoutExtension(Assets.Path(asset));
            p.AddFonts(fonts, source);
            return p;
        }

        // a panel settings font table: each entry registers its font bytes under its declared family through the asset store
        private void AddFonts(List<(string Family, string Path, string Id, string Label)> fonts, string source)
        {
            foreach (var (declared, path, id, label) in fonts)
            {
                AssetRef asset = id.Length > 0 ? Assets.Find(id) : path.Length > 0 ? Assets.FindPath(path) : default;
                if (asset.id == 0)
                {
                    Log.Warning("ui", $"panel settings {source}: font entry '{label}' did not resolve");
                    continue;
                }
                string family = declared.Length > 0 ? declared : System.IO.Path.GetFileNameWithoutExtension(path.Length > 0 ? path : Assets.Path(asset));
                if (string.IsNullOrEmpty(family))
                {
                    Log.Warning("ui", $"panel settings {source}: font entry '{label}' has no family");
                    continue;
                }
                if (Assets.Bytes(asset) is not { Length: > 0 } bytes)
                {
                    Log.Warning("ui", $"panel settings {source}: font entry '{label}' read no bytes");
                    continue;
                }
                if (Font.FromBytes(family, bytes) is { } loaded) Fonts.Add(Loaded(loaded));
            }
        }

        // a theme asset (format jage-ui-theme): its sounds and stylesheets by path, in order
        private void AddTheme(AssetRef theme)
        {
            if (Assets.Text(theme) is not { } json) return;
            string source = Assets.Path(theme);
            using var doc = System.Text.Json.JsonDocument.Parse(json);
            var root = doc.RootElement;
            if (root.ValueKind != System.Text.Json.JsonValueKind.Object) { Log.Warning("ui", $"ui theme {source}: root is not a JSON object"); return; }
            if (root.TryGetProperty("format", out var fmt) && fmt.ValueKind != System.Text.Json.JsonValueKind.Null)
            {
                if ((fmt.ValueKind == System.Text.Json.JsonValueKind.String ? fmt.GetString() : null) != "jage-ui-theme") { Log.Warning("ui", $"ui theme {source}: expected format jage-ui-theme"); return; }
            }
            var parsed = new UiThemeSounds();
            bool soundsOk = true;
            if (root.TryGetProperty("sound_bus", out var topBus) && topBus.ValueKind != System.Text.Json.JsonValueKind.Null)
            {
                if (topBus.ValueKind != System.Text.Json.JsonValueKind.String) { Log.Warning("ui", $"ui theme {source}: key 'sound_bus' is not a text"); soundsOk = false; }
                else parsed.Bus = topBus.GetString();
            }
            if (soundsOk && root.TryGetProperty("sounds", out var sounds) && sounds.ValueKind != System.Text.Json.JsonValueKind.Null)
            {
                if (sounds.ValueKind != System.Text.Json.JsonValueKind.Object) { Log.Warning("ui", $"ui theme {source}: key 'sounds' is not an object"); soundsOk = false; }
                else
                {
                    foreach (var prop in sounds.EnumerateObject())
                    {
                        if (prop.Value.ValueKind == System.Text.Json.JsonValueKind.Null) continue;
                        if (prop.Value.ValueKind != System.Text.Json.JsonValueKind.String) { Log.Warning("ui", $"ui theme {source}: sounds.{prop.Name} is not a text"); soundsOk = false; break; }
                        switch (prop.Name)
                        {
                            case "focus": parsed.Focus = prop.Value.GetString(); break;
                            case "press": parsed.Press = prop.Value.GetString(); break;
                            case "confirm": parsed.Confirm = prop.Value.GetString(); break;
                            case "cancel": parsed.Cancel = prop.Value.GetString(); break;
                            case "bus": parsed.Bus = prop.Value.GetString(); break;
                            default: Log.Warning("ui", $"ui theme {source}: unknown sounds key '{prop.Name}'"); soundsOk = false; break;
                        }
                        if (!soundsOk) break;
                    }
                }
            }
            if (soundsOk)
            {
                if (parsed.Focus != null) Sounds.Focus = parsed.Focus;
                if (parsed.Press != null) Sounds.Press = parsed.Press;
                if (parsed.Confirm != null) Sounds.Confirm = parsed.Confirm;
                if (parsed.Cancel != null) Sounds.Cancel = parsed.Cancel;
                if (parsed.Bus != null) Sounds.Bus = parsed.Bus;
            }
            if (!root.TryGetProperty("stylesheets", out var sheets) || sheets.ValueKind != System.Text.Json.JsonValueKind.Array) return;
            foreach (var s in sheets.EnumerateArray())
                if (s.GetString() is { Length: > 0 } path && StyleSheet.FromAsset(Assets.FindPath(path)) is { } sheet) Theme.Add(sheet);
        }

        internal JageUiPanel Native() => new()
        {
            target_texture = TargetTexture?.Id ?? 0, clear = Clear ? 1u : 0u,
            scale_with_screen = ScaleMode switch
            {
                PanelScaleMode.ScaleWithScreenSize => ScreenMatchMode switch
                {
                    PanelScreenMatchMode.Shrink => Abi.JAGE_UI_SCALE_WITH_SCREEN_SHRINK,
                    PanelScreenMatchMode.Expand => Abi.JAGE_UI_SCALE_WITH_SCREEN_EXPAND,
                    _ => Abi.JAGE_UI_SCALE_WITH_SCREEN_SIZE,
                },
                PanelScaleMode.ConstantPhysicalSize => Abi.JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE,
                _ => Abi.JAGE_UI_SCALE_CONSTANT_PIXEL_SIZE,
            },
            clear_r = ClearColor.r, clear_g = ClearColor.g, clear_b = ClearColor.b, clear_a = ClearColor.a,
            reference_width = ReferenceSize.x, reference_height = ReferenceSize.y, match = Match, scale = Scale,
        };
    }

    /// <summary>Theme sound items played on focus, press, confirm and cancel events.</summary>
    public sealed class UiThemeSounds
    {
        /// <summary>Clip path, asset id, or sound group played on focus.</summary>
        public string? Focus { get; set; }
        /// <summary>Clip path, asset id, or sound group played on pointer press.</summary>
        public string? Press { get; set; }
        /// <summary>Clip path, asset id, or sound group played on confirm or click.</summary>
        public string? Confirm { get; set; }
        /// <summary>Clip path, asset id, or sound group played on cancel or back.</summary>
        public string? Cancel { get; set; }
        /// <summary>Audio bus id for UI sounds; empty defaults to the interface UI bus.</summary>
        public string? Bus { get; set; }
        /// <summary>True when at least one sound item or bus override is configured.</summary>
        public bool HasAny => !string.IsNullOrWhiteSpace(Focus) || !string.IsNullOrWhiteSpace(Press) || !string.IsNullOrWhiteSpace(Confirm) || !string.IsNullOrWhiteSpace(Cancel) || !string.IsNullOrWhiteSpace(Bus);

        /// <summary>Copies all configured sound entries from another set.</summary>
        public void CopyFrom(UiThemeSounds other)
        {
            if (other == null) return;
            Focus = other.Focus;
            Press = other.Press;
            Confirm = other.Confirm;
            Cancel = other.Cancel;
            Bus = other.Bus;
        }

        /// <summary>Returns a shallow copy of this theme sound set.</summary>
        public UiThemeSounds Clone()
        {
            var copy = new UiThemeSounds();
            copy.CopyFrom(this);
            return copy;
        }

        /// <summary>Builds a :root stylesheet declaring these theme sound properties.</summary>
        public StyleSheet ToStyleSheet(string name = "theme#sounds")
        {
            var sb = new StringBuilder(":root {");
            AppendDecl(sb, "sound-focus", Focus);
            AppendDecl(sb, "sound-press", Press);
            AppendDecl(sb, "sound-confirm", Confirm);
            AppendDecl(sb, "sound-cancel", Cancel);
            AppendDecl(sb, "sound-bus", Bus);
            sb.Append(" }");
            return new StyleSheet(string.IsNullOrEmpty(name) ? "theme#sounds" : name, sb.ToString());
        }

        private static void AppendDecl(StringBuilder sb, string property, string? value)
        {
            if (string.IsNullOrWhiteSpace(value)) return;
            string trimmed = value.Trim();
            sb.Append(' ').Append(property).Append(": ");
            if (trimmed == "none") { sb.Append("none;"); return; }
            sb.Append('"').Append(trimmed.Replace("\\", "\\\\").Replace("\"", "\\\"")).Append("\";");
        }
    }

    /// <summary>Distances from a panel's edges, in the document's layout units. Named members only: the platform's safe area is ordered left, top, right, bottom.</summary>
    public readonly struct Insets : IEquatable<Insets>
    {
        public readonly float Top, Right, Bottom, Left;
        public Insets(float top, float right, float bottom, float left) { Top = top; Right = right; Bottom = bottom; Left = left; }
        public static Insets Zero => default;
        public bool Equals(Insets o) => Top == o.Top && Right == o.Right && Bottom == o.Bottom && Left == o.Left;
        public override bool Equals(object? o) => o is Insets i && Equals(i);
        public override int GetHashCode() => HashCode.Combine(Top, Right, Bottom, Left);
        public static bool operator ==(Insets a, Insets b) => a.Equals(b);
        public static bool operator !=(Insets a, Insets b) => !a.Equals(b);
        public override string ToString() => $"({Top}, {Right}, {Bottom}, {Left})";
    }

    /// <summary>A UI document (chapter 13): markup, stylesheets, the visual tree, input, bindings; screen panels draw over the frame.</summary>
    public sealed unsafe class Document
    {
        private static readonly Dictionary<ulong, Document> Live = new();
        internal ulong Id;
        internal readonly Unit? Owner = Unit.Creating;
        // a scene document's wrapper (a UiDocument component's): it owns nothing, no unit's release and no Destroy() takes it
        internal readonly bool Scene;
        internal bool Ending;
        internal ulong LoadSerial;                                 // the native serial of its markup's load whose prompts were bound
        internal readonly List<Unit> Touched = new();              // the units that reached it; their release loads its markup again
        internal void Touch(Unit? unit) { if (unit != null && !Touched.Contains(unit)) Touched.Add(unit); }
        internal bool Resetting;                                   // a leaving unit's reset loads the markup: no Reloaded for it
        private readonly List<(Unit? Unit, Action Handler)> _reloaded = new();
        private PanelSettings? _panel;

        // a scene document's markup file was saved and its tree built again (manual 13, "Hot reload"): look up its elements again
        [CalledPerEvent] public event Action Reloaded
        {
            add { if (value != null) { _reloaded.Add((Unit.Creating, value)); Touch(Unit.Creating); } }
            remove { int i = _reloaded.FindLastIndex(r => r.Handler == value); if (i >= 0) _reloaded.RemoveAt(i); }
        }

        internal void RaiseReloaded()
        {
            if (_reloaded.Count == 0) return;
            foreach (var (unit, handler) in _reloaded.ToArray())
            {
                using var owner = new RunsAs(unit);
                try { handler(); }
                catch (Exception e) { Fault.Report("managed", "a Reloaded handler threw", e); }
            }
        }

        internal void ForgetReloaded(Unit unit) => _reloaded.RemoveAll(r => r.Unit == unit);

        public Document(float width = 0, float height = 0)
        {
            Ui.Attach();
            Id = Engine.Attached ? Engine.Api->ui_document_create(width, height) : 0;
            if (Id != 0) Live[Id] = this;
        }

        internal Document(ulong sceneDocument, Entity entity, bool scene = true)
        {
            Ui.Attach();
            Owner = null;
            Scene = scene;
            Id = sceneDocument;
            Entity = entity;
            Live[Id] = this;
        }

        /// <summary>the entity whose UiDocument made it, or that EntityDocuments.Add made it for; Entity.Null for a document made in code</summary>
        public Entity Entity { get; internal set; }

        public static IReadOnlyCollection<Document> All => Live.Values;
        public bool IsValid => Id != 0 && !Ending;
        /// <summary>True once a paint has drawn every visible text in full. False while a change or a glyph is waiting for its paint.</summary>
        public bool AllTextDrawn => IsValid && Engine.Api->ui_document_all_text_drawn(Id) != 0;

        public Element Root => Ui.Wrap(Engine.Api->ui_document_root(Id))!;
        public Element VisualRoot => Root;

        public PanelSettings? Panel
        {
            get => _panel;
            set
            {
                _panel = value;
                if (value == null || Id == 0) return;
                var p = value.Native();
                Engine.Api->ui_document_set_panel(Id, &p);
                SortingOrder = value.SortingOrder;
                AddStyle(value.Sounds.HasAny ? value.Sounds.ToStyleSheet() : new StyleSheet("theme#sounds", ""));
                foreach (var sheet in value.Theme) AddStyle(sheet);
            }
        }

        /// <summary>the panel's scale (ScaleMode): screen pixels per UI pixel</summary>
        public float Scale { get { JageUiPanel p; Engine.Api->ui_document_panel(Id, &p); return p.scale > 0 ? p.scale : 1; } }

        private string _name = "";
        public string Name
        {
            get => _name;
            set
            {
                _name = value ?? "";
                if (Id == 0) return;
                using var n = new Utf8(_name, stackalloc byte[128]);
                Engine.Api->ui_document_set_name(Id, n.Ptr, n.Length);
            }
        }

        /// <summary>Replaces the tree with the markup. A part of a sheet or an element that is not understood costs itself alone and stands
        /// in Issues; false when the markup does not parse, which keeps the tree.</summary>
        public bool Load(string markup)
        {
            using var m = new Utf8(markup, stackalloc byte[256]);
            if (Engine.Api->ui_document_load(Id, m.Ptr, m.Length) == 0) return false;
            BindPrompts();
            return true;
        }

        public bool Load(AssetRef asset)
        {
            string? markup = Assets.Text(asset);
            if (markup == null) return false;
            Name = Assets.Path(asset);
            return Load(markup);
        }

        private void BindPrompts()
        {
            foreach (InputPrompt prompt in Root.Query<InputPrompt>())
            {
                string? actionName = prompt.GetAttribute("action");
                if (string.IsNullOrEmpty(actionName)) continue;
                Jage.Input.InputAction? action = Jage.Input.InputActionMap.FindAction(actionName);
                if (action != null) prompt.Action = action;
                else Log.Warning("ui", $"InputPrompt action '{actionName}' not found in any registered InputActionMap");
            }
        }

        /// <summary>Applies or clears a theme sound set on the document root, replacing any prior theme sounds sheet.</summary>
        public bool SetThemeSounds(UiThemeSounds sounds) => sounds != null && AddStyle(sounds.HasAny ? sounds.ToStyleSheet() : new StyleSheet("theme#sounds", ""));

        /// <summary>Adds the sheet behind the others. A selector, declaration or block that is not understood is left out alone and stands
        /// in Issues; false for a released document.</summary>
        public bool AddStyle(StyleSheet sheet)
        {
            if (Id == 0 || sheet == null) return false;
            using var t = new Utf8(sheet.Text, stackalloc byte[256]);
            using var n = new Utf8(sheet.Name, stackalloc byte[64]);
            return Engine.Api->ui_document_add_style(Id, t.Ptr, t.Length, n.Ptr, n.Length) != 0;
        }

        /// <summary>Replaces the last stylesheet with the same name in place (or adds it), keeping cascade order and the element tree; false when it does not
        /// parse, which keeps the old one.</summary>
        public bool ReplaceStyle(StyleSheet sheet)
        {
            if (Id == 0 || sheet == null) return false;
            using var n = new Utf8(sheet.Name, stackalloc byte[64]);
            using var t = new Utf8(sheet.Text, stackalloc byte[256]);
            return Engine.Api->ui_document_replace_style(Id, n.Ptr, n.Length, t.Ptr, t.Length) != 0;
        }

        /// <summary>Removes stylesheets of the given name (never the default sheet); returns how many were removed.</summary>
        public int RemoveStyle(string name)
        {
            if (Id == 0 || string.IsNullOrEmpty(name)) return 0;
            using var n = new Utf8(name, stackalloc byte[64]);
            return (int)Engine.Api->ui_document_remove_style(Id, n.Ptr, n.Length);
        }

        public int RemoveStyle(StyleSheet sheet) => sheet != null ? RemoveStyle(sheet.Name) : 0;

        public string Issues => NativeText.Read(Id, Engine.Api->ui_document_issues_snapshot);
        public void SetSize(float width, float height) => Engine.Api->ui_document_set_size(Id, width, height);
        public bool Update(float dt = 0) => Engine.Api->ui_document_update(Id, dt) != 0;

        public Element? Pick(Vec2 at) => Ui.Wrap(Engine.Api->ui_document_pick(Id, at.x, at.y));
        public int SortingOrder { get => Engine.Api->ui_document_sorting_order(Id, 0, 0); set => Engine.Api->ui_document_sorting_order(Id, value, 1); }
        /// <summary>A visible modal screen blocks input to every screen behind it, including through empty space.</summary>
        public bool Modal { get => Engine.Api->ui_document_modal(Id, 0, 0) != 0; set => Engine.Api->ui_document_modal(Id, value ? 1 : 0, 1); }
        public Element? Focused => Ui.Wrap(Engine.Api->ui_document_focused(Id))?.Surface;
        /// <summary>set: the game's own insets from now on; get: the insets in force (negative and non-finite members read back as 0)</summary>
        public Insets SafeInsets
        {
            get { float* i = stackalloc float[4]; Engine.Api->ui_document_safe_area(Id, i, null); return new Insets(i[0], i[1], i[2], i[3]); }
            set { float* i = stackalloc float[4]; i[0] = value.Top; i[1] = value.Right; i[2] = value.Bottom; i[3] = value.Left; Engine.Api->ui_document_set_safe_insets(Id, i); }
        }
        /// <summary>the panel less the insets applied to root content and overlay placement</summary>
        public Rect SafeRect { get { Rect r = default; Engine.Api->ui_document_safe_area(Id, null, &r.x); return r; } }
        /// <summary>back to the platform's insets (zero where the platform reports none)</summary>
        public void ResetSafeInsets() => Engine.Api->ui_document_set_safe_insets(Id, null);
        /// <summary>screen pixels from the top-left to the panel's UI pixels</summary>
        public Vec2 ScreenToPanel(Vec2 screen) { float s = Scale; return new Vec2(screen.x / s, screen.y / s); }

        /// <summary>input as a host or a test delivers it (screen panels also take the platform's input frame by themselves) touch: a finger or pen, which drags a scroll view's content</summary>
        public void Pointer(uint kind, Vec2 at, int button = 0, Vec2 wheel = default, bool touch = false, uint pointerId = 0,
            float pressure = 0f, float radius = 0f, Vec2 tilt = default, Jage.Input.PointerType pointerType = Jage.Input.PointerType.Mouse, bool isEraser = false,
            bool isBarrel = false, bool isUpper = false, float turn = 0f)
        {
            uint ptype = (uint)pointerType;
            if (touch && pointerType == Jage.Input.PointerType.Mouse) ptype = Abi.JAGE_POINTER_TOUCH;
            var e = new JageUiEvent
            {
                kind = kind, panel_x = at.x, panel_y = at.y, button = button, wheel_x = wheel.x, wheel_y = wheel.y, clicks = 1,
                modifiers = touch ? Abi.JAGE_MOD_TOUCH : 0u,
                pressure = pressure, radius = radius, tilt_x = tilt.x, tilt_y = tilt.y,
                pointer_type = ptype, pointer_flags = (isEraser ? Abi.JAGE_POINTER_ERASER : 0u) | (isBarrel ? Abi.JAGE_POINTER_BARREL : 0u) | (isUpper ? Abi.JAGE_POINTER_UPPER : 0u),
                turn = turn,
            };
            Engine.Api->ui_document_pointer_id(Id, &e, pointerId);
        }
        /// <summary>a press and a release at one place; touch: as a finger's tap</summary>
        public void Click(Vec2 at, int button = 0, bool touch = false)
        {
            uint pointer = touch ? 1u : 0u;
            Pointer(Abi.JAGE_UI_POINTER_DOWN, at, button, touch: touch, pointerId: pointer);
            Pointer(Abi.JAGE_UI_POINTER_UP, at, button, touch: touch, pointerId: pointer);
        }
        public void Key(Jage.Input.Key key, uint modifiers = 0) => Engine.Api->ui_document_key(Id, (uint)key, modifiers);
        public void KeyUp(Jage.Input.Key key, uint modifiers = 0) => Engine.Api->ui_document_key_event(Id, (uint)key, modifiers, 0, 0);
        public void Type(string text) { using var t = new Utf8(text, stackalloc byte[128]); Engine.Api->ui_document_text(Id, t.Ptr, t.Length); }

        /// <summary>bound data: bind="path" elements show it, input controls write back</summary>
        public bool SetData(string json) { using var j = new Utf8(json, stackalloc byte[256]); return Engine.Api->ui_document_set_data(Id, j.Ptr, j.Length) != 0; }
        public bool SetValue(string path, string json)
        {
            using var p = new Utf8(path, stackalloc byte[128]);
            using var j = new Utf8(json, stackalloc byte[128]);
            return Engine.Api->ui_document_set_value(Id, p.Ptr, p.Length, j.Ptr, j.Length) != 0;
        }
        public string Data => NativeText.Read(Id, Engine.Api->ui_document_data_snapshot);
        /// <summary>Binds one exact UI data path to a live component field; writable fields validate through their schema before changing the component.</summary>
        public bool BindComponent<T>(string path, World world, Entity entity, string field, bool writable = true) where T : unmanaged, IComponent
        {
            using var p = new Utf8(path, stackalloc byte[128]);
            using var f = new Utf8(field, stackalloc byte[128]);
            return Engine.Api->ui_document_bind_component(Id, p.Ptr, p.Length, world.Checked, entity.Id, T.TypeHash, f.Ptr, f.Length, writable ? 1 : 0) != 0;
        }
        /// <summary>Removes a component binding and exposes the document's JSON value at that path again.</summary>
        public bool UnbindComponent(string path)
        {
            using var p = new Utf8(path, stackalloc byte[128]);
            return Engine.Api->ui_document_unbind_component(Id, p.Ptr, p.Length) != 0;
        }
        /// <summary>loc and bind-loc follow the project's localisation until this gives the document its own: a terms folder (relative to the project) or null for the project's terms, in a language</summary>
        public bool SetLanguage(string? source, string language)
        {
            using var s = new Utf8(source, stackalloc byte[256]);
            using var l = new Utf8(language, stackalloc byte[32]);
            return Engine.Api->ui_document_set_language(Id, s.Ptr, s.Length, l.Ptr, l.Length) != 0;
        }
        /// <summary>the document as RGBA8 rows top-down (a device must be bound)</summary>
        public bool Render(Span<byte> rgba, int width, int height) { fixed (byte* p = rgba) return Engine.Api->ui_document_render(Id, p, (uint)width, (uint)height) != 0; }

        public void Destroy()
        {
            if (Id == 0 || Ending) return;
            if (Scene)
            {
                Log.Warning("ui", $"Destroy() on the document of entity {Entity.Id:x} is refused: it belongs to the entity's UiDocument, which removing the component or the entity ends");
                return;
            }
            Ui.Drain();
            Engine.Api->ui_document_destroy(Id);
            if (Ui.IsDispatching) { Ending = true; Ui.EndAfterFrame(this); }
            else Ended();
        }

        public static Document? Of(Element e)
        {
            ulong id = Engine.Attached && e.RawHandle != 0 ? Engine.Api->ui_document_of(e.RawHandle) : 0;
            if (id == 0 || !Live.TryGetValue(id, out var d)) return null;
            if (d.Scene) d.Touch(Unit.Creating);
            return d;
        }

        // a scene document stays with its entity: its wrapper is only forgotten
        internal static void DestroyAll()
        {
            for (;;)
            {
                Document? d = null;
                foreach (Document candidate in Live.Values) if (!candidate.Ending) { d = candidate; break; }
                if (d == null) return;
                if (d.Scene) Live.Remove(d.Id);
                else d.Destroy();
            }
        }

        internal static void Release(Unit unit)
        {
            for (;;)
            {
                Document? d = null;
                foreach (Document candidate in Live.Values)
                    if (!candidate.Scene && !candidate.Ending && unit.Owns(candidate.Owner)) { d = candidate; break; }
                if (d == null) return;
                d.Destroy();
            }
        }

        // the scene document's wrapper for a native id, made once and kept while the id stands
        internal static Document? OfScene(ulong id, Entity entity)
        {
            if (id == 0) return null;
            if (Live.TryGetValue(id, out var d) && d.Scene) return d;
            return new Document(id, entity);
        }

        internal static void Forget(Document d) => d.Ended();

        // the unit that made the document an element is in, null outside a document
        internal static Unit? OwnerOf(ulong element)
        {
            ulong id = element != 0 && Engine.Attached ? Engine.Api->ui_document_of(element) : 0;
            return OwnerOfDocument(id);
        }

        internal static Unit? OwnerOfDocument(ulong id)
        {
            if (id == 0 || !Live.TryGetValue(id, out var d)) return null;
            return d.Scene ? (d.Touched.Count > 0 ? d.Touched[^1] : null) : d.Owner;
        }

        internal static bool TryGetLive(ulong id, out Document? d) => Live.TryGetValue(id, out d);
        internal World? LabelWorld;
        internal static IEnumerable<Document> LiveScene() { foreach (var d in Live.Values) if (d.Scene) yield return d; }
        // the native document ended: the wrapper says so and is forgotten
        internal void Ended() { Live.Remove(Id); Id = 0; Ending = false; }
    }

    // The runtime's side of the scene documents: prompts bound without game code, ended wrappers, a leaving unit's reset (manual 22).
    internal static unsafe class SceneDocuments
    {
        private sealed class Prompt
        {
            public Document Doc = null!;
            public InputPrompt Element = null!;
            public string Action = "";
            public int Frames;
            public bool Warned;
        }

        private static ulong _serial = ulong.MaxValue;
        private static ulong[] _rows = new ulong[48];
        private static readonly HashSet<ulong> Listed = new();
        private static readonly List<Prompt> Pending = new();
        private static readonly List<Prompt> Bound = new();
        private static readonly List<Document> Scratch = new();
        private static readonly List<Document> Reloads = new();
        private static int _generation = -1;

        internal static void Frame()
        {
            if (!Services.Available(Abi.JAGE_SERVICE_UI)) return;
            uint count = 0;
            ulong serial = Engine.Api->ui_scene_documents(null, 0, &count);
            if (serial != _serial)
            {
                _serial = serial;
                if (_rows.Length < count * 3) _rows = new ulong[count * 3 + 24];
                fixed (ulong* rows = _rows) Engine.Api->ui_scene_documents(rows, (uint)_rows.Length, &count);
                Listed.Clear();
                for (int i = 0; i < count; ++i)
                {
                    ulong id = _rows[i * 3], entity = _rows[i * 3 + 1], load = _rows[i * 3 + 2];
                    Listed.Add(id);
                    var d = Document.TryGetLive(id, out var held) && held!.Scene ? held : Document.OfScene(id, new Entity(entity))!;
                    if (d.LoadSerial == load) continue;
                    if (d.LoadSerial != 0 && !d.Resetting) Reloads.Add(d);
                    d.LoadSerial = load;
                    d.Resetting = false;
                    Bind(d);
                }
                Scratch.Clear();
                foreach (var d in Document.LiveScene()) if (!Listed.Contains(d.Id) && d.LabelWorld?.IsValid != true) Scratch.Add(d);
                foreach (var d in Scratch)
                {
                    Pending.RemoveAll(p => ReferenceEquals(p.Doc, d));
                    Bound.RemoveAll(p => ReferenceEquals(p.Doc, d));
                    EntityDocuments.Drop(d);
                    d.Ended();
                }
                Scratch.Clear();
                foreach (var d in Reloads) if (d.IsValid) d.RaiseReloaded();
                Reloads.Clear();
            }
            Retry();
        }

        // the prompts of a document's tree: bound now, or waiting for their action's map
        private static void Bind(Document d)
        {
            Pending.RemoveAll(p => ReferenceEquals(p.Doc, d));
            Bound.RemoveAll(p => ReferenceEquals(p.Doc, d));
            foreach (InputPrompt prompt in d.Root.Query<InputPrompt>())
            {
                string? name = prompt.GetAttribute("action");
                if (string.IsNullOrEmpty(name)) continue;
                var p = new Prompt { Doc = d, Element = prompt, Action = name };
                if (Jage.Input.InputActionMap.FindAction(name) is { } action) { prompt.Action = action; Bound.Add(p); }
                else Pending.Add(p);
            }
        }

        // a pending prompt tries again when the maps changed; still unknown a frame after its first try, it warns once and keeps waiting
        private static void Retry()
        {
            if (Pending.Count == 0) return;
            bool changed = Jage.Input.InputActionMap.Generation != _generation;
            _generation = Jage.Input.InputActionMap.Generation;
            for (int i = Pending.Count - 1; i >= 0; --i)
            {
                var p = Pending[i];
                if (!p.Doc.IsValid || !p.Element.IsAlive) { Pending.RemoveAt(i); continue; }
                if (changed && Jage.Input.InputActionMap.FindAction(p.Action) is { } action)
                {
                    p.Element.Action = action;
                    Pending.RemoveAt(i);
                    Bound.Add(p);
                    continue;
                }
                if (++p.Frames >= 2 && !p.Warned)
                {
                    p.Warned = true;
                    Log.Warning("ui", $"InputPrompt action '{p.Action}' of the document of entity {p.Doc.Entity.Id:x} not found in any registered InputActionMap; it binds once the map has it");
                }
            }
        }

        // a leaving unit: the scene documents it reached load their markup again, prompts bound to its maps wait for the next ones
        internal static void Release(Unit unit)
        {
            Scratch.Clear();
            foreach (var d in Document.LiveScene())
            {
                d.ForgetReloaded(unit);
                if (d.Touched.Remove(unit)) Scratch.Add(d);
            }
            foreach (var d in Scratch) d.Resetting = Engine.Api->ui_scene_document_reset(d.Id) != 0;
            Scratch.Clear();
            for (int i = Bound.Count - 1; i >= 0; --i)
            {
                var p = Bound[i];
                if (!ReferenceEquals(p.Element.Action?.Map.Owner, unit)) continue;
                Bound.RemoveAt(i);
                if (!p.Element.IsAlive) continue;
                p.Element.Action = null;
                p.Frames = 0;
                p.Warned = false;
                Pending.Add(p);
            }
            _generation = -1;
        }

        internal static void Clear()
        {
            Pending.Clear();
            Bound.Clear();
            _serial = ulong.MaxValue;
        }
    }

    /// <summary>The document an entity shows (Unity's UIDocument): its UiDocument component's, else one made in code (manual 22, "UI documents").</summary>
    public static class EntityDocuments
    {
        private static readonly Dictionary<(nint, ulong), Document> Docs = new();

        // the scene's document of the entity, its wrapper kept per entity so a warmed lookup allocates nothing
        private static unsafe Document? Scene(World world, Entity e)
        {
            if (!world.IsValid || !Services.Available(Abi.JAGE_SERVICE_UI)) return null;
            ulong id = Engine.Api->ui_document_of_entity(world.Checked, e.Id);
            var key = ((nint)world.Handle, e.Id);
            if (Docs.TryGetValue(key, out var held))
            {
                if (held.Scene && held.Id == id && id != 0) { held.Touch(Unit.Creating); return held; }
                if (held.Scene) { if (held.Id != 0) Document.Forget(held); Docs.Remove(key); }
                else if (id != 0) { held.Destroy(); Docs.Remove(key); }  // the entity's UiDocument replaces what Add made for it in code
            }
            if (id == 0) return null;
            var d = Document.OfScene(id, e)!;
            d.Touch(Unit.Creating);
            Docs[key] = d;
            return d;
        }

        public static unsafe Document Add(World world, Entity e)
        {
            if (Scene(world, e) is { } scene) return scene;
            var key = ((nint)world.Handle, e.Id);
            if (!Docs.TryGetValue(key, out var d) || !d.IsValid) Docs[key] = d = new Document { Entity = e };
            return d;
        }
        public static unsafe Document? Get(World world, Entity e) => Scene(world, e) ?? (Docs.TryGetValue(((nint)world.Handle, e.Id), out var d) && d.IsValid ? d : null);
        public static bool TryGet(World world, Entity e, out Document? document) => (document = Get(world, e)) != null;
        /// <summary>a document made in code goes; the scene's stays with its UiDocument</summary>
        public static unsafe void Remove(World world, Entity e)
        {
            var key = ((nint)world.Handle, e.Id);
            if (Docs.TryGetValue(key, out var d) && d.Scene) return;
            if (Docs.Remove(key, out d)) d.Destroy();
        }

        internal static void Clear() => Docs.Clear();
        // a scene wrapper whose document ended leaves the map
        internal static void Drop(Document d)
        {
            foreach (var (key, held) in Docs) if (ReferenceEquals(held, d)) { Docs.Remove(key); return; }
        }
        internal static void Forget(Unit unit)
        {
            foreach (var (key, d) in new List<KeyValuePair<(nint, ulong), Document>>(Docs)) if (!d.Scene && unit.Owns(d.Owner)) Docs.Remove(key);
        }
    }

    /// <summary>The base of UI events: the element it reached and the bubbling it may stop.</summary>
    public abstract class UiEvent : IDisposable
    {
        public Element? Target { get; set; }
        internal bool Stopped, Prevented;
        public bool TrickleDown { get; internal set; }
        public void StopPropagation() => Stopped = true;
        /// <summary>cancels the default action after pointer, key or navigation callbacks</summary>
        public void PreventDefault() => Prevented = true;
        public bool IsDefaultPrevented => Prevented;
        public void Dispose() { }
    }

    /// <summary>the directions of a navigation move</summary>
    public enum NavigationDirection : byte { None, Left, Up, Right, Down }

    /// <summary>A navigation move: trickle-down, bubble, then the focus moves to the neighbour in Direction (chapter 13); Element.Send runs it too.</summary>
    public sealed class NavigationMoveEvent : UiEvent
    {
        public NavigationMoveEvent() { }
        public NavigationMoveEvent(NavigationDirection direction) { Direction = direction; }
        public NavigationDirection Direction { get; internal set; }
        public bool Shift { get; internal set; }
        public bool Ctrl { get; internal set; }
        public bool Alt { get; internal set; }
    }

    /// <summary>The layout rect (Element.Layout) changed in a layout: the one before and the new one.</summary>
    public sealed class GeometryChangedEvent : UiEvent
    {
        public Rect OldRect { get; internal set; }
        public Rect NewRect { get; internal set; }
    }

    /// <summary>An element entered DestinationPanel, after its whole subtree has the new panel identity.</summary>
    public sealed class AttachToPanelEvent : UiEvent
    {
        public Document DestinationPanel { get; internal set; } = null!;
    }

    /// <summary>An element left OriginPanel, after its whole subtree became detached from that panel.</summary>
    public sealed class DetachFromPanelEvent : UiEvent
    {
        public Document OriginPanel { get; internal set; } = null!;
    }

    /// <summary>A typed key for reading a resolved custom stylesheet property (--name) from CustomStyle.</summary>
    public readonly struct CustomStyleProperty<T> : IEquatable<CustomStyleProperty<T>>
    {
        public readonly string Name;
        public CustomStyleProperty(string name)
        {
            if (string.IsNullOrEmpty(name) || !name.StartsWith("--", StringComparison.Ordinal) || name.Length <= 2)
                throw new ArgumentException("Custom style property names must start with '--'.", nameof(name));
            Name = name;
        }
        public bool Equals(CustomStyleProperty<T> other) => string.Equals(Name, other.Name, StringComparison.Ordinal);
        public override bool Equals(object? obj) => obj is CustomStyleProperty<T> other && Equals(other);
        public override int GetHashCode() => Name != null ? StringComparer.Ordinal.GetHashCode(Name) : 0;
        public static bool operator ==(CustomStyleProperty<T> a, CustomStyleProperty<T> b) => a.Equals(b);
        public static bool operator !=(CustomStyleProperty<T> a, CustomStyleProperty<T> b) => !a.Equals(b);
        public override string ToString() => Name ?? "";
    }

    /// <summary>Read-only view of an element's resolved custom stylesheet properties (--name).</summary>
    public readonly unsafe struct CustomStyle
    {
        private const int ValueBytes = 128;
        private readonly Element? _element;
        internal CustomStyle(Element? element) { _element = element; }

        public bool Has(string name)
        {
            if (!ValidName(name) || _element == null) return false;
            using var k = new Utf8(name, stackalloc byte[64]);
            uint n = Engine.Api->ui_element_custom_style(_element.Handle, k.Ptr, k.Length, null, 0);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw _element.Released();
            return n != uint.MaxValue;
        }

        public bool TryGetValue(CustomStyleProperty<string> property, out string value) => TryGetValue(property.Name, out value);
        public bool TryGetValue(string name, out string value)
        {
            if (!ValidName(name) || _element == null) { value = ""; return false; }
            using var k = new Utf8(name, stackalloc byte[64]);
            Span<byte> buf = stackalloc byte[ValueBytes];
            uint n;
            fixed (byte* o = buf) n = Engine.Api->ui_element_custom_style(_element.Handle, k.Ptr, k.Length, o, (uint)buf.Length);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw _element.Released();
            if (n == uint.MaxValue) { value = ""; return false; }
            if (n <= (uint)buf.Length) { value = Encoding.UTF8.GetString(buf.Slice(0, (int)n)); return true; }
            byte* data = null;
            n = Engine.Api->ui_element_custom_style_snapshot(_element.Handle, k.Ptr, k.Length, &data);
            string text = NativeText.Take(data, n);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw _element.Released();
            if (n == uint.MaxValue) { value = ""; return false; }
            value = text;
            return true;
        }

        public bool TryGetValue(CustomStyleProperty<float> property, out float value)
        {
            Span<byte> buf = stackalloc byte[ValueBytes];
            if (!ReadSmall(property.Name, buf, out var raw)) { value = 0; return false; }
            raw = TrimAscii(raw);
            if (raw.EndsWith("px"u8)) { raw = raw.Slice(0, raw.Length - 2); if (raw.IsEmpty || raw[^1] is (byte)' ' or (byte)'\t') { value = 0; return false; } }
            if (!raw.IsEmpty && float.TryParse(raw, NumberStyles.Float, CultureInfo.InvariantCulture, out float parsed) && float.IsFinite(parsed))
            {
                value = parsed;
                return true;
            }
            value = 0;
            return false;
        }

        public bool TryGetValue(CustomStyleProperty<int> property, out int value)
        {
            Span<byte> buf = stackalloc byte[ValueBytes];
            if (!ReadSmall(property.Name, buf, out var raw)) { value = 0; return false; }
            raw = TrimAscii(raw);
            if (raw.EndsWith("px"u8)) { raw = raw.Slice(0, raw.Length - 2); if (raw.IsEmpty || raw[^1] is (byte)' ' or (byte)'\t') { value = 0; return false; } }
            if (!raw.IsEmpty && int.TryParse(raw, NumberStyles.AllowLeadingSign, CultureInfo.InvariantCulture, out int parsed))
            {
                value = parsed;
                return true;
            }
            value = 0;
            return false;
        }

        public bool TryGetValue(CustomStyleProperty<bool> property, out bool value)
        {
            Span<byte> buf = stackalloc byte[ValueBytes];
            if (!ReadSmall(property.Name, buf, out var raw)) { value = false; return false; }
            raw = TrimAscii(raw);
            if (EqualsIgnoreAsciiCase(raw, "true"u8)) { value = true; return true; }
            if (EqualsIgnoreAsciiCase(raw, "false"u8)) { value = false; return true; }
            value = false;
            return false;
        }

        public bool TryGetValue(CustomStyleProperty<Color> property, out Color value)
        {
            Span<byte> buf = stackalloc byte[ValueBytes];
            if (!ReadSmall(property.Name, buf, out var raw)) { value = default; return false; }
            return TryParseColor(TrimAscii(raw), out value);
        }

        public bool TryGetValue(CustomStyleProperty<Length> property, out Length value)
        {
            Span<byte> buf = stackalloc byte[ValueBytes];
            if (!ReadSmall(property.Name, buf, out var raw)) { value = default; return false; }
            raw = TrimAscii(raw);
            if (raw.SequenceEqual("auto"u8)) { value = Length.Auto; return true; }
            if (raw.Length > 1 && raw[^1] == (byte)'%')
            {
                if (float.TryParse(raw.Slice(0, raw.Length - 1), NumberStyles.Float, CultureInfo.InvariantCulture, out float pct) && float.IsFinite(pct))
                {
                    value = Length.Percent(pct);
                    return true;
                }
                value = default;
                return false;
            }
            if (raw.EndsWith("px"u8)) { raw = raw.Slice(0, raw.Length - 2); if (raw.IsEmpty || raw[^1] is (byte)' ' or (byte)'\t') { value = default; return false; } }
            if (!raw.IsEmpty && float.TryParse(raw, NumberStyles.Float, CultureInfo.InvariantCulture, out float px) && float.IsFinite(px))
            {
                value = new Length(px);
                return true;
            }
            value = default;
            return false;
        }

        private bool ReadSmall(string name, Span<byte> buf, out ReadOnlySpan<byte> raw)
        {
            if (!ValidName(name) || _element == null) { raw = default; return false; }
            using var k = new Utf8(name, stackalloc byte[64]);
            uint n;
            fixed (byte* o = buf) n = Engine.Api->ui_element_custom_style(_element.Handle, k.Ptr, k.Length, o, (uint)buf.Length);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw _element.Released();
            if (n == uint.MaxValue || n > (uint)buf.Length) { raw = default; return false; }
            raw = buf.Slice(0, (int)n);
            return true;
        }

        private static bool ValidName(string? name) => !string.IsNullOrEmpty(name) && name.Length > 2 && name[0] == '-' && name[1] == '-';

        private static ReadOnlySpan<byte> TrimAscii(ReadOnlySpan<byte> s)
        {
            while (!s.IsEmpty && s[0] is (byte)' ' or (byte)'\t' or (byte)'\n' or (byte)'\r') s = s.Slice(1);
            while (!s.IsEmpty && s[^1] is (byte)' ' or (byte)'\t' or (byte)'\n' or (byte)'\r') s = s.Slice(0, s.Length - 1);
            return s;
        }

        private static bool EqualsIgnoreAsciiCase(ReadOnlySpan<byte> a, ReadOnlySpan<byte> b)
        {
            if (a.Length != b.Length) return false;
            for (int i = 0; i < a.Length; ++i)
            {
                byte ca = a[i] is >= (byte)'A' and <= (byte)'Z' ? (byte)(a[i] + 32) : a[i];
                if (ca != b[i]) return false;
            }
            return true;
        }

        private static int HexDigit(byte c) => c is >= (byte)'0' and <= (byte)'9' ? c - '0' : c is >= (byte)'a' and <= (byte)'f' ? c - 'a' + 10 : c is >= (byte)'A' and <= (byte)'F' ? c - 'A' + 10 : -1;

        private static bool TryParseColor(ReadOnlySpan<byte> v, out Color color)
        {
            color = default;
            if (v.IsEmpty) return false;
            if (v[0] == (byte)'#')
            {
                var h = v.Slice(1);
                if (h.Length is 3 or 4)
                {
                    Span<int> d = stackalloc int[4];
                    d[3] = 15;
                    for (int i = 0; i < h.Length; ++i) { d[i] = HexDigit(h[i]); if (d[i] < 0) return false; }
                    color = new Color((d[0] * 17) / 255f, (d[1] * 17) / 255f, (d[2] * 17) / 255f, (d[3] * 17) / 255f);
                    return true;
                }
                if (h.Length is 6 or 8)
                {
                    Span<int> d = stackalloc int[4];
                    d[3] = 255;
                    for (int i = 0; i < h.Length / 2; ++i)
                    {
                        int a = HexDigit(h[i * 2]), b = HexDigit(h[i * 2 + 1]);
                        if (a < 0 || b < 0) return false;
                        d[i] = a * 16 + b;
                    }
                    color = new Color(d[0] / 255f, d[1] / 255f, d[2] / 255f, d[3] / 255f);
                    return true;
                }
                return false;
            }
            if (v.StartsWith("rgb("u8) || v.StartsWith("rgba("u8))
            {
                int open = v.IndexOf((byte)'('), close = v.LastIndexOf((byte)')');
                if (open < 0 || close != v.Length - 1 || close <= open) return false;
                var rest = v.Slice(open + 1, close - open - 1).TrimStart(", \t"u8);
                Span<float> c = stackalloc float[4];
                c[3] = 1f;
                int parts = 0;
                while (!rest.IsEmpty)
                {
                    int end = rest.IndexOfAny(", \t"u8);
                    var part = end < 0 ? rest : rest.Slice(0, end);
                    if (parts == 4 || !float.TryParse(part, NumberStyles.Float, CultureInfo.InvariantCulture, out float f) || !float.IsFinite(f)) return false;
                    c[parts] = parts < 3 ? f / 255f : f;
                    ++parts;
                    rest = rest.Slice(part.Length).TrimStart(", \t"u8);
                }
                if (parts is not (3 or 4)) return false;
                color = new Color(c[0], c[1], c[2], c[3]);
                return true;
            }
            uint rgb;
            if (v.SequenceEqual("transparent"u8)) { color = new Color(0, 0, 0, 0); return true; }
            else if (v.SequenceEqual("black"u8)) rgb = 0x000000;
            else if (v.SequenceEqual("white"u8)) rgb = 0xFFFFFF;
            else if (v.SequenceEqual("red"u8)) rgb = 0xFF0000;
            else if (v.SequenceEqual("green"u8)) rgb = 0x008000;
            else if (v.SequenceEqual("blue"u8)) rgb = 0x0000FF;
            else if (v.SequenceEqual("yellow"u8)) rgb = 0xFFFF00;
            else if (v.SequenceEqual("cyan"u8)) rgb = 0x00FFFF;
            else if (v.SequenceEqual("magenta"u8)) rgb = 0xFF00FF;
            else if (v.SequenceEqual("gray"u8) || v.SequenceEqual("grey"u8)) rgb = 0x808080;
            else if (v.SequenceEqual("silver"u8)) rgb = 0xC0C0C0;
            else if (v.SequenceEqual("orange"u8)) rgb = 0xFFA500;
            else if (v.SequenceEqual("purple"u8)) rgb = 0x800080;
            else if (v.SequenceEqual("lime"u8)) rgb = 0x00FF00;
            else if (v.SequenceEqual("navy"u8)) rgb = 0x000080;
            else if (v.SequenceEqual("teal"u8)) rgb = 0x008080;
            else if (v.SequenceEqual("maroon"u8)) rgb = 0x800000;
            else if (v.SequenceEqual("olive"u8)) rgb = 0x808000;
            else return false;
            color = new Color(((rgb >> 16) & 255) / 255f, ((rgb >> 8) & 255) / 255f, (rgb & 255) / 255f, 1f);
            return true;
        }
    }

    /// <summary>An element's resolved custom stylesheet properties (--name) arrived for the first time or changed in a cascade.</summary>
    public sealed class CustomStyleResolvedEvent : UiEvent
    {
        public CustomStyle CustomStyle { get; internal set; }
    }

    public enum PointerKind : byte { None, Down, Up, Move, Wheel, Cancel }

    /// <summary>A pointer as a test or a tool hands it to an element: its panel position</summary>
    public sealed class PointerInput
    {
        public PointerKind Kind { get; set; }
        public int Button { get; set; }
        public uint PointerId { get; set; }
        public Vec2 Position { get; set; }
        public int ClickCount { get; set; } = 1;
        public float Pressure { get; set; }
        public float Radius { get; set; }
        public Vec2 Tilt { get; set; }
        public Jage.Input.PointerType PointerType { get; set; } = Jage.Input.PointerType.Mouse;
        public bool IsEraser { get; set; }
        public bool IsBarrel { get; set; }
        public bool IsUpper { get; set; }
        public float Turn { get; set; }
    }

    public sealed class PointerEvent : UiEvent
    {
        /// <summary>wheel units per mouse wheel notch (matches ui::kWheelUnitsPerNotch and ScrollView.WheelStep default)</summary>
        public const float WheelStep = 40f;
        /// <summary>what Element.Send delivers: a pointer down, up or move at Position (panel pixels) through the element's document</summary>
        public PointerKind Kind { get; internal set; }
        public static PointerEvent Down(PointerInput input) => From(input, PointerKind.Down);
        public static PointerEvent Up(PointerInput input) => From(input, PointerKind.Up);
        public static PointerEvent Move(PointerInput input) => From(input, PointerKind.Move);
        private static PointerEvent From(PointerInput input, PointerKind kind) =>
            new()
            {
                Kind = kind, PointerId = input.PointerId, Button = input.Button,
                Position = new Vec3(input.Position.x, input.Position.y, 0), ClickCount = input.ClickCount,
                Pressure = input.Pressure, Radius = input.Radius, Tilt = input.Tilt,
                PointerType = input.PointerType, IsEraser = input.IsEraser, IsBarrel = input.IsBarrel, IsUpper = input.IsUpper, Turn = input.Turn,
            };
        public uint PointerId { get; internal set; }
        public int Button { get; internal set; }
        public Vec3 Position { get; internal set; }
        public Vec3 LocalPosition { get; internal set; }
        public Vec2 Wheel { get; internal set; }
        public bool Shift { get; internal set; }
        public bool Ctrl { get; internal set; }
        public bool Alt { get; internal set; }
        public int ClickCount { get; internal set; }
        public float Pressure { get; internal set; }
        public float Radius { get; internal set; }
        public Vec2 Tilt { get; internal set; }
        public Jage.Input.PointerType PointerType { get; internal set; }
        public bool IsEraser { get; internal set; }
        /// <summary>a pen's side button</summary>
        public bool IsBarrel { get; internal set; }
        /// <summary>a pen's second side button</summary>
        public bool IsUpper { get; internal set; }
        /// <summary>a pen's, in radians around its own axis</summary>
        public float Turn { get; internal set; }
    }

    public sealed class KeyEvent : UiEvent
    {
        public Jage.Input.Key KeyCode { get; internal set; }
        public bool Shift { get; internal set; }
        public bool Ctrl { get; internal set; }
        public bool Alt { get; internal set; }
        public bool Super { get; internal set; }
        public bool Repeat { get; internal set; }
    }

    public sealed class ClickEvent : UiEvent { }
    public sealed class FocusEvent : UiEvent { }
    public sealed class HoverEvent : UiEvent { public bool Entered { get; internal set; } }
    /// <summary>A navigation submit (Enter, Space): trickle-down, bubble, then a Button, Toggle or Dropdown clicks; Element.Send runs it too.</summary>
    public sealed class SubmitEvent : UiEvent
    {
        public bool Shift { get; internal set; }
        public bool Ctrl { get; internal set; }
        public bool Alt { get; internal set; }
    }

    /// <summary>A navigation cancel (Escape, a gamepad's east button): trickle-down, then bubble; no default. An open number pad takes it first.</summary>
    public sealed class CancelEvent : UiEvent
    {
        public bool Shift { get; internal set; }
        public bool Ctrl { get; internal set; }
        public bool Alt { get; internal set; }
    }

    public sealed class ValueChange<T> : UiEvent
    {
        public T Previous { get; internal set; } = default!;
        public T Value { get; internal set; } = default!;
    }

    /// <summary>What a Paint handler draws with: the painter and the element's content rect.</summary>
    public sealed class PaintContext
    {
        public Painter Painter { get; } = new();
        public Element Element { get; internal set; } = null!;
        public Rect ContentRect { get; internal set; }
        // what one element's paints keep at most: writers, and the vertices and indices of a writer's arrays (manual 13)
        internal const int KeptWriters = 64, KeptVertices = 16384, KeptIndices = 49152;
        private static ulong s_leases;
        private static readonly MeshWriter s_inert = new();
        private static bool s_outsideReported;
        private ulong _lease;  // the running paint's lease, 0 outside a paint
        private int _calls;    // the Allocate calls of the running paint

        /// <summary>Room for a mesh of triangles in the element's coordinates, drawn once its last index is written or the handler returns. The element keeps one writer for each call of its paint; a writer takes writes only in the paint that lent it (manual 13, "Tooltips and custom text").</summary>
        public MeshWriter Allocate(int vertexCount, int indexCount, Texture? texture = null)
        {
            if (_lease == 0)
            {
                // outside a paint: the one writer that takes nothing, reported once in the process
                if (!s_outsideReported) { s_outsideReported = true; Log.Warning("ui", "PaintContext.Allocate was called outside a Paint handler: the writer takes nothing (manual 13)"); }
                return s_inert;
            }
            var pool = Element.PaintWriters ??= new List<MeshWriter>();
            if (_calls == pool.Count) pool.Add(new MeshWriter());
            var w = pool[_calls++];
            w.Open(this, Element, _lease, vertexCount, indexCount, texture);
            return w;
        }

        /// <summary>A diagnostic: the bytes of vertex and index arrays the element's writers keep between frames (manual 13).</summary>
        public static long KeptMeshBytes(Element element)
        {
            long n = 0;
            if (element.PaintWriters is { } pool) foreach (var w in pool) n += w.KeptBytes;
            return n;
        }

        internal void Begin() { _lease = ++s_leases; _calls = 0; }
        internal bool Live(ulong lease) => lease != 0 && lease == _lease;

        internal void Finish()
        {
            if (_lease != 0 && Element?.PaintWriters is { } pool)
            {
                for (int i = 0; i < _calls && i < pool.Count; ++i) { pool[i].Draw(); pool[i].Trim(); }
                if (pool.Count > KeptWriters) pool.RemoveRange(KeptWriters, pool.Count - KeptWriters);
            }
            _lease = 0;
            _calls = 0;
        }
    }

    /// <summary>A vertex of a painted mesh: position in the element's coordinates (z is ignored), a tint and texture coordinates.</summary>
    public struct UiVertex
    {
        public const float NearZ = 0;
        public Vec3 position;
        public Color32 tint;
        public Vec2 uv;
    }

    /// <summary>A mesh a Paint handler fills: SetNextVertex and SetNextIndex in order; texture coordinates top-down (JAGE's) or bottom-up. A kept writer belongs to one element and one call of its paint; outside the paint that lent it a write does nothing.</summary>
    public sealed unsafe class MeshWriter
    {
        private PaintContext? _owner;
        private Element? _element;
        private ulong _lease;
        private float[] _vertices = Array.Empty<float>();
        private uint[] _indices = Array.Empty<uint>();
        private ulong _texture;
        private int _vertexCount, _indexCount, _vertex, _index;
        private bool _drawn;

        internal MeshWriter() { }

        // a new mesh in the kept arrays, grown only when it needs more room than any mesh before
        internal void Open(PaintContext owner, Element element, ulong lease, int vertexCount, int indexCount, Texture? texture)
        {
            _owner = owner;
            _element = element;
            _lease = lease;
            _vertexCount = Math.Max(0, vertexCount);
            _indexCount = Math.Max(0, indexCount);
            if (_vertices.Length < _vertexCount * 8) _vertices = new float[_vertexCount * 8];
            if (_indices.Length < _indexCount) _indices = new uint[_indexCount];
            _texture = texture?.Id ?? 0;
            _vertex = _index = 0;
            _drawn = false;
        }

        // after its paint: arrays above the kept size go, so one huge mesh pins nothing
        internal void Trim()
        {
            if (_vertices.Length > PaintContext.KeptVertices * 8) _vertices = Array.Empty<float>();
            if (_indices.Length > PaintContext.KeptIndices) _indices = Array.Empty<uint>();
        }

        internal long KeptBytes => _vertices.Length * 4L + _indices.Length * 4L;

        // a write outside the paint that lent the writer: nothing happens, and the element's first such write is reported once
        private bool Stale()
        {
            if (_owner != null && _owner.Live(_lease)) return false;
            if (_element != null && !_element.StaleMeshReported)
            {
                _element.StaleMeshReported = true;
                Log.Warning("ui", "a MeshWriter was written after the paint that lent it: the write does nothing (keep no writer past its paint, manual 13)");
            }
            return true;
        }

        public int VertexCount => _vertexCount;
        public int IndexCount => _indexCount;
        /// <summary>the part of the texture the mesh samples: all of it (JAGE draws textures unpacked)</summary>
        public Rect UvRegion => new(0, 0, 1, 1);

        public void SetNextVertex(UiVertex v) => Put(v, v.uv.y);
        /// <summary>texture coordinates with v up from the bottom row</summary>
        public void SetNextVertexBottomUp(UiVertex v) => Put(v, 1 - v.uv.y);

        public void SetNextIndex(ushort index) => SetNextIndex((uint)index);
        public void SetNextIndex(uint index)
        {
            if (Stale()) return;
            if (_index >= _indexCount) throw new InvalidOperationException("more indices than the mesh was allocated with");
            _indices[_index++] = index;
            if (_index == _indexCount && _vertex == VertexCount) Draw();
        }

        private void Put(UiVertex v, float uvY)
        {
            if (Stale()) return;
            if (_vertex >= VertexCount) throw new InvalidOperationException("more vertices than the mesh was allocated with");
            int o = _vertex++ * 8;
            var origin = _owner!.Painter.Origin;
            _vertices[o] = v.position.x + origin.x;
            _vertices[o + 1] = v.position.y + origin.y;
            _vertices[o + 2] = v.uv.x;
            _vertices[o + 3] = uvY;
            _vertices[o + 4] = v.tint.r / 255f;
            _vertices[o + 5] = v.tint.g / 255f;
            _vertices[o + 6] = v.tint.b / 255f;
            _vertices[o + 7] = v.tint.a / 255f;
            if (_index == _indexCount && _vertex == VertexCount) Draw();
        }

        internal void Draw()
        {
            if (_drawn || _owner == null || !_owner.Live(_lease) || _owner.Painter.List == null || _index < 3) return;
            _drawn = true;
            fixed (float* vp = _vertices)
            fixed (uint* ip = _indices)
                Engine.Api->ui_paint_mesh(_owner.Painter.List, vp, (uint)_vertex, ip, (uint)(_index - _index % 3), _texture);
        }
    }

    /// <summary>Vector drawing for a Paint handler: paths of lines, arcs and curves, stroked or filled, antialiased and clipped to the element's border box; coordinates are the element's, origin at the top-left of its border box (manual 13, "Vector paths").</summary>
    public sealed unsafe class Painter
    {
        internal void* List;
        internal Vec2 Origin;  // the border box's top-left in canvas units, for meshes
        internal ulong ElementHandle;
        private float[] _commands = new float[256];
        private int _count;

        public float LineWidth { get; set; } = 1;
        public Color StrokeColor { get; set; } = Color.Black;
        public Color FillColor { get; set; } = Color.White;
        public LineCap LineCap { get; set; }
        public LineJoin LineJoin { get; set; }
        /// <summary>a miter join longer than this many half line widths becomes a bevel</summary>
        public float MiterLimit { get; set; } = 10;

        public void DrawText(string text, Vec2 position, Color color, float maxWidth = 0)
        {
            if (List == null) return;
            using var t = new Utf8(text, stackalloc byte[256]);
            var c = new JageRgba { r = color.r, g = color.g, b = color.b, a = color.a };
            Engine.Api->ui_paint_text(List, ElementHandle, t.Ptr, t.Length, position.x, position.y, maxWidth, &c);
        }

        public void DrawGlyph(Jage.Input.InputDeviceClass deviceClass, Jage.Input.InputGlyph glyph, float x, float y, float height, Color ink)
        {
            if (List == null || glyph.IsEmpty || !(height > 0f)) return;
            var c = new JageRgba { r = ink.r, g = ink.g, b = ink.b, a = ink.a };
            Engine.Api->ui_paint_glyph(List, ElementHandle, (uint)deviceClass, glyph.Id, x, y, height, &c);
        }

        /// <summary>starts a new path; the path stays after Fill and Stroke, so one path can be filled and then stroked</summary>
        public void BeginPath() => _count = 0;

        public void MoveTo(Vec2 p) => Add(Abi.JAGE_VECTOR_OP_MOVE, p.x, p.y);

        /// <summary>without a current point: a move</summary>
        public void LineTo(Vec2 p) => Add(Abi.JAGE_VECTOR_OP_LINE, p.x, p.y);

        /// <summary>the next subpath starts at this one's start</summary>
        public void ClosePath() => Add(Abi.JAGE_VECTOR_OP_CLOSE);

        /// <summary>joins the current point to the arc's start with a line; a sweep of a full turn or more is one circle</summary>
        public void Arc(Vec2 center, float radius, Angle start, Angle end, ArcDirection direction = ArcDirection.Clockwise) =>
            Add(Abi.JAGE_VECTOR_OP_ARC, center.x, center.y, radius, start.Radians, end.Radians, direction == ArcDirection.CounterClockwise ? 1 : 0);

        /// <summary>a line towards p1 and an arc of the radius tangent to the lines current point to p1 and p1 to p2 (HTML canvas arcTo)</summary>
        public void ArcTo(Vec2 p1, Vec2 p2, float radius) => Add(Abi.JAGE_VECTOR_OP_ARC_TO, p1.x, p1.y, p2.x, p2.y, radius);

        public void BezierCurveTo(Vec2 c1, Vec2 c2, Vec2 p) => Add(Abi.JAGE_VECTOR_OP_CUBIC, c1.x, c1.y, c2.x, c2.y, p.x, p.y);

        public void QuadraticCurveTo(Vec2 c, Vec2 p) => Add(Abi.JAGE_VECTOR_OP_QUAD, c.x, c.y, p.x, p.y);

        public void Stroke()
        {
            if (List == null || _count == 0) return;
            var color = new JageRgba { r = StrokeColor.r, g = StrokeColor.g, b = StrokeColor.b, a = StrokeColor.a };
            uint join = LineJoin switch { LineJoin.Round => Abi.JAGE_VECTOR_JOIN_ROUND, LineJoin.Bevel => Abi.JAGE_VECTOR_JOIN_BEVEL, _ => Abi.JAGE_VECTOR_JOIN_MITER };
            uint cap = LineCap switch { LineCap.Round => Abi.JAGE_VECTOR_CAP_ROUND, LineCap.Square => Abi.JAGE_VECTOR_CAP_SQUARE, _ => Abi.JAGE_VECTOR_CAP_BUTT };
            fixed (float* c = _commands) Engine.Api->ui_paint_vector(List, c, (uint)_count, Abi.JAGE_VECTOR_STROKE, &color, LineWidth, join, cap, MiterLimit);
        }

        /// <summary>every subpath, the open ones taken as closed, as one region under the rule</summary>
        public void Fill(FillRule rule = FillRule.NonZero)
        {
            if (List == null || _count == 0) return;
            var color = new JageRgba { r = FillColor.r, g = FillColor.g, b = FillColor.b, a = FillColor.a };
            uint flags = Abi.JAGE_VECTOR_FILL | (rule == FillRule.OddEven ? Abi.JAGE_VECTOR_EVEN_ODD : 0u);
            fixed (float* c = _commands) Engine.Api->ui_paint_vector(List, c, (uint)_count, flags, &color, 0, 0, 0, 0);
        }

        private void Room(int n)
        {
            if (_count + n > _commands.Length) Array.Resize(ref _commands, Math.Max(_commands.Length * 2, _count + n));
        }

        private void Add(uint op)
        {
            Room(1);
            _commands[_count++] = op;
        }

        private void Add(uint op, float a, float b)
        {
            Room(3);
            _commands[_count] = op; _commands[_count + 1] = a; _commands[_count + 2] = b;
            _count += 3;
        }

        private void Add(uint op, float a, float b, float c, float d)
        {
            Room(5);
            _commands[_count] = op; _commands[_count + 1] = a; _commands[_count + 2] = b; _commands[_count + 3] = c; _commands[_count + 4] = d;
            _count += 5;
        }

        private void Add(uint op, float a, float b, float c, float d, float e)
        {
            Room(6);
            _commands[_count] = op; _commands[_count + 1] = a; _commands[_count + 2] = b; _commands[_count + 3] = c; _commands[_count + 4] = d; _commands[_count + 5] = e;
            _count += 6;
        }

        private void Add(uint op, float a, float b, float c, float d, float e, float f)
        {
            Room(7);
            _commands[_count] = op; _commands[_count + 1] = a; _commands[_count + 2] = b; _commands[_count + 3] = c; _commands[_count + 4] = d; _commands[_count + 5] = e; _commands[_count + 6] = f;
            _count += 7;
        }

        internal void Begin(void* list, Vec2 origin)
        {
            List = list;
            Origin = origin;
            _count = 0;
        }
    }

    /// <summary>A held button's repeated clicks (a stepper): the first at once, then after Delay every Interval milliseconds.</summary>
    public sealed class ClickRepeat
    {
        public Action Action { get; }
        public long Delay { get; }
        public long Interval { get; }
        public ClickRepeat([CalledPerEvent] Action action, long delay, long interval) { Action = action; Delay = delay; Interval = interval; }
        internal float Held = -1, Next;
    }

    /// <summary>An element's scheduler (Element.Schedule): actions on the UI frame tick, timed by the frames' dt.</summary>
    public readonly struct Scheduler
    {
        private readonly Element _element;
        internal Scheduler(Element element) { _element = element; }
        /// <summary>runs the action on the next UI frame, once unless Every repeats it</summary>
        public ScheduledItem Execute([CalledPerFrame] Action action) { var item = new ScheduledItem(_element, action); item.Resume(); return item; }
    }

    /// <summary>A scheduled action. It runs while its element is in a document and waits while it is out.</summary>
    public sealed class ScheduledItem
    {
        public Element Element { get; }
        internal readonly Action Action;
        private Func<bool>? _until;
        private long _delay;
        internal long Interval;
        internal double Due;  // on the UI clock (milliseconds)
        public bool IsActive { get; private set; }
        internal readonly Unit? Owner = Unit.Creating;
        internal ScheduledItem(Element element, Action action) { Element = element; Action = action; }
        /// <summary>the first run waits this long after the item started (or resumed)</summary>
        public ScheduledItem StartingIn(long delayMs) { Due += delayMs - _delay; _delay = delayMs; return this; }
        /// <summary>runs again this long after each run; 0 runs once</summary>
        public ScheduledItem Every(long intervalMs) { Interval = intervalMs; return this; }
        /// <summary>stops the item once the condition holds, asked every frame before the item runs</summary>
        public ScheduledItem Until([CalledPerFrame] Func<bool> stop) { _until = stop; return this; }
        /// <summary>one run this long from now, replacing the pending one; resumes a paused item</summary>
        public void ExecuteLater(long delayMs) { Resume(); Due = Ui.Clock + delayMs; }
        public void Pause() { if (!IsActive) return; IsActive = false; Ui.Scheduled.Remove(this); }
        /// <summary>schedules again: the delay of StartingIn counts from now</summary>
        public void Resume() { if (IsActive) return; IsActive = true; Due = Ui.Clock + _delay; Ui.Scheduled.Add(this); }
        internal bool ShouldStop()
        {
            try { return _until != null && _until(); }
            catch (Exception x) { Fault.Report("ui", "a scheduled item's stop condition threw", x); return true; }
        }
        internal void Stopped() => IsActive = false;
    }

    // The managed side of the UI service: the dispatcher, element wrappers, released handles.
    internal static unsafe class Ui
    {
        private static bool _attached;
        [ThreadStatic] internal static List<Element>? Building;
        // a collected wrapper's element and its GCHandle: only the drain frees the handle, once the native side no longer holds it
        internal static readonly ConcurrentQueue<(ulong Element, nint Self)> Finalized = new();
        internal static readonly Dictionary<Button, Unit?> Repeating = new();
        private sealed class EventFrame
        {
            internal readonly PointerEvent Pointer = new();
            internal readonly KeyEvent Key = new();
            internal readonly ClickEvent Click = new();
            internal readonly FocusEvent Focus = new();
            internal readonly HoverEvent Hover = new();
            internal readonly NavigationMoveEvent Move = new();
            internal readonly SubmitEvent Submit = new();
            internal readonly CancelEvent Cancel = new();
            internal readonly GeometryChangedEvent Geometry = new();
            internal readonly AttachToPanelEvent Attach = new();
            internal readonly DetachFromPanelEvent Detach = new();
            internal readonly CustomStyleResolvedEvent CustomStyle = new();
            internal readonly PaintContext Paint = new();
        }
        private static readonly EventFrame[] Events = CreateEvents();
        private static int _depth;
        private static readonly List<Document> EndingDocuments = new();
        private static readonly List<Document> EndingAfterFrame = new();
        internal static bool IsDispatching => _depth != 0;
        internal static void EndAfterFrame(Document document) { if (!EndingDocuments.Contains(document)) EndingDocuments.Add(document); }
        private static EventFrame[] CreateEvents()
        {
            var frames = new EventFrame[32];
            for (int i = 0; i < frames.Length; ++i) frames[i] = new EventFrame();
            return frames;
        }
        private static class Changes<T>
        {
            internal static readonly ValueChange<T>[] Events = Create();
            internal static int Depth;
            private static ValueChange<T>[] Create()
            {
                var events = new ValueChange<T>[33];
                for (int i = 0; i < events.Length; ++i) events[i] = new ValueChange<T>();
                return events;
            }
        }
        internal static void Change<T>(Action<ValueChange<T>>? handler, Element target, T before, T after)
        {
            if (handler == null) return;
            if (Changes<T>.Depth == Changes<T>.Events.Length) { Log.Error("ui", "UI value callbacks exceeded the dispatch limit"); return; }
            var e = Changes<T>.Events[Changes<T>.Depth++];
            e.Target = target; e.Previous = before; e.Value = after;
            e.Stopped = e.Prevented = e.TrickleDown = false;
            try { handler(e); }
            finally { e.Target = null; e.Previous = e.Value = default!; --Changes<T>.Depth; }
        }

        internal static void Attach()
        {
            if (_attached || !Engine.Attached) return;
            _attached = true;
            Engine.Api->ui_attach(&Dispatch);
            Services.FrameEnded += Frame;
        }

        private static readonly List<(ulong Element, nint Self)> Draining = new(64);  // kept, so a frame after a collection allocates nothing

        // detached elements whose wrapper the collector took: their native side goes on the main thread
        internal static void Drain()
        {
            if (Finalized.IsEmpty) return;
            int first = Draining.Count;  // not 0 for a drain inside a release
            while (Finalized.TryDequeue(out var entry)) Draining.Add(entry);
            int end = Draining.Count;
            if (Engine.Attached)
            {
                // first every element lets go of its collected wrapper's handle, so no release below reports a handle that is freed
                for (int i = first; i < end; ++i)
                {
                    var (h, self) = Draining[i];
                    if (Engine.Api->ui_element_alive(h) != 0 && (nint)Engine.Api->ui_element_user(h) == self) Engine.Api->ui_element_set_user(h, null);
                }
                for (int i = first; i < end; ++i) Engine.Api->ui_element_release(Draining[i].Element);
            }
            for (int i = first; i < end; ++i) GCHandle.FromIntPtr(Draining[i].Self).Free();
            Draining.RemoveRange(first, end - first);
        }

        // the scheduler's clock in milliseconds: the frames' dt summed, so a fixed-hz run schedules the same every time
        internal static double Clock;
        internal static readonly List<ScheduledItem> Scheduled = new();
        private static readonly List<ScheduledItem> Running = new();

        private static void Frame(float dt)
        {
            foreach (Document document in EndingAfterFrame) document.Ended();
            EndingAfterFrame.Clear();
            EndingAfterFrame.AddRange(EndingDocuments);
            EndingDocuments.Clear();
            Drain();
            SceneDocuments.Frame();
            foreach (var (b, owner) in Repeating)
            {
                var previous = Jage.Dispatch.CurrentUnit;
                Jage.Dispatch.CurrentUnit = owner;
                try { b.Tick(dt); }
                finally { Jage.Dispatch.CurrentUnit = previous; }
            }
            Clock += dt * 1000.0;
            if (Scheduled.Count > 0) RunScheduled();
        }

        private static void RunScheduled()
        {
            Running.Clear();
            Running.AddRange(Scheduled);
            try
            {
                foreach (var item in Running)
                {
                    if (!item.IsActive) continue;
                    if (item.Element.RawHandle == 0 || item.ShouldStop()) { item.Pause(); continue; }
                    if (item.Due > Clock || Engine.Api->ui_document_of(item.Element.RawHandle) == 0) continue;  // waits while out of a document
                    double due = item.Due;
                    var previous = Jage.Dispatch.CurrentUnit;
                    Jage.Dispatch.CurrentUnit = item.Owner;
                    try { item.Action(); }
                    catch (Exception x) { Fault.Report("ui", "a scheduled UI action threw", x); }
                    finally { Jage.Dispatch.CurrentUnit = previous; }
                    if (!item.IsActive || item.Due != due) continue;  // paused or moved by ExecuteLater inside the action
                    if (item.Interval > 0) item.Due = Clock + item.Interval;
                    else item.Pause();
                }
            }
            finally { Running.Clear(); }
        }

        internal static Element? Wrap(ulong handle)
        {
            if (handle == 0 || !Engine.Attached) return null;
            void* user = Engine.Api->ui_element_user(handle);
            if (user != null && GCHandle.FromIntPtr((nint)user).Target is Element known) return known;
            string type = NativeText.Read(handle, Engine.Api->ui_element_type_snapshot);
            return type switch
            {
                "Label" => new Label(handle),
                "Button" => new Button(handle),
                "TextField" => new TextField(handle),
                "NumberField" => new NumberField(handle),
                "ListView" => new ListView(handle),
                "Toggle" => new Toggle(handle),
                "Slider" => new Slider(handle),
                "ScrollView" => new ScrollView(handle),
                "Image" => new Image(handle),
                "ProgressBar" => new ProgressBar(handle),
                "Dropdown" => new Dropdown(handle),
                "InputGlyph" => new InputGlyphImage(handle),
                "InputPrompt" => new InputPrompt(handle),
                _ => new Element(handle),
            };
        }

        [UnmanagedCallersOnly]
        private static void Dispatch(void* user, ulong element, JageUiEvent* ev)
        {
            if (_depth == Events.Length) { Log.Error("ui", "UI callbacks exceeded 32 nested dispatches"); return; }
            var frame = Events[_depth++];
            var Pointer = frame.Pointer;
            var Click = frame.Click;
            var Focus = frame.Focus;
            var Hover = frame.Hover;
            var Paint = frame.Paint;
            var previousUnit = Jage.Dispatch.CurrentUnit;
            try
            {
                var gh = GCHandle.FromIntPtr((nint)user);
                if (ev->kind == Abi.JAGE_UI_RELEASED)
                {
                    if (gh.Target is Element gone) gone.Gone();  // a collected wrapper's handle is freed by the drain its finalizer queued
                    return;
                }
                if (gh.Target is not Element e) return;
                // a handler runs as the unit that made the element's document, so what it makes is that unit's
                Document? lifecyclePanel = null;
                if (ev->kind is Abi.JAGE_UI_ATTACH_TO_PANEL or Abi.JAGE_UI_DETACH_FROM_PANEL) Document.TryGetLive(ev->text, out lifecyclePanel);
                Jage.Dispatch.CurrentUnit = (lifecyclePanel != null ? Document.OwnerOfDocument(ev->text) : Document.OwnerOf(element)) ?? previousUnit;
                switch (ev->kind)
                {
                    case Abi.JAGE_UI_ATTACH_TO_PANEL when lifecyclePanel != null:
                        frame.Attach.Target = e;
                        frame.Attach.Stopped = frame.Attach.Prevented = frame.Attach.TrickleDown = false;
                        frame.Attach.DestinationPanel = lifecyclePanel;
                        e.RaiseAttachToPanel(frame.Attach);
                        break;
                    case Abi.JAGE_UI_DETACH_FROM_PANEL when lifecyclePanel != null:
                        frame.Detach.Target = e;
                        frame.Detach.Stopped = frame.Detach.Prevented = frame.Detach.TrickleDown = false;
                        frame.Detach.OriginPanel = lifecyclePanel;
                        e.RaiseDetachFromPanel(frame.Detach);
                        break;
                    case Abi.JAGE_UI_POINTER_DOWN or Abi.JAGE_UI_POINTER_UP or Abi.JAGE_UI_POINTER_MOVE or Abi.JAGE_UI_WHEEL or Abi.JAGE_UI_POINTER_CANCEL:
                        Pointer.Target = e;
                        Pointer.Stopped = false;
                        Pointer.Prevented = (ev->stop & Abi.JAGE_UI_PREVENT_DEFAULT) != 0;
                        Pointer.TrickleDown = (ev->modifiers & Abi.JAGE_UI_TRICKLE_DOWN) != 0;
                        Pointer.PointerId = (uint)ev->value;
                        Pointer.Kind = ev->kind switch { Abi.JAGE_UI_POINTER_DOWN => PointerKind.Down, Abi.JAGE_UI_POINTER_UP => PointerKind.Up, Abi.JAGE_UI_WHEEL => PointerKind.Wheel, Abi.JAGE_UI_POINTER_CANCEL => PointerKind.Cancel, _ => PointerKind.Move };
                        Pointer.Button = ev->button;
                        Pointer.Position = new Vec3(ev->panel_x, ev->panel_y, 0);
                        Pointer.LocalPosition = new Vec3(ev->x, ev->y, 0);
                        Pointer.Wheel = new Vec2(ev->wheel_x, ev->wheel_y);
                        Pointer.Shift = (ev->modifiers & Abi.JAGE_MOD_SHIFT) != 0;
                        Pointer.Ctrl = (ev->modifiers & Abi.JAGE_MOD_CONTROL) != 0;
                        Pointer.Alt = (ev->modifiers & Abi.JAGE_MOD_ALT) != 0;
                        Pointer.ClickCount = (int)ev->clicks;
                        Pointer.Pressure = ev->pressure;
                        Pointer.Radius = ev->radius;
                        Pointer.Tilt = new Vec2(ev->tilt_x, ev->tilt_y);
                        Pointer.PointerType = ev->pointer_type <= Abi.JAGE_POINTER_PEN ? (Jage.Input.PointerType)ev->pointer_type : Jage.Input.PointerType.Mouse;
                        Pointer.IsEraser = (ev->pointer_flags & Abi.JAGE_POINTER_ERASER) != 0;
                        Pointer.IsBarrel = (ev->pointer_flags & Abi.JAGE_POINTER_BARREL) != 0;
                        Pointer.IsUpper = (ev->pointer_flags & Abi.JAGE_POINTER_UPPER) != 0;
                        Pointer.Turn = ev->turn;
                        e.RaisePointer(ev->kind, Pointer);
                        ev->stop = (Pointer.Stopped ? Abi.JAGE_UI_STOP_PROPAGATION : 0u) | (Pointer.Prevented ? Abi.JAGE_UI_PREVENT_DEFAULT : 0u);
                        break;
                    case Abi.JAGE_UI_KEY_DOWN or Abi.JAGE_UI_KEY_UP:
                    {
                        var key = frame.Key;
                        key.Target = e; key.Stopped = false;
                        key.Prevented = (ev->stop & Abi.JAGE_UI_PREVENT_DEFAULT) != 0;
                        key.TrickleDown = (ev->modifiers & Abi.JAGE_UI_TRICKLE_DOWN) != 0;
                        key.KeyCode = (Jage.Input.Key)ev->button;
                        key.Shift = (ev->modifiers & Abi.JAGE_MOD_SHIFT) != 0;
                        key.Ctrl = (ev->modifiers & Abi.JAGE_MOD_CONTROL) != 0;
                        key.Alt = (ev->modifiers & Abi.JAGE_MOD_ALT) != 0;
                        key.Super = (ev->modifiers & Abi.JAGE_MOD_SUPER) != 0;
                        key.Repeat = ev->clicks != 0;
                        e.RaiseKey(ev->kind == Abi.JAGE_UI_KEY_DOWN, key);
                        ev->stop = (key.Stopped ? Abi.JAGE_UI_STOP_PROPAGATION : 0u) | (key.Prevented ? Abi.JAGE_UI_PREVENT_DEFAULT : 0u);
                        break;
                    }
                    case Abi.JAGE_UI_BIND_ROW:
                        if (e is ListView list) list.RaiseBind((uint)ev->value);
                        break;
                    case Abi.JAGE_UI_POINTER_CAPTURE_OUT:
                        Pointer.Target = e;
                        Pointer.Stopped = Pointer.Prevented = Pointer.TrickleDown = false;
                        Pointer.PointerId = (uint)ev->value;
                        Pointer.Kind = PointerKind.None;
                        Pointer.Pressure = 0f;
                        Pointer.Radius = 0f;
                        Pointer.Tilt = default;
                        Pointer.PointerType = Jage.Input.PointerType.Mouse;
                        Pointer.IsEraser = Pointer.IsBarrel = Pointer.IsUpper = false;
                        Pointer.Turn = 0f;
                        e.RaisePointerCaptureOut(Pointer);
                        break;
                    case Abi.JAGE_UI_CLICK:
                        Click.Target = e;
                        Click.Stopped = Click.Prevented = Click.TrickleDown = false;
                        e.RaiseClick(Click);
                        break;
                    case Abi.JAGE_UI_FOCUS or Abi.JAGE_UI_BLUR:
                        Focus.Target = e.Surface;
                        Focus.Stopped = Focus.Prevented = Focus.TrickleDown = false;
                        e.RaiseFocus(ev->kind == Abi.JAGE_UI_FOCUS, Focus);
                        break;
                    case Abi.JAGE_UI_ENTER or Abi.JAGE_UI_LEAVE:
                        Hover.Target = e;
                        Hover.Stopped = Hover.Prevented = Hover.TrickleDown = false;
                        Hover.Entered = ev->kind == Abi.JAGE_UI_ENTER;
                        e.RaiseHover(Hover);
                        break;
                    case Abi.JAGE_UI_NAVIGATION_MOVE or Abi.JAGE_UI_NAVIGATION_MOVE_TRICKLE:
                    {
                        var move = frame.Move;
                        move.Target = e; move.Direction = (NavigationDirection)ev->button; move.Stopped = false;
                        move.TrickleDown = ev->kind == Abi.JAGE_UI_NAVIGATION_MOVE_TRICKLE;
                        move.Shift = (ev->modifiers & Abi.JAGE_MOD_SHIFT) != 0;
                        move.Ctrl = (ev->modifiers & Abi.JAGE_MOD_CONTROL) != 0;
                        move.Alt = (ev->modifiers & Abi.JAGE_MOD_ALT) != 0;
                        move.Prevented = (ev->stop & Abi.JAGE_UI_PREVENT_DEFAULT) != 0;
                        e.RaiseNavigationMove(ev->kind == Abi.JAGE_UI_NAVIGATION_MOVE_TRICKLE, move);
                        ev->stop = (move.Stopped ? Abi.JAGE_UI_STOP_PROPAGATION : 0u) | (move.Prevented ? Abi.JAGE_UI_PREVENT_DEFAULT : 0u);
                        break;
                    }
                    case Abi.JAGE_UI_SUBMIT or Abi.JAGE_UI_SUBMIT_TRICKLE:
                    {
                        var submit = frame.Submit;
                        submit.Target = e; submit.Stopped = false;
                        submit.TrickleDown = ev->kind == Abi.JAGE_UI_SUBMIT_TRICKLE;
                        submit.Shift = (ev->modifiers & Abi.JAGE_MOD_SHIFT) != 0;
                        submit.Ctrl = (ev->modifiers & Abi.JAGE_MOD_CONTROL) != 0;
                        submit.Alt = (ev->modifiers & Abi.JAGE_MOD_ALT) != 0;
                        submit.Prevented = (ev->stop & Abi.JAGE_UI_PREVENT_DEFAULT) != 0;
                        e.RaiseSubmit(ev->kind == Abi.JAGE_UI_SUBMIT_TRICKLE, submit);
                        ev->stop = (submit.Stopped ? Abi.JAGE_UI_STOP_PROPAGATION : 0u) | (submit.Prevented ? Abi.JAGE_UI_PREVENT_DEFAULT : 0u);
                        break;
                    }
                    case Abi.JAGE_UI_CANCEL or Abi.JAGE_UI_CANCEL_TRICKLE:
                    {
                        var cancel = frame.Cancel;
                        cancel.Target = e; cancel.Stopped = false;
                        cancel.TrickleDown = ev->kind == Abi.JAGE_UI_CANCEL_TRICKLE;
                        cancel.Shift = (ev->modifiers & Abi.JAGE_MOD_SHIFT) != 0;
                        cancel.Ctrl = (ev->modifiers & Abi.JAGE_MOD_CONTROL) != 0;
                        cancel.Alt = (ev->modifiers & Abi.JAGE_MOD_ALT) != 0;
                        cancel.Prevented = (ev->stop & Abi.JAGE_UI_PREVENT_DEFAULT) != 0;
                        e.RaiseCancel(ev->kind == Abi.JAGE_UI_CANCEL_TRICKLE, cancel);
                        ev->stop = (cancel.Stopped ? Abi.JAGE_UI_STOP_PROPAGATION : 0u) | (cancel.Prevented ? Abi.JAGE_UI_PREVENT_DEFAULT : 0u);
                        break;
                    }
                    case Abi.JAGE_UI_GEOMETRY:
                        frame.Geometry.Target = e;
                        frame.Geometry.Stopped = frame.Geometry.Prevented = frame.Geometry.TrickleDown = false;
                        frame.Geometry.OldRect = new Rect(ev->x, ev->y, ev->panel_x, ev->panel_y);
                        frame.Geometry.NewRect = new Rect(ev->rect_x, ev->rect_y, ev->rect_width, ev->rect_height);
                        e.RaiseGeometry(frame.Geometry);
                        break;
                    case Abi.JAGE_UI_CUSTOM_STYLE_RESOLVED:
                        frame.CustomStyle.Target = e;
                        frame.CustomStyle.Stopped = frame.CustomStyle.Prevented = frame.CustomStyle.TrickleDown = false;
                        frame.CustomStyle.CustomStyle = new CustomStyle(e);
                        e.RaiseCustomStyleResolved(frame.CustomStyle);
                        break;
                    case Abi.JAGE_UI_CHANGE:
                        e.RaiseChange(ev->value, ev->text != 0 ? Encoding.UTF8.GetString((byte*)ev->text, (int)ev->text_length) : null);
                        break;
                    case Abi.JAGE_UI_CONFIRM:
                        e.RaiseConfirm(ev->value);
                        break;
                    case Abi.JAGE_UI_TEXT:
                        e.RaiseText(Encoding.UTF8.GetString((byte*)ev->text, (int)ev->text_length));
                        break;
                    case Abi.JAGE_UI_PAINT:
                        Paint.Element = e;
                        Paint.ContentRect = new Rect(ev->rect_x, ev->rect_y, ev->rect_width, ev->rect_height);
                        var box = e.WorldBound;
                        Paint.Painter.ElementHandle = element;
                        Paint.Painter.Begin((void*)ev->draw_list, new Vec2(box.x, box.y));
                        Paint.Begin();
                        try { e.RaisePaint(Paint); }
                        finally { Paint.Finish(); Paint.Painter.List = null; }
                        break;
                }
            }
            catch (Exception x)
            {
                Fault.Report("ui", "a UI event handler threw", x);
            }
            finally
            {
                Pointer.Target = Click.Target = Focus.Target = Hover.Target = null;
                frame.Key.Target = frame.Move.Target = frame.Submit.Target = frame.Cancel.Target = frame.Geometry.Target = null;
                frame.Attach.Target = frame.Detach.Target = frame.CustomStyle.Target = null;
                frame.Attach.DestinationPanel = null!;
                frame.Detach.OriginPanel = null!;
                frame.CustomStyle.CustomStyle = default;
                Paint.Element = null!;
                Paint.Painter.ElementHandle = 0;
                Jage.Dispatch.CurrentUnit = previousUnit;
                --_depth;
            }
        }

        internal static void ReleaseAll()
        {
            SceneDocuments.Clear();
            EntityDocuments.Clear();
            Document.DestroyAll();
            foreach (Document document in EndingAfterFrame) document.Ended();
            EndingAfterFrame.Clear();
            foreach (Document document in EndingDocuments) document.Ended();
            EndingDocuments.Clear();
            Drain();
            Repeating.Clear();
            foreach (var item in Scheduled) item.Stopped();
            Scheduled.Clear();
            Running.Clear();
        }

        // what one unit made: its documents, the entity documents among them, its repeating buttons and scheduled items
        internal static void Release(Unit unit)
        {
            SceneDocuments.Release(unit);
            EntityDocuments.Forget(unit);
            Document.Release(unit);
            Font.Release(unit);
            Drain();
            foreach (var (b, owner) in new List<KeyValuePair<Button, Unit?>>(Repeating)) if (unit.Owns(owner)) Repeating.Remove(b);
            for (int i = Scheduled.Count - 1; i >= 0; --i)
            {
                if (!unit.Owns(Scheduled[i].Owner)) continue;
                Scheduled[i].Stopped();
                Scheduled.RemoveAt(i);
            }
        }
    }

    /// <summary>A visual element (chapter 13, "Visual tree"): the tree, classes, inline style, layout, events; controls derive from it.</summary>
    public unsafe class Element : IEnumerable<Element>
    {
        private ulong _handle;
        private bool _released;
        private string _kind = "VisualElement";
        // the element's handle; a released element throws, so it never answers defaults as if it were displayed
        internal ulong Handle => _released ? throw Released() : _handle;
        // the element is gone on the native side, released by the runtime or destroyed with its document
        internal ObjectDisposedException Released() => new(_kind, $"the UI element {_kind} was released: its tree was destroyed or let go");
        internal ulong RawHandle => _handle;
        private GCHandle _self;
        private bool _strong;
        // a detached tree's wrappers share one group, so a reachable wrapper of any of its elements keeps every one of them and the tree
        private TreeGroup? _group;
        private uint _mask, _trickleMask;
        private Action<PointerEvent>? _down, _up, _move, _wheel, _cancel, _captureOut;
        private Action<PointerEvent>? _downTrickle, _upTrickle, _moveTrickle, _wheelTrickle, _cancelTrickle;
        private Action<KeyEvent>? _keyDown, _keyUp, _keyDownTrickle, _keyUpTrickle;
        private Action<ClickEvent>? _click;
        private Action<FocusEvent>? _focus, _blur;
        private Action<HoverEvent>? _enter, _leave;
        private Action<PaintContext>? _paint;
        internal List<MeshWriter>? PaintWriters;  // one writer for each Allocate call of the element's paint, kept with its arrays
        internal bool StaleMeshReported;          // a kept writer of this element was written outside its paint, reported once
        private Action<NavigationMoveEvent>? _navigate, _navigateTrickle;
        private Action<SubmitEvent>? _submit, _submitTrickle;
        private Action<CancelEvent>? _navigationCancel, _navigationCancelTrickle;
        private Action<GeometryChangedEvent>? _geometry;
        private Action<AttachToPanelEvent>? _attachToPanel;
        private Action<DetachFromPanelEvent>? _detachFromPanel;
        private Action<CustomStyleResolvedEvent>? _customStyle;
        internal string? CachedText;

        public Element() : this("VisualElement") { }

        protected Element(string type)
        {
            Ui.Attach();
            _kind = type;
            using var t = new Utf8(type, stackalloc byte[32]);
            _handle = Engine.Attached ? Engine.Api->ui_element_create(t.Ptr, t.Length) : 0;
            Bind(false);
            if (_handle != 0)
            {
                new TreeGroup().Add(this);
                Ui.Building?.Add(this);
            }
        }

        internal Element(ulong handle)
        {
            _handle = handle;
            if (handle != 0 && Engine.Attached) _kind = NativeText.Read(handle, Engine.Api->ui_element_type_snapshot);
            bool attached = handle != 0 && Engine.Attached && Engine.Api->ui_document_of(handle) != 0;
            Bind(attached);
            if (!attached && handle != 0) TreeGroup.Of(handle).Add(this);
        }

        private void Bind(bool strong)
        {
            if (_handle == 0) return;
            _self = GCHandle.Alloc(this, strong ? GCHandleType.Normal : GCHandleType.Weak);
            _strong = strong;
            Engine.Api->ui_element_set_user(_handle, (void*)GCHandle.ToIntPtr(_self));
        }

        // a document's tree holds its wrappers; a detached tree's wrappers are weak and hold each other through their group
        internal void Hold(bool strong)
        {
            if (_handle == 0 || strong == _strong || !_self.IsAllocated) return;
            var old = _self;
            _self = GCHandle.Alloc(this, strong ? GCHandleType.Normal : GCHandleType.Weak);
            _strong = strong;
            Engine.Api->ui_element_set_user(_handle, (void*)GCHandle.ToIntPtr(_self));
            old.Free();
        }

        internal virtual void OnReleased() { }

        internal void Gone()
        {
            OnReleased();
            if (_self.IsAllocated) _self.Free();
            _group?.Remove(this);
            _handle = 0;
            _released = true;
            GC.SuppressFinalize(this);
        }

        ~Element()
        {
            if (!_self.IsAllocated) return;
            if (_handle != 0) Ui.Finalized.Enqueue((_handle, GCHandle.ToIntPtr(_self)));
            else _self.Free();
        }

        // after a change of the tree: the wrappers of the element's subtree join the group of its new tree, or are held by its document
        internal static void Regroup(Element child)
        {
            Regroup(child.Handle);
            GC.KeepAlive(child);  // the child may be referenced by nothing else until its group holds it
        }

        // a detached root without a wrapper gets one, so its tree goes when its group does
        internal static void Regroup(ulong element)
        {
            if (element == 0 || !Engine.Attached || Engine.Api->ui_element_alive(element) == 0) return;
            var wrappers = new List<Element>();
            Collect(element, wrappers);
            if (Engine.Api->ui_document_of(element) != 0)
            {
                foreach (var w in wrappers) { w._group?.Remove(w); w.Hold(true); }
                return;
            }
            ulong parent = Engine.Api->ui_element_parent(element);
            var group = parent != 0 ? TreeGroup.Of(parent) : new TreeGroup();
            if (parent == 0 && Engine.Api->ui_element_user(element) == null && Ui.Wrap(element) is { } root) wrappers.Add(root);
            foreach (var w in wrappers) { group.Add(w); w.Hold(false); }
        }

        private static void Collect(ulong element, List<Element> into)
        {
            void* user = Engine.Api->ui_element_user(element);
            if (user != null && GCHandle.FromIntPtr((nint)user).Target is Element e) into.Add(e);
            uint n = Engine.Api->ui_element_child_count(element);
            for (uint i = 0; i < n; ++i) Collect(Engine.Api->ui_element_child(element, i), into);
        }

        internal sealed class TreeGroup
        {
            private readonly HashSet<Element> _members = new(ReferenceEqualityComparer.Instance);
            internal void Add(Element e)
            {
                if (e._group == this) return;
                e._group?._members.Remove(e);
                e._group = this;
                _members.Add(e);
            }
            internal void Remove(Element e)
            {
                if (e._group != this) return;
                _members.Remove(e);
                e._group = null;
            }
            // the group of the detached tree the element is in: that of the nearest wrapped element on its way to the root
            internal static TreeGroup Of(ulong element)
            {
                for (ulong h = element; h != 0; h = Engine.Api->ui_element_parent(h))
                {
                    void* user = Engine.Api->ui_element_user(h);
                    if (user != null && GCHandle.FromIntPtr((nint)user).Target is Element { _group: { } g }) return g;
                }
                return new TreeGroup();
            }
        }

        public bool IsAlive => !_released && _handle != 0 && Engine.Attached && Engine.Api->ui_element_alive(_handle) != 0;
        public string Type => Handle != 0 ? NativeText.Read(Handle, Engine.Api->ui_element_type_snapshot) : "";
        public object? UserData { get; set; }

        // ---- tree: Add, Insert, the indexer, ChildCount and Clear act on the content container ----

        public virtual Element ContentContainer => this;
        public Element? Parent => Ui.Wrap(Engine.Api->ui_element_parent(Handle));
        public int ChildCount => (int)Engine.Api->ui_element_child_count(ContentContainer.Handle);
        public Element this[int index] => Ui.Wrap(Engine.Api->ui_element_child(ContentContainer.Handle, (uint)index)) ?? throw new ArgumentOutOfRangeException(nameof(index));
        public IEnumerable<Element> Children { get { int n = ChildCount; for (int i = 0; i < n; ++i) yield return this[i]; } }
        /// <summary>the element's own children, past a content container (a scroll view's viewport and scrollers)</summary>
        public ElementHierarchy Hierarchy => new(this);
        public IEnumerator<Element> GetEnumerator() => Children.GetEnumerator();
        IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();
        public int IndexOf(Element child) => child.Parent == ContentContainer ? (int)Engine.Api->ui_element_index(child.Handle) : -1;
        public bool Contains(Element? child)
        {
            for (var p = child?.Parent; p != null; p = p.Parent) if (p == this) return true;
            return false;
        }

        public void Add(Element child) => Insert(-1, child);

        public void Insert(int index, Element child)
        {
            Ui.Drain();
            if (Engine.Api->ui_element_insert(ContentContainer.Handle, index < 0 ? 0xFFFFFFFFu : (uint)index, child.Handle) != 0) Regroup(child);
            StyleSheetSet.ApplyPending();
        }

        public void Remove(Element child)
        {
            if (child.Parent != ContentContainer) return;
            child.RemoveFromParent();
        }

        public void RemoveAt(int index) => this[index].RemoveFromParent();

        public void RemoveFromParent()
        {
            if (Handle == 0) return;
            Engine.Api->ui_element_remove(Handle);
            Regroup(this);
        }

        public void Clear()
        {
            ulong c = ContentContainer.Handle;
            uint n = Engine.Api->ui_element_child_count(c);
            var children = new List<ulong>((int)n);
            for (uint i = 0; i < n; ++i) children.Add(Engine.Api->ui_element_child(c, i));
            Engine.Api->ui_element_clear(c);
            foreach (ulong h in children) Regroup(h);
        }

        public void BringToFront() => Engine.Api->ui_element_bring_to_front(Handle);
        public virtual void Blur() => Engine.Api->ui_element_blur(Handle);
        public bool CapturePointer(uint pointerId) => Engine.Api->ui_element_capture_pointer(Handle, pointerId, 1) != 0;
        public void ReleasePointer(uint pointerId) => Engine.Api->ui_element_capture_pointer(Handle, pointerId, 0);
        public bool HasPointerCapture(uint pointerId) => Engine.Api->ui_element_has_pointer_capture(Handle, pointerId) != 0;
        public Vec2 LocalToWorld(Vec2 point) { Vec2 result = default; Engine.Api->ui_element_convert_point(Handle, 0, point.x, point.y, &result.x); return result; }
        public Vec2 WorldToLocal(Vec2 point) { Vec2 result = default; Engine.Api->ui_element_convert_point(0, Handle, point.x, point.y, &result.x); return result; }
        public Vec2 ChangeCoordinatesTo(Element other, Vec2 point) { TryChangeCoordinatesTo(other, point, out Vec2 result); return result; }
        public bool TryChangeCoordinatesTo(Element other, Vec2 point, out Vec2 result)
        {
            Vec2 converted = default;
            bool ok = Engine.Api->ui_element_convert_point(Handle, other.Handle, point.x, point.y, &converted.x) != 0;
            result = converted;
            return ok;
        }
        public string Tooltip { get => GetAttribute("tooltip") ?? ""; set => SetAttribute("tooltip", value); }
        public virtual void Focus() => Engine.Api->ui_element_focus(Handle);
        public void Repaint() => Engine.Api->ui_element_repaint(Handle);
        public void Send(UiEvent e)
        {
            var target = e.Target ?? this;
            if (e is PointerEvent { Kind: not PointerKind.None } p)
            {
                // a pointer at its position through the document, as the panel delivers the mouse's
                uint kind = p.Kind switch { PointerKind.Down => Abi.JAGE_UI_POINTER_DOWN, PointerKind.Up => Abi.JAGE_UI_POINTER_UP, PointerKind.Wheel => Abi.JAGE_UI_WHEEL, PointerKind.Cancel => Abi.JAGE_UI_POINTER_CANCEL, _ => Abi.JAGE_UI_POINTER_MOVE };
                target.Document?.Pointer(kind, new Vec2(p.Position.x, p.Position.y), p.Button, p.Wheel,
                    touch: p.PointerType != Jage.Input.PointerType.Mouse, pointerId: p.PointerId,
                    pressure: p.Pressure, radius: p.Radius, tilt: p.Tilt, pointerType: p.PointerType, isEraser: p.IsEraser,
                    isBarrel: p.IsBarrel, isUpper: p.IsUpper, turn: p.Turn);
                return;
            }
            if (e is NavigationMoveEvent m)
            {
                // trickle-down, bubble, then the focus moves from the target unless a handler prevented it
                Engine.Api->ui_element_navigate(target.Handle, (uint)m.Direction);
                return;
            }
            if (e is CancelEvent) { target.Cancel(); return; }
            Engine.Api->ui_element_send(target.Handle, e is ClickEvent ? Abi.JAGE_UI_CLICK : Abi.JAGE_UI_SUBMIT);
        }
        public Document? Document => Jage.UI.Document.Of(this);

        public T? Ancestor<T>() where T : Element
        {
            for (var p = Parent; p != null; p = p.Parent) if (p is T t) return t;
            return null;
        }

        // ---- identity, classes, state ----

        public string Name
        {
            get => NativeText.Read(Handle, Engine.Api->ui_element_name_snapshot);
            set { using var n = new Utf8(value, stackalloc byte[64]); Engine.Api->ui_element_set_name(Handle, n.Ptr, n.Length); }
        }

        public bool HasClass(string name) { using var n = new Utf8(name, stackalloc byte[64]); return Engine.Api->ui_element_has_class(Handle, n.Ptr, n.Length) != 0; }
        public void SetClass(string name, bool on) { using var n = new Utf8(name, stackalloc byte[64]); Engine.Api->ui_element_set_class(Handle, n.Ptr, n.Length, on ? 1 : 0); }
        public void AddClass(string name) => SetClass(name, true);
        public void RemoveClass(string name) => SetClass(name, false);
        public void ToggleClass(string name) => SetClass(name, !HasClass(name));
        public string[] Classes => NativeText.Read(Handle, Engine.Api->ui_element_classes_snapshot).Split(' ', StringSplitOptions.RemoveEmptyEntries);

        public bool EnabledSelf => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_ENABLED) != 0;
        public bool EnabledInHierarchy => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_ENABLED_IN_TREE) != 0;
        public void SetEnabled(bool on) => Engine.Api->ui_element_set_state(Handle, Abi.JAGE_UI_STATE_ENABLED, on ? 1 : 0);
        public bool Focusable { get => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_FOCUSABLE) != 0; set => Engine.Api->ui_element_set_state(Handle, Abi.JAGE_UI_STATE_FOCUSABLE, value ? 1 : 0); }
        /// <summary>Explicit hit-test mode. Setting this locks the choice so registering a pointer handler will not override it; Label and InputGlyph default to Ignore.</summary>
        public Picking Picking
        {
            get => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_PICKING) != 0 ? Picking.Position : Picking.Ignore;
            set => Engine.Api->ui_element_set_state(Handle, Abi.JAGE_UI_STATE_PICKING, value == Picking.Position ? 1 : 0);
        }
        /// <summary>True while this element or any picked descendant is under the pointer (:hover pseudo-state).</summary>
        public bool IsHovered => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_HOVERED) != 0;
        public virtual bool IsFocused => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_FOCUSED) != 0;
        public bool IsVisible => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_VISIBLE) != 0;

        public virtual string? GetAttribute(string key)
        {
            using var k = new Utf8(key, stackalloc byte[128]);
            byte* data = null;
            uint n = Engine.Api->ui_element_attribute_snapshot(Handle, k.Ptr, k.Length, &data);
            string text = NativeText.Take(data, n);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw Released();
            return n == uint.MaxValue ? null : text;
        }
        public virtual void SetAttribute(string key, string value)
        {
            using var k = new Utf8(key, stackalloc byte[64]);
            using var v = new Utf8(value, stackalloc byte[128]);
            Engine.Api->ui_element_set_attribute(Handle, k.Ptr, k.Length, v.Ptr, v.Length);
        }

        // ---- style and layout ----

        private ElementStyle? _style;
        public ElementStyle Style => _style ??= new ElementStyle(this);
        public ComputedStyle ComputedStyle
        {
            get
            {
                JageUiStyle s;
                Engine.Api->ui_element_style(Handle, &s);
                string source = NativeText.Read(Handle, Engine.Api->ui_element_background_snapshot);
                var flexDirection = (FlexDirection)Engine.Api->ui_element_flex_direction(Handle);
                return new ComputedStyle(s, Layout, new Background(source), flexDirection);
            }
        }
        /// <summary>Read-only view of the resolved custom stylesheet properties (--name) in force on this element.</summary>
        public CustomStyle CustomStyle => new(this);
        public StyleSheetSet StyleSheets => new(this);

        private JageUiLayout Box() { JageUiLayout l; Engine.Api->ui_element_layout(Handle, &l); return l; }
        /// <summary>the border box relative to the parent, in canvas pixels, and the content box relative to the element</summary>
        public Rect Layout { get { var l = Box(); return new Rect(l.x, l.y, l.width, l.height); } }
        public Rect WorldBound { get { var l = Box(); return new Rect(l.world_x, l.world_y, l.world_width, l.world_height); } }
        public Rect ContentRect { get { var l = Box(); return new Rect(l.content_x, l.content_y, l.content_width, l.content_height); } }

        // ---- events ----

        private void Listen(uint kind, bool on, bool trickleDown = false)
        {
            if (trickleDown)
            {
                uint next = on ? _trickleMask | (1u << (int)kind) : _trickleMask & ~(1u << (int)kind);
                if (next != _trickleMask) { _trickleMask = next; Engine.Api->ui_element_listen_trickle(Handle, next); }
                return;
            }
            uint mask = on ? _mask | (1u << (int)kind) : _mask & ~(1u << (int)kind);
            if (mask == _mask) return;
            _mask = mask;
            Engine.Api->ui_element_listen(Handle, _mask);
        }

        public void OnPointerDown([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _downTrickle += h; Listen(Abi.JAGE_UI_POINTER_DOWN, true, true); }
            else { _down += h; Listen(Abi.JAGE_UI_POINTER_DOWN, true); }
        }
        public void OnPointerUp([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _upTrickle += h; Listen(Abi.JAGE_UI_POINTER_UP, true, true); }
            else { _up += h; Listen(Abi.JAGE_UI_POINTER_UP, true); }
        }
        public void OnPointerMove([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _moveTrickle += h; Listen(Abi.JAGE_UI_POINTER_MOVE, true, true); }
            else { _move += h; Listen(Abi.JAGE_UI_POINTER_MOVE, true); }
        }
        public void OnWheel([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _wheelTrickle += h; Listen(Abi.JAGE_UI_WHEEL, true, true); }
            else { _wheel += h; Listen(Abi.JAGE_UI_WHEEL, true); }
        }
        public void OnPointerCancel([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _cancelTrickle += h; Listen(Abi.JAGE_UI_POINTER_CANCEL, true, true); }
            else { _cancel += h; Listen(Abi.JAGE_UI_POINTER_CANCEL, true); }
        }
        public void OffPointerCancel([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _cancelTrickle -= h; Listen(Abi.JAGE_UI_POINTER_CANCEL, _cancelTrickle != null, true); }
            else { _cancel -= h; Listen(Abi.JAGE_UI_POINTER_CANCEL, _cancel != null); }
        }
        public void OnPointerCaptureOut([CalledPerEvent] Action<PointerEvent> h) { _captureOut += h; Listen(Abi.JAGE_UI_POINTER_CAPTURE_OUT, true); }
        public void OffPointerCaptureOut([CalledPerEvent] Action<PointerEvent> h) { _captureOut -= h; Listen(Abi.JAGE_UI_POINTER_CAPTURE_OUT, _captureOut != null); }
        public void OnAttachToPanel([CalledPerEvent] Action<AttachToPanelEvent> h) { _attachToPanel += h; Listen(Abi.JAGE_UI_ATTACH_TO_PANEL, true); }
        public void OffAttachToPanel([CalledPerEvent] Action<AttachToPanelEvent> h) { _attachToPanel -= h; Listen(Abi.JAGE_UI_ATTACH_TO_PANEL, _attachToPanel != null); }
        public void OnDetachFromPanel([CalledPerEvent] Action<DetachFromPanelEvent> h) { _detachFromPanel += h; Listen(Abi.JAGE_UI_DETACH_FROM_PANEL, true); }
        public void OffDetachFromPanel([CalledPerEvent] Action<DetachFromPanelEvent> h) { _detachFromPanel -= h; Listen(Abi.JAGE_UI_DETACH_FROM_PANEL, _detachFromPanel != null); }
        public void OnKeyDown([CalledPerEvent] Action<KeyEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _keyDownTrickle += h; Listen(Abi.JAGE_UI_KEY_DOWN, true, true); }
            else { _keyDown += h; Listen(Abi.JAGE_UI_KEY_DOWN, true); }
        }
        public void OffKeyDown([CalledPerEvent] Action<KeyEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _keyDownTrickle -= h; Listen(Abi.JAGE_UI_KEY_DOWN, _keyDownTrickle != null, true); }
            else { _keyDown -= h; Listen(Abi.JAGE_UI_KEY_DOWN, _keyDown != null); }
        }
        public void OnKeyUp([CalledPerEvent] Action<KeyEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _keyUpTrickle += h; Listen(Abi.JAGE_UI_KEY_UP, true, true); }
            else { _keyUp += h; Listen(Abi.JAGE_UI_KEY_UP, true); }
        }
        public void OffKeyUp([CalledPerEvent] Action<KeyEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _keyUpTrickle -= h; Listen(Abi.JAGE_UI_KEY_UP, _keyUpTrickle != null, true); }
            else { _keyUp -= h; Listen(Abi.JAGE_UI_KEY_UP, _keyUp != null); }
        }
        public void OnClick([CalledPerEvent] Action<ClickEvent> h) { _click += h; Listen(Abi.JAGE_UI_CLICK, true); }
        public virtual void OnFocus([CalledPerEvent] Action<FocusEvent> h) { _focus += h; Listen(Abi.JAGE_UI_FOCUS, true); }
        public virtual void OnBlur([CalledPerEvent] Action<FocusEvent> h) { _blur += h; Listen(Abi.JAGE_UI_BLUR, true); }
        // the object a game holds for this element: a labelled field's input answers as its TextField
        internal virtual Element Surface => this;
        /// <summary>Fires only when this element itself becomes the hit element (does not bubble or fire on ancestors when entering a pickable child). Turns default Ignore picking on unless explicitly set.</summary>
        public void OnPointerEnter([CalledPerEvent] Action<HoverEvent> h) { _enter += h; Listen(Abi.JAGE_UI_ENTER, true); }
        /// <summary>Fires only when this element stops being the hit element (including when moving onto a pickable child). Turns default Ignore picking on unless explicitly set.</summary>
        public void OnPointerLeave([CalledPerEvent] Action<HoverEvent> h) { _leave += h; Listen(Abi.JAGE_UI_LEAVE, true); }
        public void OffPointerDown([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _downTrickle -= h; Listen(Abi.JAGE_UI_POINTER_DOWN, _downTrickle != null, true); }
            else { _down -= h; Listen(Abi.JAGE_UI_POINTER_DOWN, _down != null); }
        }
        public void OffPointerUp([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _upTrickle -= h; Listen(Abi.JAGE_UI_POINTER_UP, _upTrickle != null, true); }
            else { _up -= h; Listen(Abi.JAGE_UI_POINTER_UP, _up != null); }
        }
        public void OffPointerMove([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _moveTrickle -= h; Listen(Abi.JAGE_UI_POINTER_MOVE, _moveTrickle != null, true); }
            else { _move -= h; Listen(Abi.JAGE_UI_POINTER_MOVE, _move != null); }
        }
        public void OffWheel([CalledPerEvent] Action<PointerEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _wheelTrickle -= h; Listen(Abi.JAGE_UI_WHEEL, _wheelTrickle != null, true); }
            else { _wheel -= h; Listen(Abi.JAGE_UI_WHEEL, _wheel != null); }
        }
        public void OffClick([CalledPerEvent] Action<ClickEvent> h) { _click -= h; Listen(Abi.JAGE_UI_CLICK, _click != null || ClickListened); }
        public void OffFocus([CalledPerEvent] Action<FocusEvent> h) { _focus -= h; Listen(Abi.JAGE_UI_FOCUS, _focus != null); }
        public void OffBlur([CalledPerEvent] Action<FocusEvent> h) { _blur -= h; Listen(Abi.JAGE_UI_BLUR, _blur != null); }
        /// <summary>navigation events: trickleDown hears them on the way from the root to the target, else on the way back up</summary>
        public void OnNavigationMove([CalledPerEvent] Action<NavigationMoveEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _navigateTrickle += h; Listen(Abi.JAGE_UI_NAVIGATION_MOVE_TRICKLE, true); }
            else { _navigate += h; Listen(Abi.JAGE_UI_NAVIGATION_MOVE, true); }
        }
        public void OffNavigationMove([CalledPerEvent] Action<NavigationMoveEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _navigateTrickle -= h; Listen(Abi.JAGE_UI_NAVIGATION_MOVE_TRICKLE, _navigateTrickle != null); }
            else { _navigate -= h; Listen(Abi.JAGE_UI_NAVIGATION_MOVE, _navigate != null); }
        }
        public void OnSubmit([CalledPerEvent] Action<SubmitEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _submitTrickle += h; Listen(Abi.JAGE_UI_SUBMIT_TRICKLE, true); }
            else { _submit += h; Listen(Abi.JAGE_UI_SUBMIT, true); }
        }
        public void OffSubmit([CalledPerEvent] Action<SubmitEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _submitTrickle -= h; Listen(Abi.JAGE_UI_SUBMIT_TRICKLE, _submitTrickle != null); }
            else { _submit -= h; Listen(Abi.JAGE_UI_SUBMIT, _submit != null); }
        }
        /// <summary>a navigation cancel (Escape, a gamepad's east button); PreventDefault or StopPropagation tells the sender it was taken</summary>
        public void OnCancel([CalledPerEvent] Action<CancelEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _navigationCancelTrickle += h; Listen(Abi.JAGE_UI_CANCEL_TRICKLE, true); }
            else { _navigationCancel += h; Listen(Abi.JAGE_UI_CANCEL, true); }
        }
        public void OffCancel([CalledPerEvent] Action<CancelEvent> h, bool trickleDown = false)
        {
            if (trickleDown) { _navigationCancelTrickle -= h; Listen(Abi.JAGE_UI_CANCEL_TRICKLE, _navigationCancelTrickle != null); }
            else { _navigationCancel -= h; Listen(Abi.JAGE_UI_CANCEL, _navigationCancel != null); }
        }
        /// <summary>sends a navigation cancel from this element, also a disabled one; true when an open number pad or a handler took it</summary>
        public bool Cancel() => Engine.Api->ui_element_cancel(Handle) != 0;
        /// <summary>after a layout that changed Layout: the rect before and the new one</summary>
        public void OnGeometryChanged([CalledPerEvent] Action<GeometryChangedEvent> h) { _geometry += h; Listen(Abi.JAGE_UI_GEOMETRY, true); }
        public void OffGeometryChanged([CalledPerEvent] Action<GeometryChangedEvent> h) { _geometry -= h; Listen(Abi.JAGE_UI_GEOMETRY, _geometry != null); }
        /// <summary>after a cascade resolves or changes this element's custom stylesheet properties (--name)</summary>
        public void OnCustomStyleResolved([CalledPerEvent] Action<CustomStyleResolvedEvent> h) { _customStyle += h; Listen(Abi.JAGE_UI_CUSTOM_STYLE_RESOLVED, true); }
        public void OffCustomStyleResolved([CalledPerEvent] Action<CustomStyleResolvedEvent> h) { _customStyle -= h; Listen(Abi.JAGE_UI_CUSTOM_STYLE_RESOLVED, _customStyle != null); }

        /// <summary>work on the UI frame tick while the element is in a document</summary>
        public Scheduler Schedule => new(this);

        /// <summary>custom drawing after the element's own paint</summary>
        [CalledPerFrame] public event Action<PaintContext> Paint
        {
            add { _paint += value; Listen(Abi.JAGE_UI_PAINT, true); }
            remove { _paint -= value; Listen(Abi.JAGE_UI_PAINT, _paint != null); }
        }

        internal virtual bool ClickListened => false;
        internal void ListenClick(bool on) => Listen(Abi.JAGE_UI_CLICK, on || _click != null);
        internal void ListenKind(uint kind, bool on) => Listen(kind, on);

        internal void RaisePointer(uint kind, PointerEvent e)
        {
            if (e.TrickleDown)
            {
                switch (kind)
                {
                    case Abi.JAGE_UI_POINTER_DOWN: _downTrickle?.Invoke(e); break;
                    case Abi.JAGE_UI_POINTER_UP: _upTrickle?.Invoke(e); break;
                    case Abi.JAGE_UI_POINTER_MOVE: _moveTrickle?.Invoke(e); break;
                    case Abi.JAGE_UI_WHEEL: _wheelTrickle?.Invoke(e); break;
                    case Abi.JAGE_UI_POINTER_CANCEL: _cancelTrickle?.Invoke(e); break;
                }
                return;
            }
            switch (kind)
            {
                case Abi.JAGE_UI_POINTER_CANCEL: _cancel?.Invoke(e); OnPointerReleased(e); break;
                case Abi.JAGE_UI_POINTER_DOWN: _down?.Invoke(e); if (!e.IsDefaultPrevented) OnPointerPressed(e); break;
                case Abi.JAGE_UI_POINTER_UP: _up?.Invoke(e); OnPointerReleased(e); break;
                case Abi.JAGE_UI_POINTER_MOVE: _move?.Invoke(e); break;
                case Abi.JAGE_UI_WHEEL: _wheel?.Invoke(e); break;
            }
        }
        internal void RaiseKey(bool down, KeyEvent e) => (e.TrickleDown ? (down ? _keyDownTrickle : _keyUpTrickle) : (down ? _keyDown : _keyUp))?.Invoke(e);
        internal void RaisePointerCaptureOut(PointerEvent e) => _captureOut?.Invoke(e);
        internal virtual void OnPointerPressed(PointerEvent e) { }
        internal virtual void OnPointerReleased(PointerEvent e) { }
        internal virtual void RaiseClick(ClickEvent e) => _click?.Invoke(e);
        internal virtual void RaiseFocus(bool focus, FocusEvent e) => (focus ? _focus : _blur)?.Invoke(e);
        internal void RaiseHover(HoverEvent e) => (e.Entered ? _enter : _leave)?.Invoke(e);
        internal virtual void RaiseChange(double value, string? text) { }
        internal virtual void RaiseConfirm(double value) { }
        internal virtual void RaiseText(string text) { }
        internal void RaisePaint(PaintContext c) => _paint?.Invoke(c);
        internal void RaiseNavigationMove(bool trickleDown, NavigationMoveEvent e) => (trickleDown ? _navigateTrickle : _navigate)?.Invoke(e);
        internal void RaiseSubmit(bool trickleDown, SubmitEvent e) => (trickleDown ? _submitTrickle : _submit)?.Invoke(e);
        internal void RaiseCancel(bool trickleDown, CancelEvent e) => (trickleDown ? _navigationCancelTrickle : _navigationCancel)?.Invoke(e);
        internal void RaiseGeometry(GeometryChangedEvent e) => _geometry?.Invoke(e);
        internal void RaiseAttachToPanel(AttachToPanelEvent e) => _attachToPanel?.Invoke(e);
        internal void RaiseDetachFromPanel(DetachFromPanelEvent e) => _detachFromPanel?.Invoke(e);
        internal void RaiseCustomStyleResolved(CustomStyleResolvedEvent e)
        {
            var snapshot = _customStyle;
            if (snapshot == null) return;
            if (snapshot.HasSingleTarget) { snapshot(e); return; }
            foreach (Action<CustomStyleResolvedEvent> handler in Delegate.EnumerateInvocationList(snapshot))
            {
                if (!ReferenceEquals(_customStyle, snapshot) && !ContainsCustomStyleHandler(_customStyle, handler)) continue;
                handler(e);
            }
        }
        private static bool ContainsCustomStyleHandler(Action<CustomStyleResolvedEvent>? list, Action<CustomStyleResolvedEvent> target)
        {
            if (list == null) return false;
            foreach (Action<CustomStyleResolvedEvent> item in Delegate.EnumerateInvocationList(list))
                if (item == target) return true;
            return false;
        }

        // ---- queries ----

        /// <summary>the subtree's elements of type T with a name and a class (either may be null), in document order</summary>
        public ElementQuery<T> Query<T>(string? name = null, string? className = null) where T : Element => new(this, name, className);
        public ElementQuery<Element> Query(string? name = null, string? className = null) => new(this, name, className);
        public T? Find<T>(string? name = null, string? className = null) where T : Element => Query<T>(name, className).FirstOrNull;
        public Element? Find(string? name = null, string? className = null) => Query<Element>(name, className).FirstOrNull;

        internal List<Element> Select(string selector)
        {
            var list = new List<Element>();
            using var s = new Utf8(selector, stackalloc byte[128]);
            void* data = null;
            uint n = Engine.Api->ui_element_query_snapshot(Handle, s.Ptr, s.Length, &data);
            ulong[] handles = NativeData.Take<ulong>(data, n);
            foreach (ulong h in handles) if (Ui.Wrap(h) is { } e) list.Add(e);
            return list;
        }

        internal string ReadText()
        {
            byte* data = null;
            uint n = Engine.Api->ui_element_text_snapshot(Handle, &data);
            using var owned = new NativeSnapshot(data);
            if (data == null || n == uint.MaxValue) return CachedText = "";
            var bytes = new ReadOnlySpan<byte>(data, checked((int)n));
            if (CachedText != null && NativeText.Same(bytes, CachedText)) return CachedText;
            return CachedText = Encoding.UTF8.GetString(bytes);
        }

        internal void WriteText(string? value)
        {
            value ??= "";
            CachedText = value;
            using var t = new Utf8(value, stackalloc byte[256]);
            Engine.Api->ui_element_set_text(Handle, t.Ptr, t.Length);
        }

        internal void SetStyle(ReadOnlySpan<byte> property, ReadOnlySpan<char> css)
        {
            Span<byte> v = stackalloc byte[256];
            int n = Encoding.UTF8.GetBytes(css, v);
            fixed (byte* p = property) fixed (byte* q = v) Engine.Api->ui_element_set_style(Handle, p, (uint)property.Length, q, (uint)n);
        }

        internal void SetStyleText(string property, string value)
        {
            using var p = new Utf8(property, stackalloc byte[64]);
            using var v = new Utf8(value ?? "", stackalloc byte[256]);
            Engine.Api->ui_element_set_style(Handle, p.Ptr, p.Length, v.Ptr, v.Length);
        }

        // the inline value's UTF-8 length, its bytes in `buffer` when they fit; -1 when the element has none
        internal int InlineStyle(ReadOnlySpan<byte> property, Span<byte> buffer)
        {
            uint n;
            fixed (byte* p = property)
            fixed (byte* o = buffer)
                n = Engine.Api->ui_element_inline_style(Handle, p, (uint)property.Length, o, (uint)buffer.Length);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw Released();
            return n == uint.MaxValue ? -1 : (int)n;
        }

        internal string? InlineStyle(ReadOnlySpan<byte> property)
        {
            byte* data = null;
            uint n;
            fixed (byte* p = property) n = Engine.Api->ui_element_inline_style_snapshot(Handle, p, (uint)property.Length, &data);
            string text = NativeText.Take(data, n);
            if (n == Abi.JAGE_UI_RELEASED_ELEMENT) throw Released();
            return n == uint.MaxValue ? null : text;
        }
    }

    /// <summary>The results of Element.Query: elements of type T in document order.</summary>
    public readonly struct ElementQuery<T> : IEnumerable<T> where T : Element
    {
        private readonly Element _root;
        private readonly string? _name, _class;
        private readonly Func<T, bool>? _where;
        internal ElementQuery(Element root, string? name, string? cls, Func<T, bool>? where = null) { _root = root; _name = name; _class = cls; _where = where; }

        /// <summary>the matches a predicate keeps</summary>
        public ElementQuery<T> Where([CalledInline] Func<T, bool> predicate)
        {
            var before = _where;
            return new ElementQuery<T>(_root, _name, _class, before == null ? predicate : e => before(e) && predicate(e));
        }

        private string Selector()
        {
            var sb = new StringBuilder();
            string? type = NativeType(typeof(T));
            if (type != null) sb.Append(type);
            if (!string.IsNullOrEmpty(_name)) sb.Append('#').Append(_name);
            if (!string.IsNullOrEmpty(_class)) sb.Append('.').Append(_class);
            return sb.Length == 0 ? "*" : sb.ToString();
        }

        private static string? NativeType(Type t) =>
            t == typeof(Label) ? "Label" : t == typeof(Button) ? "Button" : t == typeof(TextField) ? "TextField" : t == typeof(Toggle) ? "Toggle" :
            t == typeof(NumberField) ? "NumberField" : t == typeof(ListView) ? "ListView" : t == typeof(Slider) || t == typeof(IntSlider) ? "Slider" : t == typeof(ScrollView) ? "ScrollView" : t == typeof(Image) ? "Image" :
            t == typeof(ProgressBar) ? "ProgressBar" : t == typeof(Dropdown) ? "Dropdown" :
            t == typeof(InputGlyphImage) ? "InputGlyph" : t == typeof(InputPrompt) ? "InputPrompt" : null;

        public List<T> ToList()
        {
            var list = new List<T>();
            foreach (var e in _root.Select(Selector())) if (e is T t && (_where == null || _where(t))) list.Add(t);
            return list;
        }

        public T? FirstOrNull { get { foreach (var e in _root.Select(Selector())) if (e is T t && (_where == null || _where(t))) return t; return null; } }
        public IEnumerator<T> GetEnumerator() => ToList().GetEnumerator();
        IEnumerator IEnumerable.GetEnumerator() => GetEnumerator();
        public void ForEach([CalledInline] Action<T> action) { foreach (var e in ToList()) action(e); }
    }

    /// <summary>An element's stylesheets: added to the document it is in (JAGE's stylesheets are the document's), or once it joins one.</summary>
    public readonly struct StyleSheetSet
    {
        private static readonly List<(WeakReference<Element> Element, StyleSheet Sheet)> Pending = new();
        private readonly Element _e;
        internal StyleSheetSet(Element e) { _e = e; }
        public void Add(StyleSheet sheet)
        {
            if (_e.Document is { } doc) doc.AddStyle(sheet);
            else Pending.Add((new WeakReference<Element>(_e), sheet));
        }

        // after an element joined a tree: the sheets of elements now in a document go to it
        internal static void ApplyPending()
        {
            for (int i = Pending.Count - 1; i >= 0; --i)
            {
                if (!Pending[i].Element.TryGetTarget(out var e)) { Pending.RemoveAt(i); continue; }
                if (e.Document is not { } doc) continue;
                doc.AddStyle(Pending[i].Sheet);
                Pending.RemoveAt(i);
            }
        }
    }

    /// <summary>The resolved style of an element after the cascade and layout.</summary>
    public readonly struct ComputedStyle
    {
        public readonly Display Display;
        public readonly Visibility Visibility;
        public readonly Position Position;
        public readonly Overflow Overflow;
        public readonly FlexDirection FlexDirection;
        public readonly float Opacity, FontSize, Width, Height;
        public readonly Color Color, BackgroundColor;
        public readonly float BorderTopWidth, BorderRightWidth, BorderBottomWidth, BorderLeftWidth;
        /// <summary>per side; BorderColor is the top side's</summary>
        public readonly Color BorderColor, BorderTopColor, BorderRightColor, BorderBottomColor, BorderLeftColor;
        public readonly Angle Rotate;
        public readonly Vec2 Scale;
        public readonly Background BackgroundImage;
        public readonly float PaddingTop, PaddingRight, PaddingBottom, PaddingLeft;
        /// <summary>the used margins of the last layout: percentages and auto resolved</summary>
        public readonly float MarginTop, MarginRight, MarginBottom, MarginLeft;
        internal ComputedStyle(JageUiStyle s, Rect box, Background background, FlexDirection flexDirection)
        {
            FlexDirection = flexDirection;
            PaddingTop = s.padding_top;
            PaddingRight = s.padding_right;
            PaddingBottom = s.padding_bottom;
            PaddingLeft = s.padding_left;
            MarginTop = s.margin_top;
            MarginRight = s.margin_right;
            MarginBottom = s.margin_bottom;
            MarginLeft = s.margin_left;
            BorderTopWidth = s.border_top;
            BorderRightWidth = s.border_right;
            BorderBottomWidth = s.border_bottom;
            BorderLeftWidth = s.border_left;
            BorderTopColor = BorderColor = new Color(s.border_r, s.border_g, s.border_b, s.border_a);
            BorderRightColor = new Color(s.border_right_r, s.border_right_g, s.border_right_b, s.border_right_a);
            BorderBottomColor = new Color(s.border_bottom_r, s.border_bottom_g, s.border_bottom_b, s.border_bottom_a);
            BorderLeftColor = new Color(s.border_left_r, s.border_left_g, s.border_left_b, s.border_left_a);
            Rotate = Angle.FromDegrees(s.rotate);
            Scale = new Vec2(s.scale_x, s.scale_y);
            BackgroundImage = background;
            Display = (Display)s.display;
            Visibility = (Visibility)s.visibility;
            Position = (Position)s.position;
            Overflow = s.overflow == 0 ? Overflow.Visible : Overflow.Hidden;
            Opacity = s.opacity;
            FontSize = s.font_size;
            Color = new Color(s.color_r, s.color_g, s.color_b, s.color_a);
            BackgroundColor = new Color(s.background_r, s.background_g, s.background_b, s.background_a);
            Width = box.width;
            Height = box.height;
        }
    }

    /// <summary>An element's inline style: each property is an inline declaration (an unset value removes it); reading gives the inline value.</summary>
    public sealed class ElementStyle
    {
        private readonly Element _e;
        internal ElementStyle(Element e) { _e = e; }

        private void Set(ReadOnlySpan<byte> p, Length l) { Span<char> c = stackalloc char[32]; _e.SetStyle(p, c.Slice(0, l.Format(c))); }
        private void Set(ReadOnlySpan<byte> p, StyleColor col) { Span<char> c = stackalloc char[48]; _e.SetStyle(p, c.Slice(0, col.Format(c))); }
        private void Set(ReadOnlySpan<byte> p, float f) { Span<char> c = stackalloc char[24]; f.TryFormat(c, out int n, "R", CultureInfo.InvariantCulture); _e.SetStyle(p, c.Slice(0, n)); }
        private void Set(ReadOnlySpan<byte> p, string keyword) => _e.SetStyle(p, keyword);
        // Every read parses the inline value's UTF-8 bytes in place: a stack buffer, no string (manual 22, "Calls a game makes every frame").
        private const int ValueBytes = 128;
        private bool Value(ReadOnlySpan<byte> p, Span<byte> buffer, out ReadOnlySpan<byte> value)
        {
            int n = _e.InlineStyle(p, buffer);
            if (n < 0) { value = default; return false; }
            // a value longer than the buffer (a long image path) is read whole
            value = n <= buffer.Length ? buffer.Slice(0, n) : Encoding.UTF8.GetBytes(_e.InlineStyle(p) ?? "");
            // a var() has its value only in the document's cascade: ComputedStyle has it, the inline value reads as unset
            return value.IndexOf("var("u8) < 0;
        }
        private bool Is(ReadOnlySpan<byte> p, ReadOnlySpan<byte> keyword) { Span<byte> b = stackalloc byte[ValueBytes]; return Value(p, b, out var v) && v.SequenceEqual(keyword); }
        private Length GetLength(ReadOnlySpan<byte> p) { Span<byte> b = stackalloc byte[ValueBytes]; return Value(p, b, out var v) ? ParseLength(v) : Length.Unset; }
        private static Length ParseLength(ReadOnlySpan<byte> v)
        {
            if (v.SequenceEqual("auto"u8)) return Length.Auto;
            // a keyword such as "none" or a text that is no finite number reads as 0
            bool percent = v.EndsWith("%"u8);
            ReadOnlySpan<byte> n = percent ? v.Slice(0, v.Length - 1) : v.EndsWith("px"u8) ? v.Slice(0, v.Length - 2) : v;
            float f = Number(n, 0);
            return percent ? Length.Percent(f) : new Length(f);
        }
        // a finite number, else the fallback
        private static float Number(ReadOnlySpan<byte> v, float fallback) => float.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out float f) && float.IsFinite(f) ? f : fallback;
        private float GetFloat(ReadOnlySpan<byte> p) { Span<byte> b = stackalloc byte[ValueBytes]; return Value(p, b, out var v) && float.TryParse(Bare(v, "px"u8), NumberStyles.Float, CultureInfo.InvariantCulture, out float f) ? f : 0; }
        private static ReadOnlySpan<byte> Bare(ReadOnlySpan<byte> v, ReadOnlySpan<byte> unit) => v.EndsWith(unit) ? v.Slice(0, v.Length - unit.Length) : v;
        // the units the engine reads for `rotate`; a number without one is degrees, "none" is 0
        private static Angle ParseAngle(ReadOnlySpan<byte> v)
        {
            if (v.EndsWith("grad"u8)) return Angle.FromDegrees(Number(Bare(v, "grad"u8), 0) * 0.9f);
            if (v.EndsWith("rad"u8)) return Angle.FromRadians(Number(Bare(v, "rad"u8), 0));
            if (v.EndsWith("turn"u8)) return Angle.FromTurns(Number(Bare(v, "turn"u8), 0));
            return Angle.FromDegrees(Number(Bare(v, "deg"u8), 0));
        }
        private StyleColor GetColor(ReadOnlySpan<byte> p) { Span<byte> b = stackalloc byte[ValueBytes]; return Value(p, b, out var v) ? ParseColor(v) : StyleColor.Unset; }

        // rgb() and rgba() split at commas or spaces, or #rrggbb and #rrggbbaa, which the engine gives for every other form; no colour is unset
        private static StyleColor ParseColor(ReadOnlySpan<byte> v)
        {
            Span<float> c = stackalloc float[4];
            c[3] = 1;
            if (v.Length is 7 or 9 && v[0] == (byte)'#')
            {
                for (int i = 0; i < v.Length / 2; ++i)
                {
                    if (!byte.TryParse(v.Slice(1 + i * 2, 2), NumberStyles.AllowHexSpecifier, CultureInfo.InvariantCulture, out byte channel)) return StyleColor.Unset;
                    c[i] = channel / 255f;
                }
                return new Color(c[0], c[1], c[2], c[3]);
            }
            int open = v.IndexOf((byte)'('), close = v.LastIndexOf((byte)')');
            if (open < 0 || close < open) return StyleColor.Unset;
            var rest = v.Slice(open + 1, close - open - 1).TrimStart(", \t"u8);
            int parts = 0;
            while (!rest.IsEmpty)
            {
                int end = rest.IndexOfAny(", \t"u8);
                var part = end < 0 ? rest : rest.Slice(0, end);
                if (parts == 4 || !float.TryParse(part, NumberStyles.Float, CultureInfo.InvariantCulture, out float f)) return StyleColor.Unset;
                c[parts] = parts < 3 ? f / 255f : f;
                ++parts;
                rest = rest.Slice(part.Length).TrimStart(", \t"u8);
            }
            return parts < 3 ? StyleColor.Unset : new Color(c[0], c[1], c[2], c[3]);
        }
        // the words of a value split at spaces, in place: the first two and how many there are
        private static int Words(ReadOnlySpan<byte> v, out ReadOnlySpan<byte> first, out ReadOnlySpan<byte> second)
        {
            first = second = default;
            int count = 0;
            while (true)
            {
                while (!v.IsEmpty && v[0] == (byte)' ') v = v.Slice(1);
                if (v.IsEmpty) return count;
                int end = v.IndexOf((byte)' ');
                var word = end < 0 ? v : v.Slice(0, end);
                if (count == 0) first = word; else if (count == 1) second = word;
                ++count;
                v = end < 0 ? default : v.Slice(end);
            }
        }

        public Display Display
        {
            get => Is("display"u8, "none"u8) ? Display.None : Is("display"u8, "grid"u8) ? Display.Grid : Display.Flex;
            set => Set("display"u8, value switch { Display.None => "none", Display.Grid => "grid", _ => "flex" });
        }
        public Position Position { get => Is("position"u8, "absolute"u8) ? Position.Absolute : Position.Relative; set => Set("position"u8, value == Position.Absolute ? "absolute" : "relative"); }
        public Visibility Visibility { get => Is("visibility"u8, "hidden"u8) ? Visibility.Hidden : Visibility.Visible; set => Set("visibility"u8, value == Visibility.Hidden ? "hidden" : "visible"); }
        public Overflow Overflow { get => Is("overflow"u8, "hidden"u8) ? Overflow.Hidden : Overflow.Visible; set => Set("overflow"u8, value == Overflow.Hidden ? "hidden" : "visible"); }
        public Length Left { get => GetLength("left"u8); set => Set("left"u8, value); }
        public Length Top { get => GetLength("top"u8); set => Set("top"u8, value); }
        public Length Right { get => GetLength("right"u8); set => Set("right"u8, value); }
        public Length Bottom { get => GetLength("bottom"u8); set => Set("bottom"u8, value); }
        public Length Width { get => GetLength("width"u8); set => Set("width"u8, value); }
        public Length Height { get => GetLength("height"u8); set => Set("height"u8, value); }
        public Length MinWidth { get => GetLength("min-width"u8); set => Set("min-width"u8, value); }
        public Length MinHeight { get => GetLength("min-height"u8); set => Set("min-height"u8, value); }
        public Length MaxWidth { get => GetLength("max-width"u8); set => Set("max-width"u8, value); }
        public Length MaxHeight { get => GetLength("max-height"u8); set => Set("max-height"u8, value); }
        public Length MarginTop { get => GetLength("margin-top"u8); set => Set("margin-top"u8, value); }
        public Length MarginRight { get => GetLength("margin-right"u8); set => Set("margin-right"u8, value); }
        public Length MarginBottom { get => GetLength("margin-bottom"u8); set => Set("margin-bottom"u8, value); }
        public Length MarginLeft { get => GetLength("margin-left"u8); set => Set("margin-left"u8, value); }
        public Length PaddingTop { get => GetLength("padding-top"u8); set => Set("padding-top"u8, value); }
        public Length PaddingRight { get => GetLength("padding-right"u8); set => Set("padding-right"u8, value); }
        public Length PaddingBottom { get => GetLength("padding-bottom"u8); set => Set("padding-bottom"u8, value); }
        public Length PaddingLeft { get => GetLength("padding-left"u8); set => Set("padding-left"u8, value); }
        public float BorderTopWidth { get => GetFloat("border-top-width"u8); set => Set("border-top-width"u8, value); }
        public float BorderRightWidth { get => GetFloat("border-right-width"u8); set => Set("border-right-width"u8, value); }
        public float BorderBottomWidth { get => GetFloat("border-bottom-width"u8); set => Set("border-bottom-width"u8, value); }
        public float BorderLeftWidth { get => GetFloat("border-left-width"u8); set => Set("border-left-width"u8, value); }
        /// <summary>all four sides</summary>
        public StyleColor BorderColor { get => GetColor("border-color"u8); set => Set("border-color"u8, value); }
        public StyleColor BorderTopColor { get => GetColor("border-top-color"u8); set => Set("border-top-color"u8, value); }
        public StyleColor BorderRightColor { get => GetColor("border-right-color"u8); set => Set("border-right-color"u8, value); }
        public StyleColor BorderBottomColor { get => GetColor("border-bottom-color"u8); set => Set("border-bottom-color"u8, value); }
        public StyleColor BorderLeftColor { get => GetColor("border-left-color"u8); set => Set("border-left-color"u8, value); }
        public Length BorderTopLeftRadius { get => GetLength("border-top-left-radius"u8); set => Set("border-top-left-radius"u8, value); }
        public Length BorderTopRightRadius { get => GetLength("border-top-right-radius"u8); set => Set("border-top-right-radius"u8, value); }
        public Length BorderBottomLeftRadius { get => GetLength("border-bottom-left-radius"u8); set => Set("border-bottom-left-radius"u8, value); }
        public Length BorderBottomRightRadius { get => GetLength("border-bottom-right-radius"u8); set => Set("border-bottom-right-radius"u8, value); }
        public FlexDirection FlexDirection
        {
            get => Is("flex-direction"u8, "row"u8) ? FlexDirection.Row : Is("flex-direction"u8, "row-reverse"u8) ? FlexDirection.RowReverse : Is("flex-direction"u8, "column-reverse"u8) ? FlexDirection.ColumnReverse : FlexDirection.Column;
            set => Set("flex-direction"u8, value switch { FlexDirection.Row => "row", FlexDirection.RowReverse => "row-reverse", FlexDirection.ColumnReverse => "column-reverse", _ => "column" });
        }
        public FlexWrap FlexWrap { get => Is("flex-wrap"u8, "wrap"u8) ? FlexWrap.Wrap : Is("flex-wrap"u8, "wrap-reverse"u8) ? FlexWrap.WrapReverse : FlexWrap.NoWrap; set => Set("flex-wrap"u8, value switch { FlexWrap.Wrap => "wrap", FlexWrap.WrapReverse => "wrap-reverse", _ => "nowrap" }); }
        public float FlexGrow { get => GetFloat("flex-grow"u8); set => Set("flex-grow"u8, value); }
        public float FlexShrink { get => GetFloat("flex-shrink"u8); set => Set("flex-shrink"u8, value); }
        public Length FlexBasis { get => GetLength("flex-basis"u8); set => Set("flex-basis"u8, value); }
        public Align AlignItems { get => GetAlign("align-items"u8); set => Set("align-items"u8, AlignText(value)); }
        public Align AlignSelf { get => GetAlign("align-self"u8); set => Set("align-self"u8, AlignText(value)); }
        public Justify JustifyContent
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("justify-content"u8, b, out var v)) return Justify.FlexStart;
                return v.SequenceEqual("center"u8) ? Justify.Center : v.SequenceEqual("flex-end"u8) ? Justify.FlexEnd : v.SequenceEqual("space-between"u8) ? Justify.SpaceBetween
                    : v.SequenceEqual("space-around"u8) ? Justify.SpaceAround : v.SequenceEqual("space-evenly"u8) ? Justify.SpaceEvenly : Justify.FlexStart;
            }
            set => Set("justify-content"u8, value switch { Justify.Center => "center", Justify.FlexEnd => "flex-end", Justify.SpaceBetween => "space-between", Justify.SpaceAround => "space-around", Justify.SpaceEvenly => "space-evenly", _ => "flex-start" });
        }
        public StyleColor BackgroundColor { get => GetColor("background-color"u8); set => Set("background-color"u8, value); }
        /// <summary>How a nine-slice background's edges and middle repeat: sets both axes when written, reads the horizontal axis.</summary>
        public SliceRepeat BackgroundSliceRepeat
        {
            get => BackgroundSliceRepeatX;
            set => Set("background-slice-repeat"u8, SliceRepeatText(value));
        }
        /// <summary>Horizontal nine-slice repeat mode (first value of background-slice-repeat).</summary>
        public SliceRepeat BackgroundSliceRepeatX
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("background-slice-repeat"u8, b, out var v)) return SliceRepeat.Stretch;
                int n = Words(v, out var first, out _);
                return n > 0 ? ParseSliceRepeat(first) : SliceRepeat.Stretch;
            }
            set => SetSliceRepeat(value, BackgroundSliceRepeatY);
        }
        /// <summary>Vertical nine-slice repeat mode (second value of background-slice-repeat, or the single value when one is given).</summary>
        public SliceRepeat BackgroundSliceRepeatY
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("background-slice-repeat"u8, b, out var v)) return SliceRepeat.Stretch;
                int n = Words(v, out var first, out var second);
                return n > 1 ? ParseSliceRepeat(second) : n > 0 ? ParseSliceRepeat(first) : SliceRepeat.Stretch;
            }
            set => SetSliceRepeat(BackgroundSliceRepeatX, value);
        }
        private void SetSliceRepeat(SliceRepeat x, SliceRepeat y)
        {
            if (x == y) { Set("background-slice-repeat"u8, SliceRepeatText(x)); return; }
            string sx = SliceRepeatText(x), sy = SliceRepeatText(y);
            Span<char> c = stackalloc char[24];
            sx.AsSpan().CopyTo(c);
            c[sx.Length] = ' ';
            sy.AsSpan().CopyTo(c.Slice(sx.Length + 1));
            _e.SetStyle("background-slice-repeat"u8, c.Slice(0, sx.Length + 1 + sy.Length));
        }
        private static SliceRepeat ParseSliceRepeat(ReadOnlySpan<byte> w) =>
            w.SequenceEqual("repeat"u8) ? SliceRepeat.Repeat : w.SequenceEqual("round"u8) ? SliceRepeat.Round : SliceRepeat.Stretch;
        private static string SliceRepeatText(SliceRepeat r) => r switch { SliceRepeat.Repeat => "repeat", SliceRepeat.Round => "round", _ => "stretch" };
        public StyleColor Color { get => GetColor("color"u8); set => Set("color"u8, value); }
        public float FontSize { get => GetFloat("font-size"u8); set => Set("font-size"u8, value); }
        public float Opacity { get { Span<byte> b = stackalloc byte[ValueBytes]; return !Value("opacity"u8, b, out var v) ? 1 : float.TryParse(v, NumberStyles.Float, CultureInfo.InvariantCulture, out float f) ? f : 0; } set => Set("opacity"u8, value); }
        public WhiteSpace WhiteSpace
        {
            get => Is("white-space"u8, "nowrap"u8) ? WhiteSpace.NoWrap : Is("white-space"u8, "pre"u8) ? WhiteSpace.Pre : WhiteSpace.Normal;
            set => Set("white-space"u8, value switch { WhiteSpace.NoWrap => "nowrap", WhiteSpace.Pre => "pre", _ => "normal" });
        }
        /// <summary>clockwise about TransformOrigin; written in degrees, read from deg, rad, grad, turn or a bare number of degrees; unset is 0</summary>
        public Angle Rotate { get { Span<byte> b = stackalloc byte[ValueBytes]; return Value("rotate"u8, b, out var v) ? ParseAngle(v) : default; } set { Span<char> c = stackalloc char[24]; value.Degrees.TryFormat(c, out int n, "R", CultureInfo.InvariantCulture); "deg".AsSpan().CopyTo(c.Slice(n)); _e.SetStyle("rotate"u8, c.Slice(0, n + 3)); } }
        /// <summary>x and y factors about TransformOrigin, before Rotate; a percentage reads as its factor; unset is (1, 1)</summary>
        public Vec2 Scale
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("scale"u8, b, out var v) || v.SequenceEqual("none"u8)) return new Vec2(1, 1);
                int n = Words(v, out var first, out var second);
                static float P(ReadOnlySpan<byte> w, bool present) => present && float.TryParse(Bare(w, "%"u8), NumberStyles.Float, CultureInfo.InvariantCulture, out float f) ? (w.EndsWith("%"u8) ? f / 100 : f) : 1;
                float x = P(first, n > 0);
                return new Vec2(x, n > 1 ? P(second, true) : x);
            }
            set
            {
                Span<char> c = stackalloc char[48];
                value.x.TryFormat(c, out int n, "R", CultureInfo.InvariantCulture);
                c[n++] = ' ';
                value.y.TryFormat(c.Slice(n), out int m, "R", CultureInfo.InvariantCulture);
                _e.SetStyle("scale"u8, c.Slice(0, n + m));
            }
        }
        /// <summary>seconds; a value in ms reads as seconds; unset is 0.5</summary>
        public float TooltipDelay { get { Span<byte> b = stackalloc byte[ValueBytes]; if (!Value("tooltip-delay"u8, b, out var v)) return 0.5f; return v.EndsWith("ms"u8) ? Number(Bare(v, "ms"u8), 0) / 1000 : Number(Bare(v, "s"u8), 0); } set => Set("tooltip-delay"u8, value); }
        /// <summary>pixels or percentages of the element's own box; unset is its centre (50%, 50%)</summary>
        public Offset TransformOrigin
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("transform-origin"u8, b, out var value)) return new Offset(Length.Percent(50), Length.Percent(50));
                int n = Words(value, out var first, out var second);
                static Length Parse(ReadOnlySpan<byte> text)
                {
                    bool percent = text.EndsWith("%"u8);
                    var digits = percent ? text.Slice(0, text.Length - 1) : text.EndsWith("px"u8) ? text.Slice(0, text.Length - 2) : text;
                    return float.TryParse(digits, NumberStyles.Float, CultureInfo.InvariantCulture, out float number) && float.IsFinite(number)
                        ? new Length(number, percent ? LengthUnit.Percent : LengthUnit.Pixel) : Length.Percent(50);
                }
                return new Offset(n > 0 ? Parse(first) : Length.Percent(50), n > 1 ? Parse(second) : Length.Percent(50));
            }
            set { Span<char> c = stackalloc char[64]; int n = value.X.Format(c); c[n++] = ' '; n += value.Y.Format(c.Slice(n)); _e.SetStyle("transform-origin"u8, c.Slice(0, n)); }
        }
        /// <summary>pixels or percentages of the element's own size; unset is (0, 0)</summary>
        public Offset Translate
        {
            get
            {
                // the setter writes "x y": each word is a length
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("translate"u8, b, out var v)) return default;
                int n = Words(v, out var first, out var second);
                return new Offset(n > 0 ? ParseLength(first) : new Length(0), n > 1 ? ParseLength(second) : new Length(0));
            }
            set { Span<char> c = stackalloc char[64]; int n = value.X.Format(c); c[n++] = ' '; n += value.Y.Format(c.Slice(n)); _e.SetStyle("translate"u8, c.Slice(0, n)); }
        }
        public FontStyle FontStyle
        {
            get
            {
                bool italic = Is("font-style"u8, "italic"u8), bold = Is("font-weight"u8, "bold"u8);
                return italic && bold ? FontStyle.BoldAndItalic : italic ? FontStyle.Italic : bold ? FontStyle.Bold : FontStyle.Normal;
            }
            set
            {
                Set("font-style"u8, value is FontStyle.Italic or FontStyle.BoldAndItalic ? "italic" : "normal");
                Set("font-weight"u8, value is FontStyle.Bold or FontStyle.BoldAndItalic ? "bold" : "normal");
            }
        }
        public TextPlacement TextPlacement
        {
            get
            {
                int row = Is("vertical-align"u8, "middle"u8) ? 1 : Is("vertical-align"u8, "bottom"u8) ? 2 : 0;
                int col = Is("text-align"u8, "center"u8) ? 1 : Is("text-align"u8, "right"u8) ? 2 : 0;
                return (TextPlacement)(row * 3 + col);
            }
            set
            {
                int v = (int)value;
                Set("vertical-align"u8, (v / 3) switch { 1 => "middle", 2 => "bottom", _ => "top" });
                Set("text-align"u8, (v % 3) switch { 1 => "center", 2 => "right", _ => "left" });
            }
        }
        /// <summary>a texture behind the element (null removes it), drawn as background-scale says</summary>
        public Texture? BackgroundImage
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("background-image"u8, b, out var v) || !v.StartsWith("jage-texture:"u8)) return null;
                return Texture.Of(ulong.Parse(v.Slice(13), NumberStyles.HexNumber, CultureInfo.InvariantCulture));
            }
            set
            {
                if (value == null) { _e.SetStyle("background-image"u8, ""); return; }
                Span<char> c = stackalloc char[32];
                "jage-texture:".AsSpan().CopyTo(c);
                value.Id.TryFormat(c.Slice(13), out int n, "x16", CultureInfo.InvariantCulture);
                _e.SetStyle("background-image"u8, c.Slice(0, 13 + n));
            }
        }

        /// <summary>Inline theme sound clip or group played on focus (use "none" to silence).</summary>
        public string SoundFocus { get => GetText("sound-focus"u8); set => _e.SetStyle("sound-focus"u8, value ?? ""); }
        /// <summary>Inline theme sound clip or group played on press (use "none" to silence).</summary>
        public string SoundPress { get => GetText("sound-press"u8); set => _e.SetStyle("sound-press"u8, value ?? ""); }
        /// <summary>Inline theme sound clip or group played on confirm (use "none" to silence).</summary>
        public string SoundConfirm { get => GetText("sound-confirm"u8); set => _e.SetStyle("sound-confirm"u8, value ?? ""); }
        /// <summary>Inline theme sound clip or group played on cancel (use "none" to silence).</summary>
        public string SoundCancel { get => GetText("sound-cancel"u8); set => _e.SetStyle("sound-cancel"u8, value ?? ""); }
        /// <summary>Inline audio bus id for this element's UI sounds.</summary>
        public string SoundBus { get => GetText("sound-bus"u8); set => _e.SetStyle("sound-bus"u8, value ?? ""); }

        /// <summary>Sets an inline custom stylesheet property (--name), or removes it when value is null or empty.</summary>
        public void SetCustomProperty(string name, string? value)
        {
            if (string.IsNullOrEmpty(name) || !name.StartsWith("--", StringComparison.Ordinal) || name.Length <= 2)
                throw new ArgumentException("Custom style property names must start with '--'.", nameof(name));
            _e.SetStyleText(name, value ?? "");
        }

        /// <summary>Removes an inline custom stylesheet property (--name), restoring any inherited or rule value.</summary>
        public void RemoveCustomProperty(string name)
        {
            if (string.IsNullOrEmpty(name) || !name.StartsWith("--", StringComparison.Ordinal) || name.Length <= 2)
                throw new ArgumentException("Custom style property names must start with '--'.", nameof(name));
            _e.SetStyleText(name, "");
        }

        private string GetText(ReadOnlySpan<byte> p)
        {
            Span<byte> b = stackalloc byte[ValueBytes];
            return Value(p, b, out var v) ? Encoding.UTF8.GetString(v) : "";
        }

        /// <summary>row and column spacing between flex or grid items</summary>
        public Length Gap { get => GetLength("gap"u8); set => Set("gap"u8, value); }
        public Length RowGap { get => GetLength("row-gap"u8); set => Set("row-gap"u8, value); }
        public Length ColumnGap { get => GetLength("column-gap"u8); set => Set("column-gap"u8, value); }
        /// <summary>preferred width / height ratio (0: auto)</summary>
        public float AspectRatio
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("aspect-ratio"u8, b, out var v) || v.SequenceEqual("auto"u8)) return 0;
                int slash = v.IndexOf((byte)'/');
                if (slash < 0) return Number(v, 0);
                float w = Number(v.Slice(0, slash).Trim((byte)' '), 0);
                float h = Number(v.Slice(slash + 1).Trim((byte)' '), 0);
                return w > 0 && h > 0 ? w / h : 0;
            }
            set { if (value > 0 && float.IsFinite(value)) Set("aspect-ratio"u8, value); else Set("aspect-ratio"u8, "auto"); }
        }
        /// <summary>stacking order within the enclosing stacking context (null: auto)</summary>
        public int? ZIndex
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("z-index"u8, b, out var v) || v.SequenceEqual("auto"u8)) return null;
                return int.TryParse(v, NumberStyles.Integer, CultureInfo.InvariantCulture, out int z) ? z : null;
            }
            set
            {
                if (!value.HasValue) { Set("z-index"u8, "auto"); return; }
                Span<char> c = stackalloc char[16];
                value.Value.TryFormat(c, out int n, default, CultureInfo.InvariantCulture);
                _e.SetStyle("z-index"u8, c.Slice(0, n));
            }
        }
        /// <summary>CSS box-shadow declaration text (none clears)</summary>
        public string BoxShadow { get => GetText("box-shadow"u8); set => Set("box-shadow"u8, value ?? ""); }
        /// <summary>CSS linear-gradient(...) or radial-gradient(...) background-image declaration</summary>
        public string BackgroundGradient { get => GetText("background-image"u8); set => Set("background-image"u8, value ?? ""); }
        public string GridTemplateColumns { get => GetText("grid-template-columns"u8); set => Set("grid-template-columns"u8, value ?? ""); }
        public string GridTemplateRows { get => GetText("grid-template-rows"u8); set => Set("grid-template-rows"u8, value ?? ""); }
        public string GridAutoColumns { get => GetText("grid-auto-columns"u8); set => Set("grid-auto-columns"u8, value ?? ""); }
        public string GridAutoRows { get => GetText("grid-auto-rows"u8); set => Set("grid-auto-rows"u8, value ?? ""); }
        public string GridColumn { get => GetText("grid-column"u8); set => Set("grid-column"u8, value ?? ""); }
        public string GridRow { get => GetText("grid-row"u8); set => Set("grid-row"u8, value ?? ""); }
        public GridAutoFlow GridAutoFlow
        {
            get
            {
                Span<byte> b = stackalloc byte[ValueBytes];
                if (!Value("grid-auto-flow"u8, b, out var v)) return GridAutoFlow.Row;
                if (v.SequenceEqual("column"u8)) return GridAutoFlow.Column;
                if (v.SequenceEqual("row dense"u8) || v.SequenceEqual("dense"u8)) return GridAutoFlow.RowDense;
                if (v.SequenceEqual("column dense"u8)) return GridAutoFlow.ColumnDense;
                return GridAutoFlow.Row;
            }
            set => Set("grid-auto-flow"u8, value switch { GridAutoFlow.Column => "column", GridAutoFlow.RowDense => "row dense", GridAutoFlow.ColumnDense => "column dense", _ => "row" });
        }
        public Align JustifyItems { get => GetAlign("justify-items"u8); set => Set("justify-items"u8, AlignText(value)); }
        public Align JustifySelf { get => GetAlign("justify-self"u8); set => Set("justify-self"u8, AlignText(value)); }

        private Align GetAlign(ReadOnlySpan<byte> p)
        {
            Span<byte> b = stackalloc byte[ValueBytes];
            if (!Value(p, b, out var v)) return Align.Auto;
            return v.SequenceEqual("flex-start"u8) || v.SequenceEqual("start"u8) ? Align.FlexStart
                : v.SequenceEqual("center"u8) ? Align.Center
                : v.SequenceEqual("flex-end"u8) || v.SequenceEqual("end"u8) ? Align.FlexEnd
                : v.SequenceEqual("stretch"u8) ? Align.Stretch : Align.Auto;
        }
        private static string AlignText(Align a) => a switch { Align.FlexStart => "flex-start", Align.Center => "center", Align.FlexEnd => "flex-end", Align.Stretch => "stretch", _ => "auto" };
    }

    /// <summary>An element that shows text (Label, Button).</summary>
    public class TextElement : Element
    {
        public TextElement() : this("Label") { }
        protected TextElement(string type) : base(type) { }
        internal TextElement(ulong handle) : base(handle) { }
        /// <summary>read from the element each time: a binding or a language switch changes it natively</summary>
        public virtual string Text { get => ReadText(); set => WriteText(value); }

        /// <summary>UI Toolkit's MeasureTextSize: a text in this element's computed font, size and spacing, wrapped at maxWidth (0: unwrapped). 0 wide while a fallback face it needs is read; the element is laid out again when it arrives (OnGeometryChanged): measure then.</summary>
        public unsafe Vec2 MeasureText(string text, float maxWidth = 0)
        {
            using var t = new Utf8(text ?? "", stackalloc byte[256]);
            Vec2 size = default;
            Engine.Api->ui_element_measure_text(Handle, t.Ptr, t.Length, maxWidth, &size.x);
            return size;
        }
    }

    /// <summary>Text display element. Defaults to Picking.Ignore so clicks pass through to a parent row or button unless a bubble pointer handler is registered or Picking is set explicitly.</summary>
    public class Label : TextElement
    {
        public Label() : base("Label") { }
        public Label(string text) : base("Label") { Text = text; }
        internal Label(ulong handle) : base(handle) { }
    }

    public class Button : TextElement
    {
        private Action? _clicked;
        private ClickRepeat? _repeat;
        public Button() : base("Button") { }
        public Button([CalledPerEvent] Action clicked) : base("Button") { Clicked += clicked; }
        internal Button(ulong handle) : base(handle) { }

        [CalledPerEvent] public event Action Clicked
        {
            add { _clicked += value; ListenClick(true); }
            remove { _clicked -= value; ListenClick(_clicked != null); }
        }

        /// <summary>a repeating click while the button is held, instead of one per press</summary>
        public ClickRepeat? Repeat
        {
            get => _repeat;
            set
            {
                _repeat = value;
                ListenKind(Abi.JAGE_UI_POINTER_DOWN, value != null);
                ListenKind(Abi.JAGE_UI_POINTER_UP, value != null);
                ListenKind(Abi.JAGE_UI_POINTER_CANCEL, value != null);
                ListenClick(_clicked != null);
                if (value == null) Ui.Repeating.Remove(this);
            }
        }

        internal override bool ClickListened => _clicked != null;
        internal override void RaiseClick(ClickEvent e)
        {
            base.RaiseClick(e);
            if (_repeat == null) _clicked?.Invoke();
        }

        internal override void OnPointerPressed(PointerEvent e)
        {
            if (_repeat == null || e.Button != 0) return;
            _repeat.Action();
            _repeat.Held = 0;
            _repeat.Next = _repeat.Delay / 1000f;
            Ui.Repeating[this] = Unit.Creating;
        }

        internal override void OnPointerReleased(PointerEvent e)
        {
            if (_repeat == null) return;
            _repeat.Held = -1;
            Ui.Repeating.Remove(this);
        }

        internal void Tick(float dt)
        {
            if (_repeat == null || _repeat.Held < 0) return;
            _repeat.Held += dt;
            while (_repeat.Held >= _repeat.Next)
            {
                _repeat.Action();
                _repeat.Next += Math.Max(0.001f, _repeat.Interval / 1000f);
            }
        }
    }

    public class TextField : Element
    {
        private readonly Element _input;
        private readonly Label? _label;
        private Action<ValueChange<string>>? _changed;
        private string _last = "";

        public TextField() : base("TextField") { _input = this; }
        /// <summary>with a label: a row of the caption and the input; text and bind reach the input, label, loc and bind-loc the caption</summary>
        public TextField(string label) : base("VisualElement")
        {
            Style.FlexDirection = FlexDirection.Row;
            AddClass("jage-field");
            AddClass("jage-text-field");  // a style hook only
            unsafe { Engine.Api->ui_element_mark_field_wrapper(Handle); }  // the engine protects this wrapper's own text while its input is a password field
            _label = new Label(label);
            _label.AddClass("jage-field__label");
            Add(_label);
            _input = new InputField(this);
            Add(_input);
        }
        internal TextField(ulong handle) : base(handle) { _input = this; }

        public Label? LabelElement => _label;
        public string Value
        {
            get => _input == this ? ReadText() : _input.ReadText();
            set
            {
                string before = Value;
                SetValueWithoutNotify(value);
                if (before != value) Changed(before, value);
            }
        }
        public string Text { get => Value; set => Value = value; }
        /// <summary>The native value may have changed under the managed copy (typing without a listener): the write always reaches it</summary>
        public void SetValueWithoutNotify(string value) { _input.CachedText = null; _input.WriteText(value); _last = value ?? ""; }
        /// <summary>A labelled field focuses and blurs its input, not its wrapper</summary>
        public override void Focus() { if (_input == this) base.Focus(); else _input.Focus(); }
        public override void Blur() { if (_input == this) base.Blur(); else _input.Blur(); }
        // the part of a labelled field an attribute reaches; text and bindings never land on the wrapper
        private Element? PartOf(string key) => _label == null ? null : key is "text" or "bind" ? _input : key is "label" or "loc" or "bind-loc" ? _label : null;
        public override void SetAttribute(string key, string value)
        {
            Element? part = PartOf(key);
            if (part == null) { base.SetAttribute(key, value); return; }
            part.SetAttribute(key, value);
            part.CachedText = null;
        }
        public override string? GetAttribute(string key)
        {
            Element? part = PartOf(key);
            if (part == null) return base.GetAttribute(key);
            return key == "label" ? part.ReadText() : part.GetAttribute(key);
        }
        /// <summary>A labelled field's focus is its input's: IsFocused, OnFocus and OnBlur follow the input</summary>
        public override bool IsFocused => _input == this ? base.IsFocused : _input.IsFocused;
        public override void OnFocus([CalledPerEvent] Action<FocusEvent> h) { base.OnFocus(h); if (_input != this) _input.ListenKind(Abi.JAGE_UI_FOCUS, true); }
        public override void OnBlur([CalledPerEvent] Action<FocusEvent> h) { base.OnBlur(h); if (_input != this) _input.ListenKind(Abi.JAGE_UI_BLUR, true); }
        public int MaxLength
        {
            get => int.TryParse(_input.GetAttribute("max-length"), out int n) ? n : -1;
            set => _input.SetAttribute("max-length", value.ToString(CultureInfo.InvariantCulture));
        }
        public bool Multiline { get => _input.GetAttribute("multiline") == "true"; set => _input.SetAttribute("multiline", value ? "true" : "false"); }
        public ScrollbarVisibility VerticalScrollbar
        {
            get => _input.GetAttribute("vertical-scrollbar") switch { "always" => ScrollbarVisibility.AlwaysVisible, "auto" => ScrollbarVisibility.Auto, _ => ScrollbarVisibility.Hidden };
            set => _input.SetAttribute("vertical-scrollbar", value switch { ScrollbarVisibility.AlwaysVisible => "always", ScrollbarVisibility.Auto => "auto", _ => "hidden" });
        }
        public bool SelectAllOnFocus { get => _input.GetAttribute("select-all-on-focus") == "true"; set => _input.SetAttribute("select-all-on-focus", value ? "true" : "false"); }
        public bool SelectAllOnMouseUp { get => _input.GetAttribute("select-all-on-mouse-up") == "true"; set => _input.SetAttribute("select-all-on-mouse-up", value ? "true" : "false"); }
        public unsafe int CaretIndex { get => (int)Engine.Api->ui_element_caret(_input.Handle, 0, 0); set => Engine.Api->ui_element_caret(_input.Handle, (uint)Math.Max(0, value), 1); }
        public unsafe int SelectionIndex
        {
            get { uint c = 0, a = 0; Engine.Api->ui_element_selection(_input.Handle, &c, &a, 0); return (int)a; }
            set { uint c = (uint)Math.Max(0, CaretIndex), a = (uint)Math.Max(0, value); Engine.Api->ui_element_selection(_input.Handle, &c, &a, 1); }
        }
        public unsafe void SelectRange(int cursorIndex, int selectionIndex)
        {
            uint c = (uint)Math.Max(0, cursorIndex), a = (uint)Math.Max(0, selectionIndex);
            Engine.Api->ui_element_selection(_input.Handle, &c, &a, 1);
        }
        public unsafe Vec2 ScrollOffset { get { JageUiLayout b; Engine.Api->ui_element_layout(_input.Handle, &b); return new Vec2(b.scroll_x, b.scroll_y); } set => Engine.Api->ui_element_set_scroll(_input.Handle, value.x, value.y); }
        /// <summary>A password field shows one MaskChar per grapheme cluster on screen, in dumps and measures; Value and Text are the only readers of its text A password field is one line and takes part in no binding (bind, bind-loc, loc) in either direction; GetAttribute("text") reads empty, also on a labelled field's wrapper; read Value A handler that throws is reported with its exception only: the exception's message is the application's text and is not protected</summary>
        public bool IsPassword { get => _input.GetAttribute("password") == "true"; set => _input.SetAttribute("password", value ? "true" : "false"); }
        /// <summary>A show-password toggle: the text is drawn on screen until the field loses focus, then this reads false; dumps and markup stay masked</summary>
        public bool IsPasswordRevealed { get => _input.GetAttribute("reveal") == "true"; set => _input.SetAttribute("reveal", value ? "true" : "false"); }
        /// <summary>The glyph a password field shows per cluster: the inline password-mask style property, U+2022 when none is set</summary>
        public char MaskChar
        {
            get { string v = (_input.InlineStyle("password-mask"u8) ?? "").Trim().Trim('"', '\''); return v.Length == 1 ? v[0] : '\u2022'; }
            set
            {
                if (char.IsSurrogate(value)) { Log.Warning("ui", $"MaskChar U+{(int)value:X4} of TextField '{Name}' is refused: a lone surrogate"); return; }
                _input.SetStyle("password-mask"u8, value == '"' ? "'\"'" : "\"" + value + "\"");
            }
        }

        public void OnValueChanged([CalledPerEvent] Action<ValueChange<string>> h)
        {
            _changed += h;
            _input.ListenKind(Abi.JAGE_UI_TEXT, true);
        }

        internal override void RaiseText(string text)
        {
            CachedText = text;
            Changed(_last, text);
        }

        // the input of a labelled field: its typing reaches the field
        private sealed class InputField : Element
        {
            private readonly TextField _owner;
            public InputField(TextField owner) : base("TextField") { _owner = owner; }
            internal override void RaiseText(string text) { CachedText = text; _owner.RaiseText(text); }
            internal override void RaiseFocus(bool focus, FocusEvent e) => _owner.RaiseFocus(focus, e);
            internal override Element Surface => _owner;
        }

        private void Changed(string before, string after)
        {
            _last = after;
            Ui.Change(_changed, this, before, after);
        }
    }

    public sealed unsafe class NumberField : Element
    {
        private Action<ValueChange<double>>? _changed;
        private Action<double>? _confirmed;
        private double _last;
        public NumberField() : base("NumberField") { }
        internal NumberField(ulong handle) : base(handle) { }
        public double LowValue { get => ReadNumber("low", 0); set => SetAttribute("low", value.ToString("R", CultureInfo.InvariantCulture)); }
        public double HighValue { get => ReadNumber("high", 100); set => SetAttribute("high", value.ToString("R", CultureInfo.InvariantCulture)); }
        public int DecimalPlaces { get => (int)ReadNumber("decimal-places", 0); set => SetAttribute("decimal-places", value.ToString(CultureInfo.InvariantCulture)); }
        public string Unit { get => GetAttribute("unit") ?? ""; set => SetAttribute("unit", value); }
        public string Text => ReadText();
        public double Value { get => Engine.Api->ui_element_value(Handle); set { _last = Value; Engine.Api->ui_element_set_value(Handle, value, 1); } }
        public void SetValueWithoutNotify(double value) { Engine.Api->ui_element_set_value(Handle, value, 0); _last = Value; }
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<double>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); _last = Value; }
        public void OnConfirmed([CalledPerEvent] Action<double> h) { _confirmed += h; ListenKind(Abi.JAGE_UI_CONFIRM, true); }
        public void OffConfirmed([CalledPerEvent] Action<double> h) { _confirmed -= h; ListenKind(Abi.JAGE_UI_CONFIRM, _confirmed != null); }
        internal override void RaiseConfirm(double value) => _confirmed?.Invoke(value);
        internal override void RaiseChange(double value, string? text)
        {
            double before = _last;
            _last = value;
            Ui.Change(_changed, this, before, value);
        }
        private double ReadNumber(string name, double fallback) => double.TryParse(GetAttribute(name), NumberStyles.Float, CultureInfo.InvariantCulture, out double value) ? value : fallback;
    }

    public class Toggle : TextElement
    {
        private Action<ValueChange<bool>>? _changed;
        public Toggle() : base("Toggle") { }
        public Toggle(string label) : base("Toggle") { Text = label; }
        internal Toggle(ulong handle) : base(handle) { }
        public unsafe bool Value
        {
            get => Engine.Api->ui_element_state(Handle, Abi.JAGE_UI_STATE_CHECKED) != 0;
            set { bool before = Value; SetValueWithoutNotify(value); if (before != value) Raise(before, value); }
        }
        public unsafe void SetValueWithoutNotify(bool on) => Engine.Api->ui_element_set_state(Handle, Abi.JAGE_UI_STATE_CHECKED, on ? 1 : 0);
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<bool>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); }
        internal override void RaiseChange(double value, string? text) { bool now = Value; Raise(!now, now); }
        private void Raise(bool before, bool after) => Ui.Change(_changed, this, before, after);
    }

    public unsafe class Slider : Element
    {
        private Action<ValueChange<float>>? _changed;
        private float _last;
        public Slider() : base("Slider") { }
        public Slider(float low, float high) : base("Slider") { LowValue = low; HighValue = high; }
        internal Slider(ulong handle) : base(handle) { }
        public float LowValue { get => float.TryParse(GetAttribute("low"), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : 0; set => SetAttribute("low", value.ToString("R", CultureInfo.InvariantCulture)); }
        public float HighValue { get => float.TryParse(GetAttribute("high"), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : 1; set => SetAttribute("high", value.ToString("R", CultureInfo.InvariantCulture)); }
        public float Value { get => (float)Engine.Api->ui_element_value(Handle); set { _last = Value; Engine.Api->ui_element_set_value(Handle, value, 1); } }
        public void SetValueWithoutNotify(float v) { Engine.Api->ui_element_set_value(Handle, v, 0); _last = Value; }
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<float>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); _last = Value; }
        internal override void RaiseChange(double value, string? text)
        {
            float before = _last;
            _last = (float)value;
            Ui.Change(_changed, this, before, (float)value);
            OnIntChange(before, (float)value);
        }
        internal virtual void OnIntChange(float before, float after) { }
    }

    /// <summary>A slider of whole numbers.</summary>
    public sealed class IntSlider : Slider
    {
        private Action<ValueChange<int>>? _changed;
        public IntSlider() { }
        public IntSlider(int low, int high) : base(low, high) { }
        public new int LowValue { get => (int)base.LowValue; set => base.LowValue = value; }
        public new int HighValue { get => (int)base.HighValue; set => base.HighValue = value; }
        public new int Value { get => (int)MathF.Round(base.Value); set => base.Value = value; }
        public void SetValueWithoutNotify(int v) => base.SetValueWithoutNotify(v);
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<int>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); }
        internal override void OnIntChange(float before, float after)
        {
            int a = (int)MathF.Round(before), b = (int)MathF.Round(after);
            if (a != b) Ui.Change(_changed, this, a, b);
        }
    }

    public class ScrollView : Element
    {
        public ScrollView() : base("ScrollView") { }
        public ScrollView(ScrollMode mode) : base("ScrollView") { Mode = mode; }
        internal ScrollView(ulong handle) : base(handle) { }

        /// <summary>children go to the content element, which the view scrolls</summary>
        public override Element ContentContainer => Content;
        public unsafe Element Content => Ui.Wrap(Engine.Api->ui_element_child(Handle, 0))!;
        public Element Viewport => this;
        public ScrollMode Mode { get => GetAttribute("mode") switch { "horizontal" => ScrollMode.Horizontal, "both" => ScrollMode.Both, _ => ScrollMode.Vertical }; set => SetAttribute("mode", value switch { ScrollMode.Horizontal => "horizontal", ScrollMode.Both => "both", _ => "vertical" }); }
        public unsafe Vec2 ScrollOffset { get { JageUiLayout b; Engine.Api->ui_element_layout(Handle, &b); return new Vec2(b.scroll_x, b.scroll_y); } set => Engine.Api->ui_element_set_scroll(Handle, value.x, value.y); }
        public unsafe void ScrollTo(Element e) => Engine.Api->ui_element_scroll_to(Handle, e.Handle);
        public ScrollbarVisibility HorizontalScrollbar { get => Bar("horizontal-scrollbar"); set => SetAttribute("horizontal-scrollbar", BarText(value)); }
        public ScrollbarVisibility VerticalScrollbar { get => Bar("vertical-scrollbar"); set => SetAttribute("vertical-scrollbar", BarText(value)); }
        /// <summary>a touch drag past the content's ends: stops there, gives elastically and springs back in Elasticity seconds, or goes on</summary>
        public TouchScrollBehavior TouchScrollBehavior
        {
            get => GetAttribute("touch-scroll-type") switch { "elastic" => TouchScrollBehavior.Elastic, "unrestricted" => TouchScrollBehavior.Unrestricted, _ => TouchScrollBehavior.Clamped };
            set => SetAttribute("touch-scroll-type", value switch { TouchScrollBehavior.Elastic => "elastic", TouchScrollBehavior.Unrestricted => "unrestricted", _ => "clamped" });
        }
        public float Elasticity { get => Number("elasticity", 0.1f); set => SetAttribute("elasticity", MathF.Max(0, value).ToString("R", CultureInfo.InvariantCulture)); }
        /// <summary>how fast a touch scroll let go slows down (0: no inertia)</summary>
        public float ScrollDecelerationRate { get => Number("scroll-deceleration-rate", 0.135f); set => SetAttribute("scroll-deceleration-rate", MathF.Max(0, value).ToString("R", CultureInfo.InvariantCulture)); }
        private float Number(string key, float fallback) => float.TryParse(GetAttribute(key), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : fallback;
        /// <summary>the pixels one wheel notch scrolls</summary>
        public float WheelStep { get => float.TryParse(GetAttribute("wheel-step"), NumberStyles.Float, CultureInfo.InvariantCulture, out float v) ? v : 40; set => SetAttribute("wheel-step", value.ToString("R", CultureInfo.InvariantCulture)); }
        private ScrollbarVisibility Bar(string key) => GetAttribute(key) switch { "always" => ScrollbarVisibility.AlwaysVisible, "hidden" => ScrollbarVisibility.Hidden, _ => ScrollbarVisibility.Auto };
        private static string BarText(ScrollbarVisibility v) => v switch { ScrollbarVisibility.AlwaysVisible => "always", ScrollbarVisibility.Hidden => "hidden", _ => "auto" };
    }

    public sealed unsafe class ListView : Element
    {
        private Action<Element, int>? _bind;
        private Action<ValueChange<int>>? _changed;
        private int _last;
        public ListView() : base("ListView") { Engine.Api->ui_element_list_configure(Handle, 0, 20); }
        internal ListView(ulong handle) : base(handle) { }
        public int ItemCount
        {
            get { uint* info = stackalloc uint[2]; Engine.Api->ui_element_list_info(Handle, info, null); return (int)info[0]; }
            set => Engine.Api->ui_element_list_configure(Handle, (uint)Math.Max(0, value), FixedRowHeight);
        }
        public float FixedRowHeight
        {
            get { float height = 0; Engine.Api->ui_element_list_info(Handle, null, &height); return height; }
            set => Engine.Api->ui_element_list_configure(Handle, (uint)ItemCount, value);
        }
        public int SelectedIndex
        {
            get { uint* info = stackalloc uint[2]; Engine.Api->ui_element_list_info(Handle, info, null); return (int)info[1]; }
            set { _last = SelectedIndex; Engine.Api->ui_element_list_select(Handle, (uint)value, 1); }
        }
        /// <summary>how far the rows are scrolled past the top of the viewport that shows them: on a list that follows its ScrollView, y reads and moves the view</summary>
        public Vec2 ScrollOffset { get { JageUiLayout b; Engine.Api->ui_element_layout(Handle, &b); return new Vec2(b.scroll_x, b.scroll_y); } set => Engine.Api->ui_element_set_scroll(Handle, value.x, value.y); }
        /// <summary>the ScrollView that scrolls this list while its box holds its whole extent; null while it scrolls itself</summary>
        public ScrollView? ScrollView => Ui.Wrap(Engine.Api->ui_element_list_view(Handle)) as ScrollView;
        public bool FollowsScrollView => Engine.Api->ui_element_list_view(Handle) != 0;
        public void ScrollToIndex(int index) => Engine.Api->ui_element_list_scroll(Handle, (uint)index);
        public void RefreshItems() => Engine.Api->ui_element_list_refresh(Handle);
        public void OnBindRow([CalledPerEvent] Action<Element, int> h) { _bind += h; ListenKind(Abi.JAGE_UI_BIND_ROW, true); RefreshItems(); }
        public void OffBindRow([CalledPerEvent] Action<Element, int> h) { _bind -= h; ListenKind(Abi.JAGE_UI_BIND_ROW, _bind != null); }
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<int>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); _last = SelectedIndex; }
        public void OffValueChanged([CalledPerEvent] Action<ValueChange<int>> h) { _changed -= h; ListenKind(Abi.JAGE_UI_CHANGE, _changed != null); }
        internal void RaiseBind(uint index) { if (Ui.Wrap(Engine.Api->ui_element_list_row(Handle, index)) is { } row) _bind?.Invoke(row, (int)index); }
        internal override void RaiseChange(double value, string? text)
        {
            int before = _last;
            _last = (int)value;
            Ui.Change(_changed, this, before, _last);
        }
    }

    public class Image : Element
    {
        private Texture? _texture;
        public Image() : base("Image") { }
        internal Image(ulong handle) : base(handle) { }
        public unsafe Texture? Texture { get => _texture; set { _texture = value; _sprite = null; Engine.Api->ui_element_set_image(Handle, value?.Id ?? 0); } }
        private Sprite? _sprite;
        /// <summary>the sprite's rect of its texture, nine-sliced by its border unless the style sets -unity-slice-* (manual 13, "Sprite images")</summary>
        public Sprite? Sprite
        {
            get => _sprite;
            set
            {
                _sprite = value;
                _texture = null;
                SetAttribute("src", value == null ? "" : "sprite:" + value.Id.ToString("x16", System.Globalization.CultureInfo.InvariantCulture));
            }
        }
        public ImageScale ScaleMode
        {
            get => InlineStyle("background-scale"u8) switch { "scale-to-fit" => ImageScale.Fit, "scale-and-crop" => ImageScale.Crop, _ => ImageScale.Stretch };
            set => SetStyle("background-scale"u8, value switch { ImageScale.Fit => "scale-to-fit", ImageScale.Crop => "scale-and-crop", _ => "stretch-to-fill" });
        }
    }

    public unsafe class ProgressBar : Element
    {
        public ProgressBar() : base("ProgressBar") { }
        internal ProgressBar(ulong handle) : base(handle) { }
        public float Value { get => (float)Engine.Api->ui_element_value(Handle); set => Engine.Api->ui_element_set_value(Handle, value, 0); }
    }

    public unsafe class Dropdown : Element
    {
        private Action<ValueChange<int>>? _changed;
        private int _last;
        public Dropdown() : base("Dropdown") { }
        internal Dropdown(ulong handle) : base(handle) { }
        /// <summary>The texts of the list, any character in them; markup writes them between commas, with \, for a comma and \\ for a backslash inside a text. A list with an empty text is refused.</summary>
        public string[] Choices
        {
            get
            {
                var texts = new List<string>();
                string list = GetAttribute("choices") ?? "";
                var text = new StringBuilder();
                for (int i = 0; i <= list.Length; ++i)
                {
                    if (i == list.Length || list[i] == ',')
                    {
                        if (text.Length > 0) texts.Add(text.ToString());
                        text.Clear();
                        continue;
                    }
                    if (list[i] == '\\' && i + 1 < list.Length && list[i + 1] is ',' or '\\') ++i;
                    text.Append(list[i]);
                }
                return texts.ToArray();
            }
            set
            {
                int empty = Array.FindIndex(value, string.IsNullOrEmpty);
                if (empty >= 0) { Log.Warning("ui", $"Choices of Dropdown '{Name}' are refused: text {empty} is empty"); return; }
                SetAttribute("choices", string.Join(',', Array.ConvertAll(value, t => t.Replace("\\", "\\\\").Replace(",", "\\,"))));
            }
        }
        /// <summary>The chosen line, from 0</summary>
        public int Index { get => (int)Engine.Api->ui_element_value(Handle); set { _last = Index; Engine.Api->ui_element_set_value(Handle, value, 1); } }
        /// <summary>What the filter line of an open list of eight or more texts says before anything is typed</summary>
        public string FilterText { get => GetAttribute("filter-text") ?? "Type to filter..."; set => SetAttribute("filter-text", value); }
        /// <summary>What an open list says when no text matches the filter</summary>
        public string EmptyText { get => GetAttribute("empty-text") ?? "No matching items"; set => SetAttribute("empty-text", value); }
        public void OnValueChanged([CalledPerEvent] Action<ValueChange<int>> h) { _changed += h; ListenKind(Abi.JAGE_UI_CHANGE, true); _last = Index; }
        public void OffValueChanged([CalledPerEvent] Action<ValueChange<int>> h) { _changed -= h; ListenKind(Abi.JAGE_UI_CHANGE, _changed != null); }
        internal override void RaiseChange(double value, string? text)
        {
            int before = _last;
            _last = (int)value;
            Ui.Change(_changed, this, before, _last);
        }
    }

    /// <summary>Markup element InputGlyph: draws one or more vector/atlas glyphs following active or pinned device class (manual 13, 22).</summary>
    public class InputGlyphImage : Element
    {
        public InputGlyphImage() : base("InputGlyph") { }
        internal InputGlyphImage(ulong handle) : base(handle) { }

        public Jage.Input.InputGlyph Glyph
        {
            set
            {
                SetAttribute("glyph-keyboard", "");
                SetAttribute("glyph-gamepad", "");
                SetAttribute("glyph-touch", "");
                SetAttribute("glyph", value.IsEmpty ? "" : value.Name);
                Class = value.IsEmpty ? Jage.Input.InputDeviceClass.None : value.Class;
            }
        }

        public void SetGlyphs(string keyboard, string gamepad, string touch)
        {
            SetAttribute("glyph", "");
            SetAttribute("glyph-keyboard", keyboard ?? "");
            SetAttribute("glyph-gamepad", gamepad ?? "");
            SetAttribute("glyph-touch", touch ?? "");
        }

        /// <summary>Reads and writes the device-class markup attribute ("active" for None); never modifies USS class.</summary>
        public Jage.Input.InputDeviceClass Class
        {
            get => ParseDeviceClass(GetAttribute("device-class"));
            set => SetAttribute("device-class", value == Jage.Input.InputDeviceClass.None ? "active" : Jage.Input.InputDevices.ClassName(value));
        }

        internal static Jage.Input.InputDeviceClass ParseDeviceClass(string? value) => value switch
        {
            "keyboard-mouse" => Jage.Input.InputDeviceClass.KeyboardMouse,
            "touch" => Jage.Input.InputDeviceClass.Touch,
            "gamepad-generic" => Jage.Input.InputDeviceClass.GamepadGeneric,
            "gamepad-letters" => Jage.Input.InputDeviceClass.GamepadLetters,
            "gamepad-shapes" => Jage.Input.InputDeviceClass.GamepadShapes,
            "gamepad-mirrored" => Jage.Input.InputDeviceClass.GamepadLettersMirrored,
            "handheld" => Jage.Input.InputDeviceClass.Handheld,
            "platform" => Jage.Input.InputDeviceClass.PlatformOwn,
            _ => Jage.Input.InputDeviceClass.None,
        };
    }

    /// <summary>Markup element InputPrompt: InputGlyphImage child plus Label child; follows an InputAction across rebinds (manual 13, 22).</summary>
    public class InputPrompt : Element
    {
        private Jage.Input.InputAction? _action;
        private Action<Jage.Input.InputAction>? _onBindingsChanged;

        public InputPrompt() : base("InputPrompt") { }
        internal InputPrompt(ulong handle) : base(handle) { }

        public Jage.Input.InputAction? Action
        {
            get => _action;
            set
            {
                if (ReferenceEquals(_action, value))
                {
                    if (_action != null) ApplyAction(_action);
                    return;
                }
                DetachAction();
                _action = value;
                if (_action != null)
                {
                    _onBindingsChanged ??= OnActionBindingsChanged;
                    _action.Map.BindingsChanged += _onBindingsChanged;
                    ApplyAction(_action);
                }
                else
                {
                    SetAttribute("glyph", "");
                    SetAttribute("glyph-keyboard", "");
                    SetAttribute("glyph-gamepad", "");
                    SetAttribute("glyph-touch", "");
                }
            }
        }

        public string Text
        {
            get => ReadText();
            set => WriteText(value);
        }

        public InputGlyphImage Image
        {
            get
            {
                for (int i = 0; i < ChildCount; ++i)
                    if (this[i] is InputGlyphImage img) return img;
                return (InputGlyphImage)this[0];
            }
        }

        private void OnActionBindingsChanged(Jage.Input.InputAction changed)
        {
            if (IsAlive && ReferenceEquals(changed, _action)) ApplyAction(_action);
        }

        private void ApplyAction(Jage.Input.InputAction action)
        {
            if (!IsAlive) return;
            action.FormatGlyphNames(out string kb, out string gp, out string tc);
            SetAttribute("glyph", "");
            SetAttribute("glyph-keyboard", kb);
            SetAttribute("glyph-gamepad", gp);
            SetAttribute("glyph-touch", tc);
        }

        private void DetachAction()
        {
            if (_action != null && _onBindingsChanged != null)
                _action.Map.BindingsChanged -= _onBindingsChanged;
            _action = null;
        }

        internal override void OnReleased() => DetachAction();
    }

    /// <summary>A font loaded at run time for the interface's text (manual 13, "Fonts from C#"): a face after the engine's own, and per language a fallback order. The same family and bytes share one face, which stays until each is disposed or the game ends.</summary>
    public sealed unsafe class Font : IDisposable
    {
        // one per face and unit, however often the unit loads the font
        private sealed class Use
        {
            internal string Name = "";
            internal uint Face;
            internal Unit? Owner;
            internal int Count;
        }

        private static readonly Dictionary<string, List<Font>> Lists = new(StringComparer.OrdinalIgnoreCase);
        private static readonly List<Use> Uses = new();
        private Use? _use;

        public string Name { get; }
        internal uint Face => _use is { Count: > 0 } use ? use.Face : 0;

        private Font(string name, Use use)
        {
            Name = name;
            _use = use;
            ++use.Count;
        }

        internal Font Again() => _use is { Count: > 0 } use ? new Font(Name, use) : this;

        /// <summary>Ends this object's use of the face; text in the family draws with the next font once nobody uses it.</summary>
        public void Dispose()
        {
            Use? use = _use;
            _use = null;
            if (use is { Count: > 0 } && --use.Count == 0) End(use);
        }

        private static void End(Use use)
        {
            use.Count = 0;
            Uses.Remove(use);
            if (Engine.Attached) Engine.Api->ui_font_release(use.Face);
        }

        internal static void Release(Unit unit)
        {
            for (int i = Uses.Count - 1; i >= 0; --i) if (unit.Owns(Uses[i].Owner)) End(Uses[i]);
        }

        /// <summary>A .ttf or .otf asset (Assets.FindResource for a Resources key); null when it is none or no font.</summary>
        public static Font? Load(AssetRef asset) => Assets.Bytes(asset) is { } bytes ? FromBytes("font-" + asset.id.ToString("x16", CultureInfo.InvariantCulture), bytes) : null;

        internal static Font? TryReuse(string name)
        {
            if (string.IsNullOrEmpty(name)) return null;
            Unit? owner = Unit.Creating;
            Use? use = Uses.Find(u => u.Count > 0 && u.Name == name && ReferenceEquals(u.Owner, owner));
            return use != null ? new Font(name, use) : null;
        }

        internal static Font? AdoptFace(string name, uint face)
        {
            if (!Engine.Attached || face == 0) return null;
            Unit? owner = Unit.Creating;
            Use? use = Uses.Find(u => u.Face == face && ReferenceEquals(u.Owner, owner));
            if (use == null) Uses.Add(use = new Use { Name = name ?? "", Face = face, Owner = owner });
            else Engine.Api->ui_font_release(face);
            return new Font(name ?? "", use);
        }

        /// <summary>A font file's bytes under a family name; null when they are no font.</summary>
        public static Font? FromBytes(string name, ReadOnlySpan<byte> bytes)
        {
            if (!Engine.Attached || bytes.IsEmpty) return null;
            using var n = new Utf8(name ?? "", stackalloc byte[128]);
            uint face;
            fixed (byte* b = bytes) face = Engine.Api->ui_font_add(n.Ptr, n.Length, b, (uint)bytes.Length);
            if (face == 0) return null;
            Unit? owner = Unit.Creating;
            Use? use = Uses.Find(u => u.Face == face && ReferenceEquals(u.Owner, owner));
            if (use == null) Uses.Add(use = new Use { Name = name ?? "", Face = face, Owner = owner });
            else Engine.Api->ui_font_release(face);
            return new Font(name ?? "", use);
        }

        /// <summary>The faces a language's text tries before the engine's order, Han text also before the engine's Han face of the language ("ru" serves "ru-RU", manual 13); an empty list clears it; false for a font of another set.</summary>
        public static bool SetLanguageFallbacks(string language, IReadOnlyList<Font> fonts)
        {
            if (!Engine.Attached) return false;
            using var l = new Utf8(language ?? "", stackalloc byte[64]);
            Span<uint> faces = fonts.Count <= 16 ? stackalloc uint[fonts.Count] : new uint[fonts.Count];
            for (int i = 0; i < fonts.Count; ++i) faces[i] = fonts[i].Face;
            fixed (uint* f = faces) return Engine.Api->ui_font_language_order(l.Ptr, l.Length, f, (uint)faces.Length) != 0;
        }

        /// <summary>The list a language keeps until InstallFallbacks sets it, the same list for every call with the code.</summary>
        public static List<Font> Fallbacks(string language)
        {
            lock (Lists)
            {
                if (!Lists.TryGetValue(language ?? "", out var list)) Lists[language ?? ""] = list = new List<Font>();
                return list;
            }
        }

        /// <summary>Sets every kept list as its language's fallbacks; the languages set.</summary>
        public static int InstallFallbacks()
        {
            int set = 0;
            lock (Lists)
                foreach (var (language, list) in Lists)
                {
                    list.RemoveAll(f => f.Face == 0);  // disposed, or of a game that ended
                    if (SetLanguageFallbacks(language, list)) ++set;
                }
            return set;
        }
    }
}
