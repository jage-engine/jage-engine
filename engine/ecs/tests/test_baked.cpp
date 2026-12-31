// Dynamic buffers in chunks, baked chunk images with overflow, the migration fallback and stable ids.
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/ecs/baked_image.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/ecs/hierarchy.hpp"
#include "jage/ecs/stable_id.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace e = jage::ecs;
namespace s = jage::schema;

struct BagPos { s::Vec3 v{}; };
JAGE_COMPONENT(BagPos, 1) { b.internal(); JAGE_FIELD(v); }
struct Bag { s::Buffer<std::int32_t, 4> items{}; s::Buffer<s::EntityRef, 2> links{}; std::uint32_t tag = 0; };
JAGE_COMPONENT(Bag, 1) { b.internal(); JAGE_FIELD(items); JAGE_FIELD(links); JAGE_FIELD(tag); }
struct Plain { s::Buffer<float, 8> samples{}; };
JAGE_COMPONENT(Plain, 1) { b.internal(); JAGE_FIELD(samples); }

struct Signpost { s::StringId name{}; s::Buffer<s::StringId, 2> tags{}; };
JAGE_COMPONENT(Signpost, 1) { b.internal(); JAGE_FIELD(name); JAGE_FIELD(tags); }

// The migration fixture: version 1 registered statically, version 2 by the test, same name.
struct CellPropV1 { std::int32_t kind = 0; float size = 1; s::Buffer<std::int16_t, 2> marks{}; };
JAGE_SCHEMA_TRAITS_NAMED(CellPropV1, "CellProp");
struct CellPropV2 { std::int64_t kind = 0; double size = 1; std::uint32_t area = 0; s::Buffer<std::int16_t, 4> marks{}; };
JAGE_SCHEMA_TRAITS_NAMED(CellPropV2, "CellProp");
// Version 2 is the test's, with the same fields.
struct Satchel { s::Buffer<std::int32_t, 2> items{}; };
JAGE_SCHEMA_TRAITS_NAMED(Satchel, "Satchel");
// Implied components: a row that only fits without the implied one is created without it.
struct ImplyBig { float v[4080] = {}; };
JAGE_COMPONENT(ImplyBig, 1) { b.internal(); JAGE_FIELD(v); }
struct ImplySmall { std::uint32_t n = 0; };
JAGE_COMPONENT(ImplySmall, 1) { b.internal(); JAGE_FIELD(n); }
struct ImplyAlso { float v[8] = {}; };
JAGE_COMPONENT(ImplyAlso, 1) { b.internal(); JAGE_FIELD(v); }

