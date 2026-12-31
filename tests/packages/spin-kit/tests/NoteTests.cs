// Runs with jage script test --project <game> --package spin-kit, bound to the game's content.
using Jage.Testing;

namespace SpinKit.Tests
{
    public class NoteTests
    {
        [Test] public void TheAssetReadsUnderThePrefix() => Expect.Equal("spin kit note", Note.Read());
    }
}
