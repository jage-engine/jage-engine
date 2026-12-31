#include "controller_map.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <mutex>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/backend.hpp"

namespace jage::platform::controller_map {
namespace {

struct BuiltIn {
    Host host;
    std::uint16_t vendor, product;
};

constexpr BuiltIn kBuiltIn[] = {
#include "controller_map.inc"
};

struct ClassRow {
    std::uint16_t vendor, product;
    DeviceClass device_class;
};

// the rows of the class table that name one product are pads the evdev tests pin a reading of
constexpr ClassRow kClassRows[] = {
#include "gamepad_classes.inc"
};

struct ProjectRow {
    Host host = Host::Any;
    bool own = false;  // the engine's form: backend, vendor and product
    std::uint16_t vendor = 0, product = 0;
    std::uint8_t guid[16] = {};
    bool has_crc = false;
    std::uint16_t crc = 0;
    Mapping mapping;
};

struct Store {
    std::mutex mutex;
    std::vector<ProjectRow> rows;
    std::string text;  // what the rows were read from
    std::atomic<std::uint64_t> generation{0};
};

Store& store() {
    static Store s;
    return s;
}

struct Name {
    std::string_view text;
    std::uint8_t index;
};
constexpr Name kButtonNames[] = {
    {"a", 0}, {"b", 1}, {"x", 2}, {"y", 3}, {"leftshoulder", 4}, {"rightshoulder", 5}, {"back", 6}, {"start", 7}, {"guide", 8},
    {"leftstick", 9}, {"rightstick", 10}, {"dpup", 11}, {"dpright", 12}, {"dpdown", 13}, {"dpleft", 14},
};
constexpr Name kAxisNames[] = {{"leftx", 0}, {"lefty", 1}, {"rightx", 2}, {"righty", 3}, {"lefttrigger", 4}, {"righttrigger", 5}};
static_assert(static_cast<int>(GamepadButton::DpadLeft) == 14 && static_cast<int>(GamepadAxis::RightTrigger) == 5);

bool parse_number(std::string_view text, std::uint32_t limit, std::uint32_t& out) noexcept {
    if (text.empty() || text.size() > 3) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10u + static_cast<std::uint32_t>(c - '0');
    }
    out = value;
    return value < limit;
}

bool parse_source(std::string_view text, Source& out) noexcept {
    out = Source{};
    if (text.empty()) return false;
    std::uint32_t n = 0;
    if (text[0] == 'b') {
        if (!parse_number(text.substr(1), kMaxRawButtons, n)) return false;
        out.kind = Source::Kind::Button;
        out.index = static_cast<std::uint8_t>(n);
        return true;
    }
    if (text[0] == 'h') {
        const std::size_t dot = text.find('.');
        std::uint32_t hat = 0;
        if (dot == std::string_view::npos || !parse_number(text.substr(1, dot - 1), 1, hat)) return false;
        if (!parse_number(text.substr(dot + 1), 16, n) || n == 0) return false;
        out.kind = Source::Kind::Hat;
        out.index = static_cast<std::uint8_t>(n);
        return true;
    }
    Source::Kind kind = Source::Kind::Axis;
    if (text[0] == '+' || text[0] == '-') {
        kind = text[0] == '+' ? Source::Kind::AxisPositive : Source::Kind::AxisNegative;
        text.remove_prefix(1);
    }
    if (!text.empty() && text.back() == '~') {
        out.invert = true;
        text.remove_suffix(1);
    }
    if (text.empty() || text[0] != 'a' || !parse_number(text.substr(1), kMaxRawAxes, n)) return false;
    out.kind = kind;
    out.index = static_cast<std::uint8_t>(n);
    return true;
}

[[nodiscard]] bool has_axis(const RawPad& raw, std::uint8_t index) noexcept { return index < raw.axis_count && ((raw.absent_axes >> index) & 1u) == 0; }

// 0 to 1: how far a source is pressed
float unit(const Source& s, const RawPad& raw) noexcept {
    if (s.kind == Source::Kind::None) return 0.0f;
    if (s.kind == Source::Kind::Button) return ((raw.buttons >> s.index) & 1u) != 0 ? 1.0f : 0.0f;
    if (s.kind == Source::Kind::Hat) return (raw.hat & s.index) == s.index ? 1.0f : 0.0f;
    if (!has_axis(raw, s.index)) return 0.0f;
    const float v = raw.axes[s.index];
    float u = (v + 1.0f) * 0.5f;
    if (s.kind == Source::Kind::AxisPositive) u = v > 0.0f ? v : 0.0f;
    if (s.kind == Source::Kind::AxisNegative) u = v < 0.0f ? -v : 0.0f;
    if (s.invert) u = 1.0f - u;
    return u < 0.0f ? 0.0f : (u > 1.0f ? 1.0f : u);
}

float stick(const Source& full, const Source (&halves)[2], const RawPad& raw) noexcept {
    float v = 0.0f;
    if (full.kind == Source::Kind::Axis) v = !has_axis(raw, full.index) ? 0.0f : (full.invert ? -raw.axes[full.index] : raw.axes[full.index]);
    else if (full.kind != Source::Kind::None) v = unit(full, raw);
    v += unit(halves[0], raw) - unit(halves[1], raw);
    return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
}

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool parse_hex16(std::string_view text, std::uint16_t& out) noexcept {
    if (text.empty() || text.size() > 4) return false;
    std::uint32_t value = 0;
    for (const char c : text) {
        const int d = hex_digit(c);
        if (d < 0) return false;
        value = value * 16u + static_cast<std::uint32_t>(d);
    }
    out = static_cast<std::uint16_t>(value);
    return true;
}

bool parse_host(std::string_view text, Host& out) noexcept {
    if (text == "linux" || text == "Linux") out = Host::Linux;
    else if (text == "windows" || text == "Windows") out = Host::Windows;
    else if (text == "android" || text == "Android") out = Host::Android;
    else if (text == "any") out = Host::Any;
    else return false;
    return true;
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::string_view take_word(std::string_view& s) noexcept {
    s = trim(s);
    std::size_t n = 0;
    while (n < s.size() && s[n] != ' ' && s[n] != '\t') ++n;
    const std::string_view word = s.substr(0, n);
    s.remove_prefix(n);
    return word;
}

// "<backend> <vendor>:<product> <bindings>"
bool parse_own_row(std::string_view line, ProjectRow& out) noexcept {
    const std::string_view host = take_word(line);
    const std::string_view ids = take_word(line);
    const std::size_t colon = ids.find(':');
    out.own = true;
    return parse_host(host, out.host) && colon != std::string_view::npos && parse_hex16(ids.substr(0, colon), out.vendor) &&
           parse_hex16(ids.substr(colon + 1), out.product) && out.vendor != 0 && parse_bindings(trim(line), out.mapping);
}

enum class RowKind : std::uint8_t { NoRow, OtherBackend, OtherForm, Standard };

// The head of "<32 hex digits>,<name>,<bindings>": the id, the backend of platform: and the crc: field; `bindings` is what follows the name.
RowKind read_community_head(std::string_view line, ProjectRow& out, std::string_view& bindings) noexcept {
    if (line.size() < 34 || line[32] != ',') return RowKind::NoRow;
    for (std::size_t i = 0; i < 16; ++i) {
        const int hi = hex_digit(line[2 * i]), lo = hex_digit(line[2 * i + 1]);
        if (hi < 0 || lo < 0) return RowKind::NoRow;
        out.guid[i] = static_cast<std::uint8_t>(hi * 16 + lo);
    }
    const std::size_t name_end = line.find(',', 33);
    if (name_end == std::string_view::npos) return RowKind::NoRow;
    bindings = line.substr(name_end + 1);
    out.own = false;
    out.host = Host::Any;
    out.has_crc = false;
    bool other = false;
    std::size_t pos = 0;
    while (pos < bindings.size()) {
        std::size_t end = bindings.find(',', pos);
        if (end == std::string_view::npos) end = bindings.size();
        const std::string_view token = bindings.substr(pos, end - pos);
        if (token.starts_with("platform:") && !parse_host(token.substr(9), out.host)) other = true;
        if (token.starts_with("crc:")) out.has_crc = parse_hex16(token.substr(4), out.crc);
        pos = end + 1;
    }
    if (other) return RowKind::OtherBackend;
    // a check sum written into the id is the row's crc field, and the id is compared without it
    if (out.guid[1] == 0 && out.guid[0] < 0x20 && (out.guid[2] | out.guid[3]) != 0) {
        out.has_crc = true;
        out.crc = static_cast<std::uint16_t>(out.guid[2] | (out.guid[3] << 8));
        out.guid[2] = out.guid[3] = 0;
    }
    // the form with a bus, a vendor and a product: a bus below 32 and both fillers zero
    const bool standard = out.guid[1] == 0 && out.guid[0] < 0x20 && out.guid[6] == 0 && out.guid[7] == 0 && out.guid[10] == 0 && out.guid[11] == 0 && (out.guid[4] | out.guid[5]) != 0;
    return standard ? RowKind::Standard : RowKind::OtherForm;
}

// 2 equal in all 16 bytes, 1 equal but for the version, 0 another device or another check sum
int match(const ProjectRow& row, const DeviceId& id, const std::uint8_t (&device)[16]) noexcept {
    if (row.host != Host::Any && row.host != id.host) return 0;
    if (row.has_crc && row.crc != id.crc) return 0;
    bool exact = true;
    for (std::size_t i = 0; i < 16; ++i) {
        if (row.guid[i] == device[i]) continue;
        if (i != 12 && i != 13) return 0;
        exact = false;
    }
    return exact ? 2 : 1;
}

std::string_view next_line(std::string_view text, std::size_t& pos) noexcept {
    std::size_t end = text.find('\n', pos);
    if (end == std::string_view::npos) end = text.size();
    const std::string_view line = trim(text.substr(pos, end - pos));
    pos = end + 1;
    return line;
}

}  // namespace

bool parse_bindings(std::string_view text, Mapping& out, std::uint32_t* beyond) noexcept {
    out = Mapping{};
    bool any = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find(',', pos);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view token = trim(text.substr(pos, end - pos));
        pos = end + 1;
        if (token.empty()) continue;
        const std::size_t colon = token.find(':');
        if (colon == std::string_view::npos || colon == 0 || colon + 1 == token.size()) return false;
        std::string_view key = token.substr(0, colon);
        const std::string_view value = token.substr(colon + 1);
        int half = -1;
        if (key[0] == '+' || key[0] == '-') {
            half = key[0] == '+' ? 0 : 1;
            key.remove_prefix(1);
        }
        Source* target = nullptr;
        for (const Name& n : kAxisNames) {
            if (n.text != key) continue;
            if (half >= 0 && n.index >= 4) return false;
            target = half >= 0 ? &out.halves[n.index][half] : &out.axes[n.index];
        }
        if (target == nullptr && half < 0) {
            for (const Name& n : kButtonNames)
                if (n.text == key) target = &out.buttons[n.index];
        }
        if (target == nullptr) {
            if (half >= 0) return false;
            continue;  // a name this table does not hold: a paddle, a touch surface, a row's own notes
        }
        std::uint32_t past = 0;
        if (beyond != nullptr && value[0] == 'b' && parse_number(value.substr(1), 1000, past) && past >= kMaxRawButtons) {
            ++*beyond;
            continue;
        }
        if (!parse_source(value, *target)) return false;
        any = true;
    }
    return any;
}

