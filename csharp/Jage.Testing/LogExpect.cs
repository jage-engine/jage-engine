using System;
using System.Collections.Generic;
using System.Text;
using System.Text.RegularExpressions;

namespace Jage.Testing
{
    /// <summary>The values Jage.Log.Emit takes.</summary>
    public enum Severity { Info = 1, Warning = 2, Error = 3 }

    /// <summary>Log checks of a test: an expectation consumes the first matching message logged after it, and an Error nobody expected fails the test. With the engine's app service the source is Application.LogReceived, which carries the engine's own diagnostics too; else Log.Emitted.</summary>
    public static class LogExpect
    {
        private sealed class Expectation
        {
            internal Severity Severity;
            internal string? Text;
            internal Regex? Pattern;
            internal bool Matches(Severity severity, string text) => severity == Severity && (Pattern != null ? Pattern.IsMatch(text) : text == Text);
            public override string ToString() => "[" + Severity + "] " + (Pattern != null ? "matching " + Pattern : Text);
        }

        private static readonly object Lock = new();
        private static readonly List<Expectation> Pending = new();
        private static readonly List<string> Unexpected = new();
        private static bool _active;
        // subscriptions change under Gate, never under Lock: removing the engine's listener waits for its calls, which take Lock
        private static readonly object Gate = new();
        private static bool _begun, _listening;
        private static volatile bool _native;
        private static int _paused;  // the depth of nested Pause scopes

        /// <summary>Errors nobody expected do not fail the test; reset at the start of every test.</summary>
        public static bool IgnoreFailing { get; set; }

        public static void Message(Severity severity, string message)
        {
            lock (Lock) Pending.Add(new Expectation { Severity = severity, Text = message });
        }

        public static void Message(Severity severity, Regex pattern)
        {
            lock (Lock) Pending.Add(new Expectation { Severity = severity, Pattern = pattern });
        }

        /// <summary>While the scope lives, log lines go to the engine without the expectations' listener, as in a game that attaches none: what a measurement of Log calls takes (using var _ = LogExpect.Pause();)</summary>
        public static Paused Pause()
        {
            lock (Gate)
            {
                if (!_begun) return new Paused(false);
                if (_paused++ == 0) Detach();
                return new Paused(true);
            }
        }

        public readonly struct Paused : IDisposable
        {
            private readonly bool _attached;
            internal Paused(bool attached) => _attached = attached;
            public void Dispose()
            {
                if (!_attached) return;
                lock (Gate)
                    if (_paused > 0 && --_paused == 0 && _begun) Attach();
            }
        }

        /// <summary>fails now when an Error arrived that no expectation consumed</summary>
        public static void NoUnexpected()
        {
            lock (Lock)
                if (!IgnoreFailing && Unexpected.Count != 0) throw new ExpectationFailedException(UnexpectedText());
        }

        internal static void Begin()
        {
            lock (Lock)
            {
                Pending.Clear();
                Unexpected.Clear();
                IgnoreFailing = false;
                _active = true;
            }
            lock (Gate)
            {
                _begun = true;
                _paused = 0;
                Attach();
            }
        }

        // the failure text for the test's end, null when the log is as expected
        internal static string? Finish()
        {
            lock (Lock)
            {
                var text = new StringBuilder();
                foreach (Expectation e in Pending) text.Append(text.Length == 0 ? "" : "\n").Append("Expected log message was not logged: ").Append(e);
                if (!IgnoreFailing && Unexpected.Count != 0) text.Append(text.Length == 0 ? "" : "\n").Append(UnexpectedText());
                return text.Length == 0 ? null : text.ToString();
            }
        }

        internal static void End()
        {
            lock (Gate)
            {
                Detach();
                _begun = false;
                _paused = 0;
            }
            lock (Lock)
            {
                _active = false;
                Pending.Clear();
                Unexpected.Clear();
                IgnoreFailing = false;
            }
        }

        private static string UnexpectedText()
        {
            var text = new StringBuilder("Unexpected error message logged: ");
            for (int i = 0; i < Unexpected.Count; ++i) text.Append(i == 0 ? "" : "\n  and: ").Append(Unexpected[i]);
            return text.ToString();
        }

        private static void Attach()
        {
            if (_listening) return;
            _native = Services.Available(Jage.Native.Abi.JAGE_SERVICE_APP);
            if (_native) Application.LogReceived += OnReceived;
            Log.Emitted += OnEmitted;
            _listening = true;
        }

        private static void Detach()
        {
            if (!_listening) return;
            Log.Emitted -= OnEmitted;
            if (_native) Application.LogReceived -= OnReceived;
            _listening = false;
        }

        // attached, a Log call reaches OnReceived through the engine, except inside a LogReceived dispatch, where the engine does not call again
        private static void OnEmitted(int severity, string subsystem, string text)
        {
            if (_native && !Application.Receiving) return;
            Record(severity, subsystem, text);
        }

        private static void OnReceived(int severity, string subsystem, string text) => Record(severity, subsystem, text);

        private static void Record(int severity, string subsystem, string text)
        {
            Severity s = severity <= 1 ? Severity.Info : severity == 2 ? Severity.Warning : Severity.Error;
            lock (Lock)
            {
                if (!_active) return;
                for (int i = 0; i < Pending.Count; ++i)
                {
                    if (!Pending[i].Matches(s, text)) continue;
                    Pending.RemoveAt(i);
                    return;
                }
                if (s == Severity.Error) Unexpected.Add(subsystem + ": " + text);
            }
        }
    }
}
