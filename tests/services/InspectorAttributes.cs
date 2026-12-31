// A C# component and an attribute window with every inspector attribute (manual 14, "Inspector attributes"): editor.inspector_attributes.
using Jage;

namespace ServicesFixture
{
    [SchemaEnum("IaMode")]
    public enum IaMode { Melee = 0, Ranged = 1 }

    [SchemaStruct("IaLoot")]
    public partial struct IaLoot
    {
        public int count;
        public float weight;
    }

    [Component("IaShowcase")]
    public partial struct IaShowcase
    {
        [Tab("Tabs", "Combat"), Group("Stats"), Order(-1)] public IaMode mode;
        [Tab("Tabs", "Combat"), Group("Stats"), ShowIf(nameof(mode), IaMode.Ranged)] public float range;
        [Tab("Tabs", "Combat"), Row("Damage"), Label("Min")] public float minDamage;
        [Tab("Tabs", "Combat"), Row("Damage"), Label("Max")] public float maxDamage;
        [Tab("Tabs", "Loot"), Table] public Buffer<IaLoot> loot;
        [Foldout("Advanced"), Title("Tuning"), Info("Seconds between attacks", InfoKind.Warning)] public float cooldown;
        [Foldout("Advanced"), ReadOnly] public int hits;
        [Foldout("Advanced"), EnableIf(nameof(CanCharge)), HideLabel] public bool charged;
        [DisableIf(InspectorCondition.PlayMode)] public int seed;

        public readonly bool CanCharge() => cooldown > 1;

        [Button("Reset hits"), Foldout("Advanced")]
        public void ResetHits()
        {
            hits = 0;
            cooldown = 2;
        }

        [Button] public void Throw() => throw new System.InvalidOperationException("the fixture's button throws");
    }

    [SchemaStruct("IaSpawner"), InspectorWindow("Tools/Spawner")]
    public partial struct IaSpawner
    {
        public int count;
        public float spacing;

        [Button] public void Double() => count *= 2;
    }
}
