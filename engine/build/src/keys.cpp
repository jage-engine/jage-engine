// The build signature, the host platform's name and the manifest key a player trusts (manual 28, "Signing"): a server links them alone.
#include <sodium.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <string>
#include <string_view>

#include "player_key_slot.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/probes.hpp"
#include "jage/build/pack.hpp"
#include "jage/platform/process.hpp"

#ifndef JAGE_BUILD_TREE
#define JAGE_BUILD_TREE 0
#endif
#ifndef JAGE_RELEASE_PUBLIC_KEY
#define JAGE_RELEASE_PUBLIC_KEY ""
#endif
namespace jage::build {
namespace {

#if defined(__ANDROID__)
constexpr char kManifestKeyStamp [[gnu::used, gnu::retain, gnu::section(".rodata.jage.manifest")]][] =
    "jage-manifest-key=" JAGE_RELEASE_PUBLIC_KEY "\n";
#endif

// the slot `jage build` fills in a copied player (manual 28, "A game's own release key"), under a name the file's own tables hold
#if defined(__ELF__)
struct SlotNote {
    std::uint32_t name_size, size, type;
    char name[8];
    detail::PlayerKeySlot slot;
};
alignas(4)
#if defined(__clang__)
__attribute__((no_sanitize("address")))
#endif
constexpr SlotNote kSlotNote [[gnu::used, gnu::section(".note.jage.key")]] = {5, sizeof(detail::PlayerKeySlot), detail::kPlayerKeyNote, "JAGE", detail::kUnfilledSlot};
constexpr const detail::PlayerKeySlot& kSlot = kSlotNote.slot;
#elif defined(__APPLE__)
constexpr detail::PlayerKeySlot kSlot [[gnu::used, gnu::section("__TEXT,__jage_key")]] = detail::kUnfilledSlot;
#elif defined(_WIN32)
#pragma section(".jagekey", read)
__declspec(allocate(".jagekey")) const detail::PlayerKeySlot kSlot = detail::kUnfilledSlot;
#else
constexpr detail::PlayerKeySlot kSlot = detail::kUnfilledSlot;
#endif

bool sodium_ready() {
    static const bool ok = sodium_init() >= 0;
    return ok;
}

std::string to_hex(std::span<const std::uint8_t> bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string s;
    s.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) { s.push_back(digits[b >> 4]); s.push_back(digits[b & 15]); }
    return s;
}

bool from_hex(std::string_view hex, std::span<std::uint8_t> out) {
    if (hex.size() != out.size() * 2) return false;
    auto nibble = [](char c) -> int { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    for (std::size_t i = 0; i < out.size(); ++i) {
        const int hi = nibble(hex[i * 2]), lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return true;
}

}  // namespace

std::string SigningKey::public_hex() const {
    std::array<std::uint8_t, crypto_sign_PUBLICKEYBYTES> pk{};
    std::array<std::uint8_t, crypto_sign_SECRETKEYBYTES> sk{};
    if (!sodium_ready()) return {};
    crypto_sign_seed_keypair(pk.data(), sk.data(), seed.data());
    sodium_memzero(sk.data(), sk.size());
    return to_hex(pk);
}

std::string SigningKey::sign_hex(std::span<const std::uint8_t> message) const {
    std::array<std::uint8_t, crypto_sign_PUBLICKEYBYTES> pk{};
    std::array<std::uint8_t, crypto_sign_SECRETKEYBYTES> sk{};
    std::array<std::uint8_t, crypto_sign_BYTES> sig{};
    if (!sodium_ready()) return {};
    crypto_sign_seed_keypair(pk.data(), sk.data(), seed.data());
    crypto_sign_detached(sig.data(), nullptr, message.data(), message.size(), sk.data());
    sodium_memzero(sk.data(), sk.size());
    return to_hex(sig);
}

SigningKey SigningKey::development() {
    SigningKey k;
    k.seed = core::sha256(std::string_view("JAGE development build signing key; published in the engine source")).bytes;
    return k;
}

bool SigningKey::from_hex(std::string_view hex, SigningKey& out) { return build::from_hex(hex, out.seed); }

bool verify_signature(std::string_view public_hex, std::span<const std::uint8_t> message, std::string_view signature_hex) {
    std::array<std::uint8_t, crypto_sign_PUBLICKEYBYTES> pk{};
    std::array<std::uint8_t, crypto_sign_BYTES> sig{};
    if (!sodium_ready() || !from_hex(public_hex, pk) || !from_hex(signature_hex, sig)) return false;
    return crypto_sign_verify_detached(sig.data(), message.data(), message.size(), pk.data()) == 0;
}

bool parse_key(std::string_view hex, PackKey& out) { return from_hex(hex, out); }

std::string host_platform() { return std::string(core::platform_descriptor::kName); }

std::string trusted_manifest_key() {
#ifdef JAGE_RELEASE_PUBLIC_KEY
    if (std::string_view(JAGE_RELEASE_PUBLIC_KEY).size() == 64) return JAGE_RELEASE_PUBLIC_KEY;
#endif
    // volatile: the bytes of the file, not the zeros this source wrote
    std::array<std::uint8_t, sizeof kSlot.key> own{};
    const volatile std::uint8_t* const slot = kSlot.key;
    for (std::size_t i = 0; i < own.size(); ++i) own[i] = slot[i];
    if (std::any_of(own.begin(), own.end(), [](std::uint8_t b) { return b != 0; })) return to_hex(own);
    return SigningKey::development().public_hex();
}

bool engine_in_build_tree() {
#if JAGE_BUILD_TREE
    return std::string_view(JAGE_RELEASE_PUBLIC_KEY).empty();
#else
    return false;
#endif
}

namespace {
// `jage test-scene` skips a probe for want of test data in an installed engine alone
[[maybe_unused]] const bool g_kind_said = (core::set_installed_engine(!engine_in_build_tree()), true);
}  // namespace

std::string test_tool_pins() {
    std::string file;
    if (!engine_in_build_tree() || !platform::get_env("JAGE_TOOL_PINS", file)) return {};
    return file;
}

namespace {
std::atomic<ContentMounter> g_content_mounter{nullptr};
}  // namespace

void set_content_mounter(ContentMounter mounter) noexcept { g_content_mounter.store(mounter); }
ContentMounter content_mounter() noexcept { return g_content_mounter.load(); }

}  // namespace jage::build
