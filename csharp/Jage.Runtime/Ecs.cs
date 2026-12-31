// source: own, manual 22 "C# surface"
using System;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Threading;
using Jage.Native;

namespace Jage
{
    /// <summary>An entity of a world: one id that packs its index (low 32 bits) and generation (high 32 bits); Entity.Null, generation 0, is none.</summary>
    [StructLayout(LayoutKind.Sequential)]
    [System.Text.Json.Serialization.JsonConverter(typeof(EntityJsonConverter))]
    public readonly struct Entity : IEquatable<Entity>
    {
        /// <summary>The packed id: index in the low 32 bits, generation in the high 32 bits.</summary>
        public readonly ulong Id;
        public Entity(ulong id) { Id = id; }
        /// <summary>No entity.</summary>
        public static readonly Entity Null = default;
        /// <summary>The slot of the entity in its world.</summary>
        public uint Index => (uint)Id;
        /// <summary>Counts the reuses of the slot: a handle of a destroyed entity keeps its old generation.</summary>
        public uint Generation => (uint)(Id >> 32);
        /// <summary>True for Entity.Null and default.</summary>
        public bool IsNull => Generation == 0;
        public bool Equals(Entity o) => Id == o.Id;
        public override bool Equals(object? o) => o is Entity e && e.Id == Id;
        public override int GetHashCode() => Id.GetHashCode();
        public static bool operator ==(Entity a, Entity b) => a.Id == b.Id;
        public static bool operator !=(Entity a, Entity b) => a.Id != b.Id;
        public static implicit operator EntityRef(Entity e) => new() { id = e.Id };
        public static implicit operator Entity(EntityRef r) => new(r.id);
        /// <summary>a reference field compared with an entity: both convert, so the mixed pairs are spelled out</summary>
        public static bool operator ==(Entity a, EntityRef b) => a.Id == b.id;
        public static bool operator !=(Entity a, EntityRef b) => a.Id != b.id;
        public static bool operator ==(EntityRef a, Entity b) => a.id == b.Id;
        public static bool operator !=(EntityRef a, Entity b) => a.id != b.Id;
        public override string ToString() => $"Entity({Index}:{Generation})";

        /// <summary>A project prefab ("prefabs/&lt;name&gt;"): each world resolves the handle to its own template on first use (manual 22).</summary>
        public static unsafe Entity Prefab(string name)
        {
            if (!Engine.Attached || string.IsNullOrEmpty(name)) return Null;
            using var n = new Utf8(name, stackalloc byte[128]);
            return new Entity(Engine.Api->prefab_handle(n.Ptr, n.Length));
        }

        /// <summary>True for a prefab handle from Entity.Prefab.</summary>
        public bool IsPrefab => Index == 0xFFFFFFFFu && Generation != 0;

        /// <summary>The prefab name of a prefab handle, empty for any other entity.</summary>
        public unsafe string PrefabName
        {
            get
            {
                if (!IsPrefab || !Engine.Attached) return "";
                return NativeText.Read(Id, Engine.Api->prefab_name_snapshot);
            }
        }
    }

    /// <summary>An entity in a data asset's JSON: a prefab reference "prefabs/&lt;name&gt;" (what the content converter writes for a prefab asset).</summary>
    public sealed class EntityJsonConverter : System.Text.Json.Serialization.JsonConverter<Entity>
    {
        public override Entity Read(ref System.Text.Json.Utf8JsonReader reader, Type typeToConvert, System.Text.Json.JsonSerializerOptions options)
        {
            if (reader.TokenType == System.Text.Json.JsonTokenType.Number) return new Entity(reader.GetUInt64());
            return reader.TokenType == System.Text.Json.JsonTokenType.String ? Entity.Prefab(reader.GetString() ?? "") : Entity.Null;
        }

        public override void Write(System.Text.Json.Utf8JsonWriter writer, Entity value, System.Text.Json.JsonSerializerOptions options)
        {
            if (value.IsPrefab) writer.WriteStringValue(value.PrefabName);
            else writer.WriteNumberValue(value.Id);
        }
    }

    public delegate ref Buffer<T> BufferItems<THolder, T>(ref THolder holder) where T : unmanaged;

