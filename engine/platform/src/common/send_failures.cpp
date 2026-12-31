#include <cerrno>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform {

struct UdpSocket::FailureLog {
    struct Record {
        SendFailure failure;
        SocketAddress from{};
        bool further = false;     // counts its error for every destination past kSendFailureRecords
        std::uint64_t named = 0;  // failure.count at its latest line
        std::int64_t line_ns = 0;
    };
    std::vector<Record> records;
    std::size_t latest = 0;
    SocketAddress latest_to{};
    std::uint64_t failed = 0;
    std::size_t named_one_by_one = 0;
};

namespace {

constexpr std::size_t kMaxRecords = 2 * kSendFailureRecords;

std::string more_times(std::uint64_t n) { return std::to_string(n) + (n == 1 ? " more time" : " more times"); }

std::string interval_text(std::int64_t ns) {
    if (ns % 1'000'000'000 == 0) return std::to_string(ns / 1'000'000'000) + " s";
    return std::to_string(ns / 1'000'000) + " ms";
}

}  // namespace

bool is_lan_address(const SocketAddress& a) noexcept {
    const auto& b = a.ip;
    if (!a.v6) return b[0] == 10 || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) || (b[0] == 169 && b[1] == 254);
    return (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
}

std::string_view send_failure_kind_name(SendFailureKind k) noexcept {
    switch (k) {
        case SendFailureKind::None: return "none";
        case SendFailureKind::NoRoute: return "no-route";
        case SendFailureKind::NetworkDown: return "network-down";
        case SendFailureKind::Permission: return "permission";
        case SendFailureKind::BufferFull: return "buffer-full";
        case SendFailureKind::TooLarge: return "too-large";
        case SendFailureKind::Unreachable: return "unreachable";
        case SendFailureKind::Other: return "other";
    }
    return "other";
}

bool local_send_failure(SendFailureKind k) noexcept { return k != SendFailureKind::None && k != SendFailureKind::Unreachable; }

std::string send_failure_text(int os_error, std::string os_text, const SocketAddress& to) {
    while (!os_text.empty() && (os_text.back() == '\n' || os_text.back() == '\r' || os_text.back() == ' ' || os_text.back() == '.')) os_text.pop_back();
    if (os_text.empty()) os_text = "unknown error";
    os_text += " (error " + std::to_string(os_error) + ")";
#if defined(__APPLE__)
    if (os_error == EHOSTUNREACH && is_lan_address(to))
        os_text += ": the system may be denying this app access to the local network (macOS: System Settings > Privacy & Security > Local Network; iOS: Settings > Privacy & Security > Local Network)";
#else
    (void)to;
#endif
    return os_text;
}

void UdpSocket::note_send_failure(int code, std::string text, const SocketAddress& to) {
    if (!failures_) failures_.reset(new FailureLog);
    FailureLog& log = *failures_;
    ++log.failed;
    const std::int64_t now = monotonic_ns();
    std::size_t at = log.records.size();
    for (std::size_t i = 0; i < log.records.size() && at == log.records.size(); ++i)
        if (log.records[i].failure.code == code && !log.records[i].further && log.records[i].failure.to == to) at = i;
    if (at == log.records.size() && log.named_one_by_one >= kSendFailureRecords)
        for (std::size_t i = 0; i < log.records.size() && at == log.records.size(); ++i)
            if (log.records[i].failure.code == code && log.records[i].further) at = i;
    if (at == log.records.size()) {
        if (log.records.size() >= kMaxRecords) return;
        FailureLog::Record r;
        r.failure.kind = send_failure_kind(code);
        r.failure.code = code;
        r.failure.count = 1;
        r.failure.text = std::move(text);
        r.from = local_;
        r.further = log.named_one_by_one >= kSendFailureRecords;
        if (!r.further) {
            r.failure.to = to;
            ++log.named_one_by_one;
        }
        r.named = 1;
        r.line_ns = now;
        core::emit(core::Severity::Warning, "platform",
                   "UDP send from " + format_address(local_) + " to " + format_address(to) + " failed: " + r.failure.text +
                       (r.further ? "; this socket names " + std::to_string(kSendFailureRecords) + " failures already, so this error is counted for all further destinations together"
                                  : std::string("; its repeats are counted")) +
                       ", named at most every " + interval_text(failure_interval_ns_));
        log.records.push_back(std::move(r));
        log.latest = log.records.size() - 1;
        log.latest_to = to;
        return;
    }
    FailureLog::Record& r = log.records[at];
    ++r.failure.count;
    log.latest = at;
    log.latest_to = to;
    if (now - r.line_ns < failure_interval_ns_) return;
    core::emit(core::Severity::Warning, "platform",
               "UDP send from " + format_address(local_) + " to " + (r.further ? std::string("further destinations") : format_address(to)) + " failed " +
                   more_times(r.failure.count - r.named) + " since its last line (" + std::to_string(r.failure.count) + " in all): " + r.failure.text);
    r.named = r.failure.count;
    r.line_ns = now;
}

void UdpSocket::FailureLogEnd::operator()(FailureLog* log) const noexcept {
    for (const FailureLog::Record& r : log->records)
        if (r.failure.count > r.named)
            core::emit(core::Severity::Warning, "platform",
                       "UDP socket " + format_address(r.from) + " ended with " + std::to_string(r.failure.count - r.named) + " failed sends to " +
                           (r.further ? std::string("further destinations") : format_address(r.failure.to)) + " not yet named (" + std::to_string(r.failure.count) +
                           " in all): " + r.failure.text);
    delete log;
}

SendFailure UdpSocket::last_send_failure() const {
    if (!failures_ || failures_->records.empty()) return {};
    SendFailure f = failures_->records[failures_->latest].failure;
    f.to = failures_->latest_to;
    return f;
}

std::vector<SendFailure> UdpSocket::send_failures() const {
    std::vector<SendFailure> out;
    if (failures_)
        for (const FailureLog::Record& r : failures_->records) out.push_back(r.failure);
    return out;
}

std::uint64_t UdpSocket::failed_sends() const noexcept { return failures_ ? failures_->failed : 0; }

}  // namespace jage::platform
