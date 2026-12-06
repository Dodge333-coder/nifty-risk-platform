#pragma once

// Raw DEFLATE decompression (RFC 1951) for the offline XTS market-data adapter
// (TPLAT-085; ADR-0004 E1-A2; Gate 0 ruling 1: in-tree inflate, no third-party
// dependency under ADR-0002).
//
// raw_inflate() decodes one complete raw DEFLATE stream (no zlib or gzip
// wrapper) into a caller-provided buffer. It handles stored, fixed-Huffman,
// and dynamic-Huffman blocks and fails closed on every malformed input:
//   - a stream that ends before its final block does (INPUT_TRUNCATED);
//   - block type 3 (BLOCK_TYPE_INVALID);
//   - a stored block whose length and its complement disagree
//     (STORED_LENGTH_INVALID);
//   - a dynamic block whose code-length counts, repeat codes, or Huffman codes
//     are not well formed: too many codes, a repeat with no previous length or
//     past the end, no end-of-block code, an over-subscribed code, or an
//     incomplete code other than the single-code case RFC 1951 allows
//     (CODE_LENGTHS_INVALID);
//   - a bit pattern no code assigns, or the reserved length symbols 286 and
//     287 or distance symbols 30 and 31 (SYMBOL_INVALID);
//   - a back-reference to before the start of the output (DISTANCE_TOO_FAR);
//   - more output than the buffer holds (OUTPUT_LIMIT);
//   - whole bytes after the final block (TRAILING_DATA). The unused bits of
//     the last byte are padding and are not read.
//
// No allocation (the tables live on the stack and the output is the caller's
// buffer), no I/O, no clock, no exceptions, no assert, and no shared state.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace trading_platform::adapters {

// Why a stream was refused. Numeric values may be reported; never change or
// reuse them.
enum class InflateError : std::uint8_t {
    INPUT_TRUNCATED = 0,
    BLOCK_TYPE_INVALID = 1,
    STORED_LENGTH_INVALID = 2,
    CODE_LENGTHS_INVALID = 3,
    SYMBOL_INVALID = 4,
    DISTANCE_TOO_FAR = 5,
    OUTPUT_LIMIT = 6,
    TRAILING_DATA = 7,
};

inline constexpr std::uint8_t inflate_error_count = 8;

constexpr std::string_view to_string(InflateError v) noexcept
{
    switch (v) {
    case InflateError::INPUT_TRUNCATED:
        return "INPUT_TRUNCATED";
    case InflateError::BLOCK_TYPE_INVALID:
        return "BLOCK_TYPE_INVALID";
    case InflateError::STORED_LENGTH_INVALID:
        return "STORED_LENGTH_INVALID";
    case InflateError::CODE_LENGTHS_INVALID:
        return "CODE_LENGTHS_INVALID";
    case InflateError::SYMBOL_INVALID:
        return "SYMBOL_INVALID";
    case InflateError::DISTANCE_TOO_FAR:
        return "DISTANCE_TOO_FAR";
    case InflateError::OUTPUT_LIMIT:
        return "OUTPUT_LIMIT";
    case InflateError::TRAILING_DATA:
        return "TRAILING_DATA";
    }
    return "INVALID";
}

// The outcome of one call: the number of bytes written, or why the stream was
// refused. On a refusal `size` is the number of bytes written before it, and
// those bytes must not be used.
struct InflateResult {
    std::size_t size;
    std::optional<InflateError> error;

    friend bool operator==(const InflateResult&, const InflateResult&) = default;
};

// Decodes the raw DEFLATE stream `input` into `output`. The output buffer's
// size is the cap: a stream that would write more is OUTPUT_LIMIT.
[[nodiscard]] InflateResult raw_inflate(std::span<const std::uint8_t> input,
                                        std::span<std::uint8_t> output) noexcept;

}  // namespace trading_platform::adapters
