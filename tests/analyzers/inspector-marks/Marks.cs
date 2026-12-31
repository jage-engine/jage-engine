// Each member below misuses one inspector attribute (JAGE0013); GoodMarks uses each one as the inspector honours it.
using Jage;

namespace InspectorMarks
{
    public struct PlainHolder
    {
        [Group("Box")] public float onPlain;
    }

    [Component("MarksComp")]
    public partial struct MarksComp
    {
        public float value;
        [ShowIf("nothing")] public float namesNothing;
        [ShowIf(nameof(IsOn), 1)] public float methodWithValues;
        [Table] public float tableOnFloat;
        [Tab("A/B", "C")] public float slashedTab;
        [Group("")] public float emptyGroup;
        [Group("Stats, misc")] public float commaGroup;
        public bool play;
        [ShowIf(InspectorCondition.PlayMode)] public float namesPlayField;

        public bool IsOn() => value > 0;
        [Button] public void TakesArgument(int n) => value = n;
        [Button] public int ReturnsValue() => 1;
        [Group("Box")] public void PlacedWithoutButton() { }
    }

    [InspectorWindow("Tools/Loose")]
    public partial struct LooseWindow
    {
        public int count;
    }

    [SchemaStruct("GoodRow")]
    public partial struct GoodRow
    {
        public int count;
    }

    [Component("GoodMarks")]
    public partial struct GoodMarks
    {
        [Tab("Tabs", "Main"), Group("Stats"), Order(1), Label("Speed")] public float speed;
        [ShowIf(nameof(speed)), HideIf(nameof(IsFast)), EnableIf(InspectorCondition.PlayMode), Info("note", InfoKind.Error)] public float shown;
        [Table, Foldout("More"), Row("Row")] public Buffer<GoodRow> rows;
        [ReadOnly, HideLabel, Title("Title")] public int locked;

        public readonly bool IsFast() => speed > 3;
        [Button("Go"), Group("Stats")] public void Go() => speed = 1;
    }

    [SchemaStruct("GoodWindow"), InspectorWindow("Tools/Good")]
    public partial struct GoodWindow
    {
        public int count;
        [Button] public static void Ping() { }
    }
}
