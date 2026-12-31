// source: own, manual 22 "Scenes and assets"
using System;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.Loader;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.Json.Serialization.Metadata;
using Jage.Native;

namespace Jage
{
    /// <summary>Keys of encrypted packs in a built game (chapter 28): the engine asks the provider once per pack, on the pack's first read.</summary>
    public static unsafe class PackKeys
    {
        private static Func<string, byte[]?>? _provider;
        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            var kept = GameHandlers.Drop(_provider, owner);
            if (!ReferenceEquals(kept, _provider)) SetProvider(kept);
        }

        /// <summary>The provider returns the pack's 32-byte key, or null when the game has none (the read then fails and the game ends).</summary>
        public static void SetProvider([CalledPerEvent] Func<string, byte[]?>? provider)
        {
            _provider = provider;
            if (!Engine.Attached || Engine.Api->pack_key_provider == null) return;
            if (provider == null) Engine.Api->pack_key_provider(null, null);
            else Engine.Api->pack_key_provider(&Provide, null);
        }

        [System.Runtime.InteropServices.UnmanagedCallersOnly]
        private static int Provide(void* user, byte* pack, uint length, byte* key)
        {
            var provider = _provider;
            if (provider == null) return 0;
            byte[]? k;
            try
            {
                using var _ = GameHandlers.Scope(provider);
                k = provider(Encoding.UTF8.GetString(pack, (int)length));
            }
            catch (Exception) { return 0; }
            if (k == null || k.Length != 32) return 0;
            for (int i = 0; i < 32; i++) key[i] = k[i];
            return 1;
        }
    }

    /// <summary>The project's assets (chapter 10): an asset id from its id text, legacy id (the guid of the project it was converted from), Resources key or path, and its bytes. A package the project was converted from: the content converter records them in packages/packages.json with their licence and notice files below ResolvedPath, for a project's own notices tooling</summary>
    public sealed class PackageRecord
    {
        public string Name { get; init; } = "";
        public string Version { get; init; } = "";
        public string DisplayName { get; init; } = "";
        public string Source { get; init; } = "";
        public string ResolvedPath { get; init; } = "";
    }

    /// <summary>A project package of the running game (manual 45, "The closure at run time"): its name, version and the prefix its assets live under.</summary>
    public sealed class ClosurePackage
    {
        public string Name { get; init; } = "";
        public string Version { get; init; } = "";
        public string Prefix { get; init; } = "";
    }

    public static unsafe class Packages
    {
        /// <summary>the game's project packages in closure order: in play from the project's lock, in a built game from its signed manifest</summary>
        public static ClosurePackage[] Closure()
        {
            if (!Engine.Attached) return Array.Empty<ClosurePackage>();
            // the host may set another closure between two calls (an editor plays several projects): ask again until the text fits
            byte[] bytes = Array.Empty<byte>();
            uint length = Engine.Api->packages_closure(null, 0);
            while (length > bytes.Length)
            {
                bytes = new byte[length];
                fixed (byte* b = bytes) length = Engine.Api->packages_closure(b, (uint)bytes.Length);
            }
            if (length == 0) return Array.Empty<ClosurePackage>();
            var list = new System.Collections.Generic.List<ClosurePackage>();
            foreach (string line in System.Text.Encoding.UTF8.GetString(bytes, 0, (int)length).Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                string[] parts = line.Split(' ');
                if (parts.Length == 3) list.Add(new ClosurePackage { Name = parts[0], Version = parts[1], Prefix = parts[2] });
            }
            return list.ToArray();
        }

        /// <summary>every package of the converted project's packages-lock.json, in its order; empty for a project made in JAGE</summary>
        public static PackageRecord[] Registered()
        {
            string folder = Application.DataPath;
            string file = System.IO.Path.Combine(folder, "packages", "packages.json");
            if (!System.IO.File.Exists(file)) return Array.Empty<PackageRecord>();
            using var doc = JsonDocument.Parse(System.IO.File.ReadAllText(file));
            var list = new System.Collections.Generic.List<PackageRecord>();
            foreach (var p in doc.RootElement.GetProperty("packages").EnumerateArray())
            {
                string path = p.GetProperty("path").GetString() ?? "";
                list.Add(new PackageRecord
                {
                    Name = p.GetProperty("name").GetString() ?? "", Version = p.GetProperty("version").GetString() ?? "",
                    DisplayName = p.GetProperty("displayName").GetString() ?? "", Source = p.GetProperty("source").GetString() ?? "",
                    ResolvedPath = path.Length == 0 ? "" : System.IO.Path.Combine(folder, path),
                });
            }
            return list.ToArray();
        }
    }

    /// <summary>The project's assets from code: find one by id, Resources key or path, read its bytes.</summary>
    /// <remarks>With jage play --record-loads, successful Find calls contribute their project paths to the build recording (manual 28, "Keep a download small").</remarks>
    public static unsafe class Assets
    {
        /// <summary>The asset of this id text, default when there is none (logs one warning naming the key and reason).</summary>
        public static AssetRef Find(string idText) => Find(idText, Abi.JAGE_ASSET_BY_ID);
        /// <summary>the code converter writes this for Resources.Load: the guid of the file the key named, so no path is looked up (logs one warning when missing)</summary>
        public static AssetRef FindLegacy(string legacyId) => Find(legacyId, Abi.JAGE_ASSET_BY_LEGACY);
        /// <summary>The asset of this Resources key, default when there is none (logs one warning naming the key and reason).</summary>
        public static AssetRef FindResource(string key) => Find(key, Abi.JAGE_ASSET_BY_RESOURCE);
        /// <summary>The asset at this project path, default when there is none (logs one warning naming the key and reason).</summary>
        public static AssetRef FindPath(string path) => Find(path, Abi.JAGE_ASSET_BY_PATH);

        private static string FindName(uint by) => by switch
        {
            Abi.JAGE_ASSET_BY_ID => "Assets.Find",
            Abi.JAGE_ASSET_BY_LEGACY => "Assets.FindLegacy",
            Abi.JAGE_ASSET_BY_RESOURCE => "Assets.FindResource",
            Abi.JAGE_ASSET_BY_PATH => "Assets.FindPath",
            _ => "Assets.Find",
        };

        private static AssetRef Find(string key, uint by)
        {
            if (!Engine.Attached)
            {
                Log.Warning("assets", FindName(by) + "(\"" + (key ?? "") + "\"): not attached");
                return default;
            }
            using var k = new Utf8(key, stackalloc byte[128]);
            return new AssetRef { id = Engine.Api->asset_find(k.Ptr, k.Length, by) };
        }

        public static byte[]? Bytes(AssetRef asset)
        {
            if (!Engine.Attached || asset.id == 0) return null;
            void* data = null;
            ulong n = Engine.Api->asset_read_snapshot(asset.id, &data);
            byte[] bytes = NativeData.Take<byte>(data, n);
            return n == 0 ? null : bytes;
        }

        public static string? Text(AssetRef asset)
        {
            if (!Engine.Attached || asset.id == 0) return null;
            void* data = null;
            ulong n = Engine.Api->asset_read_snapshot(asset.id, &data);
            using var owned = new NativeSnapshot(data);
            return data == null || n == 0 ? null : DecodeText(new ReadOnlySpan<byte>(data, checked((int)n)));
        }

        internal static string DecodeText(ReadOnlySpan<byte> bytes) =>
            Encoding.UTF8.GetString(bytes.StartsWith(Encoding.UTF8.Preamble) ? bytes[Encoding.UTF8.Preamble.Length..] : bytes);

        public static string Path(AssetRef asset) => Engine.Attached && asset.id != 0 ? NativeText.Read(asset.id, Engine.Api->asset_path_snapshot) : "";

        /// <summary>Binds meshes, materials, sprites and atlases (an atlas id: all its sprites) ahead of their first use, off the frame where the run binds assets that way (chapter 22, "Assets bound ahead"); they stay bound while the handle lives. A fixed run binds at the call unless --async-loads requests play loading. Check IsDone in presentation.</summary>
        public static AssetBind Bind(ReadOnlySpan<AssetRef> assets)
        {
            if (!Engine.Attached) return new AssetBind(0);
            ulong[] ids = new ulong[assets.Length];
            for (int i = 0; i < assets.Length; ++i) ids[i] = assets[i].id;
            if (ids.Length != 0) NoRenderer.Lost("Assets.Bind", "binds nothing, now or later");
            fixed (ulong* p = ids) return new AssetBind(Engine.Api->assets_bind(p, (uint)ids.Length));
        }

        /// <summary>whether the asset is bound as a mesh, a material, a sprite or an atlas; presentation-only, refused in a simulation step (true there)</summary>
        public static bool IsBound(AssetRef asset) => !Engine.Attached || Engine.Api->asset_bound(asset.id) != 0;

        /// <summary>the name of an asset: for a part of a file (such as a material or texture inside a model) its own name from the manifest, otherwise its file name without the extension (`Sloop_sail.material.json` is `Sloop_sail`)</summary>
        public static string Name(AssetRef asset) => Engine.Attached && asset.id != 0 ? NativeText.Read(asset.id, Engine.Api->asset_name_snapshot) : "";

        public static string NameOfPath(string path)
        {
            string file = path[(path.LastIndexOfAny(new[] { '/', '\\' }) + 1)..];
            if (file.EndsWith(".json", StringComparison.OrdinalIgnoreCase)) file = file[..^5];
            int dot = file.LastIndexOf('.');
            return dot > 0 ? file[..dot] : file;
        }
    }

    /// <summary>The assets of an Assets.Bind call: Pending and Failed count its ids still binding and those not bound as a mesh, material or sprite; Dispose ends the pin that keeps them bound (a release then frees what no entity names). Its state is presentation-only (JAGE0009).</summary>
    public sealed unsafe class AssetBind : IDisposable
    {
        private ulong _group;
        internal AssetBind(ulong group) { _group = group; }

        public int Pending => Engine.Attached && _group != 0 ? (int)Engine.Api->assets_bind_state(_group, null) : 0;
        public int Failed
        {
            get
            {
                if (!Engine.Attached || _group == 0) return 0;
                uint failed = 0;
                _ = Engine.Api->assets_bind_state(_group, &failed);
                return (int)failed;
            }
        }
        public bool IsDone => Pending == 0;
        public bool IsReady(LoadDetail detail) => _group == 0 || !Engine.Attached ||
            Engine.Api->load_ready(null, 0, _group, 0, 0, (uint)detail) != 0;
        public SceneOperation WaitFor(LoadDetail detail) => new DetailWait(World.Default, () => IsReady(detail));

        public void Dispose()
        {
            if (_group != 0 && Engine.Attached) Engine.Api->assets_bind_release(_group);
            _group = 0;
        }
    }

    /// <summary>A text or binary asset read whole (a tuning sheet, a map file).</summary>
    public sealed class TextAsset
    {
        private string? _text;
        private byte[]? _bytes;
        private bool _exposed;
        public AssetRef Asset { get; }
        private TextAsset(AssetRef asset) { Asset = asset; }

        /// <summary>null when the asset does not exist or does not read</summary>
        public static TextAsset? Load(AssetRef asset) => asset.id != 0 && Assets.Bytes(asset) is { } b ? new TextAsset(asset) { _bytes = b } : null;

        public string Text => _text ??= _bytes != null && !_exposed ? Assets.DecodeText(_bytes) : Assets.Text(Asset) ?? "";
        public byte[] Bytes
        {
            get
            {
                _exposed = true;
                return _bytes ??= Assets.Bytes(Asset) ?? Array.Empty<byte>();
            }
        }
        public string Name => System.IO.Path.GetFileNameWithoutExtension(Assets.Path(Asset));
        /// <summary>drops the bytes this object holds; Load reads them again</summary>
        public void Release()
        {
            _text = null;
            _bytes = null;
            _exposed = false;
        }
    }

    /// <summary>Data assets: a class of fields stored as JSON in the project (asset references as their 16-digit ids), loaded through the assembly's source-generated JSON context, so the same code runs under NativeAOT.</summary>
    public abstract class DataAsset
    {
        [JsonIgnore] public AssetRef Asset { get; internal set; }
        [JsonIgnore] public string Name { get; set; } = "";
        /// <summary>releases a data asset: a managed object holds nothing native, the collector takes it</summary>
        public void Release() { }

        public static T? Load<T>(AssetRef asset, JsonTypeInfo<T> info) where T : DataAsset
        {
            string? json = Assets.Text(asset);
            if (json == null) return null;
            T? data;
            string name = System.IO.Path.GetFileNameWithoutExtension(Assets.Path(asset));
            // a data asset: the fields sit in an envelope with the format, type and name
            using (var doc = JsonDocument.Parse(json))
            {
                var root = doc.RootElement;
                if (root.ValueKind == JsonValueKind.Object && root.TryGetProperty("format", out var format) && format.ValueKind == JsonValueKind.String
                    && format.GetString() == "jage-data-asset" && root.TryGetProperty("fields", out var fields))
                {
                    data = fields.Deserialize(info);
                    if (root.TryGetProperty("name", out var n) && n.ValueKind == JsonValueKind.String && !string.IsNullOrEmpty(n.GetString())) name = n.GetString()!;
                }
                else data = root.Deserialize(info);
            }
            if (data != null)
            {
                data.Asset = asset;
                data.Name = name;
            }
            return data;
        }

        /// <summary>a copy with every field duplicated (Instantiate of a data object)</summary>
        public static T Copy<T>(T source, JsonTypeInfo<T> info) where T : DataAsset
        {
            T copy = JsonSerializer.Deserialize(JsonSerializer.Serialize(source, info), info)!;
            copy.Asset = source.Asset;
            copy.Name = source.Name;
            return copy;
        }
    }

    /// <summary>An asset reference in a data asset's JSON: the asset id as 16 hex digits; the type makes its runtime object from it.</summary>
    public interface IAssetBacked<TSelf> where TSelf : class
    {
        AssetRef AssetId { get; }
        static abstract TSelf? FromAsset(AssetRef asset);
    }

    public sealed class AssetJsonConverter<T> : JsonConverter<T> where T : class, IAssetBacked<T>
    {
        public override T? Read(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
        {
            if (reader.TokenType == JsonTokenType.Null) return null;
            string? text = reader.GetString();
            if (string.IsNullOrEmpty(text)) return null;
            return T.FromAsset(new AssetRef { id = ulong.Parse(text, System.Globalization.NumberStyles.HexNumber, System.Globalization.CultureInfo.InvariantCulture) });
        }

        public override void Write(Utf8JsonWriter writer, T value, JsonSerializerOptions options)
        {
            ulong id = value.AssetId.id;
            if (id == 0) writer.WriteNullValue();
            else writer.WriteStringValue(id.ToString("x16", System.Globalization.CultureInfo.InvariantCulture));
        }
    }
}
