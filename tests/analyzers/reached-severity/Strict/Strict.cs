using Jage;

namespace Severity
{
    public sealed class Box { }
    public static class StrictHelper { public static object Fill() => new Box(); }
    public sealed class StrictSystem : ISystem
    {
        public static object? Last;
        public void Declare(SystemBuilder b) => b.Name("Severity.Strict");
        public void OnUpdate(ref SystemContext ctx) { Last = StrictHelper.Fill(); }
    }
}
