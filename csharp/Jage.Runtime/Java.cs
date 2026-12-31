// source: own, manual 22 "Java"
using System;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using Jage.Native;

namespace Jage
{
    /// <summary>Calls into Java from game code (manual 04, "Java calls"; manual 22, "Java"). Every platform but Android answers NotAvailable. Try forms answer false and leave the failure in Java.LastError; the plain forms throw JavaException. Arguments are JavaArg structs, so a call boxes nothing; a primitive call by JavaMethod allocates no managed memory.</summary>
    public enum JavaStatus { Ok, NotAvailable, NoClass, NoMember, Ambiguous, Exception, BadArgument, Released, Full }

    public enum JavaType : byte { Void, Boolean, Byte, Char, Short, Int, Long, Float, Double, String, Object }

    public readonly record struct JavaError(JavaStatus Status, string Message, string? ExceptionClass);

    public readonly record struct JavaStats(uint Live, uint Peak, uint AttachedThreads, uint Members, ulong Calls, ulong Exceptions, ulong Resolutions,
                                            ulong ScratchBytes, long JavaNs, long Finalized, uint Callbacks, ulong CallbackCalls, ulong CallbackDrops);

    public sealed class JavaException : Exception
    {
        public JavaError Error { get; }
        public JavaException(JavaError error)
            : base(error.ExceptionClass != null ? error.ExceptionClass + ": " + error.Message : error.Status + ": " + error.Message) => Error = error;
    }

    /// <summary>One argument: implicit from bool, sbyte, byte (Java byte), char, short, int, long, float, double, string, JavaObject, and arrays of each.</summary>
    public readonly struct JavaArg
    {
        internal readonly uint Type;
        internal readonly ulong Bits;
        internal readonly object? Ref;

        private JavaArg(uint type, ulong bits, object? reference)
        {
            Type = type;
            Bits = bits;
            Ref = reference;
        }

        private static JavaArg Of(JavaType t, ulong bits) => new((uint)t, bits, null);
        private static JavaArg Of(JavaType t, object? reference, bool array) =>
            reference == null ? Null(t, array) : new((uint)t | (array ? Abi.JAGE_JAVA_ARRAY : 0u), 0, reference);

        /// <summary>A typed Java null.</summary>
        public static JavaArg Null(JavaType type, bool array = false) => new((uint)type | Abi.JAGE_JAVA_NULL | (array ? Abi.JAGE_JAVA_ARRAY : 0u), 0, null);

        public static implicit operator JavaArg(bool v) => Of(JavaType.Boolean, v ? 1UL : 0UL);
        public static implicit operator JavaArg(sbyte v) => Of(JavaType.Byte, (ulong)(long)v);
        public static implicit operator JavaArg(byte v) => Of(JavaType.Byte, (ulong)(long)(sbyte)v);
        public static implicit operator JavaArg(char v) => Of(JavaType.Char, v);
        public static implicit operator JavaArg(short v) => Of(JavaType.Short, (ulong)(long)v);
        public static implicit operator JavaArg(int v) => Of(JavaType.Int, (ulong)(long)v);
        public static implicit operator JavaArg(long v) => Of(JavaType.Long, (ulong)v);
        public static implicit operator JavaArg(float v) => Of(JavaType.Float, BitConverter.SingleToUInt32Bits(v));
        public static implicit operator JavaArg(double v) => Of(JavaType.Double, BitConverter.DoubleToUInt64Bits(v));
        public static implicit operator JavaArg(string? v) => Of(JavaType.String, v, false);
        public static implicit operator JavaArg(JavaObject? v) => v == null ? Null(JavaType.Object) : new((uint)JavaType.Object, 0, v);
        public static implicit operator JavaArg(bool[]? v) => Of(JavaType.Boolean, v, true);
        public static implicit operator JavaArg(sbyte[]? v) => Of(JavaType.Byte, v, true);
        public static implicit operator JavaArg(byte[]? v) => Of(JavaType.Byte, v, true);
        public static implicit operator JavaArg(char[]? v) => Of(JavaType.Char, v, true);
        public static implicit operator JavaArg(short[]? v) => Of(JavaType.Short, v, true);
        public static implicit operator JavaArg(int[]? v) => Of(JavaType.Int, v, true);
        public static implicit operator JavaArg(long[]? v) => Of(JavaType.Long, v, true);
        public static implicit operator JavaArg(float[]? v) => Of(JavaType.Float, v, true);
        public static implicit operator JavaArg(double[]? v) => Of(JavaType.Double, v, true);
        public static implicit operator JavaArg(string?[]? v) => Of(JavaType.String, v, true);
        public static implicit operator JavaArg(JavaObject?[]? v) => Of(JavaType.Object, v, true);
    }

    public static unsafe class Java
    {
        [ThreadStatic] private static string? t_managedMessage;
        [ThreadStatic] private static JavaStatus t_managedStatus;
        internal static long s_finalized;

        public static bool Available => Engine.Attached && Engine.Api->java_available() != 0;

        /// <summary>A new handle of the current activity each read: dispose it. JavaException off Android.</summary>
        public static JavaObject Activity => TryActivity(out var a) ? a : throw new JavaException(LastError);

        public static bool TryActivity([NotNullWhen(true)] out JavaObject? activity)
        {
            activity = null;
            ulong h = 0;
            if (!Check(Engine.Attached ? Engine.Api->java_activity(&h) : (int)JavaStatus.NotAvailable)) return false;
            activity = new JavaObject(h);
            return true;
        }

