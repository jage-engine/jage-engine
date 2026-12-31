using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Collections.Immutable;
using System.Linq;
using System.Threading;
using Microsoft.CodeAnalysis;
using Microsoft.CodeAnalysis.CSharp;
using Microsoft.CodeAnalysis.CSharp.Syntax;
using Microsoft.CodeAnalysis.Diagnostics;
using Microsoft.CodeAnalysis.Operations;

namespace Jage.Analyzers
{
    [DiagnosticAnalyzer(LanguageNames.CSharp)]
    public sealed class AllocationAnalyzer : DiagnosticAnalyzer
    {
        public static readonly DiagnosticDescriptor Rule = new("JAGE0001", "Allocation in a system update",
            "{0} allocates on the managed heap inside {1}: per-frame code runs allocation-free (pool, stackalloc, NativeList, a static readonly field)",
            "Jage.Performance", DiagnosticSeverity.Warning, true);

        public static readonly DiagnosticDescriptor Reached = new("JAGE0018", "Allocation reached from a system update",
            "{0} allocates on the managed heap inside {1}{2}: per-frame code runs allocation-free, or mark a method that runs per event [PerEvent(\"why\")]",
            "Jage.Performance", DiagnosticSeverity.Info, true, customTags: new[] { WellKnownDiagnosticTags.CompilationEnd });

        public static readonly DiagnosticDescriptor BlankReason = new("JAGE0019", "PerEvent without a reason",
            "PerEvent on {0} needs its reason: why the method runs per event and not per frame",
            "Jage.Performance", DiagnosticSeverity.Error, true);

        public static readonly DiagnosticDescriptor Summary = new("JAGE0016", "Allocations reached from system updates",
            "{0}: {1} (JAGE0018); Visual Studio shows them with the entire-solution analysis scope, and <JageReachedAllocations>warning</JageReachedAllocations> in Directory.Build.props lists them in every build",
            "Jage.Performance", DiagnosticSeverity.Warning, true, customTags: new[] { WellKnownDiagnosticTags.CompilationEnd });

        public static readonly DiagnosticDescriptor EveryRun = new("JAGE0017", "PerEvent method called on every run",
            "PerEvent {0} is called on every run of {1}: the mark hides what it reaches from a per-frame entry; call it under its event's condition or remove the mark",
            "Jage.Performance", DiagnosticSeverity.Warning, true);

        public override ImmutableArray<DiagnosticDescriptor> SupportedDiagnostics => ImmutableArray.Create(Rule, Reached, BlankReason, Summary, EveryRun);

        private enum Handed { None, PerEvent, PerFrame, Inline }

        public override void Initialize(AnalysisContext context)
        {
            context.ConfigureGeneratedCodeAnalysis(GeneratedCodeAnalysisFlags.None);
            context.EnableConcurrentExecution();
            context.RegisterCompilationStartAction(start =>
            {
                var seen = new Collected(start.Compilation.Assembly);
                start.RegisterOperationAction(c => Visit(c, seen), OperationKind.ObjectCreation, OperationKind.ArrayCreation, OperationKind.AnonymousFunction,
                    OperationKind.DelegateCreation, OperationKind.Conversion, OperationKind.Binary, OperationKind.InterpolatedString, OperationKind.Invocation,
                    OperationKind.PropertyReference, OperationKind.Unary, OperationKind.CompoundAssignment, OperationKind.Increment, OperationKind.Decrement,
                    OperationKind.EventAssignment, OperationKind.Loop);
                start.RegisterSymbolAction(CheckReason, SymbolKind.Method, SymbolKind.Property);
                start.RegisterCompilationEndAction(end => ReportReached(end, seen));
            });
        }

        private readonly struct Hit
        {
            public readonly Location Where;
            public readonly Location? LambdaWhere;
            public readonly string What;
            public readonly int ClosureScopeKey;
            public readonly SyntaxNode? ScopeNode;

            public Hit(Location where, string what, int closureScopeKey = -1, Location? lambdaWhere = null, SyntaxNode? scopeNode = null)
            {
                Where = where;
                LambdaWhere = lambdaWhere;
                What = what;
                ClosureScopeKey = closureScopeKey;
                ScopeNode = scopeNode;
            }
        }

        // Operation actions share one locked record per method.
        private sealed class MethodFacts
        {
            public readonly IMethodSymbol Method;
            public List<Hit>? Allocations;
            public List<Hit>? UpdateClosures;
            public HashSet<MethodFacts>? Calls;
            public MethodFacts? Caller, Past;
            public int Number = -1, Depth;
            public bool IsHandler, IsEntry, IsMark, HasClosures;
            private MethodFacts? _lastCall1, _lastCall2;
            private string? _key, _name, _reason;
            private byte _update, _followed, _suspends, _awaitsInLoop;
            private static readonly string s_noReason = new string('\0', 1);

            public MethodFacts(IMethodSymbol method) { Method = method; }

            public string Key => _key ??= KeyOf(Method);

            public string Name => _name ??= NameOf(Method);

            public string? Reason
            {
                get
                {
                    var r = Volatile.Read(ref _reason);
                    if (r == null)
                    {
                        r = ComputeReason(Method) ?? s_noReason;
                        Volatile.Write(ref _reason, r);
                    }
                    return ReferenceEquals(r, s_noReason) ? null : r;
                }
            }

            public bool Update
            {
                get
                {
                    if (_update == 0) _update = IsUpdate(Method) ? (byte)1 : (byte)2;
                    return _update == 1;
                }
            }

            // Only a statically bound body in this assembly can be followed.
            public bool Followed
            {
                get
                {
                    if (_followed == 0)
                        _followed = !Method.IsAbstract && !Method.IsExtern && Method.MethodKind != MethodKind.LocalFunction
                            && Method.ContainingType?.TypeKind != TypeKind.Interface && !Method.DeclaringSyntaxReferences.IsEmpty ? (byte)1 : (byte)2;
                    return _followed == 1;
                }
            }

            public bool Suspends
            {
                get
                {
                    if (_suspends == 0)
                        _suspends = Method.DeclaringSyntaxReferences.Any(r => OwnNodes(r.GetSyntax()).Any(IsAwait)) ? (byte)1 : (byte)2;
                    return _suspends == 1;
                }
            }

            public bool AwaitsInLoop
            {
                get
                {
                    if (!Method.IsAsync) return false;
                    if (_awaitsInLoop == 0)
                        _awaitsInLoop = Method.DeclaringSyntaxReferences.Any(r => AllocationAnalyzer.AwaitsInLoop(r.GetSyntax())) ? (byte)1 : (byte)2;
                    return _awaitsInLoop == 1;
                }
            }

            public bool AwaitsInLoopLambda(SyntaxNode syntax)
            {
                if (!Method.IsAsync) return false;
                if (_awaitsInLoop == 0)
                    _awaitsInLoop = AllocationAnalyzer.AwaitsInLoop(syntax) ? (byte)1 : (byte)2;
                return _awaitsInLoop == 1;
            }