    /// <summary>Changes recorded now and played back later in order (a system's ctx.Commands): create, instantiate, destroy, add, remove and set components.</summary>
    public unsafe readonly struct Commands
    {
        private readonly JageCommands* _c;
        private readonly World _world;
        private readonly bool _hasWorld;
        public Commands(JageCommands* c) { _c = c; _world = default; _hasWorld = false; }
        internal Commands(JageCommands* c, World world) { _c = c; _world = world; _hasWorld = true; }
        internal JageCommands* Handle => Checked;
        private JageCommands* Checked
        {
            [MethodImpl(MethodImplOptions.AggressiveInlining)]
            get
            {
                if (_hasWorld) _ = _world.Checked;
                return _c;
            }
        }

        /// <summary>An entity without components, made at playback.</summary>
        public Entity Create() => new(Engine.Api->cmd_create(Checked, null, 0));
        /// <summary>a copy of an entity of `world` made at playback, with its components as they are now (a prefab's marker left out)</summary>
        public Entity Instantiate(World world, Entity prefab) => new(Engine.Api->cmd_instantiate(Checked, world.Checked, prefab.Id));
        public Entity Create(ReadOnlySpan<ulong> types)
        {
            fixed (ulong* t = types) return new Entity(Engine.Api->cmd_create(Checked, t, (uint)types.Length));
        }
        public Entity Create<T1>() where T1 : unmanaged, IComponent { ulong* t = stackalloc ulong[] { T1.TypeHash }; return new Entity(Engine.Api->cmd_create(Checked, t, 1)); }
        public Entity Create<T1, T2>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent
        { ulong* t = stackalloc ulong[] { T1.TypeHash, T2.TypeHash }; return new Entity(Engine.Api->cmd_create(Checked, t, 2)); }
        /// <summary>Destroys the entity at playback.</summary>
        public void Destroy(Entity e) => Engine.Api->cmd_destroy(Checked, e.Id);
        /// <summary>Adds component T with its default value at playback.</summary>
        public void Add<T>(Entity e) where T : unmanaged, IComponent => Engine.Api->cmd_add(Checked, e.Id, T.TypeHash);
        /// <summary>add with a value: the add and the set play back in order</summary>
        public void Add<T>(Entity e, in T value) where T : unmanaged, IComponent
        {
            Add<T>(e);
            Set(e, value);
        }
        /// <summary>Removes component T at playback.</summary>
        public void Remove<T>(Entity e) where T : unmanaged, IComponent => Engine.Api->cmd_remove(Checked, e.Id, T.TypeHash);
        /// <summary>Sets the value of component T at playback.</summary>
        public void Set<T>(Entity e, in T value) where T : unmanaged, IComponent
        {
            fixed (T* v = &value) Engine.Api->cmd_set(Checked, e.Id, T.TypeHash, v, (uint)sizeof(T));
        }
        /// <summary>Enables or disables the entity at playback.</summary>
        public void SetEnabled(Entity e, bool enabled) => Engine.Api->cmd_set_enabled(Checked, e.Id, enabled ? 1 : 0);
        /// <summary>an enableable component's bit at playback, no structural change</summary>
        public void SetComponentEnabled<T>(Entity e, bool enabled) where T : unmanaged, IComponent, IEnableable => Engine.Api->cmd_set_component_enabled(Checked, e.Id, T.TypeHash, enabled ? 1 : 0);
        /// <summary>a structural change at playback: the entity moves to the archetype of the value</summary>
        public void SetShared<T>(Entity e, in T value) where T : unmanaged, ISharedComponent<T> => Engine.Api->cmd_set_shared(Checked, e.Id, T.TypeHash, T.Pack(value));
        public void RemoveShared<T>(Entity e) where T : unmanaged, ISharedComponent<T> => Engine.Api->cmd_remove_shared(Checked, e.Id, T.TypeHash);
        /// <summary>a value set at playback that code fills until then (a buffer component's items)</summary>
        public ref T SetInPlace<T>(Entity e) where T : unmanaged, IComponent
        {
            void* p = Engine.Api->cmd_set_in_place(Checked, e.Id, T.TypeHash);
            if (p == null) throw new InvalidOperationException($"{typeof(T).Name} holds no buffer: set it with Set");
            return ref *(T*)p;
        }
    }

    /// <summary>A chunk of a query: Count rows of entities of one archetype, with one column per component (an IChunkSystem's Execute gets one at a time).</summary>
    public unsafe readonly struct Chunk
    {
        private readonly JageChunk* _c;
        private readonly LoopGuard _loop;  // of a loop over a query; a system's Execute has none
        private readonly int _count;
        public Chunk(JageChunk* c) : this(c, default) { }
        internal Chunk(JageChunk* c, in LoopGuard loop) { _c = c; _loop = loop; _count = (int)Engine.Api->chunk_count(c); }
        private JageChunk* Live
        {
            [MethodImpl(MethodImplOptions.AggressiveInlining)]
            get { _loop.Check(); return _c; }
        }
        /// <summary>The number of rows.</summary>
        public int Count { get { _loop.Check(); return _count; } }
        /// <summary>The entity of each row.</summary>
        public ReadOnlySpan<Entity> Entities => new(Engine.Api->chunk_entities(Live), _count);
        /// <summary>write access stamps the column's change version</summary>
        public Span<T> Get<T>() where T : unmanaged, IComponent
        {
            void* column = Engine.Api->chunk_column(Live, T.TypeHash);
            return column != null ? new(column, _count) : default;
        }
        /// <summary>The column of component T for reading: no change version stamped.</summary>
        public ReadOnlySpan<T> Read<T>() where T : unmanaged, IComponent
        {
            void* column = Engine.Api->chunk_column_read(Live, T.TypeHash);
            return column != null ? new(column, _count) : default;
        }
        /// <summary>True when the chunk's archetype has component T.</summary>
        public bool Has<T>() where T : unmanaged, IComponent => Engine.Api->chunk_column_read(Live, T.TypeHash) != null;
        /// <summary>the row's entity is enabled and its enable bits meet the query's component conditions</summary>
        public bool IsEnabled(int row) => Engine.Api->chunk_enabled(Live, (uint)row) != 0;
        /// <summary>rows 64 * word to 64 * word + 63 that are the query's rows, as bits</summary>
        public ulong RowWord(int word) => Engine.Api->chunk_row_word(Live, (uint)word);
        /// <summary>the row's entity bit alone, whatever its component bits</summary>
        public bool IsEntityEnabled(int row) => Engine.Api->chunk_entity_enabled(Live, (uint)row) != 0;
        public bool IsComponentEnabled<T>(int row) where T : unmanaged, IComponent, IEnableable => Engine.Api->chunk_component_enabled(Live, (uint)row, T.TypeHash) != 0;
        /// <summary>in a system's chunk call: declare T a write; no structural change, the column's change version stamped</summary>
        public void SetComponentEnabled<T>(int row, bool enabled) where T : unmanaged, IComponent, IEnableable => Engine.Api->chunk_set_component_enabled(Live, (uint)row, T.TypeHash, enabled ? 1 : 0);
        public T GetShared<T>() where T : unmanaged, ISharedComponent<T> => T.Unpack(Engine.Api->chunk_shared_value(Live, T.TypeHash));
        public uint ChangeVersion<T>() where T : unmanaged, IComponent => Engine.Api->chunk_change_version(Live, T.TypeHash);
    }

    public unsafe struct QueryBuilder
    {
        private readonly World _world;
        private fixed ulong _all[16];
        private fixed ulong _none[8];
        private fixed ulong _any[8];
        private fixed ulong _off[8];
        private fixed ulong _present[8];
        private fixed ulong _sharedAny[4];
        private fixed ulong _sharedTypes[4];
        private fixed ulong _sharedValues[4];
        private int _allCount, _noneCount, _anyCount, _offCount, _presentCount, _sharedAnyCount, _sharedCount;
        private bool _disabled;

