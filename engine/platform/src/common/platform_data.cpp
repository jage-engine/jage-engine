#include "jage/platform/platform_data.hpp"

#include <algorithm>
#include <deque>
#include <mutex>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform {
namespace {

struct Store {
    std::mutex mutex;
    std::deque<core::json::Value> documents;
    bool loaded = false;
};
Store& store() {
    static Store s;
    return s;
}

#if defined(_WIN32)
constexpr char kListSeparator = ';';
#else
constexpr char kListSeparator = ':';
#endif

void load_locked(Store& s) {
    if (s.loaded) return;
    s.loaded = true;
    std::string list;
    if (!get_env("JAGE_PLATFORM_DATA", list)) return;
    std::size_t i = 0;
    while (i <= list.size()) {
        const std::size_t j = std::min(list.find(kListSeparator, i), list.size());
        const std::string file = list.substr(i, j - i);
        i = j + 1;
        if (file.empty()) continue;
        std::string text;
        core::json::Value v;
        core::json::ParseError e;
        if (!read_text(file, text)) { core::emit(core::Severity::Error, "platform", "JAGE_PLATFORM_DATA: " + file + " does not read"); continue; }
        if (!core::json::parse(text, v, e) || v.type() != core::json::Type::Object) { core::emit(core::Severity::Error, "platform", "JAGE_PLATFORM_DATA: " + file + " is no JSON object: " + e.message); continue; }
        s.documents.push_back(std::move(v));
    }
}

}  // namespace

void add_platform_data(core::json::Value document) {
    Store& s = store();
    std::lock_guard lock(s.mutex);
    load_locked(s);
    s.documents.push_back(std::move(document));
}

const core::json::Value* platform_data_member(std::string_view section, std::string_view key) {
    Store& s = store();
    std::lock_guard lock(s.mutex);
    load_locked(s);
    for (const core::json::Value& d : s.documents)
        if (const core::json::Value* sec = d.find(section); sec != nullptr && sec->type() == core::json::Type::Object)
            if (const core::json::Value* v = sec->find(key)) return v;
    return nullptr;
}

std::vector<std::string> platform_data_keys(std::string_view section) {
    Store& s = store();
    std::lock_guard lock(s.mutex);
    load_locked(s);
    std::vector<std::string> keys;
    for (const core::json::Value& d : s.documents)
        if (const core::json::Value* sec = d.find(section); sec != nullptr && sec->type() == core::json::Type::Object)
            for (const auto& member : sec->as_object())
                if (std::find(keys.begin(), keys.end(), member.first) == keys.end()) keys.push_back(member.first);
    return keys;
}

std::string platform_data_text(std::string_view section, std::string_view key) {
    const core::json::Value* v = platform_data_member(section, key);
    return v != nullptr && v->type() == core::json::Type::String ? v->as_string() : std::string();
}

}  // namespace jage::platform