            public void AddCall(MethodFacts callee)
            {
                if (ReferenceEquals(callee, _lastCall1) || ReferenceEquals(callee, _lastCall2)) return;
                lock (this)
                {
                    (Calls ??= new HashSet<MethodFacts>()).Add(callee);
                    _lastCall2 = _lastCall1;
                    _lastCall1 = callee;
                }
            }
        }

        private sealed class Collected
        {
            public readonly ConcurrentDictionary<IMethodSymbol, MethodFacts> Facts = new(SymbolEqualityComparer.Default);
            public readonly IAssemblySymbol Assembly;
            public bool HasUpdateClosures;
            private readonly MethodFacts?[] _recentOwner = new MethodFacts?[64];
            private readonly MethodFacts?[] _recentCallee1 = new MethodFacts?[64];
            private readonly MethodFacts?[] _recentCallee2 = new MethodFacts?[64];

            public Collected(IAssemblySymbol assembly) { Assembly = assembly; }

            public MethodFacts Of(IMethodSymbol m)
            {
                var orig = m.OriginalDefinition;
                return Facts.TryGetValue(orig, out var f) ? f : Facts.GetOrAdd(orig, static o => new MethodFacts(o));
            }

            public MethodFacts OfCurrent(IMethodSymbol m)
            {
                int slot = System.Environment.CurrentManagedThreadId & 63;
                var recent = _recentOwner[slot];
                if (recent != null && ReferenceEquals(recent.Method, m)) return recent;
                return _recentOwner[slot] = Of(m);
            }

            public bool Update(IMethodSymbol m) => (m.Name == "OnUpdate" || m.Name == "Execute") && OfCurrent(m).Update;

            public void Call(MethodFacts caller, IMethodSymbol? target)
            {
                if (target == null || !SameAssembly(target, Assembly)) return;
                int slot = System.Environment.CurrentManagedThreadId & 63;
                var callee = _recentCallee1[slot];
                if (callee == null || !ReferenceEquals(callee.Method, target))
                {
                    callee = _recentCallee2[slot];
                    if (callee == null || !ReferenceEquals(callee.Method, target))
                    {
                        callee = Of(target);
                        _recentCallee2[slot] = _recentCallee1[slot];
                        _recentCallee1[slot] = callee;
                    }
                }
                if (!callee.Followed) return;
                caller.AddCall(callee);
            }
        }

        private static bool SymbolEquals(ISymbol? a, ISymbol? b) => ReferenceEquals(a, b) || SymbolEqualityComparer.Default.Equals(a, b);

        private static bool IsJageType(INamedTypeSymbol? t, string name) => t != null && t.Name == name && t.ContainingType == null
            && t.ContainingNamespace is { Name: "Jage", ContainingNamespace.IsGlobalNamespace: true };

        private static bool IsGenericTask(ITypeSymbol t) => t is INamedTypeSymbol { Arity: 1, Name: "Task", ContainingType: null } n
            && n.ContainingNamespace is { Name: "Tasks", ContainingNamespace: { Name: "Threading", ContainingNamespace: { Name: "System", ContainingNamespace.IsGlobalNamespace: true } } };

        private static bool SameAssembly(IMethodSymbol m, IAssemblySymbol assembly) => SymbolEquals(m.ContainingAssembly, assembly)
            && !m.DeclaringSyntaxReferences.IsEmpty;

        private static Handed HandedTo(IOperation f, Collected seen)
        {
            var p = f.Parent;
            while (p is IDelegateCreationOperation or IConversionOperation or IParenthesizedOperation) p = p.Parent;
            ISymbol? target = p switch
            {
                IArgumentOperation a => a.Parameter,
                IEventAssignmentOperation e when e.EventReference is IEventReferenceOperation r => r.Event,
                ISimpleAssignmentOperation { Target: IPropertyReferenceOperation property } => property.Property.SetMethod?.Parameters.LastOrDefault(),
                _ => null,
            };
            if (target == null) return Handed.None;
            var attrs = target.GetAttributes();
            for (int i = 0; i < attrs.Length; ++i)
            {
                var cls = attrs[i].AttributeClass;
                if (cls == null || cls.ContainingType != null || cls.ContainingNamespace is not { Name: "Jage", ContainingNamespace.IsGlobalNamespace: true }) continue;
                switch (cls.Name)
                {
                    case "CalledPerEventAttribute": return Handed.PerEvent;
                    case "CalledPerFrameAttribute": return Handed.PerFrame;
                    case "CalledInlineAttribute": return IsAsyncLoop(f, seen) ? Handed.PerFrame : Handed.Inline;
                }
            }
            return Handed.None;
        }

        private static bool IsAsyncLoop(IOperation f, Collected seen) => f switch
        {
            IAnonymousFunctionOperation af => af.Symbol.IsAsync && seen.Of(af.Symbol).AwaitsInLoopLambda(af.Syntax),
            IDelegateCreationOperation { Target: IMethodReferenceOperation group } => group.Method.IsAsync && SameAssembly(group.Method, seen.Assembly) && seen.Of(group.Method).AwaitsInLoop,
            _ => false,
        };

