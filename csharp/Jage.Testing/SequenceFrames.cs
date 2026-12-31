using System.Collections;

namespace Jage.Testing
{
    public static class SequenceFrames
    {
        /// <summary>Yield from a frame test to advance one play by exact intervals at the test frequency.</summary>
        public static IEnumerator Advance(SequenceHandle handle, int frames)
        {
            Expect.True(handle.AdvanceFrames(frames, (int)Session.Hz), "The sequence could not advance by the requested frames");
            yield break;
        }
    }
}
