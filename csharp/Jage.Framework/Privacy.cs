using System;
using System.Collections.Generic;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Threading.Tasks;
using Jage.UI;

namespace Jage.Framework;

/// <summary>Separate permissions for automated reports and event counts. See manual 51.</summary>
public static class Privacy
{
    /// <summary>Default maximum age in seconds for locally queued usage events and crash reports (7 days).</summary>
    public const int DefaultQueueMaxAgeSeconds = 7 * 86400;
    /// <summary>Effective maximum age in seconds for locally queued usage events and crash reports.</summary>
    public static int QueueMaxAgeSeconds =>
        int.TryParse(FatalExit.Call("queueAgeSeconds"), System.Globalization.NumberStyles.Integer, System.Globalization.CultureInfo.InvariantCulture, out int seconds) && seconds > 0 ? seconds : DefaultQueueMaxAgeSeconds;
    private static bool bootClaimed;
    internal static bool BootClaimed => bootClaimed;
    internal static void ResetBoot() => bootClaimed = false;
    private static string State => FatalExit.Call("state");
    public static bool Configured => State.Length == 3;
    public static bool NeedsConsent => State == "000";
    public static bool Crashes => State is "110" or "111";
    public static bool Usage => State is "101" or "111";
    public static bool SetConsent(bool crashes, bool usage) =>
        FatalExit.Call("answer", (crashes ? "1" : "0") + (usage ? "1" : "0")) == "ok";
    public static bool Track(string name, string value = "") =>
        !string.IsNullOrEmpty(name) && !name.Contains('\n') && FatalExit.Call("track", name + "\n" + value) == "ok";
    public static bool Count(string counter) => FatalExit.Call("count", counter) == "ok";
    /// <summary>Record a schema-declared telemetry event after validating fields and category consent (manual 51).</summary>
    public static bool Record<T>(in T value) where T : unmanaged, ITelemetryEvent => Telemetry.Record(in value);
    /// <summary>Record a schema-declared telemetry event from JSON after validating fields and category consent (manual 51).</summary>
    public static bool RecordJson(string name, string payloadJson) => Telemetry.RecordJson(name, payloadJson);
    public static bool SettingsSaved(string values) => FatalExit.Call("settings", values) == "ok";
    public static bool Sending => FatalExit.Call("sending") == "yes";
    public static void Flush() => FatalExit.Call("flush");

    /// <summary>Append this step after language selection. A stored choice skips it.</summary>
    public static ConsentStep? Boot(Element parent, bool german = false, Action? finished = null)
    {
        if (!NeedsConsent || bootClaimed) return null;
        bootClaimed = true;
        return new ConsentStep(parent, german, finished);
    }

    /// <summary>Reserve consent for the game's own boot list after the language step.</summary>
    public static void AppendBoot(IList<Func<Element, bool, Action, ConsentStep?>> steps)
    {
        if (bootClaimed || !NeedsConsent) return;
        bootClaimed = true;
        steps.Add((parent, de, done) =>
        {
            if (NeedsConsent) return new ConsentStep(parent, de, done);
            done();
            return null;
        });
    }

    /// <summary>Add the available privacy and local support rows to General.</summary>
    public static PrivacyRows Settings(Element parent, bool german = false, Saves? saves = null, Func<string>? settings = null) =>
        new PrivacyRows(parent, german, saves, settings);
}

/// <summary>Generated registration for a framework game: the start of its settings rows, and the consent step without a place of the game's own.</summary>
public sealed class ConsentBoot : ISystem
{
    private Document? document;
    private ConsentStep? step;

    public void Declare(SystemBuilder b) => b.Name("Jage.ConsentBoot").Group(SystemGroup.Presentation).Doc("Offer separate crash and usage permissions");

