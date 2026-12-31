using Jage;

namespace DiscardedSends
{
    [Event("DiscardedSends.Hail", 1, Route = EventRoute.ClientToServer)]
    public partial struct Hail
    {
        public int Code;
    }

    public static class Dropped
    {
        public static void Once(World world) => NetEvents.Send(world, new Hail { Code = 1 });

        public static void Statement(World world)
        {
            NetEvents.Send(world, new Hail { Code = 2 });
        }
    }

    public static class Kept
    {
        public static bool hailed;

        public static void UntilTrue(World world)
        {
            if (!hailed) hailed = NetEvents.Send(world, new Hail { Code = 3 });
        }

        public static bool Tested(World world) => NetEvents.Send(world, new Hail { Code = 4 }) && hailed;

        public static void ExplicitDiscard(World world)
        {
            _ = NetEvents.Send(world, new Hail { Code = 5 });
        }
    }
}
