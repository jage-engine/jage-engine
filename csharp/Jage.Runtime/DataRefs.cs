// source: own, manual 22 "Assets bound ahead"
using System;
using System.Collections.Generic;
using System.Text.Json.Serialization.Metadata;
using System.Threading;
using Jage.Collections;

namespace Jage
{
    /// <summary>The handle a component holds to read-only data many entities share: a DataAsset object the store keeps, read by any thread.</summary>
    public readonly struct DataRef<T> : IEquatable<DataRef<T>>, IDisposable where T : DataAsset
    {
        private readonly ulong _id;
        internal DataRef(ulong id) { _id = id; }

        public ulong Id => _id;
        public bool IsCreated => _id != 0 && DataStore.Has(_id);

        /// <summary>the shared object, by ref so a ref local reads it the way a blob root was read</summary>
        public ref T Value => ref DataStore.Holder<T>(_id).Value;

        /// <summary>registers data built at run time</summary>
        public static DataRef<T> Create(T data) => new(DataStore.Add(new DataStore.Box<T> { Value = data }, 0));

        /// <summary>the data asset in the project's JSON form; one object per asset however often it is loaded</summary>
        public static DataRef<T> Load(AssetRef asset, JsonTypeInfo<T> info)
        {
            ulong id = DataStore.FindAsset(asset.id);
            if (id != 0) return new DataRef<T>(id);
            var data = DataAsset.Load(asset, info);
            return data == null ? default : new DataRef<T>(DataStore.Add(new DataStore.Box<T> { Value = data }, asset.id));
        }

        /// <summary>drops the object for every copy of the handle</summary>
        public void Dispose() => DataStore.Remove(_id);

        public bool Equals(DataRef<T> other) => _id == other._id;
        public override bool Equals(object? obj) => obj is DataRef<T> r && Equals(r);
        public override int GetHashCode() => _id.GetHashCode();
        public static bool operator ==(DataRef<T> a, DataRef<T> b) => a._id == b._id;
        public static bool operator !=(DataRef<T> a, DataRef<T> b) => a._id != b._id;
    }

    internal static class DataStore
    {
        internal sealed class Box<T> { public T Value = default!; }

        private static readonly object Lock = new();
        private static object?[] _slots = new object?[16];
        private static ulong[] _assets = new ulong[16];
        private static int _count;

        // ids count up from 1 and are never reused, so equal runs give equal ids
        internal static ulong Add(object box, ulong asset)
        {
            lock (Lock)
            {
                if (_count == _slots.Length)
                {
                    var grown = new object?[_count * 2];
                    Array.Copy(_slots, grown, _count);
                    Array.Resize(ref _assets, _count * 2);
                    Volatile.Write(ref _slots, grown);
                }
                _assets[_count] = asset;
                Volatile.Write(ref _slots[_count], box);
                return (ulong)++_count;
            }
        }

        internal static ulong FindAsset(ulong asset)
        {
            if (asset == 0) return 0;
            lock (Lock)
            {
                for (int i = 0; i < _count; ++i)
                    if (_assets[i] == asset && _slots[i] != null) return (ulong)i + 1;
            }
            return 0;
        }

        internal static bool Has(ulong id)
        {
            var slots = Volatile.Read(ref _slots);
            return id != 0 && id <= (ulong)slots.Length && Volatile.Read(ref slots[id - 1]) != null;
        }

        internal static Box<T> Holder<T>(ulong id)
        {
            var slots = Volatile.Read(ref _slots);
            if (id == 0 || id > (ulong)slots.Length || Volatile.Read(ref slots[id - 1]) is not Box<T> box)
                throw new InvalidOperationException("the shared data was never created or is disposed");
            return box;
        }

        internal static void Remove(ulong id)
        {
            if (id == 0) return;
            lock (Lock)
            {
                if (id <= (ulong)_count)
                {
                    Volatile.Write(ref _slots[id - 1], null);
                    _assets[id - 1] = 0;
                }
            }
        }
    }

    /// <summary>A pointer to one value inside a data asset.</summary>
    public sealed class DataPtr<T> where T : struct
    {
        public T Value;
    }

    /// <summary>Builds a data asset object the way a blob builder built a blob: the root first, then its arrays, then a handle to the whole.</summary>
    public sealed class DataBuilder : IDisposable
    {
        private object? _root;

        public DataBuilder(Allocator allocator) { }

        public ref T ConstructRoot<T>() where T : DataAsset, new()
        {
            var box = new DataStore.Box<T> { Value = new T() };
            _root = box;
            return ref box.Value;
        }

        /// <summary>gives the array field `length` elements (zero) and returns it</summary>
        public T[] Allocate<T>(ref T[] array, int length) => array = new T[length];

        public void AllocateString(ref string text, string value) => text = value;

        public ref T Allocate<T>(ref DataPtr<T> pointer) where T : struct
        {
            pointer = new DataPtr<T>();
            return ref pointer.Value;
        }

        /// <summary>registers the root built so far; each call is a new handle to the same object</summary>
        public DataRef<T> CreateRef<T>(Allocator allocator) where T : DataAsset
        {
            if (_root is not DataStore.Box<T> box) throw new InvalidOperationException("the builder holds no root of this type");
            return DataRef<T>.Create(box.Value);
        }

        public void Dispose() => _root = null;
    }
}
