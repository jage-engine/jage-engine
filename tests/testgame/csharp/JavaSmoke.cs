#if JAGE_ENGINE_SERVICES
using System;
using System.Diagnostics;
using System.Globalization;
using Jage;

namespace TestGame
{
    // The C# form of the Java report (manual 26, "The Java report"): `-- --java-smoke [--java-bounds member=<ns>,raw=<ns>]` runs it at Setup
    // through Jage.Java, framework classes only, one line per check under "java-cs:", then the game ends: exit 0, or 1 on a miss.
    internal static class JavaSmoke
    {
        private const double MemberCeilingNs = 1000;
        private static bool s_failed;

        private static void Line(string text) => Log.Info("platform", "java-cs: " + text);

        private static void NoteFailure(string text)
        {
            s_failed = true;
            Log.Error("platform", "java-cs: " + text);
        }

        private static string F(double v) => v.ToString("F0", CultureInfo.InvariantCulture);
        private static string BoundText(double v) => v.ToString("0.###", CultureInfo.InvariantCulture);
        private static string OneDecimal(double v) => v.ToString("F1", CultureInfo.InvariantCulture);

        // the game's own words after the player's "--": --java-bounds member=<ns>,raw=<ns>, repeatable key by key (a later key wins), the C#
        // call by member over the raw JNI call, raw from the C++ report's cost line of the same device; both or unchecked but for 1000 ns
        private static void SmokeBounds(string[] args, out double bound, out double raw)
        {
            bound = -1;
            raw = -1;
            int dashes = Array.IndexOf(args, "--");
            for (int i = dashes + 1; dashes >= 0 && i < args.Length; i++)
            {
                if (args[i] != "--java-bounds") continue;
                if (i + 1 >= args.Length)
                {
                    NoteFailure("FAILED --java-bounds takes member=<ns>,raw=<ns>");
                    return;
                }
                foreach (string item in args[++i].Split(','))
                {
                    int eq = item.IndexOf('=');
                    double v = 0;
                    bool number = eq > 0 && double.TryParse(item.AsSpan(eq + 1), NumberStyles.AllowDecimalPoint, CultureInfo.InvariantCulture, out v) && v > 0;
                    string key = eq > 0 ? item.Substring(0, eq) : item;
                    if (number && key == "member") bound = v;
                    else if (number && key == "raw") raw = v;
                    else NoteFailure("FAILED --java-bounds takes member=<ns>,raw=<ns>, not " + item);
                }
            }
        }

        public static void Run(string[] args)
        {
            SmokeBounds(args, out double bound, out double raw);
            if (!Java.Available)
            {
                Line("not available");
            }
            else
            {
                try
                {
                    // a debuggable app runs its JNI checked and profiled: its figures are printed, never bounded (the C++ report's rule)
                    bool development = DebuggableApp();
                    if (development && (bound > 0 || raw > 0))
                    {
                        NoteFailure("bounds are not checked in a development build");
                        Log.Error("platform", "java-cs report FAILED");
                        Application.Quit(2);
                        return;
                    }
                    Report(bound, raw, development);
                }
                catch (JavaException e)
                {
                    NoteFailure("FAILED " + e.Error.Status + ": " + e.Message);
                }
            }
            if (s_failed) Log.Error("platform", "java-cs report FAILED");
            else Log.Info("platform", "java-cs report end");
            Application.Quit(s_failed ? 1 : 0);
        }

        // the system's own answer, the one the platform entry reads: getApplicationInfo().flags has ApplicationInfo.FLAG_DEBUGGABLE
        private static bool DebuggableApp()
        {
            using var activity = Java.Activity;
            using var info = activity.Call<JavaObject>("getApplicationInfo");
            using var flags = new JavaClass("android.content.pm.ApplicationInfo");
            return (info.Get<int>("flags") & flags.GetStatic<int>("FLAG_DEBUGGABLE")) != 0;
        }