namespace {
void describe_v1(s::Builder<CellPropV1>& b) { b.enableable(); b.internal(); JAGE_FIELD(kind); JAGE_FIELD(size); JAGE_FIELD(marks); }
void describe_v2(s::Builder<CellPropV2>& b) { b.internal(); JAGE_FIELD(kind); JAGE_FIELD(size); JAGE_FIELD(area); JAGE_FIELD(marks); }
void migrate_v1(jage::core::json::Value& v) {
    const jage::core::json::Value* k = v.find("kind");
    v.set("area", jage::core::json::Value(static_cast<std::int64_t>(k != nullptr ? k->as_int() * 10 : -1)));
}
const s::Registration g_v1{[] { s::register_declared<CellPropV1>("CellProp", 1, true, &describe_v1); }};
void describe_satchel(s::Builder<Satchel>& b) { b.internal(); JAGE_FIELD(items); }
const s::Registration g_satchel{[] { s::register_declared<Satchel>("Satchel", 1, true, &describe_satchel); }};

const e::Archetype* archetype_with(const e::World& w, e::TypeId t) {
    for (const auto& a : w.archetypes()) if (a->has(t) && a->entity_count() != 0) return a.get();
    return nullptr;
}

// What the ECS says while it lives.
class Heard {
public:
    Heard() { previous_ = jage::core::diagnostic_sink(&user_); jage::core::set_diagnostic_sink([](const jage::core::Diagnostic& d, void* u) { if (d.subsystem == "ecs") static_cast<Heard*>(u)->lines.emplace_back(d.message); }, this); }
    ~Heard() { jage::core::set_diagnostic_sink(previous_, user_); jage::test::install_sink(); }
    Heard(const Heard&) = delete;
    Heard& operator=(const Heard&) = delete;
    [[nodiscard]] bool said(std::string_view part) const { return std::any_of(lines.begin(), lines.end(), [part](const std::string& l) { return l.find(part) != std::string::npos; }); }
    std::vector<std::string> lines;
private:
    void* user_ = nullptr;
    jage::core::DiagnosticSink previous_ = nullptr;
};

std::uint32_t format_of(const std::vector<std::uint8_t>& bytes) { std::uint32_t v = 0; std::memcpy(&v, bytes.data() + 8, sizeof v); return v; }

// With `element` bytes the field is a buffer whose elements are of the kind and all stand behind the image.
struct MadeField { std::string name; s::Kind kind = s::Kind::StringId; std::uint32_t size = 0; std::string type{}; std::uint32_t element = 0; };
struct MadeType { std::string name; std::uint32_t size = 0; std::vector<MadeField> fields; };

// A file of format 3 as no world bakes it: its types, every field at the start of its value, and one row of the first type.
std::vector<std::uint8_t> made_file(const std::vector<MadeType>& types) {
    std::vector<std::uint8_t> out;
    const auto bytes = [&out](const void* p, std::size_t n) { const auto* b = static_cast<const std::uint8_t*>(p); out.insert(out.end(), b, b + n); };
    const auto u32 = [&bytes](std::uint32_t v) { bytes(&v, sizeof v); };
    const auto u64 = [&bytes](std::uint64_t v) { bytes(&v, sizeof v); };
    const auto text = [&](const std::string& t) { u32(static_cast<std::uint32_t>(t.size())); bytes(t.data(), t.size()); };
    bytes("JAGECHNK", 8);
    u32(3);
    u32(static_cast<std::uint32_t>(types.size()));
    for (const MadeType& t : types) {
        u64(jage::core::fnv1a64(t.name));
        u32(1);
        u32(t.size);
        text(t.name);
        u32(static_cast<std::uint32_t>(t.fields.size()));
        for (const MadeField& f : t.fields) {
            text(f.name);
            const auto kind = static_cast<std::uint32_t>(f.kind);
            u32(f.element == 0 ? kind : static_cast<std::uint32_t>(s::Kind::Buffer) | kind << 8);  // the kind, the element's and two empty bytes
            for (const std::uint32_t v : {0u, f.size, 1u, f.element, 0u}) u32(v);
            u64(f.type.empty() ? 0 : jage::core::fnv1a64(f.type));
        }
    }
    u32(1);  // archetypes: one column, no shared values, room for one row, an image, one chunk
    u32(1);
    u64(jage::core::fnv1a64(types.front().name));
    u64(0);
    for (const std::uint32_t v : {types.front().size, 0u, 0u, 1u, 1u, 1u}) u32(v);
    u32(1);  // the chunk: one row, its id, its enable bits, no column's, no overflow
    u64(1);
    u64(1);
    u32(0);
    u64(0);
    out.resize(((out.size() + 15) & ~std::size_t{15}) + e::kChunkSize, 0);
    return out;
}
}  // namespace

