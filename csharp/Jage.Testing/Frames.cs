using System;
using System.Collections;
using System.Collections.Generic;
using System.Diagnostics;
#if JAGE_ENGINE_SERVICES
using Jage.Audio;
#endif
using Jage.Collections;

namespace Jage.Testing
{
    // Drives a frame test like a coroutine: a stack of enumerators, one base step per frame.
    internal static class Frames
    {
        internal static void Run(IEnumerator routine, Deadline deadline)
        {
            var stack = new Stack<IEnumerator>();
            stack.Push(routine);
#if JAGE_ENGINE_SERVICES
            _audioFrame = AudioEngine.FrameSerial;
#endif
            try
            {
                while (stack.Count > 0)
                {
                    IEnumerator top = stack.Peek();
                    if (!top.MoveNext())
                    {
                        stack.Pop();
                        (top as IDisposable)?.Dispose();
                        continue;
                    }
                    deadline.Check();
                    object? yielded = top.Current;
                    switch (yielded)
                    {
                        case null: Step(deadline); break;
                        case IEnumerator nested: stack.Push(nested); break;
                        case WaitInstruction wait: Execute(wait, deadline); break;
                        case IFrameWait pending: Await(pending, deadline); break;
                        default: throw new InvalidOperationException("A frame test yielded " + yielded?.GetType().FullName + "; it yields null, an IEnumerator, a Wait instruction or something to wait for (a scene load)");
                    }
                }
            }
            finally
            {
                while (stack.Count > 0) (stack.Pop() as IDisposable)?.Dispose();
            }
        }

        private static long _netFrames;
#if JAGE_ENGINE_SERVICES
        private static ulong _audioFrame;
#endif

        // one frame: a new input frame, one base step, the networked worlds one tick on, then the engine services and the Presentation
        // systems (chapters 22 and 26)
        private static void Step(Deadline deadline)
        {
            Jage.Input.Input.Update();
            var previous = Behaviours.Presenting;
            Behaviours.Presenting = TestRun.World;
            try { TestRun.Simulation.Run(1); }
            finally { Behaviours.Presenting = previous; }
            if (NetWorlds.All.Count != 0)
            {
                long n = ++_netFrames, hz = Session.Hz;
                NetWorlds.Update(n / hz * 1_000_000_000L + n % hz * 1_000_000_000L / hz);
            }
            Services.Frame(TestRun.Simulation, 1f / Session.Hz);
#if JAGE_ENGINE_SERVICES
            if (_audioFrame == AudioEngine.FrameSerial) AudioEngine.Frame(1.0 / Session.Hz);
            _audioFrame = AudioEngine.FrameSerial;
#endif
            TempArena.Reset();
            deadline.Check();
        }

        private static void Await(IFrameWait pending, Deadline deadline)
        {
            for (int frames = 0; !pending.IsDone; ++frames)
            {
                if (frames >= Session.MaxFrames) throw new ExpectationFailedException(pending.GetType().Name + " was not done after " + Session.MaxFrames + " frames");
                Step(deadline);
            }
        }

        private static void Execute(WaitInstruction wait, Deadline deadline)
        {
            switch (wait.Kind)
            {
                case WaitKind.Frames:
                    for (int i = 0; i < wait.Frames; ++i) Step(deadline);
                    break;
                case WaitKind.RealTime:
                    var clock = Stopwatch.StartNew();
                    while (clock.Elapsed.TotalSeconds < wait.Seconds) Step(deadline);
                    break;
                default:
                    bool until = wait.Kind == WaitKind.Until;
                    for (int frames = 0; wait.Condition!() != until; ++frames)
                    {
                        if (frames >= Session.MaxFrames)
                            throw new ExpectationFailedException("Wait." + (until ? "Until" : "While") + "(" + wait.Text + ") gave up after " + Session.MaxFrames + " frames");
                        Step(deadline);
                    }
                    break;
            }
        }
    }
}
