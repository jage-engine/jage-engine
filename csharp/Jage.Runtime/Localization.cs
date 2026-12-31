// source: own, manual 22 "Localisation"
using System;
using System.Threading;
using System.Buffers.Binary;
using System.Collections.Generic;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;

namespace Jage
{
    /// <summary>Typed asset target resolved from a LocalizedAsset term (manual 12, 13).</summary>
    public enum LocalizedAssetKind : uint
    {
        Font = 0,
        Sprite = 1,
        Audio = 2,
        Video = 3,
    }

    /// <summary>Resolved asset-store reference of a LocalizedAsset term.</summary>
    public readonly struct LocalizedAssetResult
    {
        public AssetRef Asset { get; }
        public string Value { get; }
        public bool Fallback { get; }
        public bool Valid => Asset.id != 0 || !string.IsNullOrEmpty(Value);
        public LocalizedAssetResult(AssetRef asset, string value, bool fallback) { Asset = asset; Value = value ?? ""; Fallback = fallback; }
    }

    /// <summary>A language of the project's localisation.</summary>
    public sealed class Language
    {
        public string Code { get; }
        public string Name { get; }
        public string NativeName { get; }
        /// <summary>the manager lists and finds the enabled languages only</summary>
        public bool Enabled => true;
        internal Language(string code, string name, string nativeName) { Code = code; Name = name; NativeName = nativeName; }
    }

    /// <summary>The values of a term's placeholders by name ({gold}, {#count}); a name it does not supply stays in the text as written.</summary>
    public interface ILocalizationParameterSource
    {
        bool TryGetParameter(string name, out object? value);
    }

    /// <summary>Placeholder values by name, kept typed: a number reaches the engine without boxing.</summary>
    public sealed class LocalizationParameters : ILocalizationParameterSource
    {
        internal struct Entry
        {
            public string Name;
            public byte Kind;  // 0 integer, 1 double, 2 text, 3 float
            public long Integer;
            public double Number;
            public string? Text;
        }

        private Entry[] _entries = new Entry[4];
        public int Count { get; private set; }

        public LocalizationParameters Set(string name, long value) => Put(name, new Entry { Name = name, Kind = 0, Integer = value });
        public LocalizationParameters Set(string name, double value) => Put(name, new Entry { Name = name, Kind = 1, Number = value });
        public LocalizationParameters Set(string name, float value) => Put(name, new Entry { Name = name, Kind = 3, Number = value });
        public LocalizationParameters Set(string name, ulong value) => value <= long.MaxValue ? Set(name, (long)value) : Set(name, (double)value);
        public LocalizationParameters Set(string name, string? value) => value == null ? Remove(name) : Put(name, new Entry { Name = name, Kind = 2, Text = value });

        /// <summary>a value of another type is a number when it is one, else its text; null removes the name</summary>
        public LocalizationParameters Set(string name, object? value) => value switch
        {
            null => Remove(name),
            string s => Set(name, s),
            sbyte or byte or short or ushort or int or uint or long => Set(name, Convert.ToInt64(value, System.Globalization.CultureInfo.InvariantCulture)),
            ulong u => Set(name, u),
            float f => Set(name, f),
            double or decimal => Set(name, Convert.ToDouble(value, System.Globalization.CultureInfo.InvariantCulture)),
            _ => Set(name, Convert.ToString(value, System.Globalization.CultureInfo.InvariantCulture)),
        };

        public LocalizationParameters Remove(string name)
        {
            int i = IndexOf(name);
            if (i < 0) return this;
            Array.Copy(_entries, i + 1, _entries, i, Count - i - 1);
            _entries[--Count] = default;
            return this;
        }

        public void Clear()
        {
            Array.Clear(_entries, 0, Count);
            Count = 0;
        }

        public bool TryGetParameter(string name, out object? value)
        {
            int i = IndexOf(name);
            if (i < 0) { value = null; return false; }
            ref Entry e = ref _entries[i];
            value = e.Kind switch { 0 => e.Integer, 1 => e.Number, 3 => (float)e.Number, _ => e.Text };
            return true;
        }

        internal ReadOnlySpan<Entry> Entries => new(_entries, 0, Count);

        private int IndexOf(string name)
        {
            for (int i = 0; i < Count; ++i) if (string.Equals(_entries[i].Name, name, StringComparison.Ordinal)) return i;
            return -1;
        }

        private LocalizationParameters Put(string name, Entry entry)
        {
            int i = IndexOf(name);
            if (i >= 0) { _entries[i] = entry; return this; }
            if (Count == _entries.Length) Array.Resize(ref _entries, Count * 2);
            _entries[Count++] = entry;
            return this;
        }
    }

