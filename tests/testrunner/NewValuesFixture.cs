// `new T()` of every type the engine generates against its registered defaults, and what text stored with its zeros left out reads as
// (manual chapter 22, "New values").
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Serialization;
using Jage;
using Jage.Components;
using Jage.Testing;

namespace RunnerFixture
{
    [Component("RfCarriesTiers")]
    public partial struct RfCarriesTiers
    {
        public AnimationLodTier Plain;
        public AnimationLodTier Made = new();
        public RfCarriesTiers() { }
    }

    public sealed class RfStoredTiers
    {
        public AnimationLod lod;
        public AnimationLod[] row = [];
        public AnimationLod? maybe;
        public Dictionary<string, AnimationLodTier> named = [];
        [JsonObjectCreationHandling(JsonObjectCreationHandling.Populate)] public AnimationLod filled = Filled;

        // every member set by hand, so the value is the same whatever `new` starts from
        public static AnimationLod Filled
        {
            get
            {
                AnimationLod lod = default;
                lod.radius = 3;
                lod.priority = 4;
                lod.distant.period = 5;
                return lod;
            }
        }
    }

    [JsonSourceGenerationOptions(IncludeFields = true, DefaultIgnoreCondition = JsonIgnoreCondition.WhenWritingDefault)]
    [JsonSerializable(typeof(RfStoredTiers))]
    internal sealed partial class RfStoredJson : JsonSerializerContext { }

    public class RunnerNewValues
    {
        [Test]
        public void EveryTypeStartsFromItsRegisteredDefaults()
        {
            var differ = new List<string>();
            int components = 0, structs = 0, events = 0;
            MethodInfo compare = typeof(RunnerNewValues).GetMethod(nameof(Compare), BindingFlags.NonPublic | BindingFlags.Static)!;
            foreach (Type type in typeof(Transform).Assembly.GetTypes())
            {
                if (type.GetCustomAttribute<SchemaAttribute>() is not { } schema) continue;
                if (schema.Component) ++components;
                else if (schema.Event || schema.Telemetry) ++events;
                else ++structs;
                if (compare.MakeGenericMethod(type).Invoke(null, null) is string text) differ.Add(text);
            }
            TestRun.WriteLine($"{components} components, {structs} nested structs, {events} events, {differ.Count} start elsewhere");
            Expect.True(components > 200 && structs > 50 && events > 10);
            Expect.True(differ.Count == 0, string.Join("\n", differ));
        }

        // the world makes a row of any registered type from its defaults, a nested struct's and an event's too
        private static unsafe string? Compare<T>() where T : unmanaged, ISchemaType
        {
            if (Engine.Api->type_size(T.TypeHash) != sizeof(T)) return $"{typeof(T).Name}: not registered with {sizeof(T)} bytes";
            T made = new(), zero = default;
            World world = TestRun.World;
            Entity e = world.Create();
            Engine.Api->component_add(world.Handle, e.Id, T.TypeHash);
            // padding and the unused places of an inline buffer hold no value
            string? difference = null;
            foreach ((string path, int at, int size) in Members(typeof(T), 0, ""))
            {
                var row = new ReadOnlySpan<byte>((byte*)Engine.Api->component_get(world.Handle, e.Id, T.TypeHash) + at, size);
                ReadOnlySpan<byte> value = new((byte*)&made + at, size), cleared = new((byte*)&zero + at, size);
                if (!value.SequenceEqual(row)) difference ??= $"{typeof(T).Name}.{path}: {Convert.ToHexString(value)} in new, {Convert.ToHexString(row)} registered";
                if (cleared.IndexOfAnyExcept((byte)0) >= 0) difference ??= $"{typeof(T).Name}.{path}: default is not 0";
            }
            world.Destroy(e);
            return difference;
        }

        private static IEnumerable<(string Path, int At, int Size)> Members(Type type, int at, string path)
        {
            foreach (FieldInfo f in type.GetFields(BindingFlags.Instance | BindingFlags.Public))
            {
                int offset = at + f.GetCustomAttribute<FieldOffsetAttribute>()!.Value;
                if (f.FieldType.GetCustomAttribute<SchemaAttribute>() == null) yield return (path + f.Name, offset, RuntimeHelpers.SizeOf(f.FieldType.TypeHandle));
                else foreach (var member in Members(f.FieldType, offset, path + f.Name + ".")) yield return member;
            }
        }

        [Test]
        public void AComponentsOwnValueWinsOverTheNestedTypes()
        {
            var tier = new AnimationLodTier();
            Expect.True(tier.period == 1 && tier.layers == 0 && tier.modifiers);
            var lod = new AnimationLod { radius = 2 };
            Expect.True(lod.radius == 2 && lod.priority == 1);
            Expect.True(lod.close.period == 1 && lod.close.modifiers);
            Expect.True(lod.medium.period == 2 && lod.medium.layers == 2 && !lod.medium.modifiers);
            Expect.True(lod.distant.period == 4 && lod.distant.layers == 1 && !lod.distant.modifiers);
        }

        [Test]
        public void AnEngineStructInAGamesComponentIsZeroUnlessTheGameMakesIt()
        {
            World world = TestRun.World;
            Entity e = world.Create();
            world.Add<RfCarriesTiers>(e);
            RfCarriesTiers row = world.Read<RfCarriesTiers>(e), made = new();
            world.Destroy(e);
            Expect.True(row.Plain.period == 0 && row.Made.period == 1 && row.Made.modifiers);
            Expect.True(made.Plain.period == 0 && made.Made.period == 1 && made.Made.modifiers);
            Expect.True((new AnimationLodTier[2])[1].period == 0 && default(AnimationLodTier).period == 0);
        }

        // written while `new` was all 0: a member that is missing was 0
        [Test]
        public void StoredTextReadsTheZerosItLeftOut()
        {
            const string Stored = """{"lod":{"radius":2,"medium":{"period":3}},"row":[{"priority":1}],"maybe":{"cost_us":7},"named":{"far":{"layers":2}},"filled":{"radius":6}}""";
            RfStoredTiers read = JsonSerializer.Deserialize(Stored, RfStoredJson.Default.RfStoredTiers)!;
            Expect.True(read.lod.radius == 2 && read.lod.priority == 0 && read.lod.center.y == 0 && read.lod.close.period == 0 && !read.lod.close.modifiers);
            Expect.True(read.lod.medium.period == 3 && read.lod.medium.layers == 0 && read.lod.distant.period == 0);
            Expect.True(read.row[0].priority == 1 && read.row[0].radius == 0 && read.row[0].close.period == 0);
            Expect.True(read.maybe!.Value.cost_us == 7 && read.maybe.Value.radius == 0);
            Expect.True(read.named["far"].layers == 2 && read.named["far"].period == 0 && !read.named["far"].modifiers);
            // Populate goes on from the value that is there
            Expect.True(read.filled.radius == 6 && read.filled.priority == 4 && read.filled.distant.period == 5 && read.filled.close.period == 0);
            read.filled = default;
            read.maybe = null;
            Expect.Equal("""{"lod":{"radius":2,"medium":{"period":3}},"row":[{"priority":1}],"named":{"far":{"layers":2}}}""", JsonSerializer.Serialize(read, RfStoredJson.Default.RfStoredTiers));
        }
    }
}