// Inline elements live in the chunk row; past the capacity they move to one heap block; a chunk of inline buffers maps in place.
JAGE_TEST(buffers, inline_capacity_heap_overflow_and_mapped_images) {
    const s::Type& bag = *s::find_type("Bag");
    JAGE_CHECK(!bag.trivial && bag.relocatable && bag.fields[0].inline_capacity == 4 && bag.fields[1].inline_capacity == 2);
    e::World w;
    std::vector<e::Entity> ents;
    for (int i = 0; i < 300; ++i) {
        ents.push_back(w.create<BagPos, Bag>());
        Bag* b = w.get<Bag>(ents.back());
        b->items = {i, i + 1, i + 2};  // inline
        b->tag = static_cast<std::uint32_t>(i);
        if (i % 50 == 0) for (int k = 0; k < 10; ++k) b->items.push_back(1000 + k);  // overflows to the heap
    }
    const e::Archetype* a = archetype_with(w, e::type_id<Bag>());
    JAGE_CHECK(a != nullptr && a->relocatable() && !a->trivial());
    // inline storage sits inside the chunk row, overflow outside it
    const Bag* in = w.get_read<Bag>(ents[1]);
    const Bag* out = w.get_read<Bag>(ents[50]);
    const auto* row = reinterpret_cast<const std::uint8_t*>(in);
    JAGE_CHECK(!in->items.on_heap() && reinterpret_cast<const std::uint8_t*>(in->items.data()) == row + 16 && out->items.on_heap() && out->items.size() == 13 && out->items[12] == 1009);
    // swap-remove and archetype moves relocate the bytes: the heap block keeps one owner
    w.destroy(ents[0]);
    w.add(ents[50], e::type_id<e::StableId>());
    JAGE_CHECK(w.get_read<Bag>(ents[50])->items[12] == 1009 && w.get_read<Bag>(ents[299])->items[2] == 301);
    // bake: inline cells map in place, overflowed cells come back from the overflow block
    const std::vector<std::uint8_t> bytes = e::bake(w);
    e::World back;
    std::vector<e::Entity> created;
    JAGE_CHECK(e::load_baked(back, bytes, &created) && created.size() == 299);
    bool same = true, mapped = false;
    for (std::size_t i = 0; i < created.size(); ++i) {
        const Bag* b = back.get_read<Bag>(created[i]);
        const std::uint32_t t = b->tag;
        same = same && b->items.size() == (t % 50 == 0 ? 13u : 3u) && b->items[2] == static_cast<std::int32_t>(t + 2) && (t % 50 != 0 || b->items[12] == 1009);
    }
    for (const auto& arch : back.archetypes()) mapped = mapped || arch->mapped_chunks() != 0;
    JAGE_CHECK(same && !mapped);  // the chunk with overflowed cells is copied
    // a chunk without overflow maps in place, a write copies it and the bytes stay untouched
    e::World inl;
    for (int i = 0; i < 100; ++i) { const e::Entity x = inl.create<Plain>(); inl.get<Plain>(x)->samples = {static_cast<float>(i), 2.0f}; }
    const std::vector<std::uint8_t> inline_bytes = e::bake(inl);
    e::World mapped_world;
    std::vector<e::Entity> m;
    JAGE_CHECK(e::load_baked(mapped_world, inline_bytes, &m) && archetype_with(mapped_world, e::type_id<Plain>())->mapped_chunks() == 1);
    JAGE_CHECK(mapped_world.get_read<Plain>(m[7])->samples[0] == 7.0f && mapped_world.get_read<Plain>(m[7])->samples.size() == 2);
    for (int k = 0; k < 20; ++k) mapped_world.get<Plain>(m[7])->samples.push_back(static_cast<float>(k));
    JAGE_CHECK(archetype_with(mapped_world, e::type_id<Plain>())->mapped_chunks() == 0 && mapped_world.get_read<Plain>(m[7])->samples.size() == 22);
    JAGE_CHECK(e::bake(inl) == inline_bytes);
}

// 2^30 floats are 0 bytes in 32 bits, as many as the file's empty overflow block holds.
JAGE_TEST(buffers, a_buffer_whose_claimed_bytes_wrap_a_32_bit_size_is_refused) {
    e::World w;
    w.get<Plain>(w.create<Plain>())->samples = {1234.5f};
    std::vector<std::uint8_t> bytes = e::bake(w);
    const float value = 1234.5f;
    const auto* pattern = reinterpret_cast<const std::uint8_t*>(&value);
    const auto at = static_cast<std::size_t>(std::search(bytes.begin(), bytes.end(), pattern, pattern + sizeof value) - bytes.begin());
    JAGE_CHECK(at >= s::kBufferHeaderBytes && at < bytes.size());
    if (at < s::kBufferHeaderBytes || at >= bytes.size()) return;
    s::BufferHeader h;
    std::memcpy(&h, bytes.data() + at - s::kBufferHeaderBytes, sizeof h);
    JAGE_CHECK(h.size == 1 && h.capacity == 8);
    h.size = std::uint32_t{1} << 30;
    std::memcpy(bytes.data() + at - s::kBufferHeaderBytes, &h, sizeof h);
    e::World back;
    JAGE_CHECK(!e::load_baked(back, bytes) && back.entity_count() == 0);
}

