// source: own, manual 22 "Collections"
using System;
using System.Collections.Generic;
using System.Numerics;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

namespace Jage.Collections
{
    /// <summary>Engine memory outside every managed heap; Temp lives until the frame ends (TempArena), Persistent until Dispose.</summary>
    public enum Allocator { Temp, Persistent }

    // Shared TTAS atomic spinlock: Monitor.Enter allocates a managed Thread on a fresh NativeAOT worker.
    internal static class SpinLockOps
    {
        internal static void Enter(ref int state)
        {
            if (Interlocked.Exchange(ref state, 1) == 0) return;
            EnterContended(ref state);
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void EnterContended(ref int state)
        {
            // no Thread.Yield before milliseconds have passed: on macOS it puts the thread behind every other one for up to 10 ms
            const int YieldAfter = 4096;
            int spins = 0;
            while (true)
            {
                while (Volatile.Read(ref state) != 0)
                {
                    if (spins < YieldAfter) Thread.SpinWait(1 << Math.Min(++spins, 6));
                    else Thread.Yield();
                }
                if (Interlocked.Exchange(ref state, 1) == 0) return;
            }
        }

        internal static void Exit(ref int state) => Volatile.Write(ref state, 0);
    }

    public static unsafe class TempArena
    {
        private const long BlockBytes = 1 << 20;
        private const int KeptResets = 30;       // a block no frame needed for that many resets goes back
        private const int FreedPerReset = 256;   // at most, so a burst's thousands of blocks hold no frame
        private static int _lock;
        private static nint[] _blocks = new nint[8];
        private static long[] _sizes = new long[8];
        private static long[] _needed = new long[8];  // per block the last reset whose frame needed it
        private static long _resets;
        private static int _count, _current;
        private static long _offset;
        private static long* _generation;

        static TempArena() => ArraySafety.EnsureInitialized();

        // Padded per-worker job arena indexed by jobs_current_worker so fresh workers never allocate managed TLS.
        private const int MaxTrackedWorkers = 1024;
        private const int CacheLineRefs = 8;
        private static readonly JobArena?[] WorkerJobs = new JobArena?[MaxTrackedWorkers * CacheLineRefs];

        // Non-job thread fallback in its own type with NoInlining accessors so job workers never touch TLS.
        private static class UntrackedJob
        {
            [ThreadStatic] private static JobArena? _job;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static JobArena? Get() => _job;
            [MethodImpl(MethodImplOptions.NoInlining)] internal static void Set(JobArena? job) => _job = job;
        }

        private static int _frameThread;  // the thread whose frame ends reset the arena, 0 before the first

        private static uint CurrentWorker() => Engine.Api != null ? Engine.Api->jobs_current_worker() : uint.MaxValue;

        public static void* Alloc(long bytes, int align) => Alloc(bytes, align, out _, out _);

        // the allocation and the safety version it stays valid under, read atomically with it
        internal static void* Alloc(long bytes, int align, out long* slot, out long version)
        {
            uint worker = CurrentWorker();
            JobArena? job = worker < MaxTrackedWorkers ? WorkerJobs[(int)worker * CacheLineRefs] : UntrackedJob.Get();
            if (job != null)
            {
                slot = job.Slot;
                version = job.Version;
                return bytes == 0 ? null : job.Alloc(bytes, align);
            }
            if (worker == uint.MaxValue)
            {
                int frame = Volatile.Read(ref _frameThread);
                if (frame != 0 && Environment.CurrentManagedThreadId != frame)
                    throw new InvalidOperationException("Allocator.Temp on a thread outside the frame and outside a job (Task.Run, an own thread, a continuation after an await of a Task): schedule a job, await wait.Background(), or use Allocator.Persistent");
            }
            SpinLockOps.Enter(ref _lock);
            try
            {
                if (_generation == null) _generation = ArraySafety.New();
                slot = _generation;
                version = Volatile.Read(ref *_generation);
                if (bytes == 0) return null;
                while (true)
                {
                    if (_current < _count)
                    {
                        long at = (_offset + align - 1) & ~(long)(align - 1);
                        if (at + bytes <= _sizes[_current])
                        {
                            _offset = at + bytes;
                            return (byte*)_blocks[_current] + at;
                        }
                        NoteNeeded();
                        ++_current;
                        _offset = 0;
                        continue;
                    }
                    if (_count == _blocks.Length)
                    {
                        Array.Resize(ref _blocks, _count * 2);
                        Array.Resize(ref _sizes, _count * 2);
                        Array.Resize(ref _needed, _count * 2);
                    }
                    long size = Math.Max(BlockBytes, bytes + align);
                    _blocks[_count] = (nint)EngineMemory.Alloc(size, 16);
                    _needed[_count] = _resets;
                    _sizes[_count++] = size;
                }
            }
            finally { SpinLockOps.Exit(ref _lock); }
        }

        // Temp allocations on this thread come from a private arena until the scope ends (a job that outlives the frame).
        internal static JobScope BeginJob()
        {
            uint worker = CurrentWorker();
            JobArena? outer = worker < MaxTrackedWorkers ? WorkerJobs[(int)worker * CacheLineRefs] : UntrackedJob.Get();
            var scope = new JobScope(new JobArena(), outer, worker, true);
            if (worker < MaxTrackedWorkers) WorkerJobs[(int)worker * CacheLineRefs] = scope.Arena;
            else UntrackedJob.Set(scope.Arena);
            return scope;
        }

        // the arena of the job this thread runs, null on a frame's thread
        internal static JobArena? CurrentJob
        {
            get
            {
                uint worker = CurrentWorker();
                return worker < MaxTrackedWorkers ? WorkerJobs[(int)worker * CacheLineRefs] : UntrackedJob.Get();
            }
        }

        // a pool worker running a batch of that job allocates from its arena until the scope ends
        internal static JobScope Enter(JobArena arena)
        {
            uint worker = CurrentWorker();
            JobArena? outer = worker < MaxTrackedWorkers ? WorkerJobs[(int)worker * CacheLineRefs] : UntrackedJob.Get();
            var scope = new JobScope(arena, outer, worker, false);
            if (worker < MaxTrackedWorkers) WorkerJobs[(int)worker * CacheLineRefs] = arena;
            else UntrackedJob.Set(arena);
            return scope;
        }

