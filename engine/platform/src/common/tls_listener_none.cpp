// The server half where the engine ends no TLS (Linux, consoles, Android, the web): a terminator in front of the server does.
#include "jage/platform/tls.hpp"

namespace jage::platform {

struct TlsListener::Impl {};

bool tls_listener_available() noexcept { return false; }
bool tls_session_stores_user_keys() noexcept { return true; }

TlsListener::TlsListener() noexcept = default;
TlsListener::~TlsListener() = default;
bool TlsListener::listen(std::string_view, std::uint16_t, std::span<const std::uint8_t>, std::string_view, std::string& error) {
    error = "JAGE ends no TLS for a server on this platform; run the server behind a TLS terminator (manual chapter 10)";
    return false;
}
std::uint16_t TlsListener::port() const noexcept { return 0; }
bool TlsListener::accept(TlsStream&, int) { return false; }
void TlsListener::set_handshake_timeout(int ms) noexcept { if (ms > 0) handshake_timeout_ms_ = ms; }
void TlsListener::close() noexcept {}

}  // namespace jage::platform
