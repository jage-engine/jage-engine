#include "jage/ui/binding.hpp"

#include <cstdlib>

namespace jage::ui {

core::json::Value* json_walk(core::json::Value& v JAGE_LIFETIMEBOUND, std::string_view path, bool create) {
    core::json::Value* cur = &v;
    std::size_t i = 0;
    while (i <= path.size()) {
        const std::size_t dot = path.find('.', i);
        const std::string key(path.substr(i, dot == std::string_view::npos ? std::string_view::npos : dot - i));
        if (key.empty()) return nullptr;
        core::json::Value* next = nullptr;
        if (cur->type() == core::json::Type::Array) {
            const std::size_t index = static_cast<std::size_t>(std::strtoul(key.c_str(), nullptr, 10));
            core::json::Array& arr = cur->as_array();
            if (index < arr.size()) next = &arr[index];
            else if (create) { arr.resize(index + 1); next = &arr[index]; }
        } else {
            next = cur->find(key);
            if (next == nullptr && create) next = &cur->set(key, core::json::Value());
        }
        if (next == nullptr) return nullptr;
        cur = next;
        if (dot == std::string_view::npos) break;
        i = dot + 1;
    }
    return cur;
}
const core::json::Value* json_walk(const core::json::Value& v JAGE_LIFETIMEBOUND, std::string_view path) { return json_walk(const_cast<core::json::Value&>(v), path, false); }

bool JsonSource::get(std::string_view path, core::json::Value& out) const { const core::json::Value* v = json_walk(root_, path); if (v == nullptr) return false; out = *v; return true; }
bool JsonSource::set(std::string_view path, const core::json::Value& value) {
    core::json::Value* v = json_walk(root_, path, true);
    if (v == nullptr) return false;
    if (core::json::write(*v) == core::json::write(value)) return true;
    *v = value;
    ++version_;
    if (on_changed) on_changed(path);
    return true;
}

}  // namespace jage::ui