    /// <summary>Steam's API language names ("german", "schinese") and the project's language codes (chapter 12, language.hpp).</summary>
    public static unsafe class SteamLanguages
    {
        public static string ToLanguageCode(string? apiLanguage)
        {
            if (string.IsNullOrEmpty(apiLanguage) || !Engine.Attached) return "";
            return NativeText.ReadKeyed(apiLanguage, Engine.Api->loc_steam_language_snapshot) ?? "";
        }

        /// <summary>a device language detector: the language Steam runs the game in, else the fallback's answer, else empty</summary>
        public static Func<string?> Detector([CalledPerEvent] Func<string?> apiLanguage, [CalledPerEvent] Func<string?>? fallback = null) => () =>
        {
            string code = ToLanguageCode(apiLanguage());
            return code.Length > 0 || fallback == null ? code : fallback();
        };
    }

    /// <summary>Numbers and Gregorian dates per language in .NET's format strings (chapter 12, "Number and date formats"). language: a code as the localisation uses it, "" the language in effect, Invariant the invariant form. A format the engine does not carry is reported once by the engine and written in the general form ("" for a number, "g" for a date); nothing throws.</summary>
    public static unsafe class TextFormat
    {
        public const string Invariant = "und";
        private const uint Refused = 0xFFFFFFFF;
        private const int Inline = 256;
        private const int Signed = 0, Unsigned = 1, Double = 2, Single = 3, Moment = 4;

        public static string Number(string language, long value, string format = "") => Format(language, format, Signed, value, 0, 0, default);
        public static string Number(string language, ulong value, string format = "") => Format(language, format, Unsigned, unchecked((long)value), 0, 0, default);
        public static string Number(string language, double value, string format = "") => Format(language, format, Double, 0, value, 0, default);
        public static string Number(string language, float value, string format = "") => Format(language, format, Single, 0, 0, value, default);
        public static string Date(string language, DateTime when, string format) => Format(language, format, Moment, 0, 0, 0, when);
        /// <summary>the clock time of the offset</summary>
        public static string Date(string language, DateTimeOffset when, string format) => Format(language, format, Moment, 0, 0, 0, when.DateTime);

        private static string Format(string? language, string? format, int kind, long integer, double number, float single, DateTime when)
        {
            if (!Engine.Attached) return Unattached(format, kind, integer, number, single, when);
            byte* inline = stackalloc byte[Inline];
            uint n;
            using (var l = new Utf8(language, stackalloc byte[64]))
            using (var f = new Utf8(format, stackalloc byte[128]))
            {
                n = Call(kind, l.Ptr, l.Length, f.Ptr, f.Length, integer, number, single, when, inline, Inline);
                if (n == Refused) return Format(language, kind == Moment ? "g" : "", kind, integer, number, single, when);
                if (n == Refused - 1) return when.ToString("O", System.Globalization.CultureInfo.InvariantCulture);
                if (n <= Inline) return Encoding.UTF8.GetString(inline, (int)n);
                byte[] rented = System.Buffers.ArrayPool<byte>.Shared.Rent((int)n);
                try
                {
                    fixed (byte* p = rented) n = Call(kind, l.Ptr, l.Length, f.Ptr, f.Length, integer, number, single, when, p, (uint)rented.Length);
                    return Encoding.UTF8.GetString(rented, 0, (int)n);
                }
                finally { System.Buffers.ArrayPool<byte>.Shared.Return(rented); }
            }
        }

        private static uint Call(int kind, byte* language, uint languageLength, byte* format, uint formatLength, long integer, double number, float single, DateTime when, byte* output, uint capacity) => kind switch
        {
            Signed => Engine.Api->text_format_integer(language, languageLength, integer, format, formatLength, output, capacity),
            Unsigned => Engine.Api->text_format_unsigned(language, languageLength, unchecked((ulong)integer), format, formatLength, output, capacity),
            Double => Engine.Api->text_format_double(language, languageLength, number, format, formatLength, output, capacity),
            Single => Engine.Api->text_format_single(language, languageLength, single, format, formatLength, output, capacity),
            _ => Engine.Api->text_format_date(language, languageLength, when.Year, (uint)when.Month, (uint)when.Day, (uint)when.Hour, (uint)when.Minute, (uint)when.Second, format, formatLength, output, capacity),
        };

