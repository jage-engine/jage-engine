// x^y after math/pow.c, math/pow_log_data.c and math/exp_data.c of Arm's optimized-routines v26.07, in its form without fused operations.
// Copyright (c) 2018-2026, Arm Limited. SPDX-License-Identifier: MIT
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "jage/core/detmath.hpp"

// No fused multiply-adds: every operation rounds on its own, so the result is the same on every compiler and CPU.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::core::detmath {
namespace {

// 1/c, log(c) rounded to 43 bits after the point, and the rest of log(c), for c near the middle of 128 parts of [0x1.69555p-1, 0x1.69555p0)
struct LogPart { double inverse, log, rest; };
constexpr LogPart kLogTable[128] = {
    {0x1.6ap+0, -0x1.62c82f2b9c8p-2, 0x1.ab4242837568p-48}, {0x1.68p+0, -0x1.5d1bdbf5808p-2, -0x1.ca508d8e0f72p-46},
    {0x1.66p+0, -0x1.57677174558p-2, -0x1.362a4d5b6506dp-45}, {0x1.64p+0, -0x1.51aad872df8p-2, -0x1.684e49eb067d5p-49},
    {0x1.62p+0, -0x1.4be5f957778p-2, -0x1.41b6993293eep-47}, {0x1.6p+0, -0x1.4618bc21c6p-2, 0x1.3d82f484c84ccp-46},
    {0x1.5ep+0, -0x1.404308686a8p-2, 0x1.c42f3ed820b3ap-50}, {0x1.5cp+0, -0x1.3a64c556948p-2, 0x1.0b1c68651946p-45},
    {0x1.5ap+0, -0x1.347dd9a988p-2, 0x1.5594dd4c58092p-45}, {0x1.58p+0, -0x1.2e8e2bae12p-2, 0x1.67b1e99b72bd8p-45},
    {0x1.56p+0, -0x1.2895a13de88p-2, 0x1.5ca14b6cfb03fp-46}, {0x1.56p+0, -0x1.2895a13de88p-2, 0x1.5ca14b6cfb03fp-46},
    {0x1.54p+0, -0x1.22941fbcf78p-2, -0x1.65a242853da76p-46}, {0x1.52p+0, -0x1.1c898c16998p-2, -0x1.fafbc68e75404p-46},
    {0x1.5p+0, -0x1.1675cababa8p-2, 0x1.f1fc63382a8fp-46}, {0x1.4ep+0, -0x1.1058bf9ae48p-2, -0x1.6a8c4fd055a66p-45},
    {0x1.4cp+0, -0x1.0a324e2739p-2, -0x1.c6bee7ef4030ep-47}, {0x1.4ap+0, -0x1.0402594b4dp-2, -0x1.036b89ef42d7fp-48},
    {0x1.4ap+0, -0x1.0402594b4dp-2, -0x1.036b89ef42d7fp-48}, {0x1.48p+0, -0x1.fb9186d5e4p-3, 0x1.d572aab993c87p-47},
    {0x1.46p+0, -0x1.ef0adcbdc6p-3, 0x1.b26b79c86af24p-45}, {0x1.44p+0, -0x1.e27076e2afp-3, -0x1.72f4f543fff1p-46},
    {0x1.42p+0, -0x1.d5c216b4fcp-3, 0x1.1ba91bbca681bp-45}, {0x1.4p+0, -0x1.c8ff7c79aap-3, 0x1.7794f689f8434p-45},
    {0x1.4p+0, -0x1.c8ff7c79aap-3, 0x1.7794f689f8434p-45}, {0x1.3ep+0, -0x1.bc286742d9p-3, 0x1.94eb0318bb78fp-46},
    {0x1.3cp+0, -0x1.af3c94e80cp-3, 0x1.a4e633fcd9066p-52}, {0x1.3ap+0, -0x1.a23bc1fe2bp-3, -0x1.58c64dc46c1eap-45},
    {0x1.3ap+0, -0x1.a23bc1fe2bp-3, -0x1.58c64dc46c1eap-45}, {0x1.38p+0, -0x1.9525a9cf45p-3, -0x1.ad1d904c1d4e3p-45},
    {0x1.36p+0, -0x1.87fa06520dp-3, 0x1.bbdbf7fdbfa09p-45}, {0x1.34p+0, -0x1.7ab890210ep-3, 0x1.bdb9072534a58p-45},
    {0x1.34p+0, -0x1.7ab890210ep-3, 0x1.bdb9072534a58p-45}, {0x1.32p+0, -0x1.6d60fe719dp-3, -0x1.0e46aa3b2e266p-46},
    {0x1.3p+0, -0x1.5ff3070a79p-3, -0x1.e9e439f105039p-46}, {0x1.3p+0, -0x1.5ff3070a79p-3, -0x1.e9e439f105039p-46},
    {0x1.2ep+0, -0x1.526e5e3a1bp-3, -0x1.0de8b90075b8fp-45}, {0x1.2cp+0, -0x1.44d2b6ccb8p-3, 0x1.70cc16135783cp-46},
    {0x1.2cp+0, -0x1.44d2b6ccb8p-3, 0x1.70cc16135783cp-46}, {0x1.2ap+0, -0x1.371fc201e9p-3, 0x1.178864d27543ap-48},
    {0x1.28p+0, -0x1.29552f81ffp-3, -0x1.48d301771c408p-45}, {0x1.26p+0, -0x1.1b72ad52f6p-3, -0x1.e80a41811a396p-45},
    {0x1.26p+0, -0x1.1b72ad52f6p-3, -0x1.e80a41811a396p-45}, {0x1.24p+0, -0x1.0d77e7cd09p-3, 0x1.a699688e85bf4p-47},
    {0x1.24p+0, -0x1.0d77e7cd09p-3, 0x1.a699688e85bf4p-47}, {0x1.22p+0, -0x1.fec9131dbep-4, -0x1.575545ca333f2p-45},
    {0x1.2p+0, -0x1.e27076e2bp-4, 0x1.a342c2af0003cp-45}, {0x1.2p+0, -0x1.e27076e2bp-4, 0x1.a342c2af0003cp-45},
    {0x1.1ep+0, -0x1.c5e548f5bcp-4, -0x1.d0c57585fbe06p-46}, {0x1.1cp+0, -0x1.a926d3a4aep-4, 0x1.53935e85baac8p-45},
    {0x1.1cp+0, -0x1.a926d3a4aep-4, 0x1.53935e85baac8p-45}, {0x1.1ap+0, -0x1.8c345d631ap-4, 0x1.37c294d2f5668p-46},
    {0x1.1ap+0, -0x1.8c345d631ap-4, 0x1.37c294d2f5668p-46}, {0x1.18p+0, -0x1.6f0d28ae56p-4, -0x1.69737c93373dap-45},
    {0x1.16p+0, -0x1.51b073f062p-4, 0x1.f025b61c65e57p-46}, {0x1.16p+0, -0x1.51b073f062p-4, 0x1.f025b61c65e57p-46},
    {0x1.14p+0, -0x1.341d7961bep-4, 0x1.c5edaccf913dfp-45}, {0x1.14p+0, -0x1.341d7961bep-4, 0x1.c5edaccf913dfp-45},
    {0x1.12p+0, -0x1.16536eea38p-4, 0x1.47c5e768fa309p-46}, {0x1.1p+0, -0x1.f0a30c0118p-5, 0x1.d599e83368e91p-45},
    {0x1.1p+0, -0x1.f0a30c0118p-5, 0x1.d599e83368e91p-45}, {0x1.0ep+0, -0x1.b42dd71198p-5, 0x1.c827ae5d6704cp-46},
    {0x1.0ep+0, -0x1.b42dd71198p-5, 0x1.c827ae5d6704cp-46}, {0x1.0cp+0, -0x1.77458f632cp-5, -0x1.cfc4634f2a1eep-45},
    {0x1.0cp+0, -0x1.77458f632cp-5, -0x1.cfc4634f2a1eep-45}, {0x1.0ap+0, -0x1.39e87b9fecp-5, 0x1.502b7f526feaap-48},
    {0x1.0ap+0, -0x1.39e87b9fecp-5, 0x1.502b7f526feaap-48}, {0x1.08p+0, -0x1.f829b0e78p-6, -0x1.980267c7e09e4p-45},
    {0x1.08p+0, -0x1.f829b0e78p-6, -0x1.980267c7e09e4p-45}, {0x1.06p+0, -0x1.7b91b07d58p-6, -0x1.88d5493faa639p-45},
    {0x1.04p+0, -0x1.fc0a8b0fcp-7, -0x1.f1e7cf6d3a69cp-50}, {0x1.04p+0, -0x1.fc0a8b0fcp-7, -0x1.f1e7cf6d3a69cp-50},
    {0x1.02p+0, -0x1.fe02a6b1p-8, -0x1.9e23f0dda40e4p-46}, {0x1.02p+0, -0x1.fe02a6b1p-8, -0x1.9e23f0dda40e4p-46},
    {0x1p+0, 0x0p0, 0x0p0}, {0x1p+0, 0x0p0, 0x0p0},
    {0x1.fcp-1, 0x1.010157589p-7, -0x1.0c76b999d2be8p-46}, {0x1.f8p-1, 0x1.0205658938p-6, -0x1.3dc5b06e2f7d2p-45},
    {0x1.f4p-1, 0x1.8492528c9p-6, -0x1.aa0ba325a0c34p-45}, {0x1.fp-1, 0x1.0415d89e74p-5, 0x1.111c05cf1d753p-47},
    {0x1.ecp-1, 0x1.466aed42ep-5, -0x1.c167375bdfd28p-45}, {0x1.e8p-1, 0x1.894aa149fcp-5, -0x1.97995d05a267dp-46},
    {0x1.e4p-1, 0x1.ccb73cdddcp-5, -0x1.a68f247d82807p-46}, {0x1.e2p-1, 0x1.eea31c006cp-5, -0x1.e113e4fc93b7bp-47},
    {0x1.dep-1, 0x1.1973bd1466p-4, -0x1.5325d560d9e9bp-45}, {0x1.dap-1, 0x1.3bdf5a7d1ep-4, 0x1.cc85ea5db4ed7p-45},
    {0x1.d6p-1, 0x1.5e95a4d97ap-4, -0x1.c69063c5d1d1ep-45}, {0x1.d4p-1, 0x1.700d30aeacp-4, 0x1.c1e8da99ded32p-49},
    {0x1.dp-1, 0x1.9335e5d594p-4, 0x1.3115c3abd47dap-45}, {0x1.ccp-1, 0x1.b6ac88dad6p-4, -0x1.390802bf768e5p-46},
    {0x1.cap-1, 0x1.c885801bc4p-4, 0x1.646d1c65aacd3p-45}, {0x1.c6p-1, 0x1.ec739830a2p-4, -0x1.dc068afe645ep-45},
    {0x1.c4p-1, 0x1.fe89139dbep-4, -0x1.534d64fa10afdp-45}, {0x1.cp-1, 0x1.1178e8227ep-3, 0x1.1ef78ce2d07f2p-45},
    {0x1.bep-1, 0x1.1aa2b7e23fp-3, 0x1.ca78e44389934p-45}, {0x1.bap-1, 0x1.2d1610c868p-3, 0x1.39d6ccb81b4a1p-47},
    {0x1.b8p-1, 0x1.365fcb0159p-3, 0x1.62fa8234b7289p-51}, {0x1.b4p-1, 0x1.4913d8333bp-3, 0x1.5837954fdb678p-45},
    {0x1.b2p-1, 0x1.527e5e4a1bp-3, 0x1.633e8e5697dc7p-45}, {0x1.aep-1, 0x1.6574ebe8c1p-3, 0x1.9cf8b2c3c2e78p-46},
    {0x1.acp-1, 0x1.6f0128b757p-3, -0x1.5118de59c21e1p-45}, {0x1.aap-1, 0x1.7898d85445p-3, -0x1.c661070914305p-46},
    {0x1.a6p-1, 0x1.8beafeb39p-3, -0x1.73d54aae92cd1p-47}, {0x1.a4p-1, 0x1.95a5adcf7p-3, 0x1.7f22858a0ff6fp-47},
    {0x1.ap-1, 0x1.a93ed3c8aep-3, -0x1.8724350562169p-45}, {0x1.9ep-1, 0x1.b31d8575bdp-3, -0x1.c358d4eace1aap-47},
    {0x1.9cp-1, 0x1.bd087383bep-3, -0x1.d4bc4595412b6p-45}, {0x1.9ap-1, 0x1.c6ffbc6f01p-3, -0x1.1ec72c5962bd2p-48},
    {0x1.96p-1, 0x1.db13db0d49p-3, -0x1.aff2af715b035p-45}, {0x1.94p-1, 0x1.e530effe71p-3, 0x1.212276041f43p-51},
    {0x1.92p-1, 0x1.ef5ade4ddp-3, -0x1.a211565bb8e11p-51}, {0x1.9p-1, 0x1.f991c6cb3bp-3, 0x1.bcbecca0cdf3p-46},
    {0x1.8cp-1, 0x1.07138604d58p-2, 0x1.89cdb16ed4e91p-48}, {0x1.8ap-1, 0x1.0c42d67616p-2, 0x1.7188b163ceae9p-45},
    {0x1.88p-1, 0x1.1178e8227e8p-2, -0x1.c210e63a5f01cp-45}, {0x1.86p-1, 0x1.16b5ccbacf8p-2, 0x1.b9acdf7a51681p-45},
    {0x1.84p-1, 0x1.1bf99635a68p-2, 0x1.ca6ed5147bdb7p-45}, {0x1.82p-1, 0x1.214456d0eb8p-2, 0x1.a87deba46baeap-47},
    {0x1.7ep-1, 0x1.2bef07cdc9p-2, 0x1.a9cfa4a5004f4p-45}, {0x1.7cp-1, 0x1.314f1e1d36p-2, -0x1.8e27ad3213cb8p-45},
    {0x1.7ap-1, 0x1.36b6776be1p-2, 0x1.16ecdb0f177c8p-46}, {0x1.78p-1, 0x1.3c25277333p-2, 0x1.83b54b606bd5cp-46},
    {0x1.76p-1, 0x1.419b423d5e8p-2, 0x1.8e436ec90e09dp-47}, {0x1.74p-1, 0x1.4718dc271c8p-2, -0x1.f27ce0967d675p-45},
    {0x1.72p-1, 0x1.4c9e09e173p-2, -0x1.e20891b0ad8a4p-45}, {0x1.7p-1, 0x1.522ae0738ap-2, 0x1.ebe708164c759p-45},
    {0x1.6ep-1, 0x1.57bf753c8dp-2, 0x1.fadedee5d40efp-46}, {0x1.6cp-1, 0x1.5d5bddf596p-2, -0x1.a0b2a08a465dcp-47},
};

// 2^(i/128) as the bits of a double less i << 45, and what that rounding left out, relative to it
struct ExpPart { std::uint64_t rest, scale; };
constexpr ExpPart kExpTable[128] = {
    {0x0000000000000000ULL, 0x3ff0000000000000ULL}, {0x3c9b3b4f1a88bf6eULL, 0x3feff63da9fb3335ULL}, {0xbc7160139cd8dc5dULL, 0x3fefec9a3e778061ULL},
    {0xbc905e7a108766d1ULL, 0x3fefe315e86e7f85ULL}, {0x3c8cd2523567f613ULL, 0x3fefd9b0d3158574ULL}, {0xbc8bce8023f98efaULL, 0x3fefd06b29ddf6deULL},
    {0x3c60f74e61e6c861ULL, 0x3fefc74518759bc8ULL}, {0x3c90a3e45b33d399ULL, 0x3fefbe3ecac6f383ULL}, {0x3c979aa65d837b6dULL, 0x3fefb5586cf9890fULL},
    {0x3c8eb51a92fdeffcULL, 0x3fefac922b7247f7ULL}, {0x3c3ebe3d702f9cd1ULL, 0x3fefa3ec32d3d1a2ULL}, {0xbc6a033489906e0bULL, 0x3fef9b66affed31bULL},
    {0xbc9556522a2fbd0eULL, 0x3fef9301d0125b51ULL}, {0xbc5080ef8c4eea55ULL, 0x3fef8abdc06c31ccULL}, {0xbc91c923b9d5f416ULL, 0x3fef829aaea92de0ULL},
    {0x3c80d3e3e95c55afULL, 0x3fef7a98c8a58e51ULL}, {0xbc801b15eaa59348ULL, 0x3fef72b83c7d517bULL}, {0xbc8f1ff055de323dULL, 0x3fef6af9388c8deaULL},
    {0x3c8b898c3f1353bfULL, 0x3fef635beb6fcb75ULL}, {0xbc96d99c7611eb26ULL, 0x3fef5be084045cd4ULL}, {0x3c9aecf73e3a2f60ULL, 0x3fef54873168b9aaULL},
    {0xbc8fe782cb86389dULL, 0x3fef4d5022fcd91dULL}, {0x3c8a6f4144a6c38dULL, 0x3fef463b88628cd6ULL}, {0x3c807a05b0e4047dULL, 0x3fef3f49917ddc96ULL},
    {0x3c968efde3a8a894ULL, 0x3fef387a6e756238ULL}, {0x3c875e18f274487dULL, 0x3fef31ce4fb2a63fULL}, {0x3c80472b981fe7f2ULL, 0x3fef2b4565e27cddULL},
    {0xbc96b87b3f71085eULL, 0x3fef24dfe1f56381ULL}, {0x3c82f7e16d09ab31ULL, 0x3fef1e9df51fdee1ULL}, {0xbc3d219b1a6fbffaULL, 0x3fef187fd0dad990ULL},
    {0x3c8b3782720c0ab4ULL, 0x3fef1285a6e4030bULL}, {0x3c6e149289cecb8fULL, 0x3fef0cafa93e2f56ULL}, {0x3c834d754db0abb6ULL, 0x3fef06fe0a31b715ULL},
    {0x3c864201e2ac744cULL, 0x3fef0170fc4cd831ULL}, {0x3c8fdd395dd3f84aULL, 0x3feefc08b26416ffULL}, {0xbc86a3803b8e5b04ULL, 0x3feef6c55f929ff1ULL},
    {0xbc924aedcc4b5068ULL, 0x3feef1a7373aa9cbULL}, {0xbc9907f81b512d8eULL, 0x3feeecae6d05d866ULL}, {0xbc71d1e83e9436d2ULL, 0x3feee7db34e59ff7ULL},
    {0xbc991919b3ce1b15ULL, 0x3feee32dc313a8e5ULL}, {0x3c859f48a72a4c6dULL, 0x3feedea64c123422ULL}, {0xbc9312607a28698aULL, 0x3feeda4504ac801cULL},
    {0xbc58a78f4817895bULL, 0x3feed60a21f72e2aULL}, {0xbc7c2c9b67499a1bULL, 0x3feed1f5d950a897ULL}, {0x3c4363ed60c2ac11ULL, 0x3feece086061892dULL},
    {0x3c9666093b0664efULL, 0x3feeca41ed1d0057ULL}, {0x3c6ecce1daa10379ULL, 0x3feec6a2b5c13cd0ULL}, {0x3c93ff8e3f0f1230ULL, 0x3feec32af0d7d3deULL},
    {0x3c7690cebb7aafb0ULL, 0x3feebfdad5362a27ULL}, {0x3c931dbdeb54e077ULL, 0x3feebcb299fddd0dULL}, {0xbc8f94340071a38eULL, 0x3feeb9b2769d2ca7ULL},
    {0xbc87deccdc93a349ULL, 0x3feeb6daa2cf6642ULL}, {0xbc78dec6bd0f385fULL, 0x3feeb42b569d4f82ULL}, {0xbc861246ec7b5cf6ULL, 0x3feeb1a4ca5d920fULL},
    {0x3c93350518fdd78eULL, 0x3feeaf4736b527daULL}, {0x3c7b98b72f8a9b05ULL, 0x3feead12d497c7fdULL}, {0x3c9063e1e21c5409ULL, 0x3feeab07dd485429ULL},
    {0x3c34c7855019c6eaULL, 0x3feea9268a5946b7ULL}, {0x3c9432e62b64c035ULL, 0x3feea76f15ad2148ULL}, {0xbc8ce44a6199769fULL, 0x3feea5e1b976dc09ULL},
    {0xbc8c33c53bef4da8ULL, 0x3feea47eb03a5585ULL}, {0xbc845378892be9aeULL, 0x3feea34634ccc320ULL}, {0xbc93cedd78565858ULL, 0x3feea23882552225ULL},
    {0x3c5710aa807e1964ULL, 0x3feea155d44ca973ULL}, {0xbc93b3efbf5e2228ULL, 0x3feea09e667f3bcdULL}, {0xbc6a12ad8734b982ULL, 0x3feea012750bdabfULL},
    {0xbc6367efb86da9eeULL, 0x3fee9fb23c651a2fULL}, {0xbc80dc3d54e08851ULL, 0x3fee9f7df9519484ULL}, {0xbc781f647e5a3ecfULL, 0x3fee9f75e8ec5f74ULL},
    {0xbc86ee4ac08b7db0ULL, 0x3fee9f9a48a58174ULL}, {0xbc8619321e55e68aULL, 0x3fee9feb564267c9ULL}, {0x3c909ccb5e09d4d3ULL, 0x3feea0694fde5d3fULL},
    {0xbc7b32dcb94da51dULL, 0x3feea11473eb0187ULL}, {0x3c94ecfd5467c06bULL, 0x3feea1ed0130c132ULL}, {0x3c65ebe1abd66c55ULL, 0x3feea2f336cf4e62ULL},
    {0xbc88a1c52fb3cf42ULL, 0x3feea427543e1a12ULL}, {0xbc9369b6f13b3734ULL, 0x3feea589994cce13ULL}, {0xbc805e843a19ff1eULL, 0x3feea71a4623c7adULL},
    {0xbc94d450d872576eULL, 0x3feea8d99b4492edULL}, {0x3c90ad675b0e8a00ULL, 0x3feeaac7d98a6699ULL}, {0x3c8db72fc1f0eab4ULL, 0x3feeace5422aa0dbULL},
    {0xbc65b6609cc5e7ffULL, 0x3feeaf3216b5448cULL}, {0x3c7bf68359f35f44ULL, 0x3feeb1ae99157736ULL}, {0xbc93091fa71e3d83ULL, 0x3feeb45b0b91ffc6ULL},
    {0xbc5da9b88b6c1e29ULL, 0x3feeb737b0cdc5e5ULL}, {0xbc6c23f97c90b959ULL, 0x3feeba44cbc8520fULL}, {0xbc92434322f4f9aaULL, 0x3feebd829fde4e50ULL},
    {0xbc85ca6cd7668e4bULL, 0x3feec0f170ca07baULL}, {0x3c71affc2b91ce27ULL, 0x3feec49182a3f090ULL}, {0x3c6dd235e10a73bbULL, 0x3feec86319e32323ULL},
    {0xbc87c50422622263ULL, 0x3feecc667b5de565ULL}, {0x3c8b1c86e3e231d5ULL, 0x3feed09bec4a2d33ULL}, {0xbc91bbd1d3bcbb15ULL, 0x3feed503b23e255dULL},
    {0x3c90cc319cee31d2ULL, 0x3feed99e1330b358ULL}, {0x3c8469846e735ab3ULL, 0x3feede6b5579fdbfULL}, {0xbc82dfcd978e9db4ULL, 0x3feee36bbfd3f37aULL},
    {0x3c8c1a7792cb3387ULL, 0x3feee89f995ad3adULL}, {0xbc907b8f4ad1d9faULL, 0x3feeee07298db666ULL}, {0xbc55c3d956dcaebaULL, 0x3feef3a2b84f15fbULL},
    {0xbc90a40e3da6f640ULL, 0x3feef9728de5593aULL}, {0xbc68d6f438ad9334ULL, 0x3feeff76f2fb5e47ULL}, {0xbc91eee26b588a35ULL, 0x3fef05b030a1064aULL},
    {0x3c74ffd70a5fddcdULL, 0x3fef0c1e904bc1d2ULL}, {0xbc91bdfbfa9298acULL, 0x3fef12c25bd71e09ULL}, {0x3c736eae30af0cb3ULL, 0x3fef199bdd85529cULL},
    {0x3c8ee3325c9ffd94ULL, 0x3fef20ab5fffd07aULL}, {0x3c84e08fd10959acULL, 0x3fef27f12e57d14bULL}, {0x3c63cdaf384e1a67ULL, 0x3fef2f6d9406e7b5ULL},
    {0x3c676b2c6c921968ULL, 0x3fef3720dcef9069ULL}, {0xbc808a1883ccb5d2ULL, 0x3fef3f0b555dc3faULL}, {0xbc8fad5d3ffffa6fULL, 0x3fef472d4a07897cULL},
    {0xbc900dae3875a949ULL, 0x3fef4f87080d89f2ULL}, {0x3c74a385a63d07a7ULL, 0x3fef5818dcfba487ULL}, {0xbc82919e2040220fULL, 0x3fef60e316c98398ULL},
    {0x3c8e5a50d5c192acULL, 0x3fef69e603db3285ULL}, {0x3c843a59ac016b4bULL, 0x3fef7321f301b460ULL}, {0xbc82d52107b43e1fULL, 0x3fef7c97337b9b5fULL},
    {0xbc892ab93b470dc9ULL, 0x3fef864614f5a129ULL}, {0x3c74b604603a88d3ULL, 0x3fef902ee78b3ff6ULL}, {0x3c83c5ec519d7271ULL, 0x3fef9a51fbc74c83ULL},
    {0xbc8ff7128fd391f0ULL, 0x3fefa4afa2a490daULL}, {0xbc8dae98e223747dULL, 0x3fefaf482d8e67f1ULL}, {0x3c8ec3bc41aa2008ULL, 0x3fefba1bee615a27ULL},
    {0x3c842b94c3a9eb32ULL, 0x3fefc52b376bba97ULL}, {0x3c8a64a931d185eeULL, 0x3fefd0765b6e4540ULL}, {0xbc8e37bae43be3edULL, 0x3fefdbfdad9cbe14ULL},
    {0x3c77893b4d91cd9dULL, 0x3fefe7c1819e90d8ULL}, {0x3c5305c14160cc89ULL, 0x3feff3c22b8f71f1ULL},
};

constexpr std::uint64_t kHigh = ~((std::uint64_t{1} << 32) - 1), kTop = ~((std::uint64_t{1} << 27) - 1), kExponent = std::uint64_t{0xFFF} << 52;

std::uint64_t bits_of(double v) noexcept { return std::bit_cast<std::uint64_t>(v); }
double double_of(std::uint64_t v) noexcept { return std::bit_cast<double>(v); }

// the logarithm of a positive number as value + rest, about 68 bits; an exponent below 1 stands for a subnormal number made normal
struct LogValue { double value, rest; };
LogValue log_of(std::uint64_t x) noexcept {
    constexpr double ln2_high = 0x1.62e42fefa38p-1, ln2_low = 0x1.ef35793c7673p-45;
    constexpr double a1 = 0x1.555555555556p-2 * -2, a2 = -0x1.0000000000006p-2 * -2, a3 = 0x1.999999959554ep-3 * 4;
    constexpr double a4 = -0x1.555555529a47ap-3 * 4, a5 = 0x1.2495b9b4845e9p-3 * -8, a6 = -0x1.0002b8b263fc3p-3 * -8;
    // x = 2^k z, z in the table's range, c the middle of its part
    const std::uint64_t part = x - 0x3FE6955500000000ULL, zbits = x - (part & kExponent);
    const LogPart& c = kLogTable[(part >> 45) % 128];
    const double k = static_cast<double>(static_cast<std::int64_t>(part) >> 52), z = double_of(zbits);
    // r = z / c - 1 in two parts, the first of which has an exact square
    const double zh = double_of((zbits + (std::uint64_t{1} << 31)) & kHigh), zl = z - zh;
    const double rh = zh * c.inverse - 1.0, rl = zl * c.inverse, r = rh + rl;
    const double t1 = k * ln2_high + c.log, t2 = t1 + r;
    const double low1 = k * ln2_low + c.rest, low2 = t1 - t2 + r;
    const double ar = -0.5 * r, ar2 = r * ar, ar3 = r * ar2, ah = -0.5 * rh, ah2 = rh * ah;
    const double high = t2 + ah2, low3 = rl * (ar + ah), low4 = t2 - high + ah2;
    const double p = ar3 * (a1 + r * a2 + ar2 * (a3 + r * a4 + ar2 * (a5 + r * a6)));
    const double low = low1 + low2 + low3 + low4 + p, value = high + low;
    return {value, high - value + low};
}

// scale * (1 + more) where the scale's exponent has left a double's range; one rounding, also for a subnormal result
double scaled(double more, std::uint64_t scale_bits, bool large) noexcept {
    if (large) {
        const double scale = double_of(scale_bits - (std::uint64_t{1009} << 52));
        return (scale + scale * more) * 0x1p1009;
    }
    const double scale = double_of(scale_bits + (std::uint64_t{1022} << 52));
    double y = scale + scale * more;
    if (y < 1.0) {
        // rounded to the places a subnormal number has
        const double low = scale - y + scale * more, high = 1.0 + y;
        y = (high + (1.0 - high + y + low)) - 1.0;
    }
    return y * 0x1p-1022;
}

// e^(x + rest), rest far below x
double exp_of(double x, double rest) noexcept {
    constexpr double inverse = 0x1.71547652b82fep7, high = -0x1.62e42fefap-8, low = -0x1.cf79abc9e3b3ap-47, shift = 0x1.8p52;
    constexpr double c2 = 0x1.ffffffffffdbdp-2, c3 = 0x1.555555555543cp-3, c4 = 0x1.55555cf172b91p-5, c5 = 0x1.1111167a4d017p-7;
    const std::uint64_t size = (bits_of(x) >> 52) & 0x7FF;
    if (size < 0x3C9) return 1.0 + x;                                                          // |x| below 2^-54
    if (size >= 0x409) return x < 0 ? 0.0 : std::numeric_limits<double>::infinity();  // 1024 and more
    // x = k ln2 / 128 + r
    const double shifted = inverse * x + shift, k = shifted - shift;
    const std::uint64_t n = bits_of(shifted);
    const double r = (x + k * high + k * low) + rest, r2 = r * r;
    const ExpPart& t = kExpTable[n % 128];
    const std::uint64_t scale_bits = t.scale + (n << 45);
    const double more = double_of(t.rest) + r + r2 * (c2 + r * c3) + r2 * r2 * (c4 + r * c5);
    if (size >= 0x408) return scaled(more, scale_bits, x > 0);  // 512 and more
    const double scale = double_of(scale_bits);
    return scale + scale * more;
}

}  // namespace

