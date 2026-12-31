using System.Runtime.InteropServices;
using Jage.UI;

namespace Jage.Testing
{
    public static unsafe class UiLifecycleProbe
    {
        [UnmanagedCallersOnly]
        public static int ReleaseCreatesAnotherDocument(byte* utf8, int length)
        {
            var unit = new Unit("ui-lifecycle-probe");
            Unit? previous = Dispatch.CurrentUnit;
            Dispatch.CurrentUnit = unit;
            int detaches = 0;
            try
            {
                var first = new Document(40, 40);
                var child = new Element();
                child.OnDetachFromPanel(_ =>
                {
                    ++detaches;
                    var second = new Document(40, 40);
                    var secondChild = new Element();
                    secondChild.OnDetachFromPanel(_ => ++detaches);
                    second.Root.Add(secondChild);
                });
                first.Root.Add(child);
                Ui.Release(unit);
                bool owned = false;
                foreach (Document document in Document.All)
                    if (!document.Scene && unit.Owns(document.Owner)) { owned = true; break; }
                bool passed = detaches == 2 && !owned;
                Ui.Release(unit);
                return passed ? 0 : 1;
            }
            finally
            {
                Dispatch.CurrentUnit = previous;
            }
        }
    }
}