        internal QueryBuilder(World world) { _world = world; _allCount = _noneCount = _anyCount = _offCount = _presentCount = _sharedAnyCount = _sharedCount = 0; _disabled = false; }

        public QueryBuilder With<T>() where T : unmanaged, IComponent { if (_allCount == 16) throw new InvalidOperationException("a query takes 16 required types"); _all[_allCount++] = T.TypeHash; return this; }
        public QueryBuilder Without<T>() where T : unmanaged, IComponent { if (_noneCount == 8) throw new InvalidOperationException("a query takes 8 excluded types"); _none[_noneCount++] = T.TypeHash; return this; }
        public QueryBuilder Any<T>() where T : unmanaged, IComponent { if (_anyCount == 8) throw new InvalidOperationException("a query takes 8 any types"); _any[_anyCount++] = T.TypeHash; return this; }
        public QueryBuilder IncludeDisabled() { _disabled = true; return this; }
        /// <summary>present with its enable bit off</summary>
        public QueryBuilder WithDisabled<T>() where T : unmanaged, IComponent, IEnableable { if (_offCount == 8) throw new InvalidOperationException("a query takes 8 disabled types"); _off[_offCount++] = T.TypeHash; return this; }
        /// <summary>present whatever its enable bit</summary>
        public QueryBuilder WithPresent<T>() where T : unmanaged, IComponent { if (_presentCount == 8) throw new InvalidOperationException("a query takes 8 present types"); _present[_presentCount++] = T.TypeHash; return this; }
        /// <summary>the chunks whose shared value of T is exactly this one</summary>
        public QueryBuilder WithShared<T>(in T value) where T : unmanaged, ISharedComponent<T>
        {
            if (_sharedCount == 4) throw new InvalidOperationException("a query takes 4 shared values");
            _sharedTypes[_sharedCount] = T.TypeHash;
            _sharedValues[_sharedCount++] = T.Pack(value);
            return this;
        }
        /// <summary>the chunks that carry a shared value of T, any value</summary>
        public QueryBuilder WithSharedType<T>() where T : unmanaged, ISharedComponent<T> { if (_sharedAnyCount == 4) throw new InvalidOperationException("a query takes 4 shared types"); _sharedAny[_sharedAnyCount++] = T.TypeHash; return this; }
        /// <summary>component types by type hash (a list of types computed at run time)</summary>
        public QueryBuilder With(ulong typeHash) { if (_allCount == 16) throw new InvalidOperationException("a query takes 16 required types"); _all[_allCount++] = typeHash; return this; }
        public QueryBuilder Without(ulong typeHash) { if (_noneCount == 8) throw new InvalidOperationException("a query takes 8 excluded types"); _none[_noneCount++] = typeHash; return this; }
        public QueryBuilder Any(ulong typeHash) { if (_anyCount == 8) throw new InvalidOperationException("a query takes 8 any types"); _any[_anyCount++] = typeHash; return this; }
        public QueryBuilder With(ReadOnlySpan<ulong> typeHashes) { var b = this; foreach (var h in typeHashes) b = b.With(h); return b; }

        public Query Build()
        {
            fixed (ulong* all = _all) fixed (ulong* none = _none) fixed (ulong* any = _any) fixed (ulong* off = _off) fixed (ulong* present = _present)
            fixed (ulong* sharedAny = _sharedAny) fixed (ulong* sharedTypes = _sharedTypes) fixed (ulong* sharedValues = _sharedValues)
            {
                var d = new JageQueryDesc { all = all, none = none, any = any, all_count = (uint)_allCount, none_count = (uint)_noneCount, any_count = (uint)_anyCount, include_disabled = _disabled ? 1u : 0u };
                if (_offCount + _presentCount + _sharedAnyCount + _sharedCount == 0) return new Query(Engine.Api->query_create(_world.Checked, &d), _world);
                var f = new JageQueryFilter
                {
                    disabled = off, present = present, shared_any = sharedAny, shared_types = sharedTypes, shared_values = sharedValues,
                    disabled_count = (uint)_offCount, present_count = (uint)_presentCount, shared_any_count = (uint)_sharedAnyCount, shared_count = (uint)_sharedCount,
                };
                return new Query(Engine.Api->query_create_filtered(_world.Checked, &d, &f), _world);
            }
        }
    }

    /// <summary>What a loop over a query knows of its rows: every step compares the world's count of row changes with the one it started at.</summary>
    internal unsafe struct LoopGuard
    {
        private readonly JageQuery* _q;
        private readonly ulong* _slot;  // the world's live id and behind it its count of row changes
        private readonly ulong _world;
        private ulong _known;

        internal LoopGuard(JageQuery* q, World world)
        {
            _q = q;
            _slot = world.LiveSlot;
            _world = world.Id;
            _known = _slot != null ? _slot[1] : 0;
        }

        /// <summary>The loop goes on: throws when rows of its query came or went, any other change of the world is known from now on.</summary>
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal void Step() { if (_slot != null && _slot[1] != _known) _known = Look(); }

        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        internal readonly void Check() { if (_slot != null && _slot[1] != _known) _ = Look(); }

        /// <summary>A loop begins with the rows as they are now, not as they were when the query was asked for them.</summary>
        internal void Start(ref uint chunks)
        {
            if (_slot == null || _slot[1] == _known) return;
            _known = _slot[1];
            chunks = Engine.Api->query_chunk_count(_q);
        }

        internal readonly JageChunk* ChunkAt(uint i)
        {
            var c = Engine.Api->query_chunk(_q, i);
            if (c == null) Gone();
            return c;
        }

        [MethodImpl(MethodImplOptions.NoInlining)]
        private readonly ulong Look()
        {
            if (Volatile.Read(ref *_slot) != _world) World.WorldDestroyed();
            ulong now = _slot[1];
            uint length = Engine.Api->query_rows_changed(_q, _known, null, 0);
            if (length != 0) Moved(length);
            return now;
        }

