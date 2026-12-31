#include "jage/text/language.hpp"

#include <algorithm>

namespace jage::text {
namespace {
char lower_c(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
char upper_c(char c) noexcept { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; }
bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }
bool is_space(char c) noexcept { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

const char* const kRightToLeftBases[] = {"ar", "arc", "ckb", "dv", "fa", "he", "iw", "ji", "ks", "ku-Arab", "pa-Arab", "ps", "sd", "syr", "ug", "ur", "yi"};

bool is_canonical(std::string_view code) {
    std::size_t part_start = 0;
    for (std::size_t i = 0; i <= code.size(); ++i) {
        const bool end = i == code.size();
        if (!end && code[i] != '-') { const char c = code[i]; if (c == '_' || is_space(c)) return false; continue; }
        const std::size_t length = i - part_start;
        if (length == 0) return false;
        const int index = part_start == 0 ? 0 : 1;
        for (std::size_t j = part_start; j < i; ++j) {
            const char c = code[j];
            bool expect_upper;
            if (index == 0) expect_upper = false;
            else if (length == 4) expect_upper = j == part_start;
            else if (length == 2 || (length == 3 && is_digit(code[part_start]))) expect_upper = true;
            else expect_upper = false;
            if (expect_upper ? c != upper_c(c) : c != lower_c(c)) return false;
        }
        part_start = i + 1;
    }
    return true;
}

std::vector<std::string> split_dash(std::string_view s) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (true) { const std::size_t i = s.find('-', start); if (i == std::string_view::npos) { parts.emplace_back(s.substr(start)); return parts; } parts.emplace_back(s.substr(start, i - start)); start = i + 1; }
}

// Hans or Hant for Chinese codes with a script or a region; "" for bare "zh".
std::string chinese_script(const std::string& code) {
    const std::string l = language_lower_ascii(code);
    if (l.find("hant") != std::string::npos) return "Hant";
    if (l.find("hans") != std::string::npos) return "Hans";
    const std::vector<std::string> parts = split_dash(code);
    if (parts.size() < 2) return "";
    std::string region = parts.back();
    for (char& c : region) c = upper_c(c);
    if (region == "TW" || region == "HK" || region == "MO") return "Hant";
    if (region == "CN" || region == "SG" || region == "MY") return "Hans";
    return "";
}
}  // namespace

std::string language_lower_ascii(std::string_view s) { std::string r(s); for (char& c : r) c = lower_c(c); return r; }
bool language_equal_ascii(std::string_view a, std::string_view b) noexcept { if (a.size() != b.size()) return false; for (std::size_t i = 0; i < a.size(); ++i) if (lower_c(a[i]) != lower_c(b[i])) return false; return true; }

const char* opentype_language(std::string_view code) noexcept {
    const auto is = [&](std::string_view tag) {
        if (code.size() < tag.size() || (code.size() > tag.size() && code[tag.size()] != '-')) return false;
        for (std::size_t i = 0; i < tag.size(); ++i) if (lower_c(code[i]) != tag[i]) return false;
        return true;
    };
    if (is("ja")) return "JAN ";
    if (is("ko")) return "KOR ";
    if (is("th")) return "THA ";
    if (is("zh-hant") || is("zh-tw")) return "ZHT ";
    if (is("zh-hk")) return "ZHH ";
    if (is("zh")) return "ZHS ";
    if (is("tr")) return "TRK ";
    if (is("ro")) return "ROM ";
    if (is("vi")) return "VIT ";
    return "";
}

std::string language_normalize(std::string_view code) {
    if (code.empty()) return {};
    if (is_canonical(code)) return std::string(code);
    std::string trimmed(code);
    while (!trimmed.empty() && is_space(trimmed.front())) trimmed.erase(0, 1);
    while (!trimmed.empty() && is_space(trimmed.back())) trimmed.pop_back();
    for (char& c : trimmed) if (c == '_') c = '-';
    std::vector<std::string> parts = split_dash(trimmed);
    for (std::size_t i = 0; i < parts.size(); ++i) {
        std::string& part = parts[i];
        if (i == 0) for (char& c : part) c = lower_c(c);
        else if (part.size() == 4) { for (char& c : part) c = lower_c(c); part[0] = upper_c(part[0]); }
        else if (part.size() == 2 || (part.size() == 3 && is_digit(part[0]))) for (char& c : part) c = upper_c(c);
        else for (char& c : part) c = lower_c(c);
    }
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) { if (i > 0) out.push_back('-'); out += parts[i]; }
    return out;
}

bool language_equal(std::string_view a, std::string_view b) { return language_equal_ascii(language_normalize(a), language_normalize(b)); }
std::string language_base(std::string_view code) { const std::string n = language_normalize(code); const std::size_t dash = n.find('-'); return dash == std::string::npos ? n : n.substr(0, dash); }

