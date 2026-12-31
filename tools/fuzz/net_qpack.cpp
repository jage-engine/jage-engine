// The QPACK field section decoder and the Huffman decoder under WebTransport's CONNECT requests.
#include <string>

#include "fuzz.hpp"
#include "jage/net/webtransport.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    namespace h3 = jage::net::h3;
    std::vector<h3::Field> fields;
    (void)h3::qpack_decode(input, fields);
    std::string text;
    (void)h3::huffman_decode(input, text, 4096);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    namespace h3 = jage::net::h3;
    const std::vector<h3::Field> connect = {{":method", "CONNECT"}, {":scheme", "https"}, {":authority", "game.example:4433"}, {":path", "/jage?x=1"},
                                            {":protocol", "webtransport"}, {"origin", "https://play.example"}, {"sec-webtransport-http3-draft02", "1"}};
    const std::vector<h3::Field> response = {{":status", "200"}, {"sec-webtransport-http3-draft", "draft02"}, {"x-custom", "value with spaces"}};
    std::vector<jage::fuzz::Bytes> out(4);
    h3::qpack_encode(connect, out[0], true);
    h3::qpack_encode(connect, out[1], false);
    h3::qpack_encode(response, out[2], true);
    h3::huffman_encode("https://play.example/jage?room=12", out[3]);
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(net_qpack, run, seeds);