        [System.Diagnostics.CodeAnalysis.DoesNotReturn]
        private readonly void Moved(uint length)
        {
            var text = new byte[length];
            fixed (byte* t = text) length = Math.Min(length, Engine.Api->query_rows_changed(_q, _known, t, length));
            string running = Dispatch.RunningName;
            throw new InvalidOperationException(System.Text.Encoding.UTF8.GetString(text, 0, (int)length) + (running.Length == 0 ? "" : " in " + running) +
                " while a loop over a query that holds those rows still ran. Record the change with ctx.Commands (World.Commands outside a system), or collect first: " +
                "loop over Query.CollectEntities and change those entities.");
        }

        [System.Diagnostics.CodeAnalysis.DoesNotReturn, MethodImpl(MethodImplOptions.NoInlining)]
        private static void Gone() => throw new InvalidOperationException("the query of this loop was disposed or its shared filter was set while the loop still ran: do either after the loop");
    }

    /// <summary>A cached query: build it once (OnCreate or a field) and Dispose it with its owner.</summary>
    public unsafe struct Query : IDisposable
    {
        private JageQuery* _q;
        private readonly World _world;
        internal Query(JageQuery* q, World world) { _q = q; _world = world; }
        private JageQuery* Checked
        {
            [MethodImpl(MethodImplOptions.AggressiveInlining)]
            get
            {
                _ = _world.Checked;
                if (_q == null) Disposed();
                return _q;
            }
        }
        [System.Diagnostics.CodeAnalysis.DoesNotReturn, MethodImpl(MethodImplOptions.NoInlining)]
        private static void Disposed() => throw new ObjectDisposedException(nameof(Query));
        public bool IsCreated => _q != null && _world.IsValid;
        public World World => _world;
        public long EntityCount => (long)Engine.Api->query_entity_count(Checked);
        public bool IsEmpty => Engine.Api->query_any(Checked) == 0;
        public bool Any => Engine.Api->query_any(Checked) != 0;
        /// <summary>The chunks that hold rows, for a loop. A component added or removed, an entity made or destroyed among them inside the loop throws at the loop's next step:
        /// record it in the command buffer, or loop over CollectEntities.</summary>
        public ChunkEnumerable Chunks => new(Checked, _world);

        /// <summary>the chunks whose shared value of T is this one from now on (the archetypes matched again)</summary>
        public void SetSharedFilter<T>(in T value) where T : unmanaged, ISharedComponent<T>
        {
            ulong type = T.TypeHash, packed = T.Pack(value);
            Engine.Api->query_set_shared_filter(Checked, &type, &packed, 1);
        }
        /// <summary>main thread, between steps: the entity bit of every row the query holds</summary>
        public void SetEnabled(bool enabled)
        {
            Engine.Api->query_set_enabled(Checked, enabled ? 1 : 0);
            Behaviours.Refresh(_world);
        }
        /// <summary>main thread, between steps: T's bit on every row the query holds; the rows that carry it</summary>
        public long SetComponentEnabled<T>(bool enabled) where T : unmanaged, IComponent, IEnableable => (long)Engine.Api->query_set_component_enabled(Checked, T.TypeHash, enabled ? 1 : 0);
        /// <summary>main thread, between steps: destroys every row the query holds; the count</summary>
        public long DestroyEntities() => (long)Engine.Api->query_destroy_entities(Checked);

        public Entity Single()
        {
            if (EntityCount == 1 && TryFirstRow(out var e)) return e;
            throw new InvalidOperationException("the query does not match exactly one entity");
        }

        /// <summary>the first matching entity in chunk order, a disabled one (a prefab) only when the query includes them; throws when none matches</summary>
        public Entity First()
        {
            if (TryFirstRow(out var e)) return e;
            throw new InvalidOperationException("the query matches no entity");
        }

        private bool TryFirstRow(out Entity e)
        {
            foreach (var c in Chunks)
                for (int w = 0; w * 64 < c.Count; w++)
                {
                    ulong rows = c.RowWord(w);
                    if (rows != 0) { e = c.Entities[w * 64 + System.Numerics.BitOperations.TrailingZeroCount(rows)]; return true; }
                }
            e = Entity.Null;
            return false;
        }

        public bool TryGetSingleEntity(out Entity e)
        {
            e = Entity.Null;
            if (EntityCount != 1) return false;
            e = Single();
            return true;
        }

        public bool TryGetSingle<T>(out T value) where T : unmanaged, IComponent
        {
            value = default;
            if (!TryGetSingleEntity(out var e)) return false;
            return World.TryGet(e, out value);
        }

        /// <summary>every matching entity, in chunk order; a disabled row (a prefab) only when the query includes them, as EntityCount counts</summary>
        public Jage.Collections.NativeArray<Entity> CollectEntities(Jage.Collections.Allocator allocator)
        {
            var all = new Jage.Collections.NativeArray<Entity>((int)EntityCount, allocator, false);
            bool every = all.Length == RowCount();
            int n = 0;
            foreach (var c in Chunks)
            {
                if (every) c.Entities.CopyTo(all.AsSpan().Slice(n));
                else for (int i = 0; i < c.Count; i++) if ((c.RowWord(i >> 6) >> (i & 63) & 1) != 0) all[n++] = c.Entities[i];
                if (every) n += c.Count;
            }
            return all;
        }

        private long RowCount()
        {
            long rows = 0;
            foreach (var c in Chunks) rows += c.Count;
            return rows;
        }

        public Jage.Collections.NativeArray<T> CollectComponents<T>(Jage.Collections.Allocator allocator) where T : unmanaged, IComponent
        {
            var all = new Jage.Collections.NativeArray<T>((int)EntityCount, allocator, false);
            bool every = all.Length == RowCount();
            int n = 0;
            foreach (var c in Chunks)
            {
                if (every) c.Read<T>().CopyTo(all.AsSpan().Slice(n));
                else for (int i = 0; i < c.Count; i++) if ((c.RowWord(i >> 6) >> (i & 63) & 1) != 0) all[n++] = c.Read<T>()[i];
                if (every) n += c.Count;
            }
            return all;
        }

