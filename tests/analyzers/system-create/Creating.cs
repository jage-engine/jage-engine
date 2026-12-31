using System.Globalization;
using Jage;

namespace Sample
{
    public sealed class Creating : ISystem
    {
        int ticks;
        public string Last = "";
        public void Declare(SystemBuilder b) => b.Name("Sample.Creating").Group(SystemGroup.Simulation);
        public void OnCreate(World w) { }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (++ticks % 60 == 0) Last = string.Create(CultureInfo.InvariantCulture, $"tick {ticks}");
        }
    }
}
