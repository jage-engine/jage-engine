using System;
using System.Globalization;
using System.IO;
using System.Text;
using Jage;
using Jage.Input;

[assembly: Jage.Game(typeof(TestGameProbes.ProbeGame))]

namespace TestGameProbes
{
    // Test-only player probes kept out of the shipped TestGame assembly (manual 22, "Rebinding"; manual 28, "NativeAOT").
    public sealed class ProbeGame : IGame
    {
        public void Setup(GameSetup game)
        {
            var args = Application.CommandLineArgs;
            for (int i = 0; i + 2 < args.Length; ++i)
            {
                if (args[i] == "--input-trace" && args[i + 1] == "rebind")
                    game.Add(new RebindTrace(args[i + 2]));
#if JAGE_ENGINE_SERVICES
                else if (args[i] == "--input-trace" && args[i + 1] == "glyphs")
                    game.Add(new GlyphTrace(args[i + 2]));
                else if (args[i] == "--input-trace" && args[i + 1] == "navigation")
                    game.Add(new NavigationTrace(args[i + 2]));
#endif
            }
            string? hook = Environment.GetEnvironmentVariable("JAGE_TESTGAME_HOOK");
            if (hook == "suspend-rebind") game.Add(new SuspendRebindProbe(withHandlers: true));
            if (hook == "suspend-rebind-no-handlers") game.Add(new SuspendRebindProbe(withHandlers: false));
        }
    }

    // Deterministic pad-only rebind trace for player.input_rebind (manual 22, "Rebinding").
    internal sealed class RebindTrace : ISystem
    {
        private readonly string _path;
        private readonly StringBuilder _trace = new();
        private readonly InputActionMap _map = new("rebind-trace");
        private readonly InputAction _jump;
        private RebindOperation? _op;
        private int _frame;
        private int _rowClicks;
        private int _completedFired;

        public RebindTrace(string path)
        {
            _path = path;
            _jump = _map.Add("Jump", InputActionKind.Button).Bind("<Gamepad>/buttonSouth");
        }

        public void Declare(SystemBuilder b) => b.Name("tg-rebind-trace").Group(SystemGroup.Presentation).Doc("records deterministic pad-only interactive rebinding");
        public void OnCreate(World world) => _map.Enable();
        public void OnDestroy() => _map.Dispose();

#pragma warning disable JAGE0001
        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frame;
            if (!InputActionMap.InputGated && _op == null && _jump.WasPressed)
            {
                ++_rowClicks;
                _op = _jump.StartRebind(0, new RebindOptions { Devices = InputDeviceKinds.Gamepad });
                _op.Completed += _ => ++_completedFired;
            }
            string opState = _op == null ? "none" : _op.State.ToString();
            _trace.Append(_frame.ToString(CultureInfo.InvariantCulture)).Append('|')
                  .Append(_jump.Bindings[0].Path).Append('|')
                  .Append(_jump.IsPressed ? '1' : '0').Append('|')
                  .Append(_jump.WasPressed ? '1' : '0').Append('|')
                  .Append(_jump.WasReleased ? '1' : '0').Append('|')
                  .Append(opState).Append('|')
                  .Append(_rowClicks.ToString(CultureInfo.InvariantCulture)).Append('|')
                  .Append(_completedFired.ToString(CultureInfo.InvariantCulture)).Append('\n');
            if (_frame != 10) return;
            File.WriteAllText(_path, _trace.ToString(), new UTF8Encoding(false));
            Application.Quit(7);
        }
#pragma warning restore JAGE0001
    }

    // Suspension cancel probes for player.suspend (with and without Suspending/Resumed handlers).
    internal sealed class SuspendRebindProbe : ISystem
    {
        private readonly bool _withHandlers;
        private readonly InputActionMap _map;
        private readonly InputAction _jump;
        private RebindOperation? _op;
        private Action? _onSuspending;
        private Action<double>? _onResumed;
        private bool _started;
        private bool _resumed;
        private bool _postPrinted;
        private int _frames;

        public SuspendRebindProbe(bool withHandlers)
        {
            _withHandlers = withHandlers;
            _map = new InputActionMap(withHandlers ? "suspend-rebind" : "suspend-rebind-no-handlers");
            _jump = _map.Add("Jump", InputActionKind.Button).Bind("<Keyboard>/space");
        }

        public void Declare(SystemBuilder b) => b.Name(_withHandlers ? "tg-suspend-rebind" : "tg-suspend-rebind-no-handlers").Order(1);

#pragma warning disable JAGE0001
        public void OnCreate(World world)
        {
            _map.Enable();
            if (!_withHandlers) return;
            _onSuspending = () =>
            {
                string st = _op != null ? $"{_op.State} {_op.Result?.Reason}" : "none";
                Console.WriteLine($"testgame suspending-rebind {st} gated {InputActionMap.InputGated}");
            };
            _onResumed = _ =>
            {
                _resumed = true;
                Console.WriteLine("testgame resumed-rebind");
            };
            Application.Suspending += _onSuspending;
            Application.Resumed += _onResumed;
        }

        public void OnDestroy()
        {
            if (_onSuspending != null) Application.Suspending -= _onSuspending;
            if (_onResumed != null) Application.Resumed -= _onResumed;
            _onSuspending = null;
            _onResumed = null;
            _map.Dispose();
        }

        public void OnUpdate(ref SystemContext ctx)
        {
            ++_frames;
            if (!_started && _frames == 10)
            {
                _started = true;
                _op = _jump.StartRebind(0);
                _op.Completed += res =>
                {
                    Console.WriteLine($"testgame rebind-completed {res.State} {res.Reason} gated {InputActionMap.InputGated}");
                };
            }
            if (_resumed)
            {
                _resumed = false;
                Console.WriteLine("testgame system-after-resume-rebind");
            }
            if (_started && !_postPrinted && _op != null && _op.State != RebindState.Waiting)
            {
                _postPrinted = true;
                Console.WriteLine($"testgame rebind-post {_op.State} {_op.Result?.Reason} gated {InputActionMap.InputGated}");
            }
        }
#pragma warning restore JAGE0001
    }
}
