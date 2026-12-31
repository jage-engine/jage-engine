using System.Collections.Immutable;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    // JAGE0010: capturing lambda or instance-method delegate passed to Tween.On* or Tweens.Delay allocates per start.
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class TweenCallbackAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0010", "Allocating tween callback",
            "{0} passed to {1} allocates on the managed heap: pass state and a static lambda or static method instead",
            "Jage.Performance", DiagnosticSeverity.Warning, true);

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
            var method = inv.TargetMethod;
            var type = method.ContainingType?.ToDisplayString();
            bool match = (type == "Jage.Tweens.Tween" && method.Name.StartsWith("On"))
                || (type == "Jage.Tweens.Tweens" && method.Name == "Delay");
            if (!match) return;

            string targetName = method.ContainingType!.Name + "." + method.Name;
            foreach (var arg in inv.Arguments)
            {
                var value = UnwrapConversion(arg.Value);
                if (value is IDelegateCreationOperation del)
                {
                    if (del.Target is IAnonymousFunctionOperation anon)
                    {
                        if (Captures(anon))
                            c.ReportDiagnostic(Diagnostic.Create(Rule, arg.Syntax.GetLocation(), "a capturing lambda", targetName));
                    }
                    else if (del.Target is IMethodReferenceOperation mref)
                    {
                        if (!mref.Method.IsStatic)
                            c.ReportDiagnostic(Diagnostic.Create(Rule, arg.Syntax.GetLocation(), "an instance method delegate", targetName));
                    }
                }
                else if (value is IAnonymousFunctionOperation anon && Captures(anon))
                {
                    c.ReportDiagnostic(Diagnostic.Create(Rule, arg.Syntax.GetLocation(), "a capturing lambda", targetName));
                }
            }
        }

        private static IOperation UnwrapConversion(IOperation op)
        {
            while (op is IConversionOperation conv) op = conv.Operand;
            return op;
        }

        private static bool OwnedBy(ISymbol symbol, IMethodSymbol lambda)
        {
            for (var s = symbol.ContainingSymbol; s != null; s = s.ContainingSymbol)
                if (lambda.Equals(s, SymbolEqualityComparer.Default)) return true;
            return false;
        }

        private static bool Captures(IAnonymousFunctionOperation f) => !f.Symbol.IsStatic && f.Body.Descendants().Any(d =>
            d is IInstanceReferenceOperation
            || (d is ILocalReferenceOperation l && !OwnedBy(l.Local, f.Symbol))
            || (d is IParameterReferenceOperation p && !OwnedBy(p.Parameter, f.Symbol)));
    }
}
