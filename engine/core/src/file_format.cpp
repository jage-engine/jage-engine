#include "jage/core/file_format.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <mutex>

#include "jage/core/version.hpp"

namespace jage::core {
namespace {
// Behind the value that starts at `at`, a nested one with all it holds; false when the text ends inside it.
bool skip_value(std::string_view text, std::size_t& at) {
    int depth = 0;
    while (at < text.size()) {
        const char c = text[at];
        if (c == '"') {
            for (++at; at < text.size() && text[at] != '"'; ++at) if (text[at] == '\\') ++at;
            if (at >= text.size()) return false;
            ++at;
            if (depth == 0) return true;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth == 0) return true;
            if (--depth == 0) { ++at; return true; }
        } else if (depth == 0 && c == ',') {
            return true;
        }
        ++at;
    }
    return false;
}

// The next member of the document's first object, its value as written, a text without its quotes. False at the object's end, and with `cut` where the text ends first.
bool next_member(std::string_view text, std::size_t& at, std::string_view& key, std::string_view& value, bool& cut) {
    at = std::min(text.find_first_not_of(" \t\r\n,", at), text.size());
    if (at >= text.size()) { cut = true; return false; }
    if (text[at] != '"') return false;
    const std::size_t key_at = at + 1;
    if (!skip_value(text, at)) { cut = true; return false; }
    key = text.substr(key_at, at - key_at - 1);
    at = std::min(text.find_first_not_of(" \t\r\n:", at), text.size());
    const std::size_t value_at = at;
    if (at >= text.size() || !skip_value(text, at)) { cut = true; return false; }
    value = text.substr(value_at, at - value_at);
    if (value.size() >= 2 && value.front() == '"') value = value.substr(1, value.size() - 2);
    return true;
}

std::mutex g_project_engine_mutex;
EnginePin g_project_engine;

std::string way_out() {
    EnginePin pin;
    {
        const std::lock_guard lock(g_project_engine_mutex);
        pin = g_project_engine;
    }
    if (!pin.present) return "open the project with that newer engine";
    const std::string named = "the project names JAGE " + pin.version + (pin.commit.empty() ? "" : " (" + pin.commit + ")");
    if (engine_pin_names(pin, version_name(), engine_key())) return named + ", which is this engine; open it with the engine that wrote the file";
    return named + ": open it with that engine, " + engine_pin_install_command(pin) + " installs it";
}
}  // namespace

void note_project_engine(const EnginePin& pin) {
    const std::lock_guard lock(g_project_engine_mutex);
    g_project_engine = pin;
}

std::string newer_format_text(std::string_view tag, std::int64_t version, std::int64_t reads) {
    return "written by a newer engine: " + std::string(tag) + " version " + std::to_string(version) + ", and this engine, " + std::string(version_string()) + ", reads up to version " +
           std::to_string(reads) + "; " + way_out();
}

bool newer_format(const json::Value& document, std::string_view tag, std::string& why) {
    const FileFormat* f = file_format(tag);
    const json::Value* v = f != nullptr && document.type() == json::Type::Object ? document.find("version") : nullptr;
    if (v == nullptr || !v->is_number() || !(v->as_double() > static_cast<double>(f->version))) return false;
    why = newer_format_text(f->tag, v->as_int(), f->version);
    return true;
}

bool newer_file(std::string_view name, std::string_view head, std::string& why, bool* cut) {
    if (cut != nullptr) *cut = false;
    name = name.substr(name.find_last_of("/\\") + 1);
    const auto named = std::find_if(std::begin(kFileFormats), std::end(kFileFormats), [&](const FileFormat& f) { return !f.file.empty() && f.file == name; });
    const FileFormat* format = named != std::end(kFileFormats) ? &*named : nullptr;
    if (!name.ends_with(".json")) {
        std::uint32_t version = 0;
        if (format == nullptr || !head.starts_with(format->tag) || head.size() < format->tag.size() + sizeof version) return false;
        std::memcpy(&version, head.data() + format->tag.size(), sizeof version);
        if (version <= format->version) return false;
        why = newer_format_text(format->file, version, format->version);
        return true;
    }
    std::size_t at = head.find('{');
    if (at == std::string_view::npos) return false;
    ++at;
    std::int64_t version = 0;
    bool versioned = false, ended = false;
    for (std::string_view key, value; !(format != nullptr && versioned) && next_member(head, at, key, value, ended);) {
        if (key == "format" && format == nullptr) format = file_format(value);
        if (std::int64_t n = 0; (key == "version" || (key == "format" && format != nullptr)) && std::from_chars(value.data(), value.data() + value.size(), n).ec == std::errc{}) {
            version = n;
            versioned = true;
        }
    }
    if (cut != nullptr) *cut = ended;
    if (format == nullptr || version <= format->version) return false;
    why = newer_format_text(format->tag, version, format->version);
    return true;
}

}  // namespace jage::core
