using Jage;

#pragma warning disable CS0436

// A Kind enum with ordinals other than the engine's: the analyser writes the ordinals of the enum it compiles against.
namespace Jage.Native
{
    public enum Kind : uint
    {
        I8 = 0, Bool = 1, I16 = 2, I32 = 3, I64 = 4, U8 = 5, U16 = 6, U32 = 7, U64 = 8, F32 = 9, F64 = 10,
        Enum = 16, StringId = 17, AssetRef = 18, EntityRef = 19
    }
}

public static class Actions
{
    internal enum Mode { Slow, Fast }

    [SequenceAction("kinds")]
    internal static void Kinds(bool flag, sbyte small, string text, Mode mode, SequenceBindingName who, AssetRef asset, double wide) { }
}
