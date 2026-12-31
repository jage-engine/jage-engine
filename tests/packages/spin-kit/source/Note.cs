// The package's one call: the text of its one asset, found under the package's prefix.
using Jage;

namespace SpinKit
{
    public static class Note
    {
        public static string Read() => Assets.Text(Assets.FindPath("spin-kit/note.txt")) ?? "";
    }
}
