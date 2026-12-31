#pragma once
#include <cstddef>
#include <cstdint>

// Generated Unicode tables (tools/text/generate_unicode_tables.py). See unicode.hpp for the API.
namespace jage::text::data {
extern const char* const kBidiUnicodeVersion;
extern const std::uint32_t kBidiRangeStarts[];
extern const std::uint8_t kBidiRangeClasses[];
extern const std::size_t kBidiRangeCount;
extern const std::uint32_t kMirrorFrom[];
extern const std::uint32_t kMirrorTo[];
extern const std::size_t kMirrorCount;
extern const std::uint32_t kBracketFrom[];
extern const std::uint32_t kBracketPair[];
extern const std::uint8_t kBracketType[];
extern const std::size_t kBracketCount;
extern const char* const kShapingUnicodeVersion;
extern const std::uint32_t kJoiningRangeStarts[];
extern const std::uint8_t kJoiningRangeTypes[];
extern const std::size_t kJoiningRangeCount;
extern const std::uint32_t kFormBases[];
extern const std::uint32_t kForms[];
extern const std::size_t kFormBaseCount;
extern const std::uint32_t kLigatureAlefs[];
extern const std::uint32_t kLigatureIsolated[];
extern const std::uint32_t kLigatureFinal[];
extern const std::size_t kLigatureCount;
extern const char* const kSegmentationUnicodeVersion;
extern const std::uint32_t kLineBreakStarts[];
extern const std::uint16_t kLineBreakInfo[];
extern const std::size_t kLineBreakCount;
extern const std::uint32_t kGraphemeStarts[];
extern const std::uint8_t kGraphemeInfo[];
extern const std::size_t kGraphemeCount;
extern const std::uint32_t kEmojiStarts[];
extern const std::uint8_t kEmojiInfo[];
extern const std::size_t kEmojiCount;
extern const std::uint32_t kScriptStarts[];
extern const std::uint8_t kScriptIds[];
extern const std::size_t kScriptRangeCount;
extern const char* const kScriptCodes[];
extern const std::size_t kScriptCodeCount;
extern const std::uint8_t kThaiWords[];
extern const std::size_t kThaiWordsSize;
extern const std::size_t kThaiWordCount;
extern const char* const kNormalizationUnicodeVersion;
extern const std::uint32_t kDecompositionCodePoints[];
extern const std::uint16_t kDecompositionOffsets[];
extern const std::uint8_t kDecompositionLengths[];
extern const std::size_t kDecompositionCount;
extern const std::uint32_t kDecompositionPool[];
extern const std::uint32_t kCombiningClassFirst[];
extern const std::uint32_t kCombiningClassLast[];
extern const std::uint8_t kCombiningClassValue[];
extern const std::size_t kCombiningClassCount;
extern const std::uint64_t kCompositionPairs[];
extern const std::uint32_t kCompositionResults[];
extern const std::size_t kCompositionCount;
}  // namespace jage::text::data
