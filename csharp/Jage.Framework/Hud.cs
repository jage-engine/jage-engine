using System;
using System.Globalization;
using System.IO;
using Jage.Input;
using Jage.Rendering;
using Jage.UI;

namespace Jage.Framework;

/// <summary>Gameplay overlay below menus. Use panel points for projected labels and normalized bar values.</summary>
public sealed class Hud : IDisposable
{
    private sealed class Meter(Element box, Label title, Element fill)
    {
        public void Set(string name, float fraction, bool visible)
        {
            Show(box, visible);
            if (!visible) return;
            title.Text = name;
            Show(title, name.Length != 0);
            fill.Style.Width = Length.Percent(UnitFraction(fraction) * 100);
        }
    }

    private sealed class Prompt(InputPrompt view)
    {
        private InputAction? _main, _pad;

        public void Set(InputAction? action, string label, InputAction? pad)
        {
            _main = action;
            _pad = pad;
            view.Text = label;
            Refresh(InputDevices.ActiveClass);
        }

        public void Refresh(InputDeviceClass device)
        {
            view.Action = InputDevices.KindOf(device) == InputDevice.Gamepad ? _pad ?? _main : _main;
            Show(view, view.Action != null);
        }
    }

    private sealed class Number(Label view)
    {
        public readonly Label View = view;
        public float Remaining, Lifetime, Top;
    }

    private readonly Unit _owner;
    private readonly Element _safe, _plates, _labels, _damage;
    private readonly Meter _target, _progress;
    private readonly Prompt _key, _interaction;
    private readonly Label _caption, _percent;
    private readonly Image _portrait;
    private int _lastPercent = -1;
    private readonly Label[] _notices;
    private readonly (string Text, float Seconds)[] _messages = new (string, float)[3];
    private readonly (Element Box, Meter Bar)?[] _actors = new (Element, Meter)?[32];
    private readonly Label?[] _text = new Label?[16];
    private readonly Number?[] _numbers = new Number?[8];
    private int _next, _count;
    private float _seconds, _duration;
    private string _line = "", _speaker = "";
    private bool _sound, _still;
    private Insets _insets;

    public static Hud? Current { get; private set; }
    public Document Document { get; }

    private static string? Read(string extension)
    {
        var asset = Menus.FindAsset("ui/hud/framework." + extension);
        if (asset.id != 0) return Assets.Text(asset);
        using var stream = typeof(Hud).Assembly.GetManifestResourceStream("Jage.Framework.Hud." + extension);
        if (stream == null) return null;
        using var reader = new StreamReader(stream);
        return reader.ReadToEnd();
    }

    /// <summary>Open once per game. Project markup and style can replace the built-in assets independently.</summary>
    public static Hud? Open()
    {
        if (Current != null) return Current;
        if (Unit.Creating is not Unit owner)
        {
            Log.Error("framework", "Hud.Open: no game is running");
            return null;
        }
        var doc = new Document { SortingOrder = 850, Name = "ui/hud/framework.xml" };
        if (Read("xml") is string xml && Read("uss") is string uss && doc.Load(xml) &&
            doc.AddStyle(new StyleSheet("ui/hud/framework.uss", uss)) && HasParts(doc.Root))
            return Current = new Hud(owner, doc);
        Log.Error("framework", "Invalid HUD markup, style or named parts in ui/hud/framework. " + doc.Issues);
        doc.Destroy();
        return null;
    }

    private static bool HasParts(Element root)
    {
        foreach (var name in new[] { "safe", "plates", "labels", "damage", "target", "progress", "target-fill", "progress-fill" })
            if (root.Find(name) == null) return false;
        foreach (var name in new[] { "target-name", "progress-name", "notice-0", "notice-1", "notice-2", "caption", "percent" })
            if (root.Find(name) is not Label) return false;
        return root.Find("portrait") is Image && root.Find("key") is InputPrompt && root.Find("interaction") is InputPrompt;
    }

    private Hud(Unit owner, Document document)
    {
        _owner = owner;
        Document = document;
        Element Part(string name) => document.Root.Find(name)!;
        Meter Bar(string name) => new(Part(name), (Label)Part(name + "-name"), Part(name + "-fill"));
        _safe = Part("safe");
        _plates = Part("plates");
        _labels = Part("labels");
        _damage = Part("damage");
        _target = Bar("target");
        _progress = Bar("progress");
        _key = new((InputPrompt)Part("key"));
        _interaction = new((InputPrompt)Part("interaction"));
        _caption = (Label)Part("caption");
        _percent = (Label)Part("percent");
        _portrait = (Image)Part("portrait");
        _notices = [(Label)Part("notice-0"), (Label)Part("notice-1"), (Label)Part("notice-2")];
        Ignore(document.Root);
        Target("");
        Progress(-1);
        RefreshNotices();
        DeviceChanged(default, InputDevices.ActiveClass);
        SettingsChanged("");
        Layout();
        Menus.Attach(owner);
        MenuChanged();
        owner.Releasing += Dispose;
        Menus.Changed += MenuChanged;
        Settings.Changed += SettingsChanged;
        InputDevices.ActiveClassChanged += DeviceChanged;
        Services.FrameEnded += Frame;
    }

