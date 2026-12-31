#include <string>
#include <utility>
#include <vector>

#include "jage/platform/file.hpp"

namespace jage::platform {

std::string_view without_utf8_bom(std::string_view text JAGE_LIFETIMEBOUND) noexcept {
    return text.starts_with("\xEF\xBB\xBF") ? text.substr(3) : text;
}

bool utf8_text(std::string& text, std::string& error) {
    const std::string_view t = text;
    if (t.starts_with("\xEF\xBB\xBF")) { text.erase(0, 3); return true; }
    using namespace std::string_view_literals;
    if (t.starts_with("\xFF\xFE\0\0"sv) || t.starts_with("\0\0\xFE\xFF"sv)) { error = "UTF-32 text (byte order mark); JAGE Engine reads text files as UTF-8"; return false; }
    if (t.starts_with("\xFF\xFE") || t.starts_with("\xFE\xFF")) { error = "UTF-16 text (byte order mark); JAGE Engine reads text files as UTF-8"; return false; }
    return true;
}

bool read_utf8_text(std::string_view path, std::string& out, std::string& error) {
    if (!read_text(path, out)) { error = "cannot read " + std::string(path); return false; }
    return utf8_text(out, error);
}

namespace {

bool separator(char c) noexcept { return c == '/' || (c == '\\' && host_path_form() == PathForm::Windows); }

std::size_t last_separator(std::string_view path) noexcept {
    return host_path_form() == PathForm::Windows ? path.find_last_of("/\\") : path.find_last_of('/');
}

}  // namespace

std::string join(std::string_view a, std::string_view b) {
    if (a.empty()) return std::string(b);
    if (b.empty()) return std::string(a);
    if (volume_prefix_length(b) > 0) return std::string(b);
    std::string r(a);
    if (!separator(r.back())) r += '/';
    r += separator(b.front()) ? b.substr(1) : b;
    return r;
}

std::string_view file_name(std::string_view path JAGE_LIFETIMEBOUND) noexcept {
    const auto pos = last_separator(path);
    return pos == std::string_view::npos ? path : path.substr(pos + 1);
}

std::string_view extension(std::string_view path JAGE_LIFETIMEBOUND) noexcept {
    const std::string_view name = file_name(path);
    const auto pos = name.find_last_of('.');
    return (pos == std::string_view::npos || pos == 0) ? std::string_view{} : name.substr(pos);
}

std::string_view parent_path(std::string_view path JAGE_LIFETIMEBOUND) noexcept {
    const std::size_t vol = volume_prefix_length(path);
    const auto pos = last_separator(path);
    if (pos == std::string_view::npos) return {};
    if (vol > 0 && pos < vol) return path.substr(0, vol);
    if (pos == 0) return path.substr(0, 1);
    return path.substr(0, pos);
}

namespace {
std::string folded_names(std::string p) {
    const std::size_t vol = volume_prefix_length(p);
    const bool absolute = vol > 0 || (!p.empty() && p.front() == '/');
    const bool network = vol == 0 && p.size() >= 3 && p[0] == '/' && p[1] == '/' && p[2] != '/';  // \\server\share keeps its two slashes
    const bool drive = vol == 0 && p.size() >= 2 && p[1] == ':';
    std::vector<std::string> parts;
    std::size_t i = vol;
    while (i <= p.size()) {
        const auto j = p.find('/', i);
        const std::string part = p.substr(i, (j == std::string::npos ? p.size() : j) - i);
        if (part == "..") {
            if (!parts.empty() && parts.back() != "..") parts.pop_back();
            else if (!absolute) parts.push_back("..");
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (j == std::string::npos) break;
        i = j + 1;
    }
    std::string out = vol > 0 ? p.substr(0, vol) : (absolute ? (network && !parts.empty() ? "//" : "/") : "");
    for (std::size_t k = 0; k < parts.size(); ++k) {
        if (k > 0) out += '/';
        out += parts[k];
    }
    if (out.empty()) return absolute ? "/" : ".";
    if (drive && out.size() == 2) out += '/';
    return out;
}
}  // namespace

std::string normalize(std::string_view path) {
    std::string p(path);
    for (char& c : p) if (c == '\\') c = '/';
    return folded_names(std::move(p));
}

std::string normalize_as_used(std::string_view path) { return host_path_form() == PathForm::Windows ? normalize(path) : folded_names(std::string(path)); }

bool is_file_url(std::string_view text) noexcept { return text.starts_with("file://"); }

bool file_url_path(std::string_view url, std::string& path, std::string& error) {
    path.clear();
    if (!is_file_url(url)) { error = "a file:// URL begins with file://"; return false; }
    url.remove_prefix(std::string_view("file://").size());
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < url.size(); ++i) {
        const int high = url[i] == '%' && i + 2 < url.size() ? digit(url[i + 1]) : -1, low = high < 0 ? -1 : digit(url[i + 2]);
        if (low >= 0 && high + low > 0) { path += static_cast<char>(high * 16 + low); i += 2; }  // git leaves %00 as it is
        else path += url[i];
    }
    const auto drive = [](std::string_view p) { return host_path_form() == PathForm::Windows && p.size() >= 2 && p[1] == ':'; };
    if (path.starts_with('[') || path.find("@[") != std::string::npos) {
        path.clear();
        error = "a file:// URL holds no host in brackets: git takes the path after them";
        return false;
    }
    const std::size_t slash = path.find('/');
    if (slash == std::string::npos && !drive(path)) { path.clear(); error = "a file:// URL names a path after its host"; return false; }
    if (slash == 0) {
        if (drive(std::string_view(path).substr(1))) path.erase(0, 1);
    } else if (!drive(path)) {
        if (host_path_form() == PathForm::Windows) path.insert(0, "//");
        else path.erase(0, slash);
    }
    return true;
}

std::string file_url(std::string_view path) {
    constexpr std::string_view kHex = "0123456789ABCDEF";
    std::string url = path.starts_with('/') ? "file://" : "file:///";
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte > ' ' && byte != 0x7f && std::string_view("%?#").find(c) == std::string_view::npos) url += c;
        else { url += '%'; url += kHex[byte >> 4]; url += kHex[byte & 15]; }
    }
    return url;
}

std::string absolute_path(std::string_view path) {
    if (path.empty()) return {};
    return normalize(is_absolute(path) ? std::string(path) : join(normalize(current_directory()), path));
}

}  // namespace jage::platform
