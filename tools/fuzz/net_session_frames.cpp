// The frames inside a decrypted packet (acks, messages, fragments, welcome, path and disconnect frames): up to four packets of the input go through Session::read, then its delivery, writing and timers.
#include <array>

#include "fuzz.hpp"
#include "session.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    if (input.size() < 4) return 0;
    const std::span<const std::uint8_t> body = input.subspan(3);
    std::size_t cuts[3];
    std::size_t at = 0;
    for (int i = 0; i < 3; ++i) {
        at += input[static_cast<std::size_t>(i)] % (body.size() - at + 1);
        cuts[i] = at;
    }
    const std::size_t bounds[5] = {0, cuts[0], cuts[1], cuts[2], body.size()};
    jage::net::Config config;
    jage::net::Session session(config, 0);
    std::int64_t now = 1'000'000'000;
    std::uint64_t seq = 0;
    for (int i = 0; i < 4; ++i) {
        std::span<const std::uint8_t> packet = body.subspan(bounds[i], bounds[i + 1] - bounds[i]);
        if (packet.size() > jage::net::kMaxPlaintext) packet = packet.first(jage::net::kMaxPlaintext);
        jage::net::Control control;
        (void)session.read(seq++, packet, now, control);
        std::uint8_t channel = 0;
        std::span<const std::uint8_t> data;
        while (session.poll(channel, data)) {}
        std::array<std::uint8_t, jage::net::kMaxPlaintext> out{};
        (void)session.write(seq++, now, out, true);
        now += 20'000'000;
        session.update(now);
    }
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    // cut positions 0, then a message frame on channel 0 (id 1, 2 bytes), an ack frame, a fragment frame
    return {{0, 0, 0, 3, 0, 1, 2, 'h', 'i'}, {0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0}, {0, 0, 0, 4, 0, 1, 10, 0, 4, 'a', 'b', 'c', 'd'}, {0, 0, 0, 8, 1}, {0, 0, 0, 8, 1, 0xff}, {0, 0, 0, 8, 1, 0xff, 0xff}};
}

}  // namespace

JAGE_FUZZ_HARNESS(net_session_frames, run, seeds);
