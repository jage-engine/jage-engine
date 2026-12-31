#if JAGE_ENGINE_SERVICES
using System.IO;
using System.Text;
using Jage;
using Jage.UI;

namespace TestGameProbes
{
    internal sealed class NavigationTrace(string path) : ISystem
    {
        private readonly StringBuilder _trace = new();
        private Document _menu = null!, _lower = null!;
        private int _frame;

        public void Declare(SystemBuilder b) => b.Name("jage-navigation").Group(SystemGroup.Presentation).Doc("records screen input after routing");

        public void OnCreate(World world)
        {
            _lower = new Document(400, 300);
            _lower.Load("""<UI><Button name="below" style="position: absolute; left: 0; top: 0; width: 80px; height: 60px"/></UI>""");
            _lower.Root.Find("below")!.OnClick(_ => _trace.Append("below "));
            _menu = new Document(400, 300);
            _menu.Load("""
                <UI>
                    <Button name="a" style="position: absolute; left: 110px; top: 70px; width: 80px; height: 40px"/>
                    <Button name="b" style="position: absolute; left: 210px; top: 70px; width: 80px; height: 40px"/>
                    <Button name="c" style="position: absolute; left: 110px; top: 130px; width: 80px; height: 40px"/>
                    <Button name="d" style="position: absolute; left: 210px; top: 130px; width: 80px; height: 40px"/>
                </UI>
                """);
            _menu.Modal = true;
            _menu.Root.OnCancel(e => { _trace.Append("cancel "); e.PreventDefault(); });
            _menu.Root.OnNavigationMove(e => _trace.Append(e.Direction).Append(' '));
            foreach (string name in new[] { "a", "b", "c", "d" })
            {
                var button = _menu.Root.Find(name)!;
                button.OnFocus(_ => _trace.Append(name).Append(' '));
                button.OnClick(_ => _trace.Append("submit ").Append(name).Append(' '));
            }
            _menu.Root.Find("a")!.Focus();
        }

        public void OnDestroy() { _menu.Destroy(); _lower.Destroy(); }

#pragma warning disable JAGE0001
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frame;
            if (_frame == 82) _menu.Modal = false;
            if (_frame != 90) return;
            File.WriteAllText(path, _trace.ToString().Trim(), new UTF8Encoding(false));
            Application.Quit(7);
        }
#pragma warning restore JAGE0001
    }
}
#endif
