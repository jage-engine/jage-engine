using Jage;

namespace LoneHandler
{
    public static class Lone
    {
        private static bool Alive = true;
        private static float[]? _buf;
        public static void Start(IBehaviour owner)
        {
            Behaviours.RunAsync(owner, static async f => { while (Alive) { _buf = new float[8]; await f.NextFrame(); } });
        }
    }
}
