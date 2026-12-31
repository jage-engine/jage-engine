// source: own, manual 22 "Store services"
using System;
using System.Text.Json;
using System.Runtime.Loader;
using Jage.Native;

namespace Jage
{
    [Flags]
    public enum StoreCapability : uint
    {
        Achievements = 1,
        Entitlements = 2,
        UserAccounts = 4,
        Presence = 8,
        Store = 16,
    }

    public interface IStoreProvider
    {
        string Storefront { get; }
        string User { get; }
        StoreCapability Capabilities { get; }
        bool Owns(string item);
        bool Unlock(string achievement);
        bool SetStat(string name, double value);
        bool AddStat(string name, double value);
    }

    public static unsafe class Store
    {
        private static readonly object Gate = new();
        private static IStoreProvider? _provider;
        private static bool _overlayActive;

        public static string User { get { lock (Gate) return _provider?.User ?? ""; } }
        public static bool OverlayActive { get { lock (Gate) return _overlayActive; } }
        public static string ProviderName { get { lock (Gate) return _provider?.Storefront ?? ""; } }

        public static bool Register(IStoreProvider provider)
        {
            if (provider == null || (provider.Storefront != "steam" && provider.Storefront != "epic")) return false;
            string selected = Application.Storefront;
            if (selected.Length != 0 && selected != provider.Storefront) return false;
            lock (Gate)
            {
                if (_provider != null) return false;
                _provider = provider;
                if (Engine.Attached) Engine.Api->app_set(Abi.JAGE_APP_STORE_CAPABILITIES, (long)provider.Capabilities);
                return true;
            }
        }

        public static void Unregister(IStoreProvider provider)
        {
            lock (Gate)
            {
                if (!ReferenceEquals(_provider, provider)) return;
                _provider = null;
                _overlayActive = false;
                if (Engine.Attached)
                {
                    Engine.Api->app_set(Abi.JAGE_APP_STORE_OVERLAY, 0);
                    Engine.Api->app_set(Abi.JAGE_APP_STORE_CAPABILITIES, 0);
                }
            }
        }

        internal static void DropGameHandlers(AssemblyLoadContext? owner)
        {
            IStoreProvider? provider;
            lock (Gate) provider = _provider;
            if (provider != null && (owner == null || AssemblyLoadContext.GetLoadContext(provider.GetType().Assembly) == owner)) Unregister(provider);
        }

        public static void SetOverlayActive(IStoreProvider provider, bool active)
        {
            lock (Gate)
            {
                if (!ReferenceEquals(_provider, provider)) return;
                _overlayActive = active;
                if (Engine.Attached) Engine.Api->app_set(Abi.JAGE_APP_STORE_OVERLAY, active ? 1 : 0);
            }
        }

        public static bool Owns(string item)
        {
            IStoreProvider? provider;
            lock (Gate) provider = _provider;
            return provider != null && provider.Capabilities.HasFlag(StoreCapability.Entitlements) && provider.Owns(MapId("entitlements", item));
        }

        internal static IStoreProvider? Provider { get { lock (Gate) return _provider; } }

        internal static string MapId(string category, string id)
        {
            string settings = Application.StoreSettings;
            if (settings.Length == 0) return id;
            using var doc = JsonDocument.Parse(settings);
            if (doc.RootElement.TryGetProperty(category, out var categoryMap) && categoryMap.ValueKind == JsonValueKind.Object &&
                categoryMap.TryGetProperty(id, out var mapped) && mapped.ValueKind == JsonValueKind.String)
                return mapped.GetString() ?? id;
            return id;
        }

        public static bool Unlock(string id)
        {
            IStoreProvider? provider = Store.Provider;
            return provider != null && provider.Capabilities.HasFlag(StoreCapability.Achievements) && provider.Unlock(Store.MapId("achievements", id));
        }

        public static bool SetStat(string name, double value)
        {
            IStoreProvider? provider = Store.Provider;
            return provider != null && provider.SetStat(Store.MapId("stats", name), value);
        }

        public static bool AddStat(string name, double value)
        {
            IStoreProvider? provider = Store.Provider;
            return provider != null && provider.AddStat(Store.MapId("stats", name), value);
        }
    }
}