        private static void Visit(OperationAnalysisContext c, Collected seen)
        {
            var op = c.Operation;
            var assembly = seen.Assembly;
            string? what = null;
            IMethodSymbol? target = null;
            IInvocationOperation? call = null;
            IMethodReferenceOperation? group = null;
            IForEachLoopOperation? loop = null;
            IAnonymousFunctionOperation? closure = null;
            SyntaxNode? scopeNode = null;
            bool forwardedAsync = false;

            switch (op.Kind)
            {
                case OperationKind.Binary:
                {
                    var b = (IBinaryOperation)op;
                    target = b.OperatorMethod;
                    if (b.OperatorKind == BinaryOperatorKind.Add && b.Type?.SpecialType == SpecialType.System_String
                        && !b.ConstantValue.HasValue && !InStringConcatChain(b))
                        what = "string concatenation";
                    if (what == null && (target == null || !SameAssembly(target, assembly))) return;
                    break;
                }
                case OperationKind.Invocation:
                {
                    call = (IInvocationOperation)op;
                    var t = call.TargetMethod;
                    if (SameAssembly(t, assembly))
                    {
                        target = t;
                        if (t.IsIterator || t.IsAsync) what = StateMachine(t, seen);
                        if (t.IsAsync && t.MethodKind != MethodKind.LocalFunction && seen.Of(t).AwaitsInLoop && ReturnsFromInlineLambda(call, seen))
                            forwardedAsync = true;
                    }
                    break;
                }
                case OperationKind.PropertyReference:
                {
                    var p = (IPropertyReferenceOperation)op;
                    if (!SymbolEquals(p.Property.ContainingAssembly, assembly)) return;
                    target = p.Parent is ISimpleAssignmentOperation a && a.Target == p ? p.Property.SetMethod : p.Property.GetMethod;
                    if (target == null || target.DeclaringSyntaxReferences.IsEmpty) return;
                    break;
                }
                case OperationKind.Conversion:
                {
                    var v = (IConversionOperation)op;
                    target = v.OperatorMethod;
                    if (!v.Conversion.IsUserDefined && v.Operand.Type is { IsValueType: true } ot && v.Type is { IsReferenceType: true })
                        what = "boxing " + ot.Name;
                    if (what == null && (target == null || !SameAssembly(target, assembly))) return;
                    break;
                }
                case OperationKind.ObjectCreation:
                {
                    var o = (IObjectCreationOperation)op;
                    if (o.Type is { IsReferenceType: true }) what = "new " + o.Type.Name;
                    target = o.Constructor;
                    if (what == null && (target == null || !SameAssembly(target, assembly))) return;
                    break;
                }
                case OperationKind.CompoundAssignment:
                    target = ((ICompoundAssignmentOperation)op).OperatorMethod;
                    if (target == null || !SameAssembly(target, assembly)) return;
                    break;
                case OperationKind.Unary:
                    target = ((IUnaryOperation)op).OperatorMethod;
                    if (target == null || !SameAssembly(target, assembly)) return;
                    break;
                case OperationKind.Increment:
                case OperationKind.Decrement:
                    target = ((IIncrementOrDecrementOperation)op).OperatorMethod;
                    if (target == null || !SameAssembly(target, assembly)) return;
                    break;
                case OperationKind.AnonymousFunction:
                {
                    var f = (IAnonymousFunctionOperation)op;
                    if (f.Symbol.IsStatic) return;
                    InspectCaptures(f, out var capturesInstance, out var capturesVar, out scopeNode);
                    if (!capturesInstance && !capturesVar) return;
                    what = "a capturing lambda";
                    if (capturesVar) closure = f;
                    break;
                }
                case OperationKind.DelegateCreation:
                {
                    var d = (IDelegateCreationOperation)op;
                    group = d.Target as IMethodReferenceOperation;
                    if (d.Target is not IAnonymousFunctionOperation && group is not { Method.IsStatic: true }) what = "a delegate";
                    if (what == null && group == null) return;
                    break;
                }
                case OperationKind.ArrayCreation:
                    what = "an array";
                    break;
                case OperationKind.InterpolatedString:
                {
                    var s = (IInterpolatedStringOperation)op;
                    if (s.Type?.SpecialType != SpecialType.System_String || s.ConstantValue.HasValue || ToHandler(s)) return;
                    what = "string interpolation";
                    break;
                }
                case OperationKind.EventAssignment:
                {
                    var e = (IEventAssignmentOperation)op;
                    if (e.EventReference is IEventReferenceOperation r) target = e.Adds ? r.Event.AddMethod : r.Event.RemoveMethod;
                    if (target == null || !SameAssembly(target, assembly)) return;
                    break;
                }
                case OperationKind.Loop:
                    loop = op as IForEachLoopOperation;
                    if (loop == null) return;
                    break;
            }

            if (target != null && !SameAssembly(target, assembly)) target = null;
            if (what == null && target == null && group == null && loop == null && call == null) return;
            if (c.ContainingSymbol is not IMethodSymbol method) return;
            if (what == null && target == null && group == null && loop == null)
            {
                if (!seen.Update(method) || ComputeReason(call!.TargetMethod.OriginalDefinition) == null) return;
            }
            Record(c, seen, method, what, target, call, group, loop, closure, scopeNode, forwardedAsync);
        }

        // The innermost marked callback determines which entry owns this operation.
        private static void Record(OperationAnalysisContext c, Collected seen, IMethodSymbol method, string? what, IMethodSymbol? target,
            IInvocationOperation? call, IMethodReferenceOperation? group, IForEachLoopOperation? loop, IAnonymousFunctionOperation? closure,
            SyntaxNode? scopeNode, bool forwardedAsync)
        {
            var op = c.Operation;
            var kind = Handed.None;
            IMethodSymbol? lambda = null;
            for (var up = op.Parent; up != null; up = up.Parent)
            {
                var above = up.Kind;
                if (above == OperationKind.Throw || above == OperationKind.Attribute) return;
                if (above != OperationKind.AnonymousFunction || lambda != null || up is not IAnonymousFunctionOperation holder) continue;
                var how = HandedTo(holder, seen);
                if (how != Handed.PerEvent && how != Handed.PerFrame) continue;
                kind = how;
                lambda = holder.Symbol;
            }

            // A per-frame callback can be registered inside a per-event handler.
            if (forwardedAsync && target != null) seen.Of(target).IsHandler = true;
            if (group != null)
            {
                var handed = HandedTo(op, seen);
                if (handed == Handed.PerFrame && SameAssembly(group.Method, seen.Assembly)) seen.Of(group.Method).IsHandler = true;
                if (kind == Handed.PerEvent) return;
                var gOwner = lambda ?? method;
                if (lambda != null) seen.Of(lambda).IsHandler = true;
                if (what != null) AddAllocation(c, seen, gOwner, what, null, null);
                if (handed == Handed.Inline) seen.Call(seen.OfCurrent(gOwner), group.Method);
                return;
            }

            if (kind == Handed.PerEvent) return;
            var owner = method;
            if (lambda != null)
            {
                owner = lambda;
                seen.Of(lambda).IsHandler = true;
            }
            if (what != null) AddAllocation(c, seen, owner, what, closure, scopeNode);
            if (loop != null)
            {
                if (loop.Syntax is not CommonForEachStatementSyntax each || loop.SemanticModel == null) return;
                var info = loop.SemanticModel.GetForEachStatementInfo(each);
                var from = seen.OfCurrent(owner);
                seen.Call(from, info.GetEnumeratorMethod);
                seen.Call(from, info.MoveNextMethod);
                seen.Call(from, info.CurrentProperty?.GetMethod);
                return;
            }
            if (target != null) seen.Call(seen.OfCurrent(owner), target);
            if (call != null && lambda == null && seen.Update(method) && seen.OfCurrent(method).Reason == null)
            {
                var targetOrig = call.TargetMethod.OriginalDefinition;
                string? targetReason = SameAssembly(targetOrig, seen.Assembly) ? seen.Of(targetOrig).Reason : ComputeReason(targetOrig);
                if (targetReason != null && OnEveryRun(call))
                    c.ReportDiagnostic(Diagnostic.Create(EveryRun, call.Syntax.GetLocation(), NameOf(targetOrig), NameOf(method)));
            }
        }

        private static string? StateMachine(IMethodSymbol target, Collected seen)
        {
            if (target.IsIterator) return "a call to the iterator " + NameOf(target);
            if (seen.Of(target).Suspends) return "a call to the async method " + NameOf(target) + " (its state machine, when an await suspends)";
            return IsGenericTask(target.ReturnType) ? "a call to the async method " + NameOf(target) + " (its Task<T>, unless the result is a cached value)" : null;
        }