        // without an engine: .NET's own invariant text
        private static string Unattached(string? format, int kind, long integer, double number, float single, DateTime when)
        {
            var invariant = System.Globalization.CultureInfo.InvariantCulture;
            IFormattable value = kind switch { Signed => integer, Unsigned => unchecked((ulong)integer), Double => number, Single => single, _ => when };
            try { return value.ToString(format, invariant); }
            catch (FormatException) { return value.ToString(kind == Moment ? "g" : null, invariant); }
        }
    }

    public enum LanguageTableLoadStatus : byte { Invalid = 0, Pending = 1, Ready = 2, Failed = 3, Cancelled = 4 }

    /// <summary>An off-frame single-language table load started by LocalizationManager.LoadLanguageTableAsync.</summary>
    public sealed unsafe class LanguageTableLoad : IDisposable
    {
        private ulong _handle;
        private LanguageTableLoadStatus _status;
        private string _error = "";

        public string LanguageCode { get; }

        internal LanguageTableLoad(string languageCode, ulong handle, string error = "")
        {
            LanguageCode = languageCode ?? "";
            _handle = handle;
            _error = error ?? "";
            _status = handle != 0 ? LanguageTableLoadStatus.Pending : LanguageTableLoadStatus.Invalid;
        }

        public LanguageTableLoadStatus Status
        {
            get
            {
                if (_status != LanguageTableLoadStatus.Pending || _handle == 0 || !Engine.Attached) return _status;
                Span<byte> err = stackalloc byte[256];
                uint raw;
                fixed (byte* p = err) raw = Engine.Api->loc_load_table_status(_handle, p, (uint)err.Length);
                var next = raw <= (uint)LanguageTableLoadStatus.Cancelled ? (LanguageTableLoadStatus)raw : LanguageTableLoadStatus.Invalid;
                if (next != LanguageTableLoadStatus.Pending)
                {
                    _status = next;
                    int len = err.IndexOf((byte)0);
                    if (len > 0) _error = Encoding.UTF8.GetString(err.Slice(0, len));
                    if (next == LanguageTableLoadStatus.Ready) LocalizationManager.Current.NotifyIfChanged();
                }
                return _status;
            }
        }

        public bool IsDone => Status != LanguageTableLoadStatus.Pending;
        public bool Succeeded => Status == LanguageTableLoadStatus.Ready;
        public string Error { get { _ = Status; return _error; } }

        public bool Cancel()
        {
            if (_handle == 0 || _status != LanguageTableLoadStatus.Pending || !Engine.Attached) return false;
            bool ok = Engine.Api->loc_load_table_cancel(_handle) != 0;
            if (ok) _status = LanguageTableLoadStatus.Cancelled;
            return ok;
        }

        public void Dispose()
        {
            if (_handle != 0 && Engine.Attached) Engine.Api->loc_load_table_release(_handle);
            _handle = 0;
            if (_status == LanguageTableLoadStatus.Pending) _status = LanguageTableLoadStatus.Cancelled;
        }
    }

    /// <summary>The project's localisation (chapter 12): its sources under &lt;project&gt;/localization, the current language and the terms' texts.</summary>
    public sealed unsafe class LocalizationManager
    {
        public static LocalizationManager Current { get; } = new();
        private LocalizationManager() { }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            Current._languageChanged = GameHandlers.Drop(Current._languageChanged, owner);
            Current._deviceDetector = GameHandlers.Drop(Current._deviceDetector, owner);
        }

        /// <summary>Moves with every language switch and every load of the sources: a cache of texts is valid while it stands.</summary>
        public ulong Version => Engine.Attached ? Engine.Api->loc_version() : 0;

        /// <summary>Raised after the language changed (a switch, a new pick, a load of the sources): by SetLanguage at once, else at the frame's end.</summary>
        [CalledPerEvent] public event Action<Language>? LanguageChanged
        {
            add { Watch(); _languageChanged += value; }
            remove => _languageChanged -= value;
        }
        private Action<Language>? _languageChanged;
        private bool _watching;
        private ulong _seenVersion;

        /// <summary>The language in effect, null without a source.</summary>
        public Language? CurrentLanguage
        {
            get
            {
                ulong version = Version;
                var held = Volatile.Read(ref _current);
                if (held == null || held.Version != version) Volatile.Write(ref _current, held = new Cached<Language?>(version, FindLanguage(LanguageCode)));
                return held.Value;
            }
        }
        private Cached<Language?>? _current;

        // a value with the Version it was read at, published as one reference: a reader on any thread sees both or neither
        private sealed record Cached<T>(ulong Version, T Value);

