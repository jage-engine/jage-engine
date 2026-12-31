using System;
using System.Collections.Generic;
using System.Runtime.CompilerServices;
using System.Threading.Tasks;
using Jage;

namespace Sample
{
    public sealed class Basket { }
    public sealed class Crate { }
    public sealed class Trail { }
    public sealed class Shadow { }
    public sealed class Spark { }
    public sealed class Near { }
    public sealed class Far { }
    public sealed class Mid { }
    public sealed class Receipt { }
    public sealed class Trophy { }
    public sealed class Rope { }
    public sealed class Crumb { }

    // a user-defined + that allocates in its body: += follows it
    public readonly struct Score
    {
        public readonly int Points;
        public Score(int points) { Points = points; }
        public static Score operator +(Score a, Score b) { _ = new Trophy(); return new Score(a.Points + b.Points); }
    }

    // an event whose add accessor allocates: += of a handler follows it
    public sealed class Bell
    {
        public static readonly Bell Shared = new Bell();
        private Action? _rung;
        public event Action Rung { add { _ = new Rope(); _rung += value; } remove { _rung -= value; } }
    }

    // an enumerable of this assembly: foreach follows its GetEnumerator
    public sealed class Shelf
    {
        public static readonly Shelf Shared = new Shelf();
        public Enumerator GetEnumerator() { _ = new Crumb(); return new Enumerator(); }
        public struct Enumerator
        {
            int _at;
            public int Current => _at;
            public bool MoveNext() => ++_at < 2;
        }
    }

    // an operator is a call: the walk enters its body like a method's
    public readonly struct Ticket
    {
        public readonly int Number;
        public Ticket(int number) { Number = number; }
        public static implicit operator Receipt(Ticket t) => new Receipt();
    }

    public interface IShape { object Area(); }

    public sealed class Square : IShape
    {
        // reached only through the interface: the walk does not follow it
        public object Area() => new Shadow();
    }

    public static class Helpers
    {
        public static object Fill() => new Basket();
        // an attribute's arguments are metadata, never run: no report for MethodImplAttribute
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        public static int Inlined(int x) => x + 1;
        public static object Build() => new Crate();
        public static object Walk(int n) => n <= 0 ? new Trail() : Walk(n - 1);
        public static int Hoisted(int k)
        {
            if (k < 0)
            {
                Func<int> f = () => k;
                return f();
            }
            return k;
        }
        public static IEnumerable<int> Numbers() { yield return 1; }
        public static async Task LaterAsync() { await Task.Yield(); }
        public static async ValueTask LaterValueAsync() { await Task.Yield(); }
#pragma warning disable CS1998  // async methods without an await: they never suspend, so no state machine is boxed
        public static async Task<int> NowAsync() => 1000;
        public static async Task DoneAsync() { }
#pragma warning restore CS1998
        public static object WithLambda()
        {
            Func<object> make = static () => new Spark();
            return make();
        }
    }

    public static class Hops
    {
        public static object Hop1() => Hop2();
        public static object Hop2() => Hop3();
        public static object Hop3() => Hop4();
        public static object Hop4() => Hop5();
        public static object Hop5() => Hop6();
        public static object Hop6() { _ = new Mid(); return Hop7(); }
        public static object Hop7() => Hop8();
        public static object Hop8() { _ = new Near(); return Hop9(); }
        public static object Hop9() => new Far();
    }

    public sealed class Reaching : ISystem
    {
        public object? Last;
        readonly IShape shape = new Square();
        public void Declare(SystemBuilder b) => b.Name("Sample.Reaching").Group(SystemGroup.Simulation);
        public void OnCreate(World w) { Last = Helpers.Build(); }

        object Middle() => Helpers.Fill();

        int n0;
        public void OnUpdate(ref SystemContext ctx)
        {
            ++n0;
            Last = Middle();
            Last = Helpers.Walk(3);
            Last = shape.Area();
            Last = Helpers.WithLambda();
            Last = Hops.Hop1();
            Receipt r = new Ticket(n0);
            Last = r;
            int n = Helpers.Hoisted(Helpers.Inlined(2));
            if (Last == null)
            {
                Action keep = () => Last = n;
                keep();
            }
            for (int i = 0; i < 1; ++i)
            {
                int copy = i;
                Func<int> f = () => copy;
                Last = f();
            }
            foreach (var x in Helpers.Numbers()) Last = x;
            _ = Helpers.LaterAsync();
            _ = Helpers.LaterValueAsync();
            _ = Helpers.NowAsync();
            _ = Helpers.DoneAsync();
            score += new Score(1);
            Bell.Shared.Rung += Ring;
            foreach (var y in Shelf.Shared) Last = y;
            Last = Dedupe.Chain("a", "b", "c");
            Last = Dedupe.SharedClosure(n0);
            Last = MultiPath.BranchA(n0);
            Last = MultiPath.BranchB(n0);
        }

        Score score;
        static void Ring() { }
    }

    // D2: a concatenation chain is one String.Concat and lambdas sharing one scope share one closure allocation
    public static class Dedupe
    {
        public static string Chain(string a, string b, string c) => a + b + c;
        public static int SharedClosure(int k)
        {
            Func<int> first = () => k + 1;
            Func<int> second = () => k + 2;
            return first() + second();
        }
    }

    public sealed class Anchor { }

    // a site reached by several paths across entries and inner closure scopes at one location each report and count once
    public static class MultiPath
    {
        public static object BranchA(int k) => Alloc(k);
        public static object BranchB(int k) => Alloc(k);
        public static object BranchC(int k) => Alloc(k);
        public static object Alloc(int k)
        {
            _ = MultiScopeClosures(k);
            return new Anchor();
        }
        public static int MultiScopeClosures(int k)
        {
            int sum = 0;
            if (k > 0)
            {
                int a = k;
                Func<int> f = () => a;
                sum += f();
            }
            if (k < 0)
            {
                int b = k;
                Func<int> g = () => b;
                sum += g();
            }
            return sum;
        }
    }

    public sealed class SecondEntry : ISystem
    {
        public object? Last;
        public void Declare(SystemBuilder b) => b.Name("Sample.SecondEntry").Group(SystemGroup.Simulation);
        public void OnUpdate(ref SystemContext ctx)
        {
            Last = MultiPath.BranchA(1);
            Last = MultiPath.BranchC(2);
        }
    }
}