        internal readonly struct JobScope : IDisposable
        {
            internal readonly JobArena Arena;
            private readonly JobArena? _outer;
            private readonly uint _worker;
            private readonly bool _owns;
            internal JobScope(JobArena arena, JobArena? outer, uint worker, bool owns) { Arena = arena; _outer = outer; _worker = worker; _owns = owns; }
            public void Dispose()
            {
                if (_worker < MaxTrackedWorkers) WorkerJobs[(int)_worker * CacheLineRefs] = _outer;
                else UntrackedJob.Set(_outer);
                if (_owns) Arena.Dispose();
            }
        }

        internal sealed class JobArena : IDisposable
        {
            private const long BlockBytes = 1 << 16;
            private int _lock;
            private readonly List<nint> _blocks = new(8);
            private byte* _cur;
            private long _off, _size;
            internal readonly long* Slot;
            internal readonly long Version;

            public JobArena()
            {
                Slot = ArraySafety.New();
                Version = Volatile.Read(ref *Slot);
            }

            public void* Alloc(long bytes, int align)
            {
                SpinLockOps.Enter(ref _lock);
                try
                {
                    long at = (_off + align - 1) & ~(long)(align - 1);
                    if (_cur == null || at + bytes > _size)
                    {
                        _size = Math.Max(BlockBytes, bytes + align);
                        _cur = (byte*)EngineMemory.Alloc(_size, 16);
                        _blocks.Add((nint)_cur);
                        at = 0;
                    }
                    _off = at + bytes;
                    return _cur + at;
                }
                finally { SpinLockOps.Exit(ref _lock); }
            }

            public void Dispose()
            {
                ArraySafety.End(Slot, Version);
                SpinLockOps.Enter(ref _lock);
                try
                {
                    foreach (var b in _blocks) EngineMemory.Free((void*)b);
                    _blocks.Clear();
                    _cur = null;
                }
                finally { SpinLockOps.Exit(ref _lock); }
            }
        }

        // the current block was needed: a usual one by any allocation, a larger one by half its size, else a smaller one serves
        private static void NoteNeeded()
        {
            if (_offset != 0 && (_sizes[_current] == BlockBytes || _offset * 2 >= _sizes[_current])) _needed[_current] = _resets;
        }

        // counted in resets, never in time, so that two runs of the same steps free at the same step
        private static void GiveBack()
        {
            int kept = 0, freed = 0;
            for (int i = 0; i < _count; ++i)
            {
                bool floor = kept == 0 && _sizes[i] == BlockBytes;
                if (!floor && freed < FreedPerReset && _resets - _needed[i] >= KeptResets)
                {
                    EngineMemory.Free((void*)_blocks[i]);
                    ++freed;
                    continue;
                }
                _blocks[kept] = _blocks[i];
                _sizes[kept] = _sizes[i];
                _needed[kept++] = _needed[i];
            }
            _count = kept;
        }

        internal static long HeldBytes
        {
            get
            {
                SpinLockOps.Enter(ref _lock);
                try
                {
                    long held = 0;
                    for (int i = 0; i < _count; ++i) held += _sizes[i];
                    return held;
                }
                finally { SpinLockOps.Exit(ref _lock); }
            }
        }

        // a test ended: every Temp allocation of the frame arena ends, and it keeps one block of the usual size
        internal static void EndTest()
        {
            SpinLockOps.Enter(ref _lock);
            try
            {
                if (_generation != null) Interlocked.Increment(ref *_generation);
                int keep = _count > 0 && _sizes[0] == BlockBytes ? 1 : 0;
                for (int i = keep; i < _count; ++i) EngineMemory.Free((void*)_blocks[i]);
                _count = keep;
                _current = 0;
                _offset = 0;
            }
            finally { SpinLockOps.Exit(ref _lock); }
        }

        // the last game left: every Temp allocation ends and the blocks go back to the engine; a later one takes a new block and slot
        internal static void ReleaseBlocks()
        {
            SpinLockOps.Enter(ref _lock);
            try
            {
                if (_generation != null) Interlocked.Increment(ref *_generation);
                _generation = null;
                for (int i = 0; i < _count; ++i) EngineMemory.Free((void*)_blocks[i]);
                _count = 0;
                _current = 0;
                _offset = 0;
            }
            finally { SpinLockOps.Exit(ref _lock); }
        }

        /// <summary>every Temp allocation of the frame becomes invalid; the blocks are reused, and one that no frame needed for 30 resets goes back. The calling thread owns the frame arena from now on.</summary>
        public static void Reset()
        {
            Volatile.Write(ref _frameThread, Environment.CurrentManagedThreadId);
            SpinLockOps.Enter(ref _lock);
            try
            {
                if (_generation != null) Interlocked.Increment(ref *_generation);
                if (_current < _count) NoteNeeded();
                _current = 0;
                _offset = 0;
                ++_resets;
                GiveBack();
            }
            finally { SpinLockOps.Exit(ref _lock); }
        }
    }

    internal static unsafe class Mem
    {
        internal static void* Alloc(long bytes, int align, Allocator a) => a == Allocator.Temp ? TempArena.Alloc(bytes, align) : EngineMemory.Alloc(bytes, align);
        internal static void Free(void* p, Allocator a)
        {
            if (p != null && a == Allocator.Persistent) EngineMemory.Free(p);
        }
    }

    // Version slots in engine memory, given back once the last game left and its finalizers ran (manual 22, "Engine memory").
    internal static unsafe class ArraySafety
    {
        private const int ChunkSlots = 512;
        private static int _lock;
        private static readonly List<nint> _chunks = new(8);
        private static nint[] _free = new nint[ChunkSlots];
        private static int _freeCount;

        [MethodImpl(MethodImplOptions.NoInlining)]
        internal static void EnsureInitialized() { _ = _free.Length; }

