using Jage;

namespace Sample
{
    [Component("Fight"), CarryOnHandover]
    public partial struct Fight
    {
        public uint remaining;
        public EntityRef attacker;
    }
}
