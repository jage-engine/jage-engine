using System;
using System.Collections.Generic;
using System.Globalization;
using System.Text;
using System.Text.Json;
using Jage.UI;

namespace Jage.Framework;

/// <summary>A step of the menu manifest's boot list. Omitted values use the defaults of the kind.</summary>
public sealed class BootStep(string kind)
{
    public string Kind => kind;
    public string? Id, Image, Alt, Title, Text;
    public bool First;
    public bool? Skippable;
    public float? Minimum, Duration, Fade;

    internal void Write(Utf8JsonWriter json)
    {
        json.WriteStartObject();
        json.WriteString("kind", Kind);
        if (Id != null) json.WriteString("id", Id);
        if (Image != null) json.WriteString("image", Image);
        if (Alt != null) json.WriteString("alt", Alt);
        if (Title != null) json.WriteString("title", Title);
        if (Text != null) json.WriteString("text", Text);
        json.WriteBoolean("first", First);
        if (Skippable.HasValue) json.WriteBoolean("skippable", Skippable.Value);
        Seconds(json, "minimum", Minimum);
        Seconds(json, "duration", Duration);
        Seconds(json, "fade", Fade);
        json.WriteEndObject();
    }

    // JSON has no NaN: null is refused with the step's name
    private static void Seconds(Utf8JsonWriter json, string name, float? value)
    {
        if (value is not { } seconds) return;
        if (float.IsFinite(seconds)) json.WriteNumber(name, seconds);
        else json.WriteNull(name);
    }
}

/// <summary>Bind the menu pages to one open game store. Apply returns true when the loaded state is in place.</summary>
public sealed class SaveMenus(Saves saves, Func<SaveData?> capture, Func<SaveData, bool> apply,
    Func<bool>? hasUnsavedProgress = null, Func<SaveData, SaveData, SaveData?>? merge = null)
{
    internal Func<SaveData?> Capture => capture;
    internal Func<SaveData, bool> Apply => apply;
    internal Func<bool>? Dirty => hasUnsavedProgress;
    internal Func<SaveData, SaveData, SaveData?>? Merge => merge;
    public bool OpenSave() => Menus.OpenSaves(this, saves.StoreHandle, true);
    public bool OpenLoad() => Menus.OpenSaves(this, saves.StoreHandle, false);
}

public static unsafe partial class Menus
{
    private enum SaveEvent : uint { Capture = 100, Apply, Dirty, Closed, CanMerge, Merge }
    private static readonly Dictionary<ulong, SaveMenus> Pages = new();
    private static readonly Dictionary<ulong, Document> Builtins = new();

    /// <summary>The current menu document, valid until the screen exits.</summary>
    public static Document? TopDocument
    {
        get
        {
            Attach();
            if (_topHandle == 0) return null;
            if (Entries.TryGetValue(_topHandle, out var entry)) return entry.Document;
            if (!Builtins.TryGetValue(_topHandle, out var doc))
                Builtins.Add(_topHandle, doc = new Document(_topHandle, default, scene: false));
            return doc;
        }
    }

    /// <summary>Run a sequence on an empty stack, followed by the configured start screen.</summary>
    public static bool RunBoot(BootStep[] steps, bool narrate = false)
    {
        return Call(Op.RunBoot, PersistAbi.Json(json =>
        {
            json.WriteString("format", "jage-menus");
            json.WriteNumber("version", 1);
            json.WriteStartArray("screens");
            json.WriteEndArray();
            json.WriteBoolean("narrate", narrate);
            json.WriteStartArray("boot");
            foreach (var step in steps) step.Write(json);
            json.WriteEndArray();
        })) != 0;
    }

    public static bool PreviousSessionEndedUnexpectedly => Call(Op.PreviousCrash) != 0;

    /// <summary>Watch the last used controller. A new connection or Continue releases the pause.</summary>
    public static bool WatchController(bool enabled, bool whilePaused = false, float delaySeconds = 0)
    {
        if (!float.IsFinite(delaySeconds) || delaySeconds < 0 || delaySeconds > 86400) return false;
        ulong options = ((ulong)Math.Round(delaySeconds * 1000) << 2) | (enabled ? 1UL : 0) | (whilePaused ? 2UL : 0);
        return Call(Op.WatchController, value: options) != 0;
    }

    internal static bool OpenSaves(SaveMenus page, ulong store, bool save)
    {
        if (store == 0) return false;
        ulong token = ++_next;
        Pages.Add(token, page);
        if (Call(save ? Op.OpenSave : Op.OpenLoad, token.ToString(CultureInfo.InvariantCulture), store) != 0) return true;
        Pages.Remove(token);
        return false;
    }

    private static int SaveCallback(SaveEvent kind, byte* bytes, uint length, ulong token)
    {
        if (!Pages.TryGetValue(token, out var page)) return 0;
        using var owner = new RunsAs(_owner);
        if (kind == SaveEvent.Closed) { Pages.Remove(token); return 0; }
        if (kind == SaveEvent.Dirty) return page.Dirty?.Invoke() == true ? 1 : 0;
        if (kind == SaveEvent.CanMerge) return page.Merge != null ? 1 : 0;
        SaveData? data;
        if (kind == SaveEvent.Capture) data = page.Capture();
        else
        {
            using var json = JsonDocument.Parse(Encoding.UTF8.GetString(bytes, (int)length));
            var root = json.RootElement;
            if (kind == SaveEvent.Apply) return page.Apply(Saves.ReadPayload(root)) ? 1 : 0;
            data = page.Merge?.Invoke(Saves.ReadPayload(root[0]), Saves.ReadPayload(root[1]));
        }
        if (data == null) return 0;
        return (int)Call(Op.SubmitPayload, PersistAbi.Json(w => Saves.WritePayload(w, data)));
    }
}