        /// <summary>This thread's last failure; unchanged by a call that succeeds.</summary>
        public static JavaError LastError
        {
            get
            {
                if (t_managedMessage != null) return new JavaError(t_managedStatus, t_managedMessage, null);
                if (!Engine.Attached) return new JavaError(JavaStatus.NotAvailable, "the engine is not attached", null);
                ushort* text = null;
                var status = (JavaStatus)Engine.Api->java_error(0, &text);
                uint n = Engine.Api->java_error(1, &text);
                string message = text == null ? "" : new string((char*)text, 0, (int)n);
                n = Engine.Api->java_error(2, &text);
                string? cls = n == 0 || text == null ? null : new string((char*)text, 0, (int)n);
                return new JavaError(status, message, cls);
            }
        }

        public static JavaStats Stats
        {
            get
            {
                const int Known = 12;
                ulong* v = stackalloc ulong[Known];
                for (int i = 0; i < Known; i++) v[i] = 0;
                uint n = Engine.Attached ? Engine.Api->java_stats(v, Known) : 0;  // the values the engine has, up to the ones read here
                if (n < Known) for (uint i = n; i < Known; i++) v[i] = 0;
                return new JavaStats((uint)v[0], (uint)v[1], (uint)v[2], (uint)v[3], v[4], v[5], v[6], v[7], (long)v[8], Interlocked.Read(ref s_finalized),
                                     (uint)v[9], v[10], v[11]);
            }
        }

        internal static bool Check(int status)
        {
            if (status == 0) return true;
            t_managedMessage = null;
            return false;
        }

        internal static bool Fail(JavaStatus status, string message)
        {
            t_managedStatus = status;
            t_managedMessage = message;
            return false;
        }

        internal static JavaException Error() => new(LastError);
    }

    internal static unsafe class JavaNative
    {
        internal const int MaxArguments = 16;

        // The arguments as JageJavaValues: strings and primitive arrays pinned, string and object arrays copied to native memory.
        internal static bool Pack(ReadOnlySpan<JavaArg> args, JageJavaValue* values, GCHandle* pins, void** blocks)
        {
            for (int i = 0; i < args.Length; i++)
            {
                ref readonly JavaArg a = ref args[i];
                pins[i] = default;
                blocks[i] = null;
                values[i] = new JageJavaValue { type = a.Type, count = 0, bits = a.Bits, data = null };
                if ((a.Type & Abi.JAGE_JAVA_NULL) != 0 || a.Ref == null) continue;
                switch (a.Ref)
                {
                    case JavaObject o:
                        values[i].bits = o.RawHandle;
                        break;
                    case string s:
                        pins[i] = GCHandle.Alloc(s, GCHandleType.Pinned);
                        values[i].type |= Abi.JAGE_JAVA_UTF16;
                        values[i].count = (uint)s.Length;
                        values[i].data = (void*)pins[i].AddrOfPinnedObject();
                        break;
                    case string?[] list:
                    {
                        nuint chars = 0;
                        foreach (string? s in list) chars += (nuint)(s?.Length ?? 0);
                        var block = (byte*)NativeMemory.Alloc((nuint)list.Length * (nuint)sizeof(JageJavaValue) + chars * 2 + 1);
                        blocks[i] = block;
                        var items = (JageJavaValue*)block;
                        char* text = (char*)(block + list.Length * sizeof(JageJavaValue));
                        for (int k = 0; k < list.Length; k++)
                        {
                            string? s = list[k];
                            if (s == null) { items[k] = new JageJavaValue { type = Abi.JAGE_JAVA_STRING | Abi.JAGE_JAVA_NULL }; continue; }
                            s.AsSpan().CopyTo(new Span<char>(text, s.Length));
                            items[k] = new JageJavaValue { type = Abi.JAGE_JAVA_STRING | Abi.JAGE_JAVA_UTF16, count = (uint)s.Length, data = text };
                            text += s.Length;
                        }
                        values[i].count = (uint)list.Length;
                        values[i].data = items;
                        break;
                    }
                    case JavaObject?[] objects:
                    {
                        var handles = (ulong*)NativeMemory.Alloc((nuint)objects.Length * 8 + 8);
                        blocks[i] = handles;
                        for (int k = 0; k < objects.Length; k++) handles[k] = objects[k]?.RawHandle ?? 0;
                        values[i].count = (uint)objects.Length;
                        values[i].data = handles;
                        break;
                    }
                    case Array array:
                        pins[i] = GCHandle.Alloc(array, GCHandleType.Pinned);
                        values[i].count = (uint)array.Length;
                        values[i].data = (void*)pins[i].AddrOfPinnedObject();
                        break;
                }
            }
            return true;
        }

        internal static void Unpack(int count, GCHandle* pins, void** blocks)
        {
            for (int i = 0; i < count; i++)
            {
                if (pins[i].IsAllocated) pins[i].Free();
                if (blocks[i] != null) NativeMemory.Free(blocks[i]);
            }
        }

