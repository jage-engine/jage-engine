#include "jage/schema/schema.hpp"

#include <algorithm>
#include <charconv>

namespace jage::schema {
namespace {
using core::json::Value;

std::string encode(std::string_view key) {
    std::string out;
    for (const char c : key) {
        switch (c) {
            case '%': out += "%25"; break;
            case '.': out += "%2E"; break;
            case '[': out += "%5B"; break;
            case ']': out += "%5D"; break;
            case '/': out += "%2F"; break;
            default: out += c; break;
        }
    }
    return out;
}

bool parse_key(const Field& field, std::string_view text, Value& key) {
    if (field.kind == Kind::StringId) {
        std::string decoded;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] != '%') { decoded += text[i]; continue; }
            if (text.size() - i < 3) return false;
            unsigned byte = 0;
            const auto digits = text.substr(i + 1, 2);
            const auto [end, ec] = std::from_chars(digits.data(), digits.data() + 2, byte, 16);
            if (ec != std::errc{} || end != digits.data() + 2) return false;
            decoded += static_cast<char>(byte);
            i += 2;
        }
        if (encode(decoded) != text) return false;
        key = Value(std::move(decoded));
        return true;
    }
    if (text.empty()) return false;
    const auto parse = [&](auto& n) {
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), n);
        return ec == std::errc{} && end == text.data() + text.size() && std::to_string(n) == text;
    };
    if (field.kind <= Kind::I64) {
        std::int64_t n = 0;
        if (!parse(n)) return false;
        if (field.size < 8) {
            const auto limit = std::int64_t{1} << (8 * field.size - 1);
            if (n < -limit || n >= limit) return false;
        }
        key = Value(n);
    } else {
        std::uint64_t n = 0;
        if (!parse(n) || (field.size < 8 && n >= (std::uint64_t{1} << (8 * field.size)))) return false;
        key = Value::unsigned_literal(n);
    }
    return true;
}

template<class Json>
Json* member_at(Json& entry, std::string_view path) {
    auto* at = &entry;
    while (!path.empty()) {
        const auto dot = path.find('.');
        const auto part = path.substr(0, dot);
        if (at->type() == core::json::Type::Array) {
            std::size_t index = 0;
            const auto [end, ec] = std::from_chars(part.data(), part.data() + part.size(), index);
            if (ec != std::errc{} || end != part.data() + part.size() || index >= at->as_array().size()) return nullptr;
            at = &at->as_array()[index];
        } else at = at->find(part);
        if (at == nullptr || dot == path.npos) break;
        path.remove_prefix(dot + 1);
    }
    return at;
}

bool matches(const Field& key, const Value& entry, const Value& id) {
    const Value* v = entry.find(key.name);
    return v != nullptr && v->type() == id.type() && !key_less(key, *v, id) && !key_less(key, id, *v);
}
}  // namespace

const Field* key_field(const Field& list) {
    if (list.keyed.empty() || list.kind != Kind::Buffer || list.element != Kind::Struct) return nullptr;
    const Type* element = find_type(list.type);
    if (element == nullptr) return nullptr;
    for (const Field& f : element->fields)
        if (f.name == list.keyed && f.count == 1 && f.size > 0 && (f.kind == Kind::StringId || (f.kind >= Kind::I8 && f.kind <= Kind::U64))) return &f;
    return nullptr;
}

bool key_less(const Field& key, const Value& a, const Value& b) {
    if (key.kind == Kind::StringId) return a.as_string() < b.as_string();
    return key.kind <= Kind::I64 ? a.as_int() < b.as_int() : a.as_uint() < b.as_uint();
}

std::string entry_path(const Field& list, const Value& entry, std::string_view member) {
    const Field* key = key_field(list);
    const Value* v = key != nullptr ? entry.find(key->name) : nullptr;
    if (v == nullptr) return {};
    std::string out = std::string(list.name) + "[";
    if (key->kind == Kind::StringId) out += encode(v->as_string());
    else out += key->kind <= Kind::I64 ? std::to_string(v->as_int()) : std::to_string(v->as_uint());
    if (!member.empty()) { out += '.'; out += member; }
    return out + "]";
}

bool keyed_path(const Type& type, std::string_view path, KeyedPath& out) {
    out = {};
    const auto open = path.find('[');
    if (open == path.npos || !path.ends_with(']')) return false;
    const auto list = std::ranges::find(type.fields, path.substr(0, open), &Field::name);
    const Field* key = list != type.fields.end() ? key_field(*list) : nullptr;
    if (key == nullptr) return false;
    const auto body = path.substr(open + 1, path.size() - open - 2);
    const auto dot = body.find('.');
    if (!parse_key(*key, body.substr(0, dot), out.key)) return false;
    out.member = dot == body.npos ? std::string_view{} : body.substr(dot + 1);
    if (dot != body.npos && (out.member.empty() || out.member.starts_with('.') || out.member.ends_with('.') ||
                            out.member.contains("..") || out.member.find_first_of("[]/") != body.npos)) return false;
    out.list = &*list;
    return true;
}

const Value* keyed_value(const Value& component, const KeyedPath& path) {
    if (path.list == nullptr) return nullptr;
    const auto* list = component.find(path.list->name);
    if (list == nullptr || list->type() != core::json::Type::Array) return nullptr;
    const Field* key = key_field(*path.list);
    if (key == nullptr) return nullptr;
    for (const Value& entry : list->as_array())
        if (matches(*key, entry, path.key)) return member_at(entry, path.member);
    return nullptr;
}

bool set_keyed(Value& component, const KeyedPath& path, const Value& value, const RefCodec& codec, std::string& error) {
    if (path.list == nullptr || component.type() != core::json::Type::Object) { error = "invalid keyed path or component"; return false; }
    const Field& list = *path.list;
    const Field* key = key_field(list);
    const Type* element = find_type(list.type);
    if (key == nullptr || element == nullptr) { error = "invalid list key"; return false; }
    Value* held = component.find(list.name);
    if (held != nullptr && held->type() != core::json::Type::Array) { error = "expected an array"; return false; }
    if (path.member.substr(0, path.member.find('.')) == key->name) { error = "to rename a key, replace the list entry"; return false; }
    const bool remove = path.member.empty() && value.is_null();
    if (path.member.empty() && !remove) {
        if (value.type() != core::json::Type::Object) { error = "expected an entry or null"; return false; }
        if (value.find(key->name) != nullptr && !matches(*key, value, path.key)) { error = "entry key disagrees with its path"; return false; }
    }
    if (held == nullptr) held = &component.set(list.name, core::json::Array{});
    auto& a = held->as_array();
    auto at = std::ranges::find_if(a, [&](const Value& v) { return matches(*key, v, path.key); });
    if (remove) {
        if (at != a.end()) a.erase(at);
        return true;
    }
    Value entry = path.member.empty() ? value : at != a.end() ? *at : to_json(*element, element->defaults, codec);
    entry.set(key->name, path.key);
    if (path.member.empty()) {
        if (at != a.end()) (void)carry_unknown(*element, *at, entry);
    } else if (path.member.contains('.')) {
        auto* slot = member_at(entry, path.member);
        if (slot == nullptr) { error = "no member " + std::string(path.member); return false; }
        *slot = value;
    } else entry.set(path.member, value);
    if (at != a.end()) *at = std::move(entry);
    else {
        const auto place = std::lower_bound(a.begin(), a.end(), path.key, [&](const Value& row, const Value& id) {
            const auto* current = row.find(key->name);
            return current != nullptr && key_less(*key, *current, id);
        });
        a.insert(place, std::move(entry));
    }
    return true;
}

}  // namespace jage::schema
