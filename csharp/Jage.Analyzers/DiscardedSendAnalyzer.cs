using System.Collections.Immutable;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    // JAGE0012: a NetEvents.Send whose result is dropped loses the event it refused (before the welcome, after the close).
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class DiscardedSendAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0012", "Discarded event send",
            "the result of NetEvents.Send is discarded: a send before the client read its welcome or after the close returns false and queues nothing, so send again until it returns true",
            "Jage.Correctness", DiagnosticSeverity.Warning, true);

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
            if (target.Name != "Send" || target.ContainingType?.ToDisplayString() != "Jage.NetEvents") return;
            // a statement of the call alone drops the bool; an explicit `_ =` is the author's own choice
            if (inv.Parent is not IExpressionStatementOperation) return;
            c.ReportDiagnostic(Diagnostic.Create(Rule, inv.Syntax.GetLocation()));
        }
    }
}
