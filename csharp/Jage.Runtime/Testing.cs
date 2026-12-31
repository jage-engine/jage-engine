// source: own, manual 22 "Test runner"
using System.Runtime.CompilerServices;

// The test runner builds game setups and units itself (manual chapter 22, "Test runner").
[assembly: InternalsVisibleTo("Jage.Testing")]
// the runner's fixture reaches the system call's allocation count, ThreadAllocations (tests/testrunner/AllocationCountsFixture.cs)
[assembly: InternalsVisibleTo("RunnerFixture")]
