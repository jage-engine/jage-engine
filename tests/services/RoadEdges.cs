using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int RoadEdges(byte* utf8, int length) => Call(utf8, length, r =>
        {
            const string text = """
                {"format":"jage-network","version":1,"ways":[
                 {"id":"w","kind":"wall","from":null,"to":null,"points":[
                  {"id":"a","at":[0,0],"y":0},{"id":"b","at":[8,0],"y":1.6}],
                  "barrier":{"openings":[{"at":5,"width":1.5,"gate":true}]}}]}
                """;
            var b = RoadBarriers.Build(text);
            r.Put("hits", b.Ok && b.Blocks(new Vec3d(3,1.79,-1),new Vec3d(3,1.79,1),RoadBarrierTest.Shot));
            r.Put("clear", !b.Blocks(new Vec3d(3,1.81,-1),new Vec3d(3,1.81,1),RoadBarrierTest.Shot));
            r.Put("hinge", b.Gates.Length == 1 && b.Gates[0].Pivot.x == 4.25);
            var a = new Vec3d(5,1.6,-1);
            var c = new Vec3d(5,1.6,1);
            r.Put("gate", b.Blocks(a,c,RoadBarrierTest.Figure));
            r.Put("opened", !b.Blocks(a,c,RoadBarrierTest.Figure, [1.5707963267948966]));
        });
    }
}
