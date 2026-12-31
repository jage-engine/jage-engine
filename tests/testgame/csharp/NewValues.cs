// A new engine value starts from its registered defaults and a stored one keeps its zeros, once per process: ahead of time with trimming too
// (manual 22, "New values").
using System;
using System.Text.Json;
using System.Text.Json.Serialization;
using Jage;
using Jage.Components;

namespace TestGame
{
    internal sealed class StoredTiers { public AnimationLodTier tier; }

    [JsonSourceGenerationOptions(IncludeFields = true)]
    [JsonSerializable(typeof(StoredTiers))]
    internal sealed partial class StoredTiersJson : JsonSerializerContext { }

    internal static class NewValues
    {
        private static T Made<T>() where T : unmanaged => new();

        // the browser module's framework folder holds no more than its game needs
        private static bool ReadsZeros(out string text)
        {
            AnimationLodTier tier = JsonSerializer.Deserialize("""{"tier":{"layers":3}}""", StoredTiersJson.Default.StoredTiers)!.tier;
            text = $", stored {tier.layers} {tier.period} {tier.modifiers}";
            return tier.layers == 3 && tier.period == 0 && !tier.modifiers;
        }

        public static void Ask()
        {
            uint written = new AnimationLod().medium.period, generic = Made<AnimationLod>().medium.period, typed = Activator.CreateInstance<AnimationLod>().medium.period,
                 boxed = ((AnimationLod)Activator.CreateInstance(typeof(AnimationLod))!).medium.period;
            string stored = "";
            bool ok = written == 2 && generic == 2 && typed == 2 && boxed == 2 && (OperatingSystem.IsBrowser() || ReadsZeros(out stored));
            string line = $"new engine values: new T() {written}, generic {generic}, Activator {typed} and {boxed}{stored}";
            if (!ok) throw new InvalidOperationException(line);
            Log.Info("testgame", line);
        }
    }
}