        private static void AddAllocation(OperationAnalysisContext c, Collected seen, IMethodSymbol method, string what,
            IAnonymousFunctionOperation? closure, SyntaxNode? scopeNode)
        {
            var where = c.Operation.Syntax.GetLocation();
            if (closure != null && method.MethodKind != MethodKind.AnonymousFunction
                && method.Locations.FirstOrDefault(l => l.IsInSource) is { } startLoc)
            {
                int scopeKey = scopeNode == null ? 0 : scopeNode.SpanStart + 1;
                var hit = new Hit(startLoc, "", scopeKey, where, scopeNode);
                var own = seen.OfCurrent(method);
                if (own.Update)
                {
                    lock (own) (own.UpdateClosures ??= new List<Hit>()).Add(hit);
                    Volatile.Write(ref seen.HasUpdateClosures, true);
                    return;
                }
                lock (own)
                {
                    own.HasClosures = true;
                    (own.Allocations ??= new List<Hit>()).Add(hit);
                }
                return;
            }
            if (seen.Update(method))
            {
                c.ReportDiagnostic(Diagnostic.Create(Rule, where, what, NameOf(method)));
                return;
            }
            var facts = seen.OfCurrent(method);
            lock (facts) (facts.Allocations ??= new List<Hit>()).Add(new Hit(where, what));
        }

        private static bool IsStringConcat(IOperation op) => op is IBinaryOperation b && b.OperatorKind == BinaryOperatorKind.Add
            && b.Type?.SpecialType == SpecialType.System_String && !b.ConstantValue.HasValue;

        private static bool InStringConcatChain(IBinaryOperation b)
        {
            var p = b.Parent;
            while (p is IParenthesizedOperation || (p is IConversionOperation conv && conv.IsImplicit && conv.Type?.SpecialType == SpecialType.System_Object))
                p = p.Parent;
            return p != null && IsStringConcat(p);
        }

        private static bool ToHandler(IOperation op) => op.Parent is IInterpolatedStringHandlerCreationOperation h
            && h.HandlerCreation.Type is INamedTypeSymbol t && IsJageType(t, "LogText");

        private static void InspectCaptures(IAnonymousFunctionOperation f, out bool capturesInstance, out bool capturesVar, out SyntaxNode? outerScope)
        {
            capturesInstance = false;
            capturesVar = false;
            bool methodStart = false;
            outerScope = null;
            foreach (var d in f.Body.Descendants())
            {
                if (d is IInstanceReferenceOperation)
                {
                    capturesInstance = true;
                }
                else if (d is IParameterReferenceOperation p && !SymbolEquals(f.Symbol, p.Parameter.ContainingSymbol))
                {
                    capturesVar = true;
                    outerScope = null;
                    return;
                }
                else if (d is ILocalReferenceOperation l && !SymbolEquals(f.Symbol, l.Local.ContainingSymbol))
                {
                    capturesVar = true;
                    if (!methodStart)
                    {
                        var v = l.Local;
                        if (v.DeclaringSyntaxReferences.IsEmpty)
                        {
                            methodStart = true;
                            outerScope = null;
                            return;
                        }
                        var scope = v.DeclaringSyntaxReferences[0].GetSyntax().Ancestors().FirstOrDefault(IsScope);
                        if (scope == null || scope.Parent is BaseMethodDeclarationSyntax or AccessorDeclarationSyntax or LocalFunctionStatementSyntax)
                        {
                            methodStart = true;
                            outerScope = null;
                            return;
                        }
                        if (outerScope == null || scope.SpanStart < outerScope.SpanStart) outerScope = scope;
                    }
                }
            }
        }

        private static bool IsScope(SyntaxNode n) => n is BlockSyntax or ForStatementSyntax or CommonForEachStatementSyntax or UsingStatementSyntax or CatchClauseSyntax
            or SwitchSectionSyntax or ArrowExpressionClauseSyntax;

        private static IEnumerable<SyntaxNode> OwnNodes(SyntaxNode root) => root.DescendantNodes(n => n == root
            || n is not (AnonymousFunctionExpressionSyntax or LocalFunctionStatementSyntax));

        private static bool IsAwait(SyntaxNode n) => n is AwaitExpressionSyntax
            || n is CommonForEachStatementSyntax { AwaitKeyword.RawKind: not 0 }
            || n is UsingStatementSyntax { AwaitKeyword.RawKind: not 0 }
            || n is LocalDeclarationStatementSyntax { AwaitKeyword.RawKind: not 0 };

        private static bool AwaitsInLoop(SyntaxNode root) => OwnNodes(root).Any(n => IsAwait(n) && InLoop(n, root));

        private static bool InLoop(SyntaxNode node, SyntaxNode root)
        {
            if (node is CommonForEachStatementSyntax { AwaitKeyword.RawKind: not 0 }) return true;
            var child = node;
            for (var a = node.Parent; a != null && a != root; child = a, a = a.Parent)
            {
                switch (a)
                {
                    case CommonForEachStatementSyntax each when child == each.Expression: continue;
                    case ForStatementSyntax f when child == f.Declaration || (child is ExpressionSyntax init && f.Initializers.Contains(init)): continue;
                    case ForStatementSyntax:
                    case CommonForEachStatementSyntax:
                    case WhileStatementSyntax:
                    case DoStatementSyntax:
                        return true;
                }
            }
            return false;
        }

        private static bool ReturnsFromInlineLambda(IOperation op, Collected seen)
        {
            var p = op.Parent;
            while (p is IConversionOperation or IParenthesizedOperation) p = p.Parent;
            return p is IReturnOperation { Parent: IBlockOperation { Parent: IAnonymousFunctionOperation af } }
                && !af.Symbol.IsAsync && HandedTo(af, seen) == Handed.Inline;
        }

        private static int LineOf(Location l) => l.GetLineSpan().StartLinePosition.Line + 1;

        // A prior branch or early exit can make this call conditional.
        private static bool OnEveryRun(IOperation call)
        {
            IOperation child = call;
            for (var p = call.Parent; p != null; child = p, p = p.Parent)
            {
                switch (p)
                {
                    case IConditionalOperation cond when child != cond.Condition: return false;
                    case ISwitchCaseOperation:
                    case ISwitchExpressionArmOperation:
                    case ICatchClauseOperation:
                        return false;
                    case IConditionalAccessOperation access when child == access.WhenNotNull: return false;
                    case ICoalesceOperation coalesce when child == coalesce.WhenNull: return false;
                    case ICoalesceAssignmentOperation assign when child == assign.Value: return false;
                    case IBinaryOperation { OperatorKind: BinaryOperatorKind.ConditionalAnd or BinaryOperatorKind.ConditionalOr } logical when child == logical.RightOperand: return false;
                    case IAnonymousFunctionOperation:
                    case ILocalFunctionOperation:
                        return false;
                    case IBlockOperation block:
                        foreach (var statement in block.Operations)
                        {
                            if (statement == child) break;
                            if (LeavesEarly(statement)) return false;
                        }
                        break;
                }
                if (p is IMethodBodyOperation) break;
            }
            return true;
        }

        private static bool LeavesEarly(IOperation statement) => statement.DescendantsAndSelf().Any(d =>
            (d is IReturnOperation || d is IThrowOperation || d is IBranchOperation { BranchKind: BranchKind.GoTo or BranchKind.Break or BranchKind.Continue })
            && !StaysInside(d, statement));

