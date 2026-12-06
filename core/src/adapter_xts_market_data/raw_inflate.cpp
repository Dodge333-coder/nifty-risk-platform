// Raw DEFLATE decompression (TPLAT-085; RFC 1951). See
// include/trading_platform/adapters/raw_inflate.hpp for the rules.

#include <trading_platform/adapters/raw_inflate.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace trading_platform::adapters {

namespace {

// RFC 1951 section 3.2.5 and 3.2.7 limits.
constexpr int max_code_bits = 15;
constexpr int max_literal_codes = 286;
constexpr int max_distance_codes = 30;
constexpr int fixed_literal_codes = 288;
constexpr int code_length_codes = 19;
constexpr int end_of_block = 256;

// Length symbols 257..285: base length and extra bits (RFC 1951 section 3.2.5).
constexpr std::array<std::uint16_t, 29> length_base{3,  4,  5,  6,   7,   8,   9,   10,  11, 13,
                                                    15, 17, 19, 23,  27,  31,  35,  43,  51, 59,
                                                    67, 83, 99, 115, 131, 163, 195, 227, 258};
constexpr std::array<std::uint8_t, 29> length_extra{0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                                    2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
// Distance symbols 0..29: base distance and extra bits.
constexpr std::array<std::uint16_t, 30> distance_base{
    1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
    193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
constexpr std::array<std::uint8_t, 30> distance_extra{0, 0, 0,  0,  1,  1,  2,  2,  3,  3,
                                                      4, 4, 5,  5,  6,  6,  7,  7,  8,  8,
                                                      9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
// The order in which code-length code lengths are sent (section 3.2.7).
constexpr std::array<std::uint8_t, code_length_codes> code_length_order{
    16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

// A canonical Huffman code: how many codes of each length, and the symbols
// ordered by code.
struct Huffman {
    std::array<int, max_code_bits + 1> count{};
    std::array<int, fixed_literal_codes> symbol{};
};

// Builds `h` from `n` code lengths. Returns 0 for a complete code (or one with
// no codes at all, which then decodes nothing), a positive count of unused
// codes for an incomplete code, and a negative value for an over-subscribed
// code.
int construct(Huffman& h, const int* length, int n) noexcept
{
    h.count.fill(0);
    for (int s = 0; s < n; ++s) {
        ++h.count[static_cast<std::size_t>(length[s])];
    }
    if (h.count[0] == n) {
        return 0;
    }
    int left = 1;
    for (int len = 1; len <= max_code_bits; ++len) {
        left <<= 1;
        left -= h.count[static_cast<std::size_t>(len)];
        if (left < 0) {
            return left;
        }
    }
    std::array<int, max_code_bits + 1> offset{};
    for (int len = 1; len < max_code_bits; ++len) {
        offset[static_cast<std::size_t>(len + 1)] =
            offset[static_cast<std::size_t>(len)] + h.count[static_cast<std::size_t>(len)];
    }
    for (int s = 0; s < n; ++s) {
        if (length[s] != 0) {
            h.symbol[static_cast<std::size_t>(offset[static_cast<std::size_t>(length[s])]++)] = s;
        }
    }
    return left;
}

class Inflater {
  public:
    Inflater(std::span<const std::uint8_t> input, std::span<std::uint8_t> output) noexcept
        : in_{input}, out_{output}
    {
    }

    std::optional<InflateError> run() noexcept
    {
        std::uint32_t last = 0;
        do {
            std::uint32_t type = 0;
            if (!bits(1, last) || !bits(2, type)) {
                return InflateError::INPUT_TRUNCATED;
            }
            std::optional<InflateError> error;
            switch (type) {
            case 0:
                error = stored();
                break;
            case 1:
                error = fixed();
                break;
            case 2:
                error = dynamic();
                break;
            default:
                return InflateError::BLOCK_TYPE_INVALID;
            }
            if (error) {
                return error;
            }
        } while (last == 0);
        // Bits left in the current byte are padding; a whole byte is not.
        if (in_pos_ != in_.size()) {
            return InflateError::TRAILING_DATA;
        }
        return std::nullopt;
    }

    std::size_t written() const noexcept { return out_pos_; }

  private:
    // Reads `n` (0..13) bits, least significant first.
    bool bits(int n, std::uint32_t& value) noexcept
    {
        std::uint32_t buffer = bit_buffer_;
        while (bit_count_ < n) {
            if (in_pos_ == in_.size()) {
                return false;
            }
            buffer |= static_cast<std::uint32_t>(in_[in_pos_++]) << bit_count_;
            bit_count_ += 8;
        }
        bit_buffer_ = buffer >> n;
        bit_count_ -= n;
        value = buffer & ((1u << n) - 1u);
        return true;
    }

    // Decodes one symbol bit by bit (canonical code order, section 3.2.2).
    std::optional<InflateError> decode(const Huffman& h, int& symbol) noexcept
    {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= max_code_bits; ++len) {
            std::uint32_t bit = 0;
            if (!bits(1, bit)) {
                return InflateError::INPUT_TRUNCATED;
            }
            code |= static_cast<int>(bit);
            const int count = h.count[static_cast<std::size_t>(len)];
            if (code - count < first) {
                symbol = h.symbol[static_cast<std::size_t>(index + (code - first))];
                return std::nullopt;
            }
            index += count;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        return InflateError::SYMBOL_INVALID;  // No code has this bit pattern.
    }

    std::optional<InflateError> stored() noexcept
    {
        bit_buffer_ = 0;  // A stored block starts on a byte boundary.
        bit_count_ = 0;
        if (in_.size() - in_pos_ < 4) {
            return InflateError::INPUT_TRUNCATED;
        }
        const std::size_t len = static_cast<std::size_t>(in_[in_pos_]) |
                                (static_cast<std::size_t>(in_[in_pos_ + 1]) << 8);
        const std::size_t complement = static_cast<std::size_t>(in_[in_pos_ + 2]) |
                                       (static_cast<std::size_t>(in_[in_pos_ + 3]) << 8);
        in_pos_ += 4;
        if (len != (~complement & 0xFFFFu)) {
            return InflateError::STORED_LENGTH_INVALID;
        }
        if (in_.size() - in_pos_ < len) {
            return InflateError::INPUT_TRUNCATED;
        }
        if (out_.size() - out_pos_ < len) {
            return InflateError::OUTPUT_LIMIT;
        }
        for (std::size_t i = 0; i < len; ++i) {
            out_[out_pos_++] = in_[in_pos_++];
        }
        return std::nullopt;
    }

    std::optional<InflateError> codes(const Huffman& lengths, const Huffman& distances) noexcept
    {
        for (;;) {
            int symbol = 0;
            if (const auto error = decode(lengths, symbol)) {
                return error;
            }
            if (symbol < end_of_block) {
                if (out_pos_ == out_.size()) {
                    return InflateError::OUTPUT_LIMIT;
                }
                out_[out_pos_++] = static_cast<std::uint8_t>(symbol);
                continue;
            }
            if (symbol == end_of_block) {
                return std::nullopt;
            }
            const auto length_index = static_cast<std::size_t>(symbol - end_of_block - 1);
            if (length_index >= length_base.size()) {
                return InflateError::SYMBOL_INVALID;  // 286 or 287.
            }
            std::uint32_t extra = 0;
            if (!bits(length_extra[length_index], extra)) {
                return InflateError::INPUT_TRUNCATED;
            }
            const std::size_t len = length_base[length_index] + extra;
            int distance_symbol = 0;
            if (const auto error = decode(distances, distance_symbol)) {
                return error;
            }
            const auto distance_index = static_cast<std::size_t>(distance_symbol);
            if (distance_index >= distance_base.size()) {
                return InflateError::SYMBOL_INVALID;  // 30 or 31.
            }
            if (!bits(distance_extra[distance_index], extra)) {
                return InflateError::INPUT_TRUNCATED;
            }
            const std::size_t distance = distance_base[distance_index] + extra;
            if (distance > out_pos_) {
                return InflateError::DISTANCE_TOO_FAR;
            }
            if (out_.size() - out_pos_ < len) {
                return InflateError::OUTPUT_LIMIT;
            }
            // Byte by byte: the source may overlap the bytes being written.
            for (std::size_t i = 0; i < len; ++i) {
                out_[out_pos_] = out_[out_pos_ - distance];
                ++out_pos_;
            }
        }
    }

    std::optional<InflateError> fixed() noexcept
    {
        // Section 3.2.6. Rebuilt for each block: cheap, and no static state.
        std::array<int, fixed_literal_codes> length{};
        for (int s = 0; s < fixed_literal_codes; ++s) {
            length[static_cast<std::size_t>(s)] = s < 144 ? 8 : s < 256 ? 9 : s < 280 ? 7 : 8;
        }
        Huffman lengths;
        construct(lengths, length.data(), fixed_literal_codes);
        std::array<int, max_distance_codes> distance_length{};
        distance_length.fill(5);
        Huffman distances;
        construct(distances, distance_length.data(), max_distance_codes);
        return codes(lengths, distances);
    }

    std::optional<InflateError> dynamic() noexcept
    {
        std::uint32_t hlit = 0;
        std::uint32_t hdist = 0;
        std::uint32_t hclen = 0;
        if (!bits(5, hlit) || !bits(5, hdist) || !bits(4, hclen)) {
            return InflateError::INPUT_TRUNCATED;
        }
        const int literal_count = static_cast<int>(hlit) + 257;
        const int distance_count = static_cast<int>(hdist) + 1;
        const int code_count = static_cast<int>(hclen) + 4;
        if (literal_count > max_literal_codes || distance_count > max_distance_codes) {
            return InflateError::CODE_LENGTHS_INVALID;
        }

        std::array<int, max_literal_codes + max_distance_codes> length{};
        for (int i = 0; i < code_count; ++i) {
            std::uint32_t value = 0;
            if (!bits(3, value)) {
                return InflateError::INPUT_TRUNCATED;
            }
            length[code_length_order[static_cast<std::size_t>(i)]] = static_cast<int>(value);
        }
        Huffman lengths;
        if (construct(lengths, length.data(), code_length_codes) != 0) {
            return InflateError::CODE_LENGTHS_INVALID;  // Must be complete.
        }

        const int total = literal_count + distance_count;
        int index = 0;
        while (index < total) {
            int symbol = 0;
            if (const auto error = decode(lengths, symbol)) {
                return error;
            }
            if (symbol < 16) {
                length[static_cast<std::size_t>(index++)] = symbol;
                continue;
            }
            int value = 0;
            std::uint32_t repeat = 0;
            if (symbol == 16) {
                if (index == 0) {
                    return InflateError::CODE_LENGTHS_INVALID;  // Nothing to repeat.
                }
                value = length[static_cast<std::size_t>(index - 1)];
                if (!bits(2, repeat)) {
                    return InflateError::INPUT_TRUNCATED;
                }
                repeat += 3;
            } else if (symbol == 17) {
                if (!bits(3, repeat)) {
                    return InflateError::INPUT_TRUNCATED;
                }
                repeat += 3;
            } else {
                if (!bits(7, repeat)) {
                    return InflateError::INPUT_TRUNCATED;
                }
                repeat += 11;
            }
            if (index + static_cast<int>(repeat) > total) {
                return InflateError::CODE_LENGTHS_INVALID;  // Past the last length.
            }
            for (std::uint32_t r = 0; r < repeat; ++r) {
                length[static_cast<std::size_t>(index++)] = value;
            }
        }
        if (length[end_of_block] == 0) {
            return InflateError::CODE_LENGTHS_INVALID;  // No end-of-block code.
        }

        // An incomplete code is allowed only when it has a single code of
        // length one (section 3.2.7 permits one distance code; zlib accepts
        // the same for literal/length codes).
        Huffman literals;
        const int literal_left = construct(literals, length.data(), literal_count);
        if (literal_left < 0 ||
            (literal_left > 0 && literal_count != literals.count[0] + literals.count[1])) {
            return InflateError::CODE_LENGTHS_INVALID;
        }
        Huffman distances;
        const int distance_left =
            construct(distances, length.data() + literal_count, distance_count);
        if (distance_left < 0 ||
            (distance_left > 0 && distance_count != distances.count[0] + distances.count[1])) {
            return InflateError::CODE_LENGTHS_INVALID;
        }
        return codes(literals, distances);
    }

    std::span<const std::uint8_t> in_;
    std::span<std::uint8_t> out_;
    std::size_t in_pos_ = 0;
    std::size_t out_pos_ = 0;
    std::uint32_t bit_buffer_ = 0;
    int bit_count_ = 0;
};

}  // namespace

InflateResult raw_inflate(std::span<const std::uint8_t> input,
                          std::span<std::uint8_t> output) noexcept
{
    Inflater inflater{input, output};
    const auto error = inflater.run();
    return InflateResult{inflater.written(), error};
}

}  // namespace trading_platform::adapters
