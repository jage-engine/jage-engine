// The game's project packages through the C# surface (manual 45, "The closure at run time").
using System.Linq;
using System.Runtime.InteropServices;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int PackagesClosure(byte* utf8, int length) => Call(utf8, length, r =>
        {
            var closure = Jage.Packages.Closure();
            r.Put("count", closure.Length);
            r.Put("closure", string.Join(",", closure.Select(p => p.Name + "@" + p.Version + "/" + p.Prefix)));
        });
    }
}