    public void OnStart(World world)
    {
        Settings.StartBindings();
        if (Privacy.BootClaimed || !Privacy.NeedsConsent || Jage.Screen.Width == 0) return;
        var steps = new List<Func<Element, bool, Action, ConsentStep?>>();
        Privacy.AppendBoot(steps);
        if (steps.Count == 0) return;
        document = new Document
        {
            Modal = true,
            Panel = new PanelSettings { SortingOrder = 29000, ScaleWithScreen = true, ReferenceSize = new Vec2(800, 640),
                                        ScreenMatchMode = PanelScreenMatchMode.Shrink }
        };
        var root = document.Root;
        root.Style.BackgroundColor = new Color(0.055f, 0.095f, 0.15f);
        root.Style.Color = Color.White;
        root.Style.JustifyContent = Justify.Center;
        root.Style.PaddingLeft = root.Style.PaddingRight = 40;
        step = steps[0](root, LocalizationManager.Current.LanguageCode.StartsWith("de", StringComparison.OrdinalIgnoreCase), Finish);
    }

    public void OnUpdate(ref SystemContext ctx) => step?.Update(ctx.DeltaTime);

    private void Finish()
    {
        step = null;
        document?.Destroy();
        document = null;
    }

    public void OnDestroy()
    {
        Finish();
        Privacy.ResetBoot();
    }
}

public sealed class ConsentStep
{
    private readonly Element panel = new();
    private readonly bool de;
    private readonly Action? finished;
    private readonly List<Button> choices = new();
    private float elapsed;
    private bool closed;
    public int Page { get; private set; }
    public string Body { get; private set; } = "";
    public IReadOnlyList<Button> Choices => choices;

    internal ConsentStep(Element parent, bool german, Action? done)
    {
        de = german;
        finished = done;
        parent.Add(panel);
        Show(0);
    }

    private void Show(int page)
    {
        Page = page;
        elapsed = 0;
        choices.Clear();
        panel.Clear();
        panel.Name = "telemetry-consent-" + page;
        string title;
        string[] labels;
        if (page == 0)
        {
            title = de ? "Absturzberichte und Nutzungsdaten" : "Crash reports and usage data";
            Body = de
                ? "Hilf uns, Fehler zu beheben und das Spiel zu verbessern. Nur mit deiner Zustimmung senden wir Fehlerberichte oder Nutzungsdaten. Kein Name, Konto oder Gerätekennzeichen. Du kannst deine Wahl unter Einstellungen ändern."
                : "Help us fix errors and improve the game. We send crash reports or usage data only with your permission. No name, account or device ID. Change your choice in Settings at any time.";
            labels = de ? new[] { "Alles erlauben", "Nur Absturzberichte", "Nur Nutzungsdaten", "Nichts erlauben", "Datenschutz" }
                        : new[] { "Allow all", "Crash reports only", "Usage data only", "Allow none", "Privacy" };
        }
        else if (page == 1)
        {
            title = de ? "Datenschutz" : "Privacy";
            string controller = FatalExit.Call("controller"), contact = FatalExit.Call("contact");
            Body = (de ? "Verantwortlicher" : "Controller") + " · " + controller + "\n" + contact + "\n" + (de
                ? "Mit deiner Einwilligung (Art. 6 Abs. 1 a DSGVO) erhalten wir zur Fehlerbehebung Fehlertyp, Meldung, Aufrufliste, Protokollzeilen, System und Arbeitsspeicher. Zur Verbesserung des Spiels zählen wir Sitzungsbeginn, Dauer und Nutzung. Wir erfassen geänderte Einstellungsnamen und Werte zur Barrierefreiheit. Dazu kommen Spiel, Versionen, Plattform, zufällige Sitzungs- und Ereignisnummern, Zeitpunkt und Version deiner Wahl."
                : "With your consent (GDPR Art. 6(1)(a)) we receive error type, message, stack, log lines, operating system and memory to fix problems. We use session starts, duration, usage events, changed setting names and accessibility values to improve the game. Both include game, versions, platform, random session and event IDs, time and version of your choice.");
            labels = de ? new[] { "Weiter", "Zurück" } : new[] { "Next", "Back" };
        }
        else
        {
            title = de ? "Deine Rechte" : "Your rights";
            string days = FatalExit.Call("days");
            Body = (de
                ? $"Wir verkaufen deine Daten nicht und speichern sie {days} Tage. Du kannst deine Einwilligung in den Einstellungen für die Zukunft widerrufen. Deine Rechte umfassen Auskunft, Berichtigung, Löschung, Einschränkung, Datenübertragbarkeit und Beschwerde bei einer Aufsichtsbehörde."
                : $"We never sell your data. We keep it for {days} days. Withdraw in Settings to stop future collection. You may request access, correction, erasure, restriction or portability and complain to a supervisory authority.") + "\n" + FatalExit.Call("contact");
            labels = new[] { de ? "Zurück" : "Back" };
        }
        string events = FatalExit.Call(de ? "eventsDe" : "eventsEn");
        if (page < 2 && events.Length > 0) Body += "\n" + events;
        var heading = new Label(title);
        heading.Style.FontSize = 24;
        panel.Add(heading);
        var body = new Label(Body);
        body.Style.WhiteSpace = WhiteSpace.Normal;
        panel.Add(body);
        foreach (var label in labels)
        {
            int index = choices.Count;
            var button = new Button(() => Choose(index)) { Text = label };
            button.Style.Height = 44;
            panel.Add(button);
            choices.Add(button);
        }
        choices[0].Focus();
    }

