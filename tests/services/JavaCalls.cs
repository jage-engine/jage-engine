using System;
using System.Diagnostics;
using System.Globalization;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Jage;

namespace ServicesFixture
{
    // The Java surface through the ABI against the fake Java world of engine/platform/tests (manual 04, "Java calls").
    public static unsafe partial class Calls
    {
        [UnmanagedCallersOnly]
        public static int Java(byte* utf8, int length) => Call(utf8, length, r =>
        {
            // the kit's pattern: the activity and a class, a static call, both disposed
            using (var activity = Jage.Java.Activity)
            using (var kit = new JavaClass("com.example.Kit"))
            {
                r.Put("owner", kit.CallStatic<bool>("isDeviceOwner", activity));
                r.Put("transfer", kit.CallStatic<string>("transferTo", activity, "launcher"));
                r.Put("volume", kit.CallStatic<int>("setVolume", activity, 21));
                r.Put("headroom", kit.CallStatic<float>("thermalHeadroom", activity, 4).ToString(CultureInfo.InvariantCulture));
                kit.CallStatic("unlock", activity);
            }
            r.Put("live_after_kit", Jage.Java.Stats.Live);
            using var types = new JavaClass("com.example.Types");
            using var math = new JavaClass("java.lang.Math");
            string?[] words = { "a", null, "c" };
            string[] back = types.CallStatic<string[]>("echo", words);
            r.Put("strings", string.Join("|", Array.ConvertAll(back, s => s ?? "null")));
            byte[] bytes = types.CallStatic<byte[]>("echo", new byte[] { 1, 255 });
            r.Put("bytes", bytes.Length + " " + bytes[1]);
            r.Put("null", types.CallStatic<string>("echo", (string?)null) == null);
            r.Put("text", types.CallStatic<string>("echo", "ä\U0001D11E"));
            r.Put("long", types.CallStatic<long>("echo", 5000000000L));
            r.Put("double", types.CallStatic<double>("echo", 2.25).ToString(CultureInfo.InvariantCulture));
            r.Put("ints", string.Join(",", types.CallStatic<int[]>("echo", new[] { 1, 2, 3 })));
            JavaMethod abs = math.StaticMethod("abs", "(I)I");
            r.Put("member", abs.Call<int>(null, -5));
            using (var point = new JavaObject("com.example.Point", 3, 4))
            {
                int x = point.Get<int>("x");
                point.Set("x", 9);
                using JavaClass cls = point.Class;
                r.Put("point", x + " " + point.Get<int>("x") + " " + point.Call<int>("sum") + " " + cls.Method("sum", "()I").Call<int>(point));
                JavaObject echoed = types.CallStatic<JavaObject>("echo", point);
                r.Put("object", echoed.Call<int>("sum"));
                echoed.Dispose();
            }
            r.Put("counter", types.GetStatic<int>("counter"));
            // a call that asks for no result makes no handle, by name and by member, also for an object array
            using (var p = new JavaObject("com.example.Point", 1, 2))
            {
                uint liveBefore = Jage.Java.Stats.Live;
                p.Call("self");
                types.CallStatic("echo", p);
                types.CallStatic("objects", 2);
                types.StaticMethod("echo", "(Ljava/lang/Object;)Ljava/lang/Object;").Call(null, p);
                types.StaticMethod("objects", "(I)[Ljava/lang/Object;").Call(null, 2);
                r.Put("discard", Jage.Java.Stats.Live - liveBefore);
                // a result of another type than T: BadArgument, and the object it held released
                bool asInt = types.StaticMethod("echo", "(Ljava/lang/Object;)Ljava/lang/Object;").TryCall<int>(null, out _, p);
                string intStatus = Jage.Java.LastError.Status.ToString();
                bool asFloat = types.StaticMethod("echo", "(D)D").TryCall<float>(null, out _, 2.5);
                r.Put("mismatch", asInt + " " + intStatus + " " + asFloat + " " + Jage.Java.LastError.Status + " " + (Jage.Java.Stats.Live - liveBefore));
            }
            JavaObject[] made = types.CallStatic<JavaObject[]>("objects", 2);
            r.Put("objects", made.Length + " " + Jage.Java.Stats.Live);
            foreach (var o in made) o.Dispose();
            // an exception: false and the error from Try, a JavaException from the plain form
            r.Put("try_fail", types.TryCallStatic("fail", "boom") + " " + Jage.Java.LastError.ExceptionClass + " " + Jage.Java.LastError.Message);
            try
            {
                types.CallStatic("fail", "again");
                r.Put("thrown", "none");
            }
            catch (JavaException e)
            {
                r.Put("thrown", e.Error.Status + " " + e.Error.Message);
            }
            r.Put("no_member", types.TryCallStatic<int>("nope", out _) + " " + Jage.Java.LastError.Status);
            r.Put("bad_type", types.TryCallStatic<decimal>("echo", out _, 1) + " " + Jage.Java.LastError.Status);
            // no managed allocation on a primitive call, by member and by name
            for (int i = 0; i < 100; i++) { abs.Call<int>(null, -i); math.CallStatic<int>("abs", -i); }
            int sum = 0;
            var before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; i++) sum += abs.Call<int>(null, -i);
            long byMember = before.Bytes;
            before = ThreadAllocations.StartEmpty();
            for (int i = 0; i < 1000; i++) sum += math.CallStatic<int>("abs", -i);
            long byName = before.Bytes;
            before = ThreadAllocations.StartEmpty();
            long nothing = before.Bytes;
            r.Put("allocated", byMember + " " + byName + " " + nothing);
            // the device smoke's window: a Stopwatch made inside it counts its own object, one made before it nothing
            before = ThreadAllocations.StartEmpty();
            var started = Stopwatch.StartNew();
            long startNew = before.Bytes;
            started.Restart();
            _ = started.Elapsed;
            before = ThreadAllocations.StartEmpty();
            started.Restart();
            for (int i = 0; i < 1000; i++) sum += abs.Call<int>(null, -i);
            _ = started.Elapsed;
            started.Restart();
            for (int i = 0; i < 1000; i++) sum += math.CallStatic<int>("abs", -i);
            _ = started.Elapsed;
            r.Put("smoke_window", before.Bytes + " " + startNew);
            r.Put("sum", sum);
            const int Calls = 100000;
            for (int i = 0; i < 20000; i++) sum += abs.Call<int>(null, -i) + math.CallStatic<int>("abs", -i);  // both paths past the JIT's tiers
            double member = double.MaxValue, named = double.MaxValue;
            var watch = new Stopwatch();
            for (int round = 0; round < 3; round++)
            {
                watch.Restart();
                for (int i = 0; i < Calls; i++) sum += abs.Call<int>(null, -i);
                member = Math.Min(member, watch.Elapsed.TotalMilliseconds * 1e6 / Calls);
                watch.Restart();
                for (int i = 0; i < Calls; i++) sum += math.CallStatic<int>("abs", -i);
                named = Math.Min(named, watch.Elapsed.TotalMilliseconds * 1e6 / Calls);
            }
            r.Put("cost", member.ToString("F0", CultureInfo.InvariantCulture) + " " + named.ToString("F0", CultureInfo.InvariantCulture) + " " + (sum & 1));
            // a forgotten object: the finalizer releases it and counts it
            uint live = Jage.Java.Stats.Live;
            long finalized = Jage.Java.Stats.Finalized;
            Forget(types);
            GC.Collect();
            GC.WaitForPendingFinalizers();
            r.Put("finalized", (Jage.Java.Stats.Finalized - finalized) + " " + (Jage.Java.Stats.Live == live));
        });

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void Forget(JavaClass types)
        {
            for (int i = 0; i < 3; i++) _ = types.CallStatic<JavaObject>("echo", (JavaObject?)types);
        }