        /// <summary>A {#name} placeholder's number picks the plural form before the term's last integer parameter.</summary>
        public bool PluralMarkerPriority
        {
            get => Engine.Attached && Engine.Api->loc_plural_marker_priority(-1) != 0;
            set { if (Engine.Attached) Engine.Api->loc_plural_marker_priority(value ? 1 : 0); }
        }

        /// <summary>The device language: the override when it is set, else the detector's answer; read when either is set and at Initialize. The language is picked again with it while the player has chosen none (no saved choice, no SetLanguage).</summary>
        public string? DeviceLanguageOverride
        {
            get => _deviceOverride;
            set { _deviceOverride = value; PublishDeviceLanguage(); }
        }
        public Func<string?>? DeviceLanguageDetector
        {
            get => _deviceDetector;
            [param: CalledPerEvent] set { _deviceDetector = value; PublishDeviceLanguage(); }
        }
        private string? _deviceOverride;
        private Func<string?>? _deviceDetector;

        /// <summary>the names of the project's localisation sources Sources, Languages and LanguageCode are read again only when Version moves: the same instances in between, 0 bytes a call, on any thread</summary>
        public IReadOnlyList<string> Sources
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<string>();
                ulong version = Version;
                var held = Volatile.Read(ref _sources);
                if (held == null || held.Version != version)
                    Volatile.Write(ref _sources, held = new Cached<IReadOnlyList<string>>(version,
                        Array.AsReadOnly(NativeText.Read(Engine.Api->loc_sources_snapshot).Split('\n', StringSplitOptions.RemoveEmptyEntries))));
                return held.Value;
            }
        }
        private Cached<IReadOnlyList<string>>? _sources;

        public IReadOnlyList<Language> Languages
        {
            get
            {
                if (!Engine.Attached) return Array.Empty<Language>();
                ulong version = Version;
                var held = Volatile.Read(ref _languages);
                if (held != null && held.Version == version) return held.Value;
                var all = new List<Language>();
                foreach (var line in NativeText.Read(Engine.Api->loc_languages_snapshot).Split('\n', StringSplitOptions.RemoveEmptyEntries))
                {
                    using var doc = JsonDocument.Parse(line);
                    var r = doc.RootElement;
                    all.Add(new Language(r.GetProperty("code").GetString() ?? "", r.GetProperty("name").GetString() ?? "", r.GetProperty("native").GetString() ?? ""));
                }
                Volatile.Write(ref _languages, held = new Cached<IReadOnlyList<Language>>(version, all.AsReadOnly()));
                return held.Value;
            }
        }
        private Cached<IReadOnlyList<Language>>? _languages;

        public string LanguageCode
        {
            get
            {
                if (!Engine.Attached) return "";
                ulong version = Version;
                var held = Volatile.Read(ref _code);
                if (held == null || held.Version != version) Volatile.Write(ref _code, held = new Cached<string>(version, NativeText.Read(Engine.Api->loc_language_snapshot)));
                return held.Value;
            }
        }
        private Cached<string>? _code;

        /// <summary>A number or date in the language in effect (TextFormat); the invariant form without localisation.</summary>
        public string FormatNumber(long value, string format = "") => TextFormat.Number("", value, format);
        public string FormatNumber(ulong value, string format = "") => TextFormat.Number("", value, format);
        public string FormatNumber(double value, string format = "") => TextFormat.Number("", value, format);
        public string FormatNumber(float value, string format = "") => TextFormat.Number("", value, format);
        public string FormatDate(DateTime when, string format) => TextFormat.Date("", when, format);
        public string FormatDate(DateTimeOffset when, string format) => TextFormat.Date("", when, format);

        /// <summary>a language by code or name, null when no source has it</summary>
        public Language? FindLanguage(string codeOrName)
        {
            foreach (var l in Languages)
                if (string.Equals(l.Code, codeOrName, StringComparison.OrdinalIgnoreCase) || string.Equals(l.Name, codeOrName, StringComparison.OrdinalIgnoreCase)) return l;
            return null;
        }

        /// <summary>Starts loading and replacing one language table off the frame while the current language remains usable.</summary>
        public LanguageTableLoad LoadLanguageTableAsync(string languageCode, string? sourceName = null, string? relativePath = null)
        {
            if (!Engine.Attached) return new LanguageTableLoad(languageCode ?? "", 0, "engine is not attached");
            if (string.IsNullOrEmpty(languageCode)) return new LanguageTableLoad("", 0, "empty language code");
            using var c = new Utf8(languageCode, stackalloc byte[64]);
            using var s = new Utf8(sourceName ?? "", stackalloc byte[64]);
            using var p = new Utf8(relativePath ?? "", stackalloc byte[256]);
            ulong handle = Engine.Api->loc_load_table(c.Ptr, c.Length, s.Ptr, s.Length, p.Ptr, p.Length);
            return new LanguageTableLoad(languageCode, handle);
        }

        internal void NotifyIfChanged() => RaiseIfChanged();

        /// <summary>persist: the choice stays in the preferences for the next start</summary>
        public bool SetLanguage(string codeOrName, bool persist = true)
        {
            if (!Engine.Attached) return false;
            bool known;
            using (var c = new Utf8(codeOrName, stackalloc byte[64])) known = Engine.Api->loc_set_language(c.Ptr, c.Length, persist ? 1 : 0) != 0;
            RaiseIfChanged();
            return known;
        }

        /// <summary>picks the language again: the saved choice given, else the player's preference, the device language, the first enabled one</summary>
        public void Initialize(string? savedLanguage = null)
        {
            if (!Engine.Attached) return;
            PublishDeviceLanguage();
            using (var s = new Utf8(savedLanguage ?? "", stackalloc byte[64])) Engine.Api->loc_initialize(s.Ptr, s.Length);
            RaiseIfChanged();
        }

        public bool HasTerm(string term) => TryLocalize(term, out _);

        public bool TryLocalize(string term, out string text)
        {
            text = "";
            if (!Engine.Attached) return false;
            string? value = NativeText.ReadKeyed(term, Engine.Api->loc_localize_snapshot);
            text = value ?? "";
            return value != null;
        }

        public string Localize(string term) => TryLocalize(term, out var text) ? text : term;

        /// <summary>The term's text with its placeholders filled; the plural form by the parameters' count (PluralMarkerPriority).</summary>
        public string Localize(string term, ILocalizationParameterSource? parameters) => TryLocalize(term, parameters, out var text) ? text : term;
        public bool TryLocalize(string term, ILocalizationParameterSource? parameters, out string text) => TryLocalizeWith(term, parameters, 0, 0, out text);

        /// <summary>The plural or ordinal form for count; without parameters {count} and {0} are the count.</summary>
        public string LocalizePlural(string term, long count, ILocalizationParameterSource? parameters = null) => TryLocalizeWith(term, parameters, 1, count, out var text) ? text : term;
        public string LocalizeOrdinal(string term, long count, ILocalizationParameterSource? parameters = null) => TryLocalizeWith(term, parameters, 2, count, out var text) ? text : term;

        /// <summary>Reloads the project's localisation sources from disk or mount and raises LanguageChanged if Version moved.</summary>
        public bool ReloadSources()
        {
            if (!Engine.Attached) return false;
            bool ok = Engine.Api->loc_reload_sources() != 0;
            RaiseIfChanged();
            return ok;
        }

        /// <summary>Resolves a LocalizedAsset term through the asset store for the requested kind, following language fallbacks and emitting diagnostics on absent or wrong-type assets.</summary>
        public bool TryResolveAsset(string? term, LocalizedAssetKind kind, out LocalizedAssetResult result)
        {
            result = default;
            if (!Engine.Attached || string.IsNullOrEmpty(term)) return false;
            ulong assetId = 0;
            uint flags = 0;
            byte* data = null;
            uint n;
            using (var k = new Utf8(term, stackalloc byte[128]))
                n = Engine.Api->loc_resolve_asset_snapshot(k.Ptr, k.Length, (uint)kind, &assetId, &flags, &data);
            string? value = NativeText.Take(data, n);
            if (n == uint.MaxValue || value == null) return false;
            result = new LocalizedAssetResult(new AssetRef { id = assetId }, value, (flags & 1u) != 0);
            return true;
        }

        public bool TryResolveAsset(LocalizedAsset term, LocalizedAssetKind kind, out LocalizedAssetResult result)
        {
            string? key = EngineMemory.Text(term);
            return TryResolveAsset(key, kind, out result);
        }

