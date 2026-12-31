// Telemetry inspection CLI and MCP operations: event schema, consent state, delivery queue, redaction and endpoint checks (manual 51).
#include "jage/framework/telemetry_inspect.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "privacy_internal.hpp"
#include "jage/assets/http.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/mcp_caller.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/probes.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/player/reports.hpp"
#include "jage/schema/schema.hpp"

namespace jage::framework {
using namespace jage;
namespace json = core::json;

namespace {

constexpr std::size_t kMaxSchemaBytes = 256u * 1024u;
constexpr std::size_t kMaxConsentBytes = TelemetryQueueReport::kQueueBytesLimit + 4096u;
constexpr std::size_t kMaxProjectBytes = 512u * 1024u;
constexpr std::int64_t kSecondsPerDay = 86400;

std::string str_field(const json::Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f != nullptr && f->type() == json::Type::String ? f->as_string() : std::string{};
}

bool bool_field(const json::Value& v, std::string_view key) {
    const auto* f = v.find(key);
    return f != nullptr && f->type() == json::Type::Bool && f->as_bool();
}

int int_field(const json::Value& v, std::string_view key, int fallback, int limit) {
    const auto* f = v.find(key);
    return f != nullptr && f->type() == json::Type::Int && f->as_int() > 0 && f->as_int() <= limit ? static_cast<int>(f->as_int()) : fallback;
}

bool notice_present(const json::Value& config, std::string_view key) {
    const std::string value = str_field(config, key);
    return value.size() <= 8192u && value.find_first_not_of(" \t\n\r\f\v") != std::string::npos;
}

bool ascii_identifier(std::string_view s) noexcept {
    if (s.empty() || s.size() > 64u) return false;
    const auto is_alpha = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
    const auto is_body = [&](char c) { return is_alpha(c) || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'; };
    if (!is_alpha(s.front())) return false;
    for (char c : s) if (!is_body(c)) return false;
    return true;
}

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return out;
}

bool sensitive_field_name(std::string_view name) {
    const std::string low = lower_ascii(name);
    constexpr std::string_view exact[] = {
        "email", "mail", "password", "passwd", "pwd", "token", "apikey", "api_key", "secret",
        "credential", "credentials", "authorization", "auth", "cookie", "ip", "ipaddress", "ip_address",
        "phone", "address", "user", "username", "user_name", "player", "playername", "player_name",
        "account", "accountid", "account_id", "userid", "user_id", "playerid", "player_id",
        "character", "login", "loginid", "ssn", "chat", "whisper", "bearer", "dsn", "ticket", "sid", "signature",
    };
    for (std::string_view k : exact) if (low == k) return true;
    constexpr std::string_view suffixes[] = {
        "_token", "_secret", "_password", "_passwd", "_apikey", "_api_key", "_key", "_credential", "_credentials", "_email",
        "token", "secret", "password", "apikey",
    };
    for (std::string_view suf : suffixes)
        if (low.size() > suf.size() && low.ends_with(suf)) return true;
    return false;
}

bool hex_string(std::string_view s, std::size_t expected_len) noexcept {
    if (s.size() != expected_len) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

// Parse YYYY-MM-DDTHH:MM:SSZ into Unix epoch seconds without locale or libc timezone state.
bool parse_utc_seconds(std::string_view iso, std::int64_t& epoch_sec) noexcept {
    if (iso.size() != 20u || iso[4] != '-' || iso[7] != '-' || iso[10] != 'T' || iso[13] != ':' || iso[16] != ':' || iso[19] != 'Z') return false;
    auto digits = [&](std::size_t at, std::size_t len, int& out) noexcept {
        int val = 0;
        for (std::size_t i = 0; i < len; ++i) {
            const char c = iso[at + i];
            if (c < '0' || c > '9') return false;
            val = val * 10 + (c - '0');
        }
        out = val;
        return true;
    };
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (!digits(0, 4, year) || !digits(5, 2, month) || !digits(8, 2, day) || !digits(11, 2, hour) || !digits(14, 2, minute) || !digits(17, 2, second)) return false;
    if (year < 1970 || month < 1 || month > 12 || day < 1 || hour > 23 || minute > 59 || second > 59) return false;
    const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    constexpr int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    const int max_day = mdays[month - 1] + (month == 2 && leap ? 1 : 0);
    if (day > max_day) return false;
    std::int64_t y = year - (month <= 2 ? 1 : 0);
    const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
    const std::uint64_t yoe = static_cast<std::uint64_t>(y - era * 400);
    const std::uint64_t m = static_cast<std::uint64_t>(month);
    const std::uint64_t mp = m > 2u ? m - 3u : m + 9u;
    const std::uint64_t doy = (153u * mp + 2u) / 5u + static_cast<std::uint64_t>(day) - 1u;
    const std::uint64_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const std::int64_t days = era * 146097 + static_cast<std::int64_t>(doe) - 719468;
    epoch_sec = days * kSecondsPerDay + static_cast<std::int64_t>(hour) * 3600 + static_cast<std::int64_t>(minute) * 60 + static_cast<std::int64_t>(second);
    return true;
}

std::string safe_endpoint(std::string_view url) {
    if (url.empty()) return {};
    if (!telemetry::valid_endpoint(url)) return "[redacted]";
    assets::http::Url parsed;
    if (!assets::http::parse_url(url, parsed)) return "[redacted]";
    if (parsed.host.find('@') != std::string::npos || parsed.path.find('@') != std::string::npos) return "[redacted]";
    std::string out = parsed.secure ? "https://" : "http://";
    out += parsed.host;
    if ((parsed.secure && parsed.port != 443) || (!parsed.secure && parsed.port != 80)) out += ":" + std::to_string(parsed.port);
    out += parsed.path.empty() ? "/" : parsed.path;
    return out;
}

std::string field_type_from_schema(schema::Kind k) {
    switch (k) {
        case schema::Kind::Bool: return "bool";
        case schema::Kind::I8:
        case schema::Kind::I16:
        case schema::Kind::I32:
        case schema::Kind::I64:
        case schema::Kind::U8:
        case schema::Kind::U16:
        case schema::Kind::U32:
        case schema::Kind::U64: return "int";
        case schema::Kind::F32:
        case schema::Kind::F64: return "float";
        case schema::Kind::Enum: return "enum";
        case schema::Kind::Vec2:
        case schema::Kind::Vec3:
        case schema::Kind::Vec4:
        case schema::Kind::Quat:
        case schema::Kind::Color:
        case schema::Kind::StringId:
        case schema::Kind::EntityRef:
        case schema::Kind::AssetRef:
        case schema::Kind::Struct:
        case schema::Kind::Buffer:
        case schema::Kind::Vec3d:
        case schema::Kind::Quatd:
        case schema::Kind::LocalizedString:
        case schema::Kind::LocalizedAsset: return "string";
    }
    return "string";
}

std::vector<TelemetryEventSpec> builtin_events() {
    std::vector<TelemetryEventSpec> list;
    {
        TelemetryEventSpec e;
        e.name = "session_start";
        e.category = "usage";
        e.built_in = true;
        e.fields.push_back({"startedAt", "string", {}, false, false, 0.0, 0.0, 20});
        list.push_back(std::move(e));
    }
    {
        TelemetryEventSpec e;
        e.name = "session_end";
        e.category = "usage";
        e.built_in = true;
        e.fields.push_back({"seconds", "int", {}, true, false, 0.0, 0.0, 0});
        list.push_back(std::move(e));
    }
    {
        TelemetryEventSpec e;
        e.name = "usage";
        e.category = "usage";
        e.built_in = true;
        e.fields.push_back({"counters", "int", {}, true, true, 0.0, 1000000.0, 0});
        list.push_back(std::move(e));
    }
    {
        TelemetryEventSpec e;
        e.name = "accessibility";
        e.category = "usage";
        e.built_in = true;
        constexpr std::string_view bool_opts[] = {
            "reduceMotion", "focusMarker", "subtitles", "subtitleSpeakerNames", "soundCaptions", "monoAudio",
            "holdInsteadOfMash", "toggleInsteadOfHold", "haptics", "reduceHaptics", "screenShake", "cameraBob",
            "motionBlur", "autoCamera", "screenReader"};
        constexpr std::string_view num_opts[] = {
            "textSize", "contrastLevel", "subtitleSize", "subtitleBackground", "subtitleColor", "bindingListenSeconds", "cameraSpeed"};
        for (std::string_view k : bool_opts) e.fields.push_back({std::string(k), "bool", {}, false, false, 0.0, 0.0, 0});
        for (std::string_view k : num_opts) e.fields.push_back({std::string(k), "float", {}, false, false, 0.0, 0.0, 0});
        list.push_back(std::move(e));
    }
    {
        TelemetryEventSpec e;
        e.name = "crash_report";
        e.category = "crash";
        e.built_in = true;
        e.fields.push_back({"kind", "enum", {"fatal-exit", "unhandled", "unobserved-task", "exception", "unclean-exit", "error"}, false, false, 0.0, 0.0, 0});
        e.fields.push_back({"type", "string", {}, false, false, 0.0, 0.0, 80});
        e.fields.push_back({"message", "string", {}, false, false, 0.0, 0.0, 512});
        e.fields.push_back({"fingerprint", "string", {}, false, false, 0.0, 0.0, 16});
        e.fields.push_back({"count", "int", {}, true, true, 1.0, 1000000.0, 0});
        e.fields.push_back({"platform", "string", {}, false, false, 0.0, 0.0, 64});
        e.fields.push_back({"operatingSystem", "string", {}, false, false, 0.0, 0.0, 160});
        e.fields.push_back({"systemMemoryMB", "int", {}, true, false, 0.0, 0.0, 0});
        e.fields.push_back({"gameVersion", "string", {}, false, false, 0.0, 0.0, 64});
        e.fields.push_back({"frameworkVersion", "string", {}, false, false, 0.0, 0.0, 64});
        list.push_back(std::move(e));
    }
    return list;
}

bool read_project_telemetry(std::string_view project, json::Value& project_json, bool& framework_enabled, const json::Value*& telemetry_cfg, std::vector<TelemetryIssue>& issues) {
    framework_enabled = false;
    telemetry_cfg = nullptr;
    if (project.empty()) return true;
    const std::string root = platform::normalize(project);
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_below(root, "project.json", kMaxProjectBytes, bytes) || bytes.empty()) {
        issues.push_back({{}, "project", "cannot read project.json", true});
        return false;
    }
    json::ParseError perr;
    if (!json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, project_json, perr) || project_json.type() != json::Type::Object) {
        issues.push_back({{}, "project", "invalid project.json: " + perr.message, true});
        return false;
    }
    const auto* settings = project_json.find("settings");
    if (settings != nullptr && settings->type() == json::Type::Object) {
        framework_enabled = bool_field(*settings, "framework");
        const auto* tel = settings->find("telemetry");
        if (tel != nullptr && tel->type() == json::Type::Object) telemetry_cfg = tel;
    }
    return true;
}

std::string project_product_name(const json::Value* proj_json) {
    if (proj_json == nullptr || proj_json->type() != json::Type::Object) return {};
    if (const auto* settings = proj_json->find("settings"); settings != nullptr && settings->type() == json::Type::Object) {
        if (const auto* player = settings->find("player"); player != nullptr && player->type() == json::Type::Object) {
            const std::string pname = str_field(*player, "product_name");
            if (!pname.empty() && pname != "__NAME__") return pname;
        }
    }
    const std::string name = str_field(*proj_json, "name");
    return (name.empty() || name == "__NAME__") ? std::string{} : name;
}

std::string resolve_base_data_dir(std::string_view data_dir, const json::Value* proj_json) {
    if (!data_dir.empty()) return platform::normalize(data_dir);
    const std::string product = project_product_name(proj_json);
    if (product.empty()) return {};
    return platform::role_data_directory(product, platform::ProcessRole::Client);
}

std::string resolve_privacy_dir(std::string_view data_dir, const json::Value* proj_json) {
    const std::string base = resolve_base_data_dir(data_dir, proj_json);
    if (base.empty()) return {};
    if (platform::is_regular_file(platform::join(base, "consent.json"))) return base;
    return platform::join(base, "jage-privacy");
}

std::string resolve_reports_dir(std::string_view data_dir, const json::Value* proj_json) {
    const std::string base = resolve_base_data_dir(data_dir, proj_json);
    if (base.empty()) return {};
    const std::string nested = platform::join(base, "jage-reports");
    return platform::is_directory(nested) ? nested : std::string{};
}

// Scrub multi-line or large inputs line-by-line so files above 8 KiB are scrubbed cleanly instead of collapsing to "[redacted]".
std::string scrub_text_bounded(std::string_view raw) {
    if (raw.size() <= 8192u && raw.find('\n') == std::string_view::npos) return telemetry::scrub(raw);
    std::string out;
    out.reserve(raw.size());
    std::size_t pos = 0;
    while (pos <= raw.size()) {
        const std::size_t nl = raw.find('\n', pos);
        const std::size_t line_end = nl == std::string_view::npos ? raw.size() : nl;
        std::string_view line = raw.substr(pos, line_end - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        std::size_t chunk_pos = 0;
        while (chunk_pos < line.size()) {
            std::size_t take = std::min<std::size_t>(8000u, line.size() - chunk_pos);
            if (chunk_pos + take < line.size()) {
                // Step back to a UTF-8 lead byte and prefer whitespace if nearby so tokens are not split mid-identifier.
                while (take > 1u && (static_cast<unsigned char>(line[chunk_pos + take]) & 0xC0u) == 0x80u) --take;
                std::size_t ws = take;
                while (ws > 1u && take - ws < 256u && static_cast<unsigned char>(line[chunk_pos + ws - 1u]) > 32u) --ws;
                if (ws > 1u && static_cast<unsigned char>(line[chunk_pos + ws - 1u]) <= 32u) take = ws;
            }
            out += telemetry::scrub(line.substr(chunk_pos, take));
            chunk_pos += take;
        }
        if (nl == std::string_view::npos) break;
        out += '\n';
        pos = nl + 1u;
    }
    return out;
}

bool valid_project_telemetry(const json::Value& config, TelemetryConsentReport& out, std::string& full_policy) {
    out.self_hosted_eu = bool_field(config, "selfHostedEu");
    const std::string url = str_field(config, "endpoint");
    out.endpoint_valid = telemetry::valid_endpoint(url);
    out.safe_endpoint = safe_endpoint(url);
    const std::string token = str_field(config, "apiKey");
    out.api_key_configured = !token.empty();
    out.api_key_valid = token.size() <= 1024u && std::all_of(token.begin(), token.end(), [](unsigned char c) { return c > 32 && c < 127; });
    out.controller_present = notice_present(config, "controller");
    out.privacy_contact_present = notice_present(config, "privacyContact");
    const bool version_ok = !config.find("privacyVersion") || int_field(config, "privacyVersion", 0, 1000000) != 0;
    out.privacy_version = int_field(config, "privacyVersion", 1, 1000000);
    out.retention_days = int_field(config, "retentionDays", 90, 3650);
    out.flush_interval_seconds = int_field(config, "flushIntervalSeconds", 30, 3600);
    out.capture_errors = bool_field(config, "captureErrors");

    if (!out.self_hosted_eu) out.issues.push_back({{}, "selfHostedEu", "selfHostedEu must be true to enable telemetry", false});
    if (!url.empty() && !out.endpoint_valid) out.issues.push_back({{}, "endpoint", "endpoint must use HTTPS (or loopback HTTP) without query, fragment or credentials", false});
    if (!out.api_key_valid) out.issues.push_back({{}, "apiKey", "apiKey must be printable ASCII up to 1024 bytes", false});
    if (out.self_hosted_eu && !out.controller_present) out.issues.push_back({{}, "controller", "controller notice text is missing", false});
    if (out.self_hosted_eu && !out.privacy_contact_present) out.issues.push_back({{}, "privacyContact", "privacyContact notice text is missing", false});
    if (!version_ok) out.issues.push_back({{}, "privacyVersion", "privacyVersion must be an integer between 1 and 1000000", false});

    out.configured = out.framework_enabled && out.self_hosted_eu && out.endpoint_valid && out.api_key_valid &&
                     out.controller_present && out.privacy_contact_present && version_ok;
    if (out.configured) {
        full_policy = core::sha256(json::write_line(config)).hex();
        out.policy_prefix = full_policy.substr(0, 16);
    }
    return out.configured;
}

json::Array issues_json(const std::vector<TelemetryIssue>& issues) {
    json::Array arr;
    for (const TelemetryIssue& i : issues)
        arr.emplace_back(json::Object{{"event", json::Value(i.event)}, {"field", json::Value(i.field)},
                                      {"message", json::Value(i.message)}, {"error", json::Value(i.error)}});
    return arr;
}

bool parse_custom_schema_text(std::string_view text, std::set<std::string>& seen_names, TelemetrySchemaReport& out) {
    json::Value doc;
    json::ParseError perr;
    if (!json::parse(text, doc, perr) || doc.type() != json::Type::Object) {
        out.issues.push_back({{}, {}, "invalid schema JSON: " + perr.message, true});
        return false;
    }
    const auto* ver = doc.find("version");
    if (ver == nullptr || ver->type() != json::Type::Int || ver->as_int() != 1) {
        out.issues.push_back({{}, "version", "unsupported schema version: expected 1", true});
    }
    const auto* evs = doc.find("events");
    if (evs == nullptr || evs->type() != json::Type::Array) {
        out.issues.push_back({{}, "events", "schema must contain an 'events' array", true});
        return false;
    }
    for (std::size_t ei = 0; ei < evs->as_array().size(); ++ei) {
        const json::Value& ev = evs->as_array()[ei];
        const std::string fallback_ev = "events[" + std::to_string(ei) + "]";
        if (ev.type() != json::Type::Object) {
            out.issues.push_back({fallback_ev, {}, "event entry must be a JSON object", true});
            continue;
        }
        const std::string name = str_field(ev, "name");
        if (!ascii_identifier(name)) {
            out.issues.push_back({name.empty() ? fallback_ev : name, "name", "event name must be a 1..64 char ASCII identifier", true});
            continue;
        }
        if (!seen_names.insert(name).second) {
            out.issues.push_back({name, "name", "duplicate event name", true});
            continue;
        }
        std::string cat = "usage";
        if (const auto* cf = ev.find("category"); cf != nullptr) {
            if (cf->type() != json::Type::String || (cf->as_string() != "usage" && cf->as_string() != "crash")) {
                out.issues.push_back({name, "category", "invalid category: expected 'usage' or 'crash'", true});
            } else {
                cat = cf->as_string();
            }
        }
        std::uint32_t event_ver = 1;
        if (const auto* vf = ev.find("version"); vf != nullptr) {
            if (vf->type() != json::Type::Int || vf->as_int() < 1 || vf->as_int() > 1000000) {
                out.issues.push_back({name, "version", "event version must be an integer between 1 and 1000000", true});
            } else {
                event_ver = static_cast<std::uint32_t>(vf->as_int());
            }
        }
        TelemetryEventSpec spec;
        spec.name = name;
        spec.category = std::move(cat);
        spec.version = event_ver;
        spec.built_in = false;
        if (const auto* ff = ev.find("fields"); ff != nullptr) {
            if (ff->type() != json::Type::Array) {
                out.issues.push_back({name, "fields", "fields must be an array", true});
            } else {
                std::set<std::string> seen_fields;
                for (std::size_t fi = 0; fi < ff->as_array().size(); ++fi) {
                    const json::Value& f = ff->as_array()[fi];
                    const std::string fallback_f = "fields[" + std::to_string(fi) + "]";
                    if (f.type() != json::Type::Object) {
                        out.issues.push_back({name, fallback_f, "field entry must be a JSON object", true});
                        continue;
                    }
                    const std::string fname = str_field(f, "name");
                    if (!ascii_identifier(fname)) {
                        out.issues.push_back({name, fname.empty() ? fallback_f : fname, "field name must be a 1..64 char ASCII identifier", true});
                        continue;
                    }
                    if (!seen_fields.insert(fname).second) {
                        out.issues.push_back({name, fname, "duplicate field name", true});
                        continue;
                    }
                    if (sensitive_field_name(fname)) {
                        out.issues.push_back({name, fname, "field name is disallowed for telemetry: may carry personal data or credentials", true});
                        continue;
                    }
                    const std::string ftype = str_field(f, "type");
                    if (ftype != "bool" && ftype != "int" && ftype != "float" && ftype != "string" && ftype != "enum") {
                        out.issues.push_back({name, fname, "invalid field type: expected bool, int, float, string or enum", true});
                        continue;
                    }
                    TelemetryFieldSpec fspec;
                    fspec.name = fname;
                    fspec.type = ftype;
                    if (ftype == "enum") {
                        const auto* vals = f.find("values");
                        if (vals == nullptr || vals->type() != json::Type::Array || vals->as_array().empty()) {
                            out.issues.push_back({name, fname, "enum field requires a non-empty 'values' array", true});
                        } else {
                            std::set<std::string> seen_vals;
                            for (const json::Value& v : vals->as_array()) {
                                if (v.type() != json::Type::String || v.as_string().empty() || !seen_vals.insert(v.as_string()).second) {
                                    out.issues.push_back({name, fname, "enum values must be unique non-empty strings", true});
                                } else {
                                    fspec.values.push_back(v.as_string());
                                }
                            }
                        }
                    }
                    if (const auto* mn = f.find("min"); mn != nullptr) {
                        if (!mn->is_number() || !std::isfinite(mn->as_double())) out.issues.push_back({name, fname, "min must be a finite number", true});
                        else { fspec.has_min = true; fspec.min_value = mn->as_double(); }
                    }
                    if (const auto* mx = f.find("max"); mx != nullptr) {
                        if (!mx->is_number() || !std::isfinite(mx->as_double())) out.issues.push_back({name, fname, "max must be a finite number", true});
                        else { fspec.has_max = true; fspec.max_value = mx->as_double(); }
                    }
                    if (fspec.has_min && fspec.has_max && fspec.min_value > fspec.max_value)
                        out.issues.push_back({name, fname, "min must not exceed max", true});
                    if (const auto* ml = f.find("maxLength"); ml != nullptr) {
                        if (ml->type() != json::Type::Int || ml->as_int() < 1 || ml->as_int() > 512)
                            out.issues.push_back({name, fname, "maxLength must be an integer between 1 and 512", true});
                        else
                            fspec.max_length = static_cast<std::uint32_t>(ml->as_int());
                    }
                    spec.fields.push_back(std::move(fspec));
                }
            }
        }
        out.events.push_back(std::move(spec));
    }
    return std::none_of(out.issues.begin(), out.issues.end(), [](const TelemetryIssue& i) { return i.error; });
}

bool valid_crash_kind(std::string_view kind) noexcept {
    return kind == "fatal-exit" || kind == "unhandled" || kind == "unobserved-task" ||
           kind == "exception" || kind == "unclean-exit" || kind == "error";
}

bool read_bounded_file(std::string_view path, std::string& out) {
    out.clear();
    std::vector<std::uint8_t> bytes;
    const std::string norm = platform::normalize(path);
    const std::string parent(platform::parent_path(norm));
    const std::string dir = parent.empty() ? std::string(".") : parent;
    const std::string leaf(platform::file_name(norm));
    if (leaf.empty() || !platform::read_file_below(dir, leaf, kMaxSchemaBytes, bytes)) return false;
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

bool read_bounded_stdin(std::string& out) {
    out.clear();
    char buf[4096];
    while (true) {
        const std::size_t got = std::fread(buf, 1, sizeof buf, stdin);
        if (got == 0) break;
        if (out.size() + got > kMaxSchemaBytes) return false;
        out.append(buf, got);
    }
    return !std::ferror(stdin);
}

int telemetry_command(std::span<const std::string_view> args) {
    const std::string_view usage =
        "usage: jage telemetry schema [--project <dir>] [--schema <file>] [--event <name>] [--json]\n"
        "       jage telemetry consent [--project <dir>] [--data <dir>] [--json]\n"
        "       jage telemetry queue [--project <dir>] [--data <dir>] [--json]\n"
        "       jage telemetry scrub [--text <text>] [--file <path>] [--stdin] [--json]\n"
        "       jage telemetry check --endpoint <url> [--json]\n"
        "       jage telemetry list [--json]\n"
        "       jage telemetry inspector [<event>] [--out <file>]\n"
        "       jage telemetry docs [--out <file>]\n"
        "       jage telemetry generate --cpp|--csharp [--out <file>]\n"
        "       jage telemetry validate <event> (--payload <json> | --payload-file <path>) [--json]\n";
    if (args.empty()) { core::command_result(usage); return 2; }
    const std::string_view op = args[0];
    std::string project, schema_file, event_name, data_dir, text_arg, scrub_file, endpoint, out_file, payload, payload_file, target;
    bool json_out = false, use_stdin = false, gen_cpp = false, gen_csharp = false;
    bool has_text = false, has_endpoint = false, has_payload = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool has_val = i + 1 < args.size();
        if (a == "--project" && has_val) project = std::string(args[++i]);
        else if (a == "--schema" && has_val) schema_file = std::string(args[++i]);
        else if (a == "--event" && has_val) event_name = std::string(args[++i]);
        else if (a == "--data" && has_val) data_dir = std::string(args[++i]);
        else if (a == "--text" && has_val) { text_arg = std::string(args[++i]); has_text = true; }
        else if (a == "--file" && has_val) scrub_file = std::string(args[++i]);
        else if (a == "--stdin") use_stdin = true;
        else if (a == "--endpoint" && has_val) { endpoint = std::string(args[++i]); has_endpoint = true; }
        else if (a == "--out" && has_val) out_file = std::string(args[++i]);
        else if (a == "--cpp") gen_cpp = true;
        else if (a == "--csharp") gen_csharp = true;
        else if (a == "--payload" && has_val) { payload = std::string(args[++i]); has_payload = true; }
        else if (a == "--payload-file" && has_val) { payload_file = std::string(args[++i]); }
        else if (a == "--json") json_out = true;
        else if (!a.starts_with("--") && target.empty() && (op == "inspector" || op == "validate")) target = std::string(a);
        else { core::command_result("telemetry: unknown or incomplete option " + std::string(a) + "\n"); return 2; }
    }

    const bool has_gen_opts = !out_file.empty() || gen_cpp || gen_csharp || has_payload || !payload_file.empty() || !target.empty();
    const bool has_inspect_opts = !project.empty() || !schema_file.empty() || !event_name.empty() || !data_dir.empty() ||
                                  has_text || !scrub_file.empty() || use_stdin || has_endpoint;
    const auto emit_output = [&](const std::string& text) -> int {
        if (!out_file.empty()) {
            if (!platform::write_text(out_file, text)) { core::command_result("cannot write " + out_file + "\n"); return 1; }
            return 0;
        }
        core::command_result(text);
        return 0;
    };

    if (op == "schema") {
        if (!data_dir.empty() || has_text || !scrub_file.empty() || use_stdin || has_endpoint || has_gen_opts) { core::command_result(usage); return 2; }
        TelemetrySchemaReport r;
        const bool ok = inspect_telemetry_schema(project, schema_file, event_name, r);
        core::command_result(json_out ? json::write(r.json()) + "\n" : r.text());
        return ok ? 0 : 1;
    }
    if (op == "consent") {
        if (!schema_file.empty() || !event_name.empty() || has_text || !scrub_file.empty() || use_stdin || has_endpoint || has_gen_opts) { core::command_result(usage); return 2; }
        TelemetryConsentReport r;
        const bool ok = inspect_telemetry_consent(project, data_dir, r);
        core::command_result(json_out ? json::write(r.json()) + "\n" : r.text());
        return ok ? 0 : 1;
    }
    if (op == "queue") {
        if (!schema_file.empty() || !event_name.empty() || has_text || !scrub_file.empty() || use_stdin || has_endpoint || has_gen_opts) { core::command_result(usage); return 2; }
        TelemetryQueueReport r;
        const bool ok = inspect_telemetry_queue(project, data_dir, r);
        core::command_result(json_out ? json::write(r.json()) + "\n" : r.text());
        return ok ? 0 : 1;
    }
    if (op == "scrub") {
        const int sources = (has_text ? 1 : 0) + (!scrub_file.empty() ? 1 : 0) + (use_stdin ? 1 : 0);
        if (sources != 1 || !project.empty() || !schema_file.empty() || !event_name.empty() || !data_dir.empty() || has_endpoint || has_gen_opts) {
            core::command_result(usage);
            return 2;
        }
        std::string raw = text_arg;
        if (!scrub_file.empty()) {
            if (!read_bounded_file(scrub_file, raw)) { core::command_result("telemetry: cannot read scrub input file\n"); return 1; }
        } else if (use_stdin) {
            if (core::mcp_call()) { core::command_result("telemetry: --stdin is not available over MCP; use --text or --file\n"); return 2; }
            if (!read_bounded_stdin(raw)) { core::command_result("telemetry: cannot read scrub input from stdin\n"); return 1; }
        }
        const std::string clean = scrub_text_bounded(raw);
        if (json_out) core::command_result(json::write(json::Value(json::Object{{"text", json::Value(clean)}})) + "\n");
        else core::command_result(clean + "\n");
        return 0;
    }
    if (op == "check") {
        if (!has_endpoint || !project.empty() || !schema_file.empty() || !event_name.empty() || !data_dir.empty() || has_text || !scrub_file.empty() || use_stdin || has_gen_opts) {
            core::command_result(usage);
            return 2;
        }
        const bool ok = telemetry::valid_endpoint(endpoint);
        if (json_out) core::command_result(json::write(json::Value(json::Object{{"valid", json::Value(ok)}})) + "\n");
        else core::command_result(ok ? "valid\n" : "invalid\n");
        return ok ? 0 : 1;
    }
    if (op == "list") {
        if (has_inspect_opts || has_gen_opts) { core::command_result(usage); return 2; }
        std::vector<const schema::Type*> list;
        for (const schema::Type* t : schema::types()) if (t->is_telemetry && !t->internal) list.push_back(t);
        std::sort(list.begin(), list.end(), [](const schema::Type* a, const schema::Type* b) { return a->name < b->name; });
        if (json_out) {
            json::Array arr;
            for (const schema::Type* t : list) {
                arr.emplace_back(json::Object{
                    {"name", json::Value(std::string(t->name))},
                    {"version", json::Value(static_cast<std::uint64_t>(t->version))},
                    {"category", json::Value(std::string(schema::telemetry_category_name(t->telemetry_category)))},
                    {"doc", json::Value(std::string(t->doc))}});
            }
            return emit_output(json::write(json::Value(json::Object{{"events", json::Value(std::move(arr))}})) + "\n");
        }
        std::string text;
        for (const schema::Type* t : list)
            text += std::string(t->name) + "\tv" + std::to_string(t->version) + "\t" + std::string(schema::telemetry_category_name(t->telemetry_category)) + "\n";
        return emit_output(text);
    }
    if (op == "inspector") {
        if (has_inspect_opts || gen_cpp || gen_csharp || has_payload || !payload_file.empty() || json_out) { core::command_result(usage); return 2; }
        json::Value doc = schema::telemetry_inspector_json(false);
        if (!target.empty()) {
            const json::Value* evs = doc.find("events");
            const json::Value* found = nullptr;
            if (evs != nullptr && evs->type() == json::Type::Array)
                for (const json::Value& e : evs->as_array())
                    if (const json::Value* n = e.find("name"); n != nullptr && n->as_string() == target) { found = &e; break; }
            if (found == nullptr) { core::command_result("unknown telemetry event: " + target + "\n"); return 1; }
            return emit_output(json::write(*found) + "\n");
        }
        return emit_output(json::write(doc) + "\n");
    }
    if (op == "docs") {
        if (has_inspect_opts || gen_cpp || gen_csharp || has_payload || !payload_file.empty() || !target.empty() || json_out) { core::command_result(usage); return 2; }
        std::string md;
        schema::docs_telemetry_reference(md, false);
        return emit_output(md);
    }
    if (op == "generate") {
        if (has_inspect_opts || has_payload || !payload_file.empty() || !target.empty() || json_out || gen_cpp == gen_csharp) {
            core::command_result(gen_cpp == gen_csharp ? "pass exactly one of --cpp or --csharp\n" : std::string(usage));
            return 2;
        }
        std::string code;
        if (gen_cpp) schema::docs_telemetry_cpp(code, false);
        else schema::docs_telemetry_csharp(code, false);
        return emit_output(code);
    }
    if (op == "validate") {
        const bool has_pf = !payload_file.empty();
        if (has_inspect_opts || gen_cpp || gen_csharp || !out_file.empty() || target.empty() || has_payload == has_pf) { core::command_result(usage); return 2; }
        if (has_pf) {
            std::string file_text;
            if (!read_bounded_file(payload_file, file_text)) { core::command_result("cannot read " + payload_file + "\n"); return 1; }
            payload = std::move(file_text);
        }
        const schema::Type* type = schema::find_type(target);
        std::vector<schema::Issue> issues;
        bool ok = false;
        json::Value canonical;
        if (type == nullptr || !type->is_telemetry) {
            issues.push_back(schema::Issue{target, {}, "undeclared telemetry event", true});
        } else {
            json::Value parsed;
            json::ParseError perr;
            if (!json::parse(payload, parsed, perr)) {
                issues.push_back(schema::Issue{target, {}, "invalid JSON: " + perr.message, true});
            } else {
                std::vector<char> scratch(type->size);
                if (type->trivial || type->copy == nullptr) std::memcpy(scratch.data(), type->defaults, type->size);
                else type->copy(scratch.data(), type->defaults);
                ok = schema::telemetry_from_json(*type, parsed, scratch.data(), issues) &&
                     schema::telemetry_to_json(*type, scratch.data(), canonical, issues);
                if (!type->trivial && type->destroy != nullptr) type->destroy(scratch.data());
            }
        }
        if (json_out) {
            json::Array iss;
            for (const schema::Issue& i : issues)
                iss.emplace_back(json::Object{{"type", json::Value(i.type)}, {"field", json::Value(i.field)},
                                              {"message", json::Value(i.message)}, {"error", json::Value(i.error)}});
            json::Object res{{"ok", json::Value(ok)}, {"issues", json::Value(std::move(iss))}};
            if (ok) res.emplace_back("data", std::move(canonical));
            core::command_result(json::write(json::Value(std::move(res))) + "\n");
        } else if (ok) {
            core::command_result("valid " + target + "\n");
        } else {
            std::string msg;
            for (const schema::Issue& i : issues)
                msg += i.type + (i.field.empty() ? "" : ".") + i.field + ": " + i.message + "\n";
            core::command_result(msg);
        }
        return ok ? 0 : 1;
    }
    core::command_result(usage);
    return 2;
}

bool probe_telemetry_cli() {
    TelemetrySchemaReport schema_rep;
    if (!inspect_telemetry_schema({}, {}, {}, schema_rep) || !schema_rep.ok || schema_rep.events.empty()) return false;
    const std::string out = schema_rep.text();
    return out.find("session_start") != std::string::npos && telemetry::scrub("token=secret123") == "[redacted]";
}

}  // namespace

json::Value TelemetrySchemaReport::json() const {
    json::Array evs;
    for (const TelemetryEventSpec& e : events) {
        json::Array fs;
        for (const TelemetryFieldSpec& f : e.fields) {
            json::Object fo{{"name", json::Value(f.name)}, {"type", json::Value(f.type)}};
            if (!f.values.empty()) {
                json::Array vals;
                for (const std::string& v : f.values) vals.emplace_back(v);
                fo.emplace_back("values", json::Value(std::move(vals)));
            }
            if (f.has_min) fo.emplace_back("min", json::Value(f.min_value));
            if (f.has_max) fo.emplace_back("max", json::Value(f.max_value));
            if (f.max_length > 0) fo.emplace_back("maxLength", json::Value(static_cast<std::uint64_t>(f.max_length)));
            fs.emplace_back(std::move(fo));
        }
        evs.emplace_back(json::Object{{"name", json::Value(e.name)}, {"category", json::Value(e.category)},
                                      {"version", json::Value(static_cast<std::uint64_t>(e.version))},
                                      {"builtIn", json::Value(e.built_in)}, {"fields", json::Value(std::move(fs))}});
    }
    return json::Value(json::Object{{"ok", json::Value(ok)}, {"schemaVersion", json::Value(static_cast<std::uint64_t>(schema_version))},
                                    {"source", json::Value(schema_source)}, {"events", json::Value(std::move(evs))},
                                    {"issues", json::Value(issues_json(issues))}});
}

std::string TelemetrySchemaReport::text() const {
    std::string out = "telemetry schema v" + std::to_string(schema_version) + " (" + (ok ? "ok" : "invalid") + ", " + std::to_string(events.size()) + " events)\n";
    for (const TelemetryEventSpec& e : events)
        out += "  " + e.name + " [" + e.category + ", v" + std::to_string(e.version) + (e.built_in ? ", built-in" : ", project") + ", " + std::to_string(e.fields.size()) + " fields]\n";
    for (const TelemetryIssue& i : issues)
        out += "  " + std::string(i.error ? "error" : "warning") + ": " + (i.event.empty() ? std::string() : i.event + (i.field.empty() ? "" : ".")) + i.field + (i.event.empty() && i.field.empty() ? "" : ": ") + i.message + "\n";
    return out;
}

json::Value TelemetryConsentReport::json() const {
    return json::Value(json::Object{
        {"ok", json::Value(ok)},
        {"frameworkEnabled", json::Value(framework_enabled)},
        {"selfHostedEu", json::Value(self_hosted_eu)},
        {"configured", json::Value(configured)},
        {"endpointValid", json::Value(endpoint_valid)},
        {"endpoint", json::Value(safe_endpoint)},
        {"apiKeyConfigured", json::Value(api_key_configured)},
        {"apiKeyValid", json::Value(api_key_valid)},
        {"controllerPresent", json::Value(controller_present)},
        {"privacyContactPresent", json::Value(privacy_contact_present)},
        {"privacyVersion", json::Value(privacy_version)},
        {"retentionDays", json::Value(retention_days)},
        {"flushIntervalSeconds", json::Value(flush_interval_seconds)},
        {"captureErrors", json::Value(capture_errors)},
        {"policyPrefix", json::Value(policy_prefix)},
        {"consentFilePresent", json::Value(consent_file_present)},
        {"consentValid", json::Value(consent_valid)},
        {"policyMatches", json::Value(policy_matches)},
        {"answered", json::Value(answered)},
        {"crashes", json::Value(crashes)},
        {"usage", json::Value(usage)},
        {"consentedAt", json::Value(consented_at)},
        {"uncleanExitPending", json::Value(unclean_exit_pending)},
        {"queuedItems", json::Value(queued_items)},
        {"issues", json::Value(issues_json(issues))},
    });
}

std::string TelemetryConsentReport::text() const {
    std::string out = "telemetry consent (" + std::string(ok ? "ok" : "invalid") + "): configured=" + (configured ? "true" : "false") +
                      ", answered=" + (answered ? "true" : "false") + ", crashes=" + (crashes ? "true" : "false") +
                      ", usage=" + (usage ? "true" : "false") + ", policyMatches=" + (policy_matches ? "true" : "false") +
                      ", queuedItems=" + std::to_string(queued_items) + "\n";
    if (!safe_endpoint.empty()) out += "  endpoint: " + safe_endpoint + " (valid=" + (endpoint_valid ? "true" : "false") + ")\n";
    out += "  apiKeyConfigured=" + std::string(api_key_configured ? "true" : "false") + ", apiKeyValid=" + (api_key_valid ? "true" : "false") +
           ", retentionDays=" + std::to_string(retention_days) + "\n";
    for (const TelemetryIssue& i : issues)
        out += "  " + std::string(i.error ? "error" : "warning") + ": " + (i.field.empty() ? std::string() : i.field + ": ") + i.message + "\n";
    return out;
}

json::Value TelemetryQueueReport::json() const {
    json::Array list;
    for (const TelemetryQueueEntry& e : entries) {
        json::Object eo{
            {"index", json::Value(e.index)},
            {"idPrefix", json::Value(e.id_prefix)},
            {"category", json::Value(e.category)},
            {"name", json::Value(e.name)},
            {"time", json::Value(e.time)},
            {"expired", json::Value(e.expired)},
            {"consented", json::Value(e.consented)},
            {"bytes", json::Value(e.bytes)},
        };
        if (e.category == "crash") {
            eo.emplace_back("fingerprint", json::Value(e.fingerprint));
            eo.emplace_back("repeatCount", json::Value(e.repeat_count));
            eo.emplace_back("logLineCount", json::Value(e.log_line_count));
            eo.emplace_back("hasStackTrace", json::Value(e.has_stack_trace));
        } else {
            json::Array keys;
            for (const std::string& k : e.property_keys) keys.emplace_back(k);
            eo.emplace_back("propertyCount", json::Value(e.property_count));
            eo.emplace_back("propertyKeys", json::Value(std::move(keys)));
        }
        list.emplace_back(std::move(eo));
    }
    return json::Value(json::Object{
        {"ok", json::Value(ok)},
        {"exists", json::Value(exists)},
        {"valid", json::Value(valid)},
        {"policyMatches", json::Value(policy_matches)},
        {"retentionDays", json::Value(retention_days)},
        {"itemCount", json::Value(item_count)},
        {"eventCount", json::Value(event_count)},
        {"crashCount", json::Value(crash_count)},
        {"totalBytes", json::Value(total_bytes)},
        {"queueBytesLimit", json::Value(kQueueBytesLimit)},
        {"queueItemsLimit", json::Value(kQueueItemsLimit)},
        {"batchSizeLimit", json::Value(kBatchSizeLimit)},
        {"withinLimits", json::Value(within_limits)},
        {"expiredCount", json::Value(expired_count)},
        {"unconsentedCount", json::Value(unconsented_count)},
        {"duplicateIdCount", json::Value(duplicate_id_count)},
        {"malformedCount", json::Value(malformed_count)},
        {"reportQueueCount", json::Value(report_queue_count)},
        {"reportQueueBytes", json::Value(report_queue_bytes)},
        {"entries", json::Value(std::move(list))},
        {"issues", json::Value(issues_json(issues))},
    });
}

std::string TelemetryQueueReport::text() const {
    std::string out = "telemetry queue (" + std::string(ok ? "ok" : "invalid") + "): items=" + std::to_string(item_count) +
                      " (events=" + std::to_string(event_count) + ", crashes=" + std::to_string(crash_count) + "), bytes=" +
                      std::to_string(total_bytes) + "/" + std::to_string(kQueueBytesLimit) + ", expired=" + std::to_string(expired_count) +
                      ", unconsented=" + std::to_string(unconsented_count) + ", duplicates=" + std::to_string(duplicate_id_count) +
                      ", reportQueue=" + std::to_string(report_queue_count) + "\n";
    for (const TelemetryQueueEntry& e : entries)
        out += "  #" + std::to_string(e.index) + " " + (e.id_prefix.empty() ? "--------" : e.id_prefix) + " [" + e.category + "] " + e.name +
               " (" + std::to_string(e.bytes) + " B, consented=" + (e.consented ? "true" : "false") + ", expired=" + (e.expired ? "true" : "false") + ")\n";
    for (const TelemetryIssue& i : issues)
        out += "  " + std::string(i.error ? "error" : "warning") + ": " + (i.field.empty() ? std::string() : i.field + ": ") + i.message + "\n";
    return out;
}

bool inspect_telemetry_schema(std::string_view project, std::string_view schema_file, std::string_view event_filter, TelemetrySchemaReport& out) {
    JAGE_PROFILE_ZONE("framework.telemetry.inspect", "framework");
    out = TelemetrySchemaReport{};
    out.events = builtin_events();
    std::set<std::string> seen;
    for (const TelemetryEventSpec& e : out.events) seen.insert(e.name);
    for (const schema::Type* t : schema::types()) {
        if (t == nullptr || !t->is_telemetry || t->internal || seen.contains(std::string(t->name))) continue;
        TelemetryEventSpec e;
        e.name = std::string(t->name);
        e.category = std::string(schema::telemetry_category_name(t->telemetry_category));
        e.version = t->version;
        e.built_in = true;
        for (const schema::Field& f : t->fields) {
            TelemetryFieldSpec fs;
            fs.name = std::string(f.name);
            fs.type = field_type_from_schema(f.kind);
            if (f.has_min) { fs.has_min = true; fs.min_value = f.min; }
            if (f.has_max) { fs.has_max = true; fs.max_value = f.max; }
            if (sensitive_field_name(f.name))
                out.issues.push_back({e.name, fs.name, "field name looks like a personal identifier and is disallowed for telemetry", true});
            e.fields.push_back(std::move(fs));
        }
        seen.insert(e.name);
        out.events.push_back(std::move(e));
    }

    std::string custom_text;
    bool have_custom = false;
    if (!schema_file.empty()) {
        out.schema_source = "file";
        std::vector<std::uint8_t> bytes;
        const std::string norm = platform::normalize(schema_file);
        const std::string parent(platform::parent_path(norm));
        const std::string dir = parent.empty() ? std::string(".") : parent;
        const std::string leaf(platform::file_name(norm));
        if (leaf.empty() || !platform::read_file_below(dir, leaf, kMaxSchemaBytes, bytes) || bytes.empty()) {
            out.issues.push_back({{}, "schema", "cannot read schema file", true});
            out.ok = false;
            return false;
        }
        custom_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        have_custom = true;
    } else if (!project.empty()) {
        json::Value proj_json;
        bool fw = false;
        const json::Value* tel_cfg = nullptr;
        if (!read_project_telemetry(project, proj_json, fw, tel_cfg, out.issues)) {
            out.ok = false;
            return false;
        }
        const std::string root = platform::normalize(project);
        std::vector<std::uint8_t> bytes;
        if (platform::read_file_below(root, "telemetry.schema.json", kMaxSchemaBytes, bytes) && !bytes.empty()) {
            custom_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            out.schema_source = "project";
            have_custom = true;
        } else {
            out.schema_source = "built-in";
        }
    } else {
        out.schema_source = "built-in";
    }

    if (have_custom) (void)parse_custom_schema_text(custom_text, seen, out);
    std::sort(out.events.begin(), out.events.end(), [](const TelemetryEventSpec& a, const TelemetryEventSpec& b) { return a.name < b.name; });

    if (!event_filter.empty()) {
        std::erase_if(out.events, [&](const TelemetryEventSpec& e) { return e.name != event_filter; });
        if (out.events.empty()) out.issues.push_back({std::string(event_filter), {}, "unknown telemetry event", true});
    }
    out.ok = std::none_of(out.issues.begin(), out.issues.end(), [](const TelemetryIssue& i) { return i.error; });
    return out.ok;
}

bool inspect_telemetry_consent(std::string_view project, std::string_view data_dir, TelemetryConsentReport& out) {
    JAGE_PROFILE_ZONE("framework.telemetry.inspect", "framework");
    out = TelemetryConsentReport{};
    if (project.empty() && data_dir.empty()) {
        out.issues.push_back({{}, "data", "pass --project <dir> or --data <dir> to locate the game's privacy folder", true});
        out.ok = false;
        return false;
    }
    std::string full_policy;
    json::Value proj_json;
    const json::Value* proj_ptr = nullptr;
    if (!project.empty()) {
        const json::Value* tel_cfg = nullptr;
        if (!read_project_telemetry(project, proj_json, out.framework_enabled, tel_cfg, out.issues)) {
            out.ok = false;
            return false;
        }
        proj_ptr = &proj_json;
        if (tel_cfg != nullptr) (void)valid_project_telemetry(*tel_cfg, out, full_policy);
    }

    const std::string pdir = resolve_privacy_dir(data_dir, proj_ptr);
    if (pdir.empty()) {
        out.issues.push_back({{}, "data", "cannot resolve the game's data folder; pass --data <dir>", true});
        out.ok = false;
        return false;
    }
    if (!pdir.empty() && platform::exists(platform::join(pdir, "consent.json"))) {
        out.consent_file_present = true;
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file_below(pdir, "consent.json", kMaxConsentBytes, bytes) || bytes.empty()) {
            out.issues.push_back({{}, "consent", "cannot read consent.json", true});
            out.ok = false;
            return false;
        }
        json::Value state;
        json::ParseError perr;
        if (!json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, state, perr) || state.type() != json::Type::Object) {
            out.issues.push_back({{}, "consent", "malformed consent.json: " + perr.message, true});
            out.ok = false;
            return false;
        }
        const std::string stored_policy = str_field(state, "policy");
        const std::string date = str_field(state, "date");
        const auto* crashes_v = state.find("crashes");
        const auto* usage_v = state.find("usage");
        std::int64_t parsed_date = 0;
        const bool structure_ok = hex_string(stored_policy, 64u) && parse_utc_seconds(date, parsed_date) &&
                                  crashes_v != nullptr && crashes_v->type() == json::Type::Bool &&
                                  usage_v != nullptr && usage_v->type() == json::Type::Bool;
        if (!structure_ok) {
            out.issues.push_back({{}, "consent", "consent.json is missing required fields (policy, date, crashes, usage)", true});
            out.ok = false;
            return false;
        }
        out.consent_valid = true;
        out.consented_at = date;
        out.crashes = crashes_v->as_bool();
        out.usage = usage_v->as_bool();
        out.unclean_exit_pending = bool_field(state, "running");
        if (const auto* items = state.find("items"); items != nullptr && items->type() == json::Type::Array)
            out.queued_items = items->as_array().size();
        if (!full_policy.empty()) {
            out.policy_matches = (stored_policy == full_policy);
            if (!out.policy_matches) {
                out.issues.push_back({{}, "policy", "consent policy mismatch: stored answer and queue will be cleared on next start", false});
                out.crashes = false;
                out.usage = false;
            }
        } else {
            out.policy_matches = true;
            out.policy_prefix = stored_policy.substr(0, 16);
        }
        out.answered = out.consent_valid && out.policy_matches;
    }

    out.ok = std::none_of(out.issues.begin(), out.issues.end(), [](const TelemetryIssue& i) { return i.error; });
    return out.ok;
}