        // Without a backend: every Try form answers false with NotAvailable, the plain forms throw.
        [UnmanagedCallersOnly]
        public static int JavaUnavailable(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("available", Jage.Java.Available);
            r.Put("activity", Jage.Java.TryActivity(out _) + " " + Jage.Java.LastError.Status);
            r.Put("find", JavaClass.TryFind("java.lang.Math", out _) + " " + Jage.Java.LastError.Status);
            try
            {
                using var cls = new JavaClass("java.lang.Math");
                r.Put("thrown", "none");
            }
            catch (JavaException e)
            {
                r.Put("thrown", e.Error.Status);
            }
        });

        // Java calling back (manual 04, "Java callbacks"): a Frame handler waits for the frame end, an Immediate one answers on Java's thread
        private static JavaCallback? s_frame;
        private static JavaObject? s_frameListener;
        private static string s_frameLog = "";
        private static int s_frameThread;

        [UnmanagedCallersOnly]
        public static int JavaCallbacks(byte* utf8, int length) => Call(utf8, length, r =>
        {
            int main = Environment.CurrentManagedThreadId;
            r.Put("main", main);
            s_frameLog = "";
            s_frame = new JavaCallback(call =>
            {
                s_frameLog += call.Method + "(" + call.Get<int>(0) + (call.Count > 1 ? "," + call.Get<string>(1) : "") + ") ";
                s_frameThread = Environment.CurrentManagedThreadId;
            });
            s_frameListener = s_frame.Implement("com.example.Listener");
            using var fire = new JavaClass("com.example.Fire");
            r.Put("frame_answer", fire.CallStatic<int>("fire", s_frameListener, 42));
            r.Put("frame_before", s_frameLog.Length);
            // Immediate: the answer of answer(21) and a string, an object argument the handler keeps, the UI thread
            string kept = "";
            int uiThread = 0;
            using (var now = new JavaCallback(call =>
            {
                if (call.MethodName.SequenceEqual("answer")) call.Return(call.Get<int>(0) * 2);
                else if (call.MethodName.SequenceEqual("name")) call.Return("hand\u00e4");
                else if (call.MethodName.SequenceEqual("every"))
                {
                    using JavaObject activity = call.Get<JavaObject>(9);
                    kept = activity.Call<string>("getPackageName") + " " + call.Get<long>(5) + " " + string.Join(",", call.Get<int[]>(10)) + " " + call.Get<string>(8);
                }
                else if (call.MethodName.SequenceEqual("run")) uiThread = Environment.CurrentManagedThreadId;
            }, JavaDelivery.Immediate))
            {
                using JavaObject listener = now.Implement("com.example.Listener");
                using JavaObject run = now.Implement("java.lang.Runnable");
                using JavaObject activity = Jage.Java.Activity;
                r.Put("immediate_answer", fire.CallStatic<int>("fire", listener, 42));
                r.Put("immediate_name", fire.CallStatic<string>("name", listener));
                fire.CallStatic("every", listener, activity);
                r.Put("kept", kept);
                activity.Call("runOnUiThread", run);
                r.Put("ui_thread", uiThread != 0 && uiThread != main);
                r.Put("live_callbacks", Jage.Java.Stats.Callbacks);
            }
            // a handler that throws: reported once, Java gets the zero value, the next call runs
            int runs = 0;
            using (var thrower = new JavaCallback(call =>
            {
                runs++;
                if (call.MethodName.SequenceEqual("answer")) throw new InvalidOperationException("callback boom");
            }, JavaDelivery.Immediate))
            {
                using JavaObject listener = thrower.Implement("com.example.Listener");
                r.Put("thrown_answer", fire.CallStatic<int>("fire", listener, 10) + " " + runs);
                r.Put("thrown_again", fire.CallStatic<int>("fire", listener, 10) + " " + runs);
            }
            r.Put("bad_interface", MissingInterface());
            r.Put("after_dispose", Jage.Java.Stats.Callbacks);
        });

        private static string MissingInterface()
        {
            using var c = new JavaCallback(_ => { });
            return c.TryImplement(out _, "com.example.Nothing") + " " + Jage.Java.LastError.Status;
        }

        // After the C++ side ran the frame's poll: the Frame handler ran there, on this (the script) thread
        [UnmanagedCallersOnly]
        public static int JavaCallbacksAfter(byte* utf8, int length) => Call(utf8, length, r =>
        {
            r.Put("frame_log", s_frameLog.TrimEnd());
            r.Put("frame_thread", s_frameThread);
            s_frameListener?.Dispose();
            s_frame?.Dispose();
            s_frame?.Dispose();
            r.Put("callbacks", Jage.Java.Stats.Callbacks + " " + Jage.Java.Stats.CallbackCalls);
            r.Put("live", Jage.Java.Stats.Live);
        });
    }
}
