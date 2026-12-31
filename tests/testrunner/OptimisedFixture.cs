// The tests' code is compiled as a game's in play, fully optimised at its first call (manual 22, "Test runner").
using System;
using System.Runtime.CompilerServices;
using System.Runtime.Loader;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerPassingOptimised
    {
        [Flags]
        private enum Marks { None, Seen = 1, Taken = 2 }

        private Marks _marks = Marks.Taken;
        private int _above;

        // both box their values where the code is not optimised, 24 bytes a box
        [MethodImpl(MethodImplOptions.NoInlining)]
        private void Flag() { if (_marks.HasFlag(Marks.Seen)) ++_above; }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private void Compare(int i) { if (((IComparable<int>)i).CompareTo(99) > 0) ++_above; }

        [Test]
        public void CodeThatAllocatesOnlyWhileItIsNotOptimisedReadsNothing()
        {
            Expect.AllocationFree(() => { for (int i = 0; i < 200; ++i) Flag(); }, "HasFlag");
            Expect.AllocationFree(() => { for (int i = 0; i < 200; ++i) Compare(i); }, "a call through an interface");
            Expect.Equal(100, _above);
        }

        [Test]
        public void TheTestsCouldBeUnloadedAndTheRuntimeCouldNot()
        {
            Expect.True(AssemblyLoadContext.GetLoadContext(typeof(RunnerPassingOptimised).Assembly)!.IsCollectible, "the tests' code");
            Expect.False(AssemblyLoadContext.GetLoadContext(typeof(Jage.World).Assembly)!.IsCollectible, "Jage.Runtime");
        }
    }
}
