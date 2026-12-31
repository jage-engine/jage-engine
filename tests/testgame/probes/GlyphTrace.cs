#if JAGE_ENGINE_SERVICES
using System;
using System.Globalization;
using System.IO;
using System.Text;
using Jage;
using Jage.Input;
using Jage.UI;

namespace TestGameProbes
{
    // Deterministic active-class and glyph trace for player.input_glyphs (no rebind active; manual 13, 22, 26).
    internal sealed class GlyphTrace : ISystem
    {
        private readonly string _path;
        private readonly StringBuilder _trace = new();
        private readonly StringBuilder _frameEvents = new();
        private readonly InputActionMap _map = new("glyph-trace");
        private readonly InputAction _interact;
        private Document? _doc;
        private InputPrompt? _prompt;
        private ScheduledItem? _scheduled;
        private Action<InputDeviceClass, InputDeviceClass>? _onClassChanged;
        private int _frame;

        public GlyphTrace(string path)
        {
            _path = path;
            _interact = _map.Add("Interact", InputActionKind.Button).Bind("<Keyboard>/space").Bind("<Gamepad>/buttonSouth");
        }

        public void Declare(SystemBuilder b) => b.Name("tg-glyph-trace").Group(SystemGroup.Presentation).Doc("records deterministic active-class and prompt glyph transitions");

        public void OnCreate(World world)
        {
            _map.Enable();
            _doc = new Document();
            _doc.Panel = new PanelSettings { ScaleMode = PanelScaleMode.ConstantPixelSize };
            _doc.Load("<UI><InputPrompt name=\"p\" action=\"glyph-trace/Interact\" text=\"Interact\"/></UI>");
            _prompt = _doc.Root.Find<InputPrompt>("p");
            _onClassChanged = (was, now) =>
            {
                if (_frameEvents.Length > 0) _frameEvents.Append(',');
                _frameEvents.Append(was).Append("->").Append(now);
            };
            InputDevices.ActiveClassChanged += _onClassChanged;
            _scheduled = _prompt?.Schedule.Execute(RecordAfterHostUpdate);
            _scheduled?.Pause();
        }

        public void OnDestroy()
        {
            _scheduled?.Pause();
            _scheduled = null;
            if (_onClassChanged != null) InputDevices.ActiveClassChanged -= _onClassChanged;
            _onClassChanged = null;
            _doc?.Destroy();
            _doc = null;
            _prompt = null;
            _map.Dispose();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            _scheduled?.ExecuteLater(0);
        }

#pragma warning disable JAGE0001, JAGE0018
        private void RecordAfterHostUpdate()
        {
            ++_frame;
            var g = _interact.Glyph();
            string evs = _frameEvents.ToString();
            _frameEvents.Clear();
            float w = _prompt != null ? _prompt.Image.Layout.width : 0f;
            _trace.Append(_frame.ToString(CultureInfo.InvariantCulture)).Append('|')
                  .Append(InputDevices.ActiveClass).Append('|')
                  .Append(evs).Append('|')
                  .Append(g.Name).Append('|')
                  .Append(_interact.DisplayString()).Append('|')
                  .Append(w.ToString("F1", CultureInfo.InvariantCulture)).Append('\n');
            if (_frame != 12) return;
            File.WriteAllText(_path, _trace.ToString(), new UTF8Encoding(false));
            Application.Quit(7);
        }
#pragma warning restore JAGE0001, JAGE0018
    }
}
#endif