        private static long* NewLocked()
        {
            if (_freeCount == 0)
            {
                var chunk = (long*)EngineMemory.Alloc(ChunkSlots * sizeof(long), 64);
                _chunks.Add((nint)chunk);
                for (int i = ChunkSlots - 1; i >= 0; --i)
                {
                    chunk[i] = 0;
                    _free[_freeCount++] = (nint)(chunk + i);
                }
            }
            return (long*)_free[--_freeCount];
        }

        internal static long* New()
        {
            SpinLockOps.Enter(ref _lock);
            try { return NewLocked(); }
            finally { SpinLockOps.Exit(ref _lock); }
        }

        // every slot back to the engine: called when no game code can run any more, so no holder reads one again
        internal static void ReleaseAll()
        {
            SpinLockOps.Enter(ref _lock);
            try
            {
                foreach (var c in _chunks) EngineMemory.Free((void*)c);
                _chunks.Clear();
                _freeCount = 0;
            }
            finally { SpinLockOps.Exit(ref _lock); }
        }

        // ends every holder of version; true only for the caller that ended it
        internal static bool End(long* slot, long version)
        {
            if (Interlocked.CompareExchange(ref *slot, version + 1, version) != version) return false;
            SpinLockOps.Enter(ref _lock);
            try
            {
                if (_freeCount == _free.Length) Array.Resize(ref _free, _freeCount * 2);
                _free[_freeCount++] = (nint)slot;
            }
            finally { SpinLockOps.Exit(ref _lock); }
            return true;
        }

        internal static bool Alive(long* slot, long version) => slot != null && Volatile.Read(ref *slot) == version;
    }

    public unsafe struct NativeArray<T> : IDisposable, IEnumerable<T> where T : unmanaged
    {
        private T* _p;
        private long* _slot;
        private readonly long _version;
        private int _n;
        private readonly Allocator _a;
        // made by a constructor, not a view: Dispose of a Persistent owner frees the block and ends every copy and view
        private readonly bool _owner;
        private readonly ulong* _worldSlot;
        private readonly ulong _worldId;
        private bool _disposed;

        public NativeArray(int length, Allocator allocator, bool clear = true)
        {
            if (length < 0) throw new ArgumentOutOfRangeException(nameof(length));
            _n = length;
            _a = allocator;
            _owner = true;
            if (allocator == Allocator.Temp) _p = (T*)TempArena.Alloc((long)length * sizeof(T), 16, out _slot, out _version);
            else
            {
                _slot = ArraySafety.New();
                _version = Volatile.Read(ref *_slot);
                _p = length == 0 ? null : (T*)EngineMemory.Alloc((long)length * sizeof(T), 16);
            }
            if (clear && _p != null) new Span<T>(_p, length).Clear();
        }

        /// <summary>a copy of span's elements</summary>
        public NativeArray(ReadOnlySpan<T> source, Allocator allocator) : this(source.Length, allocator, false) { source.CopyTo(AsSpan()); }
        public NativeArray(NativeArray<T> source, Allocator allocator) : this(source.AsSpan(), allocator) { }
        public NativeArray(T[] source, Allocator allocator) : this(source.AsSpan(), allocator) { }

        /// <summary>one element holding value (a single native value shared with jobs)</summary>
        public static NativeArray<T> Of(in T value, Allocator allocator) { var a = new NativeArray<T>(1, allocator, false); a[0] = value; return a; }

        internal NativeArray(T* p, int length, long* slot, long version, ulong* worldSlot = null, ulong worldId = 0)
        {
            _p = p; _n = length; _a = Allocator.Temp; _owner = false; _worldSlot = worldSlot; _worldId = worldId;
            _slot = slot; _version = version;
        }

        private readonly bool WorldAlive => _worldSlot == null || Volatile.Read(ref *_worldSlot) == _worldId;
        /// <summary>made by a constructor, and neither this copy nor the owner disposed nor its Temp frame, job or world ended</summary>
        public readonly bool IsCreated => WorldAlive && ArraySafety.Alive(_slot, _version);
        private readonly void CheckAlive()
        {
            if (!WorldAlive) World.WorldDestroyed();
            if (!ArraySafety.Alive(_slot, _version))
            {
                throw new ObjectDisposedException(nameof(NativeArray<T>));
            }
        }
        public readonly int Length => IsCreated ? _n : 0;
        public ref T this[int i]
        {
            get
            {
                CheckAlive();
                if ((uint)i >= (uint)_n) throw new IndexOutOfRangeException();
                return ref _p[i];
            }
        }
        public readonly Span<T> AsSpan()
        {
            if (_slot == null && !_disposed) return default;
            CheckAlive();
            return new(_p, _n);
        }
        /// <summary>a view of length elements from start: the memory stays this array's</summary>
        public readonly NativeArray<T> GetSubArray(int start, int length)
        {
            CheckAlive();
            if (start < 0 || length < 0 || start > _n - length) throw new ArgumentOutOfRangeException(nameof(start));
            return new NativeArray<T>(_p + start, length, _slot, _version, _worldSlot, _worldId);
        }
        /// <summary>the same bytes as elements of U, under this array's safety version</summary>
        public readonly NativeArray<U> Reinterpret<U>() where U : unmanaged
        {
            CheckAlive();
            long bytes = (long)_n * sizeof(T);
            if (bytes % sizeof(U) != 0 || bytes / sizeof(U) > int.MaxValue)
                throw new ArgumentException("The byte length must be divisible by the element size and fit an array length.");
            if (_n != 0 && (nuint)_p % Jage.Hosting.Layout.AlignOf<U>() != 0)
                throw new ArgumentException("The view start must be aligned for the element type.");
            return new NativeArray<U>((U*)_p, (int)(bytes / sizeof(U)), _slot, _version, _worldSlot, _worldId);
        }
        public readonly bool Contains<TValue>(TValue value) where TValue : unmanaged, IEquatable<T> => IndexOf(value) >= 0;
        public readonly int IndexOf<TValue>(TValue value) where TValue : unmanaged, IEquatable<T>
        {
            CheckAlive();
            for (int i = 0; i < _n; ++i) if (value.Equals(_p[i])) return i;
            return -1;
        }
        public readonly Span<T>.Enumerator GetEnumerator() => AsSpan().GetEnumerator();
        // LINQ and other IEnumerable code: a copy of the elements (foreach above reads them in place)
        readonly IEnumerator<T> IEnumerable<T>.GetEnumerator() => ((IEnumerable<T>)AsSpan().ToArray()).GetEnumerator();
        readonly System.Collections.IEnumerator System.Collections.IEnumerable.GetEnumerator() => AsSpan().ToArray().GetEnumerator();
        public void Dispose()
        {
            _disposed = true;
            if (_owner && _a == Allocator.Persistent && _slot != null && ArraySafety.End(_slot, _version)) EngineMemory.Free(_p);
            _p = null;
            _slot = null;
            _n = 0;
        }
    }

