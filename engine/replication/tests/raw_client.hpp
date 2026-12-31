#pragma once
#include "jage/replication/session.hpp"
#include "jage/test/test.hpp"

namespace jage::replication::testing {

// Use the host's link with a plain transport when the test supplies the first message itself.
inline void raw_connect(LocalHost& host, std::size_t i, std::int64_t now) {
    auto& transport = *host.client(i).transport_client();
    const net::Address server = host.server().listen_address();
    const auto token = local_token(i + 1, std::span(&server, 1));
    test::check(transport.connect(token, now), "the plain transport starts");
}

}  // namespace jage::replication::testing