#if JAGE_ENGINE_SERVICES
        internal bool TryResolveFontNonBlocking(string? term, out LocalizedAssetResult result, out uint face, out bool pending)
        {
            result = default;
            face = 0;
            pending = false;
            if (!Engine.Attached || string.IsNullOrEmpty(term)) return false;
            ulong assetId = 0;
            uint flags = 0;
            byte* data = null;
            uint n;
            using (var k = new Utf8(term, stackalloc byte[128]))
                n = Engine.Api->loc_resolve_asset_snapshot(k.Ptr, k.Length, (uint)LocalizedAssetKind.Font | 0x100u, &assetId, &flags, &data);
            if ((flags & 4u) != 0)
            {
                if (data != null) _ = NativeText.Take(data, 0);
                pending = true;
                return false;
            }
            string? value = NativeText.Take(data, n);
            if (n == uint.MaxValue || value == null) return false;
            face = flags >> 8;
            result = new LocalizedAssetResult(new AssetRef { id = assetId }, value, (flags & 1u) != 0);
            return true;
        }

        /// <summary>Resolves a localised font term without blocking the frame thread; returns false while an off-frame load is pending. Caller owns Dispose on the returned Font.</summary>
        public bool TryResolveFont(string? term, out Jage.UI.Font? font)
        {
            font = null;
            if (!TryResolveFontNonBlocking(term, out var r, out uint face, out _)) return false;
            if (face == 0) return false;
            font = Jage.UI.Font.AdoptFace(r.Value, face);
            return font != null;
        }

        public bool TryResolveFont(LocalizedAsset term, out Jage.UI.Font? font) => TryResolveFont(EngineMemory.Text(term), out font);

        /// <summary>Resolves a localised sprite term through the asset store.</summary>
        public bool TryResolveSprite(string? term, out Jage.Rendering.Sprite? sprite)
        {
            sprite = null;
            if (!TryResolveAsset(term, LocalizedAssetKind.Sprite, out var r) || r.Asset.id == 0) return false;
            sprite = Jage.Rendering.Sprite.Of(r.Asset.id);
            return sprite != null;
        }

        public bool TryResolveSprite(LocalizedAsset term, out Jage.Rendering.Sprite? sprite) => TryResolveSprite(EngineMemory.Text(term), out sprite);

        /// <summary>Resolves a localised audio clip term through the asset store; caller owns Release on the returned AudioClip.</summary>
        public bool TryResolveAudioClip(string? term, out Jage.Audio.AudioClip? clip)
        {
            clip = null;
            if (!TryResolveAsset(term, LocalizedAssetKind.Audio, out var r) || r.Asset.id == 0) return false;
            clip = Jage.Audio.AudioClip.Load(r.Asset);
            return clip != null;
        }

        public bool TryResolveAudioClip(LocalizedAsset term, out Jage.Audio.AudioClip? clip) => TryResolveAudioClip(EngineMemory.Text(term), out clip);

        /// <summary>Resolves a localised video term through the asset store or loose data root.</summary>
        public bool TryResolveVideo(string? term, out string videoPath)
        {
            videoPath = "";
            if (!TryResolveAsset(term, LocalizedAssetKind.Video, out var r) || string.IsNullOrEmpty(r.Value)) return false;
            videoPath = r.Value;
            return true;
        }

        public bool TryResolveVideo(LocalizedAsset term, out string videoPath) => TryResolveVideo(EngineMemory.Text(term), out videoPath);
