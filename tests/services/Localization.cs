// The project's localisation through the C# surface (manual 12, "From C#"): parameters, the plural count, the change event,
// the device language and Steam's language names, each written as key=value lines for engine/scripting/bindings/tests.
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        // a ship's name and a number, as a game's own parameter source keeps them
        private sealed class Sale : ILocalizationParameterSource
        {
            public string Ship = "";
            public int Gold;
            public readonly List<string> Asked = new();
            public bool Record = true;
            public bool TryGetParameter(string name, out object? value)
            {
                if (Record) Asked.Add(name);
                value = name switch { "ship" => Ship, "gold" => Gold, _ => null };
                return value != null;
            }
        }

        [UnmanagedCallersOnly]
        public static int LocParameters(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.SetLanguage("en", persist: false);
            var parameters = new LocalizationParameters().Set("ship", "Swan").Set("gold", 1250L).Set("rate", 0.5);
            r.Put("own", loc.Localize("fleet/sold", parameters));
            r.Put("removed", loc.Localize("fleet/sold", parameters.Remove("gold")));
            var sale = new Sale { Ship = "Swan", Gold = 7 };
            r.Put("source", loc.Localize("fleet/sold", sale));
            r.Put("asked", string.Join(",", sale.Asked));
            r.Put("names", string.Join(",", loc.ParameterNames("fleet/sold")));
            r.Put("missing", loc.TryLocalize("fleet/none", parameters, out var none) + " " + none + " " + loc.Localize("fleet/none", parameters));
            sale.Record = false;
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 100; ++i) { sale.Gold = i; _ = loc.Localize("fleet/sold", sale); }
            r.Put("bytes_per_call", before.Bytes / 100);
            long start = System.Diagnostics.Stopwatch.GetTimestamp();
            for (int i = 0; i < 10000; ++i) { sale.Gold = i; _ = loc.Localize("fleet/sold", sale); }
            r.Put("ns_per_call", (System.Diagnostics.Stopwatch.GetTimestamp() - start) * 1e9 / System.Diagnostics.Stopwatch.Frequency / 10000);
            start = System.Diagnostics.Stopwatch.GetTimestamp();
            for (int i = 0; i < 10000; ++i) _ = loc.Localize("fleet/sold");
            r.Put("ns_per_plain_call", (System.Diagnostics.Stopwatch.GetTimestamp() - start) * 1e9 / System.Diagnostics.Stopwatch.Frequency / 10000);
        });

        [UnmanagedCallersOnly]
        public static int LocPlural(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.SetLanguage("en", persist: false);
            var p = new LocalizationParameters().Set("gold", 1).Set("crew", 5);
            r.Put("last_integer", loc.Localize("fleet/coins", p) + " " + loc.PluralMarkerPriority);
            loc.PluralMarkerPriority = true;
            r.Put("marked", loc.Localize("fleet/coins", p) + " " + loc.PluralMarkerPriority);
            loc.PluralMarkerPriority = false;
            r.Put("count", loc.LocalizePlural("fleet/coins", 1, p.Set("gold", 3)) + " | " + loc.LocalizePlural("fleet/apples", 4));
            r.Put("ordinal", loc.LocalizeOrdinal("race/place", 2) + " " + loc.LocalizeOrdinal("race/place", 13));
        });

        private static readonly List<string> Changes = new();
        private static Action<Language>? _onChange;

        [UnmanagedCallersOnly]
        public static int LocChanged(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.SetLanguage("en", persist: false);
            ulong version = loc.Version;
            _onChange = l => Changes.Add(l.Code + (ReferenceEquals(l, loc.CurrentLanguage) ? "" : "?"));
            loc.LanguageChanged += _onChange;
            loc.SetLanguage("de", persist: false);
            loc.SetLanguage("de", persist: false);
            r.Put("changes", string.Join(",", Changes));
            r.Put("current", loc.CurrentLanguage?.Code + " " + loc.CurrentLanguage?.NativeName + " " + (loc.Version > version));
        });

        // after the engine switched the language behind C#'s back: the frame's end raises the event
        [UnmanagedCallersOnly]
        public static int LocChangedAtFrameEnd(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            Services.EndFrame(0f);
            r.Put("changes", string.Join(",", Changes));
            loc.LanguageChanged -= _onChange;
            loc.SetLanguage("en", persist: false);
            r.Put("after_remove", string.Join(",", Changes));
            Changes.Clear();
        });

        [UnmanagedCallersOnly]
        public static int LocDevice(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.Initialize();
            string picked = loc.LanguageCode;
            loc.DeviceLanguageDetector = () => "de";
            string detected = loc.LanguageCode;
            loc.DeviceLanguageOverride = "en";
            string overridden = loc.LanguageCode;
            loc.DeviceLanguageOverride = null;
            string back = loc.LanguageCode;
            loc.SetLanguage("en", persist: false);
            loc.DeviceLanguageOverride = "de";
            r.Put("device", $"{picked} {detected} {overridden} {back} {loc.LanguageCode}");
            loc.DeviceLanguageOverride = null;
            loc.DeviceLanguageDetector = null;
        });

        [UnmanagedCallersOnly]
        public static int LocSteam(byte* utf8, int length) => Call(utf8, length, r =>
        {
            string api = "";
            Func<string?> detect = SteamLanguages.Detector(() => api);
            string empty = detect() ?? "null";
            string fallback = SteamLanguages.Detector(() => api, () => "fr")() ?? "null";
            api = "schinese";
            r.Put("steam", $"{SteamLanguages.ToLanguageCode("german")} {SteamLanguages.ToLanguageCode("latam")} [{SteamLanguages.ToLanguageCode("klingon")}] [{SteamLanguages.ToLanguageCode(null)}] [{empty}] {fallback} {detect()}");
        });

        [UnmanagedCallersOnly]
        public static int TextFormats(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            r.Put("direct", TextFormat.Number("de", 1234567L, "N0") + " " + TextFormat.Number("de", 2.675f, "0.00") + " " + TextFormat.Number("de", 2.675, "0.00"));
            loc.SetLanguage("de", persist: false);
            var when = new DateTime(1650, 3, 1, 8, 54, 0);
            r.Put("unsigned", loc.FormatNumber(16777217ul, "N0") + " " + TextFormat.Number("de", 9223372036854775809ul, "N0") + " " + TextFormat.Number("de", ulong.MaxValue));
            r.Put("terms", loc.Localize("fleet/rate", new LocalizationParameters().Set("f", 2.675f).Set("n", 16777217ul).Set("u", long.MaxValue)));
            r.Put("manager", loc.FormatNumber(1234567L, "N0") + " " + loc.FormatNumber(1.5) + " " + loc.FormatDate(when, "d. MMMM yyyy   HH:mm"));
            r.Put("offset", loc.FormatDate(new DateTimeOffset(when, TimeSpan.FromHours(2)), "g"));
            r.Put("refused", loc.FormatNumber(1.5, "C") + " " + loc.FormatDate(when, "D"));
            loc.SetLanguage("en", persist: false);
            r.Put("english", loc.FormatNumber(1234567L, "N0") + " " + loc.FormatDate(new DateTime(2026, 3, 1, 8, 54, 0), "g"));
            string code = loc.LanguageCode;
            for (int i = 0; i < 100; ++i) _ = loc.LanguageCode;
            var counted = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 100; ++i) _ = loc.LanguageCode;
            long read = counted.Bytes;  // the box Put takes would count itself
            r.Put("code_bytes", read);
            counted = ThreadAllocations.StartEmpty();
            read = counted.Bytes;
            r.Put("empty_bytes", read);
            r.Put("same_code", ReferenceEquals(code, loc.LanguageCode));
            counted = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 100; ++i) _ = loc.FormatNumber(1234567L + i, "N0");
            r.Put("number_bytes", counted.Bytes / 100);
            long start = System.Diagnostics.Stopwatch.GetTimestamp();
            for (int i = 0; i < 10000; ++i) _ = loc.FormatNumber(1234.5678 + i, "0.00");
            r.Put("ns_per_call", (System.Diagnostics.Stopwatch.GetTimestamp() - start) * 1e9 / System.Diagnostics.Stopwatch.Frequency / 10000);
        });

        [UnmanagedCallersOnly]
        public static int TextFormatsWithoutLanguage(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            r.Put("code", loc.LanguageCode);
            r.Put("plain", loc.FormatNumber(1234567L, "N0") + " " + loc.FormatNumber(1.5f) + " " + loc.FormatDate(new DateTime(1650, 3, 1, 8, 54, 0), "g"));
        });

        // The invariant row against .NET's own invariant text, byte for byte: parity measured on every platform that runs the suite.
        [UnmanagedCallersOnly]
        public static int TextFormatsMatchDotnet(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var inv = System.Globalization.CultureInfo.InvariantCulture;
            string[] formats = { "", "N0", "N2", "F0", "F2", "F20", "N", "0", "0.#", "0.0", "0.00", "#,##0.0", "+0;-0", "0;(0);zero", "#", "#.##", "00.00", "'x'0\\#", "#,##0,", "0.0%", "0.#;-0.#;nil", "G" };
            double[] doubles = { 0, -0.0, 0.5, 1.5, 2.5, 1.25, 0.25, 2.675, 0.125, -0.04, -0.4, 0.05, 0.1 + 0.2, 1e15, 1e16, 1e17, 1e-5, 123456789.125, -1234.5, 1e21, 1.234e-5, double.Epsilon, double.MaxValue, double.NaN, double.NegativeInfinity, 7, -7 };
            float[] floats = { 2.675f, 0.1f, 1.25f, 2.5f, -0.4f, 1e15f, 16777217f, 3.4e38f };
            ulong[] ulongs = { 16777217, 9223372036854775807, 9223372036854775808, ulong.MaxValue };
            long[] longs = { 0, -5, 7, 1234567, long.MinValue, long.MaxValue };
            int compared = 0;
            var differ = new List<string>();
            void Check(string engine, string dotnet, string what) { ++compared; if (engine != dotnet) differ.Add(what + " engine <" + engine + "> .NET <" + dotnet + ">"); }
            foreach (string f in formats)
            {
                foreach (double v in doubles) Check(TextFormat.Number(TextFormat.Invariant, v, f), v.ToString(f, inv), "double " + v.ToString("R", inv) + " [" + f + "]");
                foreach (float v in floats) Check(TextFormat.Number(TextFormat.Invariant, v, f), v.ToString(f, inv), "float " + v.ToString("R", inv) + " [" + f + "]");
                foreach (long v in longs) Check(TextFormat.Number(TextFormat.Invariant, v, f), v.ToString(f, inv), "long " + v + " [" + f + "]");
                foreach (ulong v in ulongs) Check(TextFormat.Number(TextFormat.Invariant, v, f), v.ToString(f, inv), "ulong " + v + " [" + f + "]");
            }
            var times = new[] { new DateTime(1650, 3, 1, 8, 54, 7), new DateTime(2026, 11, 22, 0, 30, 0), new DateTime(2000, 2, 29, 12, 5, 59) };
            foreach (string f in new[] { "d", "t", "g", "d MMM yyyy  HH:mm", "MMMM d, yyyy   HH:mm", "dddd, dd MMMM", "ddd MMM", "h:mm tt", "h:mm t", "y yy yyy yyyyy", "H/m/s", "'d' d \\d", "%d", "hh:mm:ss" })
                foreach (DateTime t in times) Check(TextFormat.Date(TextFormat.Invariant, t, f), t.ToString(f, inv), "date " + t.ToString("O", inv) + " [" + f + "]");
            r.Put("compared", compared);
            r.Put("differ", string.Join(" | ", differ));
        });

        [UnmanagedCallersOnly]
        public static int LocAssets(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.SetLanguage("en", persist: false);
            using var fontBind = new LocalizedAssetBinding(LocalizedAssetKind.Font, "asset/font");
            using var spriteBind = new LocalizedAssetBinding(LocalizedAssetKind.Sprite, "asset/sprite");
            using var audioBind = new LocalizedAssetBinding(LocalizedAssetKind.Audio, "asset/audio");
            using var videoBind = new LocalizedAssetBinding(LocalizedAssetKind.Video, "asset/video");
            r.Put("en_ok", $"{fontBind.Font != null} {spriteBind.Sprite != null} {audioBind.AudioClip != null} {videoBind.VideoPath}");
            string enFont = fontBind.Font?.Name ?? "";
            ulong enSprite = spriteBind.Sprite?.Id ?? 0;
            ulong enAudio = audioBind.AudioClip?.Asset.id ?? 0;

            loc.SetLanguage("de", persist: false);
            r.Put("de_ok", $"{fontBind.Font != null && fontBind.Font.Name != enFont} {spriteBind.Sprite != null && spriteBind.Sprite.Id != enSprite} {audioBind.AudioClip != null && audioBind.AudioClip.Asset.id != enAudio} {videoBind.VideoPath}");

            // Fallback on absent sprite and wrong-type font in de -> falls back to en
            bool fbSpriteOk = loc.TryResolveAsset("asset/broken_sprite", LocalizedAssetKind.Sprite, out var fbSprite);
            bool fbFontOk = loc.TryResolveAsset("asset/wrong_font", LocalizedAssetKind.Font, out var fbFont);
            r.Put("fallbacks", $"{fbSpriteOk && fbSprite.Fallback} {fbSprite.Asset.id == enSprite} {fbFontOk && fbFont.Fallback}");

            // Document markup resolution on the live project asset store
            var doc = new Jage.UI.Document(300, 200);
            doc.Load("<UI><Label name=\"t\" loc=\"menu/title\" loc-font=\"asset/font\" loc-audio=\"asset/audio\" loc-video=\"asset/video\"/><Image name=\"i\" loc-sprite=\"asset/sprite\"/></UI>");
            doc.Update();
            var lbl = doc.Root.Find<Jage.UI.Label>("t");
            var img = doc.Root.Find<Jage.UI.Image>("i");
            r.Put("doc_de", $"{lbl?.Text} | {lbl?.GetAttribute("data-loc-audio")} | {lbl?.GetAttribute("data-loc-video")} | {!string.IsNullOrEmpty(img?.GetAttribute("src"))}");

            // Empty terms clear held values with zero stale values
            fontBind.Term = "";
            spriteBind.Term = "";
            audioBind.Term = "";
            videoBind.Term = "";
            r.Put("empty_ok", $"{fontBind.Font == null} {spriteBind.Sprite == null} {audioBind.AudioClip == null} {string.IsNullOrEmpty(videoBind.VideoPath)}");
            lbl?.SetAttribute("loc-font", "");
            lbl?.SetAttribute("loc-audio", "");
            lbl?.SetAttribute("loc-video", "");
            img?.SetAttribute("loc-sprite", "");
            doc.Update();
            r.Put("doc_empty", $"{string.IsNullOrEmpty(lbl?.GetAttribute("data-loc-audio"))} {string.IsNullOrEmpty(lbl?.GetAttribute("data-loc-video"))} {string.IsNullOrEmpty(img?.GetAttribute("src"))}");
            doc.Destroy();
        });

        [UnmanagedCallersOnly]
        public static int LocAssetsReload(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            bool reloaded = loc.ReloadSources();
            bool ok = loc.TryResolveVideo("asset/video", out var videoPath);
            r.Put("reloaded", $"{reloaded} {ok} {videoPath}");
        });

        [UnmanagedCallersOnly]
        public static int LocFontWarm(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var d = new Jage.UI.Document(16, 16);
            d.Load("<UI><Label text=\"x\"/></UI>");
            d.Update();
            d.Destroy();
            r.Put("ok", "1");
        });

        [UnmanagedCallersOnly]
        public static int LocFontAsyncOnFrame(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var loc = LocalizationManager.Current;
            loc.SetLanguage("en", persist: false);
            int changed = 0;
            using var fontBind = new LocalizedAssetBinding(LocalizedAssetKind.Font, "asset/font");
            fontBind.Changed += _ => ++changed;
            bool enPending = fontBind.Font == null;

            // Pump EndFrame until the background font job delivers en.ttf.
            var deadline = DateTime.UtcNow.AddSeconds(10);
            while (fontBind.Font == null && DateTime.UtcNow < deadline)
            {
                Services.EndFrame(0.016f);
                System.Threading.Thread.Sleep(2);
            }
            string enName = fontBind.Font?.Name ?? "";
            int changedAfterEn = changed;

            // Change to cold de.ttf on the frame thread: old en font stays active, TryResolveFont is non-blocking.
            loc.SetLanguage("de", persist: false);
            bool keptOldFont = fontBind.Font != null && fontBind.Font.Name == enName;
            int changedImmediateDe = changed;
            bool tryImmediate = loc.TryResolveFont("asset/font", out var immediateFont);
            immediateFont?.Dispose();

            // Pump EndFrame until de.ttf arrives and Changed fires.
            deadline = DateTime.UtcNow.AddSeconds(10);
            while (changed <= changedAfterEn && DateTime.UtcNow < deadline)
            {
                Services.EndFrame(0.016f);
                System.Threading.Thread.Sleep(2);
            }
            string deName = fontBind.Font?.Name ?? "";
            bool tryReady = loc.TryResolveFont("asset/font", out var readyFont);
            string readyName = readyFont?.Name ?? "";
            readyFont?.Dispose();

            r.Put("en_pending", $"{enPending} {!string.IsNullOrEmpty(enName)} {changedAfterEn}");
            r.Put("de_pending", $"{keptOldFont} {changedImmediateDe == changedAfterEn} {!tryImmediate && immediateFont == null}");
            r.Put("de_ready", $"{!string.IsNullOrEmpty(deName) && deName != enName} {changed == changedAfterEn + 1} {tryReady && readyName == deName}");
        });
    }
}
