// A loop swapped for optimised code while it runs, whose frame is over 32 KB and holds a stack buffer (manual 22, "The JIT on arm64").
using System;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using Jage.Testing;

namespace RunnerFixture
{
    public class JitLoop
    {
        [InlineArray(40000)]
        private struct Large { private byte _first; }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private static int Tail(int n)
        {
            Large large = default;
            Span<int> four = stackalloc int[4];
            Fill(ref large, four, n);
            return large[n % 40000] + four[n & 3];
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void Fill(ref Large large, Span<int> four, int n)
        {
            large[n % 40000] = 1;
            four.Fill(n);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static int Loop(int n)
        {
            int sum = 0;
            for (int i = 0; i < n; i++) sum += i & 3;
            return sum + Tail(n);
        }

        // the tests' own code is optimised at its first call and never swapped: the loop runs in a copy the runtime loads for good, as it loads Jage.Runtime
        [Test]
        public void ALongLoopWithALargeFrameReturns()
        {
            Type kept = AssemblyLoadContext.Default.LoadFromAssemblyPath(typeof(JitLoop).Assembly.Location).GetType(typeof(JitLoop).FullName!)!;
            Expect.True(kept != typeof(JitLoop), "the tests' own assembly is not the one loaded for good");
            var loop = kept.GetMethod(nameof(Loop), BindingFlags.NonPublic | BindingFlags.Static)!.CreateDelegate<Func<int, int>>();
            Expect.Equal(250001, loop(100000));
        }
    }
}