void guid_of(const DeviceId& id, std::uint8_t out[16]) noexcept {
    const std::uint16_t fields[8] = {id.bus, 0, id.vendor, 0, id.product, 0, id.version, id.tail};
    for (std::size_t i = 0; i < 8; ++i) {
        out[2 * i] = static_cast<std::uint8_t>(fields[i] & 0xFFu);
        out[2 * i + 1] = static_cast<std::uint8_t>(fields[i] >> 8);
    }
}

std::uint16_t crc16(std::string_view text) noexcept {
    std::uint32_t crc = 0;
    for (const char c : text) {
        std::uint32_t r = (crc ^ static_cast<std::uint8_t>(c)) & 0xFFu, byte = 0;
        for (int i = 0; i < 8; ++i) {
            byte = (((byte ^ r) & 1u) != 0 ? 0xA001u : 0u) ^ (byte >> 1);
            r >>= 1;
        }
        crc = byte ^ (crc >> 8);
    }
    return static_cast<std::uint16_t>(crc);
}

bool reads_built_in(const DeviceId& id) noexcept {
    for (const BuiltIn& b : kBuiltIn)
        if (b.host == id.host && b.vendor == id.vendor && b.product == id.product) return true;
    if (id.host != Host::Linux) return false;
    for (const ClassRow& c : kClassRows)
        if (c.product != 0 && c.vendor == id.vendor && c.product == id.product) return true;
    return false;
}

