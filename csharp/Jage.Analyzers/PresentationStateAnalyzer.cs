using System.Collections.Immutable;
using System.Linq;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp.Syntax;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    // JAGE0009: presentation-only state (World.IsVisualReady, Assets.IsBound, AssetBind.Pending, Failed, IsDone, the particle state
    // queries of Jage.Particles.Particles) read from a simulation system or job.
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class PresentationStateAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0009", "Presentation-only query in simulation",
            "{0} is presentation-only and must not be called inside {1}: simulation state must not depend on when assets bind",
            "Jage.Determinism", DiagnosticSeverity.Error, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule);

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterOperationAction(CheckInvocation, OperationKind.Invocation);
            context.RegisterOperationAction(CheckProperty, OperationKind.PropertyReference);
        }

        private static readonly (string Type, string Member)[] Readers =
        {
            ("Jage.World", "IsVisualReady"), ("Jage.Assets", "IsBound"), ("Jage.AssetBind", "Pending"), ("Jage.AssetBind", "Failed"), ("Jage.AssetBind", "IsDone"),
            ("Jage.ParticleGraphs", "AliveCount"),
            ("Jage.Particles.Particles", "IsPlaying"), ("Jage.Particles.Particles", "IsPaused"), ("Jage.Particles.Particles", "IsStopped"),
            ("Jage.Particles.Particles", "IsEmitting"), ("Jage.Particles.Particles", "IsAlive"), ("Jage.Particles.Particles", "Time"),
            ("Jage.Particles.Particles", "Count"), ("Jage.Particles.Particles", "GetParticles"), ("Jage.Particles.Particles", "RandomSeed"),
            ("Jage.Particles.Particles", "CollisionDecalCount"),
        };

        private static string? ReaderName(ISymbol target)
        {
            var type = target.ContainingType?.ToDisplayString();
            foreach (var (t, m) in Readers)
                if (target.Name == m && type == t) return t.Substring(t.LastIndexOf('.') + 1) + "." + m;
            return null;
        }

        private static void Report(OperationAnalysisContext c, ISymbol target, SyntaxNode at)
        {
            var name = ReaderName(target);
            if (name == null) return;
            if (c.ContainingSymbol is not IMethodSymbol method) return;
            if (!IsSimulationMethod(method, c.Compilation)) return;
            c.ReportDiagnostic(Diagnostic.Create(Rule, at.GetLocation(), name, method.ContainingType.Name + "." + method.Name));
        }

        private static void CheckInvocation(OperationAnalysisContext c)
        {
            if (c.Operation is IInvocationOperation inv) Report(c, inv.TargetMethod, inv.Syntax);
        }

        private static void CheckProperty(OperationAnalysisContext c)
        {
            if (c.Operation is IPropertyReferenceOperation prop) Report(c, prop.Property, prop.Syntax);
        }

        private static bool IsSimulationMethod(IMethodSymbol m, Compilation compilation)
        {
            if (m.Name == "FixedUpdate") return true;
            if (m.Name == "Execute")
            {
                return m.ContainingType.AllInterfaces.Any(i =>
                {
                    var n = i.ToDisplayString();
                    return n == "Jage.IChunkSystem" || n == "Jage.IJobParallelFor";
                });
            }
            if (m.Name != "OnUpdate" && m.Name != "OnStart") return false;
            if (!m.ContainingType.AllInterfaces.Any(i => i.ToDisplayString() == "Jage.ISystem")) return false;
            return !DeclaresPresentationGroup(m.ContainingType, compilation);
        }

        private static bool DeclaresPresentationGroup(INamedTypeSymbol type, Compilation compilation)
        {
            var declare = type.GetMembers("Declare").OfType<IMethodSymbol>().FirstOrDefault(dm => dm.Parameters.Length == 1);
            if (declare == null) return false;
            foreach (var syntaxRef in declare.DeclaringSyntaxReferences)
            {
                var node = syntaxRef.GetSyntax();
                var model = compilation.GetSemanticModel(node.SyntaxTree);
                foreach (var call in node.DescendantNodes().OfType<InvocationExpressionSyntax>())
                {
                    if (model.GetSymbolInfo(call).Symbol is not IMethodSymbol callee) continue;
                    if (callee.Name != "Group" || callee.ContainingType?.ToDisplayString() != "Jage.SystemBuilder") continue;
                    if (call.ArgumentList.Arguments.Count != 1) continue;
                    var arg = model.GetConstantValue(call.ArgumentList.Arguments[0].Expression);
                    // SystemGroup.Presentation == 2
                    if (arg.HasValue && arg.Value is uint u && u == 2u) return true;
                }
            }
            return false;
        }
    }
}
