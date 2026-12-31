// The run's issue list and its fail level (manual chapter 26, "Issues and the exit code").
#include "issues.hpp"

#include <cstring>

#include "jage/core/hash.hpp"

namespace jage::player {
namespace {

std::string_view severity_word(core::Severity s) noexcept {
    switch (s) {
        case core::Severity::Trace: return "trace";
        case core::Severity::Info: return "info";
        case core::Severity::Warning: return "warning";
        case core::Severity::Error: return "error";
        case core::Severity::Fatal: return "fatal";
    }
    return "info";
}

// Up to the first line end, '\n' or '\r' (a Windows stack's lines end in both).
std::string_view first_line(std::string_view message) noexcept {
    if (message.empty()) return message;
    std::size_t n = message.size();
    if (const void* lf = std::memchr(message.data(), '\n', n)) n = static_cast<std::size_t>(static_cast<const char*>(lf) - message.data());
    if (const void* cr = std::memchr(message.data(), '\r', n)) n = static_cast<std::size_t>(static_cast<const char*>(cr) - message.data());
    return message.substr(0, n);
}

// The line's parts in order; each is cut where the line's bytes run out, at a UTF-8 boundary.
struct Parts {
    std::string_view part[4];
};

Parts parts_of(core::Severity severity, std::string_view subsystem, std::string_view first) noexcept {
    Parts p{{severity_word(severity), subsystem, std::string_view(": "), first}};
    std::size_t room = IssueCollector::kLineBytes - (p.part[0].size() + 1);  // the severity word and its space always fit
    for (std::size_t i = 1; i < 4; ++i) {
        p.part[i] = p.part[i].substr(0, core::utf8_prefix(p.part[i], room));
        room -= p.part[i].size();
    }
    return p;
}

std::size_t write(char* out, const Parts& p) noexcept {
    std::size_t at = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!p.part[i].empty()) std::memcpy(out + at, p.part[i].data(), p.part[i].size());
        at += p.part[i].size();
        if (i == 0) out[at++] = ' ';
    }
    return at;
}

bool same(const char* text, std::size_t size, const Parts& p) noexcept {
    std::size_t at = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const std::string_view s = p.part[i];
        if (at + s.size() > size || (!s.empty() && std::memcmp(text + at, s.data(), s.size()) != 0)) return false;
        at += s.size();
        if (i == 0) {
            if (at >= size || text[at] != ' ') return false;
            ++at;
        }
    }
    return at == size;
}

}  // namespace

bool fail_on_from(std::string_view text, FailOn& out) noexcept {
    if (text == "none") { out = FailOn::None; return true; }
    if (text == "error") { out = FailOn::Error; return true; }
    if (text == "warning") { out = FailOn::Warning; return true; }
    return false;
}

std::string_view fail_on_name(FailOn level) noexcept {
    switch (level) {
        case FailOn::None: return "none";
        case FailOn::Error: return "error";
        case FailOn::Warning: return "warning";
    }
    return "none";
}

void IssueCollector::record(const core::Diagnostic& d, bool listed) noexcept {
    if (d.severity < core::Severity::Warning) return;
    const bool warning = d.severity == core::Severity::Warning;
    // a line shows the message's first line, cut to the line's bytes; key and comparison take that same text
    const Parts parts = parts_of(d.severity, d.subsystem, first_line(d.message));
    const std::string_view subsystem = parts.part[1], first = parts.part[3];
    const std::uint64_t key = core::xxh64(first.data(), first.size(), core::xxh64(subsystem.data(), subsystem.size(), static_cast<std::uint64_t>(d.severity)));
    const std::lock_guard lock(lock_);
    ++(warning ? warnings_ : errors_);
    if (!listed) return;
    for (std::size_t i = 0; i < used_; ++i) {
        Line& l = lines_[i];
        if (l.key == key && l.severity == d.severity && same(l.text, l.size, parts)) {
            ++l.count;
            return;
        }
    }
    if (used_ == kLines) {
        ++(warning ? beyond_warnings_ : beyond_errors_);
        return;
    }
    Line& l = lines_[used_++];
    l.key = key;
    l.count = 1;
    l.severity = d.severity;
    l.size = static_cast<std::uint16_t>(write(l.text, parts));
}

void IssueCollector::append_to(std::vector<std::string>& issues) const {
    const std::lock_guard lock(lock_);
    for (std::size_t i = 0; i < used_; ++i) {
        const Line& l = lines_[i];
        std::string line(l.text, l.size);
        if (l.count > 1) line += " (x" + std::to_string(l.count) + ")";
        issues.push_back(std::move(line));
    }
    if (const std::uint64_t more = beyond_warnings_ + beyond_errors_; more != 0)
        issues.push_back(std::to_string(more) + " more diagnostics (" + std::to_string(beyond_warnings_) + " warnings, " + std::to_string(beyond_errors_) + " errors)");
}

std::uint64_t IssueCollector::warnings() const noexcept {
    const std::lock_guard lock(lock_);
    return warnings_;
}

std::uint64_t IssueCollector::errors() const noexcept {
    const std::lock_guard lock(lock_);
    return errors_;
}

bool IssueCollector::reaches(FailOn level) const noexcept {
    const std::lock_guard lock(lock_);
    switch (level) {
        case FailOn::None: return false;
        case FailOn::Error: return errors_ != 0;
        case FailOn::Warning: return errors_ + warnings_ != 0;
    }
    return false;
}

}  // namespace jage::player