    public void Dispose()
    {
        if (Current != this) return;
        Current = null;
        _owner.Releasing -= Dispose;
        Services.FrameEnded -= Frame;
        Menus.Changed -= MenuChanged;
        Settings.Changed -= SettingsChanged;
        InputDevices.ActiveClassChanged -= DeviceChanged;
        _key.Set(null, "", null);
        _interaction.Set(null, "", null);
        Document.Destroy();
    }

    private static void Ignore(Element element)
    {
        element.Picking = Picking.Ignore;
        for (int i = 0; i < element.ChildCount; ++i) Ignore(element[i]);
    }

    private static void Show(Element el, bool visible) => el.Style.Display = visible ? Display.Flex : Display.None;
    private static float UnitFraction(float value) => float.IsFinite(value) ? Math.Clamp(value, 0, 1) : 0;
    private static bool Timed(float seconds) => float.IsFinite(seconds) && seconds > 0;
    private static bool Point(Vec2 at) => float.IsFinite(at.x) && float.IsFinite(at.y);

    private void Layout()
    {
        var insets = Document.SafeInsets;
        if (insets.Equals(_insets)) return;
        _insets = insets;
        _safe.Style.Top = insets.Top;
        _safe.Style.Bottom = insets.Bottom;
        _safe.Style.Left = insets.Left;
        _safe.Style.Right = insets.Right;
    }

    private void MenuChanged() => Show(Document.Root, !Menus.IsOpen);

    private void DeviceChanged(InputDeviceClass previous, InputDeviceClass device)
    {
        _key.Refresh(device);
        _interaction.Refresh(device);
    }

    /// <summary>Show the action's binding, following rebinding and device changes. Pass null to clear.</summary>
    public void KeyHint(InputAction? action, string label = "", InputAction? gamepad = null) =>
        _key.Set(action, label, gamepad);

    /// <summary>Show a contextual action independently of the persistent hint.</summary>
    public void Interaction(InputAction? action, string label = "", InputAction? gamepad = null) =>
        _interaction.Set(action, label, gamepad);

    /// <summary>Clear the target with an empty name.</summary>
    public void Target(string name, float health = 1, Texture? portrait = null)
    {
        if (name.Length == 0) portrait = null;
        if (_portrait.Texture != portrait) _portrait.Texture = portrait;
        Show(_portrait, portrait != null);
        _target.Set(name, health, name.Length != 0);
    }

    /// <summary>Negative values hide the progress bar.</summary>
    public void Progress(float fraction, string label = "")
    {
        bool visible = float.IsFinite(fraction) && fraction >= 0;
        _progress.Set(label, fraction, visible);
        int percent = (int)MathF.Round(UnitFraction(fraction) * 100);
        if (!visible || percent == _lastPercent) return;
        _lastPercent = percent;
        _percent.Text = percent.ToString(CultureInfo.InvariantCulture) + "%";
    }

    private static T Add<T>(Element parent, T child, string name, string style) where T : Element
    {
        child.Name = name;
        child.AddClass(style);
        child.Picking = Picking.Ignore;
        parent.Add(child);
        return child;
    }

    private static void Place(Element view, Vec2 at)
    {
        view.Style.Left = at.x;
        view.Style.Top = at.y;
        Show(view, true);
    }

    /// <summary>Place an actor label and health bar in slot 0 to 31. An empty name releases the slot for reuse.</summary>
    public void NamePlate(int slot, string name, Vec2 at, float health = 1, float opacity = 1)
    {
        if ((uint)slot >= _actors.Length) return;
        if (name.Length == 0 || !Point(at) || UnitFraction(opacity) == 0)
        {
            if (_actors[slot] is { } old) Show(old.Box, false);
            return;
        }
        if (_actors[slot] == null)
        {
            string id = $"plate-{slot}";
            var box = Add(_plates, new Element(), id, "hud-plate");
            var title = Add(box, new Label(), id + "-name", "hud-outline");
            var track = Add(box, new Element(), id + "-track", "hud-track");
            var fill = Add(track, new Element(), id + "-fill", "hud-fill");
            _actors[slot] = (box, new Meter(box, title, fill));
        }
        var actor = _actors[slot]!.Value;
        actor.Bar.Set(name, health, true);
        actor.Box.Style.Opacity = UnitFraction(opacity);
        Place(actor.Box, at);
    }