    /// <summary>The length, capacity and block live in a header every copy of the struct shares (a job's copy and the caller's).</summary>
    public unsafe struct NativeList<T> : IDisposable, IEnumerable<T>, INativeList<T> where T : unmanaged
    {
        private struct State { public T* P; public int N, Cap; public long* Slot; public long Version; }  // Slot: the views' safety, ended when the block goes
        private State* _h;
        private readonly Allocator _a;

        public NativeList(int capacity, Allocator allocator)
        {
            _a = allocator;
            _h = (State*)Mem.Alloc(sizeof(State), 16, allocator);
            *_h = default;
            Reserve(capacity);
        }

        /// <summary>constructed and not disposed (a default list is not)</summary>
        public readonly bool IsCreated => _h != null;

        public int Length
        {
            readonly get => _h == null ? 0 : _h->N;
            set => Resize(value);
        }
        public readonly int Capacity => _h == null ? 0 : _h->Cap;
        T INativeList<T>.this[int index] { get => this[index]; set => this[index] = value; }
        public ref T this[int i]
        {
            get
            {
                if (_h == null || (uint)i >= (uint)_h->N) throw new IndexOutOfRangeException();
                return ref _h->P[i];
            }
        }
        public readonly Span<T> AsSpan() => _h == null ? default : new(_h->P, _h->N);
        public readonly Span<T>.Enumerator GetEnumerator() => AsSpan().GetEnumerator();
        readonly IEnumerator<T> IEnumerable<T>.GetEnumerator() => ((IEnumerable<T>)AsSpan().ToArray()).GetEnumerator();
        readonly System.Collections.IEnumerator System.Collections.IEnumerable.GetEnumerator() => AsSpan().ToArray().GetEnumerator();

        public void Reserve(int capacity)
        {
            if (capacity <= _h->Cap) return;
            var p = (T*)Mem.Alloc((long)capacity * sizeof(T), 16, _a);
            if (_h->N != 0) new Span<T>(_h->P, _h->N).CopyTo(new Span<T>(p, _h->N));
            Mem.Free(_h->P, _a);
            EndViews();
            _h->P = p;
            _h->Cap = capacity;
        }

        public void Add(in T v)
        {
            if (_h->N == _h->Cap) Reserve(Math.Max(8, _h->Cap * 2));
            _h->P[_h->N++] = v;
        }

        public void AddRange(ReadOnlySpan<T> v)
        {
            Reserve(_h->N + v.Length);
            v.CopyTo(new Span<T>(_h->P + _h->N, v.Length));
            _h->N += v.Length;
        }
        public void AddRange(NativeArray<T> v) => AddRange(v.AsSpan());
        public readonly bool Contains<TValue>(TValue value) where TValue : unmanaged, IEquatable<T> => IndexOf(value) >= 0;
        public readonly int IndexOf<TValue>(TValue value) where TValue : unmanaged, IEquatable<T>
        {
            for (int i = 0; i < Length; ++i) if (value.Equals(_h->P[i])) return i;
            return -1;
        }

        public void RemoveAtSwapBack(int i)
        {
            if ((uint)i >= (uint)_h->N) throw new IndexOutOfRangeException();
            _h->P[i] = _h->P[--_h->N];
        }

        /// <summary>removes `count` elements from `index`, the ones behind them move down</summary>
        public void RemoveRange(int index, int count)
        {
            if (index < 0 || count < 0 || index > _h->N - count) throw new ArgumentOutOfRangeException(nameof(count));
            new Span<T>(_h->P + index + count, _h->N - index - count).CopyTo(new Span<T>(_h->P + index, _h->N - index - count));
            _h->N -= count;
        }

        public void RemoveAt(int i)
        {
            if ((uint)i >= (uint)_h->N) throw new IndexOutOfRangeException();
            new Span<T>(_h->P + i + 1, _h->N - i - 1).CopyTo(new Span<T>(_h->P + i, _h->N - i - 1));
            --_h->N;
        }

        public void Resize(int n)
        {
            if (n < 0) throw new ArgumentOutOfRangeException(nameof(n));
            Reserve(n);
            if (n > _h->N) new Span<T>(_h->P + _h->N, n - _h->N).Clear();
            _h->N = n;
        }

        public void Clear() => _h->N = 0;
        /// <summary>the list's elements as an array view; valid until the list grows or is disposed</summary>
        public readonly NativeArray<T> AsArray()
        {
            if (_h == null) return default;
            if (_a == Allocator.Temp)
            {
                // a Temp list's old blocks stay in the arena: its views live as long as the arena's version
                TempArena.Alloc(0, 16, out long* slot, out long version);
                return new(_h->P, _h->N, slot, version);
            }
            if (_h->Slot == null) { _h->Slot = ArraySafety.New(); _h->Version = Volatile.Read(ref *_h->Slot); }
            return new(_h->P, _h->N, _h->Slot, _h->Version);
        }
        // the views of a freed Persistent block die with it
        private readonly void EndViews()
        {
            if (_h->Slot == null) return;
            ArraySafety.End(_h->Slot, _h->Version);
            _h->Slot = null;
        }
        public NativeArray<T> ToArray(Allocator allocator)
        {
            var a = new NativeArray<T>(Length, allocator, false);
            AsSpan().CopyTo(a.AsSpan());
            return a;
        }
        public void Dispose()
        {
            if (_h == null) return;
            Mem.Free(_h->P, _a);
            EndViews();
            Mem.Free(_h, _a);
            _h = null;
        }
    }

