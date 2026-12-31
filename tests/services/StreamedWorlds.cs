using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static string _streamedHeard = "";
        private static bool _streamedListens;

        // two pumps of the world, what StreamedWorldChanged said in them, and what the game reads after them
        [UnmanagedCallersOnly]
        public static int StreamedWorlds(byte* utf8, int length) => Call(utf8, length, r =>
        {
            if (!_streamedListens)
            {
                _streamedListens = true;
                Jage.Scenes.StreamedWorldChanged += (previous, now) => _streamedHeard += "[" + previous.Name + ">" + now.Name + "]";
            }
            _streamedHeard = "";
            Jage.Scenes.Pump(r.World);
            Jage.Scenes.Pump(r.World);
            var at = Jage.Scenes.Streamed(r.World);
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 100; ++i) at = Jage.Scenes.Streamed(r.World);
            long allocated = before.Bytes;
            r.Put("streamed", at.Name + "|" + at.Folder + "|" + at.IsValid + "|" + at.GroundReady + "|" + _streamedHeard + "|" + allocated);
        });
    }
}
