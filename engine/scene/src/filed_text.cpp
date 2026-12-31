#include "filed_text.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

#include "jage/scene/prefab.hpp"

namespace jage::scene::detail {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

bool same_text(const Value& a, const Value& b) { return core::json::write_line(a) == core::json::write_line(b); }
// A member a load reads as one that is not there.
bool says_nothing(const Value& v) {
    switch (v.type()) {
        case Type::Null: return true;
        case Type::String: return v.as_string().empty();
        case Type::Array: return v.as_array().empty();
        case Type::Object: return v.as_object().empty();
        default: return false;
    }
}

// The members of `now` in the file's order; `one(name, filed, now)` gives each its value or leaves it out, null where a side lacks it.
template <class F>
Object members_as_filed(const Object& filed, const Object& now, const F& one) {
    const auto named = [](const Object& list, const std::string& name) { return std::ranges::find_if(list, [&](const auto& m) { return m.first == name; }); };
    Object out;
    out.reserve(now.size());
    for (const auto& member : filed) {
        const auto is = named(now, member.first);
        if (std::optional<Value> v = one(member.first, &member.second, is != now.end() ? &is->second : nullptr)) out.emplace_back(member.first, std::move(*v));
    }
    std::ptrdiff_t at = 0;  // a new member goes behind the one it follows
    for (const auto& member : now) {
        if (const auto there = named(out, member.first); there != out.cend()) { at = there - out.cbegin() + 1; continue; }
        if (named(filed, member.first) != filed.end()) continue;
        if (std::optional<Value> v = one(member.first, nullptr, &member.second)) { out.emplace(out.begin() + at, member.first, std::move(*v)); ++at; }
    }
    return out;
}

Value value_as_filed(const Value& filed, const Value& was, const Value& now);

Value list_as_filed(const Array& filed, const Array& was, const Array& now) {
    if (filed.size() != was.size()) return Value(now);
    // the entries in front of the edit and behind it keep their text
    const std::size_t least = std::min(was.size(), now.size());
    std::size_t front = 0, back = 0;
    while (front < least && same_text(was[front], now[front])) ++front;
    while (back < least - front && same_text(was[was.size() - 1 - back], now[now.size() - 1 - back])) ++back;
    Array out;
    out.reserve(now.size());
    for (std::size_t i = 0; i < now.size(); ++i) {
        if (i < front) out.push_back(filed[i]);
        else if (i >= now.size() - back) out.push_back(filed[i + was.size() - now.size()]);
        else if (was.size() == now.size()) out.push_back(value_as_filed(filed[i], was[i], now[i]));
        else out.push_back(now[i]);
    }
    return Value(std::move(out));
}

// `now` as the file spells it: `filed` is the file's value, `was` what a load reads of that.
Value value_as_filed(const Value& filed, const Value& was, const Value& now) {
    if (same_text(was, now)) return filed;
    if (filed.type() != was.type() || was.type() != now.type()) return now;
    if (now.type() == Type::Array) return list_as_filed(filed.as_array(), was.as_array(), now.as_array());
    if (now.type() != Type::Object) return now;
    const auto version = [](const Value& v) { const Value* n = v.find("$v"); return n != nullptr && n->is_number() ? n->as_int() : std::int64_t{1}; };
    if (version(filed) != version(was)) return now;
    return Value(members_as_filed(filed.as_object(), now.as_object(), [&](const std::string& name, const Value* text, const Value* is) -> std::optional<Value> {
        const Value* const before = was.find(name);
        if (is == nullptr) return before == nullptr ? std::optional<Value>(*text) : std::nullopt;
        // a field newer than the file, still at the value the load gave it, stays out
        if (text == nullptr && before != nullptr && same_text(*before, *is)) return std::nullopt;
        if (text == nullptr || before == nullptr) return *is;
        return value_as_filed(*text, *before, *is);
    }));
}

// The same where `held(value)` is what a load reads; a mix the load would read otherwise is dropped for `now`.
template <class F>
Value as_filed(const Value& filed, const Value& now, const F& held) {
    if (same_text(filed, now)) return filed;
    const Value was = held(filed), is = held(now);
    if (same_text(was, is)) return filed;
    Value out = value_as_filed(filed, was, is);
    if (!same_text(held(out), is)) return now;
    return out;
}

std::optional<Value> component_as_filed(const std::string& type, const Value* filed, const Value* now) {
    if (now == nullptr) return std::nullopt;
    if (filed == nullptr) return *now;
    const schema::ReadScope read("scene");
    const schema::Type* const st = schema::find_type(type);
    return as_filed(*filed, *now, [&](const Value& v) {
        std::vector<schema::Issue> issues;
        return st != nullptr ? held_form(*st, v, issues) : v;
    });
}

std::optional<Value> override_as_filed(const std::string& path, const Value* filed, const Value* now) {
    if (now == nullptr) return std::nullopt;
    if (filed == nullptr) return *now;
    return as_filed(*filed, *now, [&](const Value& v) {
        Value read = v;
        std::string why;
        (void)read_list_override(path, read, why);
        return read;
    });
}

std::optional<Value> prefab_member_as_filed(const std::string& name, const Value* filed, const Value* now) {
    if (now == nullptr) return *filed;
    if (filed == nullptr) return says_nothing(*now) ? std::nullopt : std::optional<Value>(*now);
    if (says_nothing(*filed) && says_nothing(*now)) return *filed;
    if (name == "overrides") return Value(members_as_filed(filed->as_object(), now->as_object(), &override_as_filed));
    return *now;
}

std::uint64_t hex_of(const Value* v) { return v != nullptr ? std::strtoull(v->as_string().c_str(), nullptr, 16) : 0; }

// The names a component order holds, without what no load takes.
Array order_of(const Value& v) {
    Array out;
    for (const Value& name : v.as_array()) if (!name.as_string().empty()) out.push_back(name);
    return out;
}

constexpr std::array<std::string_view, 7> kMembers{"id", "stable", "name", "prefab", "components", "component_order", "children"};

std::optional<Value> member_as_filed(const std::string& name, const Value* filed, const Value* now) {
    if (now == nullptr) {
        // what no format declares stays, a member the edit took goes
        const bool stays = std::ranges::find(kMembers, std::string_view(name)) == kMembers.end() || (name == "component_order" && order_of(*filed).empty());
        return stays ? std::optional<Value>(*filed) : std::nullopt;
    }
    if (filed == nullptr) return says_nothing(*now) ? std::nullopt : std::optional<Value>(*now);
    if (says_nothing(*filed) && says_nothing(*now)) return *filed;
    if (name == "stable") return hex_of(filed) == hex_of(now) ? *filed : *now;
    if (name == "component_order") return same_text(Value(order_of(*filed)), *now) ? *filed : *now;
    if (name == "components") return Value(members_as_filed(filed->as_object(), now->as_object(), &component_as_filed));
    if (name == "prefab" && filed->type() == Type::Object) return Value(members_as_filed(filed->as_object(), now->as_object(), &prefab_member_as_filed));
    return *now;
}
}  // namespace