    /// <summary>Open addressing with linear probing; keys and values in engine memory, the table in a header every copy of the struct shares.</summary>
    public unsafe struct NativeHashMap<TKey, TValue> : IDisposable where TKey : unmanaged, IEquatable<TKey> where TValue : unmanaged
    {
        private struct Slot { public TKey Key; public TValue Value; public byte Used; }
        private struct State { public Slot* S; public int Cap, N; }
        private State* _h;

        private readonly Allocator _a;

        public NativeHashMap(int capacity, Allocator allocator)
        {
            _a = allocator;
            _h = (State*)Mem.Alloc(sizeof(State), 16, allocator);
            *_h = default;
            Grow(Math.Max(16, (int)BitOperations.RoundUpToPowerOf2((uint)Math.Max(capacity * 2, 1))));
        }

        public readonly int Count => _h == null ? 0 : _h->N;
        public readonly bool IsCreated => _h != null;
        /// <summary>the entries the table holds before it grows by itself; setting it resizes the table (never below the entries it holds)</summary>
        public int Capacity
        {
            readonly get => _h == null ? 0 : _h->Cap / 2;
            set
            {
                if (value < Count) throw new ArgumentOutOfRangeException(nameof(value), "the capacity is below the number of entries");
                int cap = Math.Max(16, (int)BitOperations.RoundUpToPowerOf2((uint)Math.Max(value * 2, 1)));
                if (cap != _h->Cap) Grow(cap);
            }
        }

        /// <summary>a read-only view of the map that shares its storage</summary>
        public readonly struct ReadOnly
        {
            private readonly NativeHashMap<TKey, TValue> _map;
            internal ReadOnly(NativeHashMap<TKey, TValue> map) { _map = map; }
            public bool IsCreated => _map.IsCreated;
            public int Count => _map.Count;
            public int Capacity => _map.Capacity;
            public bool ContainsKey(TKey key) => _map.ContainsKey(key);
            public bool TryGetValue(TKey key, out TValue value) => _map.TryGetValue(key, out value);
            public TValue this[TKey key] => _map[key];
            public TKey[] Keys() => _map.Keys();
        }
        public readonly ReadOnly AsReadOnly() => new(this);

        /// <summary>the keys in slot order (a managed copy)</summary>
        public readonly TKey[] Keys()
        {
            var keys = new TKey[Count];
            for (int i = 0, k = 0; _h != null && i < _h->Cap; ++i)
                if (_h->S[i].Used != 0) keys[k++] = _h->S[i].Key;
            return keys;
        }

        private void Grow(int cap)
        {
            Slot* old = _h->S;
            int oldCap = _h->Cap;
            _h->S = (Slot*)Mem.Alloc((long)cap * sizeof(Slot), 16, _a);
            new Span<Slot>(_h->S, cap).Clear();
            _h->Cap = cap;
            _h->N = 0;
            for (int i = 0; i < oldCap; ++i)
                if (old[i].Used != 0) this[old[i].Key] = old[i].Value;
            Mem.Free(old, _a);
        }

        private readonly int Find(in TKey key)
        {
            int mask = _h->Cap - 1;
            for (int i = key.GetHashCode() & mask; ; i = (i + 1) & mask)
            {
                if (_h->S[i].Used == 0) return ~i;
                if (_h->S[i].Key.Equals(key)) return i;
            }
        }

        public TValue this[TKey key]
        {
            readonly get
            {
                int i = Find(key);
                if (i < 0) throw new KeyNotFoundException();
                return _h->S[i].Value;
            }
            set
            {
                if ((_h->N + 1) * 2 > _h->Cap) Grow(_h->Cap * 2);
                int i = Find(key);
                if (i < 0) { i = ~i; _h->S[i].Key = key; _h->S[i].Used = 1; ++_h->N; }
                _h->S[i].Value = value;
            }
        }

        public bool TryAdd(TKey key, TValue value)
        {
            if (ContainsKey(key)) return false;
            this[key] = value;
            return true;
        }
        public readonly bool ContainsKey(TKey key) => Find(key) >= 0;
        public readonly bool TryGetValue(TKey key, out TValue value)
        {
            int i = Find(key);
            value = i >= 0 ? _h->S[i].Value : default;
            return i >= 0;
        }

        public bool Remove(TKey key)
        {
            int i = Find(key);
            if (i < 0) return false;
            int mask = _h->Cap - 1;
            _h->S[i].Used = 0;
            --_h->N;
            // backward shift keeps every probe chain unbroken
            for (int j = (i + 1) & mask; _h->S[j].Used != 0; j = (j + 1) & mask)
            {
                Slot moved = _h->S[j];
                _h->S[j].Used = 0;
                --_h->N;
                this[moved.Key] = moved.Value;
            }
            return true;
        }

        public void Clear()
        {
            new Span<Slot>(_h->S, _h->Cap).Clear();
            _h->N = 0;
        }

        public void Dispose()
        {
            if (_h == null) return;
            Mem.Free(_h->S, _a);
            Mem.Free(_h, _a);
            _h = null;
        }
    }

    /// <summary>Several values per key: a hash map from key to the head of a chain of entries.</summary>
    public unsafe struct NativeMultiHashMap<TKey, TValue> : IDisposable where TKey : unmanaged, IEquatable<TKey> where TValue : unmanaged
    {
        private struct Entry { public TKey Key; public TValue Value; public int Next; }
        private NativeHashMap<TKey, int> _heads;
        private NativeList<Entry> _entries;

        public NativeMultiHashMap(int capacity, Allocator allocator)
        {
            _heads = new NativeHashMap<TKey, int>(capacity, allocator);
            _entries = new NativeList<Entry>(capacity, allocator);
        }

        public readonly bool IsCreated => _heads.IsCreated;
        public readonly int Count => _entries.Length;

        /// <summary>the newest value of a key comes first</summary>
        public void Add(TKey key, TValue value)
        {
            int next = _heads.TryGetValue(key, out var head) ? head : -1;
            _heads[key] = _entries.Length;
            _entries.Add(new Entry { Key = key, Value = value, Next = next });
        }

