using Jage;
using Jage.Input;
using Jage.UI;

namespace __NAME__
{
    // The credits over the game (assets/ui/credits.xml): the HUD's button, F1 or a pad's view button opens them; Back, Escape or a pad's east button closes them.
    public sealed class CreditsSystem : ISystem
    {
        private static CreditsSystem? _current;
        private InputActionMap? _controls;
        private InputAction? _open;
        private Document? _page;
        private bool _closing;

        public static void Open() => _current?.Show();

        public void Declare(SystemBuilder b) => b.Name("__NAME__.credits").Group(SystemGroup.Presentation).Doc("shows the credits over the game");

        public void OnCreate(World world)
        {
            _current = this;
            _controls = InputActionMap.Find("controls");
            _controls?.TryGet("Credits", out _open);
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            if (_closing) Close();
            else if (_open != null && _open.WasPressed) Show();
        }

        [PerEvent("the player opens the credits")]
        private void Show()
        {
            if (_page != null) return;
            _page = new Document
            {
                SortingOrder = 100,
                Modal = true,
                Panel = new PanelSettings { ScaleMode = PanelScaleMode.ScaleWithScreenSize, ReferenceSize = new Vec2(1280, 720), Match = 0.5f },
            };
            if (!_page.Load(Assets.FindPath("ui/credits.xml"))) { Log.Error("__NAME__", "ui/credits.xml did not load: " + _page.Issues); Close(); return; }
            _page.Root.OnCancel(e => { _closing = true; e.PreventDefault(); });
            _page.Root.Find("credits-page")?.Focus();
            // the character stands still while the page has the keys
            _controls?.Disable();
        }

        private void Close()
        {
            _closing = false;
            _page?.Destroy();
            _page = null;
            _controls?.Enable();
        }

        public void OnDestroy()
        {
            Close();
            if (_current == this) _current = null;
        }
    }
}
