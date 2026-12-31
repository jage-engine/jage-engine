using Jage;

public class Actions
{
    [SequenceAction("a")] public void Instance() { }
    [SequenceAction("b")] internal static int WrongReturn() => 0;
    [SequenceAction("c")] public static void BadArgument(object value) { }
    [SequenceAction("d")] private static void Hidden() { }
    [SequenceAction("same")] public static void First() { }
    [SequenceAction("same")] public static void Duplicate() { }
    [SequenceAction("typed")] internal static void Valid(string s, double x, bool enabled, int y = 1) { }
}