bool inspect_telemetry_queue(std::string_view project, std::string_view data_dir, TelemetryQueueReport& out, std::int64_t now_epoch_sec) {
    JAGE_PROFILE_ZONE("framework.telemetry.inspect", "framework");
    out = TelemetryQueueReport{};
    if (project.empty() && data_dir.empty()) {
        out.issues.push_back({{}, "data", "pass --project <dir> or --data <dir> to locate the game's privacy folder", true});
        out.ok = false;
        return false;
    }
    TelemetryConsentReport consent_rep;
    std::string full_policy;
    json::Value proj_json;
    const json::Value* proj_ptr = nullptr;
    if (!project.empty()) {
        const json::Value* tel_cfg = nullptr;
        if (!read_project_telemetry(project, proj_json, consent_rep.framework_enabled, tel_cfg, out.issues)) {
            out.ok = false;
            return false;
        }
        proj_ptr = &proj_json;
        if (tel_cfg != nullptr) {
            (void)valid_project_telemetry(*tel_cfg, consent_rep, full_policy);
            out.retention_days = consent_rep.retention_days;
        }
    }

    if (now_epoch_sec <= 0) now_epoch_sec = platform::wall_ns() / 1000000000;
    const std::int64_t max_age_ns = queue_max_age_seconds(out.retention_days) * 1000000000;

    const std::string rdir = resolve_reports_dir(data_dir, proj_ptr);
    if (!rdir.empty() && !platform::is_link(rdir)) {
        std::vector<platform::FileInfo> rfiles;
        if (platform::list_directory(rdir, rfiles)) {
            for (const platform::FileInfo& f : rfiles) {
                if (!f.directory && !f.link && f.name.size() == 69u && f.name.ends_with(".json") && hex_string(std::string_view(f.name).substr(0, 64u), 64u)) {
                    ++out.report_queue_count;
                    out.report_queue_bytes += f.size;
                }
            }
        }
    }

    const std::string pdir = resolve_privacy_dir(data_dir, proj_ptr);
    if (pdir.empty() || !platform::exists(platform::join(pdir, "consent.json"))) {
        out.ok = true;
        return true;
    }

    out.exists = true;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_below(pdir, "consent.json", kMaxConsentBytes, bytes) || bytes.empty()) {
        out.issues.push_back({{}, "queue", "cannot read consent.json", true});
        out.ok = false;
        return false;
    }
    json::Value state;
    json::ParseError perr;
    if (!json::parse({reinterpret_cast<const char*>(bytes.data()), bytes.size()}, state, perr) || state.type() != json::Type::Object) {
        out.issues.push_back({{}, "queue", "malformed consent.json: " + perr.message, true});
        out.ok = false;
        return false;
    }
    const std::string stored_policy = str_field(state, "policy");
    const auto* crashes_v = state.find("crashes");
    const auto* usage_v = state.find("usage");
    if (!hex_string(stored_policy, 64u) || crashes_v == nullptr || crashes_v->type() != json::Type::Bool || usage_v == nullptr || usage_v->type() != json::Type::Bool) {
        out.issues.push_back({{}, "queue", "consent.json lacks valid policy or consent flags", true});
        out.ok = false;
        return false;
    }
    out.valid = true;
    out.policy_matches = full_policy.empty() || stored_policy == full_policy;
    const bool allow_crashes = out.policy_matches && crashes_v->as_bool();
    const bool allow_usage = out.policy_matches && usage_v->as_bool();

    const auto* items = state.find("items");
    if (items == nullptr) {
        out.ok = true;
        return true;
    }
    if (items->type() != json::Type::Array) {
        out.issues.push_back({{}, "items", "consent.json 'items' is not an array", true});
        out.ok = false;
        return false;
    }

    const std::string serialized_items = json::write_line(*items);
    out.total_bytes = serialized_items.size();
    out.item_count = items->as_array().size();
    out.within_limits = out.item_count <= TelemetryQueueReport::kQueueItemsLimit && out.total_bytes <= TelemetryQueueReport::kQueueBytesLimit;
    if (!out.within_limits) out.issues.push_back({{}, "items", "queue exceeds item or byte capacity limits", false});

    std::set<std::string> seen_ids;
    for (std::size_t idx = 0; idx < items->as_array().size(); ++idx) {
        const json::Value& item = items->as_array()[idx];
        TelemetryQueueEntry e;
        e.index = idx;
        e.bytes = json::write_line(item).size();
        if (item.type() != json::Type::Object) {
            ++out.malformed_count;
            e.category = "invalid";
            e.name = "malformed";
            out.entries.push_back(std::move(e));
            continue;
        }
        const std::string item_id = str_field(item, "id");
        if (hex_string(item_id, 32u)) {
            e.id_prefix = item_id.substr(0, 8);
            if (!seen_ids.insert(item_id).second) ++out.duplicate_id_count;
        } else {
            ++out.malformed_count;
        }
        const bool is_crash = item.find("kind") != nullptr || str_field(item, "category") == "crash";
        e.category = is_crash ? "crash" : "usage";
        if (is_crash) ++out.crash_count;
        else ++out.event_count;
        e.consented = is_crash ? allow_crashes : allow_usage;
        if (!e.consented) ++out.unconsented_count;

        const std::string ts = str_field(item, "time");
        std::int64_t item_epoch = 0;
        if (parse_utc_seconds(ts, item_epoch)) {
            e.time = ts;
            if (queue_item_expired(ts, now_epoch_sec * 1000000000, max_age_ns)) {
                e.expired = true;
                ++out.expired_count;
            }
        } else {
            e.expired = true;
            ++out.expired_count;
            ++out.malformed_count;
        }

        if (item.find("kind") != nullptr) {
            const std::string kind = str_field(item, "kind");
            e.name = valid_crash_kind(kind) ? kind : "crash";
            const std::string fp = str_field(item, "fingerprint");
            if (hex_string(fp, 16u)) e.fingerprint = fp;
            e.repeat_count = static_cast<std::uint64_t>(int_field(item, "count", 1, 1000000));
            if (const auto* log = item.find("log"); log != nullptr && log->type() == json::Type::Array)
                e.log_line_count = log->as_array().size();
            e.has_stack_trace = !str_field(item, "stackTrace").empty();
        } else {
            const std::string ev_name = str_field(item, "name");
            e.name = ascii_identifier(ev_name) ? ev_name : "[redacted]";
            if (const auto* props = item.find("properties"); props != nullptr && props->type() == json::Type::Array) {
                e.property_count = props->as_array().size();
                for (const json::Value& prop : props->as_array()) {
                    if (prop.type() != json::Type::Object) continue;
                    const std::string pk = str_field(prop, "key");
                    e.property_keys.push_back(ascii_identifier(pk) && !sensitive_field_name(pk) ? pk : "[redacted]");
                }
            } else if (const auto* data_obj = item.find("data"); data_obj != nullptr && data_obj->type() == json::Type::Object) {
                for (const auto& [dk, _] : data_obj->as_object()) {
                    if (dk == "$v") continue;
                    ++e.property_count;
                    e.property_keys.push_back(ascii_identifier(dk) && !sensitive_field_name(dk) ? dk : "[redacted]");
                }
            }
        }
        out.entries.push_back(std::move(e));
    }
    out.ok = std::none_of(out.issues.begin(), out.issues.end(), [](const TelemetryIssue& i) { return i.error; });
    return out.ok;
}

}  // namespace jage::framework

JAGE_COMMAND("telemetry", "framework", "inspect telemetry schemas, consent state and delivery queues, preview redaction, check endpoints, list declared telemetry events, emit inspector metadata, reference docs and generated C++/C# recording surfaces, and validate payloads",
             "schema [--project <dir>] [--schema <file>] [--event <name>] [--json] | consent [--project <dir>] [--data <dir>] [--json] | queue [--project <dir>] [--data <dir>] [--json] | scrub [--text <text>] [--file <path>] [--stdin] [--json] | check --endpoint <url> [--json] | list [--json] | inspector [<event>] [--out <file>] | docs [--out <file>] | generate --cpp|--csharp [--out <file>] | validate <event> --payload <json>|--payload-file <path> [--json]",
             &jage::framework::telemetry_command, None,
             {.values = "event text endpoint payload", .paths = "project schema data file out payload-file", .flags = "json stdin cpp csharp"});
JAGE_TEST_SCENE_PROBE("telemetry-cli", "framework", &jage::framework::probe_telemetry_cli);
