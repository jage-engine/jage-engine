// Every component with a name in it, baked by one process and read by another (manual 06, "Baked chunks"): a name in a row is a hash.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/hash.hpp"
#include "jage/ecs/ecs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/schema/schema.hpp"
#include "jage/test/test.hpp"

namespace {

namespace e = jage::ecs;
namespace p = jage::platform;
namespace s = jage::schema;

constexpr const char* kFile = "names.chunk";
constexpr const char* kWanted = "names.wanted";

bool is_name(s::Kind k) { return k == s::Kind::StringId || k == s::Kind::LocalizedString || k == s::Kind::LocalizedAsset; }

const s::Type* nested_in(const s::Field& f) { return (f.kind == s::Kind::Buffer ? f.element : f.kind) == s::Kind::Struct ? s::find_type(f.type) : nullptr; }

bool has_names(const s::Type& t) {
    return std::any_of(t.fields.begin(), t.fields.end(), [](const s::Field& f) {
        const s::Type* nested = nested_in(f);
        return is_name(f.kind == s::Kind::Buffer ? f.element : f.kind) || (nested != nullptr && has_names(*nested));
    });
}

std::vector<const s::Type*> types_with_names() {
    std::vector<const s::Type*> out;
    for (const s::Type* t : s::types()) if (t->is_component && has_names(*t)) out.push_back(t);
    std::sort(out.begin(), out.end(), [](const s::Type* a, const s::Type* b) { return a->name < b->name; });
    return out;
}

// Calls `visit` with every name of a value and the text it stands for; `resize` first gives each buffer one element, or one more than a row holds.
void walk(const s::Type& t, void* value, const std::string& path, bool spilled, bool resize, const std::function<void(s::StringId&, const std::string&)>& visit) {
    for (const s::Field& f : t.fields) {
        const s::Type* nested = nested_in(f);
        const bool buffer = f.kind == s::Kind::Buffer, name = is_name(buffer ? f.element : f.kind);
        if (!name && (nested == nullptr || !has_names(*nested))) continue;
        void* at = s::field_ptr(value, f);
        if (buffer && resize) f.buffer_resize(at, spilled ? std::size_t{f.inline_capacity} + 1 : 1);
        auto* data = static_cast<std::uint8_t*>(buffer ? f.buffer_data(at) : at);
        const std::size_t count = buffer ? f.buffer_size(at) : f.count, step = buffer ? f.element_size : f.size;
        for (std::size_t i = 0; i < count; ++i) {
            const std::string here = path + "." + std::string(f.name) + "[" + std::to_string(i) + "]";
            if (nested != nullptr) { walk(*nested, data + i * step, here, spilled, resize, visit); continue; }
            s::StringId id;
            std::memcpy(&id, data + i * step, sizeof id);
            visit(id, here);
            std::memcpy(data + i * step, &id, sizeof id);
        }
    }
}

// Two rows of every type: one whose buffers lie in the row, one whose buffers spill.
std::vector<e::Entity> rows_of_every_type(e::World& w, const std::vector<const s::Type*>& types, const std::function<void(s::StringId&, const std::string&)>& visit) {
    std::vector<e::Entity> rows;
    for (const s::Type* t : types)
        for (const bool spilled : {false, true}) {
            const e::TypeId id = t->hash;
            const e::Entity row = w.create(std::span<const e::TypeId>(&id, 1));
            void* value = row.valid() ? w.get(row, id) : nullptr;
            if (value == nullptr) { JAGE_CHECK(value != nullptr); std::printf("    %s takes no row\n", std::string(t->name).c_str()); return {}; }
            walk(*t, value, std::string(t->name) + (spilled ? " spilled" : ""), spilled, true, visit);
            rows.push_back(row);
        }
    return rows;
}

}  // namespace

// The other process of the test below; without its order in the folder it does nothing.
JAGE_TEST(baked_names_child, bakes_every_name) {
    if (!p::exists(kWanted)) return;
    e::World w;
    const std::vector<e::Entity> rows = rows_of_every_type(w, types_with_names(), [](s::StringId& id, const std::string& text) { id = s::intern(text); });
    JAGE_CHECK(!rows.empty() && p::write_file(kFile, e::bake(w)));
}

// Bug: a baked chunk held the hashes of its names alone, and the game that read it had never said them: every one was empty.
JAGE_TEST(baked_names, every_component_keeps_its_names_in_another_process) {
    const jage::test::TempDir dir("player-baked-names");
    const std::string file = p::join(dir.path(), kFile);
    p::ProcessResult other;
    const std::string_view args[] = {"baked_names_child"};
    std::vector<std::uint8_t> bytes;
    const bool written = p::write_text(p::join(dir.path(), kWanted), "") && jage::test::run_process(p::executable_path(), args, other, 0, dir.path()) && p::read_file(file, bytes);
    JAGE_CHECK(written);
    if (!written) return;
    // what the other process said, asked of this one without saying it
    const std::vector<const s::Type*> types = types_with_names();
    std::vector<std::string> said;
    e::World mould;
    JAGE_CHECK(!rows_of_every_type(mould, types, [&said](s::StringId&, const std::string& text) { said.push_back(text); }).empty());
    const auto text_of = [](const std::string& text) { return s::intern_text(s::StringId{jage::core::fnv1a64(text)}); };
    JAGE_CHECK(!said.empty() && std::all_of(said.begin(), said.end(), [&](const std::string& t) { return text_of(t).empty(); }));

    // a text that is not its hash's refuses the file, and nothing of it is known
    std::vector<std::uint8_t> torn = bytes;
    const auto first = std::search(torn.begin(), torn.end(), said.front().begin(), said.front().end(), [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
    JAGE_CHECK(first != torn.end());
    if (first != torn.end()) *first ^= 1;
    e::World refused, w;
    JAGE_CHECK(!e::load_baked(refused, torn) && refused.entity_count() == 0 && text_of(said.back()).empty());

    std::vector<e::Entity> rows;
    const bool loaded = e::load_baked(w, bytes, &rows) && rows.size() == types.size() * 2;
    JAGE_CHECK(loaded);
    if (!loaded) return;
    std::size_t names = 0, lost = 0;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const s::Type& t = *types[i / 2];
        void* value = w.get(rows[i], t.hash);
        JAGE_CHECK(value != nullptr);
        if (value == nullptr) continue;
        std::size_t here = 0;
        walk(t, value, std::string(t.name) + (i % 2 != 0 ? " spilled" : ""), i % 2 != 0, false, [&](s::StringId& id, const std::string& text) {
            ++here;
            const std::string_view read = s::intern_text(id);
            if (read != text && ++lost <= 8) std::printf("    %s reads \"%s\"\n", text.c_str(), std::string(read).c_str());
        });
        if (here == 0) { ++lost; std::printf("    %s came without its names\n", std::string(t.name).c_str()); }
        names += here;
    }
    std::printf("    %zu components, %zu names, %zu lost\n", types.size(), names, lost);
    JAGE_CHECK(lost == 0 && names == said.size());
    const auto has = [&types](std::string_view name) { return std::any_of(types.begin(), types.end(), [name](const s::Type* t) { return t->name == name; }); };
    JAGE_CHECK(has("AudioSource") && has("EntityName") && has("BlendShapes"));
}
