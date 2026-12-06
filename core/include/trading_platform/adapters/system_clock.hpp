#pragma once

// Production wall-clock adapter for the domain Clock port (TPLAT-011).
//
// This is the only place that reads the operating-system clock. It is kept
// out of domain_contracts (component-boundaries.md section 2, rule 1, and
// section 4: no ambient clock in domain code) and is exposed by the
// adapter_system_clock target.
//
// For top-level process orchestration only: the orchestration layer creates
// it and injects it as a Clock. It must never be injected into REPLAY or
// simulation, which use domain::ManualClock so that results are reproducible
// (INV-02). Wall-clock readings can move backward or jump when the operating
// system adjusts its time; consumers check them with
// domain::TimeReliabilityMonitor (INV-18).

#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <chrono>
#include <cstdint>

namespace trading_platform::adapters {

class SystemClock final : public domain::Clock {
  public:
    SystemClock() = default;

    // UTC nanoseconds since the Unix epoch (the system_clock epoch in C++20).
    domain::Timestamp now() const noexcept override
    {
        const auto since_epoch = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch());
        return domain::Timestamp{static_cast<std::int64_t>(since_epoch.count())};
    }
};

}  // namespace trading_platform::adapters
