using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;

namespace Jage.Analyzers
{
    // JAGE0024: editor code inside game code. JAGE0025: a declaration of the game inside editor code.
    // A generator, since an analyser's diagnostics do not come out of a compile whose names are unknown, and a game has no reference to Jage.Editor.
    [Generator]
    public sealed class EditorCodeGuard : IIncrementalGenerator
    {
        public static readonly DiagnosticDescriptor EditorInGame = new("JAGE0024", "Editor code in a game",
            "Jage.Editor is for the project's editor folder, and this file is game code: move it there, no build carries that folder",
            "Jage.Correctness", DiagnosticSeverity.Error, true);
        public static readonly DiagnosticDescriptor GameInEditor = new("JAGE0025", "Declaration of the game in editor code",
            "{0} has the attribute [{1}] and stands in the editor folder, which no build carries, so the game would not know it: move it into the source folder",
            "Jage.Correctness", DiagnosticSeverity.Error, true);

        private static readonly string[] OfTheGame = { "Component", "SharedComponent", "SchemaStruct", "SchemaEnum", "Event", "TelemetryEvent", "Migration", "SequenceAction" };

        public void Initialize(IncrementalGeneratorInitializationContext context)
        {
            IncrementalValueProvider<bool> editor = context.AnalyzerConfigOptionsProvider.Select(static (o, _) => Set(o.GlobalOptions, "JageEditor"));
            IncrementalValueProvider<bool> game = context.AnalyzerConfigOptionsProvider.Select(static (o, _) => !Set(o.GlobalOptions, "JageEditor") && !Set(o.GlobalOptions, "JageSurface"));

            IncrementalValuesProvider<Location> named = context.SyntaxProvider.CreateSyntaxProvider(static (node, _) => NamesEditor(node), static (c, _) => c.Node.GetLocation());
            context.RegisterSourceOutput(named.Combine(game), static (spc, use) => { if (use.Right) spc.ReportDiagnostic(Diagnostic.Create(EditorInGame, use.Left)); });

            foreach (string attribute in OfTheGame)
            {
                var declared = context.SyntaxProvider.ForAttributeWithMetadataName("Jage." + attribute + "Attribute", static (_, _) => true,
                    static (c, _) => (c.TargetSymbol.Name, Attribute: c.Attributes[0].AttributeClass!.Name, Location: c.TargetSymbol.Locations.First()));
                context.RegisterSourceOutput(declared.Combine(editor), static (spc, use) =>
                {
                    if (use.Right) spc.ReportDiagnostic(Diagnostic.Create(GameInEditor, use.Left.Location, use.Left.Name, use.Left.Attribute.Substring(0, use.Left.Attribute.Length - "Attribute".Length)));
                });
            }
        }

        private static bool Set(Microsoft.CodeAnalysis.Diagnostics.AnalyzerConfigOptions options, string property)
            => options.TryGetValue("build_property." + property, out string? value) && value == "true";

        // Jage.Editor in a using directive, a type name or an expression
        private static bool NamesEditor(SyntaxNode node) => node switch
        {
            QualifiedNameSyntax q => q.Right.Identifier.ValueText == "Editor" && IsJage(q.Left),
            MemberAccessExpressionSyntax m => m.Name.Identifier.ValueText == "Editor" && m.IsKind(SyntaxKind.SimpleMemberAccessExpression) && IsJage(m.Expression),
            _ => false,
        };

        private static bool IsJage(SyntaxNode node) => node switch
        {
            IdentifierNameSyntax i => i.Identifier.ValueText == "Jage",
            AliasQualifiedNameSyntax a => a.Alias.Identifier.ValueText == "global" && a.Name.Identifier.ValueText == "Jage",
            _ => false,
        };
    }
}
