#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;

namespace {

struct Lines {
    std::vector<std::string> warnings;
    static void sink(const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "platform") static_cast<Lines*>(user)->warnings.emplace_back(d.message);
    }
};

std::size_t lines_with(const std::vector<std::string>& lines, std::string_view part) {
    std::size_t n = 0;
    for (const std::string& l : lines) n += l.find(part) != std::string::npos ? 1 : 0;
    return n;
}

struct Pair {
    p::SocketAddress here;
    p::UdpSocket from, to;
    Pair() { JAGE_CHECK(p::resolve_address("127.0.0.1", 0, here) && from.open(here) && to.open(here)); }
    void send(std::size_t bytes) {
        const std::vector<std::uint8_t> data(bytes + 1, 7);
        JAGE_CHECK(from.send_to(to.local_address(), std::span(data).first(bytes)));
    }
    // the first datagram is there, and the ones sent with it had the time to follow
    void settle() {
        JAGE_CHECK(to.wait(jage::test::kNetworkBudgetMs));
        p::sleep_ns(50'000'000);
    }
    std::ptrdiff_t read(std::span<std::uint8_t> out) {
        p::SocketAddress sender;
        return to.recv_from(sender, out);
    }
};

}  // namespace

// Each distinct failure of a socket (another error or another destination) is one Warning naming the OS error and the destination.
JAGE_TEST(net, each_distinct_udp_send_failure_names_its_os_error_and_destination) {
    p::SocketAddress any, first, second, v6;
    JAGE_CHECK(p::resolve_address("127.0.0.1", 0, any) && p::resolve_address("127.0.0.1", 9, first) && p::resolve_address("127.0.0.1", 10, second));
    JAGE_CHECK(p::resolve_address("::1", 9, v6, true));
    p::UdpSocket udp;
    JAGE_CHECK(udp.open(any));
    Lines lines;
    jage::core::set_diagnostic_sink(&Lines::sink, &lines);
    const std::vector<std::uint8_t> oversized(70000, 1);
    const std::uint8_t small[4] = {1, 2, 3, 4};
    int taken = 0;
    for (int i = 0; i < 3; ++i) {
        taken += udp.send_to(first, oversized) ? 1 : 0;
        taken += udp.send_to(second, oversized) ? 1 : 0;
        taken += udp.send_to(v6, small) ? 1 : 0;  // an IPv6 destination through an IPv4 socket: another error
    }
    const bool small_taken = udp.send_to(first, small);
    jage::test::install_sink();
    JAGE_CHECK(taken == 0);
    JAGE_CHECK(small_taken);
    JAGE_CHECK(lines.warnings.size() == 3);
    JAGE_CHECK(lines_with(lines.warnings, " to 127.0.0.1:9 failed: ") == 1);
    JAGE_CHECK(lines_with(lines.warnings, " to 127.0.0.1:10 failed: ") == 1);
    JAGE_CHECK(lines_with(lines.warnings, " to [::1]:9 failed: ") == 1);
    JAGE_CHECK(lines_with(lines.warnings, "UDP send from 127.0.0.1:") == 3);
    JAGE_CHECK(lines_with(lines.warnings, " (error ") == 3);
}