    public void Update(float seconds)
    {
        if (float.IsFinite(seconds) && seconds > 0) elapsed += seconds;
    }

    public bool Choose(int index)
    {
        if (closed || elapsed < 0.5f || (uint)index >= choices.Count) return false;
        if (Page != 0 || index == 4) { Show(Page == 1 ? (index == 0 ? 2 : 0) : 1); return true; }
        if (!Privacy.SetConsent(index is 0 or 1, index is 0 or 2)) return false;
        Close();
        finished?.Invoke();
        return true;
    }

    public void Close()
    {
        closed = true;
        panel.RemoveFromParent();
    }
}

public sealed class PrivacyRows
{
    public Toggle? Crashes { get; }
    public Toggle? Usage { get; }
    public Button? Support { get; }
    private readonly Label status = new("");
    private readonly bool de;
    private readonly Saves? saves;
    private readonly Func<string>? settings;

    internal PrivacyRows(Element parent, bool german, Saves? slots, Func<string>? preferences)
    {
        de = german;
        saves = slots;
        settings = preferences;
        if (Privacy.Configured)
        {
            if (Privacy.Usage && settings != null) Privacy.SettingsSaved(settings());
            parent.Add(new Label(de ? "Datenschutz" : "Privacy"));
            Crashes = new Toggle(de ? "Absturzberichte" : "Crash reports");
            Usage = new Toggle(de ? "Nutzungsdaten" : "Usage data");
            Crashes.SetValueWithoutNotify(Privacy.Crashes);
            Usage.SetValueWithoutNotify(Privacy.Usage);
            Crashes.OnValueChanged(_ => Privacy.SetConsent(Crashes.Value, Privacy.Usage));
            Usage.OnValueChanged(_ =>
            {
                if (Privacy.SetConsent(Privacy.Crashes, Usage.Value) && Usage.Value && settings != null)
                    Privacy.SettingsSaved(settings());
            });
            parent.Add(Crashes);
            parent.Add(Usage);
        }
        if (!PlayerLog.Available) return;
        parent.Add(new Label("Support"));
        var path = new Label((de ? "Protokolldatei: " : "Log file: ") + PlayerLog.Path);
        path.Style.WhiteSpace = WhiteSpace.Normal;
        parent.Add(path);
        string failed = de ? "Aktion fehlgeschlagen" : "Action failed";
        parent.Add(new Button(() => status.Text = PlayerLog.CopyPath() ? (de ? "Pfad kopiert" : "Path copied") : failed)
            { Text = de ? "Pfad kopieren" : "Copy log path" });
        parent.Add(new Button(() => status.Text = PlayerLog.OpenFolder() ? PlayerLog.Path : failed)
            { Text = de ? "Ordner öffnen" : "Open log folder" });
        Support = new Button(Create) { Text = de ? "Support-Paket erstellen" : "Create support bundle" };
        parent.Add(Support);
        status.Style.WhiteSpace = WhiteSpace.Normal;
        parent.Add(status);
    }