// A baked file of an older layout loads through the migration ladder and hands back the rewritten bake.
JAGE_TEST(baked, a_moved_layout_loads_through_the_migration_ladder_and_rewrites_the_bake) {
    const e::TypeId pt = e::type_id<CellPropV1>();
    std::vector<std::uint8_t> v1;
    {
        e::World w;
        std::vector<e::Entity> props;
        for (int i = 0; i < 40; ++i) {
            const e::TypeId types[] = {pt, e::type_id<BagPos>(), e::type_id<e::StableId>()};
            props.push_back(w.create(types));
            auto* p = static_cast<CellPropV1*>(w.get(props.back(), pt));
            p->kind = i;
            p->size = static_cast<float>(i) * 0.5f;
            p->marks = {static_cast<std::int16_t>(i)};
            if (i % 10 == 0) p->marks = {1, 2, 3, 4, 5};  // overflow at version 1
            w.get<e::StableId>(props.back())->value = 0x5000 + static_cast<std::uint64_t>(i);
            w.get<BagPos>(props.back())->v.x = static_cast<float>(i);
        }
        JAGE_CHECK(e::set_parent(w, props[1], props[0]));
        w.set_component_enabled(props[2], pt, false);
        w.set_enabled(props[3], false);
        v1 = e::bake(w);
    }
    s::register_declared<CellPropV2>("CellProp", 2, true, &describe_v2);
    s::register_migration("CellProp", 1, &migrate_v1);
    {
        e::World w;
        std::vector<std::uint8_t> rewritten;
        std::vector<e::Entity> created;
        e::BakedLoad io;
        io.created = &created;
        io.rewritten = &rewritten;
        JAGE_CHECK(e::load_baked(w, v1, io) && io.migrated && created.size() == 40 && !rewritten.empty());
        bool values = true;
        for (int i = 0; i < 40; ++i) {
            const e::Entity x = e::find_stable(w, 0x5000 + static_cast<std::uint64_t>(i));
            const auto* p = static_cast<const CellPropV2*>(w.get_read(x, pt));
            values = values && p != nullptr && p->kind == i && p->size == static_cast<double>(static_cast<float>(i) * 0.5f) && p->area == static_cast<std::uint32_t>(10 * i);
            values = values && p->marks.size() == (i % 10 == 0 ? 5u : 1u) && p->marks[0] == (i % 10 == 0 ? 1 : i) && w.get_read<BagPos>(x)->v.x == static_cast<float>(i);
        }
        JAGE_CHECK(values && !w.enabled(e::find_stable(w, 0x5003)) && e::parent_of(w, e::find_stable(w, 0x5001)) == e::find_stable(w, 0x5000));
        // the rewritten bake is this registry's layout: it loads without a migration and maps
        e::World again;
        e::BakedLoad io2;
        JAGE_CHECK(e::load_baked(again, rewritten, io2) && !io2.migrated && again.entity_count() == 40);
    }
    s::register_declared<CellPropV1>("CellProp", 1, true, &describe_v1);
}

