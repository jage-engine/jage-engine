using System.Collections.Generic;
using System.Collections.Immutable;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    // JAGE0021: `new T()` of an engine type gives the registered defaults since this release and gave zeros before (manual 22, "New values").
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class NewDefaultsAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0021", "New engine value starts from its defaults",
            "new {0} now starts the members it leaves out at their defaults and not at 0: {1}. Name a member that has to be 0, or write default({0}) with {{ ... }} for the old value. This note is in this release only and goes with the next.",
            "Jage.Migration", DiagnosticSeverity.Info, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule);

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterCompilationStartAction(start =>
            {
                if (start.Compilation.GetTypeByMetadataName("Jage.NewDefaultsAttribute") is not { } mark) return;
                start.RegisterOperationAction(c => Check(c, mark), OperationKind.ObjectCreation);
            });
        }

        private static void Check(OperationAnalysisContext c, INamedTypeSymbol mark)
        {
            var made = (IObjectCreationOperation)c.Operation;
            if (made.Type is not { TypeKind: TypeKind.Struct } type || made.Constructor is not { Parameters.Length: 0 }) return;
            AttributeData? changes = type.GetAttributes().FirstOrDefault(a => SymbolEqualityComparer.Default.Equals(a.AttributeClass, mark));
            if (changes == null || changes.ConstructorArguments.Length != 1) return;
            var named = new HashSet<string>();
            Collect(made.Initializer, "", named);
            if (made.Parent is IWithOperation with && with.Operand == made) Collect(with.Initializer, "", named);
            // path, zero and default of each member
            var rows = changes.ConstructorArguments[0].Values;
            var left = new List<string>();
            for (int i = 0; i + 2 < rows.Length; i += 3)
                if (rows[i].Value is string path && !Covered(path, named)) left.Add($"{path} {rows[i + 1].Value} -> {rows[i + 2].Value}");
            if (left.Count != 0) c.ReportDiagnostic(Diagnostic.Create(Rule, made.Syntax.GetLocation(), type.Name, string.Join(", ", left)));
        }

        private static void Collect(IObjectOrCollectionInitializerOperation? initializer, string path, HashSet<string> named)
        {
            if (initializer == null) return;
            foreach (IOperation o in initializer.Initializers)
                if (o is ISimpleAssignmentOperation { Target: IFieldReferenceOperation set }) named.Add(path + set.Field.Name);
                else if (o is IMemberInitializerOperation { InitializedMember: IFieldReferenceOperation inner } nested) Collect(nested.Initializer, path + inner.Field.Name + ".", named);
        }

        // a member set as a whole covers what lies in it
        private static bool Covered(string path, HashSet<string> named)
        {
            for (int dot = path.IndexOf('.'); dot >= 0; dot = path.IndexOf('.', dot + 1))
                if (named.Contains(path.Substring(0, dot))) return true;
            return named.Contains(path);
        }
    }
}