    public void Reset()
    {
        if (!Privacy.Configured || Privacy.NeedsConsent) return;
        Privacy.SetConsent(false, false);
        Crashes?.SetValueWithoutNotify(false);
        Usage?.SetValueWithoutNotify(false);
    }

    private void Create()
    {
        if (Support == null || !Support.EnabledSelf) return;
        Support.SetEnabled(false);
        status.Text = de ? "Paket wird erstellt" : "Creating bundle";
        var export = PlayerLog.CreateBundleAsync(settings?.Invoke() ?? "", saves);
        ScheduledItem? check = null;
        check = status.Schedule.Execute(() =>
        {
            if (!export.IsCompleted) return;
            check?.Pause();
            ShowResult(export.IsCompletedSuccessfully ? export.Result : "");
        }).Every(50);
    }

    [PerEvent("The support bundle was written or failed; the schedule is paused before this call")]
    private void ShowResult(string path)
    {
        status.Text = path.Length == 0 ? (de ? "Paket konnte nicht erstellt werden" : "Could not create bundle") :
            (de ? "Lokal gespeichert. Prüfe das Paket vor dem Versand. " : "Saved locally. Review before sharing. ") + path;
        if (path.Length == 0) Log.Warning("support", "Could not write a support bundle to any output folder");
        Support?.SetEnabled(true);
    }
}

public static class PlayerLog
{
    public static string Path => FatalExit.Call("log");
    public static bool Available => Path.Length != 0;
    public static string PreviousPath => Available ? Application.PreviousLogPath : "";
    public static string Folder => System.IO.Path.GetDirectoryName(Path) ?? "";
    public static bool CopyPath() => FatalExit.Call("copy") == "ok";
    public static bool OpenFolder() => FatalExit.Call("open") == "ok";

    private static string Metadata(Saves? saves)
    {
        if (saves == null) return "";
        using var buffer = new MemoryStream();
        using (var json = new Utf8JsonWriter(buffer))
        {
            json.WriteStartArray();
            foreach (var slot in saves.List())
            {
                if (slot.IsEmpty) continue;
                json.WriteStartObject();
                json.WriteNumber("index", slot.Index);
                json.WriteNumber("kind", (int)slot.Kind);
                json.WriteNumber("savedUtc", slot.SavedUtc);
                json.WriteNumber("playtime", slot.Playtime);
                json.WriteNumber("titleLength", slot.Title.Length);
                json.WriteNumber("detailLength", slot.Detail.Length);
                json.WriteBoolean("compatible", slot.IsCompatible);
                json.WriteBoolean("backup", slot.HasBackup);
                json.WriteEndObject();
            }
            json.WriteEndArray();
        }
        return Encoding.UTF8.GetString(buffer.ToArray());
    }

    /// <summary>Only include non-personal numeric and boolean settings. No save payload is read.</summary>
    public static string CreateBundle(string settings = "", Saves? saves = null) =>
        FatalExit.Call("bundle", settings.Replace("\n", " ") + "\n" + Metadata(saves));

    public static Task<string> CreateBundleAsync(string settings = "", Saves? saves = null)
    {
        string data = settings.Replace("\n", " ") + "\n" + Metadata(saves);
        return Task.Run(() => FatalExit.Call("bundle", data));
    }
}