        // Ignore jumps whose target stays inside the same statement.
        private static bool StaysInside(IOperation d, IOperation statement)
        {
            var kind = d is IBranchOperation b ? b.BranchKind : BranchKind.None;
            for (var a = d.Parent; a != null; a = a.Parent)
            {
                if (a is IAnonymousFunctionOperation or ILocalFunctionOperation) return true;
                if ((kind == BranchKind.Break || kind == BranchKind.Continue) && a is ILoopOperation) return true;
                if (kind == BranchKind.Break && a is ISwitchOperation) return true;
                if (a == statement) break;
            }
            return false;
        }

        private static bool IsPerEvent(AttributeData a) => IsJageType(a.AttributeClass, "PerEventAttribute");

        private static string? ComputeReason(IMethodSymbol m)
        {
            var attrs = m.GetAttributes();
            for (int i = 0; i < attrs.Length; ++i)
            {
                var a = attrs[i];
                if (IsPerEvent(a)) return a.ConstructorArguments.Length == 1 ? a.ConstructorArguments[0].Value as string ?? "" : "";
            }
            if (m.AssociatedSymbol != null)
            {
                var pAttrs = m.AssociatedSymbol.GetAttributes();
                for (int i = 0; i < pAttrs.Length; ++i)
                {
                    var a = pAttrs[i];
                    if (IsPerEvent(a)) return a.ConstructorArguments.Length == 1 ? a.ConstructorArguments[0].Value as string ?? "" : "";
                }
            }
            return null;
        }

        private static void CheckReason(SymbolAnalysisContext c)
        {
            var attrs = c.Symbol.GetAttributes();
            if (attrs.IsEmpty) return;
            for (int i = 0; i < attrs.Length; ++i)
            {
                var a = attrs[i];
                if (!IsPerEvent(a)) continue;
                var reason = a.ConstructorArguments.Length == 1 ? a.ConstructorArguments[0].Value as string : null;
                if (!string.IsNullOrWhiteSpace(reason)) continue;
                var at = a.ApplicationSyntaxReference?.GetSyntax(c.CancellationToken).GetLocation() ?? c.Symbol.Locations.FirstOrDefault() ?? Location.None;
                c.ReportDiagnostic(Diagnostic.Create(BlankReason, at, c.Symbol is IMethodSymbol m ? NameOf(m) : c.Symbol.ContainingType.Name + "." + c.Symbol.Name));
            }
        }

        private static bool IsUpdate(IMethodSymbol m)
        {
            if (m.MethodKind == MethodKind.AnonymousFunction || m.ContainingType == null) return false;
            string iface;
            if (m.Name == "OnUpdate") iface = "ISystem";
            else if (m.Name == "Execute") iface = m.Parameters.Length == 2 ? "IChunkSystem" : "IJobParallelFor";
            else return false;
            var ifaces = m.ContainingType.AllInterfaces;
            for (int i = 0; i < ifaces.Length; ++i)
                if (IsJageType(ifaces[i], iface)) return true;
            return false;
        }

        private static readonly HashSet<MethodFacts> s_none = new();

        private static HashSet<MethodFacts> CalleesOf(MethodFacts m) => m.Calls ?? s_none;

        private static readonly System.Comparison<MethodFacts> s_byKey = (a, b) => string.CompareOrdinal(a.Key, b.Key);
        private static readonly System.Comparison<MethodFacts> s_byDepth = (a, b) => a.Depth != b.Depth ? a.Depth.CompareTo(b.Depth) : string.CompareOrdinal(a.Key, b.Key);

        private static void ReportReached(CompilationAnalysisContext end, Collected seen)
        {
            if (seen.Facts.IsEmpty) return;
            List<MethodFacts>? closureOwners = Volatile.Read(ref seen.HasUpdateClosures) ? new List<MethodFacts>() : null;
            var entries = new List<MethodFacts>();
            foreach (var pair in seen.Facts)
            {
                var m = pair.Value;
                if (closureOwners != null && m.UpdateClosures != null) closureOwners.Add(m);
                if (!m.IsHandler && !seen.Update(pair.Key)) continue;
                m.IsEntry = true;
                entries.Add(m);
            }
            if (closureOwners != null)
            {
                if (closureOwners.Count > 1) closureOwners.Sort(s_byKey);
                foreach (var owner in closureOwners)
                {
                    var updateName = owner.Name;
                    foreach (var (where, what) in CollapseClosures(owner.UpdateClosures!, formatWhat: true))
                        end.ReportDiagnostic(Diagnostic.Create(Rule, where, what, updateName));
                }
            }
            if (entries.Count != 0) Walk(end, entries);
        }

        // Only listed hits need a sorted walk for stable shortest paths.
        private static void Walk(CompilationAnalysisContext end, List<MethodFacts> entries)
        {
            var ct = end.CancellationToken;
            var rules = new FileRules(end);
            var nodes = Reach(entries, null, ct, out int walked);
            if (ct.IsCancellationRequested) return;

            bool listed = false;
            for (int i = 0; i < entries.Count && !listed; ++i)
                if (entries[i].IsHandler) listed = Listed(rules, entries[i]);
            for (int i = walked; i < nodes.Count && !listed; ++i)
                listed = Listed(rules, nodes[i]);

            ulong[]? reachers = null;
            int words = (walked + 63) >> 6;
            if (listed)
            {
                for (int i = 0; i < nodes.Count; ++i) nodes[i].Number = -1;
                if (entries.Count > 1) entries.Sort(s_byKey);
                var marks = new List<MethodFacts>();
                nodes = Reach(entries, marks, ct, out walked);
                if (ct.IsCancellationRequested) return;
                words = (walked + 63) >> 6;
                reachers = Reachers(nodes, walked, words, ct);
                if (ct.IsCancellationRequested) return;
                PastMarks(marks, ct);
                if (ct.IsCancellationRequested) return;
            }

            var reportedSites = new HashSet<(SyntaxTree? Tree, int Start, int Length)>();
            var handlersHit = new List<MethodFacts>();
            int ownSites = 0, sites = 0, methodsHit = 0;

            foreach (var h in entries)
            {
                if (!h.IsHandler) continue;
                int counted = Sites(end, rules, h, null, null, 0, listed, reportedSites);
                if (counted != 0) handlersHit.Add(h);
                ownSites += counted;
            }

            var hit = new List<MethodFacts>();
            for (int i = walked; i < nodes.Count; ++i)
                if (nodes[i].Allocations != null) hit.Add(nodes[i]);
            if (listed && hit.Count > 1) hit.Sort(s_byDepth);

            foreach (var t in hit)
            {
                int counted = Sites(end, rules, t, nodes, reachers, words, listed, reportedSites);
                if (counted != 0) ++methodsHit;
                sites += counted;
            }

            string text = "";
            if (ownSites > 0)
            {
                if (handlersHit.Count > 1) handlersHit.Sort(s_byKey);
                text = Count(ownSites, "allocation") + " in the own code of " + Count(handlersHit.Count, "per-frame handler") + " (the first: " + handlersHit[0].Name + ")";
            }
            if (sites > 0)
                text += (text.Length != 0 ? " and " : "") + Count(sites, "allocation") + " reached through calls from per-frame entries in " + Count(methodsHit, "method");
            if (text.Length != 0) end.ReportDiagnostic(Diagnostic.Create(Summary, Location.None, end.Compilation.AssemblyName ?? "the assembly", text));
        }

