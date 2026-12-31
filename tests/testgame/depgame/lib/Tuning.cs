// The tuning a gameplay edit changes (engine/scripting/tests: hot reload of a dependency assembly).
namespace DepLib
{
    public static class Tuning
    {
        // both assemblies append their name (engine/scripting/tests: the order of module initialisers)
        public const string kOrder = "depgame.order";
#pragma warning disable CA2255
        [System.Runtime.CompilerServices.ModuleInitializer]
#if DEP_THROWS
        internal static void Enter() => throw new System.InvalidOperationException("deplib module boom");
#else
        internal static void Enter() => System.AppContext.SetData(kOrder, System.AppContext.GetData(kOrder) + "lib ");
#endif
#pragma warning restore CA2255

#if DEP_V2
        public static int Speed => 2;
#else
        public static int Speed => 1;
#endif
    }
}