FiledText::FiledText(std::string_view scene_file) {
    core::json::ParseError error;
    scene_.text = std::string(scene_file);
    if (!core::json::parse(scene_.text, scene_.value, error)) return;
    const Value* const version = scene_.value.find("version");
    usable_ = version != nullptr && version->is_number() && version->as_int() == std::int64_t{kSceneFormatVersion};
}

void FiledText::add(const std::string& name, std::string text) {
    core::json::ParseError error;
    File file{std::move(text), {}};
    if (!core::json::parse(file.text, file.value, error) || file.value.type() != Type::Object) return;
    const auto [at, made] = files_.emplace(name, std::move(file));
    if (made) index(at->second.value, name);
}

void FiledText::index(const Value& object_value, const std::string& name) {
    if (const Value* const text = object_value.find("id"); text != nullptr)
        if (const LocalId id = LocalId::parse(text->as_string()); id.valid()) {
            // the file named after an object is its own, before a copy of it anywhere else
            if (name == "objects/" + id.str() + ".json") objects_.insert_or_assign(id.value, &object_value);
            else objects_.emplace(id.value, &object_value);
        }
    if (const Value* const children = object_value.find("children"); children != nullptr)
        for (const Value& c : children->as_array()) index(c, {});
}

Value FiledText::object(const Document& doc, LocalId id) const {
    const Entity* const e = doc.find(id);
    if (e == nullptr) return {};
    Array children;
    children.reserve(e->children.size());
    for (const LocalId c : e->children) children.push_back(object(doc, c));
    Object now = own_members(*e);
    now.emplace_back("children", Value(std::move(children)));
    const auto filed = objects_.find(id.value);
    if (filed == objects_.end()) return Value(std::move(now));
    // an object that has the id of a deleted one is another object
    if (const std::uint64_t stable = hex_of(filed->second->find("stable")); stable != 0 && stable != e->stable) return Value(std::move(now));
    return Value(members_as_filed(filed->second->as_object(), now, &member_as_filed));
}

std::string FiledText::object_text(const Document& doc, LocalId root) const {
    const Value out = object(doc, root);
    const auto file = files_.find("objects/" + root.str() + ".json");
    if (file != files_.end() && same_text(out, file->second.value)) return file->second.text;
    return core::json::write(out) + "\n";
}

std::string FiledText::scene_text(const Value& scene) const {
    const Value out(members_as_filed(scene_.value.as_object(), scene.as_object(), [](const std::string& name, const Value* filed, const Value* now) -> std::optional<Value> {
        if (now == nullptr) return std::nullopt;
        if (filed == nullptr) return says_nothing(*now) ? std::nullopt : std::optional<Value>(*now);
        if (name != "singletons") return *now;
        // a document holds a singleton as its file or the command spells it, not in its read form
        return Value(members_as_filed(filed->as_object(), now->as_object(), [](const std::string&, const Value*, const Value* held) { return held != nullptr ? std::optional<Value>(*held) : std::nullopt; }));
    }));
    return same_text(out, scene_.value) ? scene_.text : core::json::write(out) + "\n";
}

}  // namespace jage::scene::detail
