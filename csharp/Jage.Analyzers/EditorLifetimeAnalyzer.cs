// source: own, manual 22 "Allocation analysis"
using System.Collections.Immutable;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class EditorLifetimeAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Lifetime = new("JAGE0026", "Work outlives the editor extension",
            "{0} can keep the editor assembly alive after reload. Run the work in the editor callback and use events owned by the extension",
            "Jage.Correctness", DiagnosticSeverity.Error, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Lifetime);

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterCompilationStartAction(start =>
            {
                if (!start.Options.AnalyzerConfigOptionsProvider.GlobalOptions.TryGetValue("build_property.JageEditor", out var value) || value != "true") return;
                start.RegisterOperationAction(Check, OperationKind.ObjectCreation, OperationKind.Invocation, OperationKind.EventAssignment,
                    OperationKind.AnonymousFunction, OperationKind.LocalFunction, OperationKind.MethodReference);
                start.RegisterSymbolAction(c =>
                {
                    if (c.Symbol is IMethodSymbol { IsAsync: true, MethodKind: MethodKind.Ordinary } method)
                        c.ReportDiagnostic(Diagnostic.Create(Lifetime, method.Locations[0], "An async method"));
                }, SymbolKind.Method);
            });
        }

        private static bool Escapes(IMethodSymbol method)
        {
            string type = method.ContainingType.OriginalDefinition.ToDisplayString();
            return type switch
            {
                "System.IO.FileSystemWatcher" => method.Name == ".ctor",
                "System.Diagnostics.Process" => method.Name is ".ctor" or "Start",
                "System.Threading.Thread" => method.Name is ".ctor" or "Start" or "UnsafeStart",
                "System.Threading.ThreadPool" => method.Name.Contains("Queue") || method.Name.Contains("RegisterWait"),
                "System.Threading.Timer" or "System.Threading.PeriodicTimer" or "System.Timers.Timer" or
                "System.Windows.Forms.Timer" or "System.Windows.Threading.DispatcherTimer" => method.Name is ".ctor" or "Start" or "Change",
                "System.Threading.Tasks.Task" or "System.Threading.Tasks.Task<TResult>" =>
                    method.Name is ".ctor" or "Start" or "Run" or "RunSynchronously" or "ContinueWith" or "Delay",
                "System.Threading.Tasks.TaskFactory" or "System.Threading.Tasks.TaskFactory<TResult>" =>
                    method.Name is "StartNew" or "ContinueWhenAll" or "ContinueWhenAny",
                "System.Threading.Tasks.Parallel" => true,
                _ => false
            };
        }

        private static void Check(OperationAnalysisContext c)
        {
            string? why = c.Operation switch
            {
                IObjectCreationOperation { Constructor: { } method } when Escapes(method) => method.ContainingType.Name,
                IInvocationOperation inv when Escapes(inv.TargetMethod) => inv.TargetMethod.ContainingType.Name + "." + inv.TargetMethod.Name,
                IMethodReferenceOperation reference when Escapes(reference.Method) => reference.Method.Name,
                IEventAssignmentOperation { Adds: true, EventReference: IEventReferenceOperation { Event.IsStatic: true } } => "A static event subscription",
                IEventAssignmentOperation { Adds: true, EventReference: IEventReferenceOperation e }
                    when e.Event.ContainingType.ToDisplayString() is "System.AppDomain" or "System.Runtime.Loader.AssemblyLoadContext"
                    => e.Event.ContainingType.Name + "." + e.Event.Name,
                IAnonymousFunctionOperation { Symbol.IsAsync: true } or ILocalFunctionOperation { Symbol.IsAsync: true } => "An async callback",
                _ => null
            };
            if (why != null) c.ReportDiagnostic(Diagnostic.Create(Lifetime, c.Operation.Syntax.GetLocation(), why));
        }
    }
}
