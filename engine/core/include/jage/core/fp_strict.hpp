#pragma once
// Contraction off for strict inline code in every includer, whatever the includer's class (manual 02, "Floating point")
#if defined(__clang__) && (defined(__arm__) || defined(__wasm__))
#define JAGE_FP_STRICT_BEGIN _Pragma("clang fp contract(off)")
#define JAGE_FP_STRICT_END _Pragma("STDC FP_CONTRACT DEFAULT")
#elif defined(__clang__)
#define JAGE_FP_STRICT_BEGIN _Pragma("float_control(push)") _Pragma("clang fp contract(off)")
#define JAGE_FP_STRICT_END _Pragma("float_control(pop)")
#elif defined(_MSC_VER)
#define JAGE_FP_STRICT_BEGIN __pragma(float_control(push)) __pragma(fp_contract(off))
#define JAGE_FP_STRICT_END __pragma(float_control(pop))
#endif