    private static Label LabelAt(Element parent, string name)
    {
        var label = Add(parent, new Label(), name, "hud-label");
        label.AddClass("hud-outline");
        return label;
    }

    /// <summary>Place outlined text in slot 0 to 15. Clear it with empty text.</summary>
    public void OutlinedText(int slot, string text, Vec2 at)
    {
        if ((uint)slot >= _text.Length) return;
        if (text.Length == 0 || !Point(at))
        {
            if (_text[slot] is Label old) Show(old, false);
            return;
        }
        var label = _text[slot] ??= LabelAt(_labels, $"text-{slot}");
        label.Text = text;
        Place(label, at);
    }

    /// <summary>Show one of eight transient damage numbers, replacing the oldest when full.</summary>
    public void Damage(int amount, Vec2 at, float seconds = 0.8f)
    {
        if (!Timed(seconds) || !Point(at)) return;
        int slot = _next;
        _next = (_next + 1) % _numbers.Length;
        if (_numbers[slot] is not Number number)
        {
            var label = LabelAt(_damage, $"damage-{slot}");
            label.AddClass("hud-number");
            _numbers[slot] = number = new Number(label);
        }
        number.Remaining = number.Lifetime = seconds;
        number.Top = at.y;
        number.View.Style.Opacity = 1;
        number.View.Text = amount.ToString(CultureInfo.InvariantCulture);
        Place(number.View, at);
    }

    /// <summary>Keep the three newest distinct messages. Repeating one renews it at the front.</summary>
    public void Notice(string text, float seconds = 3)
    {
        if (text.Length == 0 || !Timed(seconds)) return;
        int pos = 0;
        while (pos < _count && _messages[pos].Text != text) ++pos;
        if (pos == _count && _count < _messages.Length) ++_count;
        for (int i = Math.Min(pos, _count - 1); i > 0; --i) _messages[i] = _messages[i - 1];
        _messages[0] = (text, seconds);
        RefreshNotices();
        ScreenReader.Announce(text);
    }

    private void RefreshNotices()
    {
        for (int i = 0; i < _notices.Length; ++i)
        {
            Show(_notices[i], i < _count);
            if (i < _count) _notices[i].Text = _messages[i].Text;
        }
    }

    /// <summary>Present dialogue or a sound cue using the player's live subtitle preferences.</summary>
    public void Caption(string text, string speaker = "", float seconds = 6, bool sound = false)
    {
        _line = text;
        _speaker = speaker;
        _sound = sound;
        _duration = _seconds = Timed(seconds) && text.Length != 0 ? seconds : 0;
        RefreshCaption();
    }

    private void SettingsChanged(string key)
    {
        _still = Settings.Bool("accessibility.reduced_motion").Value;
        RefreshCaption();
    }

    private void RefreshCaption()
    {
        var style = Accessibility.Subtitles;
        bool visible = _seconds > 0 && style.Enabled && (!_sound || style.SoundCaptions);
        Show(_caption, visible);
        if (!visible) return;
        FadeCaption();
        _caption.Text = style.SpeakerNames && _speaker.Length > 0 ? _speaker + ": " + _line : _line;
        _caption.Style.FontSize = (float)(22 * style.Scale);
        int rgb = style.TextRgb;
        _caption.Style.Color = new Color((rgb >> 16) / 255f, ((rgb >> 8) & 255) / 255f, (rgb & 255) / 255f, 1);
        _caption.Style.BackgroundColor = new Color(0, 0, 0, style.OpacityPercent / 100f);
    }

    private void FadeCaption()
    {
        float fade = Math.Min(1, _duration * 0.2f);
        _caption.Style.Opacity = _still || fade <= 0 ? 1 : UnitFraction(Math.Min(_duration - _seconds, _seconds) / fade);
    }

    private void Frame(float dt)
    {
        Layout();
        if (Menus.IsOpen || !Timed(dt)) return;
        if (_seconds > 0)
        {
            _seconds -= dt;
            if (_seconds <= 0) Show(_caption, false);
            else FadeCaption();
        }
        int retained = 0;
        for (int i = 0; i < _count; ++i)
        {
            var msg = _messages[i];
            msg.Seconds -= dt;
            if (msg.Seconds > 0) _messages[retained++] = msg;
        }
        if (retained != _count)
        {
            Array.Clear(_messages, retained, _count - retained);
            _count = retained;
            RefreshNotices();
        }
        foreach (var number in _numbers)
        {
            if (number == null || number.Remaining <= 0) continue;
            number.Remaining -= dt;
            if (number.Remaining <= 0) { Show(number.View, false); continue; }
            float remaining = number.Remaining / number.Lifetime;
            number.View.Style.Top = number.Top - (_still ? 0 : (1 - remaining) * 32);
            number.View.Style.Opacity = Math.Min(1, remaining * 3);
        }
    }
}
