// The test runner's --list acceptance (manual chapter 22, "Test runner"): fixtures that file-scoped scanning misses.
using Jage.Testing;

namespace RunnerFixture
{
    public abstract class ListingBase
    {
        [Test] public void Inherited() { }
    }

    // inherits its test from an abstract base, holds test cases and a nested fixture
    public class ListingDerived : ListingBase
    {
        [Test] public void Own() { }

        [TestCase(1)]
        [TestCase(2)]
        public void Cases(int n) { }

        public class ListingNested
        {
            [Test] public void Deep() { }
        }
    }

    public class ListingWithoutTests
    {
        public void NotATest() { }
    }

    internal class ListingHidden
    {
        [Test] public void Hidden() { }
    }
}

// a second namespace block of the same file
namespace RunnerFixture.Second
{
    public class ListingSecond
    {
        [Test] public void Later() { }
    }
}
