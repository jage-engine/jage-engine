using Jage;
using Jage.Components;

namespace NewDefaults
{
    // every member named, no `new` of a changed type, or a type whose own constructor gave the defaults before
    public static class Silent
    {
        public static AnimationLodTier Named() => new() { period = 3, modifiers = false };
        public static AnimationLodTier Zeroed() => default(AnimationLodTier) with { layers = 3 };
        public static AnimationLodTier With() => new AnimationLodTier() with { period = 2, modifiers = true };
        public static AnimationLodTier[] Array() => new AnimationLodTier[4];
        public static AnimationLodTier Stored() => new(default(FromJson));
        public static NetSeesAll Tag() => new();
        public static (AmbientVolume, RendererAmbient) Ambient() => (new AmbientVolume(), new());
        public static T Generic<T>() where T : unmanaged => new();
    }
}
