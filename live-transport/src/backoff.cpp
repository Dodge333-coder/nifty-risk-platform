#include <live_transport/backoff.hpp>

#include <limits>
#include <random>

namespace live_transport {

namespace {

class SystemRandomSource final : public RandomSource {
  public:
    explicit SystemRandomSource(std::uint64_t seed) : engine_{seed} {}
    std::uint64_t next() noexcept override { return engine_(); }

  private:
    std::mt19937_64 engine_;
};

}  // namespace

std::unique_ptr<RandomSource> make_system_random_source() noexcept
{
    try {
        std::random_device device;
        const std::uint64_t seed =
            (static_cast<std::uint64_t>(device()) << 32) ^ static_cast<std::uint64_t>(device());
        return std::make_unique<SystemRandomSource>(seed);
    } catch (...) {
        return nullptr;
    }
}

std::optional<std::chrono::milliseconds> backoff_ceiling(const BackoffPolicy& policy,
                                                         std::uint32_t attempt) noexcept
{
    if (attempt == 0 || attempt > policy.max_attempts || policy.base.count() < 0 ||
        policy.cap.count() < 0) {
        return std::nullopt;
    }
    const auto cap = static_cast<std::uint64_t>(policy.cap.count());
    std::uint64_t value = static_cast<std::uint64_t>(policy.base.count());
    for (std::uint32_t i = 1; i < attempt && value < cap; ++i) {
        value *= 2;
    }
    return std::chrono::milliseconds{static_cast<long long>(value < cap ? value : cap)};
}

std::optional<std::chrono::milliseconds>
backoff_delay(const BackoffPolicy& policy, std::uint32_t attempt, RandomSource& random) noexcept
{
    const std::optional<std::chrono::milliseconds> ceiling = backoff_ceiling(policy, attempt);
    if (!ceiling) {
        return std::nullopt;
    }
    const std::uint64_t range = static_cast<std::uint64_t>(ceiling->count()) + 1;
    constexpr std::uint64_t max = std::numeric_limits<std::uint64_t>::max();
    // Largest multiple of `range` that fits; draws at or above it are redrawn.
    const std::uint64_t limit = max - (max % range);
    std::uint64_t draw = random.next();
    for (int i = 0; i < 64 && draw >= limit; ++i) {
        draw = random.next();
    }
    return std::chrono::milliseconds{static_cast<long long>(draw % range)};
}

}  // namespace live_transport
