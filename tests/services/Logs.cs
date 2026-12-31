// The host's log files, the log listener and the device facts through the C# surface (manual 26, "The player log"; chapter 04).
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    public static unsafe partial class Calls
    {
        private static readonly List<string> Heard = new();
        private static Action<int, string, string>? _hear;

        [UnmanagedCallersOnly]
        public static int LogFacts(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("log", Application.LogPath);
            r.Put("previous", Application.PreviousLogPath);
            r.Put("system", SystemInfo.OperatingSystem);
            r.Put("device", SystemInfo.DeviceName);
        });

        // subscribes; a handler's own diagnostic does not come back to it
        [UnmanagedCallersOnly]
        public static int LogListen(byte* utf8, int length) => Call(utf8, length, r =>
        {
            _hear = (severity, subsystem, message) =>
            {
                lock (Heard) Heard.Add($"{severity} {subsystem} {message}"); 
                Log.Info("fixture", "heard " + message);
            };
            Application.LogReceived += _hear;
            Log.Warning("fixture", "from C#");
            lock (Heard) r.Put("heard", string.Join("|", Heard));
        });

        // subscribes while no engine is attached: the listener starts at the attach
        [UnmanagedCallersOnly]
        public static int LogBeforeAttach(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Jage.Native.JageApi* api = Engine.Api;
            Engine.Api = null;
            _hear = (severity, subsystem, message) => { lock (Heard) Heard.Add($"{severity} {subsystem} {message}"); };
            Application.LogReceived += _hear;
            r.Put("attached", Engine.Attach(api));
            Log.Warning("fixture", "after the attach");
            lock (Heard) r.Put("heard", string.Join("|", Heard));
        });

        // thread T removes the last handler from inside it while thread U, inside the same listener, subscribes from inside it: both end
        [UnmanagedCallersOnly]
        public static int LogRemoveWhileAnotherSubscribes(byte* utf8, int length) => Call(utf8, length, r =>
        {
            using var tIn = new System.Threading.ManualResetEventSlim();
            using var uIn = new System.Threading.ManualResetEventSlim();
            Action<int, string, string> added = (severity, subsystem, message) => { };
            Action<int, string, string>? last = null;
            last = (severity, subsystem, message) =>
            {
                if (message == "from T")
                {
                    tIn.Set();
                    uIn.Wait(5000);
                    Application.LogReceived -= last;
                }
                else if (message == "from U")
                {
                    uIn.Set();
                    tIn.Wait(5000);
                    System.Threading.Thread.Sleep(50);
                    Application.LogReceived += added;
                }
            };
            Application.LogReceived += last;
            var t = new System.Threading.Thread(() => Log.Warning("fixture", "from T")) { IsBackground = true };
            var u = new System.Threading.Thread(() => Log.Warning("fixture", "from U")) { IsBackground = true };
            t.Start();
            u.Start();
            bool ended = t.Join(10000) && u.Join(10000);
            r.Put("ended", ended);
            if (ended) Application.LogReceived -= added;
        });

        [UnmanagedCallersOnly]
        public static int LogHeard(byte* utf8, int length) => Call(utf8, length, r =>
        {
            Application.LogReceived -= _hear;
            Log.Warning("fixture", "after the end");
            lock (Heard) { r.Put("heard", string.Join("|", Heard)); Heard.Clear(); }
        });
    }
}
