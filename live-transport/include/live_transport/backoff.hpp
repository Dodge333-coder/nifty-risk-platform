#pragma once

// Reconnection backoff for the stream transports (ADR-0005 H7; spec section
// 6.2).
//
// Attempt n (from 1) waits a uniformly random delay between 0 and
// min(cap, base * 2^(n-1)) inclusive ("full jitter"). The random source is
// injected, so tests are deterministic. After the last attempt there is no
// further delay: the transport stays disconnected until open() is called
// again.
//
// Nothing here throws.

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>

namespace live_transport {

class RandomSource {
  public:
    virtual ~RandomSource() = default;
    [[nodiscard]] virtual std::uint64_t next() noexcept = 0;

  protected:
    RandomSource() = default;
    RandomSource(const RandomSource&) = default;
    RandomSource& operator=(const RandomSource&) = default;
};

// A non-cryptographic generator seeded once from the C runtime's
// std::random_device. Jitter only needs to spread reconnects, not secrecy.
// Returns nullptr if seeding fails.
std::unique_ptr<RandomSource> make_system_random_source() noexcept;

struct BackoffPolicy {
    std::chrono::milliseconds base;
    std::chrono::milliseconds cap;
    std::uint32_t max_attempts;
};

// min(cap, base * 2^(attempt-1)), or nullopt if attempt is 0 or above
// max_attempts.
std::optional<std::chrono::milliseconds> backoff_ceiling(const BackoffPolicy& policy,
                                                         std::uint32_t attempt) noexcept;

// A delay in [0, backoff_ceiling] drawn without modulo bias, or nullopt if
// there is no such attempt.
std::optional<std::chrono::milliseconds>
backoff_delay(const BackoffPolicy& policy, std::uint32_t attempt, RandomSource& random) noexcept;

}  // namespace live_transport
