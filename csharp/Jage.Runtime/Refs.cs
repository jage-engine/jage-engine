// source: own, manual 22 "C# surface"
using System;
using System.Runtime.CompilerServices;
using System.Threading;
using Jage.Collections;

namespace Jage
{
    /// <summary>A component reached by pointer into chunk memory, kept in a local or a field: valid until the entity's archetype changes or its world is destroyed.</summary>
    public readonly unsafe struct ComponentRef<T> where T : unmanaged
    {
        private readonly T* _p;
        private readonly ulong* _worldSlot;
        private readonly ulong _worldId;
        public ComponentRef(ref T value) { _p = (T*)Unsafe.AsPointer(ref value); _worldSlot = null; _worldId = 0; }
        internal ComponentRef(ref T value, ulong* worldSlot, ulong worldId) { _p = (T*)Unsafe.AsPointer(ref value); _worldSlot = worldSlot; _worldId = worldId; }
        private ComponentRef(T* p) { _p = p; _worldSlot = null; _worldId = 0; }
        public static ComponentRef<T> ReadOnly(in T value) => new((T*)Unsafe.AsPointer(ref Unsafe.AsRef(in value)));
        public bool IsValid => _p != null && (_worldSlot == null || Volatile.Read(ref *_worldSlot) == _worldId);
        public ref T Value
        {
            get
            {
                if (_worldSlot != null && Volatile.Read(ref *_worldSlot) != _worldId) World.WorldDestroyed();
                return ref *_p;
            }
        }
    }

    /// <summary>A component's Buffer&lt;T&gt; reached by pointer, like ComponentRef: a handle that resizes the buffer in place.</summary>
    public readonly unsafe struct BufferRef<T> where T : unmanaged
    {
        private readonly Buffer<T>* _b;
        private readonly ulong* _worldSlot;
        private readonly ulong _worldId;
        public BufferRef(ref Buffer<T> buffer) { _b = (Buffer<T>*)Unsafe.AsPointer(ref buffer); _worldSlot = null; _worldId = 0; }
        internal BufferRef(ref Buffer<T> buffer, ulong* worldSlot, ulong worldId) { _b = (Buffer<T>*)Unsafe.AsPointer(ref buffer); _worldSlot = worldSlot; _worldId = worldId; }
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private void CheckWorld()
        {
            if (_worldSlot != null && Volatile.Read(ref *_worldSlot) != _worldId) World.WorldDestroyed();
        }
        public bool IsValid => _b != null && (_worldSlot == null || Volatile.Read(ref *_worldSlot) == _worldId);
        public int Length { get { CheckWorld(); return _b->Length; } }
        public bool IsEmpty { get { CheckWorld(); return _b->IsEmpty; } }
        public ref T this[int i] { get { CheckWorld(); return ref (*_b)[i]; } }
        public Span<T> AsSpan() { CheckWorld(); return _b->AsSpan(); }
        public Span<T>.Enumerator GetEnumerator() { CheckWorld(); return _b->AsSpan().GetEnumerator(); }
        public void Add(in T value) { CheckWorld(); _b->Add(value); }
        public void AddRange(ReadOnlySpan<T> values)
        {
            CheckWorld();
            int n = _b->Length;
            _b->Resize(n + values.Length);
            values.CopyTo(_b->AsSpan().Slice(n));
        }
        public void Insert(int index, in T value)
        {
            CheckWorld();
            int n = _b->Length;
            if ((uint)index > (uint)n) throw new ArgumentOutOfRangeException(nameof(index));
            _b->Resize(n + 1);
            var s = _b->AsSpan();
            s.Slice(index, n - index).CopyTo(s.Slice(index + 1));
            s[index] = value;
        }
        public void RemoveAt(int index) { CheckWorld(); _b->RemoveAt(index); }
        /// <summary>the last element moves into index (order is not kept)</summary>
        public void RemoveAtSwapBack(int index)
        {
            CheckWorld();
            int last = _b->Length - 1;
            if ((uint)index > (uint)last) throw new IndexOutOfRangeException();
            if (index != last) (*_b)[index] = (*_b)[last];
            _b->RemoveAt(last);
        }
        public void RemoveRange(int index, int count) { CheckWorld(); _b->RemoveRange(index, count); }
        public void Resize(int length) { CheckWorld(); _b->Resize(length); }
        public void Clear() { CheckWorld(); _b->Clear(); }
        public void CopyFrom(BufferRef<T> other)
        {
            CheckWorld();
            other.CheckWorld();
            _b->Resize(other.Length);
            other.AsSpan().CopyTo(_b->AsSpan());
        }
        public NativeArray<T> ToArray(Allocator allocator) { CheckWorld(); return new(_b->AsSpan(), allocator); }
        /// <summary>the elements as an array view; valid until the buffer is resized or its world is destroyed</summary>
        public NativeArray<T> AsNativeArray()
        {
            CheckWorld();
            long* slot = (long*)Engine.Api->jage_buffer_version((Native.JageBuffer*)_b);
            if (slot == null) throw new OutOfMemoryException();
            var s = _b->AsSpan();
            fixed (T* p = s)
                return new NativeArray<T>(p, s.Length, slot, Volatile.Read(ref *slot), _worldSlot, _worldId);
        }
        /// <summary>the same buffer as elements of U of T's size, ArgumentException otherwise: the buffer's length counts elements</summary>
        public BufferRef<U> Reinterpret<U>() where U : unmanaged
        {
            CheckWorld();
            if (sizeof(U) != sizeof(T)) throw new ArgumentException("The element size of the reinterpreted type must equal the buffer's element size.");
            return new BufferRef<U>(ref *(Buffer<U>*)_b, _worldSlot, _worldId);
        }
    }
}