        // Each reachable method joins the queue once, even in a cycle.
        private static List<MethodFacts> Reach(List<MethodFacts> entries, List<MethodFacts>? marks, CancellationToken ct, out int walked)
        {
            var nodes = new List<MethodFacts>(entries.Count);
            foreach (var e in entries)
            {
                if (e.Reason != null)
                {
                    Mark(e, marks);
                    continue;
                }
                e.Number = nodes.Count;
                e.Caller = null;
                e.Depth = 0;
                nodes.Add(e);
            }
            walked = nodes.Count;
            var found = new List<MethodFacts>();
            for (int i = 0; i < nodes.Count; ++i)
            {
                if (ct.IsCancellationRequested) return nodes;
                var m = nodes[i];
                if (m.Calls == null) continue;
                found.Clear();
                foreach (var t in m.Calls)
                {
                    if (t.Reason != null) Mark(t, marks);
                    else if (t.Number < 0 && !t.IsEntry) found.Add(t);
                }
                if (marks != null && found.Count > 1) found.Sort(s_byKey);
                for (int j = 0; j < found.Count; ++j)
                {
                    var t = found[j];
                    t.Number = nodes.Count;
                    t.Caller = m;
                    t.Depth = m.Depth + 1;
                    nodes.Add(t);
                }
            }
            return nodes;
        }

        private static void Mark(MethodFacts m, List<MethodFacts>? marks)
        {
            if (marks == null || m.IsMark) return;
            m.IsMark = true;
            marks.Add(m);
        }

        private static bool Listed(FileRules rules, MethodFacts m)
        {
            var allocs = m.Allocations;
            if (allocs == null) return false;
            for (int i = 0; i < allocs.Count; ++i)
                if (rules.Of(allocs[i].Where.SourceTree).Listed) return true;
            return false;
        }

        private static int Sites(CompilationAnalysisContext end, FileRules rules, MethodFacts t, List<MethodFacts>? nodes,
            ulong[]? reachers, int words, bool listed, HashSet<(SyntaxTree? Tree, int Start, int Length)> reportedSites)
        {
            var allocs = t.Allocations;
            if (allocs == null || allocs.Count == 0) return 0;

            int counted = 0;
            if (!listed)
            {
                if (!t.HasClosures)
                {
                    for (int i = 0; i < allocs.Count; ++i)
                    {
                        var where = allocs[i].Where;
                        if (!reportedSites.Add((where.SourceTree, where.SourceSpan.Start, where.SourceSpan.Length))) continue;
                        if (!rules.Of(where.SourceTree).Silent(where.SourceSpan.Start)) ++counted;
                    }
                    return counted;
                }
                foreach (var (where, _) in CollapseClosures(allocs, formatWhat: false))
                {
                    if (!reportedSites.Add((where.SourceTree, where.SourceSpan.Start, where.SourceSpan.Length))) continue;
                    if (!rules.Of(where.SourceTree).Silent(where.SourceSpan.Start)) ++counted;
                }
                return counted;
            }

            string? path = null, tail = null;
            foreach (var (where, what) in CollapseClosures(allocs, formatWhat: true))
            {
                if (!reportedSites.Add((where.SourceTree, where.SourceSpan.Start, where.SourceSpan.Length))) continue;
                var file = rules.Of(where.SourceTree);
                if (file.Listed)
                {
                    if (path == null)
                    {
                        path = nodes == null ? t.Name + ", which the engine calls per frame" : PathText(t);
                        tail = nodes == null ? "" : EntriesText(reachers, (long)t.Number * words, words, nodes);
                        if (nodes != null && t.Past != null) tail += " (also past PerEvent " + t.Past.Name + ": " + t.Past.Reason + ")";
                    }
                    end.ReportDiagnostic(Diagnostic.Create(Reached, where, what, path, tail));
                }
                if (!file.Silent(where.SourceSpan.Start)) ++counted;
            }
            return counted;
        }

        // Lambdas in one closure scope share a display class.
        private static List<(Location Where, string What)> CollapseClosures(List<Hit> sites, bool formatWhat)
        {
            if (!formatWhat)
            {
                var fast = new List<(Location Where, string What)>(sites.Count);
                Dictionary<(SyntaxTree? Tree, int Start, int ScopeKey), (Location MethodWhere, int ScopeKey, Location EarliestLambda)>? fastClosures = null;
                for (int i = 0; i < sites.Count; ++i)
                {
                    var s = sites[i];
                    if (s.ClosureScopeKey < 0) { fast.Add((s.Where, "")); continue; }
                    fastClosures ??= new();
                    var key = (s.Where.SourceTree, s.Where.SourceSpan.Start, s.ClosureScopeKey);
                    var lw = s.LambdaWhere ?? s.Where;
                    if (!fastClosures.TryGetValue(key, out var entry))
                        fastClosures[key] = (s.Where, s.ClosureScopeKey, lw);
                    else if (lw.SourceSpan.Start < entry.EarliestLambda.SourceSpan.Start)
                        fastClosures[key] = (entry.MethodWhere, entry.ScopeKey, lw);
                }
                if (fastClosures != null)
                {
                    foreach (var entry in fastClosures.Values)
                        fast.Add((entry.ScopeKey == 0 ? entry.MethodWhere : entry.EarliestLambda, ""));
                }
                return fast;
            }

            var result = new List<(Location Where, string What, int SortLine)>(sites.Count);
            Dictionary<(string Path, int Start, int ScopeKey), (Location MethodWhere, int ScopeKey, SyntaxNode? ScopeNode, List<(int Line, Location LambdaWhere)> Lambdas)>? closures = null;
            for (int i = 0; i < sites.Count; ++i)
            {
                var s = sites[i];
                if (s.ClosureScopeKey < 0) { result.Add((s.Where, s.What, 0)); continue; }
                closures ??= new();
                var key = (s.Where.SourceTree?.FilePath ?? "", s.Where.SourceSpan.Start, s.ClosureScopeKey);
                if (!closures.TryGetValue(key, out var entry))
                    closures[key] = entry = (s.Where, s.ClosureScopeKey, s.ScopeNode, new List<(int, Location)>());
                var lw = s.LambdaWhere ?? s.Where;
                entry.Lambdas.Add((LineOf(lw), lw));
            }
            if (closures != null)
            {
                foreach (var entry in closures.Values)
                {
                    entry.Lambdas.Sort((a, b) =>
                    {
                        int cmp = a.Line.CompareTo(b.Line);
                        return cmp != 0 ? cmp : a.LambdaWhere.SourceSpan.Start.CompareTo(b.LambdaWhere.SourceSpan.Start);
                    });
                    var earliest = entry.Lambdas[0];
                    var suffix = entry.Lambdas.Count == 1 ? "" : " and " + (entry.Lambdas.Count - 1) + " more";
                    var scopeText = entry.ScopeKey == 0
                        ? "made at the method's start on every call"
                        : "made where the block at line " + LineOf(entry.ScopeNode!.GetLocation()) + " starts, each time it runs";
                    var what = "a capturing lambda's closure (the lambda at line " + earliest.Line + suffix + ", " + scopeText + ")";
                    var reportAt = entry.ScopeKey == 0 ? entry.MethodWhere : earliest.LambdaWhere;
                    result.Add((reportAt, what, earliest.Line));
                }
            }
            if (result.Count > 1)
            {
                result.Sort((a, b) =>
                {
                    int cmp = string.CompareOrdinal(a.Where.SourceTree?.FilePath, b.Where.SourceTree?.FilePath);
                    if (cmp != 0) return cmp;
                    cmp = a.Where.SourceSpan.Start.CompareTo(b.Where.SourceSpan.Start);
                    if (cmp != 0) return cmp;
                    cmp = a.Where.SourceSpan.Length.CompareTo(b.Where.SourceSpan.Length);
                    if (cmp != 0) return cmp;
                    cmp = a.SortLine.CompareTo(b.SortLine);
                    if (cmp != 0) return cmp;
                    return string.CompareOrdinal(a.What, b.What);
                });
            }
            var ordered = new List<(Location Where, string What)>(result.Count);
            for (int i = 0; i < result.Count; ++i) ordered.Add((result[i].Where, result[i].What));
            return ordered;
        }