// Repeats of one failure are named again after the interval with their count, and once more when the socket ends; nothing is lost.
JAGE_TEST(net, a_repeated_udp_send_failure_is_named_again_with_its_count) {
    p::SocketAddress any, peer;
    JAGE_CHECK(p::resolve_address("127.0.0.1", 0, any) && p::resolve_address("127.0.0.1", 9, peer));
    p::UdpSocket udp;
    JAGE_CHECK(udp.open(any));
    Lines lines;
    jage::core::set_diagnostic_sink(&Lines::sink, &lines);
    const std::vector<std::uint8_t> oversized(70000, 1);
    udp.set_send_failure_interval(std::int64_t{3600} * 1'000'000'000);
    for (int i = 0; i < 5; ++i) (void)udp.send_to(peer, oversized);
    const std::size_t after_five = lines.warnings.size();
    udp.set_send_failure_interval(0);
    (void)udp.send_to(peer, oversized);
    const std::size_t after_six = lines.warnings.size();
    udp.set_send_failure_interval(std::int64_t{3600} * 1'000'000'000);
    for (int i = 0; i < 2; ++i) (void)udp.send_to(peer, oversized);
    const std::size_t after_eight = lines.warnings.size();
    const p::SendFailure latest = udp.last_send_failure();
    const std::vector<p::SendFailure> records = udp.send_failures();
    const std::uint64_t failed = udp.failed_sends();
    udp = p::UdpSocket{};
    jage::test::install_sink();
    JAGE_CHECK(after_five == 1);
    JAGE_CHECK(after_six == 2);
    JAGE_CHECK(after_eight == 2);
    JAGE_CHECK(lines.warnings.size() == 3);
    JAGE_CHECK(lines.warnings.size() == 3 && lines.warnings[1].find("to 127.0.0.1:9 failed 5 more times since its last line (6 in all): ") != std::string::npos);
    JAGE_CHECK(lines.warnings.size() == 3 && lines.warnings[2].find("ended with 2 failed sends to 127.0.0.1:9 not yet named (8 in all): ") != std::string::npos);
    JAGE_CHECK(latest.kind == p::SendFailureKind::TooLarge && latest.count == 8 && latest.to == peer && latest.text.find(" (error ") != std::string::npos);
    JAGE_CHECK(records.size() == 1 && records[0].count == 8);
    JAGE_CHECK(failed == 8);
    JAGE_CHECK(udp.last_send_failure().kind == p::SendFailureKind::None && udp.failed_sends() == 0);
}

// Every OS error of a send names where it failed: on this machine (no route, network down, permission, buffer full, too large) or at the destination.
JAGE_TEST(net, udp_send_errors_name_where_they_failed) {
    struct Case { int code; p::SendFailureKind kind; };
#if defined(_WIN32)
    const Case cases[] = {{WSAENETUNREACH, p::SendFailureKind::NoRoute},      {WSAEHOSTUNREACH, p::SendFailureKind::NoRoute},  {WSAENETDOWN, p::SendFailureKind::NetworkDown},
                          {WSAENETRESET, p::SendFailureKind::NetworkDown},    {WSAEADDRNOTAVAIL, p::SendFailureKind::NetworkDown}, {WSAEACCES, p::SendFailureKind::Permission},
                          {WSAENOBUFS, p::SendFailureKind::BufferFull},       {WSAEWOULDBLOCK, p::SendFailureKind::BufferFull}, {WSAEMSGSIZE, p::SendFailureKind::TooLarge},
                          {WSAECONNREFUSED, p::SendFailureKind::Unreachable}, {WSAECONNRESET, p::SendFailureKind::Unreachable}, {WSAEHOSTDOWN, p::SendFailureKind::Unreachable},
                          {WSAEINVAL, p::SendFailureKind::Other}};
#else
    const Case cases[] = {{ENETUNREACH, p::SendFailureKind::NoRoute},      {EHOSTUNREACH, p::SendFailureKind::NoRoute},  {ENETDOWN, p::SendFailureKind::NetworkDown},
                          {ENETRESET, p::SendFailureKind::NetworkDown},    {EADDRNOTAVAIL, p::SendFailureKind::NetworkDown}, {EACCES, p::SendFailureKind::Permission},
                          {EPERM, p::SendFailureKind::Permission},         {ENOBUFS, p::SendFailureKind::BufferFull},    {EAGAIN, p::SendFailureKind::BufferFull},
                          {EWOULDBLOCK, p::SendFailureKind::BufferFull},   {EMSGSIZE, p::SendFailureKind::TooLarge},     {ECONNREFUSED, p::SendFailureKind::Unreachable},
                          {EHOSTDOWN, p::SendFailureKind::Unreachable},    {EINVAL, p::SendFailureKind::Other}};
#endif
    for (const Case& c : cases) {
        const bool mapped = p::send_failure_kind(c.code) == c.kind;
        if (!mapped) std::printf("error %d maps to %s, not %s\n", c.code, std::string(p::send_failure_kind_name(p::send_failure_kind(c.code))).c_str(), std::string(p::send_failure_kind_name(c.kind)).c_str());
        JAGE_CHECK(mapped);
        JAGE_CHECK(p::local_send_failure(c.kind) == (c.kind != p::SendFailureKind::Unreachable));
    }
    JAGE_CHECK(!p::local_send_failure(p::SendFailureKind::None));
}

// A host-unreachable send to a LAN address names the Local Network permission on Apple systems; other addresses and errors get no hint.
JAGE_TEST(net, a_host_unreachable_lan_send_names_the_local_network_permission_on_apple) {
    p::SocketAddress lan, wan, link;
    JAGE_CHECK(p::resolve_address("10.0.1.44", 47921, lan) && p::resolve_address("1.1.1.1", 53, wan) && p::resolve_address("169.254.3.4", 9, link));
    JAGE_CHECK(p::is_lan_address(lan) && p::is_lan_address(link) && !p::is_lan_address(wan));
    const std::string to_lan = p::send_failure_text(EHOSTUNREACH, "No route to host.\n", lan);
    const std::string to_wan = p::send_failure_text(EHOSTUNREACH, "No route to host", wan);
    const std::string number = "No route to host (error " + std::to_string(EHOSTUNREACH) + ")";
    JAGE_CHECK(to_lan.starts_with(number) && to_wan == number);
#if defined(__APPLE__)
    JAGE_CHECK(to_lan.find("Privacy & Security > Local Network") != std::string::npos);
#else
    JAGE_CHECK(to_lan == number);
#endif
    JAGE_CHECK(p::send_failure_text(EMSGSIZE, "Message too long", lan).find("Local Network") == std::string::npos);
}

// What carries nothing holds nothing back: one call reads past empty datagrams to the first with content, and "nothing waits" is true.
JAGE_TEST(net, a_receive_goes_past_datagrams_that_carry_nothing) {
    Pair udp;
    std::uint8_t buffer[64];
    for (int i = 0; i < 5; ++i) udp.send(0);
    udp.send(9);
    udp.settle();
    JAGE_CHECK(udp.read(buffer) == 9);
    JAGE_CHECK(udp.to.passed_over() == 5);
    JAGE_CHECK(udp.read(buffer) == 0);
}

// One call takes a bounded number of them and says that more may wait.
JAGE_TEST(net, a_receive_passes_over_a_bounded_number_and_says_so) {
    Pair udp;
    std::uint8_t buffer[64];
    for (std::uint32_t i = 0; i < 2 * p::kPassedOverPerCall + 3; ++i) udp.send(0);
    udp.send(9);
    udp.settle();
    JAGE_CHECK(udp.read(buffer) == p::kPassedOver && udp.to.passed_over() == p::kPassedOverPerCall);
    JAGE_CHECK(udp.read(buffer) == p::kPassedOver && udp.to.passed_over() == 2 * p::kPassedOverPerCall);
    JAGE_CHECK(udp.read(buffer) == 9 && udp.to.passed_over() == 2 * p::kPassedOverPerCall + 3);
}

// A send that met a closed port reports back into the socket it came from: the next receive reads what waits all the same.
JAGE_TEST(net, a_receive_goes_past_the_report_of_a_closed_port) {
    Pair udp;
    std::uint8_t buffer[64];
    p::SocketAddress closed;
    {
        p::UdpSocket gone;
        JAGE_CHECK(gone.open(udp.here));
        closed = gone.local_address();
    }
    for (int i = 0; i < 3; ++i) (void)udp.to.send_to(closed, buffer);
    p::sleep_ns(50'000'000);
    udp.send(9);
    udp.settle();
    JAGE_CHECK(udp.read(buffer) == 9);
}

#if defined(_WIN32)
// Windows refuses a datagram longer than the buffer and drops it: the one behind it is read by the same call.
JAGE_TEST(net, a_receive_goes_past_a_datagram_longer_than_its_buffer) {
    Pair udp;
    std::uint8_t buffer[64];
    udp.send(sizeof buffer + 1);
    udp.send(9);
    udp.settle();
    JAGE_CHECK(udp.read(buffer) == 9 && udp.to.passed_over() == 1);
}
#endif
