using System.Collections.Immutable;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;

namespace Jage.Analyzers
{
    // JAGE0013: an inspector attribute the inspector cannot honour (manual 14, "Inspector attributes").
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class InspectorAttributeAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0013", "Inspector attribute misuse",
            "{0}: {1} (manual 14, \"Inspector attributes\")", "Jage.Correctness", DiagnosticSeverity.Error, true);

        private static readonly ImmutableHashSet<string> FieldAttributes = ImmutableHashSet.Create(
            "Jage.GroupAttribute", "Jage.FoldoutAttribute", "Jage.TabAttribute", "Jage.RowAttribute", "Jage.OrderAttribute", "Jage.LabelAttribute",
            "Jage.HideLabelAttribute", "Jage.TitleAttribute", "Jage.InfoAttribute", "Jage.ReadOnlyAttribute", "Jage.ShowIfAttribute", "Jage.HideIfAttribute",
            "Jage.EnableIfAttribute", "Jage.DisableIfAttribute", "Jage.TableAttribute");
        private static readonly ImmutableHashSet<string> Containers = ImmutableHashSet.Create(
            "Jage.GroupAttribute", "Jage.FoldoutAttribute", "Jage.TabAttribute", "Jage.RowAttribute");
        private static readonly ImmutableHashSet<string> Conditions = ImmutableHashSet.Create(
            "Jage.ShowIfAttribute", "Jage.HideIfAttribute", "Jage.EnableIfAttribute", "Jage.DisableIfAttribute");

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule);

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterSymbolAction(CheckField, SymbolKind.Field);
            context.RegisterSymbolAction(CheckMethod, SymbolKind.Method);
            context.RegisterSymbolAction(CheckType, SymbolKind.NamedType);
        }

        private static string Name(AttributeData a) => a.AttributeClass?.ToDisplayString() ?? "";

        private static bool SchemaType(INamedTypeSymbol? t) =>
            t != null && t.TypeKind == TypeKind.Struct && t.GetAttributes().Any(a => Name(a) is "Jage.ComponentAttribute" or "Jage.SchemaStructAttribute" or "Jage.EventAttribute" or "Jage.TelemetryEventAttribute" or "Jage.SchemaAttribute");

        private static void Report(SymbolAnalysisContext c, ISymbol at, string what, string why)
        {
            foreach (var l in at.Locations)
                if (l.IsInSource) { c.ReportDiagnostic(Diagnostic.Create(Rule, l, what, why)); return; }
        }

        private static string? Text(AttributeData a, int i) => i < a.ConstructorArguments.Length ? a.ConstructorArguments[i].Value as string : null;

        private static void CheckNames(SymbolAnalysisContext c, ISymbol s, string label, AttributeData a)
        {
            if (!Containers.Contains(Name(a))) return;
            string kind = Name(a).Substring(5, Name(a).Length - 14).ToLowerInvariant();
            for (int i = 0; i < a.ConstructorArguments.Length; ++i)
            {
                string? n = Text(a, i);
                if (string.IsNullOrEmpty(n)) Report(c, s, label, "[" + Name(a).Substring(5, Name(a).Length - 14) + "] needs a name");
                else if (kind == "tab" && n!.Contains('/')) Report(c, s, label, "[Tab] names its strip and tab without a slash");
                else if (n!.IndexOfAny(new[] { ',', ':', ';', '|', '=' }) >= 0) Report(c, s, label, "[" + Name(a).Substring(5, Name(a).Length - 14) + "] names its container without , : ; | or =");
            }
        }

        private static void CheckField(SymbolAnalysisContext c)
        {
            var f = (IFieldSymbol)c.Symbol;
            var mine = f.GetAttributes().Where(a => FieldAttributes.Contains(Name(a))).ToList();
            if (mine.Count == 0) return;
            string label = f.ContainingType.Name + "." + f.Name;
            if (f.IsStatic || f.IsConst || !SchemaType(f.ContainingType))
            {
                Report(c, f, label, "inspector attributes apply to instance fields of [Component], [SchemaStruct] and [Event] structs");
                return;
            }
            foreach (var a in mine)
            {
                CheckNames(c, f, label, a);
                if (Conditions.Contains(Name(a)))
                {
                    string member = Text(a, 0) ?? "";
                    bool values = a.ConstructorArguments.Length > 1 && a.ConstructorArguments[1].Kind == TypedConstantKind.Array && !a.ConstructorArguments[1].Values.IsDefaultOrEmpty;
                    if (member == "play")
                    {
                        if (f.ContainingType.GetMembers("play").OfType<IFieldSymbol>().Any(x => !x.IsStatic))
                            Report(c, f, label, "a condition names play, which is InspectorCondition.PlayMode and never the field play");
                        continue;
                    }
                    var field = f.ContainingType.GetMembers(member).OfType<IFieldSymbol>().FirstOrDefault(x => !x.IsStatic && !x.IsConst);
                    var method = f.ContainingType.GetMembers(member).OfType<IMethodSymbol>()
                        .FirstOrDefault(x => x.MethodKind == MethodKind.Ordinary && x.Parameters.Length == 0 && !x.IsGenericMethod && x.ReturnType.SpecialType == SpecialType.System_Boolean);
                    if (field == null && method == null)
                        Report(c, f, label, "the condition names " + member + ", which is no field and no bool method without parameters of " + f.ContainingType.Name);
                    else if (method != null && values)
                        Report(c, f, label, "the condition method " + member + " takes no values");
                }
                if (Name(a) == "Jage.TableAttribute")
                {
                    bool ok = f.Type is INamedTypeSymbol n && n.IsGenericType && n.ConstructedFrom.ToDisplayString() == "Jage.Buffer<T>" &&
                              n.TypeArguments[0] is INamedTypeSymbol e && e.GetAttributes().Any(x => Name(x) == "Jage.SchemaStructAttribute");
                    if (!ok) Report(c, f, label, "[Table] applies to a Jage.Buffer of [SchemaStruct] values");
                }
            }
        }

        private static void CheckMethod(SymbolAnalysisContext c)
        {
            var m = (IMethodSymbol)c.Symbol;
            var button = m.GetAttributes().FirstOrDefault(a => Name(a) == "Jage.ButtonAttribute");
            var placed = m.GetAttributes().Where(a => Containers.Contains(Name(a))).ToList();
            if (button == null && placed.Count == 0) return;
            string label = m.ContainingType.Name + "." + m.Name;
            if (button == null) { Report(c, m, label, "a group, foldout, tab or row on a method places a [Button]; the method has none"); return; }
            if (!SchemaType(m.ContainingType)) Report(c, m, label, "[Button] applies to methods of [Component], [SchemaStruct] and [Event] structs");
            else if (m.Parameters.Length != 0 || m.IsGenericMethod || !m.ReturnsVoid) Report(c, m, label, "[Button] needs a method without parameters or type parameters that returns void");
            foreach (var a in placed) CheckNames(c, m, label, a);
        }

        private static void CheckType(SymbolAnalysisContext c)
        {
            var t = (INamedTypeSymbol)c.Symbol;
            if (!t.GetAttributes().Any(a => Name(a) == "Jage.InspectorWindowAttribute")) return;
            if (t.TypeKind != TypeKind.Struct || !t.GetAttributes().Any(a => Name(a) == "Jage.SchemaStructAttribute"))
                Report(c, t, t.Name, "[InspectorWindow] applies to a [SchemaStruct]");
        }
    }
}