        // One bit per entry tracks every path to a shared helper.
        private static ulong[]? Reachers(List<MethodFacts> nodes, int walked, int words, CancellationToken ct)
        {
            if (walked < 2 || nodes.Count <= walked) return null;
            var bits = new ulong[(long)nodes.Count * words];
            int cap = nodes.Count + 1;
            var ring = new int[cap];
            var queued = new bool[nodes.Count];
            int head = 0, tail = 0;
            for (int e = 0; e < walked; ++e)
            {
                foreach (var t in CalleesOf(nodes[e]))
                {
                    int j = t.Number;
                    if (j < walked) continue;
                    bits[(long)j * words + (e >> 6)] |= 1UL << (e & 63);
                    if (queued[j]) continue;
                    queued[j] = true;
                    ring[tail] = j;
                    if (++tail == cap) tail = 0;
                }
            }
            while (head != tail)
            {
                if (ct.IsCancellationRequested) return null;
                int u = ring[head];
                if (++head == cap) head = 0;
                queued[u] = false;
                long uOff = (long)u * words;
                foreach (var t in CalleesOf(nodes[u]))
                {
                    int j = t.Number;
                    if (j < walked) continue;
                    long jOff = (long)j * words;
                    bool changed = false;
                    for (int w = 0; w < words; ++w)
                    {
                        var had = bits[jOff + w];
                        var has = had | bits[uOff + w];
                        if (has == had) continue;
                        bits[jOff + w] = has;
                        changed = true;
                    }
                    if (!changed || queued[j]) continue;
                    queued[j] = true;
                    ring[tail] = j;
                    if (++tail == cap) tail = 0;
                }
            }
            return bits;
        }

        // The first mark in signature order owns the path below it.
        private static void PastMarks(List<MethodFacts> marks, CancellationToken ct)
        {
            if (marks.Count == 0) return;
            if (marks.Count > 1) marks.Sort(s_byKey);
            var queue = new List<MethodFacts>();
            foreach (var mark in marks)
            {
                if (ct.IsCancellationRequested) return;
                if (mark.Past != null) continue;
                mark.Past = mark;
                queue.Clear();
                queue.Add(mark);
                for (int i = 0; i < queue.Count; ++i)
                {
                    if (ct.IsCancellationRequested) return;
                    foreach (var t in CalleesOf(queue[i]))
                    {
                        if (t.Past != null || t.IsEntry) continue;
                        t.Past = mark;
                        queue.Add(t);
                    }
                }
            }
        }

        // Read severity and pragma spans once per file.
        private sealed class FileRules
        {
            public sealed class File
            {
                public bool Whole, Listed;
                public List<int>? Pragmas;

                public bool Silent(int position)
                {
                    if (Whole || Pragmas == null) return Whole;
                    int lo = 0, hi = Pragmas.Count - 1, best = -1;
                    while (lo <= hi)
                    {
                        int mid = lo + ((hi - lo) >> 1);
                        if ((Pragmas[mid] >> 1) < position) { best = mid; lo = mid + 1; }
                        else hi = mid - 1;
                    }
                    return best >= 0 && (Pragmas[best] & 1) != 0;
                }
            }

            private readonly CompilationAnalysisContext _end;
            private readonly bool _silent, _listed;
            private readonly Dictionary<SyntaxTree, File> _files = new();
            private readonly File _none;

            public FileRules(CompilationAnalysisContext end)
            {
                _end = end;
                bool given = end.Compilation.Options.SpecificDiagnosticOptions.TryGetValue("JAGE0018", out var report);
                _silent = given && report == ReportDiagnostic.Suppress;
                _listed = !_silent && ((given && Raised(report)) || (end.Options.AnalyzerConfigOptionsProvider.GlobalOptions.TryGetValue("build_property.JageListReached", out var list)
                    && string.Equals(list, "true", System.StringComparison.OrdinalIgnoreCase)));
                _none = new File { Whole = _silent, Listed = !_silent };
            }

            private static bool Raised(ReportDiagnostic report) => report == ReportDiagnostic.Warn || report == ReportDiagnostic.Error;

            private static bool Raised(string? severity) => severity == "warning" || severity == "error";

            public File Of(SyntaxTree? tree)
            {
                if (tree == null) return _none;
                if (!_files.TryGetValue(tree, out var file)) _files[tree] = file = Read(tree);
                return file;
            }

