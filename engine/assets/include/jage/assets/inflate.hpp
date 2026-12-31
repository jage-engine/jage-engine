#pragma once
// Streaming deflate (RFC 1951) and gzip (RFC 1952): from a reader into a writer in fixed memory, for archives of any size (manual 28, "Downloads and archives").
#include <cstdint>
#include <functional>
#include <span>
#include <string>

namespace jage::assets {

// The next piece of input, valid until the next call; an empty piece is the end of the input. False is a read failure that set `error`.
using InflateRead = std::function<bool(std::span<const std::uint8_t>& piece, std::string& error)>;
// A piece of output, valid during the call. False stops the inflate; the writer set `error`.
using InflateWrite = std::function<bool(std::span<const std::uint8_t> bytes, std::string& error)>;

// The output is written in pieces of at most this many bytes; the window keeps the last 32 KiB beside them.
inline constexpr std::size_t kInflatePiece = std::size_t{64} << 10;

// One raw deflate stream: stops after its last block, refuses more than `max_size` bytes of output. Input after the stream's end is not read on.
[[nodiscard]] bool inflate_stream(const InflateRead& read, const InflateWrite& write, std::uint64_t max_size, std::string& error);
// A gzip file: each member's header, its deflate stream, its CRC-32 and length checked; members one after another are one output, trailing zero bytes are ignored.
[[nodiscard]] bool gunzip_stream(const InflateRead& read, const InflateWrite& write, std::uint64_t max_size, std::string& error);

}  // namespace jage::assets