#endif

        /// <summary>The parameter names the term's texts reference in the current language, in order; empty when no source defines it.</summary>
        public IReadOnlyList<string> ParameterNames(string term) => Names(term) ?? Array.Empty<string>();

        [ThreadStatic] private static byte[]? _records;
        private readonly Dictionary<string, string[]?> _names = new(StringComparer.Ordinal);
        private ulong _namesVersion;

        private bool TryLocalizeWith(string term, ILocalizationParameterSource? parameters, uint mode, long count, out string text)
        {
            text = "";
            if (!Engine.Attached) return false;
            int length = 0;
            if (parameters is LocalizationParameters own)
                foreach (ref readonly LocalizationParameters.Entry e in own.Entries) Record(ref length, e.Name, e.Kind, e.Integer, e.Number, e.Text);
            else if (parameters != null)
            {
                string[]? names = Names(term);
                if (names == null) return false;
                foreach (string name in names)
                    if (parameters.TryGetParameter(name, out object? value) && value != null) RecordValue(ref length, name, value);
            }
            byte* data = null;
            uint n;
            using (var k = new Utf8(term, stackalloc byte[128]))
            fixed (byte* p = _records) n = Engine.Api->loc_localize_with_snapshot(k.Ptr, k.Length, p, (uint)length, mode, count, &data);
            text = NativeText.Take(data, n);
            return n != uint.MaxValue;
        }

        private string[]? Names(string term)
        {
            if (!Engine.Attached) return null;
            ulong version = Version;
            lock (_names)
            {
                if (_namesVersion != version) { _names.Clear(); _namesVersion = version; }
                if (_names.TryGetValue(term, out string[]? cached)) return cached;
            }
            string? lines = NativeText.ReadKeyed(term, Engine.Api->loc_parameter_names_snapshot);
            string[]? names = lines?.Split('\n', StringSplitOptions.RemoveEmptyEntries);
            lock (_names) _names[term] = names;
            return names;
        }

        private static void RecordValue(ref int length, string name, object value)
        {
            switch (value)
            {
                case string s: Record(ref length, name, 2, 0, 0, s); break;
                case sbyte or byte or short or ushort or int or uint or long: Record(ref length, name, 0, Convert.ToInt64(value, System.Globalization.CultureInfo.InvariantCulture), 0, null); break;
                case ulong u when u <= long.MaxValue: Record(ref length, name, 0, (long)u, 0, null); break;
                case float f: Record(ref length, name, 3, 0, f, null); break;
                case ulong or double or decimal: Record(ref length, name, 1, 0, Convert.ToDouble(value, System.Globalization.CultureInfo.InvariantCulture), null); break;
                default: Record(ref length, name, 2, 0, 0, Convert.ToString(value, System.Globalization.CultureInfo.InvariantCulture) ?? ""); break;
            }
        }

        // one record of loc_localize_with (abi.h): kind, name length, name, then 8 value bytes or the text's length and bytes
        private static void Record(ref int length, string name, byte kind, long integer, double number, string? text)
        {
            int nameBytes = Encoding.UTF8.GetByteCount(name), textBytes = kind == 2 ? Encoding.UTF8.GetByteCount(text ?? "") : 0;
            int need = length + 1 + 4 + nameBytes + (kind == 2 ? 4 + textBytes : 8);
            if (_records == null || _records.Length < need) Array.Resize(ref _records, Math.Max(need, Math.Max(256, (_records?.Length ?? 0) * 2)));
            Span<byte> b = _records.AsSpan(length);
            b[0] = kind;
            BinaryPrimitives.WriteUInt32LittleEndian(b.Slice(1), (uint)nameBytes);
            Encoding.UTF8.GetBytes(name, b.Slice(5));
            Span<byte> v = b.Slice(5 + nameBytes);
            if (kind == 0) BinaryPrimitives.WriteInt64LittleEndian(v, integer);
            else if (kind != 2) BinaryPrimitives.WriteDoubleLittleEndian(v, number);
            else
            {
                BinaryPrimitives.WriteUInt32LittleEndian(v, (uint)textBytes);
                Encoding.UTF8.GetBytes(text ?? "", v.Slice(4));
            }
            length = need;
        }

        private void PublishDeviceLanguage()
        {
            if (!Engine.Attached) return;
            string? code;
            if (!string.IsNullOrEmpty(_deviceOverride)) code = _deviceOverride;
            else if (_deviceDetector is { } detector)
            {
                using var _ = GameHandlers.Scope(detector);
                code = detector();
            }
            else code = null;
            using (var c = new Utf8(code ?? "", stackalloc byte[64])) Engine.Api->loc_set_device_language(c.Ptr, c.Length);
            RaiseIfChanged();
        }

        private void Watch()
        {
            if (_watching) return;
            _watching = true;
            _seenVersion = Version;
            Services.FrameEnded += _ => RaiseIfChanged();
        }

        private void RaiseIfChanged()
        {
            if (!_watching) return;
            ulong version = Version;
            if (version == _seenVersion) return;
            _seenVersion = version;
            Language? language = CurrentLanguage;
            if (language == null || _languageChanged == null) return;
            foreach (Delegate handler in _languageChanged.GetInvocationList())
            {
                try
                {
                    using var _ = GameHandlers.Scope(handler);
                    ((Action<Language>)handler)(language);
                }
                catch (Exception e) { Log.Error("managed", $"a LanguageChanged handler threw: {e}"); }
            }
        }
    }

