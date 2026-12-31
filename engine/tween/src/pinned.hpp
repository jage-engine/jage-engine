#pragma once
#include <cstdint>

// The pinned bits of the ease table: equal on every platform (manual 43, "Determinism").
namespace jage::tween::detail {

inline constexpr std::uint64_t kPinnedTableDigest = 0x6a4a93237b5cf90aull;
inline constexpr std::uint32_t kPinnedSamples = 1000000;
// evaluation_digest(e, kPinnedSamples) in enum order
inline constexpr std::uint64_t kPinnedEvaluationDigests[31] = {
    0x72bd67b0e18208bdull,  // Linear
    0x29a84a0e6148903eull,  // InSine
    0x3f3b7846f21ddf82ull,  // OutSine
    0x5bafc0f0261ff3ccull,  // InOutSine
    0x76002400718e3449ull,  // InQuad
    0x193a9a16ee7098e2ull,  // OutQuad
    0x152a2f58bc1ff70dull,  // InOutQuad
    0xe09f358ab227c33cull,  // InCubic
    0xfd1ec09239fead68ull,  // OutCubic
    0xa246be4a9041fc6eull,  // InOutCubic
    0x98b0544d366b19fbull,  // InQuart
    0x2ebc3a52d59ce44dull,  // OutQuart
    0x131c15c450cd5995ull,  // InOutQuart
    0x38d847456c46032cull,  // InQuint
    0x9360a613df7775a0ull,  // OutQuint
    0xaf89398db129d337ull,  // InOutQuint
    0x4b3bb592ee63e67eull,  // InExpo
    0xb39c791fe1d59052ull,  // OutExpo
    0x62c5bb70de6b3960ull,  // InOutExpo
    0xc2e92290447a98c3ull,  // InCirc
    0x5e0f88e402dbddafull,  // OutCirc
    0xfd55a85ae98f058dull,  // InOutCirc
    0x212c0be049b70167ull,  // InBack
    0x2d7e203ff46bc1f7ull,  // OutBack
    0xcea838a931e4172bull,  // InOutBack
    0xab26d988b1b22231ull,  // InElastic
    0x3b37321c99ffdb97ull,  // OutElastic
    0x3438923c98fe80f4ull,  // InOutElastic
    0xad9850a02b652dfbull,  // InBounce
    0xf460fd3a13cf8f82ull,  // OutBounce
    0x27d03cceda8b7e3dull,  // InOutBounce
};

}  // namespace jage::tween::detail