        /// <summary>a disabled row (a prefab, a hidden subtree) is left out unless the query includes disabled entities, a row whose enable bits miss the query always</summary>
        public RowEnumerable<T1> Rows<T1>() where T1 : unmanaged, IComponent => new(Checked, _world);
        public RowEnumerable<T1, T2> Rows<T1, T2>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent => new(Checked, _world);
        public RowEnumerable<T1, T2, T3> Rows<T1, T2, T3>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent => new(Checked, _world);

        public void Dispose()
        {
            if (_q != null) Engine.Api->query_destroy(_q);
            _q = null;
        }

        public readonly struct ChunkEnumerable
        {
            private readonly JageQuery* _q;
            private readonly World _world;
            internal ChunkEnumerable(JageQuery* q, World world) { _q = q; _world = world; }
            public ChunkEnumerator GetEnumerator() => new(_q, _world);
        }

        public struct ChunkEnumerator
        {
            private LoopGuard _loop;
            private readonly uint _n;
            private uint _i;
            internal ChunkEnumerator(JageQuery* q, World world) { _loop = new LoopGuard(q, world); _n = Engine.Api->query_chunk_count(q); _i = uint.MaxValue; }
            public bool MoveNext()
            {
                _loop.Step();
                return ++_i < _n;
            }
            public Chunk Current => new(_loop.ChunkAt(_i), _loop);
        }
    }

    public ref struct Row<T1> where T1 : unmanaged
    {
        public Entity Entity;
        public ref T1 Item1;
    }
    public ref struct Row<T1, T2> where T1 : unmanaged where T2 : unmanaged
    {
        public Entity Entity;
        public ref T1 Item1;
        public ref T2 Item2;
    }
    public ref struct Row<T1, T2, T3> where T1 : unmanaged where T2 : unmanaged where T3 : unmanaged
    {
        public Entity Entity;
        public ref T1 Item1;
        public ref T2 Item2;
        public ref T3 Item3;
    }

    /// <summary>Row by row over a query's chunks, the enabled rows unless the query includes disabled ones; every column is taken for writing.</summary>
    public unsafe ref struct RowEnumerable<T1> where T1 : unmanaged, IComponent
    {
        private LoopGuard _loop;
        private ulong _word;
        private bool _yielded;
        private uint _chunk, _chunks;
        private int _row, _count;
        private JageChunk* _ch;
        private T1* _c1;
        private ulong* _e;
        internal RowEnumerable(JageQuery* q, World world) { _loop = new LoopGuard(q, world); _word = 0; _yielded = false; _ch = null; _chunks = Engine.Api->query_chunk_count(q); _chunk = uint.MaxValue; _row = _count = 0; _c1 = null; _e = null; }
        public RowEnumerable<T1> GetEnumerator()
        {
            var e = this;
            e._loop.Start(ref e._chunks);
            return e;
        }
        public bool MoveNext()
        {
            _loop.Step();
            while (true)
            {
                while (++_row >= _count)
                {
                    if (++_chunk >= _chunks) return false;
                    var c = _loop.ChunkAt(_chunk);
                    _ch = c;
                    _count = (int)Engine.Api->chunk_count(c);
                    _e = Engine.Api->chunk_entities(c);
                    _c1 = (T1*)Engine.Api->chunk_column(c, T1.TypeHash);
                    _row = -1;
                }
                // read again after a yielded row: its body may have toggled a later row of the word
                if ((_row & 63) == 0 || _yielded) { _word = Engine.Api->chunk_row_word(_ch, (uint)(_row >> 6)); _yielded = false; }
                if ((_word >> (_row & 63) & 1) != 0) { _yielded = true; return true; }
            }
        }
        public Row<T1> Current => new() { Entity = new Entity(_e[_row]), Item1 = ref _c1[_row] };
    }

    public unsafe ref struct RowEnumerable<T1, T2> where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent
    {
        private LoopGuard _loop;
        private ulong _word;
        private bool _yielded;
        private uint _chunk, _chunks;
        private int _row, _count;
        private JageChunk* _ch;
        private T1* _c1;
        private T2* _c2;
        private ulong* _e;
        internal RowEnumerable(JageQuery* q, World world) { _loop = new LoopGuard(q, world); _word = 0; _yielded = false; _ch = null; _chunks = Engine.Api->query_chunk_count(q); _chunk = uint.MaxValue; _row = _count = 0; _c1 = null; _c2 = null; _e = null; }
        public RowEnumerable<T1, T2> GetEnumerator()
        {
            var e = this;
            e._loop.Start(ref e._chunks);
            return e;
        }
        public bool MoveNext()
        {
            _loop.Step();
            while (true)
            {
                while (++_row >= _count)
                {
                    if (++_chunk >= _chunks) return false;
                    var c = _loop.ChunkAt(_chunk);
                    _ch = c;
                    _count = (int)Engine.Api->chunk_count(c);
                    _e = Engine.Api->chunk_entities(c);
                    _c1 = (T1*)Engine.Api->chunk_column(c, T1.TypeHash);
                    _c2 = (T2*)Engine.Api->chunk_column(c, T2.TypeHash);
                    _row = -1;
                }
                // read again after a yielded row: its body may have toggled a later row of the word
                if ((_row & 63) == 0 || _yielded) { _word = Engine.Api->chunk_row_word(_ch, (uint)(_row >> 6)); _yielded = false; }
                if ((_word >> (_row & 63) & 1) != 0) { _yielded = true; return true; }
            }
        }
        public Row<T1, T2> Current => new() { Entity = new Entity(_e[_row]), Item1 = ref _c1[_row], Item2 = ref _c2[_row] };
    }

