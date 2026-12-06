#pragma once

// Version and build metadata for the trading platform skeleton (TPLAT-004).
// Contains no domain logic.

#include <string_view>

namespace trading_platform::version {

inline constexpr std::string_view project_name = "TradingPlatform";

inline constexpr int major = 0;
inline constexpr int minor = 1;
inline constexpr int patch = 0;

static_assert(major >= 0 && minor >= 0 && patch >= 0, "version components are non-negative");

// Must equal "<major>.<minor>.<patch>"; checked at compile time in the smoke test.
inline constexpr std::string_view version_string = "0.1.0";

// ISO C++20 baseline ratified in ADR-0002 (TPLAT-BR-003).
inline constexpr long cxx_standard_baseline = 202002L;

}  // namespace trading_platform::version
