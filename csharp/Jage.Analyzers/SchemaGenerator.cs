using System.Collections.Generic;
using System.Collections.Immutable;
using System.Globalization;
using System.Linq;
using System.Text;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Jage.Analyzers
{
    // Schema members and registration of C# types, and the game entry (manual chapter 22).
    [Generator]
    public sealed partial class SchemaGenerator : IIncrementalGenerator
    {
        private static readonly DiagnosticDescriptor FieldType = new("JAGE0002", "Field type outside the schema",
            "Field {0}.{1} has type {2}, which the schema cannot hold (primitives, Jage value types, [SchemaEnum] enums, [SchemaStruct] structs, Jage.Buffer<T>, FixedList<T, TStorage>, DataRef<T>, [InlineArray] of primitives)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor AssetTypeTarget = new("JAGE0004", "AssetType on another field",
            "Field {0}.{1}: [AssetType] applies to AssetRef and LocalizedAsset fields (and buffers of them)", "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor NotPartial = new("JAGE0003", "Schema type not partial",
            "{0} must be a partial struct declared in a namespace so the generator can add its schema members", "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor SharedLayout = new("JAGE0006", "Shared component beyond 8 bytes",
            "Shared component {0}: {1}; a shared value is at most 8 bytes of primitives, [SchemaEnum] enums, Entity, EntityRef, AssetRef or StringId (manual 06)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor NotSavedTarget = new("JAGE0007", "NotSaved outside a component",
            "{0} carries [{1}], which needs a [Component] struct (manual 33)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor AdmissionTarget = new("JAGE0008", "Admission outside a client-to-server event",
            "{0} sets Admission = true, which applies to an [Event] with Route = EventRoute.ClientToServer: only such an event passes its sender's open admission (manual 27)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor MigrationTarget = new("JAGE0010", "Invalid migration step",
            "{0}: {1}; [Migration(typeof(T), from)] applies to an accessible static void method taking System.Text.Json.Nodes.JsonObject for a [Component] with a contiguous ladder up to its version (manual 03, 22, 33)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor TelemetryFieldType = new("JAGE0015", "Field type not supported in telemetry event",
            "Field {0}.{1}: {2}", "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor StartGateTarget = new("JAGE0020", "Invalid start gate",
            "{0}: [assembly: Jage.StartGate(typeof(...))] requires an accessible static void BeforeWindow() method with no parameters (manual 26, \"Start gate\")",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor UnnamedGame = new("JAGE0022", "Game class that nothing starts",
            "{0} is a game class, but no line tells the engine to start it: add [assembly: Jage.Game(typeof({0}))] below the using lines of its file (manual 22)",
            "Jage", DiagnosticSeverity.Error, true);
        private static readonly DiagnosticDescriptor IdleSystem = new("JAGE0023", "System that nothing runs",
            "{0} is a system, but no line tells the engine to run it: add [assembly: Jage.GameSystem(typeof({0}))] below the using lines of its file (manual 22)",
            "Jage", DiagnosticSeverity.Warning, true);

        private sealed class MigrationModel
        {
            public string TypeName = "", MethodFullName = "", Label = "";
            public uint From, TargetVersion;
            public Location? Location;
            public Diagnostic? Diagnostic;
        }

        private sealed class FieldModel
        {
            public string CsName = "", CsType = "", Kind = "", TypeHash = "0UL", Element = "0", ElementSize = "0", Size = "", Count = "1", Flags = "0", Min = "0", Max = "0", QuantBits = "0", QuantMin = "0", QuantMax = "0", Period = "0";
            public bool InlineArray;
            public string? Offset;
            public string Ui = "";
            public ListModel? List;
            public FieldModel? ListElement;
            public bool IsFixedText, IsDataRef;
            public uint NestedVersion = 1;
            public List<(string Name, long Value)> EnumEntries = new();
            public List<FieldModel> NestedFields = new();
        }

        // A FixedList<T, TStorage> field: a struct of its length and its elements, registered under a name made from both.
        private sealed class ListModel
        {
            public string Name = "", FullName = "", ElementKind = "", ElementHash = "0UL", ElementType = "", StorageType = "";
        }

        private sealed class TypeModel
        {
            public string Name = "", FullName = "", Namespace = "", CsName = "";
            public uint Version = 1;
            public bool Component, Enum, Event, Telemetry, Synthetic, Enableable, Shared, NotSaved, Admission, Carry;
            public uint Route, TelemetryCategory;
            public ulong Hash;
            public List<FieldModel> Fields = new();
            public List<(string, long)> Entries = new();
            public List<Diagnostic> Diagnostics = new();
            public string Ui = "";
            public List<InspectorMethod> Methods = new();
        }

        // A [Button] method or a bool method a condition names: called through a generated thunk on a value of its type.
        private sealed class InspectorMethod
        {
            public string Name = "";
            public bool Static, Condition;
        }

        public void Initialize(IncrementalGeneratorInitializationContext context)
        {
            var components = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.ComponentAttribute",
                static (n, _) => n is StructDeclarationSyntax, static (c, _) => Describe(c, true));
            var events = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.EventAttribute",
                static (n, _) => n is StructDeclarationSyntax, static (c, _) => Describe(c, false, true));
            var telemetries = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.TelemetryEventAttribute",
                static (n, _) => n is StructDeclarationSyntax, static (c, _) => Describe(c, false, false, true));
            var structs = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.SchemaStructAttribute",
                static (n, _) => n is StructDeclarationSyntax, static (c, _) => Describe(c, false));
            var enums = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.SchemaEnumAttribute",
                static (n, _) => n is EnumDeclarationSyntax, static (c, _) => DescribeEnum(c));
            var shareds = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.SharedComponentAttribute",
                static (n, _) => n is StructDeclarationSyntax, static (c, _) => DescribeShared(c));
            var migrations = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.MigrationAttribute",
                static (n, _) => n is MethodDeclarationSyntax, static (c, _) => DescribeMigration(c));
            var actions = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.SequenceActionAttribute",
                static (n, _) => n is MethodDeclarationSyntax, static (c, _) => DescribeAction(c));
            var notSaved = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.NotSavedAttribute",
                static (n, _) => n is StructDeclarationSyntax or RecordDeclarationSyntax or VariableDeclaratorSyntax, static (c, _) => CheckNotSaved(c));
            context.RegisterSourceOutput(notSaved, static (spc, d) => { if (d != null) spc.ReportDiagnostic(d); });
            var carried = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.CarryOnHandoverAttribute",
                static (n, _) => n is StructDeclarationSyntax or RecordDeclarationSyntax, static (c, _) => CheckNotSaved(c));
            context.RegisterSourceOutput(carried, static (spc, d) => { if (d != null) spc.ReportDiagnostic(d); });
            var aot = context.AnalyzerConfigOptionsProvider.Select(static (o, _) =>
                (o.GlobalOptions.TryGetValue("build_property.JageAot", out var v) && v == "true") ||
                (o.GlobalOptions.TryGetValue("build_property.JageWeb", out var w) && w == "true"));
            // Jage.Game.targets sets it for the project's own code folder, whose assembly Play and a build start
            var ownCode = context.AnalyzerConfigOptionsProvider.Select(static (o, _) =>
                o.GlobalOptions.TryGetValue("build_property.JageGameProject", out var v) && v == "true");
            var started = context.CompilationProvider.Combine(ownCode).Select(static (p, _) => StartedGame(p.Left, p.Right));
            context.RegisterSourceOutput(started, static (spc, s) =>
            {
                foreach (var d in s.Told) spc.ReportDiagnostic(d);
                if (s.Name == ScriptsGame) spc.AddSource("Jage.ScriptsGame.g.cs", ScriptsGameSource);
            });
            var consentBoot = context.CompilationProvider.Combine(started).Select(static (p, _) =>
                p.Right.Name != null && p.Left.GetTypeByMetadataName("Jage.Framework.ConsentBoot") != null);
            context.RegisterSourceOutput(consentBoot, static (spc, enabled) =>
            {
                if (enabled) spc.AddSource("Jage.ConsentBoot.g.cs",
                    "#if !JAGE_SERVER\n[assembly: global::Jage.GameSystem(typeof(global::Jage.Framework.ConsentBoot))]\n#endif\n");
            });
            var screens = context.SyntaxProvider.ForAttributeWithMetadataName("Jage.Framework.ScreenAttribute",
                static (n, _) => n is ClassDeclarationSyntax,
                static (c, _) => c.TargetSymbol.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat));
            var game = context.CompilationProvider.Combine(started).Select(static (p, _) => (p.Right.Name, Modules: EngineModules(p.Left), Gate: StartGateType(p.Left))).Combine(screens.Collect());
            var eventsAndTelemetry = events.Collect().Combine(telemetries.Collect());
            var all = components.Collect().Combine(structs.Collect()).Combine(enums.Collect()).Combine(eventsAndTelemetry).Combine(aot).Combine(game).Combine(shareds.Collect()).Combine(migrations.Collect());
            // the editor folder's code registers no types (EditorCodeGuard refuses one) and compiles without pointers, which the table of types needs
            var editorCode = context.AnalyzerConfigOptionsProvider.Select(static (o, _) =>
                o.GlobalOptions.TryGetValue("build_property.JageEditor", out var v) && v == "true");
            context.RegisterSourceOutput(all.Combine(actions.Collect()).Combine(editorCode), static (spc, given) =>
            {
                if (given.Right) return;
                var (input, methods) = given.Left;
                var actions = new List<ActionModel>();
                var names = new HashSet<string>(System.StringComparer.Ordinal);
                foreach (var method in methods.OrderBy(m => m.Name, System.StringComparer.Ordinal))
                {
                    if (method.Error != null) spc.ReportDiagnostic(method.Error);
                    else if (!names.Add(method.Name)) spc.ReportDiagnostic(Diagnostic.Create(ActionTarget, method.Location,
                        method.Label, "duplicate action name " + method.Name));
                    else actions.Add(method);
                }
                var (((((((cs, ss), es), evPair), isAot), gameType), shs), migs) = input;
                var (evs, tels) = evPair;
                var orderedTels = tels.OrderBy(t => t.Name, System.StringComparer.Ordinal).ToList();
                var startGate = gameType.Left.Gate;
                if (startGate.Diagnostic != null) spc.ReportDiagnostic(startGate.Diagnostic);
                foreach (var t in shs)
                    foreach (var d in t.Diagnostics) spc.ReportDiagnostic(d);
                if (shs.Length != 0) spc.AddSource("Jage.Shared.g.cs", EmitShared(shs.Where(t => t.Diagnostics.Count == 0).ToImmutableArray()));
                var plain = es.Concat(ss).Concat(evs).Concat(orderedTels).Concat(cs).ToList();
                var lists = plain.SelectMany(t => t.Fields).Where(f => f.List != null).Select(f => f.List!).GroupBy(l => l.Name).Select(g => ListType(g.First()))
                    .OrderBy(l => l.Name, System.StringComparer.Ordinal);
                var types = es.Concat(lists).Concat(ss).Concat(evs).Concat(orderedTels).Concat(cs).ToList();
                foreach (var t in types)
                    foreach (var d in t.Diagnostics) spc.ReportDiagnostic(d);
                foreach (var m in migs)
                    if (m.Diagnostic != null) spc.ReportDiagnostic(m.Diagnostic);
                var validMigs = new List<MigrationModel>();
                foreach (var group in migs.Where(m => m.Diagnostic == null)
                    .OrderBy(m => m.TypeName, System.StringComparer.Ordinal).ThenBy(m => m.From).ThenBy(m => m.MethodFullName, System.StringComparer.Ordinal)
                    .GroupBy(m => m.TypeName, System.StringComparer.Ordinal))
                {
                    var seen = new HashSet<uint>();
                    MigrationModel? first = null;
                    foreach (var m in group)
                    {
                        first ??= m;
                        if (!seen.Add(m.From))
                        {
                            spc.ReportDiagnostic(Diagnostic.Create(MigrationTarget, m.Location, m.Label,
                                $"duplicate migration step for {m.TypeName} from version {m.From.ToString(CultureInfo.InvariantCulture)}"));
                            continue;
                        }
                        validMigs.Add(m);
                    }
                    if (first != null)
                    {
                        for (uint v = 1; v < first.TargetVersion; ++v)
                        {
                            if (!seen.Contains(v))
                                spc.ReportDiagnostic(Diagnostic.Create(MigrationTarget, first.Location, first.Label,
                                    $"migration ladder for {first.TypeName} (version {first.TargetVersion.ToString(CultureInfo.InvariantCulture)}) has a gap at version {v.ToString(CultureInfo.InvariantCulture)}"));
                        }
                    }
                }
                spc.AddSource("Jage.Generated.g.cs", Emit(types, validMigs, isAot, gameType.Left.Name, gameType.Left.Modules, gameType.Right, actions, startGate.Type));
            });
        }

        private static string? GameType(Compilation c)
        {
            foreach (var a in c.Assembly.GetAttributes())
                if (a.AttributeClass?.ToDisplayString() == "Jage.GameAttribute" && a.ConstructorArguments.Length == 1 && a.ConstructorArguments[0].Value is ITypeSymbol t)
                    return t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
            return null;
        }

        private const string ScriptsGame = "global::Jage.Generated.ScriptsGame";
        private const string ScriptsGameSource =
            "// <auto-generated> by Jage.Analyzers.SchemaGenerator </auto-generated>\n" +
            "[assembly: global::Jage.Game(typeof(" + ScriptsGame + "))]\n" +
            "namespace Jage.Generated {\n" +
            "// a project without a game class of its own: its entry adds the systems marked [assembly: Jage.GameSystem]\n" +
            "internal sealed class ScriptsGame : global::Jage.IGame { public void Setup(global::Jage.GameSetup game) { } }\n" +
            "}\n";

        // the class the entry starts: the named one, else the generated one where the project's own code has no game class; and what to tell of that code
        private static (string? Name, ImmutableArray<Diagnostic> Told) StartedGame(Compilation c, bool own)
        {
            if (GameType(c) is { } named) return (named, ImmutableArray<Diagnostic>.Empty);
            if (!own || c.GetTypeByMetadataName("Jage.IGame") is null) return (null, ImmutableArray<Diagnostic>.Empty);
            var types = OwnTypes(c.Assembly.GlobalNamespace).Where(t => c.IsSymbolAccessibleWithin(t, c.Assembly)).ToList();
            if (types.Find(t => Implements(t, "Jage.IGame")) is { } unnamed) return (null, ImmutableArray.Create(Tell(UnnamedGame, unnamed)));
            var marked = new HashSet<ISymbol?>(c.Assembly.GetAttributes()
                .Where(a => a.AttributeClass?.ToDisplayString() == "Jage.GameSystemAttribute" && a.ConstructorArguments.Length == 1)
                .Select(a => a.ConstructorArguments[0].Value as ISymbol), SymbolEqualityComparer.Default);
            return (ScriptsGame, types.Where(t => (Implements(t, "Jage.ISystem") || Implements(t, "Jage.IChunkSystem")) && !Implements(t, "Jage.IBehaviour") && !marked.Contains(t) &&
                    t.InstanceConstructors.Any(m => m.Parameters.Length == 0 && m.DeclaredAccessibility == Accessibility.Public) && !Made(c, t))
                .Select(t => Tell(IdleSystem, t)).ToImmutableArray());
        }

        // code that makes a system runs it itself: in Edit Mode or in a world of its own
        private static bool Made(Compilation c, INamedTypeSymbol t) => c.SyntaxTrees.Any(tree =>
        {
            var model = c.GetSemanticModel(tree);
            return tree.GetRoot().DescendantNodes().OfType<BaseObjectCreationExpressionSyntax>().Any(n => SymbolEqualityComparer.Default.Equals(model.GetTypeInfo(n).Type, t));
        });

        private static Diagnostic Tell(DiagnosticDescriptor what, INamedTypeSymbol t) => Diagnostic.Create(what, t.Locations.FirstOrDefault(), t.ToDisplayString());

        private static bool Implements(INamedTypeSymbol t, string contract) => t.AllInterfaces.Any(i => i.ToDisplayString() == contract);

        private static IEnumerable<INamedTypeSymbol> OwnTypes(INamespaceOrTypeSymbol within)
        {
            foreach (var member in within.GetMembers().OfType<INamespaceOrTypeSymbol>())
            {
                if (member is INamedTypeSymbol { IsAbstract: false, IsGenericType: false } t) yield return t;
                foreach (var inner in OwnTypes(member)) yield return inner;
            }
        }

        // the engine modules of the game's assembly and of every assembly it references, one per line in ordinal order
        private static string EngineModules(Compilation c)
        {
            var found = new SortedSet<string>(System.StringComparer.Ordinal);
            foreach (var assembly in c.SourceModule.ReferencedAssemblySymbols.Concat(new[] { c.Assembly }))
                foreach (var a in assembly.GetAttributes())
                    if (a.AttributeClass?.ToDisplayString() == "Jage.EngineModuleAttribute" && a.ConstructorArguments.Length == 1 && a.ConstructorArguments[0].Value is ITypeSymbol t)
                        found.Add(t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat));
            return string.Join("\n", found);
        }

        private static (string? Type, Diagnostic? Diagnostic) StartGateType(Compilation c)
        {
            foreach (var a in c.Assembly.GetAttributes())
            {
                if (a.AttributeClass?.ToDisplayString() != "Jage.StartGateAttribute" || a.ConstructorArguments.Length != 1 || a.ConstructorArguments[0].Value is not INamedTypeSymbol t) continue;
                var loc = a.ApplicationSyntaxReference?.GetSyntax().GetLocation() ?? Location.None;
                bool ok = t.DeclaredAccessibility is Accessibility.Public or Accessibility.Internal &&
                          t.GetMembers("BeforeWindow").OfType<IMethodSymbol>().Any(m =>
                              m.IsStatic && !m.IsGenericMethod && m.ReturnsVoid && m.Parameters.Length == 0 &&
                              m.DeclaredAccessibility is Accessibility.Public or Accessibility.Internal);
                if (!ok) return (null, Diagnostic.Create(StartGateTarget, loc, t.ToDisplayString()));
                return (t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat), null);
            }
            return (null, null);
        }

        internal static ulong Fnv(string s)
        {
            ulong h = 14695981039346656037UL;
            foreach (byte b in Encoding.UTF8.GetBytes(s)) { h ^= b; h *= 1099511628211UL; }
            return h;
        }

        private static string SchemaName(ISymbol type, AttributeData attr)
        {
            if (attr.ConstructorArguments.Length > 0 && attr.ConstructorArguments[0].Value is string n && n.Length > 0) return n;
            return type.Name;
        }

        private static bool Has(ISymbol s, string attribute) => s.GetAttributes().Any(a => a.AttributeClass?.ToDisplayString() == attribute);

        private static AttributeData? Attr(ISymbol s, string attribute) => s.GetAttributes().FirstOrDefault(a => a.AttributeClass?.ToDisplayString() == attribute);

        private static bool IsComponent(INamedTypeSymbol? t) =>
            t != null && (Has(t, "Jage.ComponentAttribute") || Attr(t, "Jage.SchemaAttribute") is { } a && a.NamedArguments.Any(n => n.Key == "Component" && n.Value.Value is true));

        // JAGE0007: a [NotSaved] mark outside a component or on a field the schema does not hold
        private static Diagnostic? CheckNotSaved(GeneratorAttributeSyntaxContext c)
        {
            if (c.TargetSymbol is INamedTypeSymbol t)
                return IsComponent(t) ? null : Diagnostic.Create(NotSavedTarget, ((TypeDeclarationSyntax)c.TargetNode).Identifier.GetLocation(), t.Name, c.Attributes[0].AttributeClass?.Name.Replace("Attribute", ""));
            if (c.TargetSymbol is IFieldSymbol f)
                return !f.IsStatic && !f.IsConst && IsComponent(f.ContainingType) ? null
                    : Diagnostic.Create(NotSavedTarget, ((VariableDeclaratorSyntax)c.TargetNode).Identifier.GetLocation(), f.ContainingType.Name + "." + f.Name, "NotSaved");
            return null;
        }

        private static bool TargetComponentInfo(ITypeSymbol t, out string typeName, out uint version)
        {
            typeName = "";
            version = 1;
            if (t is not INamedTypeSymbol nt) return false;
            if (Attr(nt, "Jage.ComponentAttribute") is { } ca)
            {
                typeName = SchemaName(nt, ca);
                if (ca.ConstructorArguments.Length > 1 && ca.ConstructorArguments[1].Value is uint v) version = v;
                return true;
            }
            if (Attr(nt, "Jage.SchemaAttribute") is { } sa && sa.NamedArguments.Any(n => n.Key == "Component" && n.Value.Value is true))
            {
                typeName = SchemaName(nt, sa);
                foreach (var n in sa.NamedArguments)
                    if (n.Key == "Version" && n.Value.Value is uint v) version = v;
                return true;
            }
            return false;
        }

        private static MigrationModel DescribeMigration(GeneratorAttributeSyntaxContext c)
        {
            var m = (IMethodSymbol)c.TargetSymbol;
            var loc = ((MethodDeclarationSyntax)c.TargetNode).Identifier.GetLocation();
            string label = m.ContainingType.Name + "." + m.Name;
            MigrationModel Fail(string why) => new() { Diagnostic = Diagnostic.Create(MigrationTarget, loc, label, why) };
            var attr = c.Attributes[0];
            if (attr.ConstructorArguments.Length != 2 || attr.ConstructorArguments[0].Value is not ITypeSymbol target || attr.ConstructorArguments[1].Value is not uint from)
                return Fail("needs typeof(T) and a source version");
            if (Unresolved(target)) return new() { Diagnostic = Diagnostic.Create(MigrationTarget, loc, label, "target type is unresolved") };
            if (from < 1) return Fail("source version must be at least 1");
            if (!TargetComponentInfo(target, out string typeName, out uint targetVersion))
                return Fail(target.Name + " is not a [Component] type");
            if (from >= targetVersion)
                return Fail($"source version {from.ToString(CultureInfo.InvariantCulture)} is at or above {typeName} version {targetVersion.ToString(CultureInfo.InvariantCulture)}");
            if (!m.IsStatic || !m.ReturnsVoid || m.IsGenericMethod || m.Parameters.Length != 1 || m.Parameters[0].RefKind != RefKind.None
                || m.Parameters[0].Type.ToDisplayString() != "System.Text.Json.Nodes.JsonObject")
                return Fail("signature must be static void M(System.Text.Json.Nodes.JsonObject)");
            if (m.DeclaredAccessibility is not (Accessibility.Public or Accessibility.Internal))
                return Fail("method must be public or internal");
            for (var ct = m.ContainingType; ct != null; ct = ct.ContainingType)
                if (ct.IsGenericType || ct.DeclaredAccessibility is not (Accessibility.Public or Accessibility.Internal))
                    return Fail("containing type " + ct.Name + " must be non-generic and public or internal");
            return new MigrationModel
            {
                TypeName = typeName,
                From = from,
                TargetVersion = targetVersion,
                Label = label,
                Location = loc,
                MethodFullName = m.ContainingType.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat) + "." + m.Name,
            };
        }

        private static TypeModel DescribeEnum(GeneratorAttributeSyntaxContext c)
        {
            var e = (INamedTypeSymbol)c.TargetSymbol;
            var m = new TypeModel { Name = SchemaName(e, c.Attributes[0]), Enum = true, FullName = e.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat) };
            m.Hash = Fnv(m.Name);
            foreach (var f in e.GetMembers().OfType<IFieldSymbol>())
                if (f.HasConstantValue) m.Entries.Add((f.Name, System.Convert.ToInt64(f.ConstantValue, CultureInfo.InvariantCulture)));
            return m;
        }

        private static TypeModel Describe(GeneratorAttributeSyntaxContext c, bool component, bool isEvent = false, bool isTelemetry = false)
        {
            var t = (INamedTypeSymbol)c.TargetSymbol;
            var attr = c.Attributes[0];
            var m = new TypeModel
            {
                Name = SchemaName(t, attr),
                Component = component,
                Event = isEvent,
                Telemetry = isTelemetry,
                CsName = t.Name,
                FullName = t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                Namespace = t.ContainingNamespace.IsGlobalNamespace ? "" : t.ContainingNamespace.ToDisplayString(),
            };
            m.Hash = Fnv(m.Name);
            if (attr.ConstructorArguments.Length > 1 && attr.ConstructorArguments[1].Value is uint v) m.Version = v;
            foreach (var named in attr.NamedArguments)
            {
                if (named.Key == "Route" && named.Value.Value is not null) m.Route = System.Convert.ToUInt32(named.Value.Value, CultureInfo.InvariantCulture);
                if (named.Key == "Enableable" && named.Value.Value is true) m.Enableable = component;
                if (named.Key == "Admission" && named.Value.Value is true) m.Admission = true;
                if (named.Key == "Category" && named.Value.Value is not null) m.TelemetryCategory = System.Convert.ToUInt32(named.Value.Value, CultureInfo.InvariantCulture);
            }
            m.Carry = component && Has(t, "Jage.CarryOnHandoverAttribute");
            m.NotSaved = m.Carry || (component && Has(t, "Jage.NotSavedAttribute"));
            var syntax = (StructDeclarationSyntax)c.TargetNode;
            if (m.Admission && (!isEvent || m.Route != 3))
            {
                m.Diagnostics.Add(Diagnostic.Create(AdmissionTarget, syntax.Identifier.GetLocation(), t.Name));
                m.Admission = false;
            }
            if (!syntax.Modifiers.Any(x => x.Text == "partial") || t.ContainingType != null)
                m.Diagnostics.Add(Diagnostic.Create(NotPartial, syntax.Identifier.GetLocation(), t.Name));
            foreach (var f in t.GetMembers().OfType<IFieldSymbol>())
            {
                if (f.IsStatic || f.IsConst) continue;
                if (Unresolved(f.Type)) continue;  // the compiler names the unknown type itself (CS0246)
                var fm = new FieldModel { CsName = f.Name };
                if (!Classify(f.Type, fm))
                {
                    m.Diagnostics.Add(Diagnostic.Create(FieldType, f.Locations.FirstOrDefault(), t.Name, f.Name, f.Type.ToDisplayString()));
                    continue;
                }
                if (isTelemetry && TelemetryFieldError(fm) is { } telErr)
                {
                    m.Diagnostics.Add(Diagnostic.Create(TelemetryFieldType, f.Locations.FirstOrDefault(), t.Name, f.Name, telErr));
                    continue;
                }
                if (Attr(f, "Jage.AssetTypeAttribute") is { } at && at.ConstructorArguments.Length == 1 && at.ConstructorArguments[0].Value is string tag)
                {
                    if (fm.Kind is "AssetRef" or "LocalizedAsset" || fm.Element.EndsWith(".AssetRef") || fm.Element.EndsWith(".LocalizedAsset")) fm.TypeHash = Hex(Fnv(tag));
                    else m.Diagnostics.Add(Diagnostic.Create(AssetTypeTarget, f.Locations.FirstOrDefault(), t.Name, f.Name));
                }
                uint flags = 0;
                if (Has(f, "Jage.ReplicatedAttribute")) flags |= 4;
                if (Has(f, "Jage.PredictedAttribute")) flags |= 12;
                if (Has(f, "Jage.InterpolatedAttribute")) flags |= 68;
                if (Has(f, "Jage.OwnerOnlyAttribute")) flags |= 132;
                if (Has(f, "Jage.NonOwnerOnlyAttribute")) flags |= 260;
                if (Has(f, "Jage.HiddenAttribute")) flags |= 16;
                if (Has(f, "Jage.NotSentAttribute")) flags |= 512;
                if (component && Has(f, "Jage.NotSavedAttribute")) flags |= 1024;
                if (Attr(f, "Jage.RangeAttribute") is { } r) { flags |= 3; fm.Min = Num(r.ConstructorArguments[0].Value); fm.Max = Num(r.ConstructorArguments[1].Value); }
                if (Attr(f, "Jage.MinAttribute") is { } lo) { flags |= 1; fm.Min = Num(lo.ConstructorArguments[0].Value); }
                if (Attr(f, "Jage.MaxAttribute") is { } hi) { flags |= 2; fm.Max = Num(hi.ConstructorArguments[0].Value); }
                if (Attr(f, "Jage.QuantizedAttribute") is { } qs && qs.ConstructorArguments.Length == 1)
                {
                    fm.QuantBits = "65534";
                    fm.QuantMin = Num(qs.ConstructorArguments[0].Value);
                    fm.QuantMax = "0";
                }
                else if (Attr(f, "Jage.QuantizedAttribute") is { } q)
                {
                    fm.QuantBits = System.Convert.ToUInt32(q.ConstructorArguments[0].Value, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture);
                    fm.QuantMin = Num(q.ConstructorArguments[1].Value);
                    fm.QuantMax = Num(q.ConstructorArguments[2].Value);
                }
                if (Attr(f, "Jage.PeriodAttribute") is { } pa) fm.Period = Num(pa.ConstructorArguments[0].Value);
                if (Has(f, "Jage.ReadOnlyAttribute")) flags |= 32;
                fm.Ui = FieldUi(f, t, m);
                fm.Flags = flags.ToString(CultureInfo.InvariantCulture);
                m.Fields.Add(fm);
            }
            TypeUi(t, m);
            return m;
        }

        // Inspector attributes (manual 14, "Inspector attributes"): "key=value" items joined by ';', in the order they stand
        private static string Clean(string? s) => (s ?? "").Replace(';', ',').Replace('\n', ' ').Replace('\r', ' ');

        private static string? Text(AttributeData a, int i) => i < a.ConstructorArguments.Length ? a.ConstructorArguments[i].Value as string : null;

        private static string? ContainerItem(AttributeData a, char eq)
        {
            switch (a.AttributeClass?.ToDisplayString())
            {
                case "Jage.GroupAttribute": return "group" + eq + Clean(Text(a, 0));
                case "Jage.FoldoutAttribute": return "foldout" + eq + Clean(Text(a, 0));
                case "Jage.TabAttribute": return "tab" + eq + Clean(Text(a, 0)) + "/" + Clean(Text(a, 1));
                case "Jage.RowAttribute": return "row" + eq + Clean(Text(a, 0));
            }
            return null;
        }

        private static string ConstantText(TypedConstant c)
        {
            if (c.Type is INamedTypeSymbol { TypeKind: TypeKind.Enum } e)
                foreach (var f in e.GetMembers().OfType<IFieldSymbol>())
                    if (f.HasConstantValue && Equals(System.Convert.ToInt64(f.ConstantValue, CultureInfo.InvariantCulture), System.Convert.ToInt64(c.Value, CultureInfo.InvariantCulture))) return f.Name;
            return c.Value switch
            {
                bool b => b ? "true" : "false",
                string str => Clean(str).Replace('|', ','),
                null => "",
                _ => Num(c.Value),
            };
        }

        private static IMethodSymbol? BoolMethod(INamedTypeSymbol owner, string name) =>
            owner.GetMembers(name).OfType<IMethodSymbol>().FirstOrDefault(x => x.MethodKind == MethodKind.Ordinary && x.Parameters.Length == 0 && !x.IsGenericMethod && x.ReturnType.SpecialType == SpecialType.System_Boolean);

        private static string Condition(AttributeData a, INamedTypeSymbol owner, TypeModel m)
        {
            string member = Clean(Text(a, 0));
            if (member == "play") return member;
            if (BoolMethod(owner, member) is { } method)
            {
                if (!m.Methods.Any(x => x.Name == member)) m.Methods.Add(new InspectorMethod { Name = member, Static = method.IsStatic, Condition = true });
                return member + "()";
            }
            if (a.ConstructorArguments.Length > 1 && a.ConstructorArguments[1].Kind == TypedConstantKind.Array && !a.ConstructorArguments[1].Values.IsDefaultOrEmpty)
                return member + "=" + string.Join("|", a.ConstructorArguments[1].Values.Select(ConstantText));
            return member;
        }

        private static string FieldUi(IFieldSymbol f, INamedTypeSymbol owner, TypeModel m)
        {
            var items = new List<string>();
            foreach (var a in f.GetAttributes())
            {
                if (ContainerItem(a, '=') is { } c) { items.Add(c); continue; }
                switch (a.AttributeClass?.ToDisplayString())
                {
                    case "Jage.OrderAttribute": items.Add("order=" + System.Convert.ToInt32(a.ConstructorArguments[0].Value, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture)); break;
                    case "Jage.KeyedAttribute": items.Add("keyed=" + Clean(Text(a, 0))); break;
                    case "Jage.LedgerAttribute": items.Add("ledger=" + Clean(Text(a, 0))); break;
                    case "Jage.LabelAttribute": items.Add("label=" + Clean(Text(a, 0))); break;
                    case "Jage.HideLabelAttribute": items.Add("hide_label"); break;
                    case "Jage.TitleAttribute": items.Add("title=" + Clean(Text(a, 0))); break;
                    case "Jage.InfoAttribute":
                        int kind = a.ConstructorArguments.Length > 1 ? System.Convert.ToInt32(a.ConstructorArguments[1].Value, CultureInfo.InvariantCulture) : 0;
                        items.Add((kind == 2 ? "error=" : kind == 1 ? "warning=" : "info=") + Clean(Text(a, 0)));
                        break;
                    case "Jage.ShowIfAttribute": items.Add("show_if=" + Condition(a, owner, m)); break;
                    case "Jage.HideIfAttribute": items.Add("hide_if=" + Condition(a, owner, m)); break;
                    case "Jage.EnableIfAttribute": items.Add("enable_if=" + Condition(a, owner, m)); break;
                    case "Jage.DisableIfAttribute": items.Add("disable_if=" + Condition(a, owner, m)); break;
                    case "Jage.TableAttribute": items.Add("table"); break;
                }
            }
            return string.Join(";", items);
        }

        private static void TypeUi(INamedTypeSymbol t, TypeModel m)
        {
            var items = new List<string>();
            foreach (var method in t.GetMembers().OfType<IMethodSymbol>())
            {
                if (method.MethodKind != MethodKind.Ordinary || Attr(method, "Jage.ButtonAttribute") is not { } b) continue;
                if (method.Parameters.Length != 0 || method.IsGenericMethod || !method.ReturnsVoid) continue;  // JAGE0013
                string label = Clean(Text(b, 0)).Replace('|', ',');
                var place = method.GetAttributes().Select(a => ContainerItem(a, ':')).Where(x => x != null).ToList();
                items.Add("button=" + method.Name + "|" + label + (place.Count != 0 ? "|" + string.Join(",", place) : ""));
                if (!m.Methods.Any(x => x.Name == method.Name)) m.Methods.Add(new InspectorMethod { Name = method.Name, Static = method.IsStatic });
            }
            if (Attr(t, "Jage.InspectorWindowAttribute") is { } w) items.Add("window=" + Clean(Text(w, 0)));
            m.Ui = string.Join(";", items);
        }

        // the byte size of a field a shared value may hold, null for any other type
        private static int? SharedSize(ITypeSymbol t)
        {
            if (t.TypeKind == TypeKind.Enum && t is INamedTypeSymbol e && Attr(t, "Jage.SchemaEnumAttribute") != null && e.EnumUnderlyingType != null) return SharedSize(e.EnumUnderlyingType);
            switch (t.SpecialType)
            {
                case SpecialType.System_Boolean: case SpecialType.System_SByte: case SpecialType.System_Byte: return 1;
                case SpecialType.System_Int16: case SpecialType.System_UInt16: return 2;
                case SpecialType.System_Int32: case SpecialType.System_UInt32: case SpecialType.System_Single: return 4;
                case SpecialType.System_Int64: case SpecialType.System_UInt64: case SpecialType.System_Double: return 8;
            }
            return t.ToDisplayString() is "Jage.Entity" or "Jage.EntityRef" or "Jage.AssetRef" or "Jage.StringId" ? 8 : null;
        }

        private static TypeModel DescribeShared(GeneratorAttributeSyntaxContext c)
        {
            var t = (INamedTypeSymbol)c.TargetSymbol;
            var m = new TypeModel
            {
                Name = SchemaName(t, c.Attributes[0]), Shared = true, CsName = t.Name,
                FullName = t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                Namespace = t.ContainingNamespace.IsGlobalNamespace ? "" : t.ContainingNamespace.ToDisplayString(),
            };
            m.Hash = Fnv(m.Name);
            var syntax = (StructDeclarationSyntax)c.TargetNode;
            if (!syntax.Modifiers.Any(x => x.Text == "partial") || t.ContainingType != null)
                m.Diagnostics.Add(Diagnostic.Create(NotPartial, syntax.Identifier.GetLocation(), t.Name));
            if (Attr(t, "System.Runtime.InteropServices.StructLayoutAttribute") is { } layout &&
                layout.ConstructorArguments.Length > 0 && layout.ConstructorArguments[0].Value is int kind && kind != 0)
                m.Diagnostics.Add(Diagnostic.Create(SharedLayout, syntax.Identifier.GetLocation(), t.Name, "use sequential layout"));
            int bytes = 0;
            foreach (var f in t.GetMembers().OfType<IFieldSymbol>())
            {
                if (f.IsStatic || f.IsConst) continue;
                if (f.IsImplicitlyDeclared || f.IsFixedSizeBuffer || f.RefKind != RefKind.None)
                {
                    m.Diagnostics.Add(Diagnostic.Create(SharedLayout, f.Locations.FirstOrDefault(), t.Name, "use ordinary fields"));
                    continue;
                }
                int? size = SharedSize(f.Type);
                if (size == null)
                {
                    m.Diagnostics.Add(Diagnostic.Create(SharedLayout, f.Locations.FirstOrDefault(), t.Name, "field " + f.Name + " has type " + f.Type.ToDisplayString()));
                    continue;
                }
                bytes = (bytes + size.Value - 1) / size.Value * size.Value + size.Value;
                m.Fields.Add(new FieldModel { CsName = f.Name, Size = f.Type.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat) });
            }
            if (bytes > 8) m.Diagnostics.Add(Diagnostic.Create(SharedLayout, syntax.Identifier.GetLocation(), t.Name, "its fields take " + bytes.ToString(CultureInfo.InvariantCulture) + " bytes"));
            return m;
        }

        // Pack and Unpack copy field by field, so padding bytes never reach the 64-bit value.
        private static string EmitShared(ImmutableArray<TypeModel> types)
        {
            var o = new StringBuilder();
            o.AppendLine("// <auto-generated> by Jage.Analyzers.SchemaGenerator </auto-generated>");
            o.AppendLine("#pragma warning disable CS1591");
            foreach (var t in types)
            {
                if (t.Namespace.Length != 0) o.Append("namespace ").Append(t.Namespace).AppendLine(" {");
                o.Append("unsafe partial struct ").Append(t.CsName).Append(" : global::Jage.ISharedComponent<").Append(t.FullName).AppendLine("> {");
                o.Append("    public static ulong TypeHash => ").Append(Hex(t.Hash)).AppendLine(";");
                o.Append("    public static ulong Pack(in ").Append(t.FullName).AppendLine(" value) {");
                o.AppendLine("        ulong v = 0; var c = value; byte* to = (byte*)&v; byte* from = (byte*)&c;");
                foreach (var f in t.Fields)
                    o.Append("        { long at = (byte*)&c.").Append(f.CsName).Append(" - from; if (at + sizeof(").Append(f.Size).Append(") <= 8) *(").Append(f.Size).Append("*)(to + at) = c.").Append(f.CsName).AppendLine("; }");
                o.AppendLine("        return v;");
                o.AppendLine("    }");
                o.Append("    public static ").Append(t.FullName).AppendLine(" Unpack(ulong value) {");
                o.Append("        ").Append(t.FullName).AppendLine(" c = default; byte* from = (byte*)&value; byte* to = (byte*)&c;");
                foreach (var f in t.Fields)
                    o.Append("        { long at = (byte*)&c.").Append(f.CsName).Append(" - to; if (at + sizeof(").Append(f.Size).Append(") <= 8) c.").Append(f.CsName).Append(" = *(").Append(f.Size).AppendLine("*)(from + at); }");
                o.AppendLine("        return c;");
                o.AppendLine("    }");
                o.AppendLine("}");
                if (t.Namespace.Length != 0) o.AppendLine("}");
            }
            return o.ToString();
        }

        private static string Num(object? v) => System.Convert.ToDouble(v, CultureInfo.InvariantCulture).ToString("R", CultureInfo.InvariantCulture);

        private static readonly Dictionary<string, string> Values = new()
        {
            ["Jage.Vec2"] = "Vec2", ["Jage.Vec3"] = "Vec3", ["Jage.Vec4"] = "Vec4", ["Jage.Quat"] = "Quat", ["Jage.Color"] = "Color",
            ["Jage.Vec3d"] = "Vec3d", ["Jage.Quatd"] = "Quatd", ["Jage.StringId"] = "StringId", ["Jage.EntityRef"] = "EntityRef",
            ["Jage.Entity"] = "EntityRef", ["Jage.AssetRef"] = "AssetRef", ["Jage.LocalizedString"] = "LocalizedString", ["Jage.LocalizedAsset"] = "LocalizedAsset",
        };

        private static string? Primitive(ITypeSymbol t) => t.SpecialType switch
        {
            SpecialType.System_Boolean => "Bool", SpecialType.System_SByte => "I8", SpecialType.System_Int16 => "I16", SpecialType.System_Int32 => "I32",
            SpecialType.System_Int64 => "I64", SpecialType.System_Byte => "U8", SpecialType.System_UInt16 => "U16", SpecialType.System_UInt32 => "U32",
            SpecialType.System_UInt64 => "U64", SpecialType.System_Single => "F32", SpecialType.System_Double => "F64", _ => null,
        };

        // kind, nested type hash; false when the schema cannot hold the type
        private static bool Element(ITypeSymbol t, out string kind, out string hash)
        {
            hash = "0UL";
            kind = Primitive(t) ?? "";
            if (kind.Length != 0) return true;
            if (Values.TryGetValue(t.ToDisplayString(), out var v)) { kind = v; return true; }
            if (t.TypeKind == TypeKind.Enum && Attr(t, "Jage.SchemaEnumAttribute") is { } ea)
            {
                kind = "Enum";
                hash = Hex(Fnv(SchemaName(t, ea)));
                return true;
            }
            var sa = Attr(t, "Jage.SchemaStructAttribute") ?? Attr(t, "Jage.ComponentAttribute");
            if (t.TypeKind == TypeKind.Struct && sa != null)
            {
                kind = "Struct";
                hash = Hex(Fnv(SchemaName(t, sa)));
                return true;
            }
            // an engine struct (generated with [Schema]) nests by its registered name
            if (t.TypeKind == TypeKind.Struct && EngineName(t) is { } engine)
            {
                kind = "Struct";
                hash = Hex(Fnv(engine));
                return true;
            }
            return false;
        }

        private static string? EngineName(ITypeSymbol t)
        {
            var a = Attr(t, "Jage.SchemaAttribute");
            if (a == null || a.ConstructorArguments.Length != 1 || a.ConstructorArguments[0].Value is not string name) return null;
            foreach (var n in a.NamedArguments)
                if ((n.Key == "Component" || n.Key == "Event" || n.Key == "Telemetry") && n.Value.Value is true) return null;
            return name;
        }

        private static string ElementName(ITypeSymbol e, string kind)
        {
            if (kind == "Struct") return (Attr(e, "Jage.SchemaStructAttribute") ?? Attr(e, "Jage.ComponentAttribute")) is { } sa ? SchemaName(e, sa) : EngineName(e)!;
            if (kind == "Enum") return SchemaName(e, Attr(e, "Jage.SchemaEnumAttribute")!);
            return kind;
        }

        // the struct a FixedList field registers: the length at 0, then the elements (the list's fields are private, its layout is fixed)
        private static TypeModel ListType(ListModel l)
        {
            var m = new TypeModel { Name = l.Name, FullName = l.FullName, Synthetic = true, Hash = Fnv(l.Name) };
            m.Fields.Add(new FieldModel { CsName = "length", Kind = "I32", Size = "(uint)sizeof(int)", Offset = "0", Flags = "0" });
            m.Fields.Add(new FieldModel
            {
                CsName = "items", Kind = l.ElementKind, TypeHash = l.ElementHash, Size = $"(uint)sizeof({l.ElementType})",
                Count = $"(uint)(sizeof({l.StorageType}) / sizeof({l.ElementType}))", Offset = "4", Flags = "0",
            });
            return m;
        }

        private static bool Unresolved(ITypeSymbol t) => t.TypeKind == TypeKind.Error
            || (t is INamedTypeSymbol n && n.TypeArguments.Any(Unresolved)) || (t is IArrayTypeSymbol a && Unresolved(a.ElementType));

        private static bool Classify(ITypeSymbol t, FieldModel fm, int depth = 0)
        {
            string type = t.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat);
            fm.CsType = type;
            fm.Size = $"(uint)sizeof({type})";
            if (t is INamedTypeSymbol n && n.IsGenericType && n.ConstructedFrom.ToDisplayString() == "Jage.Buffer<T>")
            {
                var e = n.TypeArguments[0];
                if (!Element(e, out var ek, out var eh)) return false;
                fm.Kind = "Buffer";
                fm.Element = $"(uint)global::Jage.Native.Kind.{ek}";
                fm.ElementSize = $"(uint)sizeof({e.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat)})";
                fm.TypeHash = eh;
                return true;
            }
            if (t is INamedTypeSymbol data && data.IsGenericType && data.ConstructedFrom.ToDisplayString() == "Jage.DataRef<T>")
            {
                fm.Kind = "U64";
                fm.IsDataRef = true;
                return true;
            }
            if (t is INamedTypeSymbol list && list.IsGenericType && list.ConstructedFrom.ToDisplayString() == "Jage.Collections.FixedList<T, TStorage>")
            {
                var e = list.TypeArguments[0];
                var storage = list.TypeArguments[1];
                if (!Element(e, out var ek, out var eh) || Attr(storage, "System.Runtime.CompilerServices.InlineArrayAttribute") is not { } sa) return false;
                string name = $"FixedList<{ElementName(e, ek)},{System.Convert.ToUInt32(sa.ConstructorArguments[0].Value, CultureInfo.InvariantCulture)}>";
                fm.Kind = "Struct";
                fm.TypeHash = Hex(Fnv(name));
                fm.List = new ListModel
                {
                    Name = name, FullName = type, ElementKind = ek, ElementHash = eh,
                    ElementType = e.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat), StorageType = storage.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat),
                };
                var elemModel = new FieldModel { CsName = "item" };
                if (Classify(e, elemModel, depth + 1)) fm.ListElement = elemModel;
                return true;
            }
            if (t is INamedTypeSymbol ia && Attr(ia, "System.Runtime.CompilerServices.InlineArrayAttribute") is { } inline)
            {
                var elem = ia.GetMembers().OfType<IFieldSymbol>().FirstOrDefault(f => !f.IsStatic);
                if (elem == null || !Element(elem.Type, out var ik, out var ih)) return false;
                fm.Kind = ik;
                fm.TypeHash = ih;
                fm.Count = System.Convert.ToUInt32(inline.ConstructorArguments[0].Value, CultureInfo.InvariantCulture).ToString(CultureInfo.InvariantCulture);
                fm.Size = $"(uint)sizeof({elem.Type.ToDisplayString(SymbolDisplayFormat.FullyQualifiedFormat)})";
                fm.InlineArray = true;
                PopulateTelemetryMeta(elem.Type, fm, depth);
                return true;
            }
            if (!Element(t, out var k, out var h)) return false;
            fm.Kind = k;
            fm.TypeHash = h;
            PopulateTelemetryMeta(t, fm, depth);
            return true;
        }

        private static uint StructSchemaVersion(INamedTypeSymbol st)
        {
            if ((Attr(st, "Jage.SchemaStructAttribute") ?? Attr(st, "Jage.ComponentAttribute")) is { } sa &&
                sa.ConstructorArguments.Length > 1 && sa.ConstructorArguments[1].Value is uint v) return v;
            if (Attr(st, "Jage.SchemaAttribute") is { } ea)
                foreach (var n in ea.NamedArguments)
                    if (n.Key == "Version" && n.Value.Value is uint ev) return ev;
            return 1u;
        }

        private static string? TelemetryFieldError(FieldModel fm, int depth = 0)
        {
            if (depth > 4) return "telemetry event struct nesting exceeds depth limit";
            if (fm.Kind == "Buffer")
                return "Jage.Buffer<T> holds engine-owned memory for ECS components; use FixedList<T, TStorage> or an [InlineArray] field in a [TelemetryEvent] (manual 51)";
            if (fm.Kind == "Struct")
            {
                if (fm.List != null)
                    return fm.ListElement == null ? "FixedList element type cannot be serialised in a [TelemetryEvent]" : TelemetryFieldError(fm.ListElement, depth + 1);
                if (fm.IsFixedText) return null;
                foreach (var sf in fm.NestedFields)
                    if (TelemetryFieldError(sf, depth + 1) is { } sub) return sub;
            }
            return null;
        }

        private static void PopulateTelemetryMeta(ITypeSymbol t, FieldModel fm, int depth)
        {
            if (depth > 4) return;
            if (fm.Kind == "Enum" && t is INamedTypeSymbol en)
            {
                foreach (var f in en.GetMembers().OfType<IFieldSymbol>())
                    if (f.HasConstantValue) fm.EnumEntries.Add((f.Name, System.Convert.ToInt64(f.ConstantValue, CultureInfo.InvariantCulture)));
            }
            else if (fm.Kind == "Struct" && t is INamedTypeSymbol st)
            {
                fm.NestedVersion = StructSchemaVersion(st);
                foreach (var sf in st.GetMembers().OfType<IFieldSymbol>())
                {
                    if (sf.IsStatic || sf.IsConst || Unresolved(sf.Type)) continue;
                    var child = new FieldModel { CsName = sf.Name };
                    if (Classify(sf.Type, child, depth + 1)) fm.NestedFields.Add(child);
                }
                string? sname = (Attr(st, "Jage.SchemaStructAttribute") ?? Attr(st, "Jage.ComponentAttribute")) is { } sa
                    ? SchemaName(st, sa) : EngineName(st);
                if (sname != null && sname.StartsWith("FixedString", System.StringComparison.Ordinal) &&
                    fm.NestedFields.Count == 2 &&
                    fm.NestedFields[0].CsName == "length" && fm.NestedFields[0].Kind == "U16" && !fm.NestedFields[0].InlineArray &&
                    fm.NestedFields[1].CsName == "bytes" && fm.NestedFields[1].Kind == "U8" && fm.NestedFields[1].InlineArray)
                    fm.IsFixedText = true;
            }
        }

        private static void EmitTelemetryJsonValue(StringBuilder o, FieldModel fm, string expr, string ind, int depth = 0)
        {
            switch (fm.Kind)
            {
                case "Bool": o.Append(ind).Append("w.WriteBooleanValue(").Append(expr).AppendLine(");"); break;
                case "I8": case "I16": case "I32": case "I64":
                    o.Append(ind).Append("w.WriteNumberValue((long)").Append(expr).AppendLine(");"); break;
                case "U8": case "U16": case "U32": case "U64":
                    if (fm.IsDataRef) o.Append(ind).Append("w.WriteNumberValue(").Append(expr).AppendLine(".Id);");
                    else o.Append(ind).Append("w.WriteNumberValue((ulong)").Append(expr).AppendLine(");");
                    break;
                case "F32":
                    o.Append(ind).Append("if (!float.IsFinite(").Append(expr).AppendLine(")) return \"\";");
                    o.Append(ind).Append("w.WriteNumberValue(").Append(expr).AppendLine(");"); break;
                case "F64":
                    o.Append(ind).Append("if (!double.IsFinite(").Append(expr).AppendLine(")) return \"\";");
                    o.Append(ind).Append("w.WriteNumberValue(").Append(expr).AppendLine(");"); break;
                case "Vec2": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteVec2(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Vec3": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteVec3(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Vec4": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteVec4(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Quat": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteQuat(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Color": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteColor(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Vec3d": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteVec3d(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "Quatd": o.Append(ind).Append("if (!global::Jage.Telemetry.WriteQuatd(w, ").Append(expr).AppendLine(")) return \"\";"); break;
                case "StringId":
                case "LocalizedString":
                case "LocalizedAsset":
                    o.Append(ind).Append("w.WriteStringValue(global::Jage.EngineMemory.Text(").Append(expr).AppendLine(") ?? \"\");"); break;
                case "EntityRef":
                    if (fm.CsType == "global::Jage.Entity")
                        o.Append(ind).Append("w.WriteStringValue(").Append(expr).AppendLine(".Id.ToString(global::System.Globalization.CultureInfo.InvariantCulture));");
                    else
                        o.Append(ind).Append("w.WriteStringValue(").Append(expr).AppendLine(".id.ToString(global::System.Globalization.CultureInfo.InvariantCulture));");
                    break;
                case "AssetRef":
                    o.Append(ind).Append("w.WriteStringValue(").Append(expr).AppendLine(".id.ToString(global::System.Globalization.CultureInfo.InvariantCulture));"); break;
                case "Enum":
                    if (fm.EnumEntries.Count > 0)
                    {
                        var seen = new HashSet<long>();
                        o.Append(ind).Append("switch ((long)").Append(expr).AppendLine(") {");
                        foreach (var (enName, enVal) in fm.EnumEntries)
                            if (seen.Add(enVal))
                                o.Append(ind).Append("    case ").Append(enVal.ToString(CultureInfo.InvariantCulture)).Append("L: w.WriteStringValue(").Append(Utf8Plain(enName)).AppendLine("); break;");
                        o.Append(ind).Append("    default: w.WriteNumberValue((long)").Append(expr).AppendLine("); break;");
                        o.Append(ind).AppendLine("}");
                    }
                    else
                    {
                        o.Append(ind).Append("w.WriteNumberValue((long)").Append(expr).AppendLine(");");
                    }
                    break;
                case "Struct":
                    if (fm.List != null && fm.ListElement != null)
                    {
                        string fl = "_fl" + depth.ToString(CultureInfo.InvariantCulture);
                        string cap = "_cap" + depth.ToString(CultureInfo.InvariantCulture);
                        string li = "_li" + depth.ToString(CultureInfo.InvariantCulture);
                        string el = "_el" + depth.ToString(CultureInfo.InvariantCulture);
                        o.Append(ind).AppendLine("{");
                        o.Append(ind).Append("    var ").Append(fl).Append(" = ").Append(expr).AppendLine(";");
                        o.Append(ind).AppendLine("    w.WriteStartObject();");
                        o.Append(ind).AppendLine("    w.WriteNumber(\"$v\", 1u);");
                        o.Append(ind).Append("    w.WriteNumber(\"length\", ").Append(fl).AppendLine(".Length);");
                        o.Append(ind).AppendLine("    w.WritePropertyName(\"items\");");
                        o.Append(ind).AppendLine("    w.WriteStartArray();");
                        o.Append(ind).Append("    int ").Append(cap).Append(" = ").Append(fm.CsType).AppendLine(".Capacity;");
                        o.Append(ind).Append("    for (int ").Append(li).Append(" = 0; ").Append(li).Append(" < ").Append(cap).Append("; ++").Append(li).AppendLine(") {");
                        o.Append(ind).Append("        var ").Append(el).Append(" = ").Append(li).Append(" < ").Append(fl).Append(".Length ? ").Append(fl).Append("[").Append(li).Append("] : default(").Append(fm.List.ElementType).AppendLine(");");
                        EmitTelemetryJsonValue(o, fm.ListElement, el, ind + "        ", depth + 1);
                        o.Append(ind).AppendLine("    }");
                        o.Append(ind).AppendLine("    w.WriteEndArray();");
                        o.Append(ind).AppendLine("    w.WriteEndObject();");
                        o.Append(ind).AppendLine("}");
                    }
                    else if (fm.IsFixedText)
                    {
                        o.Append(ind).Append("w.WriteStringValue(").Append(expr).AppendLine(".ToString());");
                    }
                    else
                    {
                        o.Append(ind).AppendLine("w.WriteStartObject();");
                        o.Append(ind).Append("w.WriteNumber(\"$v\", ").Append(fm.NestedVersion.ToString(CultureInfo.InvariantCulture)).AppendLine("u);");
                        foreach (var sf in fm.NestedFields)
                        {
                            o.Append(ind).Append("w.WritePropertyName(").Append(Utf8Plain(sf.CsName)).AppendLine(");");
                            EmitTelemetryJsonField(o, sf, expr + "." + sf.CsName, ind, depth + 1);
                        }
                        o.Append(ind).AppendLine("w.WriteEndObject();");
                    }
                    break;
                default:
                    o.Append(ind).AppendLine("return \"\";");
                    break;
            }
        }

        private static void EmitTelemetryJsonField(StringBuilder o, FieldModel fm, string expr, string ind, int depth = 0)
        {
            if (fm.InlineArray)
            {
                string idx = "_ai" + depth.ToString(CultureInfo.InvariantCulture);
                o.Append(ind).AppendLine("w.WriteStartArray();");
                o.Append(ind).Append("for (int ").Append(idx).Append(" = 0; ").Append(idx).Append(" < ").Append(fm.Count).Append("; ++").Append(idx).AppendLine(") {");
                EmitTelemetryJsonValue(o, fm, expr + "[" + idx + "]", ind + "    ", depth + 1);
                o.Append(ind).AppendLine("}");
                o.Append(ind).AppendLine("w.WriteEndArray();");
            }
            else
            {
                EmitTelemetryJsonValue(o, fm, expr, ind, depth);
            }
        }

        private static string Hex(ulong v) => "0x" + v.ToString("x16", CultureInfo.InvariantCulture) + "UL";

        private static string Utf8Plain(string s) => "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";

        private static string Utf8(string s) => "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\\0\"u8";

        private static int TweenComponents(string kind) => kind switch
        {
            "Bool" or "I8" or "I16" or "I32" or "U8" or "U16" or "U32" or "F32" or "F64" => 1,
            "Vec2" => 2,
            "Vec3" => 3,
            "Vec4" or "Quat" or "Color" => 4,
            _ => 0,
        };

        private static string Emit(List<TypeModel> types, List<MigrationModel> migrations, bool aot, string? game, string modules, ImmutableArray<string> screens, List<ActionModel> actions, string? startGate)
        {
            var o = new StringBuilder();
            o.AppendLine("// <auto-generated> by Jage.Analyzers.SchemaGenerator </auto-generated>");
            o.AppendLine("#pragma warning disable CS1591");
            foreach (var t in types.Where(t => !t.Enum && !t.Synthetic))
            {
                if (t.Namespace.Length != 0) o.Append("namespace ").Append(t.Namespace).AppendLine(" {");
                o.Append("partial struct ").Append(t.CsName)
                 .Append(t.Component ? (t.Enableable ? " : global::Jage.IComponent, global::Jage.IEnableable" : " : global::Jage.IComponent")
                         : t.Event ? " : global::Jage.IEvent"
                         : t.Telemetry ? " : global::Jage.ITelemetryEvent"
                         : " : global::Jage.ISchemaType")
                 .AppendLine(" {");
                o.Append("    public static ulong TypeHash => ").Append(Hex(t.Hash)).AppendLine(";");
                o.AppendLine("    public static ulong LayoutHash => global::Jage.Hosting.Layout.Of(TypeHash);");
                if (t.Telemetry)
                {
                    string cat = t.TelemetryCategory == 1 ? "Crash" : "Usage";
                    o.Append("    public static string TelemetryName => ").Append(Utf8Plain(t.Name)).AppendLine(";");
                    o.Append("    public static uint SchemaVersion => ").Append(t.Version.ToString(CultureInfo.InvariantCulture)).AppendLine("u;");
                    o.Append("    public static global::Jage.TelemetryCategory Category => global::Jage.TelemetryCategory.").Append(cat).AppendLine(";");
                    o.AppendLine("    public string ToTelemetryJson() {");
                    o.AppendLine("        using var buffer = new global::System.IO.MemoryStream();");
                    o.AppendLine("        using (var w = new global::System.Text.Json.Utf8JsonWriter(buffer)) {");
                    o.AppendLine("            w.WriteStartObject();");
                    o.AppendLine("            w.WriteNumber(\"$v\", SchemaVersion);");
                    foreach (var f in t.Fields)
                    {
                        o.Append("            w.WritePropertyName(").Append(Utf8Plain(f.CsName)).AppendLine(");");
                        EmitTelemetryJsonField(o, f, "this." + f.CsName, "            ");
                    }
                    o.AppendLine("            w.WriteEndObject();");
                    o.AppendLine("        }");
                    o.AppendLine("        return global::System.Text.Encoding.UTF8.GetString(buffer.ToArray());");
                    o.AppendLine("    }");
                    o.AppendLine("    public bool Record() => global::Jage.Telemetry.RecordJson(TelemetryName, ToTelemetryJson());");
                }
                foreach (var im in t.Methods)
                {
                    string call = im.Static ? t.FullName + "." + im.Name + "()" : "((" + t.FullName + "*)v)->" + im.Name + "()";
                    o.AppendLine("    [global::System.Runtime.InteropServices.UnmanagedCallersOnly]");
                    o.Append("    internal static unsafe int __JageInspector_").Append(im.Name).Append("(void* v) { try { ")
                     .Append(im.Condition ? "global::Jage.Hosting.InspectorCalls.EnterCondition(); return " + call + " ? 1 : 0;" : call + "; return 0;")
                     .Append(" } catch (global::System.Exception e) { return global::Jage.Hosting.InspectorCalls.Threw(").Append(Utf8Plain(t.Name + "." + im.Name)).Append(", e); }")
                     .AppendLine(im.Condition ? " finally { global::Jage.Hosting.InspectorCalls.LeaveCondition(); } }" : " }");
                }
                if (t.Component)
                {
                    foreach (var f in t.Fields)
                    {
                        int comps = (!f.InlineArray && f.Count == "1") ? TweenComponents(f.Kind) : 0;
                        if (comps == 0) continue;
                        string prop = f.CsName + "Field";
                        if (t.Fields.Any(other => other.CsName == prop)) continue;
                        o.Append("    public static unsafe global::Jage.FieldRef<").Append(f.CsType).Append("> ").Append(prop)
                         .Append(" { get { var _d = default(").Append(t.FullName).Append("); return new(TypeHash, (uint)((byte*)&_d.").Append(f.CsName)
                         .Append(" - (byte*)&_d), global::Jage.Native.Kind.").Append(f.Kind).Append(", ").Append(comps).AppendLine("); } }");
                    }
                }
                o.AppendLine("}");
                if (t.Namespace.Length != 0) o.AppendLine("}");
            }
            int fieldCount = types.Sum(t => t.Fields.Count), entryCount = types.Sum(t => t.Entries.Count);
            o.AppendLine("namespace Jage.Generated {");
            o.AppendLine("internal static unsafe class Types {");
            o.AppendLine("    private static byte* Z(System.ReadOnlySpan<byte> s) => (byte*)System.Runtime.CompilerServices.Unsafe.AsPointer(ref System.Runtime.InteropServices.MemoryMarshal.GetReference(s));");
            for (int i = 0; i < migrations.Count; ++i)
            {
                o.AppendLine("    [System.Runtime.InteropServices.UnmanagedCallersOnly]");
                o.Append("    private static int Migrate_").Append(i).Append("(void* user, byte* json, uint length, byte** outText, uint* outLength) => global::Jage.Hosting.MigrationTrampoline.Run(json, length, outText, outLength, &")
                 .Append(migrations[i].MethodFullName).AppendLine(");");
            }
            o.AppendLine("    /// <summary>Registers this assembly's schema types; false when the engine refuses the batch (the schema registry is full, or a reader held a changed type back past the bound). A brand-new type is found by every lookup from its registration on, so the next statement spawns it; a changed type registered inside a frame, on a worker thread or off the simulation owner thread queues until the next safe point, so spawning it in the same frame uses the old type (migrated at the safe point).</summary>");
            o.AppendLine("    public static bool Register() {");
            if (types.Count > 0)
            {
                o.Append("        global::Jage.Native.JageTypeDesc* types = stackalloc global::Jage.Native.JageTypeDesc[").Append(System.Math.Max(types.Count, 1)).AppendLine("];");
                o.Append("        global::Jage.Native.JageFieldDesc* fields = stackalloc global::Jage.Native.JageFieldDesc[").Append(System.Math.Max(fieldCount, 1)).AppendLine("];");
                o.Append("        global::Jage.Native.JageEnumEntry* entries = stackalloc global::Jage.Native.JageEnumEntry[").Append(System.Math.Max(entryCount, 1)).AppendLine("];");
                int fi = 0, ei = 0;
                for (int i = 0; i < types.Count; ++i)
                {
                    var t = types[i];
                    if (t.Enum)
                    {
                        int first = ei;
                        foreach (var (name, value) in t.Entries)
                            o.Append("        entries[").Append(ei++).Append("] = new() { name = Z(").Append(Utf8(name)).Append("), value = ").Append(value.ToString(CultureInfo.InvariantCulture)).AppendLine("L };");
                        o.Append("        types[").Append(i).Append("] = new() { name = Z(").Append(Utf8(t.Name)).Append("), flags = global::Jage.Native.Abi.JAGE_TYPE_ENUM, entries = entries + ")
                         .Append(first).Append(", entry_count = ").Append(t.Entries.Count).AppendLine(" };");
                        continue;
                    }
                    string d = "d" + i.ToString(CultureInfo.InvariantCulture);
                    o.Append("        var ").Append(d).Append(" = new ").Append(t.FullName).AppendLine("();");
                    int firstField = fi;
                    foreach (var f in t.Fields)
                    {
                        string offset = f.Offset ?? $"(byte*)&{d}.{f.CsName} - (byte*)&{d}";
                        o.Append("        fields[").Append(fi++).Append("] = new() { name = Z(").Append(Utf8(f.CsName)).Append("), kind = (uint)global::Jage.Native.Kind.").Append(f.Kind)
                         .Append(", offset = (uint)(").Append(offset).Append("), size = ").Append(f.Size).Append(", count = ").Append(f.Count)
                         .Append(", type = ").Append(f.TypeHash).Append(", element = ").Append(f.Element).Append(", element_size = ").Append(f.ElementSize)
                         .Append(", flags = ").Append(f.Flags).Append(", min = ").Append(f.Min).Append(", max = ").Append(f.Max)
                         .Append(", quant_bits = ").Append(f.QuantBits).Append(", quant_min = ").Append(f.QuantMin).Append(", quant_max = ").Append(f.QuantMax).Append(", period = ").Append(f.Period)
                         .Append(f.Ui.Length != 0 ? ", inspector = Z(" + Utf8(f.Ui) + ")" : "").AppendLine(" };");
                    }
                    o.Append("        types[").Append(i).Append("] = new() { name = Z(").Append(Utf8(t.Name)).Append("), version = ").Append(t.Version).Append(", size = (uint)sizeof(").Append(t.FullName)
                     .Append("), align = global::Jage.Hosting.Layout.AlignOf<").Append(t.FullName).Append(">(), flags = ").Append(TypeFlags(t))
                     .Append(", route = ").Append(t.Route).Append(t.Ui.Length != 0 ? ", inspector = Z(" + Utf8(t.Ui) + ")" : "")
                     .Append(", fields = fields + ").Append(firstField).Append(", field_count = ").Append(t.Fields.Count).Append(", defaults = &").Append(d).AppendLine(" };");
                }
                o.Append("        if (global::Jage.Engine.Api->type_register(types, ").Append(types.Count).AppendLine(") == 0) return false;");
                o.Append("        global::Jage.Hosting.Layout.Record(types, ").Append(types.Count).AppendLine(");");
                foreach (var t in types)
                    foreach (var im in t.Methods)
                        o.Append("        if (global::Jage.Engine.Api->inspector_method_register(Z(").Append(Utf8(t.Name)).Append("), Z(").Append(Utf8(im.Name)).Append("), &")
                         .Append(t.FullName).Append(".__JageInspector_").Append(im.Name).AppendLine(") == 0) return false;");
            }
            for (int i = 0; i < migrations.Count; ++i)
                o.Append("        if (global::Jage.Engine.Api->migration_register(Z(").Append(Utf8(migrations[i].TypeName)).Append("), ").Append(migrations[i].From).Append("u, &Migrate_").Append(i).AppendLine(", null) == 0) return false;");
            if (actions.Count > 0) EmitActions(o, actions);
            else o.AppendLine("        return true;");
            o.AppendLine("    }");
            o.AppendLine("}");
            EmitEntry(o, aot, game, modules, screens, startGate);
            o.AppendLine("}");
            return o.ToString();
        }

        private static string TypeFlags(TypeModel t)
        {
            if (t.Telemetry) return "global::Jage.Native.Abi.JAGE_TYPE_TELEMETRY" + (t.TelemetryCategory == 1 ? " | global::Jage.Native.Abi.JAGE_TYPE_TELEMETRY_CRASH" : "");
            if (!t.Component) return t.Event ? "global::Jage.Native.Abi.JAGE_TYPE_EVENT" + (t.Admission ? " | global::Jage.Native.Abi.JAGE_TYPE_ADMISSION" : "") : "0u";
            return "global::Jage.Native.Abi.JAGE_TYPE_COMPONENT" + (t.Enableable ? " | global::Jage.Native.Abi.JAGE_TYPE_ENABLEABLE" : "") + (t.NotSaved ? " | global::Jage.Native.Abi.JAGE_TYPE_NOT_SAVED" : "") +
                (t.Carry ? " | global::Jage.Native.Abi.JAGE_TYPE_CARRY_ON_HANDOVER" : "");
        }

        private static void EmitEntry(StringBuilder o, bool aot, string? game, string modules, ImmutableArray<string> screens, string? startGate)
        {
            if (game != null)
            {
                o.AppendLine("public static unsafe class GameEntry {");
                o.Append("    public static int Enter(nint api, nint sim, uint flags) => global::Jage.Hosting.GameRunner.Enter((global::Jage.Native.JageApi*)api, (global::Jage.Native.JageSim*)sim, flags, &Types.Register, new ")
                 .Append(game).Append(screens.Length == 0 ? "(), null" : "(), RegisterScreens").AppendLine(", EngineModules());");
                o.Append("    public static global::Jage.IEngineModule[] EngineModules() => [")
                 .Append(string.Join(", ", modules.Split('\n').Where(m => m.Length != 0).Select(m => "new " + m + "()"))).AppendLine("];");
                if (screens.Length != 0)
                {
                    o.AppendLine("    public static void RegisterScreens(global::Jage.GameSetup setup) {");
                    foreach (var screen in screens.OrderBy(s => s, System.StringComparer.Ordinal))
                        o.Append("        global::Jage.Framework.Menus.Register<").Append(screen).AppendLine(">(setup);");
                    o.AppendLine("    }");
                }
                if (aot)
                {
                    o.AppendLine("    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_entry\")]");
                    o.AppendLine("    public static int NativeEnter(global::Jage.Native.JageApi* api, global::Jage.Native.JageSim* sim, uint flags) => Enter((nint)api, (nint)sim, flags);");
                    o.AppendLine("    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_exit\")]");
                    o.AppendLine("    public static void NativeExit() => global::Jage.Hosting.GameRunner.Exit();");
                }
                o.AppendLine("}");
            }
            if (startGate != null)
            {
                o.AppendLine("public static unsafe class StartGateEntry {");
                o.Append("    public static int BeforeWindow(nint api) => global::Jage.Hosting.GameRunner.RunStartGate((global::Jage.Native.JageApi*)api, &")
                 .Append(startGate).AppendLine(".BeforeWindow);");
                if (aot)
                {
                    o.AppendLine("    [System.Runtime.InteropServices.UnmanagedCallersOnly(EntryPoint = \"jage_game_start_gate\")]");
                    o.AppendLine("    public static int NativeStartGate(global::Jage.Native.JageApi* api) => BeforeWindow((nint)api);");
                }
                o.AppendLine("}");
            }
        }
    }
}