bool language_is_right_to_left(std::string_view code) {
    const std::string n = language_normalize(code);
    auto in_set = [](std::string_view s) { for (const char* b : kRightToLeftBases) if (language_equal_ascii(b, s)) return true; return false; };
    if (in_set(n)) return true;
    const std::vector<std::string> parts = split_dash(n);
    if (parts.size() >= 2 && in_set(parts[0] + "-" + parts[1])) return true;
    return in_set(parts[0]);
}

bool language_has_joined_words(std::string_view code) { const std::string b = language_base(code); return b == "zh" || b == "ja" || b == "th"; }

int language_match_score(std::string_view wanted, std::string_view offered) {
    const std::string a = language_normalize(wanted), b = language_normalize(offered);
    if (a.empty() || b.empty()) return 0;
    if (language_equal_ascii(a, b)) return 3;
    if (!language_equal_ascii(language_base(a), language_base(b))) return 0;
    if (language_base(a) == "zh") { const std::string sa = chinese_script(a), sb = chinese_script(b); if (!sa.empty() && !sb.empty()) return sa == sb ? 2 : 0; }
    return 1;
}

const std::vector<SteamLanguage>& steam_languages() {
    static const std::vector<SteamLanguage> table = {
        {"Arabic", "العربية", "arabic", "ar", "ar"}, {"Bulgarian", "български език", "bulgarian", "bg", "bg"},
        {"Chinese (Simplified)", "简体中文", "schinese", "zh-CN", "zh-CN"}, {"Chinese (Traditional)", "繁體中文", "tchinese", "zh-TW", "zh-TW"},
        {"Czech", "čeština", "czech", "cs", "cs"}, {"Danish", "Dansk", "danish", "da", "da"}, {"Dutch", "Nederlands", "dutch", "nl", "nl"},
        {"English", "English", "english", "en", "en"}, {"Finnish", "Suomi", "finnish", "fi", "fi"}, {"French", "Français", "french", "fr", "fr"},
        {"German", "Deutsch", "german", "de", "de"}, {"Greek", "Ελληνικά", "greek", "el", "el"}, {"Hungarian", "Magyar", "hungarian", "hu", "hu"},
        {"Indonesian", "Bahasa Indonesia", "indonesian", "id", "id"}, {"Italian", "Italiano", "italian", "it", "it"}, {"Japanese", "日本語", "japanese", "ja", "ja"},
        {"Korean", "한국어", "koreana", "ko", "ko"}, {"Malay", "Bahasa Melayu", "malay", "ms", "ms"}, {"Norwegian", "Norsk", "norwegian", "no", "nb"},
        {"Polish", "Polski", "polish", "pl", "pl"}, {"Portuguese", "Português", "portuguese", "pt", "pt"}, {"Portuguese-Brazil", "Português-Brasil", "brazilian", "pt-BR", "pt-BR"},
        {"Romanian", "Română", "romanian", "ro", "ro"}, {"Russian", "Русский", "russian", "ru", "ru"}, {"Spanish-Spain", "Español-España", "spanish", "es", "es"},
        {"Spanish-Latin America", "Español-Latinoamérica", "latam", "es-419", "es-419"}, {"Swedish", "Svenska", "swedish", "sv", "sv"}, {"Thai", "ไทย", "thai", "th", "th"},
        {"Turkish", "Türkçe", "turkish", "tr", "tr"}, {"Ukrainian", "Українська", "ukrainian", "uk", "uk"}, {"Vietnamese", "Tiếng Việt", "vietnamese", "vi", "vi"},
    };
    return table;
}

const SteamLanguage* steam_language(std::string_view api_code) noexcept {
    std::string_view code = api_code;
    while (!code.empty() && is_space(code.front())) code.remove_prefix(1);
    while (!code.empty() && is_space(code.back())) code.remove_suffix(1);
    if (code.empty()) return nullptr;
    for (const SteamLanguage& l : steam_languages()) if (language_equal_ascii(l.api_code, code)) return &l;
    return nullptr;
}

std::string steam_to_language_code(std::string_view api_code) { const SteamLanguage* l = steam_language(api_code); return l != nullptr ? l->code : std::string(); }

std::string steam_to_api_code(std::string_view language_code) {
    const std::string normalized = language_normalize(language_code);
    if (normalized.empty()) return {};
    const std::vector<std::string> parts = split_dash(normalized);
    const std::string region = parts.size() > 1 ? parts.back() : std::string();
    auto preferred = [&](const SteamLanguage& c) {
        if (std::string_view(c.api_code) == "latam") return !region.empty() && region != "ES";
        if (std::string_view(c.api_code) == "brazilian") return region == "BR";
        return false;
    };
    std::string best;
    int best_score = 0;
    for (const SteamLanguage& l : steam_languages()) {
        const int score = std::max(language_match_score(normalized, l.code), language_match_score(normalized, l.web_api_code));
        if (score > best_score || (score == best_score && score > 0 && preferred(l))) { best = l.api_code; best_score = score; }
    }
    return best;
}

}  // namespace jage::text