Found find(const DeviceId& id, Mapping& out) noexcept {
    if (id.vendor == 0) return Found::None;
    std::uint8_t device[16];
    guid_of(id, device);
    {
        Store& s = store();
        const std::lock_guard lock(s.mutex);
        const ProjectRow* loose = nullptr;
        for (std::size_t i = s.rows.size(); i-- > 0;) {
            const ProjectRow& row = s.rows[i];
            const int m = row.own ? ((row.host == Host::Any || row.host == id.host) && row.vendor == id.vendor && row.product == id.product ? 2 : 0) : match(row, id, device);
            if (m == 2) {
                out = row.mapping;
                return Found::ProjectExact;
            }
            if (m == 1 && loose == nullptr) loose = &row;
        }
        if (loose != nullptr) {
            out = loose->mapping;
            return Found::Project;
        }
    }
    const std::string_view text = database();
    Mapping loose;
    bool have_loose = false;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::string_view line = next_line(text, pos);
        // the first character that differs ends most lines before anything is parsed
        if (line.size() < 34 || line[0] == '#' || hex_digit(line[0]) * 16 + hex_digit(line[1]) != device[0]) continue;
        ProjectRow row;
        std::string_view bindings;
        if (read_community_head(line, row, bindings) != RowKind::Standard) continue;
        const int m = match(row, id, device);
        if (m == 0 || (m == 1 && have_loose)) continue;
        Mapping parsed;
        std::uint32_t beyond = 0;
        if (!parse_bindings(bindings, parsed, &beyond)) continue;
        if (m == 2) {
            out = parsed;
            return Found::Database;
        }
        loose = parsed;
        have_loose = true;
    }
    if (have_loose) out = loose;
    return have_loose ? Found::Database : Found::None;
}

