#include "jage/player/protocol.hpp"

#include <cmath>
#include <cstdio>

#include "jage/core/command.hpp"

namespace jage::player {
namespace {

enum class Record { Complete, Truncated, Invalid };

Record read_row(std::string_view text, std::size_t& at, std::vector<std::string>& fields) {
    fields.clear();
    while (at < text.size()) {
        std::string field;
        if (text[at] == '"') {
            ++at;
            bool closed = false;
            while (at < text.size()) {
                const char c = text[at++];
                if (c != '"') field += c;
                else if (at < text.size() && text[at] == '"') { field += '"'; ++at; }
                else { closed = true; break; }
            }
            if (!closed) return Record::Truncated;
        } else {
            while (at < text.size() && text[at] != ',' && text[at] != '\n' && text[at] != '\r') {
                if (text[at] == '"') return Record::Invalid;
                field += text[at++];
            }
        }
        fields.push_back(std::move(field));
        if (at == text.size()) return Record::Truncated;
        const char end = text[at++];
        if (end == '\n') return Record::Complete;
        if (end == '\r') {
            if (at == text.size()) return Record::Truncated;
            return text[at++] == '\n' ? Record::Complete : Record::Invalid;
        }
        if (end != ',') return Record::Invalid;
    }
    return Record::Truncated;
}

bool number(std::string_view text, double& value) {
    core::json::Value parsed;
    core::json::ParseError error;
    if (!core::json::parse(text, parsed, error) || !parsed.is_number()) return false;
    value = parsed.as_double();
    return std::isfinite(value);
}

int cmd_protocol(std::span<const std::string_view> args) {
    if (args.size() != 2 || args[0] != "summary") { std::printf("protocol summary <file.csv>\n"); return 2; }
    core::json::Value result;
    std::string error;
    if (!read_protocol_summary(args[1], result, error)) { std::printf("%s\n", error.c_str()); return 1; }
    std::printf("%s\n", core::json::write(result).c_str());
    return 0;
}

}  // namespace

bool read_protocol_summary(std::string_view path, core::json::Value& summary, std::string& error) {
    using core::json::Value;
    summary = Value();
    error.clear();
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read run protocol " + std::string(path); return false; }
    std::size_t at = 0;
    std::vector<std::string> row;
    const std::vector<std::string> header = {"time_s", "kind", "frames", "fps", "median_ms", "p95_ms", "max_ms", "thermal_status", "headroom", "tracking", "name", "value"};
    if (read_row(text, at, row) != Record::Complete || row != header) { error = "invalid run protocol header"; return false; }
    constexpr std::array<std::string_view, 10> keys = {"duration_s", "frames", "mean_fps", "lowest_interval_fps", "lowest_headroom", "highest_headroom", "worst_thermal_status", "tracking_tracking", "tracking_paused", "tracking_stopped"};
    core::json::Object values;
    std::uint64_t intervals = 0, marks = 0;
    double last_time = 0;
    bool truncated = false;
    while (at < text.size()) {
        const Record state = read_row(text, at, row);
        if (state == Record::Truncated) { truncated = true; break; }
        double time = 0;
        if (state != Record::Complete || row.size() != header.size() || !number(row[0], time) || time < last_time) {
            error = "invalid run protocol row or time order"; return false;
        }
        last_time = time;
        if (row[1] == "summary") {
            if (values.size() >= keys.size() || row[10] != keys[values.size()]) { error = "invalid run protocol summary order"; return false; }
            Value value;
            if (!row[11].empty()) {
                double n = 0;
                if (row[10] == "worst_thermal_status") value = Value(row[11]);
                else if (number(row[11], n)) value = Value(n);
                else { error = "invalid run protocol summary number"; return false; }
            }
            values.emplace_back(row[10], std::move(value));
        } else if (!values.empty()) { error = "a run protocol row follows its summary"; return false; }
        else if (row[1] == "interval") ++intervals;
        else if (row[1] == "mark") ++marks;
        else { error = "unknown run protocol row kind"; return false; }
    }
    const bool complete = !truncated && values.size() == keys.size();
    summary = Value(core::json::Object{{"complete", Value(complete)}, {"intervals", Value(intervals)}, {"marks", Value(marks)},
                                     {"last_time_s", Value(last_time)}, {"summary", Value(std::move(values))}});
    return true;
}

}  // namespace jage::player

JAGE_COMMAND("protocol", "player", "read a player's run protocol summary and report whether the run completed", "summary <file.csv>", &jage::player::cmd_protocol, None);
