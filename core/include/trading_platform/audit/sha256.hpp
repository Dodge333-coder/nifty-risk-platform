#pragma once

// SHA-256 for the audit journal (TPLAT-014).
//
// Clean-room implementation of FIPS 180-4 section 6.2 using only the C++20
// standard library: no operating-system or third-party cryptography, so there
// is nothing to acquire under ADR-0002 decision 6. Everything is constexpr, so
// known-answer tests also run at compile time. No I/O, no clock reads, no
// allocation.
//
// The message length is checked. FIPS 180-4 allows at most 2^64 - 1 bits;
// input beyond sha256_max_message_bytes puts the hasher into a failed state,
// and finish() then returns nullopt instead of a digest. Additions inside the
// compression function are modulo 2^32 by definition of the algorithm
// (FIPS 180-4 section 3.2); they are the only intentional wraparound.

#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace trading_platform::audit {

namespace detail {

// FIPS 180-4 section 4.2.2.
inline constexpr std::array<std::uint32_t, 64> sha256_k{
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
    0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
    0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
    0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
    0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
    0xc67178f2u,
};

// FIPS 180-4 section 5.3.3.
inline constexpr std::array<std::uint32_t, 8> sha256_initial_hash{
    0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
    0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
};

// Largest message, in whole bytes, whose bit length fits in 64 bits.
inline constexpr std::uint64_t sha256_max_message_bytes = (std::uint64_t{1} << 61) - 1u;

// total + added, or nullopt if the result exceeds sha256_max_message_bytes.
constexpr std::optional<std::uint64_t> checked_message_length(std::uint64_t total,
                                                              std::uint64_t added) noexcept
{
    if (added > sha256_max_message_bytes || total > sha256_max_message_bytes - added) {
        return std::nullopt;
    }
    return total + added;
}

// Rotate right; n is always in 1..31 here.
constexpr std::uint32_t rotr(std::uint32_t x, unsigned n) noexcept
{
    return (x >> n) | (x << (32u - n));
}

}  // namespace detail

// Incremental hasher. update() any number of times, then finish() once.
// Calling update() or finish() after finish() is a misuse and puts the
// hasher into the failed state.
class Sha256 {
  public:
    constexpr Sha256() noexcept = default;

    constexpr void update(std::span<const std::uint8_t> data) noexcept
    {
        if (!accept(data.size())) {
            return;
        }
        for (const std::uint8_t byte : data) {
            push(byte);
        }
    }

    constexpr void update(std::string_view text) noexcept
    {
        if (!accept(text.size())) {
            return;
        }
        for (const char c : text) {
            push(static_cast<std::uint8_t>(c));
        }
    }

    // The digest, or nullopt if the hasher failed (message too long, or used
    // after finish()).
    [[nodiscard]] constexpr std::optional<domain::Sha256Digest> finish() noexcept
    {
        if (failed_ || finished_) {
            failed_ = true;
            return std::nullopt;
        }
        finished_ = true;
        // Cannot overflow: total_bytes_ <= 2^61 - 1.
        const std::uint64_t bit_length = total_bytes_ * 8u;
        push(0x80u);
        while (buffered_ != 56u) {
            push(0x00u);
        }
        for (unsigned shift = 56u;; shift -= 8u) {
            push(static_cast<std::uint8_t>(bit_length >> shift));
            if (shift == 0u) {
                break;
            }
        }
        domain::Sha256Digest::Bytes out{};
        for (std::size_t i = 0; i < hash_.size(); ++i) {
            out[4u * i] = static_cast<std::uint8_t>(hash_[i] >> 24u);
            out[4u * i + 1u] = static_cast<std::uint8_t>(hash_[i] >> 16u);
            out[4u * i + 2u] = static_cast<std::uint8_t>(hash_[i] >> 8u);
            out[4u * i + 3u] = static_cast<std::uint8_t>(hash_[i]);
        }
        return domain::Sha256Digest{out};
    }

  private:
    constexpr bool accept(std::size_t size) noexcept
    {
        if (failed_ || finished_) {
            failed_ = true;
            return false;
        }
        const auto total =
            detail::checked_message_length(total_bytes_, static_cast<std::uint64_t>(size));
        if (!total) {
            failed_ = true;
            return false;
        }
        total_bytes_ = *total;
        return true;
    }

    constexpr void push(std::uint8_t byte) noexcept
    {
        block_[buffered_] = byte;
        ++buffered_;
        if (buffered_ == block_.size()) {
            compress();
            buffered_ = 0;
        }
    }

    // FIPS 180-4 section 6.2.2, steps 1-4, on the 64-byte block_.
    constexpr void compress() noexcept
    {
        using detail::rotr;
        std::array<std::uint32_t, 64> w{};
        for (std::size_t t = 0; t < 16u; ++t) {
            w[t] = (std::uint32_t{block_[4u * t]} << 24u) |
                   (std::uint32_t{block_[4u * t + 1u]} << 16u) |
                   (std::uint32_t{block_[4u * t + 2u]} << 8u) | std::uint32_t{block_[4u * t + 3u]};
        }
        for (std::size_t t = 16; t < 64u; ++t) {
            const std::uint32_t s0 =
                rotr(w[t - 15u], 7u) ^ rotr(w[t - 15u], 18u) ^ (w[t - 15u] >> 3u);
            const std::uint32_t s1 =
                rotr(w[t - 2u], 17u) ^ rotr(w[t - 2u], 19u) ^ (w[t - 2u] >> 10u);
            w[t] = w[t - 16u] + s0 + w[t - 7u] + s1;
        }

        std::uint32_t a = hash_[0];
        std::uint32_t b = hash_[1];
        std::uint32_t c = hash_[2];
        std::uint32_t d = hash_[3];
        std::uint32_t e = hash_[4];
        std::uint32_t f = hash_[5];
        std::uint32_t g = hash_[6];
        std::uint32_t h = hash_[7];
        for (std::size_t t = 0; t < 64u; ++t) {
            const std::uint32_t big_s1 = rotr(e, 6u) ^ rotr(e, 11u) ^ rotr(e, 25u);
            const std::uint32_t ch = (e & f) ^ (~e & g);
            const std::uint32_t t1 = h + big_s1 + ch + detail::sha256_k[t] + w[t];
            const std::uint32_t big_s0 = rotr(a, 2u) ^ rotr(a, 13u) ^ rotr(a, 22u);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = big_s0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        hash_[0] += a;
        hash_[1] += b;
        hash_[2] += c;
        hash_[3] += d;
        hash_[4] += e;
        hash_[5] += f;
        hash_[6] += g;
        hash_[7] += h;
    }

    std::array<std::uint32_t, 8> hash_ = detail::sha256_initial_hash;
    std::array<std::uint8_t, 64> block_{};
    std::size_t buffered_ = 0;
    std::uint64_t total_bytes_ = 0;
    bool failed_ = false;
    bool finished_ = false;
};

// One-shot digests; nullopt only if the input exceeds the FIPS 180-4 limit.
[[nodiscard]] constexpr std::optional<domain::Sha256Digest>
sha256(std::span<const std::uint8_t> data) noexcept
{
    Sha256 hasher;
    hasher.update(data);
    return hasher.finish();
}

[[nodiscard]] constexpr std::optional<domain::Sha256Digest> sha256(std::string_view text) noexcept
{
    Sha256 hasher;
    hasher.update(text);
    return hasher.finish();
}

}  // namespace trading_platform::audit