double pow(double x, double y) noexcept {
    std::uint64_t xb = bits_of(x);
    const std::uint64_t yb = bits_of(y), xsize = xb >> 52, ysize = (yb >> 52) & 0x7FF;
    if (xsize - 1 >= 0x7FE || ysize - 0x3BE >= 0x80) {  // x negative, zero, subnormal, infinite or NaN; |y| below 2^-65, 2^63 and more, or NaN
        constexpr double infinity = std::numeric_limits<double>::infinity();
        if (std::isnan(x) || std::isnan(y)) return 0;
        if (y == 0) return 1;
        if (x == 0) return y > 0 ? 0 : infinity;
        if (x < 0) {
            if (std::isinf(y) || std::floor(y) != y) return 0;  // a negative base needs an integer exponent
            const double size = pow(-x, y);
            return fmod(y, 2.0) != 0 ? -size : size;
        }
        if (std::isinf(x)) return y > 0 ? x : 0;
        if (std::isinf(y)) return x != 1 && (x > 1) == (y > 0) ? infinity : 0;
        if (x == 1 || ysize < 0x3BE) return 1;
        if (ysize >= 0x43E) return (x > 1) == (y > 0) ? infinity : 0;
        if (xsize == 0) xb = bits_of(x * 0x1p52) - (std::uint64_t{52} << 52);
    }
    const LogValue l = log_of(xb);
    // y log(x) in two parts, the first one exact
    const double yh = double_of(yb & kTop), yl = y - yh, lh = double_of(bits_of(l.value) & kTop), ll = l.value - lh + l.rest;
    return exp_of(yh * lh, yl * lh + y * ll);
}

}  // namespace jage::core::detmath