            private File Read(SyntaxTree tree)
            {
                var file = new File { Whole = _silent, Listed = _listed };
                var config = _end.Options.AnalyzerConfigOptionsProvider.GetOptions(tree);
                if (config.TryGetValue("dotnet_diagnostic.JAGE0018.severity", out var severity))
                {
                    file.Whole |= severity == "none";
                    file.Listed |= Raised(severity);
                }
                else
                {
                    file.Listed |= (config.TryGetValue("dotnet_analyzer_diagnostic.category-" + Reached.Category + ".severity", out severity) && Raised(severity))
                        || (config.TryGetValue("dotnet_analyzer_diagnostic.severity", out severity) && Raised(severity));
                }
                if (_end.Compilation.Options.SyntaxTreeOptionsProvider is { } trees && (trees.TryGetDiagnosticValue(tree, "JAGE0018", _end.CancellationToken, out var configured)
                    || trees.TryGetGlobalDiagnosticValue("JAGE0018", _end.CancellationToken, out configured)))
                {
                    file.Whole |= configured == ReportDiagnostic.Suppress;
                    file.Listed |= Raised(configured);
                }
                if (file.Whole) { file.Listed = false; return file; }
                var root = tree.GetRoot(_end.CancellationToken);
                if (!root.ContainsDirectives) return file;
                var text = tree.GetText(_end.CancellationToken).ToString();
                int last = -1;
                for (int at = text.IndexOf("pragma", System.StringComparison.Ordinal); at >= 0; at = text.IndexOf("pragma", at + 6, System.StringComparison.Ordinal))
                {
                    if (root.FindTrivia(at).GetStructure() is not PragmaWarningDirectiveTriviaSyntax pragma || pragma.SpanStart == last) continue;
                    last = pragma.SpanStart;
                    bool named = pragma.ErrorCodes.Count == 0;
                    foreach (var code in pragma.ErrorCodes) named |= code.ToString().Trim() == "JAGE0018";
                    if (named) (file.Pragmas ??= new List<int>()).Add((last << 1) | (pragma.DisableOrRestoreKeyword.IsKind(SyntaxKind.DisableKeyword) ? 1 : 0));
                }
                return file;
            }
        }

        private static string Count(int n, string what) => n.ToString(System.Globalization.CultureInfo.InvariantCulture) + " " + what + (n == 1 ? "" : "s");

        private static string EntriesText(ulong[]? bits, long row, int words, List<MethodFacts> nodes)
        {
            if (bits == null) return "";
            int total = 0;
            int f0 = -1, f1 = -1, f2 = -1;
            for (int w = 0; w < words; ++w)
            {
                ulong left = bits[row + w];
                while (left != 0)
                {
                    ulong lsb = left & (0UL - left);
                    if (total < 3)
                    {
                        int ei = (w << 6) + TrailingZeros(lsb);
                        if (total == 0) f0 = ei;
                        else if (total == 1) f1 = ei;
                        else f2 = ei;
                    }
                    ++total;
                    left ^= lsb;
                }
            }
            if (total < 2) return "";
            var list = total == 2
                ? nodes[f0].Name + " and " + nodes[f1].Name
                : nodes[f0].Name + ", " + nodes[f1].Name + ", " + nodes[f2].Name;
            if (total > 3) list += " and " + (total - 3) + " more";
            return " (1 of " + total + " per-frame entries that reach it: " + list + ")";
        }

        private static int TrailingZeros(ulong lsb)
        {
            int n = 0;
            if ((lsb & 0xFFFFFFFFUL) == 0) { n += 32; lsb >>= 32; }
            if ((lsb & 0xFFFFUL) == 0) { n += 16; lsb >>= 16; }
            if ((lsb & 0xFFUL) == 0) { n += 8; lsb >>= 8; }
            if ((lsb & 0xFUL) == 0) { n += 4; lsb >>= 4; }
            if ((lsb & 0x3UL) == 0) { n += 2; lsb >>= 2; }
            if ((lsb & 0x1UL) == 0) n += 1;
            return n;
        }

        // Keep the first three and last two callers in long paths.
        private static string PathText(MethodFacts t)
        {
            var callers = new List<string>();
            for (var at = t.Caller; at != null; at = at.Caller) callers.Add(at.Name);
            callers.Reverse();
            string text = t.Name + ", called per frame by ";
            for (int i = 0; i < callers.Count; ++i)
            {
                if (callers.Count > 5 && i == 3)
                {
                    text += " > (" + (callers.Count - 5) + (callers.Count == 6 ? " more call)" : " more calls)");
                    i = callers.Count - 2;
                }
                text += (i == 0 ? "" : " > ") + callers[i];
            }
            return text;
        }

        private static string KeyOf(IMethodSymbol m) => m.MethodKind == MethodKind.AnonymousFunction && m.ContainingSymbol is IMethodSymbol outer
            ? KeyOf(outer) + "@" + (m.Locations.FirstOrDefault()?.SourceSpan.Start ?? 0).ToString("D9", System.Globalization.CultureInfo.InvariantCulture)
            : m.ToDisplayString(SymbolDisplayFormat.CSharpErrorMessageFormat);

        private static string ShortTypeName(ITypeSymbol t)
        {
            switch (t.SpecialType)
            {
                case SpecialType.System_Object: return "object";
                case SpecialType.System_Boolean: return "bool";
                case SpecialType.System_Char: return "char";
                case SpecialType.System_SByte: return "sbyte";
                case SpecialType.System_Byte: return "byte";
                case SpecialType.System_Int16: return "short";
                case SpecialType.System_UInt16: return "ushort";
                case SpecialType.System_Int32: return "int";
                case SpecialType.System_UInt32: return "uint";
                case SpecialType.System_Int64: return "long";
                case SpecialType.System_UInt64: return "ulong";
                case SpecialType.System_IntPtr: return "nint";
                case SpecialType.System_UIntPtr: return "nuint";
                case SpecialType.System_Single: return "float";
                case SpecialType.System_Double: return "double";
                case SpecialType.System_Decimal: return "decimal";
                case SpecialType.System_String: return "string";
                case SpecialType.System_Void: return "void";
            }
            if (t is INamedTypeSymbol { Arity: 0, ContainingType: null, NullableAnnotation: not NullableAnnotation.Annotated } n)
                return n.Name;
            return t.ToDisplayString(SymbolDisplayFormat.MinimallyQualifiedFormat);
        }

        private static string ParametersOf(IMethodSymbol m)
        {
            var ps = m.Parameters;
            if (ps.Length == 0) return "()";
            var parts = new string[ps.Length];
            for (int i = 0; i < ps.Length; ++i)
            {
                var p = ps[i];
                string prefix = p.RefKind == RefKind.Ref ? "ref " : p.RefKind == RefKind.Out ? "out " : p.RefKind == RefKind.In ? "in " : "";
                parts[i] = prefix + ShortTypeName(p.Type);
            }
            return "(" + string.Join(", ", parts) + ")";
        }

        private static string NameOf(IMethodSymbol m)
        {
            switch (m.MethodKind)
            {
                case MethodKind.Constructor: return "new " + m.ContainingType.Name + ParametersOf(m);
                case MethodKind.PropertyGet: return m.ContainingType.Name + "." + m.AssociatedSymbol?.Name + ".get";
                case MethodKind.PropertySet: return m.ContainingType.Name + "." + m.AssociatedSymbol?.Name + ".set";
                case MethodKind.EventAdd: return m.ContainingType.Name + "." + m.AssociatedSymbol?.Name + ".add";
                case MethodKind.EventRemove: return m.ContainingType.Name + "." + m.AssociatedSymbol?.Name + ".remove";
                case MethodKind.AnonymousFunction:
                    return "the per-frame handler at line " + (m.Locations.FirstOrDefault() is { } l ? LineOf(l) : 0) + (m.ContainingSymbol is IMethodSymbol outer ? " of " + NameOf(outer) : "");
                default: return m.ContainingType.Name + "." + m.Name + ParametersOf(m);
            }
        }
    }
}
