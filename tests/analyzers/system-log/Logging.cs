using Jage;
using Jage.Collections;

namespace Sample
{
    public sealed class Logging : ISystem
    {
        int ticks;
        FixedString32Bytes name = "Anne";
        public void Declare(SystemBuilder b) => b.Name("Sample.Logging").Group(SystemGroup.Simulation);
        public void OnCreate(World w) { }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (++ticks % 60 == 0) Log.Info("sample", $"tick {ticks}: captain {name} at {ticks * 0.5f:F2}");
        }
    }
}
