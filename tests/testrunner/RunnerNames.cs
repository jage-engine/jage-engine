// The display name of a [TestCase] (manual chapter 22, "Test runner"): a passing fixture and one whose names clash on purpose.
using System.Collections;
using Jage.Testing;

namespace RunnerFixture
{
    public class RunnerNames
    {
        [TestCase(2, 3, 5, TestName = "two and three")]
        [TestCase(4, 4, 8, TestName = "four and four")]
        [TestCase(1, 1, 2)]
        public void Adds(int a, int b, int sum)
        {
            Expect.Equal(sum, a + b);
            TestRun.WriteLine("named " + TestRun.Current.Name + " in " + TestRun.Current.FullName);
        }

        [FrameTest]
        [TestCase(3, TestName = "three frames")]
        [TestCase(5, TestName = "five frames")]
        public IEnumerator Counts(int frames)
        {
            for (int i = 0; i < frames; ++i) yield return null;
            TestRun.WriteLine("stepped " + TestRun.Current.FullName);
        }

        [TestCase(2, 3, 6, TestName = "two and three")]
        public void Multiplies(int a, int b, int product) { Expect.Equal(product, a * b); }

        [Test] public void Plain() { }
    }

    public class RunnerClash
    {
        [TestCase(1, TestName = "same")]
        [TestCase(2, TestName = "same")]
        [TestCase(3, TestName = "other")]
        public void Twice(int n) { }

        [TestCase(4, TestName = "same")]
        public void Once(int n) { }

        [TestCase(1, TestName = " ")]
        public void Blank(int n) { }

        [TestCase(8)]
        [TestCase(9, TestName = "Shadow[8]")]
        public void Shadow(int n) { }
    }
}