        public readonly bool TryGetFirstValue(TKey key, out TValue value, out NativeMultiHashMapIterator it)
        {
            it = new NativeMultiHashMapIterator { Next = -1 };
            value = default;
            if (!_heads.TryGetValue(key, out var head)) return false;
            var e = _entries.AsSpan()[head];
            value = e.Value;
            it.Next = e.Next;
            return true;
        }

        public readonly bool TryGetNextValue(out TValue value, ref NativeMultiHashMapIterator it)
        {
            value = default;
            if (it.Next < 0) return false;
            var e = _entries.AsSpan()[it.Next];
            value = e.Value;
            it.Next = e.Next;
            return true;
        }

        public readonly bool ContainsKey(TKey key) => _heads.ContainsKey(key);
        public readonly int CountValuesForKey(TKey key)
        {
            int n = 0;
            for (bool ok = TryGetFirstValue(key, out _, out var it); ok; ok = TryGetNextValue(out _, ref it)) ++n;
            return n;
        }

        public void Clear() { _heads.Clear(); _entries.Clear(); }
        public void Dispose() { _heads.Dispose(); _entries.Dispose(); }
    }

    public struct NativeMultiHashMapIterator { internal int Next; }

    public partial struct FixedString32Bytes
    {
        public readonly bool IsEmpty => length == 0;
        public int Length
        {
            readonly get => length;
            set => FixedText.Resize(bytes, ref length, value);
        }
        /// <summary>appends as much as fits; false when the text was cut</summary>
        public bool Append(string s) { var t = ToString() + s; SetTruncated(t); return length == System.Text.Encoding.UTF8.GetByteCount(t); }
        public bool Append(int v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(long v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(uint v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(char c) => Append(c.ToString());
    }
    public partial struct FixedString64Bytes
    {
        public readonly bool IsEmpty => length == 0;
        public int Length
        {
            readonly get => length;
            set => FixedText.Resize(bytes, ref length, value);
        }
        /// <summary>appends as much as fits; false when the text was cut</summary>
        public bool Append(string s) { var t = ToString() + s; SetTruncated(t); return length == System.Text.Encoding.UTF8.GetByteCount(t); }
        public bool Append(int v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(long v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(uint v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(char c) => Append(c.ToString());
    }
    public partial struct FixedString128Bytes
    {
        public readonly bool IsEmpty => length == 0;
        public int Length
        {
            readonly get => length;
            set => FixedText.Resize(bytes, ref length, value);
        }
        /// <summary>appends as much as fits; false when the text was cut</summary>
        public bool Append(string s) { var t = ToString() + s; SetTruncated(t); return length == System.Text.Encoding.UTF8.GetByteCount(t); }
        public bool Append(int v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(long v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(uint v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(char c) => Append(c.ToString());
    }
    public partial struct FixedString512Bytes
    {
        public readonly bool IsEmpty => length == 0;
        public int Length
        {
            readonly get => length;
            set => FixedText.Resize(bytes, ref length, value);
        }
        /// <summary>appends as much as fits; false when the text was cut</summary>
        public bool Append(string s) { var t = ToString() + s; SetTruncated(t); return length == System.Text.Encoding.UTF8.GetByteCount(t); }
        public bool Append(int v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(long v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(uint v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(char c) => Append(c.ToString());
    }
    public partial struct FixedString4096Bytes
    {
        public readonly bool IsEmpty => length == 0;
        public int Length
        {
            readonly get => length;
            set => FixedText.Resize(bytes, ref length, value);
        }
        /// <summary>appends as much as fits; false when the text was cut</summary>
        public bool Append(string s) { var t = ToString() + s; SetTruncated(t); return length == System.Text.Encoding.UTF8.GetByteCount(t); }
        public bool Append(int v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(long v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(uint v) => Append(v.ToString(System.Globalization.CultureInfo.InvariantCulture));
        public bool Append(char c) => Append(c.ToString());
    }

    // UTF-8 text inside a component: a length and the bytes, blittable and fixed in size.
    [InlineArray(30)] public struct FixedBytes30 { private byte _e; }
    [InlineArray(62)] public struct FixedBytes62 { private byte _e; }
    [InlineArray(126)] public struct FixedBytes126 { private byte _e; }
    [InlineArray(510)] public struct FixedBytes510 { private byte _e; }
    [InlineArray(4094)] public struct FixedBytes4094 { private byte _e; }

    [SchemaStruct("FixedString32Bytes")]
    public partial struct FixedString32Bytes
    {
        public ushort length;
        public FixedBytes30 bytes;
        public FixedString32Bytes(string s) { this = default; FixedText.Set(s, bytes, ref length); }
        public const int MaxBytes = 30;
        /// <summary>as much of the text as fits, cut at a code point</summary>
        public void SetTruncated(string s) { this = default; FixedText.SetTruncated(s, bytes, ref length); }
        public override readonly string ToString() => FixedText.Get(bytes, length);
        public static implicit operator FixedString32Bytes(string s) => new(s);
        public static bool operator ==(FixedString32Bytes a, FixedString32Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString32Bytes a, FixedString32Bytes b) => !(a == b);
        public override readonly bool Equals(object? o) => o switch { FixedString32Bytes v => Equals(v), FixedString64Bytes v => Equals(v), FixedString128Bytes v => Equals(v), FixedString512Bytes v => Equals(v), FixedString4096Bytes v => Equals(v), string v => Equals(v), _ => false };
        public override readonly int GetHashCode() => FixedText.Hash(bytes, length);
    }
    [SchemaStruct("FixedString64Bytes")]
    public partial struct FixedString64Bytes
    {
        public ushort length;
        public FixedBytes62 bytes;
        public FixedString64Bytes(string s) { this = default; FixedText.Set(s, bytes, ref length); }
        public const int MaxBytes = 62;
        /// <summary>as much of the text as fits, cut at a code point</summary>
        public void SetTruncated(string s) { this = default; FixedText.SetTruncated(s, bytes, ref length); }
        public override readonly string ToString() => FixedText.Get(bytes, length);
        public static implicit operator FixedString64Bytes(string s) => new(s);
        public static bool operator ==(FixedString64Bytes a, FixedString64Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString64Bytes a, FixedString64Bytes b) => !(a == b);
        public override readonly bool Equals(object? o) => o switch { FixedString32Bytes v => Equals(v), FixedString64Bytes v => Equals(v), FixedString128Bytes v => Equals(v), FixedString512Bytes v => Equals(v), FixedString4096Bytes v => Equals(v), string v => Equals(v), _ => false };
        public override readonly int GetHashCode() => FixedText.Hash(bytes, length);
    }
    [SchemaStruct("FixedString128Bytes")]
    public partial struct FixedString128Bytes
    {
        public ushort length;
        public FixedBytes126 bytes;
        public FixedString128Bytes(string s) { this = default; FixedText.Set(s, bytes, ref length); }
        public const int MaxBytes = 126;
        /// <summary>as much of the text as fits, cut at a code point</summary>
        public void SetTruncated(string s) { this = default; FixedText.SetTruncated(s, bytes, ref length); }
        public override readonly string ToString() => FixedText.Get(bytes, length);
        public static implicit operator FixedString128Bytes(string s) => new(s);
        public static bool operator ==(FixedString128Bytes a, FixedString128Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString128Bytes a, FixedString128Bytes b) => !(a == b);
        public override readonly bool Equals(object? o) => o switch { FixedString32Bytes v => Equals(v), FixedString64Bytes v => Equals(v), FixedString128Bytes v => Equals(v), FixedString512Bytes v => Equals(v), FixedString4096Bytes v => Equals(v), string v => Equals(v), _ => false };
        public override readonly int GetHashCode() => FixedText.Hash(bytes, length);
    }
    [SchemaStruct("FixedString512Bytes")]
    public partial struct FixedString512Bytes
    {
        public ushort length;
        public FixedBytes510 bytes;
        public FixedString512Bytes(string s) { this = default; FixedText.Set(s, bytes, ref length); }
        public const int MaxBytes = 510;
        /// <summary>as much of the text as fits, cut at a code point</summary>
        public void SetTruncated(string s) { this = default; FixedText.SetTruncated(s, bytes, ref length); }
        public override readonly string ToString() => FixedText.Get(bytes, length);
        public static implicit operator FixedString512Bytes(string s) => new(s);
        public static bool operator ==(FixedString512Bytes a, FixedString512Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString512Bytes a, FixedString512Bytes b) => !(a == b);
        public override readonly bool Equals(object? o) => o switch { FixedString32Bytes v => Equals(v), FixedString64Bytes v => Equals(v), FixedString128Bytes v => Equals(v), FixedString512Bytes v => Equals(v), FixedString4096Bytes v => Equals(v), string v => Equals(v), _ => false };
        public override readonly int GetHashCode() => FixedText.Hash(bytes, length);
    }
    [SchemaStruct("FixedString4096Bytes")]
    public partial struct FixedString4096Bytes
    {
        public ushort length;
        public FixedBytes4094 bytes;
        public FixedString4096Bytes(string s) { this = default; FixedText.Set(s, bytes, ref length); }
        public const int MaxBytes = 4094;
        /// <summary>as much of the text as fits, cut at a code point</summary>
        public void SetTruncated(string s) { this = default; FixedText.SetTruncated(s, bytes, ref length); }
        public override readonly string ToString() => FixedText.Get(bytes, length);
        public static implicit operator FixedString4096Bytes(string s) => new(s);
        public static bool operator ==(FixedString4096Bytes a, FixedString4096Bytes b) => a.Equals(b);
        public static bool operator !=(FixedString4096Bytes a, FixedString4096Bytes b) => !(a == b);
        public override readonly bool Equals(object? o) => o switch { FixedString32Bytes v => Equals(v), FixedString64Bytes v => Equals(v), FixedString128Bytes v => Equals(v), FixedString512Bytes v => Equals(v), FixedString4096Bytes v => Equals(v), string v => Equals(v), _ => false };
        public override readonly int GetHashCode() => FixedText.Hash(bytes, length);
    }

    internal static class FixedText
    {
        internal static void Set(string s, Span<byte> into, ref ushort length)
        {
            int n = Encoding.UTF8.GetByteCount(s);
            if (n > into.Length) throw new ArgumentException($"\"{s}\" needs {n} bytes, the fixed string holds {into.Length}");
            length = (ushort)Encoding.UTF8.GetBytes(s, into);
        }
        // a new length within the capacity: the bytes that appear are zero, the ones past the new length are cleared
        internal static void Resize(Span<byte> bytes, ref ushort length, int value)
        {
            if ((uint)value > (uint)bytes.Length) throw new ArgumentOutOfRangeException(nameof(value), $"the fixed string holds {bytes.Length} bytes");
            if (value < length) bytes.Slice(value, length - value).Clear();
            length = (ushort)value;
        }
        internal static string Get(ReadOnlySpan<byte> bytes, ushort length) => Encoding.UTF8.GetString(bytes.Slice(0, length));
        // the hash of the equal string, decoded on the stack: no string is made
        internal static int Hash(ReadOnlySpan<byte> bytes, ushort length)
        {
            Span<char> chars = stackalloc char[length];
            return string.GetHashCode(chars.Slice(0, Encoding.UTF8.GetChars(bytes.Slice(0, length), chars)));
        }
        internal static void SetTruncated(string s, Span<byte> into, ref ushort length)
        {
            // writes whole characters until the next one does not fit; half a surrogate pair becomes U+FFFD as in Set
            if (System.Text.Unicode.Utf8.FromUtf16(s, into, out _, out int written) != System.Buffers.OperationStatus.Done) into.Slice(written).Clear();
            length = (ushort)written;
        }
    }

    /// <summary>A list of up to N bytes of elements inside a component (FixedList64Bytes and friends); elements past the length stay zero.</summary>
    public unsafe struct FixedList<T, TStorage> : INativeList<T> where T : unmanaged where TStorage : unmanaged
    {
        private int _n;
#pragma warning disable CS0649
        private TStorage _storage;
#pragma warning restore CS0649
        public static int Capacity => sizeof(TStorage) / sizeof(T);
        public readonly int MaxLength => Capacity;
        int INativeList<T>.Capacity => Capacity;
        T INativeList<T>.this[int index] { get => this[index]; set => this[index] = value; }
        public Span<T>.Enumerator GetEnumerator() => AsSpan().GetEnumerator();
        public int Length
        {
            readonly get => _n;
            set
            {
                if ((uint)value > (uint)Capacity) throw new ArgumentOutOfRangeException(nameof(value), $"the fixed list holds {Capacity} elements");
                if (value < _n) Truncate(value);
                else _n = value;
            }
        }
        public Span<T> AsSpan() => new(Unsafe.AsPointer(ref _storage), _n);
        public ref T this[int i]
        {
            get
            {
                if ((uint)i >= (uint)_n) throw new IndexOutOfRangeException();
                return ref ((T*)Unsafe.AsPointer(ref _storage))[i];
            }
        }
        public void Add(in T v)
        {
            if (_n == Capacity) throw new InvalidOperationException($"the fixed list holds {Capacity} elements");
            ((T*)Unsafe.AsPointer(ref _storage))[_n++] = v;
        }
        public void RemoveAt(int i)
        {
            if ((uint)i >= (uint)_n) throw new IndexOutOfRangeException();
            AsSpan().Slice(i + 1).CopyTo(AsSpan().Slice(i));
            Truncate(_n - 1);
        }
        public void Clear() => Truncate(0);
        public void RemoveAtSwapBack(int i)
        {
            if ((uint)i >= (uint)_n) throw new IndexOutOfRangeException();
            this[i] = this[_n - 1];
            Truncate(_n - 1);
        }
        public void Insert(int i, in T v)
        {
            if ((uint)i > (uint)_n) throw new IndexOutOfRangeException();
            if (_n == Capacity) throw new InvalidOperationException($"the fixed list holds {Capacity} elements");
            ++_n;
            AsSpan().Slice(i, _n - i - 1).CopyTo(AsSpan().Slice(i + 1));
            this[i] = v;
        }
        public int IndexOf(in T v)
        {
            var cmp = EqualityComparer<T>.Default;
            for (int i = 0; i < _n; ++i) if (cmp.Equals(this[i], v)) return i;
            return -1;
        }
        public bool Contains(in T v) => IndexOf(v) >= 0;

        private void Truncate(int length)
        {
            new Span<T>((T*)Unsafe.AsPointer(ref _storage) + length, _n - length).Clear();
            _n = length;
        }
    }

    [InlineArray(60)] public struct FixedStorage60 { private byte _e; }
    [InlineArray(508)] public struct FixedStorage508 { private byte _e; }
    [InlineArray(4092)] public struct FixedStorage4092 { private byte _e; }

    /// <summary>a Span is its own span: code written against NativeArray.AsSpan keeps working on spans</summary>
    public static class SpanCalls
    {
        public static Span<T> AsSpan<T>(this Span<T> s) => s;
    }

    /// <summary>A set of unmanaged values in engine memory (open addressing over NativeHashMap's slots).</summary>
    public struct NativeHashSet<T> : IDisposable where T : unmanaged, IEquatable<T>
    {
        private NativeHashMap<T, byte> _map;
        public NativeHashSet(int capacity, Allocator allocator) { _map = new NativeHashMap<T, byte>(capacity, allocator); }
        public readonly bool IsCreated => _map.IsCreated;
        public readonly int Count => _map.Count;
        public bool Add(T value) => _map.TryAdd(value, 1);
        public readonly bool Contains(T value) => _map.ContainsKey(value);
        public bool Remove(T value) => _map.Remove(value);
        public void Clear() => _map.Clear();
        public void Dispose() => _map.Dispose();
        public readonly T[] ToArray() => _map.Keys();
        public readonly IEnumerator<T> GetEnumerator() => ((IEnumerable<T>)ToArray()).GetEnumerator();
    }

    /// <summary>The sequence a generic routine reads: its length and elements (FixedString*Bytes read as bytes).</summary>
    public interface INativeList<T> where T : unmanaged
    {
        // the setter resizes: the elements that appear are zero, the ones past the new length are dropped
        int Length { get; set; }
        int Capacity { get; }
        T this[int index] { get; set; }
    }

    public partial struct FixedString32Bytes : INativeList<byte>
    {
        public readonly int Capacity => MaxBytes;
        public byte this[int index]
        {
            readonly get { if ((uint)index >= length) throw new IndexOutOfRangeException(); return bytes[index]; }
            set { if ((uint)index >= length) throw new IndexOutOfRangeException(); bytes[index] = value; }
        }
    }

    public partial struct FixedString64Bytes : INativeList<byte>
    {
        public readonly int Capacity => MaxBytes;
        public byte this[int index]
        {
            readonly get { if ((uint)index >= length) throw new IndexOutOfRangeException(); return bytes[index]; }
            set { if ((uint)index >= length) throw new IndexOutOfRangeException(); bytes[index] = value; }
        }
    }

    public partial struct FixedString128Bytes : INativeList<byte>
    {
        public readonly int Capacity => MaxBytes;
        public byte this[int index]
        {
            readonly get { if ((uint)index >= length) throw new IndexOutOfRangeException(); return bytes[index]; }
            set { if ((uint)index >= length) throw new IndexOutOfRangeException(); bytes[index] = value; }
        }
    }

    public partial struct FixedString512Bytes : INativeList<byte>
    {
        public readonly int Capacity => MaxBytes;
        public byte this[int index]
        {
            readonly get { if ((uint)index >= length) throw new IndexOutOfRangeException(); return bytes[index]; }
            set { if ((uint)index >= length) throw new IndexOutOfRangeException(); bytes[index] = value; }
        }
    }
    public partial struct FixedString4096Bytes : INativeList<byte>
    {
        public readonly int Capacity => MaxBytes;
        public byte this[int index]
        {
            readonly get { if ((uint)index >= length) throw new IndexOutOfRangeException(); return bytes[index]; }
            set { if ((uint)index >= length) throw new IndexOutOfRangeException(); bytes[index] = value; }
        }
    }
}