DatabaseCensus census_database() {
    DatabaseCensus c;
    struct Seen {
        Host host;
        std::uint8_t guid[16];
        bool has_crc;
        std::uint16_t crc;
    };
    std::vector<Seen> seen;
    const std::string_view text = database();
    std::size_t pos = 0, line_number = 0;
    while (pos < text.size()) {
        const std::string_view line = next_line(text, pos);
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        ++c.rows;
        ProjectRow row;
        std::string_view bindings;
        if (read_community_head(line, row, bindings) != RowKind::Standard) continue;
        ++c.standard;
        Mapping parsed;
        std::uint32_t beyond = 0;
        bool issue = !parse_bindings(bindings, parsed, &beyond);
        c.beyond += beyond;
        if (issue) ++c.unreadable;
        for (const Seen& s : seen) {
            if (s.host != row.host || s.has_crc != row.has_crc || s.crc != row.crc || !std::equal(std::begin(s.guid), std::end(s.guid), std::begin(row.guid))) continue;
            ++c.repeated;
            issue = true;
            break;
        }
        Seen s{row.host, {}, row.has_crc, row.crc};
        std::copy(std::begin(row.guid), std::end(row.guid), std::begin(s.guid));
        seen.push_back(s);
        if (issue && c.first_issue == 0) c.first_issue = line_number;
    }
    return c;
}

void apply(const Mapping& mapping, const RawPad& raw, GamepadState& out) noexcept {
    for (int i = 0; i < static_cast<int>(GamepadButton::Count); ++i) out.buttons[i] = unit(mapping.buttons[i], raw) > 0.5f;
    for (int i = 0; i < 4; ++i) {
        const float v = stick(mapping.axes[i], mapping.halves[i], raw);
        const bool vertical = (i & 1) != 0;  // a raw y grows towards the player, GamepadState's away
        out.axes[i] = vertical && v != 0.0f ? -v : v;
    }
    out.axes[static_cast<int>(GamepadAxis::LeftTrigger)] = unit(mapping.axes[static_cast<int>(GamepadAxis::LeftTrigger)], raw);
    out.axes[static_cast<int>(GamepadAxis::RightTrigger)] = unit(mapping.axes[static_cast<int>(GamepadAxis::RightTrigger)], raw);
}

std::size_t set_project_rows(std::string_view text, std::string& issue) {
    issue.clear();
    std::vector<ProjectRow> rows;
    std::size_t pos = 0, line_number = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view line = trim(text.substr(pos, end - pos));
        pos = end + 1;
        ++line_number;
        if (line.empty() || line[0] == '#') continue;
        ProjectRow row;
        std::string_view bindings;
        if (parse_own_row(line, row)) {
            rows.push_back(row);
            continue;
        }
        row = ProjectRow{};
        const RowKind kind = read_community_head(line, row, bindings);
        if (kind == RowKind::Standard && parse_bindings(bindings, row.mapping)) rows.push_back(row);
        else if (kind != RowKind::OtherBackend && issue.empty()) issue = "controller mapping " + std::to_string(line_number) + " is no row: " + std::string(line.substr(0, 80));
    }
    const std::size_t taken = rows.size();
    Store& s = store();
    {
        const std::lock_guard lock(s.mutex);
        s.rows = std::move(rows);
        s.text.assign(text);
    }
    s.generation.fetch_add(1, std::memory_order_acq_rel);
    return taken;
}

std::uint64_t generation() noexcept { return store().generation.load(std::memory_order_acquire); }

std::string project_text() {
    Store& s = store();
    const std::lock_guard lock(s.mutex);
    return s.text;
}

}  // namespace jage::platform::controller_map

namespace jage::platform::backend {

std::size_t set_controller_mappings(std::string_view rows) {
    std::string issue;
    const std::size_t taken = controller_map::set_project_rows(rows, issue);
    if (!issue.empty()) core::emit(core::Severity::Warning, "platform", issue);
    return taken;
}

std::string controller_mappings() { return controller_map::project_text(); }

}  // namespace jage::platform::backend
