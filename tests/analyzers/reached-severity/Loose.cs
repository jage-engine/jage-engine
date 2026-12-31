using Jage;

namespace Severity
{
    public sealed class Bag { }
    public static class LooseHelper { public static object Fill() => new Bag(); }
    public sealed class LooseSystem : ISystem
    {
        public static object? Last;
        public void Declare(SystemBuilder b) => b.Name("Severity.Loose");
        public void OnUpdate(ref SystemContext ctx) { Last = LooseHelper.Fill(); }
    }
}
