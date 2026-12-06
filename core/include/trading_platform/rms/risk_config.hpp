#pragma once

// In-memory risk configuration for the RMS core (TPLAT-020, TPLAT-021;
// rms-invariants.md section 1, INV-04; risk-limit-schema.md).
//
// Every policy value is a std::optional with no initializer, so a value that
// is not set is missing, never a default. RiskEngine checks the whole config
// when it is constructed; any missing or out-of-range field, a checksum that
// does not match the content, or a version/checksum that differs from the
// approved ConfigRecord makes every decision RMS_CONFIG_INVALID.
//
// The text format, the approval record, and activation are in
// rms/config_loader.hpp (TPLAT-021). No I/O and no clock reads here.

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace trading_platform::rms {

// The only schema version this build accepts (risk-limit-schema.md
// schema_version). A config with any other value is refused.
inline constexpr std::uint32_t risk_config_schema_version = 1;

struct ChangeRecordIdTag;

// Identifier of the change record that approved a config version
// (risk-limit-schema.md change_record_id): 1-64 printable, non-space ASCII
// characters.
using ChangeRecordId = domain::BoundedString<ChangeRecordIdTag, 64>;

// What to do when the daily-loss or drawdown limit is breached
// (risk-limit-schema.md loss.on_breach). Numeric values are part of the
// config checksum; never change or reuse them.
enum class LossBreachPolicy : std::uint8_t {
    // Reject every new intent. The trading-state HALT this policy names has no
    // fail-closed cause yet (trading-state-machine.md section 3); see the
    // TPLAT-020 handoff.
    HALT = 0,
    // Reject risk-increasing intents; allow intents that only reduce the
    // current position (INV-10).
    REDUCE_ONLY = 1,
};

constexpr std::string_view to_string(LossBreachPolicy v) noexcept
{
    switch (v) {
    case LossBreachPolicy::HALT:
        return "HALT";
    case LossBreachPolicy::REDUCE_ONLY:
        return "REDUCE_ONLY";
    }
    return "INVALID";
}

// Risk limits for one operating mode set. Field order is the checksum order
// (see compute_config_checksum). Structural bounds checked by RiskEngine are
// given in brackets; they are safety checks, not limit values.
struct RiskConfig {
    // Identity (INV-04). checksum = compute_config_checksum(*this).
    std::optional<domain::ConfigVersion> version;
    std::optional<domain::Sha256Digest> checksum;

    // Metadata (risk-limit-schema.md section 2; TPLAT-021). Covered by the
    // checksum like every other field.
    std::optional<std::uint32_t> schema_version;  // [== risk_config_schema_version]
    // The operating mode this limit set is for [PAPER or SHADOW]. The loader
    // also requires allowed_modes to be exactly [mode].
    std::optional<domain::ReachableTradingState> mode;
    // Not used before this time; checked on activation (config_loader.hpp).
    std::optional<domain::Timestamp> effective_from;
    std::optional<ChangeRecordId> change_record_id;

    // Allow-lists (INV-05). An empty list denies everything. Modes may only
    // be PAPER or SHADOW.
    std::optional<std::vector<domain::ReachableTradingState>> allowed_modes;
    std::optional<std::vector<domain::InstrumentId>> allowed_instruments;
    std::optional<std::vector<domain::StrategyId>> allowed_strategies;
    std::optional<std::vector<domain::OrderType>> allowed_order_types;

    // Market quality (INV-06, INV-07).
    std::optional<domain::Duration> max_market_data_age;   // [>= 0]
    std::optional<std::uint32_t> max_price_deviation_bps;  // [0, 10'000]

    // Order size, notional, open orders, rate (INV-08).
    std::optional<domain::Quantity> min_order_quantity;  // [> 0]
    std::optional<domain::Quantity> max_order_quantity;  // [>= min]
    // Lot multiple; lot rules are CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
    std::optional<domain::Quantity> lot_size;            // [> 0]
    std::optional<domain::Money> max_order_notional;     // [> 0]
    std::optional<std::uint32_t> max_open_orders;        // [> 0]
    std::optional<std::uint32_t> max_orders_per_window;  // [> 0]
    std::optional<domain::Duration> order_rate_window;   // [> 0]

    // Position and exposure (INV-09).
    std::optional<domain::Quantity> max_position;     // [> 0], per instrument
    std::optional<domain::Money> max_gross_exposure;  // [> 0]
    std::optional<domain::Money> max_net_exposure;    // [> 0, <= gross]

    // Loss and drawdown (INV-10).
    std::optional<domain::Money> max_daily_loss;  // [> 0]
    std::optional<domain::Money> max_drawdown;    // [> 0]
    std::optional<LossBreachPolicy> loss_breach_policy;

    // Margin (INV-11). Margin source and semantics are
    // CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
    std::optional<domain::Money> min_margin_buffer;  // [>= 0]

    // How long an APPROVED decision authorizes a request.
    std::optional<domain::Duration> decision_ttl;  // [> 0]

    friend bool operator==(const RiskConfig&, const RiskConfig&) = default;
};

// SHA-256 of the canonical encoding of every field except `checksum`, in
// declaration order: for each field a presence byte (0 or 1), then, if
// present, the value (integers little-endian and fixed width; lists as a u32
// count followed by the elements; the version and the change record ID as a
// u8 length and their bytes).
// nullopt only if memory runs out. Pure.
[[nodiscard]] std::optional<domain::Sha256Digest>
compute_config_checksum(const RiskConfig& config) noexcept;

}  // namespace trading_platform::rms
