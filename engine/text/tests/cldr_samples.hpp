#pragma once
#include <cstddef>

namespace jage::text::samples {
struct Sample { const char* category; const char* integers; const char* decimals; };
struct SampleLocale { const char* locale; Sample samples[6]; };
extern const char* const kCldrVersion;
extern const SampleLocale kCardinalSamples[];
extern const std::size_t kCardinalSampleCount;
extern const SampleLocale kOrdinalSamples[];
extern const std::size_t kOrdinalSampleCount;
}  // namespace jage::text::samples