    public unsafe ref struct RowEnumerable<T1, T2, T3> where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent
    {
        private LoopGuard _loop;
        private ulong _word;
        private bool _yielded;
        private uint _chunk, _chunks;
        private int _row, _count;
        private JageChunk* _ch;
        private T1* _c1;
        private T2* _c2;
        private T3* _c3;
        private ulong* _e;
        internal RowEnumerable(JageQuery* q, World world) { _loop = new LoopGuard(q, world); _word = 0; _yielded = false; _ch = null; _chunks = Engine.Api->query_chunk_count(q); _chunk = uint.MaxValue; _row = _count = 0; _c1 = null; _c2 = null; _c3 = null; _e = null; }
        public RowEnumerable<T1, T2, T3> GetEnumerator()
        {
            var e = this;
            e._loop.Start(ref e._chunks);
            return e;
        }
        public bool MoveNext()
        {
            _loop.Step();
            while (true)
            {
                while (++_row >= _count)
                {
                    if (++_chunk >= _chunks) return false;
                    var c = _loop.ChunkAt(_chunk);
                    _ch = c;
                    _count = (int)Engine.Api->chunk_count(c);
                    _e = Engine.Api->chunk_entities(c);
                    _c1 = (T1*)Engine.Api->chunk_column(c, T1.TypeHash);
                    _c2 = (T2*)Engine.Api->chunk_column(c, T2.TypeHash);
                    _c3 = (T3*)Engine.Api->chunk_column(c, T3.TypeHash);
                    _row = -1;
                }
                // read again after a yielded row: its body may have toggled a later row of the word
                if ((_row & 63) == 0 || _yielded) { _word = Engine.Api->chunk_row_word(_ch, (uint)(_row >> 6)); _yielded = false; }
                if ((_word >> (_row & 63) & 1) != 0) { _yielded = true; return true; }
            }
        }
        public Row<T1, T2, T3> Current => new() { Entity = new Entity(_e[_row]), Item1 = ref _c1[_row], Item2 = ref _c2[_row], Item3 = ref _c3[_row] };
    }

