#include <nanobind/ndarray.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/tuple.h>

#include <algorithm>
#include <unordered_map>

#include "jage/ecs/snapshot.hpp"
#include "snapshot.hpp"
#include "state.hpp"

namespace jage::python {


void WorldState::close() {
    if (closed) return;
    boundary("the world was closed");
    for (const auto& fn : on_close) fn();
    on_close.clear();
    closed.store(true, std::memory_order_release);
    scenario.reset();
    sim.reset();
    world.reset();
}

WorldPtr new_world_state() {
    auto s = std::make_shared<WorldState>();
    s->world = std::make_unique<ecs::World>();
    return s;
}

bool ViewToken::valid() const noexcept {
    const WorldPtr s = state.lock();
    return s != nullptr && !s->closed.load(std::memory_order_acquire) && s->epoch.load(std::memory_order_acquire) == epoch;
}

std::string ViewToken::reason() const {
    const WorldPtr s = state.lock();
    if (s == nullptr) return "jage: the view's world was destroyed (its last World or Simulation object is gone)";
    if (s->closed) return "jage: the view's world was closed";
    if (s->epoch != epoch) return "jage: the view is stale: " + s->last_reason() + " after it was taken (views live until the next step boundary)";
    return {};
}

void ViewToken::check() const {
    if (!valid()) raise_stale(reason());
}

namespace {

nb::object g_factory;

int pin_getbuffer(PyObject* self, Py_buffer* view, int flags) {
    Pin* p = nb::inst_ptr<Pin>(nb::handle(self));
    if (p == nullptr || !p->token.valid()) {
        PyErr_SetString(PyExc_BufferError, p == nullptr ? "jage: no pinned memory" : p->token.reason().c_str());
        view->obj = nullptr;
        return -1;
    }
    return PyBuffer_FillInfo(view, self, const_cast<std::uint8_t*>(p->base), static_cast<Py_ssize_t>(p->bytes), p->writable ? 0 : 1, flags);
}
PyType_Slot g_pin_slots[] = {{Py_bf_getbuffer, reinterpret_cast<void*>(&pin_getbuffer)}, {0, nullptr}};

std::unordered_map<std::uint64_t, nb::object>& dtype_cache() {
    static std::unordered_map<std::uint64_t, nb::object> c;
    return c;
}

nb::object& np_dtype_slot() {
    static nb::object ctor;
    return ctor;
}
nb::object& np_dtype_ctor() {
    nb::object& ctor = np_dtype_slot();
    if (!ctor.is_valid()) ctor = nb::module_::import_("numpy").attr("dtype");
    return ctor;
}
std::unordered_map<std::string, nb::object>& text_dtype_cache() {
    static std::unordered_map<std::string, nb::object> c;
    return c;
}
nb::object text_dtype(const std::string& fmt) {
    auto& cache = text_dtype_cache();
    if (const auto it = cache.find(fmt); it != cache.end()) return it->second;
    nb::object d = np_dtype_ctor()(fmt);
    cache[fmt] = d;
    return d;
}

// The NumPy form of one field (without the fixed-array count); nullptr for a buffer.
nb::object field_dtype(const schema::Field& f, schema::Kind kind, std::uint32_t size) {
    using schema::Kind;
    auto vec = [](std::initializer_list<const char*> names, const char* fmt) {
        std::string key = std::string("vec:") + fmt;
        for (const char* n : names) key += n;
        auto& cache = text_dtype_cache();
        if (const auto it = cache.find(key); it != cache.end()) return it->second;
        nb::list l;
        for (const char* n : names) l.append(nb::make_tuple(nb::str(n), nb::str(fmt)));
        nb::object d = np_dtype_ctor()(l);
        cache[key] = d;
        return d;
    };
    switch (kind) {
        case Kind::Bool: return text_dtype("?");
        case Kind::I8: return text_dtype("i1");
        case Kind::I16: return text_dtype("<i2");
        case Kind::I32: return text_dtype("<i4");
        case Kind::I64: return text_dtype("<i8");
        case Kind::U8: return text_dtype("u1");
        case Kind::U16: return text_dtype("<u2");
        case Kind::U32: return text_dtype("<u4");
        case Kind::U64: case Kind::StringId: case Kind::EntityRef: case Kind::AssetRef: case Kind::LocalizedString: case Kind::LocalizedAsset: return text_dtype("<u8");
        case Kind::F32: return text_dtype("<f4");
        case Kind::F64: return text_dtype("<f8");
        case Kind::Vec2: return vec({"x", "y"}, "<f4");
        case Kind::Vec3: return vec({"x", "y", "z"}, "<f4");
        case Kind::Vec4: case Kind::Quat: return vec({"x", "y", "z", "w"}, "<f4");
        case Kind::Color: return vec({"r", "g", "b", "a"}, "<f4");
        case Kind::Vec3d: return vec({"x", "y", "z"}, "<f8");
        case Kind::Quatd: return vec({"x", "y", "z", "w"}, "<f8");
        case Kind::Enum: {
            bool is_signed = false;
            if (const schema::Type* e = schema::find_type(f.type))
                for (const auto& entry : e->enum_entries) is_signed = is_signed || entry.value < 0;
            return text_dtype(std::string(is_signed ? "<i" : "<u") + std::to_string(size));
        }
        case Kind::Struct: {
            const schema::Type* n = schema::find_type(f.type);
            return n != nullptr ? dtype_of(*n) : nb::object();
        }
        case Kind::Buffer: return nb::object();
    }
    return nb::object();
}

}  // namespace

nb::object dtype_of(const schema::Type& t) {
    auto& cache = dtype_cache();
    if (const auto it = cache.find(t.hash); it != cache.end()) return it->second;
    nb::list names, formats, offsets;
    for (const schema::Field& f : t.fields) {
        nb::object d = field_dtype(f, f.kind, f.size);
        if (!d.is_valid()) continue;
        names.append(nb::str(f.name.data(), f.name.size()));
        formats.append(f.count > 1 ? nb::object(nb::make_tuple(d, nb::make_tuple(f.count))) : d);
        offsets.append(f.offset);
    }
    nb::dict spec;
    spec["names"] = names;
    spec["formats"] = formats;
    spec["offsets"] = offsets;
    spec["itemsize"] = std::max<std::uint32_t>(t.size, 1);
    nb::object d = np_dtype_ctor()(spec);
    cache[t.hash] = d;
    return d;
}

void set_array_factory(nb::object factory) { g_factory = std::move(factory); }

void release_python_statics() {
    g_factory = nb::object();
    dtype_cache().clear();
    text_dtype_cache().clear();
    np_dtype_slot() = nb::object();
    errors() = Errors{};
}

nb::object make_array(const ViewToken& token, nb::handle pin, nb::handle dtype, nb::handle shape, std::size_t offset, nb::handle strides) {
    if (!g_factory.is_valid()) raise_error("jage: the array factory is not installed (import jage, not jage._jage)");
    return g_factory(nb::cast(token), pin, dtype, shape, offset, strides);
}


namespace {

constexpr std::size_t K = ecs::kChunkSize;

struct PyBlock {
    ViewToken token;
    const ecs::Archetype* arch = nullptr;
    std::uint32_t first = 0, chunks = 0;
    nb::object pin_read, pin_write;  // pin_write: only when the view writes a type of this archetype
    std::vector<ecs::TypeId> writes;
    std::vector<std::uint32_t> count_cache;
    bool counted = false;
    std::uint64_t row_total = 0;
    const std::vector<std::uint32_t>& counts() {
        token.check();
        if (!counted) {
            count_cache.resize(chunks);
            row_total = 0;
            for (std::uint32_t i = 0; i < chunks; ++i) {
                count_cache[i] = arch->chunk_rows(first + i);
                row_total += count_cache[i];
            }
            counted = true;
        }
        return count_cache;
    }
    std::uint64_t rows() {
        (void)counts();
        return row_total;
    }
};

struct PyView {
    ViewToken token;
    std::vector<nb::object> blocks;
    std::vector<ecs::TypeId> types, writes;
};

const ecs::Archetype::Column& column_of(const PyBlock& b, const schema::Type& t) {
    const int c = b.arch->column_index(t.hash);
    if (c < 0) raise_value("jage: the block's archetype has no " + std::string(t.name) + " column");
    return b.arch->columns()[static_cast<std::size_t>(c)];
}

bool writes_type(const PyBlock& b, ecs::TypeId t) { return std::find(b.writes.begin(), b.writes.end(), t) != b.writes.end(); }

nb::object block_array(PyBlock& b, nb::handle type) {
    enter_engine();
    b.token.check();
    const schema::Type& t = schema_type_of(type);
    const ecs::Archetype::Column& c = column_of(b, t);
    const bool w = writes_type(b, t.hash);
    nb::handle pin = w ? b.pin_write : b.pin_read;
    return make_array(b.token, pin, dtype_of(t), nb::make_tuple(b.chunks, b.arch->capacity()), c.offset,
                      nb::make_tuple(K, std::max<std::uint32_t>(c.size, 1)));
}

nb::object block_field(PyBlock& b, nb::handle type, std::string_view path) {
    using schema::Kind;
    enter_engine();
    b.token.check();
    const schema::Type& t = schema_type_of(type);
    const ecs::Archetype::Column& c = column_of(b, t);
    std::size_t offset = c.offset;
    const schema::Type* cur = &t;
    nb::list shape, strides;
    shape.append(b.chunks);
    shape.append(b.arch->capacity());
    strides.append(K);
    strides.append(std::max<std::uint32_t>(c.size, 1));
    nb::object dtype;
    std::string_view rest = path;
    while (true) {
        const std::size_t dot = rest.find('.');
        const std::string_view name = rest.substr(0, dot);
        const schema::Field* f = nullptr;
        if (cur != nullptr)
            for (const schema::Field& x : cur->fields)
                if (x.name == name) f = &x;
        if (f == nullptr) raise_value("jage: " + std::string(t.name) + " has no field " + std::string(path));
        if (f->kind == Kind::Buffer) raise_value("jage: buffer fields have no zero-copy view (" + std::string(path) + ")");
        offset += f->offset;
        if (f->count > 1) { shape.append(f->count); strides.append(f->size); }
        const std::string_view after = dot == std::string_view::npos ? std::string_view() : rest.substr(dot + 1);
        static constexpr std::string_view xyzw[] = {"x", "y", "z", "w"};
        static constexpr std::string_view rgba[] = {"r", "g", "b", "a"};
        std::uint32_t lanes = 0, lane = 4;
        const char* fmt = "<f4";
        switch (f->kind) {
            case Kind::Vec2: lanes = 2; break;
            case Kind::Vec3: lanes = 3; break;
            case Kind::Vec4: case Kind::Quat: case Kind::Color: lanes = 4; break;
            case Kind::Vec3d: lanes = 3; lane = 8; fmt = "<f8"; break;
            case Kind::Quatd: lanes = 4; lane = 8; fmt = "<f8"; break;
            default: break;
        }
        if (lanes > 0) {
            if (!after.empty()) {
                std::uint32_t i = 0;
                for (; i < lanes; ++i)
                    if (after == (f->kind == Kind::Color ? rgba[i] : xyzw[i])) break;
                if (i == lanes) raise_value("jage: no component " + std::string(after) + " in " + std::string(path));
                offset += i * lane;
            } else {
                shape.append(lanes);
                strides.append(lane);
            }
            dtype = text_dtype(fmt);
            break;
        }
        if (f->kind == Kind::Struct && !after.empty()) {
            cur = schema::find_type(f->type);
            if (f->count > 1) raise_value("jage: a path cannot go through a fixed array of structs (" + std::string(path) + ")");
            rest = after;
            continue;
        }
        if (!after.empty()) raise_value("jage: " + std::string(path) + " goes into a field without components");
        dtype = field_dtype(*f, f->kind, f->size);
        break;
    }
    const bool w = writes_type(b, t.hash);
    return make_array(b.token, w ? b.pin_write : b.pin_read, dtype, nb::tuple(shape), offset, nb::tuple(strides));
}

template <typename T, typename Fn>
nb::object grid(PyBlock& b, Fn&& value) {
    const std::vector<std::uint32_t>& counts = b.counts();
    const std::uint32_t cap = b.arch->capacity();
    auto* data = new T[static_cast<std::size_t>(b.chunks) * cap]();
    for (std::uint32_t i = 0; i < b.chunks; ++i)
        for (std::uint32_t r = 0; r < counts[i]; ++r) data[static_cast<std::size_t>(i) * cap + r] = value(b.first + i, r);
    nb::capsule owner(data, [](void* p) noexcept { delete[] static_cast<T*>(p); });
    return nb::cast(nb::ndarray<nb::numpy, T, nb::ndim<2>>(data, {b.chunks, cap}, owner));
}

ecs::TypeId type_id_of(nb::handle h) { return schema_type_of(h).hash; }

std::vector<ecs::TypeId> type_ids(nb::handle seq) {
    std::vector<ecs::TypeId> r;
    if (seq.is_none()) return r;
    if (nb::isinstance<nb::str>(seq) || nb::hasattr(seq, "schema_hash")) { r.push_back(type_id_of(seq)); return r; }
    for (nb::handle h : seq) r.push_back(type_id_of(h));
    return r;
}

bool matches(const ecs::Archetype& a, std::span<const ecs::TypeId> all, std::span<const ecs::TypeId> none, std::span<const ecs::TypeId> any) {
    for (const ecs::TypeId t : all) if (!a.has(t)) return false;
    for (const ecs::TypeId t : none) if (a.has(t)) return false;
    if (any.empty()) return true;
    for (const ecs::TypeId t : any) if (a.has(t)) return true;
    return false;
}

void remember_pinned(WorldState& state, const std::shared_ptr<const void>& storage, std::size_t bytes) {
    auto& pinned = state.pinned;
    for (const auto& p : pinned)
        if (!p.first.owner_before(storage) && !storage.owner_before(p.first)) return;
    if (pinned.size() >= 256) std::erase_if(pinned, [](const auto& p) { return p.first.expired(); });
    pinned.emplace_back(storage, bytes);
}

nb::object make_view(const WorldPtr& state, nb::args types, nb::handle write, nb::handle none, nb::handle any) {
    enter_engine();
    ecs::World& w = state->w();
    PyView v;
    for (nb::handle h : types) v.types.push_back(type_id_of(h));
    v.writes = type_ids(write);
    for (const ecs::TypeId t : v.writes)
        if (std::find(v.types.begin(), v.types.end(), t) == v.types.end()) v.types.push_back(t);
    if (v.types.empty()) raise_value("jage: a view names at least one component type");
    const std::vector<ecs::TypeId> no = type_ids(none), an = type_ids(any);
    // Write views stamp change versions (copying mapped chunks into their slots); baked chunks have no owner to pin.
    const std::uint64_t moves = w.chunk_moves();
    for (const auto& up : w.archetypes()) {
        ecs::Archetype& a = *up;
        if (!matches(a, v.types, no, an)) continue;
        for (std::uint32_t c = 0; c < a.chunk_count(); ++c) {
            if (!v.writes.empty() && a.chunk_rows(c) != 0) {
                ecs::ChunkView cv{&a, c, a.chunk_rows(c)};
                for (const ecs::TypeId t : v.writes) (void)cv.column(t);
            }
            if (a.chunk_storage(c) == nullptr) a.make_writable(c);
        }
    }
    if (w.chunk_moves() != moves) state->boundary("chunks moved into their slab slots");
    v.token = ViewToken{state, state->epoch.load()};
    for (const auto& up : w.archetypes()) {
        ecs::Archetype& a = *up;
        if (!matches(a, v.types, no, an) || a.chunk_count() == 0) continue;
        auto add_block = [&](std::uint32_t first, std::uint32_t n, std::shared_ptr<const void> storage) {
            PyBlock block;
            block.token = v.token;
            block.arch = &a;
            block.first = first;
            block.chunks = n;
            const std::uint8_t* base = a.chunk_data(first);
            for (const ecs::TypeId t : v.writes)
                if (a.has(t)) block.writes.push_back(t);
            remember_pinned(*state, storage, (a.chunk_owned(first) ? std::size_t{a.committed_slots()} : std::size_t{n}) * K);
            block.pin_read = nb::cast(Pin{storage, base, static_cast<std::size_t>(n) * K, false, v.token});
            if (!block.writes.empty()) block.pin_write = nb::cast(Pin{std::move(storage), base, static_cast<std::size_t>(n) * K, true, v.token});
            v.blocks.push_back(nb::cast(std::move(block)));
        };
        // every chunk in the slab (the common case): one block, no walk over the chunk headers
        if (a.mapped_chunks() == 0) {
            add_block(0, a.chunk_count(), a.chunk_storage(0));
            continue;
        }
        std::uint32_t c = 0;
        while (c < a.chunk_count()) {
            std::shared_ptr<const void> storage = a.chunk_storage(c);
            const std::uint8_t* base = a.chunk_data(c);
            std::uint32_t n = 1;
            while (c + n < a.chunk_count() && a.chunk_data(c + n) == base + static_cast<std::size_t>(n) * K && a.chunk_storage(c + n) == storage) ++n;
            add_block(c, n, std::move(storage));
            c += n;
        }
    }
    return nb::cast(std::move(v));
}

PyBlock& single_block(PyView& v) {
    v.token.check();
    if (v.blocks.size() != 1)
        raise_value("jage: the view has " + std::to_string(v.blocks.size()) + " blocks (one per archetype in a slab); use view.blocks");
    return nb::cast<PyBlock&>(v.blocks[0]);
}


struct PyCommands {
    WorldPtr state;
};

ecs::Entity entity(std::uint64_t id) { return ecs::Entity::from_id(id); }

// JageError with the engine's reason for a refused structural change.
[[noreturn]] void raise_refused(std::string_view fallback) {
    const std::string reason = flush_diagnostics();
    raise_error(reason.empty() ? fallback : std::string_view(reason));
}

void write_value(ecs::World& w, ecs::Entity e, nb::handle value) {
    const schema::Type& t = schema_type_of(value.type());
    void* raw = w.get(e, t.hash);  // stamps the change version, as World::get does in C++
    if (raw == nullptr) raise_error("jage: the entity has no " + std::string(t.name));
    if (!value_type_ops(t).from_python(value, raw)) raise_type("jage: not a value of " + std::string(t.name));
}

}  // namespace

nb::object view_of(const WorldPtr& state, nb::args types, nb::handle write, nb::handle none, nb::handle any) {
    return make_view(state, types, write, none, any);
}

void bind_world(nb::module_& m) {
    using namespace nb::literals;

    nb::class_<ViewToken>(m, "ViewToken", "What a view and its arrays check: the world exists and is in the epoch the view was taken in.")
        .def_prop_ro("valid", &ViewToken::valid)
        .def_prop_ro("reason", &ViewToken::reason);

    nb::class_<Pin>(m, "_Pin", nb::type_slots(g_pin_slots), "Chunk memory pinned for NumPy (the buffer protocol refuses a stale view).")
        .def_prop_ro("valid", [](const Pin& p) { return p.token.valid(); })
        .def_prop_ro("nbytes", [](const Pin& p) { return p.bytes; })
        .def_prop_ro("address", [](const Pin& p) { return reinterpret_cast<std::uintptr_t>(p.base); })
        .def_prop_ro("writable", [](const Pin& p) { return p.writable; });

    nb::class_<PyBlock>(m, "Block", "One archetype's run of chunks adjacent in memory: arrays of shape (chunks, capacity).")
        .def_prop_ro("valid", [](const PyBlock& b) { return b.token.valid(); })
        .def_prop_ro("chunks", [](const PyBlock& b) { return b.chunks; })
        .def_prop_ro("capacity", [](const PyBlock& b) { b.token.check(); return b.arch->capacity(); })
        .def_prop_ro("rows", [](PyBlock& b) { return b.rows(); })
        .def_prop_ro("counts", [](PyBlock& b) {
            const std::vector<std::uint32_t>& counts = b.counts();
            auto* data = new std::uint32_t[std::max<std::size_t>(counts.size(), 1)];
            std::copy(counts.begin(), counts.end(), data);
            nb::capsule owner(data, [](void* p) noexcept { delete[] static_cast<std::uint32_t*>(p); });
            return nb::cast(nb::ndarray<nb::numpy, std::uint32_t, nb::ndim<1>>(data, {counts.size()}, owner));
        })
        .def_prop_ro("dense", [](PyBlock& b) {
            const std::vector<std::uint32_t>& counts = b.counts();
            for (std::size_t i = 0; i + 1 < counts.size(); ++i)
                if (counts[i] != b.arch->capacity()) return false;
            return true;
        }, "Every chunk but the last is full: the valid rows are arr[:-1] and arr[-1, :counts[-1]].")
        .def_prop_ro("types", [](const PyBlock& b) {
            b.token.check();
            nb::list l;
            for (const auto& c : b.arch->columns()) l.append(nb::str(c.schema->name.data(), c.schema->name.size()));
            return l;
        })
        .def("array", &block_array, "type"_a, "The column of a component type: a structured array (chunks, capacity) over chunk memory.")
        .def("field", &block_field, "type"_a, "path"_a, "A numeric array over one field of a column ('position', 'position.x').")
        .def("mask", [](PyBlock& b) { enter_engine(); b.token.check(); return grid<bool>(b, [](std::uint32_t, std::uint32_t) { return true; }); },
             "True for the rows that hold an entity (a copy).")
        .def("enabled", [](PyBlock& b) {
            enter_engine();
            b.token.check();
            return grid<bool>(b, [&b](std::uint32_t c, std::uint32_t r) { return ecs::ChunkView{const_cast<ecs::Archetype*>(b.arch), c, b.arch->chunk_rows(c)}.enabled(r); });
        }, "True for the rows whose entity is enabled (a copy).")
        .def("entities", [](PyBlock& b) {
            enter_engine();
            b.token.check();
            return grid<std::uint64_t>(b, [&b](std::uint32_t c, std::uint32_t r) {
                return ecs::ChunkView{const_cast<ecs::Archetype*>(b.arch), c, b.arch->chunk_rows(c)}.entities()[r].id();
            });
        }, "The entity ids in the arrays' layout, 0 in rows without an entity (a copy).")
        .def("versions", [](PyBlock& b, nb::handle type) {
            enter_engine();
            b.token.check();
            const schema::Type& t = schema_type_of(type);
            (void)column_of(b, t);
            auto* data = new std::uint32_t[std::max<std::uint32_t>(b.chunks, 1)];
            for (std::uint32_t i = 0; i < b.chunks; ++i) data[i] = ecs::ChunkView{const_cast<ecs::Archetype*>(b.arch), b.first + i, b.arch->chunk_rows(b.first + i)}.change_version(t.hash);
            nb::capsule owner(data, [](void* p) noexcept { delete[] static_cast<std::uint32_t*>(p); });
            return nb::cast(nb::ndarray<nb::numpy, std::uint32_t, nb::ndim<1>>(data, {b.chunks}, owner));
        }, "type"_a, "The change version (world tick of the last write access) of the column in each chunk (a copy).")
        .def("address", [](PyBlock& b, nb::handle type) {
            enter_engine();
            b.token.check();
            const schema::Type& t = schema_type_of(type);
            return reinterpret_cast<std::uintptr_t>(b.arch->chunk_data(b.first)) + column_of(b, t).offset;
        }, "type"_a, "The address of the column in the block's first chunk: where array(type) starts (the zero-copy check).")
        .def_prop_ro("pin", [](const PyBlock& b) { return b.pin_read; });

    nb::class_<PyView>(m, "View", "The chunks of the archetypes holding the viewed types, valid until the next step boundary.")
        .def_prop_ro("valid", [](const PyView& v) { return v.token.valid(); })
        .def_prop_ro("token", [](const PyView& v) { return v.token; })
        .def_prop_ro("blocks", [](const PyView& v) { v.token.check(); nb::list l; for (const nb::object& b : v.blocks) l.append(b); return l; })
        .def_prop_ro("rows", [](PyView& v) {
            v.token.check();
            std::uint64_t n = 0;
            for (const nb::object& b : v.blocks) n += nb::cast<PyBlock&>(b).rows();
            return n;
        })
        .def("array", [](PyView& v, nb::handle type) { return block_array(single_block(v), type); }, "type"_a)
        .def("field", [](PyView& v, nb::handle type, std::string_view path) { return block_field(single_block(v), type, path); }, "type"_a, "path"_a)
        .def("arrays", [](PyView& v, nb::handle type) {
            v.token.check();
            nb::list l;
            for (const nb::object& b : v.blocks) l.append(block_array(nb::cast<PyBlock&>(b), type));
            return l;
        }, "type"_a)
        .def("fields", [](PyView& v, nb::handle type, std::string_view path) {
            v.token.check();
            nb::list l;
            for (const nb::object& b : v.blocks) l.append(block_field(nb::cast<PyBlock&>(b), type, path));
            return l;
        }, "type"_a, "path"_a)
        .def("__len__", [](const PyView& v) { v.token.check(); return v.blocks.size(); });

    nb::class_<PyCommands>(m, "Commands", "The engine thread's command buffer of a world: structural changes recorded now, applied at playback "
                                          "(World.playback, or the start of the next step of a Simulation).")
        .def("create", [](PyCommands& c, nb::handle types) {
            enter_engine();
            const std::vector<ecs::TypeId> t = type_ids(types);
            return c.state->w().commands().create(t).id();
        }, "types"_a = nb::tuple(), "A placeholder entity id, resolved when the create plays back.")
        .def("destroy", [](PyCommands& c, std::uint64_t e) { enter_engine(); c.state->w().commands().destroy(entity(e)); }, "entity"_a)
        .def("add", [](PyCommands& c, std::uint64_t e, nb::handle t) { enter_engine(); c.state->w().commands().add(entity(e), type_id_of(t)); }, "entity"_a, "type"_a)
        .def("remove", [](PyCommands& c, std::uint64_t e, nb::handle t) { enter_engine(); c.state->w().commands().remove(entity(e), type_id_of(t)); }, "entity"_a, "type"_a)
        .def("set", [](PyCommands& c, std::uint64_t e, nb::handle value) {
            enter_engine();
            const schema::Type& t = schema_type_of(value.type());
            RawValue raw(t);
            if (!value_type_ops(t).from_python(value, raw.data())) raise_type("jage: not a value of " + std::string(t.name));
            c.state->w().commands().set(ecs::Entity::from_id(e), t.hash, raw.data(), t.size);
        }, "entity"_a, "value"_a)
        .def("set_enabled", [](PyCommands& c, std::uint64_t e, bool on) { enter_engine(); c.state->w().commands().set_enabled(entity(e), on); }, "entity"_a, "enabled"_a)
        .def("set_shared", [](PyCommands& c, std::uint64_t e, nb::handle t, std::uint64_t value) {
            enter_engine();
            c.state->w().commands().set_shared(entity(e), ecs::SharedValue{type_id_of(t), value});
        }, "entity"_a, "type"_a, "value"_a)
        .def_prop_ro("pending", [](PyCommands& c) { enter_engine(); return c.state->w().pending_command_count(); });

    nb::class_<PyWorld>(m, "World", "An ECS world (manual chapter 06) held by Python; World() makes an empty one, Simulation.world the world of a clock.")
        .def("__init__", [](PyWorld* self) {
            enter_engine();
            ensure_pool();
            new (self) PyWorld{new_world_state()};
        })
        .def("close", [](PyWorld& w) { enter_engine(); w.state->close(); }, "Destroys the world now; its views raise from then on.")
        .def_prop_ro("closed", [](const PyWorld& w) { return w.state->closed.load(); })
        .def_prop_ro("id", [](PyWorld& w) { return w.state->w().id(); })
        .def("create", [](PyWorld& w, nb::handle types, std::optional<std::size_t> count) -> nb::object {
            enter_engine();
            ecs::World& world = w.state->w();
            const std::vector<ecs::TypeId> t = type_ids(types);
            w.state->boundary("an entity was created");
            if (!count) {
                const ecs::Entity made = world.create(t);
                if (!made.valid()) raise_refused("jage: the components do not fit one chunk");
                return nb::int_(made.id());
            }
            auto* ids = new std::uint64_t[std::max<std::size_t>(*count, 1)];
            for (std::size_t i = 0; i < *count; ++i) {
                const ecs::Entity made = world.create(t);
                if (!made.valid()) {
                    delete[] ids;
                    raise_refused("jage: the components do not fit one chunk");
                }
                ids[i] = made.id();
            }
            nb::capsule owner(ids, [](void* p) noexcept { delete[] static_cast<std::uint64_t*>(p); });
            return nb::cast(nb::ndarray<nb::numpy, std::uint64_t, nb::ndim<1>>(ids, {*count}, owner));
        }, "types"_a = nb::tuple(), "count"_a = nb::none(), "One entity (its id) or `count` entities (an array of ids) with the components' defaults.")
        .def("destroy", [](PyWorld& w, std::uint64_t e) { enter_engine(); w.state->boundary("an entity was destroyed"); w.state->w().destroy(entity(e)); }, "entity"_a)
        .def("alive", [](PyWorld& w, std::uint64_t e) { enter_engine(); return w.state->w().alive(entity(e)); }, "entity"_a)
        .def("add", [](PyWorld& w, std::uint64_t e, nb::handle t) {
            enter_engine();
            w.state->boundary("a component was added");
            ecs::World& world = w.state->w();
            if (!world.add(entity(e), type_id_of(t)) && world.alive(entity(e))) raise_refused("jage: the component does not fit the entity's chunk");
        }, "entity"_a, "type"_a)
        .def("remove", [](PyWorld& w, std::uint64_t e, nb::handle t) { enter_engine(); w.state->boundary("a component was removed"); w.state->w().remove(entity(e), type_id_of(t)); }, "entity"_a, "type"_a)
        .def("has", [](PyWorld& w, std::uint64_t e, nb::handle t) { enter_engine(); return w.state->w().has(entity(e), type_id_of(t)); }, "entity"_a, "type"_a)
        .def("get", [](PyWorld& w, std::uint64_t e, nb::handle t) -> nb::object {
            enter_engine();
            const schema::Type& st = schema_type_of(t);
            const void* raw = w.state->w().get_read(entity(e), st.hash);
            if (raw == nullptr) return nb::none();
            return value_type_ops(st).to_python(raw);
        }, "entity"_a, "type"_a, "A copy of the component as its value class, None without it (does not stamp a change version).")
        .def("set", [](PyWorld& w, std::uint64_t e, nb::handle value) {
            enter_engine();
            ecs::World& world = w.state->w();
            const schema::Type& t = schema_type_of(value.type());
            if (!world.alive(entity(e))) raise_error("jage: the entity is not alive");
            if (!world.has(entity(e), t.hash)) {
                w.state->boundary("a component was added");
                if (!world.add(entity(e), t.hash)) raise_refused("jage: the component does not fit the entity's chunk");
            }
            const std::uint64_t moves = world.chunk_moves();
            write_value(world, entity(e), value);
            if (world.chunk_moves() != moves) w.state->boundary("a write moved a chunk into its slab slot");
        }, "entity"_a, "value"_a, "Writes the component (adding it first when missing); stamps the change version like World::get.")
        .def("set_enabled", [](PyWorld& w, std::uint64_t e, bool on) { enter_engine(); w.state->w().set_enabled(entity(e), on); }, "entity"_a, "enabled"_a)
        .def("enabled", [](PyWorld& w, std::uint64_t e) { enter_engine(); return w.state->w().enabled(entity(e)); }, "entity"_a)
        .def("set_shared", [](PyWorld& w, std::uint64_t e, nb::handle t, std::uint64_t value) {
            enter_engine();
            w.state->boundary("a shared value moved an entity");
            w.state->w().set_shared(entity(e), ecs::SharedValue{type_id_of(t), value});
        }, "entity"_a, "type"_a, "value"_a)
        .def("shared_value", [](PyWorld& w, std::uint64_t e, nb::handle t) { enter_engine(); return w.state->w().shared_value(entity(e), type_id_of(t)); }, "entity"_a, "type"_a)
        .def_prop_ro("entity_count", [](PyWorld& w) { enter_engine(); return w.state->w().entity_count(); })
        .def_prop_ro("archetype_count", [](PyWorld& w) { enter_engine(); return w.state->w().archetype_count(); })
        .def_prop_ro("chunk_count", [](PyWorld& w) { enter_engine(); return w.state->w().chunk_count(); })
        .def_prop_ro("tick", [](PyWorld& w) { enter_engine(); return w.state->w().tick(); })
        .def("advance_tick", [](PyWorld& w) { enter_engine(); w.state->w().advance_tick(); })
        .def_prop_ro("commands", [](PyWorld& w) { enter_engine(); (void)w.state->w(); return PyCommands{w.state}; })
        .def("playback", [](PyWorld& w) {
            enter_engine();
            w.state->boundary("commands were played back");
            w.state->w().playback();
            (void)flush_diagnostics();
        }, "Applies the recorded commands in key order (structural changes: views end).")
        .def("hash", [](PyWorld& w) { enter_engine(); return ecs::world_hash(w.state->w()); }, "The world hash (manual chapter 06 \"Determinism\").")
        .def("hash_parts", [](PyWorld& w) {
            enter_engine();
            const ecs::WorldHash h = ecs::hash_world(w.state->w());
            nb::list l;
            for (const ecs::WorldHashPart& p : h.parts) l.append(nb::make_tuple(nb::str(p.name.data(), p.name.size()), p.hash));
            return l;
        })
        .def("view", [](PyWorld& w, nb::args types, nb::handle write, nb::handle none, nb::handle any) { return make_view(w.state, types, write, none, any); },
             "types"_a, "write"_a = nb::tuple(), "none"_a = nb::tuple(), "any"_a = nb::tuple(),
             "Zero-copy views of the archetypes holding every type (none of `none`, one of `any`); `write` types are writable and "
             "stamped changed at the world's tick now.")
        .def("capture", [](PyWorld& w) {
            enter_engine();
            std::vector<std::uint8_t> bytes;
            std::string error;
            if (!ecs::capture(w.state->w(), bytes, error)) raise_error(error);
            std::shared_ptr<const ecs::Snapshot> s = ecs::Snapshot::open(std::move(bytes), error);
            if (s == nullptr) raise_error(error);
            return PySnapshot{std::move(s)};
        }, "A snapshot of the world alone (World section).")
        .def("restore", [](PyWorld& w, const PySnapshot& s) {
            enter_engine();
            std::string error;
            w.state->boundary("the world was restored");
            if (!ecs::restore(w.state->w(), *s.snapshot, error)) raise_error(error);
        }, "snapshot"_a)
        .def("fork", [](PyWorld& w, const PySnapshot& s) {
            enter_engine();
            std::string error;
            w.state->boundary("the world was restored");
            if (!ecs::fork(w.state->w(), s.snapshot, error)) raise_error(error);
        }, "snapshot"_a, "Restores the snapshot copy-on-write (its chunk images mapped until written).")
        .def("memory", [](PyWorld& w) {
            enter_engine();
            const ecs::WorldMemory mem = ecs::memory_use(w.state->w());
            nb::dict d;
            d["owned_chunk_bytes"] = mem.owned_chunk_bytes;
            d["shared_chunk_bytes"] = mem.shared_chunk_bytes;
            d["table_bytes"] = mem.table_bytes;
            d["chunks"] = mem.chunks;
            d["shared_chunks"] = mem.shared_chunks;
            d["slab_reserved_bytes"] = mem.slab_reserved_bytes;
            d["slab_committed_bytes"] = mem.slab_committed_bytes;
            std::vector<const void*> live;
            for (const auto& up : w.state->w().archetypes())
                for (std::uint32_t c = 0; c < up->chunk_count(); ++c) live.push_back(up->chunk_storage(c).get());
            auto& pinned = w.state->pinned;
            std::erase_if(pinned, [](const auto& p) { return p.first.expired(); });
            std::vector<const void*> counted;
            std::size_t stale_bytes = 0;
            for (const auto& [weak, bytes] : pinned) {
                const auto held = weak.lock();
                if (!held || std::find(live.begin(), live.end(), held.get()) != live.end() ||
                    std::find(counted.begin(), counted.end(), held.get()) != counted.end())
                    continue;
                counted.push_back(held.get());
                stale_bytes += bytes;
            }
            d["pinned_stale_bytes"] = stale_bytes;
            d["pinned_stale_blocks"] = counted.size();
            return d;
        })
        .def_prop_rw("phase_execution",
            [](PyWorld& w) { enter_engine(); const std::string_view n = ecs::phase_execution_name(w.state->w().phase_execution()); return std::string(n); },
            [](PyWorld& w, std::string_view text) {
                enter_engine();
                ecs::PhaseExecution e{};
                if (!ecs::parse_phase_execution(text, e)) raise_value("jage: phase execution is auto, inline or parallel");
                w.state->w().set_phase_execution(e);
            });
}

}  // namespace jage::python
