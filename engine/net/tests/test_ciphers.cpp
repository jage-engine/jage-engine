#define JAGE_NET_WITH_QUIC 1
#include <algorithm>
#include <initializer_list>
#include <string>
#include <string_view>

#include "net_fixture.hpp"
#include "third_party.hpp"

using namespace jage::net::testing;
using jage::test::check;

namespace {
Bytes hex(std::string_view h) {
    Bytes out;
    for (std::size_t i = 0; i + 1 < h.size(); i += 2) out.push_back(static_cast<std::uint8_t>(std::stoi(std::string(h.substr(i, 2)), nullptr, 16)));
    return out;
}
}  // namespace

// minicrypto's AES took 1.8 ms for one datagram: ours on libsodium give the same bytes, and a header's mask is that of RFC 9001, A.2 and A.5.
JAGE_TEST(webtransport, the_ciphers_on_libsodium_are_those_of_the_standard) {
    const auto same = [](ptls_aead_algorithm_t* ours, ptls_aead_algorithm_t* theirs, const char* what) {
        Bytes key(ours->key_size), iv(ours->iv_size), aad(29);
        randombytes_buf(key.data(), key.size());
        randombytes_buf(iv.data(), iv.size());
        randombytes_buf(aad.data(), aad.size());
        ptls_aead_context_t* seal = ptls_aead_new_direct(ours, 1, key.data(), iv.data());
        ptls_aead_context_t* open = ptls_aead_new_direct(ours, 0, key.data(), iv.data());
        ptls_aead_context_t* theirs_seal = ptls_aead_new_direct(theirs, 1, key.data(), iv.data());
        bool equal = true, opened = true, refused = true;
        for (const std::size_t n : std::initializer_list<std::size_t>{0, 1, 15, 16, 17, 255, 1200}) {
            Bytes clear(n), a(n + 16), b(n + 16), back(n + 16);
            if (!clear.empty()) randombytes_buf(clear.data(), n);
            const std::uint64_t seq = 0x1234567890ull + n;
            equal = equal && ptls_aead_encrypt(seal, a.data(), clear.data(), n, seq, aad.data(), aad.size()) == n + 16;
            (void)ptls_aead_encrypt(theirs_seal, b.data(), clear.data(), n, seq, aad.data(), aad.size());
            equal = equal && a == b;
            // two pieces and one buffer for both, as a caller may give them
            Bytes held(n + 16);
            std::copy(clear.begin(), clear.end(), held.begin());
            ptls_iovec_t pieces[] = {ptls_iovec_init(held.data(), n / 3), ptls_iovec_init(held.data() + n / 3, n - n / 3)};
            (void)ptls_aead_encrypt_v(seal, held.data(), pieces, 2, seq, aad.data(), aad.size());
            equal = equal && held == b;
            opened = opened && ptls_aead_decrypt(open, back.data(), b.data(), b.size(), seq, aad.data(), aad.size()) == n && std::equal(clear.begin(), clear.end(), back.begin());
            b[n / 2] ^= 1;
            refused = refused && ptls_aead_decrypt(open, back.data(), b.data(), b.size(), seq, aad.data(), aad.size()) == SIZE_MAX;
        }
        refused = refused && ptls_aead_decrypt(open, aad.data(), aad.data(), 15, 0, nullptr, 0) == SIZE_MAX;
        check(equal, (std::string(what) + ": the bytes of minicrypto").c_str());
        check(opened && refused, (std::string(what) + ": opened, and a changed or short one refused").c_str());
        ptls_aead_free(seal);
        ptls_aead_free(open);
        ptls_aead_free(theirs_seal);
    };
    same(&jage_ptls_aes128gcm, &ptls_minicrypto_aes128gcm, "AES-128-GCM");
    same(&jage_ptls_chacha20poly1305, &ptls_minicrypto_chacha20poly1305, "ChaCha20-Poly1305");
    const auto mask = [](ptls_cipher_algorithm_t* of, std::string_view key, std::string_view sample, bool aes) {
        ptls_cipher_context_t* c = ptls_cipher_new(of, 1, hex(key).data());
        const Bytes s = hex(sample), zero(16);
        Bytes out(16);
        ptls_cipher_init(c, s.data());
        ptls_cipher_encrypt(c, out.data(), aes ? s.data() : zero.data(), 16);
        ptls_cipher_free(c);
        out.resize(5);
        return out;
    };
    check(mask(&jage_ptls_aes128ecb, "9f50449e04a0e810283a1e9933adedd2", "d1b1c98dd7689fb8ec11d242b123dc9b", true) == hex("437b9aec36"), "AES mask of RFC 9001, A.2");
    check(mask(&jage_ptls_chacha20, "25a282b9e82f06f21f488917a4fc8f1b73573685608597d0efcb076b0ab7a7a4", "5e5cd55c41f69080575d7999c25a5bfb", false) == hex("aefefe7d03"), "ChaCha20 mask of RFC 9001, A.5");
}

// The packets of an open connection are ChaCha20-Poly1305's: Chrome, Firefox and Safari offer it beside AES, and a client with AES alone is refused.
JAGE_TEST(webtransport, a_server_agrees_on_chacha20_poly1305) {
    static ptls_cipher_suite_t aes256 = {0x1302, &jage_ptls_aes128gcm, &ptls_minicrypto_sha256, "stands for AES-256-GCM"};
    ptls_cipher_suite_t* const lists[][4] = {{&jage_ptls_aes128gcmsha256, &aes256, &jage_ptls_chacha20poly1305sha256, nullptr},
                                             {&aes256, &jage_ptls_chacha20poly1305sha256, &jage_ptls_aes128gcmsha256, nullptr},
                                             {&jage_ptls_aes128gcmsha256, nullptr}};
    ptls_key_exchange_algorithm_t* exchanges[] = {&ptls_minicrypto_secp256r1, nullptr};
    for (const auto& offered : lists) {
        ptls_context_t ours{}, theirs{};
        for (ptls_context_t* c : {&ours, &theirs}) {
            c->random_bytes = &ptls_minicrypto_random_bytes;
            c->get_time = &ptls_get_time;
            c->key_exchanges = exchanges;
        }
        ours.cipher_suites = jage_ptls_server_suites;
        ours.server_cipher_preference = 1;
        theirs.cipher_suites = const_cast<ptls_cipher_suite_t**>(offered);
        ptls_t* const server = ptls_server_new(&ours);
        ptls_t* const client = ptls_client_new(&theirs);
        std::uint8_t scratch[2][16];
        ptls_buffer_t hello, answer;
        ptls_buffer_init(&hello, scratch[0], sizeof scratch[0]);
        ptls_buffer_init(&answer, scratch[1], sizeof scratch[1]);
        check(ptls_handshake(client, &hello, nullptr, nullptr, nullptr) == PTLS_ERROR_IN_PROGRESS, "the client greets");
        std::size_t length = hello.off;
        (void)ptls_handshake(server, &answer, hello.base, &length, nullptr);  // it ends there: the test's server holds no certificate
        const ptls_cipher_suite_t* agreed = ptls_get_cipher(server);
        const bool offers = &offered != &lists[2];
        check(offers ? agreed != nullptr && agreed->id == PTLS_CIPHER_SUITE_CHACHA20_POLY1305_SHA256 : agreed == nullptr, offers ? "ChaCha20-Poly1305 whatever stands first" : "no suite with AES alone");
        ptls_buffer_dispose(&hello);
        ptls_buffer_dispose(&answer);
        ptls_free(server);
        ptls_free(client);
    }
}