    /// <summary>A world of entities and their components (chapter 06): entities are made, read and changed through it, systems run on it, World.Default is the game's.</summary>
    public unsafe readonly partial struct World : IEquatable<World>, IDisposable
    {
        /// <summary>a world this code created: `using` destroys it</summary>
        public void Dispose() => DestroyWorld();
        private readonly JageWorld* _w;
        private readonly ulong _id;
        private readonly ulong* _liveSlot;
        public World(JageWorld* w)
        {
            _w = w;
            if (w != null && Engine.Attached)
            {
                ulong id = 0;
                ulong* slot = Engine.Api->world_live_slot(w, &id);
                if (slot != null && id != 0)
                {
                    _liveSlot = slot;
                    _id = id;
                    return;
                }
                _liveSlot = null;
                _id = 1;
                return;
            }
            _liveSlot = null;
            _id = 0;
        }
        public JageWorld* Handle => _w;
        internal ulong Id => _id;
        internal ulong* LiveSlot => _liveSlot;
        public bool IsValid => _w != null && (_liveSlot != null ? Volatile.Read(ref *_liveSlot) == _id : _id == 0);
        /// <summary>the running test's world inside a test, else the world the host entered the game with, else default (manual 22, "The default world")</summary>
        public static World Default
        {
            get => !Hosting.InspectorCalls.InCondition ? WorldSims.Default
                : throw new InvalidOperationException("an inspector condition reads only its own value: no World, no Engine, no statics (manual 14, \"Inspector attributes\")");
            set => WorldSims.Override(value);
        }
        // what every entry passes to the engine: a null or destroyed World throws instead of dereferencing freed memory
        internal JageWorld* Checked
        {
            [MethodImpl(MethodImplOptions.AggressiveInlining)]
            get
            {
                if (_w == null) NoWorld();
                if (_liveSlot != null ? Volatile.Read(ref *_liveSlot) != _id : _id != 0) WorldDestroyed();
                return _w;
            }
        }

        public Entity Create(ReadOnlySpan<ulong> types)
        {
            Direct("Create");
            fixed (ulong* t = types) return new Entity(Engine.Api->entity_create(Checked, t, (uint)types.Length));
        }
        public Entity Create() { Direct("Create"); return new(Engine.Api->entity_create(Checked, null, 0)); }
        public Entity Create<T1>() where T1 : unmanaged, IComponent { Direct("Create", typeof(T1)); ulong* t = stackalloc ulong[] { T1.TypeHash }; return new(Engine.Api->entity_create(Checked, t, 1)); }
        public Entity Create<T1, T2>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent
        { Direct("Create", typeof(T1)); ulong* t = stackalloc ulong[] { T1.TypeHash, T2.TypeHash }; return new(Engine.Api->entity_create(Checked, t, 2)); }
        public Entity Create<T1, T2, T3>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent
        { Direct("Create", typeof(T1)); ulong* t = stackalloc ulong[] { T1.TypeHash, T2.TypeHash, T3.TypeHash }; return new(Engine.Api->entity_create(Checked, t, 3)); }
        public Entity Create<T1, T2, T3, T4>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent where T4 : unmanaged, IComponent
        { Direct("Create", typeof(T1)); ulong* t = stackalloc ulong[] { T1.TypeHash, T2.TypeHash, T3.TypeHash, T4.TypeHash }; return new(Engine.Api->entity_create(Checked, t, 4)); }
        public Entity Create<T1, T2, T3, T4, T5>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent where T4 : unmanaged, IComponent where T5 : unmanaged, IComponent
        { Direct("Create", typeof(T1)); ulong* t = stackalloc ulong[] { T1.TypeHash, T2.TypeHash, T3.TypeHash, T4.TypeHash, T5.TypeHash }; return new(Engine.Api->entity_create(Checked, t, 5)); }

        public void Destroy(Entity e) { Direct("Destroy"); Engine.Api->entity_destroy(Checked, e.Id); }
        public void DestroySubtree(Entity e) { Direct("DestroySubtree"); Engine.Api->entity_destroy_subtree(Checked, e.Id); }
        public bool Exists(Entity e) => Engine.Api->entity_alive(Checked, e.Id) != 0;
        public Entity Instantiate(Entity prefab) { Direct("Instantiate"); return new(Engine.Api->entity_instantiate(Checked, prefab.Id)); }
        /// <summary>Changes this entity only. Its behaviours get OnEnable or OnDisable at once. Children keep their own state and can still draw. The saved Enabled field applies to the subtree at scene or prefab creation. To hide a group, save the enabled members, disable them and restore only those members (manual 11).</summary>
        public void SetEnabled(Entity e, bool enabled)
        {
            Engine.Api->entity_set_enabled(Checked, e.Id, enabled ? 1 : 0);
            Behaviours.Refresh(this, e);
        }
        /// <summary>Reads this entity's enable bit independently of its parent.</summary>
        public bool IsEnabled(Entity e) => Engine.Api->entity_enabled(Checked, e.Id) != 0;
        /// <summary>Presentation-only: true once the entity's prefab meshes and materials have committed (always true with synchronous loading, can be false with --async-loads).</summary>
        public bool IsVisualReady(Entity e) => Engine.Api->entity_visual_ready(Checked, e.Id) != 0;
        /// <summary>an enableable component's bit: no structural change, the column's change version stamped</summary>
        public void SetComponentEnabled<T>(Entity e, bool enabled) where T : unmanaged, IComponent, IEnableable => Engine.Api->entity_set_component_enabled(Checked, e.Id, T.TypeHash, enabled ? 1 : 0);
        public bool IsComponentEnabled<T>(Entity e) where T : unmanaged, IComponent, IEnableable => Engine.Api->entity_component_enabled(Checked, e.Id, T.TypeHash) != 0;
        /// <summary>a structural change: the entity moves to the archetype of the value</summary>
        public void SetShared<T>(Entity e, in T value) where T : unmanaged, ISharedComponent<T> { Direct("SetShared", typeof(T)); Engine.Api->entity_set_shared(Checked, e.Id, T.TypeHash, T.Pack(value)); }
        public void RemoveShared<T>(Entity e) where T : unmanaged, ISharedComponent<T> { Direct("RemoveShared", typeof(T)); Engine.Api->entity_remove_shared(Checked, e.Id, T.TypeHash); }
        public bool HasShared<T>(Entity e) where T : unmanaged, ISharedComponent<T> => Engine.Api->entity_shared_value(Checked, e.Id, T.TypeHash, null) != 0;
        public bool TryGetShared<T>(Entity e, out T value) where T : unmanaged, ISharedComponent<T>
        {
            ulong v = 0;
            bool has = Engine.Api->entity_shared_value(Checked, e.Id, T.TypeHash, &v) != 0;
            value = has ? T.Unpack(v) : default;
            return has;
        }
        public T GetShared<T>(Entity e) where T : unmanaged, ISharedComponent<T>
        {
            if (!TryGetShared(e, out T value)) throw new InvalidOperationException($"{e} carries no {typeof(T).Name}");
            return value;
        }
        public int ComponentTypes(Entity e, Span<ulong> types)
        {
            fixed (ulong* t = types) return (int)Engine.Api->entity_types(Checked, e.Id, t, (uint)types.Length);
        }

        public bool Has<T>(Entity e) where T : unmanaged, IComponent => Engine.Api->component_has(Checked, e.Id, T.TypeHash) != 0;
        /// <summary>A structural change, as are Remove, Create, Destroy, Instantiate, SetShared and SetParent. Inside a loop over a query that holds such an entity, record it
        /// through Commands: the loop throws at its next step otherwise (manual 22, "Changes inside a loop").</summary>
        public void Add<T>(Entity e) where T : unmanaged, IComponent { Direct("Add", typeof(T)); Engine.Api->component_add(Checked, e.Id, T.TypeHash); }
        public void Remove<T>(Entity e) where T : unmanaged, IComponent { Direct("Remove", typeof(T)); Engine.Api->component_remove(Checked, e.Id, T.TypeHash); }
        /// <summary>by type hash: a component type chosen at run time</summary>
        public bool Has(Entity e, ulong typeHash) => Engine.Api->component_has(Checked, e.Id, typeHash) != 0;
        public void Add(Entity e, ulong typeHash) { Direct("Add"); Engine.Api->component_add(Checked, e.Id, typeHash); }
        public void Remove(Entity e, ulong typeHash) { Direct("Remove"); Engine.Api->component_remove(Checked, e.Id, typeHash); }
        // a job of this world's systems reads rows other workers walk: no change of them there
        [MethodImpl(MethodImplOptions.AggressiveInlining)]
        private void Direct(string call, Type? type = null) { if (_id != 0 && Dispatch.JobWorld == _id) Dispatch.RefuseInJob(call, type); }

        /// <summary>write access, stamps the change version; throws when the entity lacks the component</summary>
        public ref T Get<T>(Entity e) where T : unmanaged, IComponent
        {
            void* p = Engine.Api->component_get(Checked, e.Id, T.TypeHash);
            if (p == null) Missing<T>(e);
            return ref *(T*)p;
        }
        public ref readonly T Read<T>(Entity e) where T : unmanaged, IComponent
        {
            void* p = Engine.Api->component_read(Checked, e.Id, T.TypeHash);
            if (p == null) Missing<T>(e);
            return ref *(T*)p;
        }
        public bool TryGet<T>(Entity e, out T value) where T : unmanaged, IComponent
        {
            void* p = Engine.Api->component_read(Checked, e.Id, T.TypeHash);
            value = p != null ? *(T*)p : default;
            return p != null;
        }
        /// <summary>writes the component; one the entity lacks is added first, a structural change</summary>
        public void Set<T>(Entity e, in T value) where T : unmanaged, IComponent
        {
            if (_id != 0 && Dispatch.JobWorld == _id && !Has<T>(e)) Dispatch.RefuseInJob("Set", typeof(T));
            fixed (T* v = &value)
                if (Engine.Api->component_set(Checked, e.Id, T.TypeHash, v, (uint)sizeof(T)) == 0) Missing<T>(e);
        }

        /// <summary>adds the component (if missing) and sets its value</summary>
        public void Add<T>(Entity e, in T value) where T : unmanaged, IComponent
        {
            if (!Has<T>(e)) Add<T>(e);
            Set(e, value);
        }

        /// <summary>the component by reference, added with its default value when missing</summary>
        public ref T GetOrAdd<T>(Entity e) where T : unmanaged, IComponent
        {
            if (!Has<T>(e)) Add<T>(e);
            return ref Get<T>(e);
        }

        public bool TryGetSingletonRef<T>(out ComponentRef<T> value) where T : unmanaged, IComponent
        {
            value = default;
            if (!TryGetSingletonEntity<T>(out var e)) return false;
            value = new ComponentRef<T>(ref Get<T>(e), _liveSlot, _id);
            return true;
        }

        public Entity GetSingletonEntity<T>() where T : unmanaged, IComponent
        {
            ulong id = Engine.Api->singleton(Checked, T.TypeHash);
            if (id == 0) throw new InvalidOperationException($"not exactly one entity with {typeof(T).Name}");
            return new Entity(id);
        }
        public bool TryGetSingletonEntity<T>(out Entity e) where T : unmanaged, IComponent { e = new Entity(Engine.Api->singleton(Checked, T.TypeHash)); return !e.IsNull; }
        /// <summary>the items of a singleton buffer component, through the holder's buffer field</summary>
        public bool TryGetSingletonBuffer<THolder, T>(out BufferRef<T> buffer, [CalledInline] BufferItems<THolder, T> items) where THolder : unmanaged, IComponent where T : unmanaged
        {
            buffer = default;
            if (!TryGetSingletonEntity<THolder>(out var e)) return false;
            buffer = new BufferRef<T>(ref items(ref Get<THolder>(e)), _liveSlot, _id);
            return true;
        }
        public bool HasSingleton<T>() where T : unmanaged, IComponent => Engine.Api->singleton(Checked, T.TypeHash) != 0;
        public T GetSingleton<T>() where T : unmanaged, IComponent => Read<T>(GetSingletonEntity<T>());
        public ref T GetSingletonRW<T>() where T : unmanaged, IComponent => ref Get<T>(GetSingletonEntity<T>());
        public bool TryGetSingleton<T>(out T value) where T : unmanaged, IComponent
        {
            ulong id = Engine.Api->singleton(Checked, T.TypeHash);
            if (id == 0) { value = default; return false; }
            return TryGet(new Entity(id), out value);
        }
        public void SetSingleton<T>(in T value) where T : unmanaged, IComponent => Set(GetSingletonEntity<T>(), value);

        public bool SetParent(Entity child, Entity parent) { Direct("SetParent"); return Engine.Api->hierarchy_set_parent(Checked, child.Id, parent.Id) != 0; }
        public Entity GetParent(Entity e) => new(Engine.Api->hierarchy_parent(Checked, e.Id));
        public ReadOnlySpan<Entity> GetChildren(Entity e)
        {
            ulong* p = null;
            uint n = Engine.Api->hierarchy_children(Checked, e.Id, &p);
            return new ReadOnlySpan<Entity>(p, (int)n);
        }
        public int GetDepth(Entity e) => (int)Engine.Api->hierarchy_depth(Checked, e.Id);

        /// <summary>the elements of an engine component's Buffer field (inline or on the heap)</summary>
        public Span<T> GetBuffer<T>(Entity e, FieldRef field) where T : unmanaged
        {
            void* c = Engine.Api->component_get(Checked, e.Id, field.Type);
            void* data = null;
            uint n = Engine.Api->buffer_data(c, field.Type, field.Field, &data);
            return new Span<T>(data, (int)n);
        }
        public Span<T> ResizeBuffer<T>(Entity e, FieldRef field, int count) where T : unmanaged
        {
            void* c = Engine.Api->component_get(Checked, e.Id, field.Type);
            void* data = Engine.Api->buffer_resize(c, field.Type, field.Field, (uint)count);
            return new Span<T>(data, data == null ? 0 : count);
        }

        public long EntityCount => (long)Engine.Api->world_entity_count(Checked);
        public uint Tick => Engine.Api->world_tick(Checked);
        public ulong Hash => Engine.Api->world_hash(Checked);
        public Commands Commands => new(Engine.Api->world_commands(Checked), this);
        public void Playback() { Direct("Playback"); Engine.Api->world_playback(Checked); }
        public QueryBuilder Query() => new(this);
        public Query Query<T1>() where T1 : unmanaged, IComponent => Query().With<T1>().Build();
        public Query Query<T1, T2>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent => Query().With<T1>().With<T2>().Build();
        public Query Query<T1, T2, T3>() where T1 : unmanaged, IComponent where T2 : unmanaged, IComponent where T3 : unmanaged, IComponent => Query().With<T1>().With<T2>().With<T3>().Build();

        public bool WriteSnapshot(string path) { Span<byte> b = stackalloc byte[1024]; return Engine.Api->world_snapshot_write(Checked, Text.Utf8Z(path, b)) != 0; }
        public bool ReadSnapshot(string path) { Span<byte> b = stackalloc byte[1024]; return Engine.Api->world_snapshot_read(Checked, Text.Utf8Z(path, b)) != 0; }

        public static World CreateWorld() => new(Engine.Api->world_create());
        public void DestroyWorld()
        {
            if (!IsValid) return;
            WorldSims.Destroyed(this);
            Scenes.Forget(this);
            Physics.ForgetWorld(this);
            Csg.ForgetWorld(this);
            Jage.Tweens.Tweens.ForgetWorld(this);
            Engine.Api->world_destroy(Checked);
        }

        public bool Equals(World o) => _w == o._w && _id == o._id;
        public static bool operator ==(World a, World b) => a._w == b._w && a._id == b._id;
        public static bool operator !=(World a, World b) => !(a == b);
        public override bool Equals(object? o) => o is World w && Equals(w);
        public override int GetHashCode() => HashCode.Combine((nint)_w, _id);

        [MethodImpl(MethodImplOptions.NoInlining)]
        private static void Missing<T>(Entity e) => throw new InvalidOperationException($"{e} has no {typeof(T).Name}");

        [System.Diagnostics.CodeAnalysis.DoesNotReturn, MethodImpl(MethodImplOptions.NoInlining)]
        private static void NoWorld() => throw new InvalidOperationException(ToolRun.NoWorld("this World holds no world: World.Default is set while a game or a test runs, a default(World) never is"));

        [System.Diagnostics.CodeAnalysis.DoesNotReturn, MethodImpl(MethodImplOptions.NoInlining)]
        internal static void WorldDestroyed() => throw new InvalidOperationException("the world was destroyed");
    }
}
