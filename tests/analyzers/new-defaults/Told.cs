using Jage;
using Jage.Components;

namespace NewDefaults
{
    public static class Told
    {
        public static AnimationLodTier Empty() => new AnimationLodTier();
        public static AnimationLodTier Some() => new() { period = 3 };
        public static AnimationLod Inside() => new AnimationLod { center = default, radius = 1, priority = 1, close = { modifiers = true }, medium = new AnimationLodTier { period = 1, modifiers = false }, distant = default };
    }
}
