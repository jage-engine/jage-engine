using System;
using System.Collections.Immutable;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;

namespace Jage.Analyzers
{
    // JAGE0005: a name another assembly sees in JAGE's own surface (a project with JageSurface set: Jage.Runtime, Jage.Testing) says Unity.
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class SurfaceNameAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0005", "Unity in a name of JAGE's surface",
            "{0} '{1}' has Unity in its name: JAGE's surface uses JAGE's names and frame",
            "Jage.Naming", DiagnosticSeverity.Error, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule);

        public override void Initialize(AnalysisContext context)
        {
            // the generated component and ABI surface is part of the assembly too
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.Analyze | GeneratedCodeAnalysisFlags.ReportDiagnostics);
            context.EnableConcurrentExecution();
            context.RegisterCompilationStartAction(start =>
            {
                start.Options.AnalyzerConfigOptionsProvider.GlobalOptions.TryGetValue("build_property.JageSurface", out var surface);
                if (!string.Equals(surface, "true", StringComparison.OrdinalIgnoreCase)) return;
                start.RegisterSymbolAction(Check, SymbolKind.Namespace, SymbolKind.NamedType, SymbolKind.Method, SymbolKind.Property, SymbolKind.Field, SymbolKind.Event);
            });
        }

        private static void Check(SymbolAnalysisContext c)
        {
            var s = c.Symbol;
            if (s.IsImplicitlyDeclared) return;
            if (s is IMethodSymbol { MethodKind: not (MethodKind.Ordinary or MethodKind.UserDefinedOperator or MethodKind.Conversion or MethodKind.Constructor) }) return;
            if (s is not INamespaceSymbol && !Visible(s)) return;
            if (s is not IMethodSymbol { MethodKind: MethodKind.Constructor }) Report(c, s, Kind(s), s.ToDisplayString());
            // the names a caller sees in the signature: parameters, type parameters, a delegate's parameters
            var parameters = s switch
            {
                IMethodSymbol m => m.Parameters,
                IPropertySymbol p => p.Parameters,
                INamedTypeSymbol { DelegateInvokeMethod: { } invoke } => invoke.Parameters,
                _ => ImmutableArray<IParameterSymbol>.Empty,
            };
            foreach (var p in parameters) Report(c, p, "parameter", s.ToDisplayString() + " " + p.Name);
            var typeParameters = s switch
            {
                IMethodSymbol m => m.TypeParameters,
                INamedTypeSymbol t => t.TypeParameters,
                _ => ImmutableArray<ITypeParameterSymbol>.Empty,
            };
            foreach (var t in typeParameters) Report(c, t, "type parameter", s.ToDisplayString() + " " + t.Name);
        }

        private static void Report(SymbolAnalysisContext c, ISymbol s, string kind, string name)
        {
            if (!SaysUnity(s.Name)) return;
            foreach (var at in s.Locations)
                if (at.IsInSource) c.ReportDiagnostic(Diagnostic.Create(Rule, at, kind, name));
        }

        // "unity" in any case where a word starts: UnityFrame, SetUnity, TUnity, unity_layer, UNITY_X, unityScale; not Community or OPPORTUNITY
        public static bool SaysUnity(string name)
        {
            for (int i = name.IndexOf("unity", StringComparison.OrdinalIgnoreCase); i >= 0; i = name.IndexOf("unity", i + 1, StringComparison.OrdinalIgnoreCase))
            {
                char prev = i > 0 ? name[i - 1] : '_';
                if (!char.IsLetter(prev) || char.IsUpper(name[i]) && (char.IsLower(prev) || char.IsLower(name[i + 1]))) return true;
            }
            return false;
        }

        // public or protected all the way out: what a game or converted code can name
        private static bool Visible(ISymbol s)
        {
            for (var x = s; x != null && x is not INamespaceSymbol; x = x.ContainingSymbol)
                if (x.DeclaredAccessibility is not (Accessibility.Public or Accessibility.Protected or Accessibility.ProtectedOrInternal)) return false;
            return true;
        }

        private static string Kind(ISymbol s) => s switch
        {
            INamespaceSymbol => "namespace",
            INamedTypeSymbol => "type",
            IFieldSymbol { ContainingType.TypeKind: TypeKind.Enum } => "enum value",
            _ => "member",
        };
    }
}
