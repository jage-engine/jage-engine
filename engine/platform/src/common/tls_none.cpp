// The client half on platforms without a TLS library (consoles, Android, the web): no connection opens.
#include "jage/platform/tls.hpp"

namespace jage::platform {

struct TlsStream::Impl {};

bool tls_available() noexcept { return false; }
TlsMissing tls_missing() { return {"JAGE opens no https connection on this platform", "reach the server through a TLS terminator (manual chapter 10)"}; }
std::string tls_library() { return {}; }

TlsStream::TlsStream() noexcept = default;
TlsStream::~TlsStream() = default;
TlsStream::TlsStream(TlsStream&&) noexcept = default;
TlsStream& TlsStream::operator=(TlsStream&&) noexcept = default;
bool TlsStream::connect(std::string_view, std::uint16_t, const TlsClientOptions&, int) { return false; }
bool TlsStream::send_all(std::span<const std::uint8_t>) { return false; }
std::ptrdiff_t TlsStream::recv_some(std::span<std::uint8_t>) { return -1; }
bool TlsStream::open() const noexcept { return false; }
void TlsStream::set_timeout(int) {}
void TlsStream::close() noexcept {}

}  // namespace jage::platform