        // The type a call asks for: the JAGE_JAVA_* type with the array flag; false for a T the surface does not carry.
        internal static bool ResultType<T>(out uint type)
        {
            if (typeof(T) == typeof(bool)) type = (uint)JavaType.Boolean;
            else if (typeof(T) == typeof(sbyte) || typeof(T) == typeof(byte)) type = (uint)JavaType.Byte;
            else if (typeof(T) == typeof(char)) type = (uint)JavaType.Char;
            else if (typeof(T) == typeof(short)) type = (uint)JavaType.Short;
            else if (typeof(T) == typeof(int)) type = (uint)JavaType.Int;
            else if (typeof(T) == typeof(long)) type = (uint)JavaType.Long;
            else if (typeof(T) == typeof(float)) type = (uint)JavaType.Float;
            else if (typeof(T) == typeof(double)) type = (uint)JavaType.Double;
            else if (typeof(T) == typeof(string)) type = (uint)JavaType.String;
            else if (typeof(T) == typeof(JavaObject) || typeof(T) == typeof(JavaClass)) type = (uint)JavaType.Object;
            else if (typeof(T) == typeof(bool[])) type = (uint)JavaType.Boolean | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(sbyte[]) || typeof(T) == typeof(byte[])) type = (uint)JavaType.Byte | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(char[])) type = (uint)JavaType.Char | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(short[])) type = (uint)JavaType.Short | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(int[])) type = (uint)JavaType.Int | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(long[])) type = (uint)JavaType.Long | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(float[])) type = (uint)JavaType.Float | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(double[])) type = (uint)JavaType.Double | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(string[])) type = (uint)JavaType.String | Abi.JAGE_JAVA_ARRAY;
            else if (typeof(T) == typeof(JavaObject[])) type = (uint)JavaType.Object | Abi.JAGE_JAVA_ARRAY;
            else { type = 0; return false; }
            return true;
        }

        private static T[] Elements<T>(in JageJavaValue v) where T : unmanaged => v.data == null ? Array.Empty<T>() : new ReadOnlySpan<T>(v.data, (int)v.count).ToArray();

        // A result into T; false when the value is not of T (the failure is set).
        internal static bool Take<T>(in JageJavaValue v, out T result)
        {
            result = default!;
            uint t = v.type & 0x0F;
            bool array = (v.type & Abi.JAGE_JAVA_ARRAY) != 0;
            bool isNull = (v.type & Abi.JAGE_JAVA_NULL) != 0;
            ulong bits = v.bits;
            ResultType<T>(out uint want);
            uint wantType = want & 0x0F;
            bool wantArray = (want & Abi.JAGE_JAVA_ARRAY) != 0;
            if (t != wantType || array != wantArray) return Mismatch(v);
            if (typeof(T) == typeof(bool)) { bool b = bits != 0; result = Unsafe.As<bool, T>(ref b); return true; }
            if (typeof(T) == typeof(sbyte)) { sbyte b = (sbyte)bits; result = Unsafe.As<sbyte, T>(ref b); return true; }
            if (typeof(T) == typeof(byte)) { byte b = (byte)bits; result = Unsafe.As<byte, T>(ref b); return true; }
            if (typeof(T) == typeof(char)) { char c = (char)bits; result = Unsafe.As<char, T>(ref c); return true; }
            if (typeof(T) == typeof(short)) { short s = (short)bits; result = Unsafe.As<short, T>(ref s); return true; }
            if (typeof(T) == typeof(int)) { int i = (int)bits; result = Unsafe.As<int, T>(ref i); return true; }
            if (typeof(T) == typeof(long)) { long l = (long)bits; result = Unsafe.As<long, T>(ref l); return true; }
            if (typeof(T) == typeof(float)) { float f = BitConverter.UInt32BitsToSingle((uint)bits); result = Unsafe.As<float, T>(ref f); return true; }
            if (typeof(T) == typeof(double)) { double d = BitConverter.UInt64BitsToDouble(bits); result = Unsafe.As<double, T>(ref d); return true; }
            if (typeof(T) == typeof(string))
            {
                if (t != (uint)JavaType.String || array) return Mismatch(v);
                result = (T)(object?)(isNull || v.data == null ? null : new string((char*)v.data, 0, (int)v.count))!;
                return true;
            }
            if (typeof(T) == typeof(JavaObject) || typeof(T) == typeof(JavaClass))
            {
                if (t != (uint)JavaType.Object || array) return Mismatch(v);
                if (isNull || bits == 0) return true;
                result = typeof(T) == typeof(JavaObject) ? (T)(object)new JavaObject(bits) : (T)(object)new JavaClass(bits, true);  // a Class object is a class handle in the engine
                return true;
            }
            if (!array) return Mismatch(v);
            if (isNull) return true;
            if (typeof(T) == typeof(bool[]))
            {
                var bytes = new ReadOnlySpan<byte>(v.data, (int)v.count);
                var a = new bool[bytes.Length];
                for (int i = 0; i < a.Length; i++) a[i] = bytes[i] != 0;
                result = (T)(object)a;
                return true;
            }
            if (typeof(T) == typeof(sbyte[])) { result = (T)(object)Elements<sbyte>(v); return true; }
            if (typeof(T) == typeof(byte[])) { result = (T)(object)Elements<byte>(v); return true; }
            if (typeof(T) == typeof(char[])) { result = (T)(object)Elements<char>(v); return true; }
            if (typeof(T) == typeof(short[])) { result = (T)(object)Elements<short>(v); return true; }
            if (typeof(T) == typeof(int[])) { result = (T)(object)Elements<int>(v); return true; }
            if (typeof(T) == typeof(long[])) { result = (T)(object)Elements<long>(v); return true; }
            if (typeof(T) == typeof(float[])) { result = (T)(object)Elements<float>(v); return true; }
            if (typeof(T) == typeof(double[])) { result = (T)(object)Elements<double>(v); return true; }
            if (typeof(T) == typeof(string[]))
            {
                var items = (JageJavaValue*)v.data;
                var a = new string?[v.count];
                for (int i = 0; i < a.Length; i++)
                    a[i] = (items[i].type & Abi.JAGE_JAVA_NULL) != 0 || items[i].data == null ? null : new string((char*)items[i].data, 0, (int)items[i].count);
                result = (T)(object)a;
                return true;
            }
            if (typeof(T) == typeof(JavaObject[]))
            {
                var handles = (ulong*)v.data;
                var a = new JavaObject?[v.count];
                for (int i = 0; i < a.Length; i++) a[i] = handles[i] == 0 ? null : new JavaObject(handles[i]);
                result = (T)(object)a;
                return true;
            }
            return Mismatch(v);
        }

        // Releases what the result holds (an object, an object array's elements) and answers BadArgument.
        private static bool Mismatch(in JageJavaValue v)
        {
            bool isObject = (v.type & 0x0F) == (uint)JavaType.Object && (v.type & Abi.JAGE_JAVA_NULL) == 0 && Engine.Attached;
            if (isObject && (v.type & Abi.JAGE_JAVA_ARRAY) == 0 && v.bits != 0) Engine.Api->java_release(v.bits);
            if (isObject && (v.type & Abi.JAGE_JAVA_ARRAY) != 0 && v.data != null)
                for (uint i = 0; i < v.count; i++) Engine.Api->java_release(((ulong*)v.data)[i]);
            return Java.Fail(JavaStatus.BadArgument, "the result is no " + ((JavaType)(v.type & 0x0F)) + ((v.type & Abi.JAGE_JAVA_ARRAY) != 0 ? "[]" : ""));
        }

        internal static bool Named<T>(JavaObject owner, uint kind, string name, ReadOnlySpan<JavaArg> args, bool wantResult, out T result)
        {
            result = default!;
            uint type = 0;
            if (wantResult && !ResultType<T>(out type)) return Java.Fail(JavaStatus.BadArgument, typeof(T).Name + " is no Java type of the surface");
            if (args.Length > MaxArguments) return Java.Fail(JavaStatus.BadArgument, "more than 16 arguments");
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            JageJavaValue* values = stackalloc JageJavaValue[args.Length + 1];
            GCHandle* pins = stackalloc GCHandle[args.Length + 1];
            void** blocks = stackalloc void*[args.Length + 1];
            JageJavaValue r = default;
            int status;
            Pack(args, values, pins, blocks);
            try
            {
                fixed (char* n = name)
                    status = Engine.Api->java_call_named(owner.RawHandle, kind, (ushort*)n, (uint)name.Length, values, (uint)args.Length, type, wantResult ? &r : null);
            }
            finally
            {
                Unpack(args.Length, pins, blocks);
                KeepAlive(owner, args);
            }
            if (!Java.Check(status)) return false;
            return !wantResult || Take(r, out result);
        }

        internal static bool Member<T>(ulong member, JavaObject? target, ReadOnlySpan<JavaArg> args, bool wantResult, out T result)
        {
            result = default!;
            if (wantResult && !ResultType<T>(out _)) return Java.Fail(JavaStatus.BadArgument, typeof(T).Name + " is no Java type of the surface");
            if (args.Length > MaxArguments) return Java.Fail(JavaStatus.BadArgument, "more than 16 arguments");
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            JageJavaValue* values = stackalloc JageJavaValue[args.Length + 1];
            GCHandle* pins = stackalloc GCHandle[args.Length + 1];
            void** blocks = stackalloc void*[args.Length + 1];
            JageJavaValue r = default;
            int status;
            Pack(args, values, pins, blocks);
            try
            {
                status = Engine.Api->java_call(member, target?.RawHandle ?? 0, values, (uint)args.Length, wantResult ? &r : null);
            }
            finally
            {
                Unpack(args.Length, pins, blocks);
                KeepAlive(target, args);
            }
            if (!Java.Check(status)) return false;
            return !wantResult || Take(r, out result);
        }

        internal static bool Field<T>(ulong member, JavaObject? owner, bool write, T value, out T result)
        {
            ulong target = owner?.RawHandle ?? 0;
            try
            {
                return FieldCall(member, target, write, value, out result);
            }
            finally
            {
                GC.KeepAlive(owner);
            }
        }

        private static bool FieldCall<T>(ulong member, ulong target, bool write, T value, out T result)
        {
            result = default!;
            if (!ResultType<T>(out _)) return Java.Fail(JavaStatus.BadArgument, typeof(T).Name + " is no Java type of the surface");
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            JageJavaValue r = default;
            if (!write)
                return Java.Check(Engine.Api->java_field(member, target, null, &r)) && Take(r, out result);
            JavaArg a = Arg(value);
            JageJavaValue v;
            GCHandle pin;
            void* block;
            Pack(new ReadOnlySpan<JavaArg>(in a), &v, &pin, &block);
            try
            {
                return Java.Check(Engine.Api->java_field(member, target, &v, null));
            }
            finally
            {
                Unpack(1, &pin, &block);
            }
        }

        internal static bool NamedSet<T>(JavaObject owner, uint kind, string field, T value)
        {
            JavaArg a = Arg(value);
            return Named<int>(owner, kind, field, new ReadOnlySpan<JavaArg>(in a), false, out _);
        }

        // The objects of a call stay reachable until it returned, so no finalizer releases a handle in use.
        private static void KeepAlive(JavaObject? owner, ReadOnlySpan<JavaArg> args)
        {
            GC.KeepAlive(owner);
            foreach (ref readonly JavaArg a in args) GC.KeepAlive(a.Ref);
        }

        // A value of a supported T as an argument.
        internal static JavaArg Arg<T>(T value)
        {
            if (typeof(T) == typeof(bool)) return Unsafe.As<T, bool>(ref value);
            if (typeof(T) == typeof(sbyte)) return Unsafe.As<T, sbyte>(ref value);
            if (typeof(T) == typeof(byte)) return Unsafe.As<T, byte>(ref value);
            if (typeof(T) == typeof(char)) return Unsafe.As<T, char>(ref value);
            if (typeof(T) == typeof(short)) return Unsafe.As<T, short>(ref value);
            if (typeof(T) == typeof(int)) return Unsafe.As<T, int>(ref value);
            if (typeof(T) == typeof(long)) return Unsafe.As<T, long>(ref value);
            if (typeof(T) == typeof(float)) return Unsafe.As<T, float>(ref value);
            if (typeof(T) == typeof(double)) return Unsafe.As<T, double>(ref value);
            return value switch
            {
                null => JavaArg.Null(ResultType<T>(out uint t) ? (JavaType)(t & 0x0F) : JavaType.Object, ResultType<T>(out uint u) && (u & Abi.JAGE_JAVA_ARRAY) != 0),
                string s => s,
                JavaObject o => o,
                bool[] a => a,
                sbyte[] a => a,
                byte[] a => a,
                char[] a => a,
                short[] a => a,
                int[] a => a,
                long[] a => a,
                float[] a => a,
                double[] a => a,
                string?[] a => a,
                JavaObject?[] a => a,
                _ => JavaArg.Null(JavaType.Object),
            };
        }

        internal static T OrThrow<T>(bool ok, T value) => ok ? value : throw Java.Error();
    }

    /// <summary>A Java object this code holds: a global reference released by Dispose (a forgotten one by the finalizer, counted in Java.Stats).</summary>
    public class JavaObject : IDisposable
    {
        private ulong _handle;
        private int _disposed;

        internal JavaObject(ulong handle) => _handle = handle;

        /// <summary>Constructs an object of the class with these arguments; JavaException on failure.</summary>
        public JavaObject(string className, params ReadOnlySpan<JavaArg> args)
        {
            using var cls = new JavaClass(className);
            if (!JavaNative.Named(cls, Abi.JAGE_JAVA_CONSTRUCTOR, "", args, true, out JavaObject? made) || made == null) throw Java.Error();
            _handle = made.Detach();
        }

        internal ulong RawHandle => _handle;
        public bool IsDisposed => Volatile.Read(ref _disposed) != 0;

        // The handle moves to the caller; this object holds nothing afterwards.
        internal ulong Detach()
        {
            ulong h = _handle;
            _handle = 0;
            Volatile.Write(ref _disposed, 1);
            GC.SuppressFinalize(this);
            return h;
        }

        public T Call<T>(string method, params ReadOnlySpan<JavaArg> args) => JavaNative.OrThrow(TryCall(method, out T result, args), result);
        public void Call(string method, params ReadOnlySpan<JavaArg> args)
        {
            if (!TryCall(method, args)) throw Java.Error();
        }
        public bool TryCall<T>(string method, out T result, params ReadOnlySpan<JavaArg> args) => JavaNative.Named(this, Abi.JAGE_JAVA_METHOD, method, args, true, out result);
        public bool TryCall(string method, params ReadOnlySpan<JavaArg> args) => JavaNative.Named<int>(this, Abi.JAGE_JAVA_METHOD, method, args, false, out _);

        public T Get<T>(string field) => JavaNative.OrThrow(TryGet(field, out T value), value);
        public void Set<T>(string field, T value)
        {
            if (!TrySet(field, value)) throw Java.Error();
        }
        public bool TryGet<T>(string field, out T value) => JavaNative.Named(this, Abi.JAGE_JAVA_FIELD, field, ReadOnlySpan<JavaArg>.Empty, true, out value);
        public bool TrySet<T>(string field, T value) => JavaNative.NamedSet(this, Abi.JAGE_JAVA_FIELD, field, value);

        /// <summary>A new handle of the object's runtime class: dispose it.</summary>
        public unsafe JavaClass Class
        {
            get
            {
                ulong h = 0;
                if (!Engine.Attached) throw new JavaException(new JavaError(JavaStatus.NotAvailable, "the engine is not attached", null));
                bool ok = Java.Check(Engine.Api->java_class_of(_handle, &h));
                GC.KeepAlive(this);
                if (!ok) throw Java.Error();
                return new JavaClass(h, true);
            }
        }

        public void Dispose()
        {
            if (Interlocked.Exchange(ref _disposed, 1) != 0) return;
            Release();
            GC.SuppressFinalize(this);
        }

        private unsafe void Release()
        {
            if (_handle != 0 && Engine.Attached) Engine.Api->java_release(_handle);
        }

        ~JavaObject()
        {
            if (Interlocked.Exchange(ref _disposed, 1) != 0 || _handle == 0) return;
            Release();
            Interlocked.Increment(ref Java.s_finalized);
        }
    }

    public sealed class JavaClass : JavaObject
    {
        internal JavaClass(ulong handle, bool _) : base(handle) { }

        /// <summary>The class through the app's class loader (a.b.C, a/b/C, a.b.C$Inner); JavaException when not found.</summary>
        public JavaClass(string className) : base(Find(className)) { }

        private static unsafe ulong Find(string className)
        {
            ulong h = 0;
            if (!Engine.Attached) throw new JavaException(new JavaError(JavaStatus.NotAvailable, "the engine is not attached", null));
            fixed (char* n = className)
                if (!Java.Check(Engine.Api->java_class((ushort*)n, (uint)className.Length, &h))) throw Java.Error();
            return h;
        }

        public static unsafe bool TryFind(string className, [NotNullWhen(true)] out JavaClass? cls)
        {
            cls = null;
            ulong h = 0;
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            fixed (char* n = className)
                if (!Java.Check(Engine.Api->java_class((ushort*)n, (uint)className.Length, &h))) return false;
            cls = new JavaClass(h, true);
            return true;
        }

        public T CallStatic<T>(string method, params ReadOnlySpan<JavaArg> args) => JavaNative.OrThrow(TryCallStatic(method, out T result, args), result);
        public void CallStatic(string method, params ReadOnlySpan<JavaArg> args)
        {
            if (!TryCallStatic(method, args)) throw Java.Error();
        }
        public bool TryCallStatic<T>(string method, out T result, params ReadOnlySpan<JavaArg> args) =>
            JavaNative.Named(this, Abi.JAGE_JAVA_STATIC_METHOD, method, args, true, out result);
        public bool TryCallStatic(string method, params ReadOnlySpan<JavaArg> args) => JavaNative.Named<int>(this, Abi.JAGE_JAVA_STATIC_METHOD, method, args, false, out _);

        public T GetStatic<T>(string field) => JavaNative.OrThrow(TryGetStatic(field, out T value), value);
        public void SetStatic<T>(string field, T value)
        {
            if (!TrySetStatic(field, value)) throw Java.Error();
        }
        public bool TryGetStatic<T>(string field, out T value) => JavaNative.Named(this, Abi.JAGE_JAVA_STATIC_FIELD, field, ReadOnlySpan<JavaArg>.Empty, true, out value);
        public bool TrySetStatic<T>(string field, T value) => JavaNative.NamedSet(this, Abi.JAGE_JAVA_STATIC_FIELD, field, value);

        public JavaObject New(params ReadOnlySpan<JavaArg> args) => TryNew(out var created, args) ? created : throw Java.Error();
        public bool TryNew([NotNullWhen(true)] out JavaObject? created, params ReadOnlySpan<JavaArg> args)
        {
            if (JavaNative.Named(this, Abi.JAGE_JAVA_CONSTRUCTOR, "", args, true, out created) && created != null) return true;
            created = null;
            return false;
        }

        /// <summary>Resolved once by JNI descriptor: the form for calls made every frame.</summary>
        public JavaMethod Method(string name, string descriptor) => TryMethod(name, descriptor, out var m) ? m : throw Java.Error();
        public JavaMethod StaticMethod(string name, string descriptor) => TryStaticMethod(name, descriptor, out var m) ? m : throw Java.Error();
        public JavaMethod Constructor(string descriptor) => TryConstructor(descriptor, out var m) ? m : throw Java.Error();
        public JavaField Field(string name, string descriptor) => TryField(name, descriptor, out var f) ? f : throw Java.Error();
        public JavaField StaticField(string name, string descriptor) => TryStaticField(name, descriptor, out var f) ? f : throw Java.Error();

        public bool TryMethod(string name, string descriptor, out JavaMethod method) => TryMember(Abi.JAGE_JAVA_METHOD, name, descriptor, out method);
        public bool TryStaticMethod(string name, string descriptor, out JavaMethod method) => TryMember(Abi.JAGE_JAVA_STATIC_METHOD, name, descriptor, out method);
        public bool TryConstructor(string descriptor, out JavaMethod method) => TryMember(Abi.JAGE_JAVA_CONSTRUCTOR, "", descriptor, out method);
        public bool TryField(string name, string descriptor, out JavaField field)
        {
            bool ok = TryMember(Abi.JAGE_JAVA_FIELD, name, descriptor, out JavaMethod m);
            field = new JavaField(m.Id);
            return ok;
        }
        public bool TryStaticField(string name, string descriptor, out JavaField field)
        {
            bool ok = TryMember(Abi.JAGE_JAVA_STATIC_FIELD, name, descriptor, out JavaMethod m);
            field = new JavaField(m.Id);
            return ok;
        }

        private unsafe bool TryMember(uint kind, string name, string descriptor, out JavaMethod method)
        {
            method = default;
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            ulong id = 0;
            int ascii = descriptor.Length;
            byte* d = stackalloc byte[ascii + 1];
            for (int i = 0; i < ascii; i++)
            {
                if (descriptor[i] > 0x7E) return Java.Fail(JavaStatus.BadArgument, "a JNI descriptor is ASCII");
                d[i] = (byte)descriptor[i];
            }
            bool ok;
            fixed (char* n = name)
                ok = Java.Check(Engine.Api->java_member(RawHandle, kind, (ushort*)n, (uint)name.Length, d, (uint)ascii, &id));
            GC.KeepAlive(this);
            if (!ok) return false;
            method = new JavaMethod(id);
            return true;
        }
    }

    /// <summary>A method or constructor resolved by descriptor; valid until the process ends.</summary>
    public readonly struct JavaMethod
    {
        internal readonly ulong Id;
        internal JavaMethod(ulong id) => Id = id;

        public T Call<T>(JavaObject? target, params ReadOnlySpan<JavaArg> args) => JavaNative.OrThrow(TryCall(target, out T result, args), result);
        public void Call(JavaObject? target, params ReadOnlySpan<JavaArg> args)
        {
            if (!JavaNative.Member<int>(Id, target, args, false, out _)) throw Java.Error();
        }
        public bool TryCall<T>(JavaObject? target, out T result, params ReadOnlySpan<JavaArg> args) => JavaNative.Member(Id, target, args, true, out result);
        public bool TryCall(JavaObject? target, params ReadOnlySpan<JavaArg> args) => JavaNative.Member<int>(Id, target, args, false, out _);
    }

    /// <summary>A field resolved by descriptor; target null for a static field.</summary>
    public readonly struct JavaField
    {
        internal readonly ulong Id;
        internal JavaField(ulong id) => Id = id;

        public T Get<T>(JavaObject? target) => JavaNative.OrThrow(TryGet(target, out T value), value);
        public void Set<T>(JavaObject? target, T value)
        {
            if (!TrySet(target, value)) throw Java.Error();
        }
        public bool TryGet<T>(JavaObject? target, out T value) => JavaNative.Field(Id, target, false, default(T)!, out value);
        public bool TrySet<T>(JavaObject? target, T value) => JavaNative.Field(Id, target, true, value, out _);
    }

    /// <summary>How a Java call reaches a JavaCallback's handler (manual 04, "Java callbacks"): Frame records it on Java's thread and runs the handler on the main thread in the next frame's poll; Immediate runs the handler on Java's thread before the Java call returns.</summary>
    public enum JavaDelivery { Frame, Immediate }

    public delegate void JavaHandler(JavaInvocation call);

    /// <summary>One call of a Java method that reached a handler; valid only while the handler runs.</summary>
    public readonly unsafe ref struct JavaInvocation
    {
        private readonly char* _method;
        private readonly int _methodLength;
        private readonly JageJavaValue* _args;
        private readonly int _count;
        private readonly ref JavaArg _answer;

        internal JavaInvocation(ushort* method, uint methodLength, JageJavaValue* args, uint count, ref JavaArg answer)
        {
            _method = (char*)method;
            _methodLength = (int)methodLength;
            _args = args;
            _count = (int)count;
            _answer = ref answer;
        }

        /// <summary>The Java method's name; MethodName compares without a string.</summary>
        public string Method => new(_method, 0, _methodLength);
        public ReadOnlySpan<char> MethodName => new(_method, _methodLength);
        public int Count => _count;

        /// <summary>Argument index as T (the types of JavaArg); a JavaObject argument is a new handle the handler owns. JavaException on a mismatch.</summary>
        public T Get<T>(int index) => TryGet(index, out T value) ? value : throw Java.Error();

        public bool TryGet<T>(int index, out T value)
        {
            value = default!;
            if ((uint)index >= (uint)_count) return Java.Fail(JavaStatus.BadArgument, "the call has " + _count + " arguments, no argument " + index);
            if (!JavaNative.ResultType<T>(out uint want)) return Java.Fail(JavaStatus.BadArgument, typeof(T).Name + " is no Java type of the surface");
            JageJavaValue v = _args[index];
            uint type = v.type & 0x0F;
            bool array = (v.type & Abi.JAGE_JAVA_ARRAY) != 0;
            if ((v.type & Abi.JAGE_JAVA_NULL) != 0 || (type == (uint)JavaType.Object && !array && v.bits == 0))
                return !typeof(T).IsValueType || Java.Fail(JavaStatus.BadArgument, "argument " + index + " is null");
            if (type != (want & 0x0F) || array != ((want & Abi.JAGE_JAVA_ARRAY) != 0))
                return Java.Fail(JavaStatus.BadArgument, "argument " + index + " is a " + (JavaType)type + (array ? "[]" : "") + ", no " + typeof(T).Name);
            if (type == (uint)JavaType.Object && array)
            {
                var handles = (ulong*)v.data;
                var objects = new JavaObject?[v.count];
                for (int k = 0; k < objects.Length; k++)
                {
                    ulong h = 0;
                    if (handles[k] != 0 && Java.Check(Engine.Api->java_retain(handles[k], &h))) objects[k] = new JavaObject(h);
                }
                value = (T)(object)objects;
                return true;
            }
            if (type == (uint)JavaType.Object)
            {
                ulong h = 0;
                if (!Java.Check(Engine.Api->java_retain(v.bits, &h))) return false;
                v.bits = h;
            }
            return JavaNative.Take(v, out value);
        }

        /// <summary>The answer of an Immediate handler, as the Java method's return type takes it (a number widens or narrows); Frame ignores it.</summary>
        public void Return<T>(T value)
        {
            if (!JavaNative.ResultType<T>(out _)) throw new ArgumentException(typeof(T).Name + " is no Java type of the surface", nameof(value));
            _answer = JavaNative.Arg(value);
        }
    }

    /// <summary>A handler Java calls (manual 04, "Java callbacks"): Implement makes a Java object of interfaces whose every method call reaches it, a shell class's listener reaches it through JageCallback.send with Id. It lives until Dispose; JavaException off Android.</summary>
    public sealed unsafe class JavaCallback : IDisposable
    {
        private readonly JavaHandler _handler;
        private GCHandle _self;
        private ulong _id;

        [ThreadStatic] private static byte[]? t_answer;
        [ThreadStatic] private static ulong[]? t_pending;
        [ThreadStatic] private static int t_pendingCount;

        public JavaCallback([CalledPerEvent] JavaHandler handler, JavaDelivery delivery = JavaDelivery.Frame)
        {
            _handler = handler ?? throw new ArgumentNullException(nameof(handler));
            Delivery = delivery;
            if (!Engine.Attached) throw new JavaException(new JavaError(JavaStatus.NotAvailable, "the engine is not attached", null));
            _self = GCHandle.Alloc(this);
            ulong id = 0;
            if (!Java.Check(Engine.Api->java_callback(&Invoke, (void*)GCHandle.ToIntPtr(_self), (uint)delivery, &id)))
            {
                _self.Free();
                throw Java.Error();
            }
            _id = id;
        }

        public JavaDelivery Delivery { get; }
        /// <summary>The id JageCallback.send takes; 0 after Dispose.</summary>
        public ulong Id => Volatile.Read(ref _id);

        public JavaObject Implement(params ReadOnlySpan<string> interfaces) => TryImplement(out JavaObject? made, interfaces) ? made : throw Java.Error();

        public bool TryImplement([NotNullWhen(true)] out JavaObject? implemented, params ReadOnlySpan<string> interfaces)
        {
            implemented = null;
            if (interfaces.Length == 0 || interfaces.Length > JavaNative.MaxArguments) return Java.Fail(JavaStatus.BadArgument, "implement takes 1 to 16 interfaces");
            if (!Engine.Attached) return Java.Fail(JavaStatus.NotAvailable, "the engine is not attached");
            ulong id = Id;
            if (id == 0) return Java.Fail(JavaStatus.Released, "the callback is disposed");
            JageJavaValue* values = stackalloc JageJavaValue[interfaces.Length];
            GCHandle* pins = stackalloc GCHandle[interfaces.Length];
            for (int i = 0; i < interfaces.Length; i++) pins[i] = default;
            ulong h = 0;
            int status;
            try
            {
                for (int i = 0; i < interfaces.Length; i++)
                {
                    string name = interfaces[i] ?? throw new ArgumentNullException(nameof(interfaces));
                    pins[i] = GCHandle.Alloc(name, GCHandleType.Pinned);
                    values[i] = new JageJavaValue { type = (uint)JavaType.String | Abi.JAGE_JAVA_UTF16, count = (uint)name.Length, data = (void*)pins[i].AddrOfPinnedObject() };
                }
                status = Engine.Api->java_implement(id, values, (uint)interfaces.Length, &h);
            }
            finally
            {
                for (int i = 0; i < interfaces.Length; i++)
                    if (pins[i].IsAllocated) pins[i].Free();
            }
            if (!Java.Check(status)) return false;
            implemented = new JavaObject(h);
            return true;
        }

        /// <summary>No call of the handler starts afterwards; waits for a running one unless called from inside it.</summary>
        public void Dispose()
        {
            ulong id = Interlocked.Exchange(ref _id, 0);
            if (id == 0) return;
            if (Engine.Attached) Engine.Api->java_callback_drop(id);
            _self.Free();
        }

        [UnmanagedCallersOnly]
        private static void Invoke(ulong callback, ushort* method, uint length, JageJavaValue* args, uint count, JageJavaValue* result, void* user)
        {
            try
            {
                var self = (JavaCallback)GCHandle.FromIntPtr((IntPtr)user).Target!;
                JavaArg answer = default;
                self._handler(new JavaInvocation(method, length, args, count, ref answer));
                if (self.Delivery == JavaDelivery.Immediate && result != null) Answer(answer, result);
            }
            catch (Exception e)
            {
                if (result != null) *result = default;
                Fault.Report("managed", "a Java callback threw", e);
            }
        }

        // The answer in memory that outlives this call: the engine reads it right after the handler returned, before this thread's next answer.
        private static void Answer(in JavaArg a, JageJavaValue* result)
        {
            for (int i = 0; i < t_pendingCount; i++) Engine.Api->java_release(t_pending![i]);
            t_pendingCount = 0;
            *result = new JageJavaValue { type = a.Type, count = 0, bits = a.Bits, data = null };
            if ((a.Type & Abi.JAGE_JAVA_NULL) != 0 || a.Ref == null) return;
            switch (a.Ref)
            {
                case JavaObject o:
                    result->bits = Retained(o);
                    if (result->bits == 0) result->type |= Abi.JAGE_JAVA_NULL;
                    break;
                case string s:
                {
                    char* text = (char*)Scratch((nuint)s.Length * 2);
                    s.AsSpan().CopyTo(new Span<char>(text, s.Length));
                    result->type |= Abi.JAGE_JAVA_UTF16;
                    result->count = (uint)s.Length;
                    result->data = text;
                    break;
                }
                case string?[] list:
                {
                    nuint chars = 0;
                    foreach (string? s in list) chars += (nuint)(s?.Length ?? 0);
                    byte* block = Scratch((nuint)list.Length * (nuint)sizeof(JageJavaValue) + chars * 2);
                    var items = (JageJavaValue*)block;
                    char* text = (char*)(block + list.Length * sizeof(JageJavaValue));
                    for (int k = 0; k < list.Length; k++)
                    {
                        string? s = list[k];
                        if (s == null) { items[k] = new JageJavaValue { type = Abi.JAGE_JAVA_STRING | Abi.JAGE_JAVA_NULL }; continue; }
                        s.AsSpan().CopyTo(new Span<char>(text, s.Length));
                        items[k] = new JageJavaValue { type = Abi.JAGE_JAVA_STRING | Abi.JAGE_JAVA_UTF16, count = (uint)s.Length, data = text };
                        text += s.Length;
                    }
                    result->count = (uint)list.Length;
                    result->data = items;
                    break;
                }
                case JavaObject?[] objects:
                {
                    var handles = (ulong*)Scratch((nuint)objects.Length * 8);
                    for (int k = 0; k < objects.Length; k++) handles[k] = objects[k] == null ? 0 : Retained(objects[k]!);
                    result->count = (uint)objects.Length;
                    result->data = handles;
                    break;
                }
                case Array array:
                {
                    nuint bytes = (nuint)Buffer.ByteLength(array);
                    byte* data = Scratch(bytes);
                    var pin = GCHandle.Alloc(array, GCHandleType.Pinned);
                    Buffer.MemoryCopy((void*)pin.AddrOfPinnedObject(), data, bytes, bytes);
                    pin.Free();
                    result->count = (uint)array.Length;
                    result->data = data;
                    break;
                }
            }
        }

        // A second handle of the object, released at this thread's next answer.
        private static ulong Retained(JavaObject o)
        {
            ulong h = 0;
            if (Engine.Api->java_retain(o.RawHandle, &h) != 0) h = 0;
            GC.KeepAlive(o);
            if (h == 0) return 0;
            t_pending ??= new ulong[4];
            if (t_pendingCount == t_pending.Length) Array.Resize(ref t_pending, t_pending.Length * 2);
            t_pending[t_pendingCount++] = h;
            return h;
        }

        private static byte* Scratch(nuint bytes)
        {
            if (t_answer == null || (nuint)t_answer.Length < bytes) t_answer = GC.AllocateArray<byte>((int)Math.Max(bytes, (nuint)256), pinned: true);
            return (byte*)Unsafe.AsPointer(ref MemoryMarshal.GetArrayDataReference(t_answer));
        }
    }
}