#if JAGE_ENGINE_SERVICES
    /// <summary>Binds a LocalizedAsset term to a typed runtime asset (font, sprite, audio clip or video), releasing replaced resources on language or source changes and clearing without stale values on empty terms.</summary>
    public sealed class LocalizedAssetBinding : IDisposable
    {
        private string _term = "";
        private ulong _heldAssetId;
        private string _heldValue = "";
        private bool _disposed;
        private bool _pendingFont;
        private readonly Action<Language> _onChanged;
        private readonly Action<float> _onFrame;

        public LocalizedAssetKind Kind { get; }
        public Jage.UI.Font? Font { get; private set; }
        public Jage.Rendering.Sprite? Sprite { get; private set; }
        public Jage.Audio.AudioClip? AudioClip { get; private set; }
        public string VideoPath { get; private set; } = "";
        [CalledPerEvent] public event Action<LocalizedAssetBinding>? Changed;

        public LocalizedAssetBinding(LocalizedAssetKind kind, string? term = null)
        {
            Kind = kind;
            _onChanged = _ => Refresh();
            _onFrame = _ => { if (_pendingFont) Refresh(); };
            LocalizationManager.Current.LanguageChanged += _onChanged;
            if (!string.IsNullOrEmpty(term)) Term = term;
        }

        private void StartPendingFont()
        {
            if (_pendingFont || _disposed) return;
            _pendingFont = true;
            Services.FrameEnded += _onFrame;
        }

        private void StopPendingFont()
        {
            if (!_pendingFont) return;
            _pendingFont = false;
            Services.FrameEnded -= _onFrame;
        }

        public LocalizedAssetBinding(LocalizedAssetKind kind, LocalizedAsset term) : this(kind, EngineMemory.Text(term)) { }

        public string Term
        {
            get => _term;
            set
            {
                string next = value ?? "";
                if (_disposed) return;
                _term = next;
                Refresh();
            }
        }

        public void SetTerm(LocalizedAsset term) => Term = EngineMemory.Text(term) ?? "";

        public void Refresh()
        {
            if (_disposed) return;
            var loc = LocalizationManager.Current;
            if (string.IsNullOrEmpty(_term))
            {
                StopPendingFont();
                ClearHeld();
                Changed?.Invoke(this);
                return;
            }
            if (Kind == LocalizedAssetKind.Font)
            {
                bool ok = loc.TryResolveFontNonBlocking(_term, out var fr, out uint face, out bool pending);
                if (pending)
                {
                    StartPendingFont();
                    return;
                }
                StopPendingFont();
                if (!ok)
                {
                    ClearHeld();
                    Changed?.Invoke(this);
                    return;
                }
                if (fr.Asset.id != 0 && fr.Asset.id == _heldAssetId && fr.Value == _heldValue && Font != null)
                {
                    if (face != 0) Jage.UI.Font.AdoptFace(fr.Value, face)?.Dispose();
                    return;
                }
                Jage.UI.Font? next = face != 0 ? Jage.UI.Font.AdoptFace(fr.Value, face) : null;
                Jage.UI.Font? prev = Font;
                Font = next;
                _heldAssetId = next != null ? fr.Asset.id : 0;
                _heldValue = next != null ? fr.Value : "";
                prev?.Dispose();
                Changed?.Invoke(this);
                return;
            }
            if (!loc.TryResolveAsset(_term, Kind, out var r))
            {
                ClearHeld();
                Changed?.Invoke(this);
                return;
            }
            switch (Kind)
            {
                case LocalizedAssetKind.Sprite:
                {
                    if (r.Asset.id != 0 && r.Asset.id == _heldAssetId && Sprite != null) return;
                    Sprite = r.Asset.id != 0 ? Jage.Rendering.Sprite.Of(r.Asset.id) : null;
                    _heldAssetId = Sprite != null ? r.Asset.id : 0;
                    _heldValue = Sprite != null ? r.Value : "";
                    break;
                }
                case LocalizedAssetKind.Audio:
                {
                    if (r.Asset.id != 0 && r.Asset.id == _heldAssetId && AudioClip != null) return;
                    Jage.Audio.AudioClip? next = r.Asset.id != 0 ? Jage.Audio.AudioClip.Load(r.Asset) : null;
                    Jage.Audio.AudioClip? prev = AudioClip;
                    AudioClip = next;
                    _heldAssetId = next != null ? r.Asset.id : 0;
                    _heldValue = next != null ? r.Value : "";
                    prev?.Release();
                    break;
                }
                case LocalizedAssetKind.Video:
                {
                    if (!string.IsNullOrEmpty(r.Value) && r.Value == _heldValue && VideoPath == r.Value) return;
                    VideoPath = r.Value ?? "";
                    _heldAssetId = r.Asset.id;
                    _heldValue = VideoPath;
                    break;
                }
            }
            Changed?.Invoke(this);
        }

        private void ClearHeld()
        {
            if (Font != null) { Font.Dispose(); Font = null; }
            Sprite = null;
            if (AudioClip != null) { AudioClip.Release(); AudioClip = null; }
            VideoPath = "";
            _heldAssetId = 0;
            _heldValue = "";
        }

        public void Dispose()
        {
            if (_disposed) return;
            _disposed = true;
            StopPendingFont();
            LocalizationManager.Current.LanguageChanged -= _onChanged;
            ClearHeld();
            Changed = null;
        }
    }
#endif
}