        private static void Report(double bound, double raw, bool development)
        {
            using (var build = new JavaClass("android.os.Build"))
            using (var version = new JavaClass("android.os.Build$VERSION"))
                Line("available, model " + build.GetStatic<string>("MODEL") + ", sdk " + version.GetStatic<int>("SDK_INT"));
            using var str = new JavaClass("java.lang.String");
            using var arrays = new JavaClass("java.util.Arrays");
            Line("types ok " + str.CallStatic<string>("valueOf", true) + "," + str.CallStatic<string>("valueOf", 'ä') + "," + str.CallStatic<string>("valueOf", 70000) + "," +
                 str.CallStatic<string>("valueOf", 5000000000L) + "," + str.CallStatic<string>("valueOf", 1.5f) + "," + str.CallStatic<string>("valueOf", 2.25) + "," +
                 str.CallStatic<string>("valueOf", "ä𝄞") + "," + arrays.CallStatic<string>("toString", new[] { 1, 2, 3 }) + "," +
                 arrays.CallStatic<string>("toString", new[] { "a", "b" }));
            using (var boolean = new JavaClass("java.lang.Boolean"))
            using (var b = new JavaClass("java.lang.Byte"))
            using (var sh = new JavaClass("java.lang.Short"))
            using (var l = new JavaClass("java.lang.Long"))
            using (var f = new JavaClass("java.lang.Float"))
            using (var d = new JavaClass("java.lang.Double"))
            using (var text = new JavaObject("java.lang.String", "hello"))
                Line("results ok " + boolean.CallStatic<bool>("parseBoolean", "true") + " " + b.CallStatic<sbyte>("parseByte", "-7") + " " + text.Call<char>("charAt", 1) + " " +
                     sh.CallStatic<short>("parseShort", "-300") + " " + l.CallStatic<long>("parseLong", "5000000000") + " " +
                     f.CallStatic<float>("parseFloat", "1.5").ToString(CultureInfo.InvariantCulture) + " " + d.CallStatic<double>("parseDouble", "2.25").ToString(CultureInfo.InvariantCulture) +
                     " " + text.Call<int>("length") + " " + string.Join(",", text.Call<char[]>("toCharArray")));
            using (var system = new JavaClass("java.lang.System"))
            {
                string? none = system.CallStatic<string>("getProperty", "jage.no.such.property");
                string passed = str.StaticMethod("valueOf", "(Ljava/lang/Object;)Ljava/lang/String;").Call<string>(null, (JavaObject?)null);
                Line("null ok " + (none == null ? "null" : none) + " " + passed);
            }
            using (var integer = new JavaClass("java.lang.Integer"))
            {
                bool parsed = integer.TryCallStatic<int>("parseInt", out _, "x");
                var error = Java.LastError;
                Line("exception " + parsed + " " + error.ExceptionClass + ": " + error.Message + ", then " + integer.CallStatic<int>("parseInt", "42"));
            }
            using var math = new JavaClass("java.lang.Math");
            JavaMethod abs = math.StaticMethod("abs", "(I)I");
            const int Calls = 100000;
            int sum = 0;
            for (int i = 0; i < 1000; i++) sum += abs.Call<int>(null, -i) + math.CallStatic<int>("abs", -i);
            // the counter sees the two timed loops alone: the 40-byte Stopwatch is made and used once before its first read
            var watch = new Stopwatch();
            watch.Restart();
            _ = watch.Elapsed;
            var before = ThreadAllocations.StartEmpty();
            watch.Restart();
            for (int i = 0; i < Calls; i++) sum += abs.Call<int>(null, -i);
            double member = watch.Elapsed.TotalMilliseconds * 1e6 / Calls;
            watch.Restart();
            for (int i = 0; i < Calls; i++) sum += math.CallStatic<int>("abs", -i);
            double named = watch.Elapsed.TotalMilliseconds * 1e6 / Calls;
            long bytes = before.Bytes;
            string cost = "cost member " + F(member) + " ns, named " + F(named) + " ns, managed bytes " + bytes + " (" + (sum & 1) + ")";
            bool checkedBound = !development && bound > 0 && raw > 0;
            bool overCeiling = !development && member > MemberCeilingNs;
            bool missed = overCeiling || (checkedBound && member - raw > bound) || bytes != 0;
            string end = development ? ", unchecked: development build" : checkedBound ? ", within member " + BoundText(bound) + " over raw " + BoundText(raw) : ", unchecked but for member under " + BoundText(MemberCeilingNs);
            Line(missed ? cost : cost + end);
            if (overCeiling) NoteFailure("cost FAILED member total " + OneDecimal(member) + " over " + BoundText(MemberCeilingNs));
            if (checkedBound && member - raw > bound) NoteFailure("cost FAILED member " + OneDecimal(member - raw) + " over " + BoundText(bound));
            if (bytes != 0) NoteFailure("cost FAILED managed bytes " + bytes + " over 0");
            var stats = Java.Stats;
            Line("handles live " + (stats.Live - 3) + " beside the report's own 3, finalized " + stats.Finalized);
        }
    }
}
#endif