// Bug: a file from before the texts were in it loaded with its names' hashes alone, and every name of it read as empty.
JAGE_TEST(baked, an_older_file_with_a_name_nobody_knows_is_refused_and_one_without_names_loads) {
    const std::string_view text = "signpost-of-16-b";  // its table of 32 bytes leaves the images on their 16
    const std::uint64_t hash = jage::core::fnv1a64(text), unknown = 0x5afe'0bad'0000'0001ull;
    for (const bool spilled : {false, true}) {
        e::World w;
        Signpost* post = w.get<Signpost>(w.create<Signpost>());
        if (spilled) post->tags = {s::intern(text), s::intern(text), s::intern(text)};
        else post->name = s::intern(text);
        std::vector<std::uint8_t> bytes = e::bake(w);
        JAGE_CHECK(format_of(bytes) == 4);
        // the file as format 3 had it: without the count, the hash, the length and the text
        const auto at = std::search(bytes.begin(), bytes.end(), text.begin(), text.end(), [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
        JAGE_CHECK(at - bytes.begin() > 16 && at != bytes.end());
        if (at == bytes.end()) return;
        bytes.erase(at - 16, at + 16);
        bytes[8] = 3;
        {
            e::World here;
            JAGE_CHECK(e::load_baked(here, bytes) && here.entity_count() == 1);
        }
        std::size_t names = 0;
        for (std::size_t i = 0; i + 8 <= bytes.size(); ++i) if (std::memcmp(bytes.data() + i, &hash, 8) == 0) { std::memcpy(bytes.data() + i, &unknown, 8); ++names; }
        const Heard heard;
        e::World elsewhere;
        JAGE_CHECK(names == (spilled ? 3u : 1u) && !e::load_baked(elsewhere, bytes) && elsewhere.entity_count() == 0 && !e::read_baked_names(bytes));
        JAGE_CHECK(heard.said("a row of Signpost holds a name") && heard.said("bake the source again"));
    }
    e::World nameless;
    (void)nameless.create<Signpost>();
    const std::vector<std::uint8_t> bytes = e::bake(nameless);
    e::World back;
    JAGE_CHECK(format_of(bytes) == 2 && e::load_baked(back, bytes) && back.entity_count() == 1);
}

// Bug: a file whose type holds a name and itself twice was walked 2^32 times, and the job that decodes a chunk never came back.
JAGE_TEST(baked, a_type_no_value_can_have_refuses_the_file) {
    const auto in = [](std::string field, std::uint32_t size, std::string type) { return MadeField{std::move(field), s::Kind::Struct, size, std::move(type)}; };
    const MadeField name{"name", s::Kind::StringId, 8};
    const auto refused = [](const std::vector<MadeType>& types, std::string_view why) {
        const std::vector<std::uint8_t> bytes = made_file(types);
        e::World w;
        const Heard heard;
        const bool taken = e::read_baked_names(bytes);
        JAGE_CHECK(!taken && heard.lines.size() == 1 && heard.said(why));
        JAGE_CHECK(!e::load_baked(w, bytes) && heard.lines.size() == 2 && heard.lines.front() == heard.lines.back());
        return !taken;
    };
    // structs one in another, the innermost with the name
    const auto nest = [&](std::size_t types, std::size_t fields) {
        std::vector<MadeType> out;
        for (std::size_t i = 0; i + 1 < types; ++i) {
            out.push_back({"Nest" + std::to_string(i), 8, {}});
            for (std::size_t f = 0; f < fields; ++f) out.back().fields.push_back(in("in" + std::to_string(f), 8, "Nest" + std::to_string(i + 1)));
        }
        out.push_back({"Nest" + std::to_string(types - 1), 8, {name}});
        return out;
    };
    JAGE_CHECK(e::read_baked_names(made_file(nest(33, 1))));
    // a migration read the struct past its field, at the end of a file past the file
    const MadeType wide{"Wide", 4096, {{"x", s::Kind::F32, 4}}};
    (void)refused({{"BagPos", 12, {in("v", 12, "Wide")}}, wide}, "type BagPos nests a struct of another size in its field v");
    (void)refused({{"Bag", 16, {{"items", s::Kind::Struct, 16, "Wide", 8}}}, wide}, "type Bag nests a struct of another size in its field items");
    // a migration wrote each element as a buffer without the functions a declared one has
    (void)refused({{"Bag", 16, {{"items", s::Kind::Buffer, 16, "", 16}}}}, "type Bag has a buffer of buffers in its field items");
    (void)refused({{"BagPos", 12, {{"v", s::Kind::Vec3, 4}}}}, "type BagPos has a size that does not fit its kind in its field v");
    // each walked to its end without the check: the ones that never end come after them
    if (!refused({{"Node", 16, {name, in("next", 16, "Node")}}}, "type Node contains itself")) return;
    if (!refused({{"Node", 16, {name, in("link", 16, "Link")}}, {"Link", 16, {in("back", 16, "Node")}}}, " contains itself")) return;
    if (!refused(nest(13, 2), " has more fields than bytes")) return;
    if (!refused(nest(34, 1), " is part of more than 32 structs one inside another")) return;
    (void)refused({{"Node", 16, {name, in("left", 16, "Node"), in("right", 16, "Node")}}}, "type Node contains itself");
    (void)refused(nest(33, 2), " has more fields than bytes");
}

// Bug: under a newer version of the type such a file ended the process. The migration asked each element for its size as a declared buffer has it.
JAGE_TEST(baked, an_older_file_with_a_buffer_of_buffers_is_refused) {
    std::vector<std::uint8_t> bytes;
    {
        e::World w;
        w.get<Satchel>(w.create<Satchel>())->items = {1, 2};
        bytes = e::bake(w);
    }
    // the field's name in the type table, then its kind and its element's
    const std::string_view field = "items";
    const auto name = std::search(bytes.begin(), bytes.end(), field.begin(), field.end());
    JAGE_CHECK(bytes.end() - name > 7 && name[5] == static_cast<std::uint8_t>(s::Kind::Buffer) && name[6] == static_cast<std::uint8_t>(s::Kind::I32));
    if (bytes.end() - name > 7) name[6] = static_cast<std::uint8_t>(s::Kind::Buffer);
    s::register_declared<Satchel>("Satchel", 2, true, &describe_satchel);
    s::register_migration("Satchel", 1, [](jage::core::json::Value&) {});
    {
        e::World w;
        const Heard heard;
        JAGE_CHECK(!e::load_baked(w, bytes) && w.entity_count() == 0 && heard.lines.size() == 1 && heard.said("type Satchel has a buffer of buffers in its field items"));
    }
    s::register_declared<Satchel>("Satchel", 1, true, &describe_satchel);
}

// Bug: the bake left a name out whose text the process did not know, and said nothing.
JAGE_TEST(baked, a_name_without_a_text_is_said_with_its_component_and_field) {
    e::World w;
    for (int i = 0; i < 3; ++i) w.get<Signpost>(w.create<Signpost>())->name = i == 0 ? s::intern("known") : s::StringId{0x5afe'0bad'0000'0002ull};
    w.get<Signpost>(w.create<Signpost>())->tags = {s::StringId{0x5afe'0bad'0000'0003ull}};
    const Heard heard;
    const std::vector<std::uint8_t> bytes = e::bake(w);
    JAGE_CHECK(heard.lines.size() == 2 && heard.said("Signpost.name holds 2 names") && heard.said("Signpost.tags holds 1 name "));
    e::World back;
    JAGE_CHECK(format_of(bytes) == 4 && e::load_baked(back, bytes) && back.entity_count() == 4 && heard.lines.size() == 2);
}

// An implied component comes with create, add and the playback of creates, and stays out when the row would not fit with it.
JAGE_TEST(buffers, implied_components_come_along_unless_the_row_would_overflow) {
    e::imply_component(e::type_id<ImplyBig>(), e::type_id<ImplyAlso>());
    e::imply_component(e::type_id<ImplySmall>(), e::type_id<ImplyAlso>());
    e::World w;
    const e::Entity small = w.create<ImplySmall>(), big = w.create<ImplyBig>();
    JAGE_CHECK(w.has<ImplyAlso>(small) && w.alive(big) && !w.has<ImplyAlso>(big));
    const e::Entity plain = w.create<BagPos>(), plain2 = w.create<BagPos>();
    JAGE_CHECK(w.add(plain, e::type_id<ImplySmall>()) && w.has<ImplyAlso>(plain));
    w.remove(plain2, e::type_id<BagPos>());
    JAGE_CHECK(w.add(plain2, e::type_id<ImplyBig>()) && !w.has<ImplyAlso>(plain2));
    (void)w.commands().create<ImplyBig>();
    (void)w.commands().create<ImplySmall>();
    w.playback();
    std::size_t big_rows = 0, small_with = 0;
    for (const auto& a : w.archetypes()) {
        if (a->has(e::type_id<ImplyBig>()) && !a->has(e::type_id<ImplyAlso>())) big_rows += a->entity_count();
        if (a->has(e::type_id<ImplySmall>()) && a->has(e::type_id<ImplyAlso>())) small_with += a->entity_count();
    }
    JAGE_CHECK(big_rows == 3 && small_with == 3);
}
