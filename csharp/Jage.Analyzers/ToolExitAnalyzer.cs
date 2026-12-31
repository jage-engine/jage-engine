using System.Collections.Immutable;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    // JAGE0011: Environment.Exit or FailFast inside a [Tool] method ends the editor or the MCP server that runs it.
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class ToolExitAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0011", "Process exit in a tool",
            "Environment.{0} inside the tool {1} ends the editor or the MCP server that runs it: return an exit code (int) instead",
            "Jage.Correctness", DiagnosticSeverity.Error, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule);

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterOperationAction(CheckInvocation, OperationKind.Invocation);
        }

        private static void CheckInvocation(OperationAnalysisContext c)
        {
            if (c.Operation is not IInvocationOperation inv) return;
            IMethodSymbol target = inv.TargetMethod;
            if (target.Name != "Exit" && target.Name != "FailFast") return;
            if (target.ContainingType?.ToDisplayString() != "System.Environment") return;
            IMethodSymbol? tool = ToolMethod(c.ContainingSymbol);
            if (tool == null) return;
            c.ReportDiagnostic(Diagnostic.Create(Rule, inv.Syntax.GetLocation(), target.Name, tool.ContainingType.Name + "." + tool.Name));
        }

        // the [Tool] method the call sits in, also through its lambdas and local functions
        private static IMethodSymbol? ToolMethod(ISymbol? symbol)
        {
            for (ISymbol? s = symbol; s != null; s = s.ContainingSymbol)
            {
                if (s is not IMethodSymbol m) continue;
                foreach (AttributeData a in m.GetAttributes())
                    if (a.AttributeClass?.ToDisplayString() == "Jage.ToolAttribute") return m;
            }
            return null;
        }
    }
}
