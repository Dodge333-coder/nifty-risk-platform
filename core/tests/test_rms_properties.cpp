// Property and fuzz tests for the RMS (TPLAT-024): randomized single
// evaluations, stateful sequences, and config-text mutations never produce an
// approval that violates an invariant of rms-invariants.md (INV-01..14 and
// INV-16..18; INV-15 is deferred to TPLAT-030 and INV-19 is checked on the
// target graph by check_dependency_direction.py).
//
// The oracle is written from the documents (rms-invariants.md sections 2-3,
// rejection-taxonomy.md, risk-limit-schema.md) and the committed header
// contracts (rms/risk_engine.hpp, rms/risk_config.hpp, rms/config_loader.hpp),
// not from the engine sources. It makes two kinds of judgement: a code the
// documents name for a condition must be recorded (section 3: "all failing
// codes are recorded"), and a condition that forbids approval without naming
// a code must end in a rejection. Where the documents leave a value open (the
// price a market order is valued at, which orders are risk-reducing, which
// code an inconsistent input gets) the oracle judges only what holds under
// every reading. Comparisons are exact: products are compared in 128 bits and
// a sum outside int64 is beyond every limit.
//
// Randomness comes from SplitMix64 with a fixed master seed. Every case has its
// own seed, derived from the master seed, the suite, and the case number; a
// failure prints that seed. No <random>, no clock reads, no files written.
//
// Usage: rms_property_test <repository root> [case seed]
// The repository root is used to read the three risk documents and to scan
// the rms sources. With a case seed, every randomized suite runs that one case
// (reproduction) and the coverage totals are not checked. Checks are runtime
// code and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/audit/journal.hpp>
#include <trading_platform/audit/memory_journal.hpp>
#include <trading_platform/audit/sha256.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/domain/trading_state_machine.hpp>
#include <trading_platform/rms/config_loader.hpp>
#include <trading_platform/rms/risk_config.hpp>
#include <trading_platform/rms/risk_engine.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace a = trading_platform::audit;
namespace d = trading_platform::domain;
namespace r = trading_platform::rms;

namespace {

using Code = d::RejectionCode;
using State = d::ReachableTradingState;
using Status = r::EvaluationStatus;
using LoadError = r::ConfigLoadError;
using Key = r::ConfigKey;

constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t i64_min = std::numeric_limits<std::int64_t>::min();
constexpr std::uint64_t u64_max = std::numeric_limits<std::uint64_t>::max();
constexpr std::uint32_t u32_max = std::numeric_limits<std::uint32_t>::max();
constexpr std::int64_t ns_per_ms = 1'000'000;
constexpr std::int64_t ns_per_s = 1'000'000'000;
constexpr std::int64_t base_time = 1'700'000'000'000'000'000;  // 2023-11-14T22:13:20Z

constexpr std::size_t code_count = d::all_rejection_codes.size();
static_assert(code_count == 22);

constexpr std::size_t idx(Code code) noexcept { return static_cast<std::size_t>(code); }

// ---------------------------------------------------------------------------
// Minimal harness
// ---------------------------------------------------------------------------

std::int64_t g_checks = 0;
int g_failures = 0;
int g_reported = 0;
constexpr int max_reported = 40;

// The case being run, for failure messages.
bool g_in_case = false;
std::string_view g_suite = "setup";
std::uint64_t g_case_seed = 0;
int g_step = -1;
std::optional<std::uint64_t> g_seed_shown;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (condition) {
        return;
    }
    ++g_failures;
    if (g_reported >= max_reported) {
        return;
    }
    ++g_reported;
    if (!g_in_case) {
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
        return;
    }
    std::fprintf(stderr, "FAIL: %.*s [suite %.*s, case seed 0x%016llx, step %d]\n",
                 static_cast<int>(description.size()), description.data(),
                 static_cast<int>(g_suite.size()), g_suite.data(),
                 static_cast<unsigned long long>(g_case_seed), g_step);
    if (g_seed_shown != g_case_seed) {
        g_seed_shown = g_case_seed;
        std::fprintf(stderr, "  reproduce: rms_property_test <repository root> 0x%016llx\n",
                     static_cast<unsigned long long>(g_case_seed));
    }
}

// check() with a message built only on failure.
template <typename Make> void check_lazy(bool condition, Make make)
{
    if (condition) {
        ++g_checks;
    } else {
        check(false, make());
    }
}

// Coverage: codes recorded and emitted as the primary code; invariants for
// which a violating input was generated and rejected.
std::array<bool, code_count> g_recorded{};
std::array<bool, code_count> g_primary{};
std::array<bool, 20> g_invariant{};  // Index 1..19.

struct Stats {
    std::int64_t evaluations = 0;
    std::int64_t approved = 0;
    std::int64_t rejected = 0;
    std::int64_t audit_unavailable = 0;
    std::int64_t internal_failure = 0;
    std::int64_t sequences = 0;
    std::int64_t steps = 0;
    std::int64_t parses = 0;
    std::array<std::int64_t, r::all_config_load_errors.size()> load_errors{};
};
Stats g_stats;

// ---------------------------------------------------------------------------
// Deterministic PRNG and seeds (D4, D5)
// ---------------------------------------------------------------------------

// Master seed of a normal run. Changing it changes every case.
constexpr std::uint64_t master_seed = 0x5EED'0024'7A11'0001ull;

// SplitMix64 output function (Steele, Lea, Flood 2014).
constexpr std::uint64_t mix64(std::uint64_t z) noexcept
{
    z = (z ^ (z >> 30)) * 0xBF58'476D'1CE4'E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D0'49BB'1331'11EBull;
    return z ^ (z >> 31);
}

class SplitMix64 {
  public:
    explicit constexpr SplitMix64(std::uint64_t seed) noexcept : state_{seed} {}

    constexpr std::uint64_t next() noexcept
    {
        state_ += 0x9E37'79B9'7F4A'7C15ull;
        return mix64(state_);
    }

    // Uniform in [0, n) by rejection (no modulo bias); 0 when n is 0.
    constexpr std::uint64_t below(std::uint64_t n) noexcept
    {
        if (n == 0) {
            return 0;
        }
        const std::uint64_t reject_under = (std::uint64_t{0} - n) % n;
        for (;;) {
            const std::uint64_t v = next();
            if (v >= reject_under) {
                return v % n;
            }
        }
    }

    // Uniform in [lo, hi]; lo when hi < lo.
    constexpr std::int64_t between(std::int64_t lo, std::int64_t hi) noexcept
    {
        if (hi <= lo) {
            return lo;
        }
        const std::uint64_t span = static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo);
        const std::uint64_t offset = span == u64_max ? next() : below(span + 1u);
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(lo) + offset);
    }

    constexpr bool chance(std::uint64_t num, std::uint64_t den) noexcept
    {
        return below(den) < num;
    }

    template <typename T, std::size_t N> constexpr T pick(const std::array<T, N>& items) noexcept
    {
        return items[static_cast<std::size_t>(below(N))];
    }

  private:
    std::uint64_t state_;
};

// Reference values of SplitMix64 for seed 0 (the published test vector).
constexpr std::array<std::uint64_t, 2> first_outputs_of_zero()
{
    SplitMix64 g{0};
    const std::uint64_t first = g.next();
    return {first, g.next()};
}
static_assert(first_outputs_of_zero()[0] == 0xE220'A839'7B1D'CDAFull);
static_assert(first_outputs_of_zero()[1] == 0x6E78'9E6A'A1B9'65F4ull);

// Seed of case `index` of suite `suite`.
constexpr std::uint64_t case_seed(std::uint64_t suite, std::uint64_t index) noexcept
{
    return mix64(master_seed ^ mix64((suite << 40) ^ index ^ 0xC0DE'0024ull));
}

constexpr std::array<std::int64_t, 7> int64_extremes{i64_min, i64_min + 1, -1,     0,
                                                     1,       i64_max - 1, i64_max};

// edge - 1, edge, or edge + 1 (saturating).
std::int64_t near_edge(SplitMix64& g, std::int64_t edge)
{
    const std::int64_t step = g.between(-1, 1);
    const auto v = d::detail::checked_add(edge, step);
    return v ? *v : edge;
}

// ---------------------------------------------------------------------------
// Exact arithmetic for the oracle
// ---------------------------------------------------------------------------

struct U128 {
    std::uint64_t hi;
    std::uint64_t lo;
    friend constexpr auto operator<=>(const U128&, const U128&) = default;
};

constexpr U128 mul_u64(std::uint64_t x, std::uint64_t y) noexcept
{
    constexpr std::uint64_t mask = 0xFFFF'FFFFull;
    const std::uint64_t p0 = (x & mask) * (y & mask);
    const std::uint64_t p1 = (x & mask) * (y >> 32);
    const std::uint64_t p2 = (x >> 32) * (y & mask);
    const std::uint64_t p3 = (x >> 32) * (y >> 32);
    const std::uint64_t middle = (p0 >> 32) + (p1 & mask) + (p2 & mask);
    return U128{p3 + (p1 >> 32) + (p2 >> 32) + (middle >> 32), (p0 & mask) | (middle << 32)};
}
static_assert(mul_u64(u64_max, u64_max) == U128{u64_max - 1u, 1u});
static_assert(mul_u64(0x1'0000'0000ull, 0x1'0000'0000ull) == U128{1u, 0u});
static_assert(mul_u64(12'345, 10'000) == U128{0u, 123'450'000u});

// |v| as an unsigned value (exact, including INT64_MIN).
constexpr std::uint64_t magnitude(std::int64_t v) noexcept
{
    return v < 0 ? std::uint64_t{0} - static_cast<std::uint64_t>(v) : static_cast<std::uint64_t>(v);
}

// |v| <= limit for limit >= 0; a missing v (outside int64) is beyond every limit.
constexpr bool within(std::optional<std::int64_t> v, std::int64_t limit) noexcept
{
    return v && magnitude(*v) <= static_cast<std::uint64_t>(limit);
}

std::optional<std::int64_t> add3(std::int64_t x, std::int64_t y, std::int64_t z)
{
    const auto xy = d::detail::checked_add(x, y);
    return xy ? d::detail::checked_add(*xy, z) : std::nullopt;
}

// ---------------------------------------------------------------------------
// Section 3 order, from rms-invariants.md
// ---------------------------------------------------------------------------

// The six stage lines of section 3, in the document's order; within a line,
// the order of the words. test_documents() checks that the lines are there.
constexpr std::array<std::string_view, 6> stage_lines{
    "1. Trading state / kill switch / audit / time / config / reconciliation",
    "2. Execution health",
    "3. Allow-lists and duplicates",
    "4. Market freshness and validity, price bounds",
    "5. Order size, notional, open orders, rate",
    "6. Position, exposure, loss, drawdown, margin",
};

constexpr std::array<Code, code_count> doc_order{
    Code::RMS_TRADING_DISABLED,   Code::RMS_KILL_SWITCH,
    Code::RMS_AUDIT_UNAVAILABLE,  Code::RMS_TIME_UNRELIABLE,
    Code::RMS_CONFIG_INVALID,     Code::RMS_RECONCILIATION_REQUIRED,
    Code::RMS_EXECUTION_DEGRADED, Code::RMS_INSTRUMENT_DENIED,
    Code::RMS_DUPLICATE_INTENT,   Code::RMS_DUPLICATE_ORDER,
    Code::RMS_MARKET_STALE,       Code::RMS_MARKET_INVALID,
    Code::RMS_PRICE_BAND,         Code::RMS_ORDER_SIZE,
    Code::RMS_NOTIONAL_LIMIT,     Code::RMS_OPEN_ORDER_LIMIT,
    Code::RMS_ORDER_RATE,         Code::RMS_POSITION_LIMIT,
    Code::RMS_EXPOSURE_LIMIT,     Code::RMS_DAILY_LOSS,
    Code::RMS_DRAWDOWN,           Code::RMS_MARGIN,
};

constexpr std::array<std::size_t, code_count> make_rank()
{
    std::array<std::size_t, code_count> rank{};
    for (std::size_t i = 0; i < doc_order.size(); ++i) {
        rank[idx(doc_order[i])] = i;
    }
    return rank;
}
constexpr std::array<std::size_t, code_count> doc_rank = make_rank();

// ---------------------------------------------------------------------------
// Config: independent checksum and validity (risk_config.hpp, INV-04)
// ---------------------------------------------------------------------------

// The canonical encoding of compute_config_checksum(), written from its
// header comment: every field but `checksum` in declaration order, a presence
// byte, then the value (integers little-endian, fixed width; lists as a u32
// count and the elements; version and change record ID as a u8 length and the
// characters).
class Encoding {
  public:
    void u8(std::uint8_t v) { bytes_.push_back(v); }
    void u32(std::uint32_t v)
    {
        for (int i = 0; i < 4; ++i) {
            bytes_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    void u64(std::uint64_t v)
    {
        for (int i = 0; i < 8; ++i) {
            bytes_.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    void i64(std::int64_t v) { u64(static_cast<std::uint64_t>(v)); }
    void text(std::string_view t)
    {
        u8(static_cast<std::uint8_t>(t.size()));
        for (const char c : t) {
            u8(static_cast<std::uint8_t>(c));
        }
    }
    template <typename T, typename Put> void field(const std::optional<T>& v, Put put)
    {
        u8(v ? 1 : 0);
        if (v) {
            put(*v);
        }
    }
    template <typename T, typename Put> void list(const std::vector<T>& items, Put put)
    {
        u32(static_cast<std::uint32_t>(items.size()));
        for (const T& item : items) {
            put(item);
        }
    }
    const std::vector<std::uint8_t>& bytes() const { return bytes_; }

  private:
    std::vector<std::uint8_t> bytes_;
};

std::optional<d::Sha256Digest> spec_checksum(const r::RiskConfig& c)
{
    Encoding e;
    const auto enum8 = [&](auto v) { e.u8(static_cast<std::uint8_t>(v)); };
    const auto u32v = [&](std::uint32_t v) { e.u32(v); };
    const auto qty = [&](d::Quantity q) { e.i64(q.value()); };
    const auto money = [&](d::Money m) { e.i64(m.units()); };
    const auto span = [&](d::Duration t) { e.i64(t.nanoseconds()); };
    e.field(c.version, [&](const d::ConfigVersion& v) { e.text(v.view()); });
    e.field(c.schema_version, u32v);
    e.field(c.mode, enum8);
    e.field(c.effective_from, [&](d::Timestamp t) { e.i64(t.nanoseconds_since_epoch()); });
    e.field(c.change_record_id, [&](const r::ChangeRecordId& v) { e.text(v.view()); });
    e.field(c.allowed_modes, [&](const auto& l) { e.list(l, enum8); });
    e.field(c.allowed_instruments,
            [&](const auto& l) { e.list(l, [&](d::InstrumentId id) { e.u64(id.value()); }); });
    e.field(c.allowed_strategies,
            [&](const auto& l) { e.list(l, [&](d::StrategyId id) { e.u64(id.value()); }); });
    e.field(c.allowed_order_types, [&](const auto& l) { e.list(l, enum8); });
    e.field(c.max_market_data_age, span);
    e.field(c.max_price_deviation_bps, u32v);
    e.field(c.min_order_quantity, qty);
    e.field(c.max_order_quantity, qty);
    e.field(c.lot_size, qty);
    e.field(c.max_order_notional, money);
    e.field(c.max_open_orders, u32v);
    e.field(c.max_orders_per_window, u32v);
    e.field(c.order_rate_window, span);
    e.field(c.max_position, qty);
    e.field(c.max_gross_exposure, money);
    e.field(c.max_net_exposure, money);
    e.field(c.max_daily_loss, money);
    e.field(c.max_drawdown, money);
    e.field(c.loss_breach_policy, enum8);
    e.field(c.min_margin_buffer, money);
    e.field(c.decision_ttl, span);
    return a::sha256(std::span<const std::uint8_t>{e.bytes()});
}

bool operating(State s) { return s == State::PAPER || s == State::SHADOW; }

template <typename T> bool contains(const std::vector<T>& items, const T& value)
{
    return std::find(items.begin(), items.end(), value) != items.end();
}

// Whether a config is usable (risk_config.hpp: every field set, the bracketed
// structural bounds, checksum of the content, version and checksum equal to
// the approved record; risk-limit-schema.md: net <= gross, max >= min).
bool spec_config_valid(const r::RiskConfig& c, const d::ConfigRecord& approved)
{
    const bool present =
        c.version && c.checksum && c.schema_version && c.mode && c.effective_from &&
        c.change_record_id && c.allowed_modes && c.allowed_instruments && c.allowed_strategies &&
        c.allowed_order_types && c.max_market_data_age && c.max_price_deviation_bps &&
        c.min_order_quantity && c.max_order_quantity && c.lot_size && c.max_order_notional &&
        c.max_open_orders && c.max_orders_per_window && c.order_rate_window && c.max_position &&
        c.max_gross_exposure && c.max_net_exposure && c.max_daily_loss && c.max_drawdown &&
        c.loss_breach_policy && c.min_margin_buffer && c.decision_ttl;
    if (!present) {
        return false;
    }
    const d::Money zero = d::Money::from_units(0);
    const bool ids_set = std::all_of(c.allowed_instruments->begin(), c.allowed_instruments->end(),
                                     [](d::InstrumentId id) { return id.value() != 0; }) &&
                         std::all_of(c.allowed_strategies->begin(), c.allowed_strategies->end(),
                                     [](d::StrategyId id) { return id.value() != 0; });
    const bool modes_ok = operating(*c.mode) &&
                          std::all_of(c.allowed_modes->begin(), c.allowed_modes->end(), operating);
    const bool types_ok = std::all_of(
        c.allowed_order_types->begin(), c.allowed_order_types->end(),
        [](d::OrderType t) { return t == d::OrderType::LIMIT || t == d::OrderType::MARKET; });
    const bool policy_ok = *c.loss_breach_policy == r::LossBreachPolicy::HALT ||
                           *c.loss_breach_policy == r::LossBreachPolicy::REDUCE_ONLY;
    const bool bounds =
        *c.schema_version == 1u && modes_ok && ids_set && types_ok && policy_ok &&
        c.max_market_data_age->nanoseconds() >= 0 && *c.max_price_deviation_bps <= 10'000u &&
        c.min_order_quantity->value() > 0 && *c.max_order_quantity >= *c.min_order_quantity &&
        c.lot_size->value() > 0 && *c.max_order_notional > zero && *c.max_open_orders > 0u &&
        *c.max_orders_per_window > 0u && c.order_rate_window->nanoseconds() > 0 &&
        c.max_position->value() > 0 && *c.max_gross_exposure > zero && *c.max_net_exposure > zero &&
        *c.max_net_exposure <= *c.max_gross_exposure && *c.max_daily_loss > zero &&
        *c.max_drawdown > zero && *c.min_margin_buffer >= zero && c.decision_ttl->nanoseconds() > 0;
    if (!bounds) {
        return false;
    }
    const auto sum = spec_checksum(c);
    return sum && *sum == *c.checksum && *c.version == approved.version &&
           *c.checksum == approved.checksum;
}

void reseal(r::RiskConfig& c) { c.checksum = spec_checksum(c); }

d::ConfigRecord record_of(const r::RiskConfig& c)
{
    return d::ConfigRecord{*c.version, *c.checksum};
}

// Removes field `k` (0..26, the ConfigKey order).
void reset_field(r::RiskConfig& c, std::uint64_t k)
{
    switch (k) {
    case 0:
        c.schema_version.reset();
        break;
    case 1:
        c.version.reset();
        break;
    case 2:
        c.checksum.reset();
        break;
    case 3:
        c.mode.reset();
        break;
    case 4:
        c.effective_from.reset();
        break;
    case 5:
        c.change_record_id.reset();
        break;
    case 6:
        c.allowed_modes.reset();
        break;
    case 7:
        c.allowed_instruments.reset();
        break;
    case 8:
        c.allowed_strategies.reset();
        break;
    case 9:
        c.allowed_order_types.reset();
        break;
    case 10:
        c.max_market_data_age.reset();
        break;
    case 11:
        c.max_price_deviation_bps.reset();
        break;
    case 12:
        c.min_order_quantity.reset();
        break;
    case 13:
        c.max_order_quantity.reset();
        break;
    case 14:
        c.lot_size.reset();
        break;
    case 15:
        c.max_order_notional.reset();
        break;
    case 16:
        c.max_open_orders.reset();
        break;
    case 17:
        c.max_orders_per_window.reset();
        break;
    case 18:
        c.order_rate_window.reset();
        break;
    case 19:
        c.max_position.reset();
        break;
    case 20:
        c.max_gross_exposure.reset();
        break;
    case 21:
        c.max_net_exposure.reset();
        break;
    case 22:
        c.max_daily_loss.reset();
        break;
    case 23:
        c.max_drawdown.reset();
        break;
    case 24:
        c.loss_breach_policy.reset();
        break;
    case 25:
        c.min_margin_buffer.reset();
        break;
    default:
        c.decision_ttl.reset();
        break;
    }
}

// ---------------------------------------------------------------------------
// Random configs (synthetic placeholders; risk-limit-schema.md)
// ---------------------------------------------------------------------------

template <typename IdT>
std::vector<IdT> distinct_ids(SplitMix64& g, std::uint64_t count, std::int64_t lo, std::int64_t hi)
{
    std::vector<IdT> ids;
    while (ids.size() < count) {
        const IdT id{static_cast<std::uint64_t>(g.between(lo, hi))};
        if (!contains(ids, id)) {
            ids.push_back(id);
        }
    }
    return ids;
}

std::int64_t floor_div(std::int64_t x, std::int64_t y)
{
    const std::int64_t q = x / y;
    return (x % y != 0 && ((x < 0) != (y < 0))) ? q - 1 : q;
}

// A valid, sealed config. Durations are whole milliseconds and effective_from
// whole seconds at or before `not_after`, so the config can be written as
// text. With single_mode, allowed_modes is [mode] as the loader requires.
r::RiskConfig random_config(SplitMix64& g, d::Timestamp not_after, bool single_mode)
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("PROP-" + std::to_string(g.below(1'000'000)));
    c.schema_version = r::risk_config_schema_version;
    const State mode = g.chance(1, 2) ? State::PAPER : State::SHADOW;
    c.mode = mode;
    const std::int64_t latest = floor_div(not_after.nanoseconds_since_epoch(), ns_per_s);
    c.effective_from = d::Timestamp{(latest - g.between(0, 30 * 86'400)) * ns_per_s};
    c.change_record_id = r::ChangeRecordId::create("CR-" + std::to_string(g.below(100'000)));
    if (single_mode || g.chance(1, 2)) {
        c.allowed_modes = std::vector<State>{mode};
    } else {
        c.allowed_modes = std::vector<State>{State::SHADOW, State::PAPER};
    }
    c.allowed_instruments =
        distinct_ids<d::InstrumentId>(g, g.chance(1, 20) ? 0 : 1 + g.below(4), 1, 12);
    c.allowed_strategies =
        distinct_ids<d::StrategyId>(g, g.chance(1, 20) ? 0 : 1 + g.below(3), 1, 8);
    switch (g.below(20)) {
    case 0:
        c.allowed_order_types = std::vector<d::OrderType>{};
        break;
    case 1:
    case 2:
    case 3:
        c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT};
        break;
    case 4:
    case 5:
        c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::MARKET};
        break;
    case 6:
    case 7:
        c.allowed_order_types =
            std::vector<d::OrderType>{d::OrderType::MARKET, d::OrderType::LIMIT};
        break;
    default:
        c.allowed_order_types =
            std::vector<d::OrderType>{d::OrderType::LIMIT, d::OrderType::MARKET};
        break;
    }
    c.max_market_data_age = d::Duration{g.between(0, 5'000) * ns_per_ms};
    c.max_price_deviation_bps = g.chance(1, 4)
                                    ? g.pick(std::array<std::uint32_t, 4>{0u, 1u, 9'999u, 10'000u})
                                    : static_cast<std::uint32_t>(g.between(1, 2'000));
    const std::int64_t min_qty = g.between(1, 50);
    c.min_order_quantity = d::Quantity{min_qty};
    c.max_order_quantity = d::Quantity{g.chance(1, 32) ? i64_max : min_qty + g.between(0, 5'000)};
    c.lot_size = d::Quantity{g.chance(1, 4) ? 1 : g.between(1, 10)};
    c.max_order_notional =
        d::Money::from_units(g.chance(1, 32) ? i64_max : g.between(1'000'000, 100'000'000'000'000));
    c.max_open_orders = static_cast<std::uint32_t>(g.between(1, 30));
    c.max_orders_per_window = static_cast<std::uint32_t>(g.between(1, 12));
    c.order_rate_window = d::Duration{g.between(1, 3'000) * ns_per_ms};
    c.max_position = d::Quantity{g.chance(1, 32) ? i64_max : g.between(1, 100'000)};
    const std::int64_t gross =
        g.chance(1, 32) ? i64_max : g.between(1'000'000, 10'000'000'000'000'000);
    c.max_gross_exposure = d::Money::from_units(gross);
    c.max_net_exposure = d::Money::from_units(g.chance(1, 8) ? gross : g.between(1, gross));
    c.max_daily_loss = d::Money::from_units(g.between(1, 100'000'000'000));
    c.max_drawdown = d::Money::from_units(g.between(1, 100'000'000'000));
    c.loss_breach_policy =
        g.chance(1, 2) ? r::LossBreachPolicy::HALT : r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = d::Money::from_units(g.chance(1, 8) ? 0 : g.between(0, 100'000'000));
    c.decision_ttl = d::Duration{g.between(1, 60'000) * ns_per_ms};
    reseal(c);
    return c;
}

// ---------------------------------------------------------------------------
// Engine environment
// ---------------------------------------------------------------------------

// Journal, clock, and engine, built in place (the engine keeps references).
struct Env {
    Env(const r::RiskConfig& config, const d::ConfigRecord& approved,
        const r::EngineIdentity& identity, d::Timestamp start)
        : clock{start}, engine{journal, clock, config, approved, identity}
    {
    }

    a::MemoryJournal journal;
    d::ManualClock clock;
    r::RiskEngine engine;
};

// Everything one case gives the engine.
struct Setup {
    r::RiskConfig config;
    d::ConfigRecord approved;
    r::EngineIdentity identity;
    bool config_ok;
    bool exhaustion_possible;  // A counter may run out: INTERNAL_FAILURE allowed.
};

r::EngineIdentity random_identity(SplitMix64& g, bool& exhaustion_possible)
{
    r::EngineIdentity id{d::ProducerId{static_cast<std::uint64_t>(g.between(1, 1'000))},
                         d::ContractId{static_cast<std::uint64_t>(g.between(1, 1'000'000))},
                         d::SequenceNumber{static_cast<std::uint64_t>(g.between(1, 1'000'000))},
                         d::RiskDecisionId{static_cast<std::uint64_t>(g.between(1, 1'000'000))},
                         d::OrderId{static_cast<std::uint64_t>(g.between(1'000'000, 2'000'000))}};
    exhaustion_possible = false;
    if (g.chance(1, 40)) {
        exhaustion_possible = true;
        const std::uint64_t near_max = u64_max - g.below(6);
        switch (g.below(5)) {
        case 0:
            id.first_contract_id = d::ContractId{near_max};
            break;
        case 1:
            id.first_sequence = d::SequenceNumber{near_max};
            break;
        case 2:
            id.first_decision_id = d::RiskDecisionId{near_max};
            break;
        case 3:
            id.first_client_order_id = d::OrderId{near_max};
            break;
        default:
            id.producer = d::ProducerId{0};
            break;
        }
    }
    return id;
}

// A random config, sometimes made invalid (INV-04), and an engine identity.
Setup random_setup(SplitMix64& g, d::Timestamp start)
{
    r::RiskConfig c = random_config(g, start, false);
    d::ConfigRecord approved = record_of(c);
    if (g.chance(1, 12)) {
        switch (g.below(6)) {
        case 0:  // Edited after approval: the checksum no longer matches.
            c.max_open_orders = *c.max_open_orders + 1u;
            break;
        case 1:  // A field missing.
            reset_field(c, g.below(27));
            break;
        case 2:  // Approved record names another version.
            approved.version = *d::ConfigVersion::create("OTHER-VERSION");
            break;
        case 3:  // Out of range, but sealed and approved as such.
            c.max_price_deviation_bps = 10'001u;
            reseal(c);
            approved = record_of(c);
            break;
        case 4:  // Hierarchy broken (net above gross), sealed and approved.
            c.max_net_exposure = d::Money::from_units(i64_max);
            c.max_gross_exposure = d::Money::from_units(i64_max - 1);
            reseal(c);
            approved = record_of(c);
            break;
        default:  // Checksum field replaced.
            c.checksum = d::Sha256Digest::zero();
            break;
        }
    }
    bool exhaustion = false;
    const r::EngineIdentity id = random_identity(g, exhaustion);
    const bool ok = spec_config_valid(c, approved);
    return Setup{std::move(c), approved, id, ok, exhaustion};
}

// Two engines fed the same steps (INV-02).
struct Twin {
    Twin(const Setup& s, d::Timestamp start)
        : main_env{std::make_unique<Env>(s.config, s.approved, s.identity, start)},
          twin_env{std::make_unique<Env>(s.config, s.approved, s.identity, start)}
    {
    }
    std::unique_ptr<Env> main_env;
    std::unique_ptr<Env> twin_env;
};

// ---------------------------------------------------------------------------
// Inputs
// ---------------------------------------------------------------------------

// Every field of the RiskInputs view as owned values, plus the state.
struct Input {
    std::uint64_t intent_id = 1;
    d::InstrumentId instrument{1};
    d::StrategyId strategy{1};
    d::Side side = d::Side::BUY;
    d::OrderType type = d::OrderType::LIMIT;
    std::int64_t quantity = 1;
    std::optional<d::Price> limit;
    d::InstrumentId market_instrument{1};
    std::optional<d::Price> market_price;
    d::MarketValidity validity{true, true, true};
    d::Timestamp market_as_of{0};
    d::Duration market_age{0};
    d::InstrumentId position_instrument{1};
    std::int64_t net_position = 0;
    std::int64_t working_buy = 0;
    std::int64_t working_sell = 0;
    std::uint32_t open_orders = 0;
    std::uint32_t unresolved = 0;
    std::vector<d::OrderId> live_ids;
    d::Money gross = d::Money::from_units(0);
    d::Money net_exposure = d::Money::from_units(0);
    d::Money daily_loss = d::Money::from_units(0);
    d::Money drawdown = d::Money::from_units(0);
    std::optional<r::MarginView> margin;
    bool kill = false;
    r::ExecutionHealth health = r::ExecutionHealth::HEALTHY;
    d::TimeHealth time = d::TimeHealth::RELIABLE;
    State state = State::PAPER;
};

// floor(|ref| * bps / 10'000) for bps <= 10'000 (never larger than |ref|).
std::int64_t band_of(std::int64_t ref, std::uint32_t bps)
{
    const std::uint64_t m = magnitude(ref);
    const std::uint64_t band = m / 10'000u * bps + m % 10'000u * bps / 10'000u;
    return static_cast<std::int64_t>(
        std::min<std::uint64_t>(band, static_cast<std::uint64_t>(i64_max)));
}

// Sets a LIMIT order's price within the band around a positive reference, or
// clears it for a MARKET order.
void place_limit(SplitMix64& g, Input& in, std::uint32_t bps)
{
    if (in.type == d::OrderType::MARKET) {
        in.limit.reset();
        return;
    }
    if (!in.market_price || in.market_price->units() <= 0) {
        in.limit = d::Price::from_units(1);
        return;
    }
    const std::int64_t ref = in.market_price->units();
    const std::int64_t band = band_of(ref, bps);
    const std::int64_t below = std::min(band, ref - 1);
    const auto limit = d::detail::checked_add(ref, g.between(-below, band));
    in.limit = d::Price::from_units(limit ? *limit : ref);
}

// Order notional at the worst price the order could be valued at, as a
// generator estimate (reference widened by the band); i64_max if too large.
std::int64_t notional_estimate(const Input& in, std::uint32_t bps)
{
    const std::int64_t price = in.type == d::OrderType::LIMIT && in.limit ? in.limit->units()
                               : in.market_price                          ? in.market_price->units()
                                                                          : 1;
    const auto base = d::detail::checked_mul(std::max<std::int64_t>(price, 1), in.quantity);
    if (!base) {
        return i64_max;
    }
    const auto widen = d::detail::checked_mul(*base / 10'000 + 1, static_cast<std::int64_t>(bps));
    const auto total = widen ? d::detail::checked_add(*base, *widen) : std::nullopt;
    return total ? *total : i64_max;
}

// An input that passes every check of a valid config as far as the generator
// can arrange it; later perturbations break one dimension at a time.
Input baseline(SplitMix64& g, const r::RiskConfig& c, d::Timestamp now, std::uint64_t intent_id)
{
    Input in;
    in.intent_id = intent_id;
    const auto& instruments = *c.allowed_instruments;
    const auto& strategies = *c.allowed_strategies;
    const auto& types = *c.allowed_order_types;
    const auto& modes = *c.allowed_modes;
    in.instrument = instruments.empty()
                        ? d::InstrumentId{99}
                        : instruments[static_cast<std::size_t>(g.below(instruments.size()))];
    in.strategy = strategies.empty()
                      ? d::StrategyId{99}
                      : strategies[static_cast<std::size_t>(g.below(strategies.size()))];
    in.type = types.empty() ? d::OrderType::LIMIT
                            : types[static_cast<std::size_t>(g.below(types.size()))];
    in.side = g.chance(1, 2) ? d::Side::BUY : d::Side::SELL;
    in.state =
        modes.empty() ? State::PAPER : modes[static_cast<std::size_t>(g.below(modes.size()))];
    const std::uint32_t bps = *c.max_price_deviation_bps;

    // Quantity: a lot multiple within [min, max] and a quarter of max_position.
    const std::int64_t lot = c.lot_size->value();
    const std::int64_t k_lo = (c.min_order_quantity->value() + lot - 1) / lot;
    std::int64_t k_hi = c.max_order_quantity->value() / lot;
    const std::int64_t quarter = c.max_position->value() / 4;
    k_hi = std::min({k_hi, std::max(k_lo, quarter / lot), k_lo + 1'000});
    in.quantity = k_lo <= k_hi ? lot * g.between(k_lo, k_hi) : c.min_order_quantity->value();

    // Reference price: the notional at the widened price fits the limit.
    const std::int64_t per_unit = c.max_order_notional->units() / in.quantity;
    const std::int64_t ref_cap = std::min<std::int64_t>(
        per_unit / (10'000 + static_cast<std::int64_t>(bps)) * 10'000, 10'000'000'000);
    const std::int64_t ref = g.between(1, std::max<std::int64_t>(ref_cap, 1));
    in.market_instrument = in.instrument;
    in.market_price = d::Price::from_units(ref);
    place_limit(g, in, bps);

    // Fresh market data: age plus time since as_of within the limit.
    const std::int64_t max_age = c.max_market_data_age->nanoseconds();
    const std::int64_t since = g.between(0, max_age);
    const auto as_of = now.checked_add(d::Duration{-since});
    in.market_as_of = as_of ? *as_of : now;
    in.market_age = d::Duration{g.between(0, max_age - (as_of ? since : 0))};

    // Position: worst case within max_position.
    in.position_instrument = in.instrument;
    in.net_position = g.between(-quarter, quarter);
    in.working_buy = g.between(0, quarter);
    in.working_sell = g.between(0, quarter);
    in.open_orders = static_cast<std::uint32_t>(g.between(0, *c.max_open_orders - 1));

    // Exposure: room for the order at its worst price.
    const std::int64_t order = notional_estimate(in, bps);
    const std::int64_t gross_room =
        c.max_gross_exposure->units() - std::min(order, c.max_gross_exposure->units());
    const std::int64_t net_room =
        c.max_net_exposure->units() - std::min(order, c.max_net_exposure->units());
    in.gross = d::Money::from_units(g.between(0, gross_room));
    in.net_exposure = d::Money::from_units(g.between(-net_room, net_room));

    in.daily_loss = d::Money::from_units(g.between(0, c.max_daily_loss->units() - 1));
    in.drawdown = d::Money::from_units(g.between(0, c.max_drawdown->units() - 1));
    const std::int64_t required = g.between(0, 1'000'000'000);
    in.margin = r::MarginView{
        d::Money::from_units(required + c.min_margin_buffer->units() + g.between(0, 1'000'000'000)),
        d::Money::from_units(required)};
    return in;
}

// Requests a perturbation makes of the environment rather than the input.
struct Extras {
    std::optional<a::MemoryFault> fault;
    bool clock_back = false;
    bool duplicate_intent = false;
    bool live_candidate = false;
    std::optional<std::int64_t> rate_fill;  // Earlier approvals in the window.
    bool far_future = false;
};

constexpr std::array<State, 9> all_states{State::BOOT,   State::SELF_TEST,   State::DATA_WARMUP,
                                          State::REPLAY, State::PAPER,       State::SHADOW,
                                          State::HALTED, State::RECONCILING, State::DISABLED};

constexpr std::array<d::TimeHealth, 4> unreliable_times{
    d::TimeHealth::NO_OBSERVATION, d::TimeHealth::BACKWARD_JUMP, d::TimeHealth::FORWARD_JUMP,
    d::TimeHealth::INTERVAL_OVERFLOW};

constexpr std::array<a::MemoryFault, 3> all_faults{
    a::MemoryFault::WRITE_FAILED, a::MemoryFault::PARTIAL_WRITE, a::MemoryFault::SYNC_FAILED};

constexpr int dimension_count = 36;

// Breaks one dimension of `in`, biased to the boundaries of its check.
void perturb(SplitMix64& g, Input& in, const r::RiskConfig& c, d::Timestamp now, Extras& x)
{
    const std::uint32_t bps = *c.max_price_deviation_bps;
    const d::InstrumentId other_instrument{static_cast<std::uint64_t>(g.between(13, 20))};
    switch (g.below(dimension_count)) {
    case 0:
        in.state = g.pick(all_states);
        break;
    case 1:
        in.kill = true;
        break;
    case 2:
        x.fault = g.pick(all_faults);
        break;
    case 3:
        in.time = g.pick(unreliable_times);
        break;
    case 4:
        x.clock_back = true;
        break;
    case 5:
        in.unresolved = g.pick(std::array<std::uint32_t, 3>{1u, 2u, u32_max});
        break;
    case 6:
        in.health =
            g.chance(1, 2) ? r::ExecutionHealth::DEGRADED : r::ExecutionHealth::DISCONNECTED;
        break;
    case 7:  // Instrument not allow-listed (market and position follow it).
        in.instrument = other_instrument;
        in.market_instrument = other_instrument;
        in.position_instrument = other_instrument;
        break;
    case 8:
        in.strategy = d::StrategyId{static_cast<std::uint64_t>(g.between(9, 20))};
        break;
    case 9:  // The other order type.
        in.type = in.type == d::OrderType::LIMIT ? d::OrderType::MARKET : d::OrderType::LIMIT;
        place_limit(g, in, bps);
        break;
    case 10:  // The other operating mode, or any state.
        in.state = in.state == State::PAPER ? State::SHADOW : State::PAPER;
        break;
    case 11:
        x.duplicate_intent = true;
        break;
    case 12:
        x.live_candidate = true;
        break;
    case 13:  // Snapshot of another instrument (INV-03).
        in.market_instrument = other_instrument;
        break;
    case 14:
        switch (g.below(3)) {
        case 0:
            in.validity.price_valid = false;
            break;
        case 1:
            in.validity.in_sequence = false;
            break;
        default:
            in.validity.not_crossed = false;
            break;
        }
        break;
    case 15:  // No price, or a non-positive one.
        if (g.chance(1, 2)) {
            in.market_price.reset();
            in.validity.price_valid = false;
        } else {
            in.market_price =
                d::Price::from_units(g.pick(std::array<std::int64_t, 4>{0, -1, -10'000, i64_min}));
        }
        break;
    case 16: {  // Age at the threshold (passes) or one past it.
        const std::int64_t max_age = c.max_market_data_age->nanoseconds();
        const std::int64_t since = g.between(0, max_age);
        const auto as_of = now.checked_add(d::Duration{-since});
        if (as_of) {
            in.market_as_of = *as_of;
            in.market_age = d::Duration{std::max<std::int64_t>(0, near_edge(g, max_age - since))};
        } else {
            in.market_age = d::Duration{g.chance(1, 2) ? max_age + 1 : i64_max};
        }
        break;
    }
    case 17: {  // Snapshot from after the clock reading.
        const auto later = now.checked_add(d::Duration{g.between(1, ns_per_s)});
        in.market_as_of = later ? *later : d::Timestamp{i64_max};
        break;
    }
    case 18:  // Limit at the band edge, one past it, or extreme.
        if (in.type == d::OrderType::LIMIT && in.market_price) {
            const std::int64_t ref = in.market_price->units();
            const std::int64_t band = band_of(ref, bps);
            if (g.chance(1, 4)) {
                in.limit = d::Price::from_units(g.pick(int64_extremes));
            } else {
                const std::int64_t off = near_edge(g, band + (g.chance(1, 2) ? 1 : 0));
                const auto v = g.chance(1, 2) ? d::detail::checked_add(ref, off)
                                              : d::detail::checked_sub(ref, off);
                in.limit = d::Price::from_units(v ? *v : i64_max);
            }
        }
        break;
    case 19:  // Quantity at min/max or extreme (always positive).
        switch (g.below(3)) {
        case 0:
            in.quantity = std::max<std::int64_t>(1, near_edge(g, c.min_order_quantity->value()));
            break;
        case 1:
            in.quantity = std::max<std::int64_t>(1, near_edge(g, c.max_order_quantity->value()));
            break;
        default:
            in.quantity = g.pick(std::array<std::int64_t, 3>{1, i64_max - 1, i64_max});
            break;
        }
        break;
    case 20:  // Not a lot multiple.
        if (in.quantity < i64_max) {
            in.quantity += 1;
        }
        break;
    case 21: {  // Notional at the limit or one unit over.
        const std::int64_t price = in.type == d::OrderType::LIMIT && in.limit ? in.limit->units()
                                   : in.market_price ? in.market_price->units()
                                                     : 0;
        if (price > 0) {
            const std::int64_t q = c.max_order_notional->units() / price;
            in.quantity = std::max<std::int64_t>(1, q < i64_max ? q + g.between(0, 1) : q);
        }
        break;
    }
    case 22:
        in.open_orders = g.chance(1, 5) ? u32_max
                                        : static_cast<std::uint32_t>(std::max<std::int64_t>(
                                              0, near_edge(g, *c.max_open_orders)));
        break;
    case 23:
        x.rate_fill = std::max<std::int64_t>(0, near_edge(g, *c.max_orders_per_window));
        break;
    case 24: {  // Worst-case position at the limit or one over.
        const std::int64_t cap = c.max_position->value();
        const std::int64_t target = near_edge(g, cap);
        if (in.side == d::Side::BUY) {
            const auto net = d::detail::checked_sub(target, in.working_buy);
            const auto net2 = net ? d::detail::checked_sub(*net, in.quantity) : std::nullopt;
            in.net_position = net2 ? *net2 : i64_min;
        } else {
            const auto net = d::detail::checked_add(-target, in.working_sell);
            const auto net2 = net ? d::detail::checked_add(*net, in.quantity) : std::nullopt;
            in.net_position = net2 ? *net2 : i64_max;
        }
        break;
    }
    case 25:  // Negative working quantity (INV-03).
        (g.chance(1, 2) ? in.working_buy : in.working_sell) = g.chance(1, 2) ? -1 : i64_min;
        break;
    case 26:
        in.position_instrument = other_instrument;
        break;
    case 27: {  // Gross exposure at the limit, over it, or negative.
        const std::int64_t order =
            in.type == d::OrderType::LIMIT && in.limit && in.limit->units() > 0
                ? d::detail::checked_mul(in.limit->units(), in.quantity).value_or(i64_max)
                : notional_estimate(in, bps);
        const auto room = d::detail::checked_sub(c.max_gross_exposure->units(), order);
        in.gross = d::Money::from_units(
            g.chance(1, 4) ? g.pick(std::array<std::int64_t, 3>{-1, i64_min, i64_max})
                           : near_edge(g, room ? *room : 0));
        break;
    }
    case 28: {  // Net exposure at the limit or over it.
        const std::int64_t cap = c.max_net_exposure->units();
        in.net_exposure = d::Money::from_units(
            g.chance(1, 4) ? g.pick(int64_extremes)
                           : (g.chance(1, 2) ? near_edge(g, cap) : near_edge(g, -cap)));
        break;
    }
    case 29:
        in.daily_loss = d::Money::from_units(
            g.chance(1, 4) ? g.pick(std::array<std::int64_t, 3>{-1, i64_min, i64_max})
                           : near_edge(g, c.max_daily_loss->units()));
        break;
    case 30:
        in.drawdown = d::Money::from_units(
            g.chance(1, 4) ? g.pick(std::array<std::int64_t, 3>{-1, i64_min, i64_max})
                           : near_edge(g, c.max_drawdown->units()));
        break;
    case 31: {  // A reducing order during a loss breach (INV-10 policy).
        in.daily_loss = d::Money::from_units(near_edge(g, c.max_daily_loss->units()));
        const std::int64_t extra = g.between(0, 3);
        const auto reach = d::detail::checked_add(in.quantity, extra);
        const std::int64_t net = reach ? *reach : i64_max;
        if (in.side == d::Side::BUY) {
            in.net_position = -net;
            in.working_buy = 0;
        } else {
            in.net_position = net;
            in.working_sell = 0;
        }
        break;
    }
    case 32:
        in.margin.reset();
        break;
    case 33:  // Available margin at required + buffer, or one unit short.
        if (in.margin) {
            const auto need =
                d::detail::checked_add(in.margin->required.units(), c.min_margin_buffer->units());
            in.margin->available = d::Money::from_units(need ? near_edge(g, *need) : i64_max);
        }
        break;
    case 34:  // Negative margin values (INV-03).
        if (in.margin) {
            (g.chance(1, 2) ? in.margin->available : in.margin->required) =
                d::Money::from_units(g.chance(1, 2) ? -1 : i64_min);
        }
        break;
    default:  // One field at an int64 extreme.
        switch (g.below(9)) {
        case 0:
            in.quantity = g.chance(1, 2) ? i64_max : 1;
            break;
        case 1:
            in.net_position = g.pick(int64_extremes);
            break;
        case 2:
            in.working_buy = g.pick(int64_extremes);
            break;
        case 3:
            in.working_sell = g.pick(int64_extremes);
            break;
        case 4:
            in.market_age = d::Duration{g.chance(1, 2) ? i64_max : 0};
            break;
        case 5:
            in.market_as_of = d::Timestamp{g.pick(int64_extremes)};
            break;
        case 6:
            if (in.margin) {
                in.margin->available = d::Money::from_units(g.pick(int64_extremes));
            }
            break;
        case 7:
            if (in.market_price) {
                in.market_price = d::Price::from_units(g.chance(1, 2) ? i64_max : 1);
                place_limit(g, in, bps);
            }
            break;
        default:
            x.far_future = true;
            break;
        }
        break;
    }
}

// ---------------------------------------------------------------------------
// Evaluation
// ---------------------------------------------------------------------------

d::ContractHeader header_at(std::uint64_t n, d::Timestamp at)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{900}, d::SequenceNumber{n}, at)
        .value();
}

struct Evaluated {
    d::OrderIntent intent;
    r::RiskEvaluationResult result;
};

// Builds the contracts (all valid by construction) and evaluates once.
std::optional<Evaluated> evaluate(Env& env, const Input& in)
{
    const d::Timestamp now = env.clock.peek();
    const auto terms =
        d::OrderTerms::create(in.instrument, in.strategy, in.side, d::Quantity{in.quantity},
                              in.type, in.limit, d::TimeInForce::DAY);
    const auto market =
        d::MarketState::create(header_at(2, now), in.market_instrument, in.market_price,
                               in.market_as_of, in.market_age, in.validity);
    const auto position = d::PositionSnapshot::create(
        header_at(3, now), in.position_instrument, d::PositionSource::INTERNAL,
        d::Quantity{in.net_position}, 0u, d::Money::from_units(0), d::Money::from_units(0), now);
    check(terms.has_value() && market.has_value() && position.has_value(),
          "generated contracts are valid");
    if (!terms.has_value() || !market.has_value() || !position.has_value()) {
        return std::nullopt;
    }
    const auto intent =
        d::OrderIntent::create(header_at(1, now), d::IntentId{in.intent_id}, terms.value());
    check(intent.has_value(), "generated intent is valid");
    if (!intent.has_value()) {
        return std::nullopt;
    }
    const r::RiskInputs inputs{
        .intent = intent.value(),
        .market = market.value(),
        .position = position.value(),
        .working_buy_quantity = d::Quantity{in.working_buy},
        .working_sell_quantity = d::Quantity{in.working_sell},
        .open_order_count = in.open_orders,
        .unresolved_order_count = in.unresolved,
        .live_client_order_ids = std::span<const d::OrderId>{in.live_ids},
        .gross_exposure = in.gross,
        .net_exposure = in.net_exposure,
        .daily_loss = in.daily_loss,
        .drawdown = in.drawdown,
        .margin = in.margin,
        .kill_switch_active = in.kill,
        .kill_switch_epoch = d::KillSwitchEpoch{1},
        .execution_health = in.health,
        .time_health = in.time,
    };
    return Evaluated{intent.value(), env.engine.evaluate_order(inputs, in.state)};
}

bool same_result(const r::RiskEvaluationResult& x, const r::RiskEvaluationResult& y)
{
    return x.status == y.status && x.decision == y.decision && x.request == y.request &&
           x.journaled == y.journaled && x.fail_closed == y.fail_closed &&
           x.journal_failure == y.journal_failure;
}

// ---------------------------------------------------------------------------
// Oracle
// ---------------------------------------------------------------------------

// What RMS has observably done so far in one case.
struct History {
    std::set<std::uint64_t> decided;   // Intent IDs that received a decision.
    std::set<std::uint64_t> approved;  // Intent IDs approved.
    std::set<std::uint64_t> issued;    // Client order IDs of issued requests.
    std::vector<d::Timestamp> approvals;
    std::optional<d::Timestamp> last_reading;
    std::vector<d::ExecutionRequest> requests;
    std::uint64_t journaled = 0;
    // TPLAT-067: the last record's time, and the CLOCK_REGRESSION records the
    // journal wrote for decisions earlier than it.
    std::optional<d::Timestamp> last_record_time;
    std::uint64_t regressions = 0;
    std::optional<std::size_t> durable_bytes;  // Journal length before the first fault.
    std::vector<std::uint64_t> intents;        // Every intent ID used.
};

// What the documents require of one evaluation.
struct Verdict {
    std::array<bool, code_count> codes{};  // Codes that must be recorded.
    bool must_reject = false;
    std::array<bool, 20> invariants{};

    void require(Code code, int invariant)
    {
        codes[idx(code)] = true;
        must_reject = true;
        invariants[static_cast<std::size_t>(invariant)] = true;
    }
    void forbid(int invariant)
    {
        must_reject = true;
        invariants[static_cast<std::size_t>(invariant)] = true;
    }
};

std::string describe(const Verdict& v)
{
    std::string s = "codes:";
    for (const Code code : doc_order) {
        if (v.codes[idx(code)]) {
            s += " ";
            s += d::to_string(code);
        }
    }
    s += "; invariants:";
    for (std::size_t i = 1; i < v.invariants.size(); ++i) {
        if (v.invariants[i]) {
            s += " INV-" + std::to_string(i);
        }
    }
    return s;
}

// The documents' judgement of one evaluation at clock reading `now`.
Verdict judge(const Setup& s, const Input& in, d::Timestamp now, const History& h,
              bool journal_halted)
{
    Verdict v;
    const bool trading = operating(in.state);

    // 1. Trading state (taxonomy RMS_TRADING_DISABLED lists the states; REPLAY
    // is not listed, but no mode other than PAPER/SHADOW can be allow-listed:
    // INV-05), kill switch, audit, time, config, reconciliation.
    switch (in.state) {
    case State::BOOT:
    case State::SELF_TEST:
    case State::DATA_WARMUP:
    case State::HALTED:
    case State::RECONCILING:
    case State::DISABLED:
        v.require(Code::RMS_TRADING_DISABLED, 16);
        break;
    case State::REPLAY:
        v.forbid(5);
        break;
    case State::PAPER:
    case State::SHADOW:
        break;
    }
    if (in.kill) {
        v.require(Code::RMS_KILL_SWITCH, 13);
    }
    if (journal_halted) {
        v.require(Code::RMS_AUDIT_UNAVAILABLE, 14);
    }
    const bool regressed = h.last_reading && now < *h.last_reading;
    if (in.time != d::TimeHealth::RELIABLE || regressed) {
        v.require(Code::RMS_TIME_UNRELIABLE, 18);
    }
    if (!s.config_ok) {
        v.require(Code::RMS_CONFIG_INVALID, 4);
    }
    // INV-16 and the taxonomy trigger "unknown order state ... or post-restart".
    if (in.unresolved > 0u || in.state == State::BOOT || in.state == State::SELF_TEST ||
        in.state == State::DATA_WARMUP || in.state == State::RECONCILING) {
        v.require(Code::RMS_RECONCILIATION_REQUIRED, 16);
    }
    // 2. Execution health.
    if (in.health != r::ExecutionHealth::HEALTHY) {
        v.require(Code::RMS_EXECUTION_DEGRADED, 17);
    }
    // 3. Duplicates ("idempotency key already seen").
    if (h.decided.count(in.intent_id) != 0u) {
        v.require(Code::RMS_DUPLICATE_INTENT, 12);
    }
    if (!s.config_ok) {
        return v;  // No limits to judge against.
    }
    const r::RiskConfig& c = s.config;

    // 3. Allow-lists (INV-05).
    if (!contains(*c.allowed_instruments, in.instrument) ||
        !contains(*c.allowed_strategies, in.strategy) ||
        !contains(*c.allowed_order_types, in.type) ||
        (trading && !contains(*c.allowed_modes, in.state))) {
        v.require(Code::RMS_INSTRUMENT_DENIED, 5);
    }

    // 4. Market validity and freshness (INV-06), price bounds (INV-07).
    const d::Price zero_price = d::Price::from_units(0);
    const bool snapshot_ok = in.market_instrument == in.instrument && in.validity.all_valid() &&
                             in.market_price && *in.market_price > zero_price;
    if (!snapshot_ok) {
        v.require(Code::RMS_MARKET_INVALID, 6);
    }
    if (in.market_instrument != in.instrument) {
        v.forbid(3);
    }
    if (now < in.market_as_of) {
        v.forbid(3);  // Data from after the clock reading: no code is named.
    } else {
        const auto since = d::detail::checked_sub(now.nanoseconds_since_epoch(),
                                                  in.market_as_of.nanoseconds_since_epoch());
        const auto age =
            since ? d::detail::checked_add(in.market_age.nanoseconds(), *since) : std::nullopt;
        if (!age || *age > c.max_market_data_age->nanoseconds()) {
            v.require(Code::RMS_MARKET_STALE, 6);
        }
    }
    const std::optional<std::int64_t> reference =
        snapshot_ok ? std::optional<std::int64_t>{in.market_price->units()} : std::nullopt;
    const std::uint32_t bps = *c.max_price_deviation_bps;
    if (!reference) {
        v.require(Code::RMS_PRICE_BAND, 7);  // "no reference"
    }
    const bool limit_order = in.type == d::OrderType::LIMIT;
    const std::int64_t limit_units = limit_order && in.limit ? in.limit->units() : 0;
    if (limit_order && limit_units <= 0) {
        v.forbid(7);  // A non-positive limit price is not an acceptable price.
    }
    if (limit_order && limit_units > 0 && reference) {
        const std::uint64_t diff = magnitude(limit_units - *reference);  // Both positive.
        if (mul_u64(diff, 10'000u) > mul_u64(static_cast<std::uint64_t>(*reference), bps)) {
            v.require(Code::RMS_PRICE_BAND, 7);
        }
    }

    // 5. Size, notional, open orders, rate (INV-08).
    const std::int64_t qty = in.quantity;
    if (qty < c.min_order_quantity->value() || qty > c.max_order_quantity->value() ||
        qty % c.lot_size->value() != 0) {
        v.require(Code::RMS_ORDER_SIZE, 8);
    }
    // Notional: exact for a LIMIT order; for a MARKET order the reference
    // price gives a lower bound (the valuation price is not specified).
    std::optional<std::int64_t> notional;  // Missing: beyond every limit.
    bool notional_known = false;
    if (limit_order && limit_units > 0) {
        notional = d::detail::checked_mul(limit_units, qty);
        notional_known = true;
    } else if (!limit_order && reference) {
        notional = d::detail::checked_mul(*reference, qty);
        notional_known = true;
    }
    if (notional_known && (!notional || *notional > c.max_order_notional->units())) {
        v.require(Code::RMS_NOTIONAL_LIMIT, 8);
    }
    if (in.open_orders >= *c.max_open_orders) {
        v.require(Code::RMS_OPEN_ORDER_LIMIT, 8);
    }
    if (!regressed) {
        const std::int64_t window = c.order_rate_window->nanoseconds();
        std::int64_t in_window = 0;
        for (const d::Timestamp t : h.approvals) {
            const auto age =
                d::detail::checked_sub(now.nanoseconds_since_epoch(), t.nanoseconds_since_epoch());
            if (age && *age >= 0 && *age < window) {
                ++in_window;  // t in (now - window, now]
            }
        }
        if (in_window >= static_cast<std::int64_t>(*c.max_orders_per_window)) {
            v.require(Code::RMS_ORDER_RATE, 8);
        }
    }

    // 6. Position and exposure (INV-09): worst case with every working order
    // and this order filled.
    const bool buy = in.side == d::Side::BUY;
    const bool position_consistent =
        in.position_instrument == in.instrument && in.working_buy >= 0 && in.working_sell >= 0;
    if (!position_consistent) {
        v.forbid(3);
    } else {
        const auto longest = add3(in.net_position, in.working_buy, buy ? qty : 0);
        const auto shortest = add3(in.net_position, -in.working_sell, buy ? 0 : -qty);
        if (!within(longest, c.max_position->value()) ||
            !within(shortest, c.max_position->value())) {
            v.require(Code::RMS_POSITION_LIMIT, 9);
        }
    }
    if (in.gross.units() < 0) {
        v.forbid(3);
    } else if (notional_known) {
        const auto gross_after =
            notional ? d::detail::checked_add(in.gross.units(), *notional) : std::nullopt;
        if (!gross_after || *gross_after > c.max_gross_exposure->units()) {
            v.require(Code::RMS_EXPOSURE_LIMIT, 9);
        }
    }
    if (notional_known && notional) {
        const std::int64_t cap = c.max_net_exposure->units();
        const auto after = buy ? d::detail::checked_add(in.net_exposure.units(), *notional)
                               : d::detail::checked_sub(in.net_exposure.units(), *notional);
        if (limit_order) {
            if (!within(after, cap)) {
                v.require(Code::RMS_EXPOSURE_LIMIT, 9);
            }
        } else if (buy ? (!after || *after > cap) : (!after || *after < -cap)) {
            // A larger valuation only moves further in the same direction.
            v.require(Code::RMS_EXPOSURE_LIMIT, 9);
        }
    }

    // Loss and drawdown (INV-10). Risk-reducing, read as widely as possible:
    // opposite to the position and no larger than it.
    const bool reducing =
        in.position_instrument == in.instrument &&
        (buy ? in.net_position < 0 && static_cast<std::uint64_t>(qty) <= magnitude(in.net_position)
             : in.net_position > 0 && qty <= in.net_position);
    const bool reduce_allowed =
        *c.loss_breach_policy == r::LossBreachPolicy::REDUCE_ONLY && reducing;
    if (in.daily_loss.units() < 0 || in.drawdown.units() < 0) {
        v.forbid(3);
    }
    if (in.daily_loss >= *c.max_daily_loss && !reduce_allowed) {
        v.require(Code::RMS_DAILY_LOSS, 10);
    }
    if (in.drawdown >= *c.max_drawdown && !reduce_allowed) {
        v.require(Code::RMS_DRAWDOWN, 10);
    }

    // Margin (INV-11): unknown rejects; required + buffer <= available.
    if (!in.margin) {
        v.require(Code::RMS_MARGIN, 11);
    } else if (in.margin->available.units() < 0 || in.margin->required.units() < 0) {
        v.forbid(3);
    } else {
        const auto need =
            d::detail::checked_add(in.margin->required.units(), c.min_margin_buffer->units());
        if (!need || *need > in.margin->available.units()) {
            v.require(Code::RMS_MARGIN, 11);
        }
    }
    return v;
}

std::vector<Code> codes_of(const d::RiskDecision& dec)
{
    std::vector<Code> codes;
    if (dec.primary_code()) {
        codes.push_back(*dec.primary_code());
        codes.insert(codes.end(), dec.secondary_codes().begin(), dec.secondary_codes().end());
    }
    return codes;
}

bool has(const std::vector<Code>& codes, Code code)
{
    return std::find(codes.begin(), codes.end(), code) != codes.end();
}

// One evaluation as run, and what the judge needs about it.
struct Probe {
    const Setup& setup;
    const Input& in;
    d::Timestamp now;
    std::uint64_t records_before;
    bool fault_injected;
};

// Checks one result against the verdict and the documented result contract,
// then records it in the history.
void verify(const Verdict& v, const Probe& p, const Evaluated& ev, const Env& env, History& h)
{
    const r::RiskEvaluationResult& res = ev.result;
    const Setup& s = p.setup;
    ++g_stats.evaluations;
    // A decision earlier than the last record is stored after a
    // CLOCK_REGRESSION record (TPLAT-067): two records, not one.
    const bool backward = h.last_record_time && p.now < *h.last_record_time;
    const std::uint64_t appended = backward ? 2u : 1u;
    if (res.status == Status::INTERNAL_FAILURE) {
        ++g_stats.internal_failure;
        check(s.exhaustion_possible, "INTERNAL_FAILURE only when an ID counter can run out");
        check(!res.request, "INV-01: no request without a decision");
        check(env.journal.head().record_count == p.records_before,
              "INTERNAL_FAILURE journals nothing");
        return;
    }
    check(res.decision.has_value(), "a decision is formed");
    if (!res.decision) {
        return;
    }
    const d::RiskDecision& dec = *res.decision;
    const std::vector<Code> codes = codes_of(dec);

    // Section 3: codes in document order, each once; every failing code recorded.
    bool ordered = true;
    for (std::size_t i = 1; i < codes.size(); ++i) {
        ordered = ordered && doc_rank[idx(codes[i - 1])] < doc_rank[idx(codes[i])];
    }
    check(ordered, "section 3: recorded codes in document order, each once");
    for (const Code code : doc_order) {
        if (v.codes[idx(code)]) {
            check_lazy(has(codes, code), [&] {
                return "section 3: required code " + std::string{d::to_string(code)} +
                       " recorded (" + describe(v) + ")";
            });
        }
    }
    check(dec.intent_id() == ev.intent.intent_id() && dec.terms() == ev.intent.terms(),
          "decision carries the intent's ID and terms");
    check(dec.decided_at() == p.now, "decision time is the clock reading");
    // INV-04: every decision records the approved config, unless the config
    // itself is invalid.
    if (s.config_ok) {
        check(dec.config() == std::optional<d::ConfigRecord>{s.approved},
              "INV-04: decision records the approved version and checksum");
    } else {
        check(!dec.config().has_value(), "INV-04: no config record when the config is refused");
    }
    if (p.fault_injected) {
        check(res.status == Status::AUDIT_UNAVAILABLE,
              "INV-14: a journal fault yields AUDIT_UNAVAILABLE");
    }

    switch (res.status) {
    case Status::APPROVED: {
        ++g_stats.approved;
        // The board's exit criterion: no approval violates an invariant.
        check_lazy(!v.must_reject,
                   [&] { return "approval violates an invariant (" + describe(v) + ")"; });
        check(dec.is_approved() && codes.empty(), "APPROVED decision has no codes");
        check(res.journaled && !res.journal_failure, "INV-14: approval journaled before release");
        check(!res.fail_closed.has_value(), "approval raises no fail-closed trigger");
        check(env.journal.head().record_count == p.records_before + appended,
              "INV-14: exactly one decision record appended");
        check(h.approved.count(p.in.intent_id) == 0u, "INV-12: intent never approved twice");
        const auto expiry =
            s.config.decision_ttl ? p.now.checked_add(*s.config.decision_ttl) : std::nullopt;
        check(expiry && dec.expires_at() == *expiry && dec.expires_at() > p.now,
              "approval expires at decision time + decision_ttl");
        check(res.request.has_value(), "INV-01: approval issues a request");
        if (res.request) {
            const d::ExecutionRequest& req = *res.request;
            check(req.decision_id() == dec.decision_id() && req.intent_id() == dec.intent_id() &&
                      req.terms() == ev.intent.terms() && req.config() == s.approved &&
                      req.expires_at() == dec.expires_at(),
                  "INV-01: request copies the approved decision");
            check(req.client_order_id().value() != 0u, "request has a client order ID");
            check(!contains(p.in.live_ids, req.client_order_id()),
                  "RMS_DUPLICATE_ORDER: client order ID not live");
            check(h.issued.count(req.client_order_id().value()) == 0u,
                  "client order ID never reused");
            h.issued.insert(req.client_order_id().value());
            h.requests.push_back(req);
        }
        h.approved.insert(p.in.intent_id);
        h.approvals.push_back(p.now);
        break;
    }
    case Status::REJECTED: {
        ++g_stats.rejected;
        check(!dec.is_approved() && dec.primary_code().has_value(),
              "REJECTED decision has a primary code");
        check(!res.request.has_value(), "INV-01: no request for a rejection");
        check(res.journaled && !res.journal_failure, "rejection journaled");
        check(env.journal.head().record_count == p.records_before + appended,
              "rejection: exactly one decision record appended");
        check(dec.expires_at() == dec.decided_at(), "a rejection authorizes nothing");
        if (operating(p.in.state)) {
            if (has(codes, Code::RMS_CONFIG_INVALID)) {
                check(res.fail_closed == d::FailClosedCause::CONFIG_MISMATCH,
                      "RMS_CONFIG_INVALID disables (taxonomy: Reject; DISABLE)");
            } else if (has(codes, Code::RMS_EXECUTION_DEGRADED) ||
                       has(codes, Code::RMS_TIME_UNRELIABLE)) {
                check(res.fail_closed.has_value(),
                      "taxonomy Reject; HALT: a trading-state trigger is raised");
            }
        } else {
            check(!res.fail_closed.has_value(),
                  "no fail-closed trigger outside PAPER/SHADOW (risk_engine.hpp)");
        }
        break;
    }
    case Status::AUDIT_UNAVAILABLE:
        ++g_stats.audit_unavailable;
        check(!dec.is_approved() && has(codes, Code::RMS_AUDIT_UNAVAILABLE),
              "INV-14: journal failure rejects with RMS_AUDIT_UNAVAILABLE");
        check(!res.request.has_value(), "INV-14: nothing released on journal failure");
        check(!res.journaled && res.journal_failure.has_value(), "journal failure reported");
        check(res.fail_closed == d::FailClosedCause::JOURNAL_WRITE_FAILURE,
              "INV-14: journal failure halts (JOURNAL_WRITE_FAILURE)");
        check(env.journal.halted(), "journal halted after a failure");
        check(env.journal.head().record_count == p.records_before,
              "nothing durable after a journal failure");
        break;
    case Status::INTERNAL_FAILURE:
        break;
    }

    // Coverage.
    for (const Code code : codes) {
        g_recorded[idx(code)] = true;
    }
    if (dec.primary_code()) {
        g_primary[idx(*dec.primary_code())] = true;
    }
    if (res.status != Status::APPROVED) {
        for (std::size_t i = 0; i < v.invariants.size(); ++i) {
            g_invariant[i] = g_invariant[i] || v.invariants[i];
        }
    }

    h.decided.insert(p.in.intent_id);
    if (!h.last_reading || p.now > *h.last_reading) {
        h.last_reading = p.now;
    }
    if (res.journaled) {
        ++h.journaled;
        if (backward) {
            ++h.regressions;
        } else {
            h.last_record_time = p.now;
        }
    }
}

// Runs one evaluation on both engines at time `at`, judges it, and records it.
// Returns the main engine's result.
std::optional<Evaluated> step(Twin& t, const Setup& s, History& h, const Input& in, d::Timestamp at,
                              std::optional<a::MemoryFault> fault)
{
    Env& env = *t.main_env;
    for (Env* e : {t.main_env.get(), t.twin_env.get()}) {
        e->clock.set_time(at);
        if (fault) {
            e->journal.fail_next_append(*fault);
        }
    }
    if (fault && !h.durable_bytes) {
        h.durable_bytes = env.journal.bytes().size();
    }
    const Verdict v = judge(s, in, at, h, env.journal.halted());
    const std::uint64_t before = env.journal.head().record_count;
    const std::optional<Evaluated> ev = evaluate(env, in);
    const std::optional<Evaluated> twin = evaluate(*t.twin_env, in);
    h.intents.push_back(in.intent_id);
    if (!ev || !twin) {
        return ev;
    }
    check(same_result(ev->result, twin->result), "INV-02: identical inputs give identical results");
    const Probe p{s, in, at, before, fault.has_value()};
    verify(v, p, *ev, env, h);
    return ev;
}

// After a case: the journal verifies up to the first fault, holds one record
// per journaled decision, and every request has exactly one APPROVED record
// with its client order ID (INV-01, INV-14); both engines wrote the same bytes.
void verify_journal_contents(const Twin& t, const History& h)
{
    const Env& env = *t.main_env;
    check(env.journal.bytes() == t.twin_env->journal.bytes(),
          "INV-02: identical inputs give identical journals");
    g_invariant[2] = true;
    const std::vector<std::uint8_t>& bytes = env.journal.bytes();
    const std::size_t length = h.durable_bytes.value_or(bytes.size());
    const auto records = a::verify_journal(std::span<const std::uint8_t>{bytes.data(), length});
    check(records.has_value(), "journal verifies up to the first injected fault");
    if (!records.has_value()) {
        return;
    }
    check(records.value().size() == h.journaled + h.regressions,
          "one record per journaled decision, plus one per backward clock step");
    const auto order = a::check_time_order(records.value());
    check(order.has_value() && order.value().backward_steps == 0u &&
              order.value().clock_regressions == h.regressions,
          "TPLAT-067: record times never decrease; every backward step is evidenced");
    std::map<std::uint64_t, std::vector<a::RiskDecisionRecord>> by_decision;
    for (const a::JournalRecord& rec : records.value()) {
        if (rec.type == d::AuditEventType::CLOCK_REGRESSION) {
            continue;
        }
        check(rec.type == d::AuditEventType::RISK_DECISION, "RMS journals RISK_DECISION records");
        const auto decoded = a::decode_risk_decision(std::span<const std::uint8_t>{rec.payload});
        check(decoded.has_value(), "RISK_DECISION payload decodes");
        if (decoded.has_value()) {
            by_decision[decoded.value().decision_id.value()].push_back(decoded.value());
        }
    }
    for (const d::ExecutionRequest& req : h.requests) {
        const auto it = by_decision.find(req.decision_id().value());
        const bool one = it != by_decision.end() && it->second.size() == 1u;
        check(one, "INV-01: each request has exactly one journaled decision");
        if (one) {
            const a::RiskDecisionRecord& rec = it->second.front();
            check(rec.type == d::RiskDecisionType::APPROVED &&
                      rec.client_order_id == std::optional<d::OrderId>{req.client_order_id()} &&
                      rec.intent_id == req.intent_id() &&
                      rec.config == std::optional{req.config()} &&
                      rec.expires_at == req.expires_at(),
                  "INV-01/INV-14: the journaled decision is the APPROVED one the request carries");
        }
    }
    std::size_t approved_records = 0;
    for (const auto& entry : by_decision) {
        for (const a::RiskDecisionRecord& rec : entry.second) {
            approved_records += rec.type == d::RiskDecisionType::APPROVED ? 1u : 0u;
        }
    }
    check(approved_records == h.requests.size(),
          "every durable APPROVED decision released exactly one request");
    if (!h.requests.empty()) {
        g_invariant[1] = true;
    }
}

d::Timestamp random_start(SplitMix64& g, bool far_future)
{
    if (far_future) {
        return d::Timestamp{i64_max - g.between(0, 10 * ns_per_s)};
    }
    return d::Timestamp{base_time + g.between(0, 86'400 * ns_per_s)};
}

// ---------------------------------------------------------------------------
// Suite 1: single evaluations (baseline plus 0-3 perturbations)
// ---------------------------------------------------------------------------

void single_case(std::uint64_t seed)
{
    SplitMix64 g{seed};
    Extras x;
    const d::Timestamp start = random_start(g, false);
    const Setup s = random_setup(g, start);
    // Inputs are generated from a valid config; an invalid one is judged on
    // inputs shaped by a fresh valid config.
    const r::RiskConfig shape = s.config_ok ? s.config : random_config(g, start, false);

    Twin t{s, start};
    check(s.config_ok == !t.main_env->engine.config_error().has_value(),
          "INV-04: engine and documents agree on config validity");
    History h;
    std::uint64_t next_id = 1 + g.below(1'000);

    Input in = baseline(g, shape, start, 0);
    const int perturbations = static_cast<int>(g.below(4));
    for (int i = 0; i < perturbations; ++i) {
        perturb(g, in, shape, start, x);
    }

    // Earlier evaluations, needed by the rate, duplicate, and clock checks.
    std::int64_t warm = x.rate_fill ? *x.rate_fill : (g.chance(1, 4) ? g.between(1, 3) : 0);
    if ((x.duplicate_intent || x.clock_back) && warm == 0) {
        warm = 1;
    }
    d::Timestamp at = start;
    for (std::int64_t i = 0; i < warm; ++i) {
        g_step = static_cast<int>(i);
        const Input w = baseline(g, shape, at, next_id++);
        step(t, s, h, w, at, std::nullopt);
        const auto later = at.checked_add(d::Duration{1});
        at = later ? *later : at;
    }

    // The target evaluation, just inside or at the edge of the rate window.
    g_step = static_cast<int>(warm);
    d::Timestamp now = at;
    if (x.rate_fill && warm > 0) {
        const std::int64_t window = shape.order_rate_window->nanoseconds();
        const auto edge = start.checked_add(d::Duration{near_edge(g, window)});
        now = edge && *edge >= at ? *edge : at;
    }
    if (x.clock_back && h.last_reading) {
        const auto back = h.last_reading->checked_add(d::Duration{-g.between(1, 1'000)});
        now = back ? *back : now;
    }
    if (x.far_future) {
        now = d::Timestamp{i64_max - g.between(0, 1'000)};
    }
    in.intent_id = next_id++;
    if (x.duplicate_intent && !h.intents.empty()) {
        in.intent_id = h.intents[static_cast<std::size_t>(g.below(h.intents.size()))];
    }
    if (x.live_candidate) {
        // The next client order ID (EngineIdentity: counters move forward).
        const std::uint64_t first = s.identity.first_client_order_id.value();
        if (first <= u64_max - h.issued.size()) {
            in.live_ids.push_back(d::OrderId{first + h.issued.size()});
        }
    }
    // Market data relative to the target time.
    if (!x.far_future && in.market_as_of <= start) {
        const auto shift = now.checked_since(start);
        if (shift) {
            const auto moved = in.market_as_of.checked_add(*shift);
            in.market_as_of = moved ? *moved : in.market_as_of;
        }
    }
    step(t, s, h, in, now, x.fault);
    verify_journal_contents(t, h);
}

// ---------------------------------------------------------------------------
// Suite 2: stateful sequences
// ---------------------------------------------------------------------------

struct Working {
    d::OrderId id;
    std::uint64_t instrument;
    d::Side side;
    std::int64_t remaining;
};

// What orchestration would know between evaluations.
struct Book {
    std::map<std::uint64_t, std::int64_t> net;
    std::map<std::uint64_t, std::int64_t> reference;
    std::vector<Working> working;
    d::Money daily_loss = d::Money::from_units(0);
    d::Money drawdown = d::Money::from_units(0);
    bool kill = false;
    r::ExecutionHealth health = r::ExecutionHealth::HEALTHY;
    d::TimeHealth time = d::TimeHealth::RELIABLE;
    State state = State::PAPER;
    std::uint32_t unresolved = 0;
};

std::int64_t saturating_add(std::int64_t x, std::int64_t y)
{
    const auto v = d::detail::checked_add(x, y);
    return v ? *v : (y > 0 ? i64_max : i64_min);
}

std::int64_t saturating_mul(std::int64_t x, std::int64_t y)
{
    const auto v = d::detail::checked_mul(x, y);
    return v ? *v : ((x < 0) != (y < 0) ? i64_min : i64_max);
}

// A new intent from the book: position, working orders, exposure, loss, and
// flags come from the book; terms from the baseline generator.
Input from_book(SplitMix64& g, const r::RiskConfig& c, Book& book, d::Timestamp now,
                std::uint64_t id)
{
    Input in = baseline(g, c, now, id);
    const std::uint64_t instrument = in.instrument.value();
    const auto ref = book.reference.find(instrument);
    if (ref == book.reference.end()) {
        book.reference[instrument] = in.market_price->units();
    } else {
        in.market_price = d::Price::from_units(ref->second);
        place_limit(g, in, *c.max_price_deviation_bps);
    }
    in.net_position = book.net[instrument];
    in.working_buy = 0;
    in.working_sell = 0;
    for (const Working& w : book.working) {
        if (w.instrument == instrument) {
            std::int64_t& side_total = w.side == d::Side::BUY ? in.working_buy : in.working_sell;
            side_total = saturating_add(side_total, w.remaining);
        }
        in.live_ids.push_back(w.id);
    }
    in.open_orders = static_cast<std::uint32_t>(book.working.size());
    std::int64_t gross = 0;
    std::int64_t net = 0;
    for (const auto& [inst, pos] : book.net) {
        const auto r_it = book.reference.find(inst);
        const std::int64_t px = r_it == book.reference.end() ? 1 : r_it->second;
        const std::int64_t size = pos == i64_min ? i64_max : (pos < 0 ? -pos : pos);
        gross = saturating_add(gross, saturating_mul(size, px));
        net = saturating_add(net, saturating_mul(pos, px));
    }
    in.gross = d::Money::from_units(gross);
    in.net_exposure = d::Money::from_units(net);
    in.daily_loss = book.daily_loss;
    in.drawdown = book.drawdown;
    in.kill = book.kill;
    in.health = book.health;
    in.time = book.time;
    in.state = book.state;
    in.unresolved = book.unresolved;
    return in;
}

void sequence_case(std::uint64_t seed)
{
    SplitMix64 g{seed};
    const d::Timestamp start = random_start(g, g.chance(1, 64));
    const Setup s = random_setup(g, start);
    const bool usable = s.config_ok;
    const r::RiskConfig shape = usable ? s.config : random_config(g, start, false);
    Twin t{s, start};
    check(s.config_ok == !t.main_env->engine.config_error().has_value(),
          "INV-04: engine and documents agree on config validity");
    History h;
    Book book;
    book.state = shape.allowed_modes->front();
    ++g_stats.sequences;

    d::Timestamp now = start;
    std::uint64_t next_id = 1 + g.below(1'000);
    bool faulted = false;
    const int steps = 20 + static_cast<int>(g.below(41));
    for (int i = 0; i < steps; ++i) {
        g_step = i;
        ++g_stats.steps;
        // Time: mostly forward; sometimes equal; rarely backward (INV-18).
        const std::uint64_t tick = g.below(40);
        if (tick == 0) {
            const auto back = now.checked_add(d::Duration{-g.between(1, ns_per_s)});
            now = back ? *back : now;
        } else if (tick > 1) {
            const auto fwd = now.checked_add(
                d::Duration{g.between(0, 2 * shape.order_rate_window->nanoseconds())});
            now = fwd ? *fwd : now;
        }
        for (auto& entry : book.reference) {
            const std::int64_t px = entry.second;
            entry.second =
                std::max<std::int64_t>(1, saturating_add(px, g.between(-px / 100, px / 100)));
        }

        const std::uint64_t roll = g.below(100);
        if (roll < 8 && !book.working.empty()) {  // Fill (partial or full).
            const std::size_t k = static_cast<std::size_t>(g.below(book.working.size()));
            Working& w = book.working[k];
            const std::int64_t fill = g.between(1, w.remaining);
            std::int64_t& pos = book.net[w.instrument];
            pos = saturating_add(pos, w.side == d::Side::BUY ? fill : -fill);
            w.remaining -= fill;
            if (w.remaining == 0) {
                book.working.erase(book.working.begin() + static_cast<std::ptrdiff_t>(k));
            }
            const std::int64_t limit = shape.max_daily_loss->units();
            book.daily_loss = d::Money::from_units(std::max<std::int64_t>(
                0, book.daily_loss.units() + g.between(-limit / 10, limit / 5)));
        } else if (roll < 13 && !book.working.empty()) {  // Cancel confirmed.
            book.working.erase(book.working.begin() +
                               static_cast<std::ptrdiff_t>(g.below(book.working.size())));
        } else if (roll < 17) {  // Kill switch flips mid-stream (INV-13).
            book.kill = !book.kill;
        } else if (roll < 21) {  // Trading state changes (INV-16).
            book.state = g.chance(7, 10) ? (*shape.allowed_modes)[static_cast<std::size_t>(
                                               g.below(shape.allowed_modes->size()))]
                                         : g.pick(all_states);
        } else if (roll < 25) {  // Health and time (INV-17, INV-18).
            book.health = g.chance(2, 3) ? r::ExecutionHealth::HEALTHY
                                         : (g.chance(1, 2) ? r::ExecutionHealth::DEGRADED
                                                           : r::ExecutionHealth::DISCONNECTED);
            book.time = g.chance(2, 3) ? d::TimeHealth::RELIABLE : g.pick(unreliable_times);
        } else if (roll < 30) {  // Loss or drawdown near its limit (INV-10).
            if (g.chance(1, 2)) {
                book.daily_loss = d::Money::from_units(
                    g.chance(1, 4)
                        ? 0
                        : std::max<std::int64_t>(0, near_edge(g, shape.max_daily_loss->units())));
            } else {
                book.drawdown = d::Money::from_units(
                    g.chance(1, 4)
                        ? 0
                        : std::max<std::int64_t>(0, near_edge(g, shape.max_drawdown->units())));
            }
        } else if (roll < 33) {  // Unresolved orders appear or clear.
            book.unresolved = g.chance(1, 2) ? 0u : static_cast<std::uint32_t>(g.between(1, 3));
        } else {  // Evaluate an intent.
            Input in = from_book(g, shape, book, now, next_id++);
            Extras x;
            if (g.chance(1, 6)) {
                perturb(g, in, shape, now, x);
            }
            if ((x.duplicate_intent || g.chance(1, 12)) && !h.intents.empty()) {
                in.intent_id = h.intents[static_cast<std::size_t>(g.below(h.intents.size()))];
            }
            if (x.live_candidate || g.chance(1, 25)) {
                const std::uint64_t first = s.identity.first_client_order_id.value();
                if (first <= u64_max - h.issued.size()) {
                    in.live_ids.push_back(d::OrderId{first + h.issued.size()});
                }
            }
            std::optional<a::MemoryFault> fault;
            if (!faulted && (x.fault || g.chance(1, 250))) {
                fault = x.fault ? x.fault : std::optional{g.pick(all_faults)};
                faulted = true;
            }
            const auto ev = step(t, s, h, in, now, fault);
            if (ev && ev->result.status == Status::APPROVED && ev->result.request) {
                book.working.push_back(Working{ev->result.request->client_order_id(),
                                               in.instrument.value(), in.side, in.quantity});
            }
        }
    }
    verify_journal_contents(t, h);
}

// ---------------------------------------------------------------------------
// Suite 3: config text fuzzing (D9)
// ---------------------------------------------------------------------------

std::string hex(const d::Sha256Digest& digest)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t b : digest.bytes()) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0x0Fu]);
    }
    return out;
}

// `YYYY-MM-DDTHH:MM:SSZ` for a whole-second timestamp (civil-from-days).
std::string utc_text(d::Timestamp t)
{
    const std::int64_t secs = floor_div(t.nanoseconds_since_epoch(), ns_per_s);
    const std::int64_t days = floor_div(secs, 86'400);
    const std::int64_t tod = secs - days * 86'400;
    const std::int64_t z = days + 719'468;
    const std::int64_t era = floor_div(z, 146'097);
    const std::int64_t doe = z - era * 146'097;
    const std::int64_t yoe = (doe - doe / 1'460 + doe / 36'524 - doe / 146'096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = yoe + era * 400 + (month <= 2 ? 1 : 0);
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04lld-%02lld-%02lldT%02lld:%02lld:%02lldZ",
                  static_cast<long long>(year), static_cast<long long>(month),
                  static_cast<long long>(day), static_cast<long long>(tod / 3'600),
                  static_cast<long long>(tod / 60 % 60), static_cast<long long>(tod % 60));
    return buf;
}

std::string state_text(State s) { return s == State::PAPER ? "PAPER" : "SHADOW"; }

template <typename T, typename F> std::string list_text(const std::vector<T>& items, F f)
{
    std::string out = "[";
    for (std::size_t i = 0; i < items.size(); ++i) {
        out += (i == 0 ? "" : ", ") + f(items[i]);
    }
    return out + "]";
}

using Fields = std::vector<std::pair<std::string, std::string>>;

// The text lines of a complete config, in canonical key order.
Fields fields_of(const r::RiskConfig& c)
{
    const auto ms = [](d::Duration t) { return std::to_string(t.nanoseconds() / ns_per_ms); };
    return Fields{
        {"schema_version", std::to_string(*c.schema_version)},
        {"config_version", std::string{c.version->view()}},
        {"checksum", hex(*c.checksum)},
        {"mode", state_text(*c.mode)},
        {"effective_from", utc_text(*c.effective_from)},
        {"change_record_id", std::string{c.change_record_id->view()}},
        {"allowed_modes", list_text(*c.allowed_modes, state_text)},
        {"allowed_instruments",
         list_text(*c.allowed_instruments,
                   [](d::InstrumentId id) { return std::to_string(id.value()); })},
        {"allowed_strategies",
         list_text(*c.allowed_strategies,
                   [](d::StrategyId id) { return std::to_string(id.value()); })},
        {"allowed_order_types",
         list_text(*c.allowed_order_types,
                   [](d::OrderType t) { return std::string{d::to_string(t)}; })},
        {"max_market_data_age_ms", ms(*c.max_market_data_age)},
        {"max_price_deviation_bps", std::to_string(*c.max_price_deviation_bps)},
        {"min_order_quantity", std::to_string(c.min_order_quantity->value())},
        {"max_order_quantity", std::to_string(c.max_order_quantity->value())},
        {"lot_size", std::to_string(c.lot_size->value())},
        {"max_order_notional", c.max_order_notional->to_string()},
        {"max_open_orders", std::to_string(*c.max_open_orders)},
        {"max_orders_per_window", std::to_string(*c.max_orders_per_window)},
        {"order_rate_window_ms", ms(*c.order_rate_window)},
        {"max_position", std::to_string(c.max_position->value())},
        {"max_gross_exposure", c.max_gross_exposure->to_string()},
        {"max_net_exposure", c.max_net_exposure->to_string()},
        {"max_daily_loss", c.max_daily_loss->to_string()},
        {"max_drawdown", c.max_drawdown->to_string()},
        {"loss_breach_policy", std::string{r::to_string(*c.loss_breach_policy)}},
        {"min_margin_buffer", c.min_margin_buffer->to_string()},
        {"decision_ttl_ms", ms(*c.decision_ttl)},
    };
}

// Text of the fields in a random order, with comments and blank lines.
std::string render(SplitMix64& g, Fields fields)
{
    for (std::size_t i = fields.size(); i > 1; --i) {
        if (g.chance(1, 3)) {
            std::swap(fields[i - 1], fields[static_cast<std::size_t>(g.below(i))]);
        }
    }
    std::string text = "# Synthetic property-test config; placeholder values only.\n";
    for (const auto& [key, value] : fields) {
        if (g.chance(1, 10)) {
            text += g.chance(1, 2) ? "\n" : "# note\n";
        }
        text += key + " = " + value + "\n";
    }
    return text;
}

Fields with(Fields fields, std::string_view key, const std::string& value)
{
    for (auto& [k, v] : fields) {
        if (k == key) {
            v = value;
        }
    }
    return fields;
}

// A decimal value plus one unit (digits only, or Money text).
std::string plus_one(const std::string& value)
{
    if (value.find('.') != std::string::npos) {
        const auto m = d::Money::parse(value);
        const auto next = m ? m->checked_add(d::Money::from_units(1)) : std::nullopt;
        return next ? next->to_string() : value;
    }
    return std::to_string(std::stoull(value) + 1u);
}

r::ApprovalIdentity who(std::string_view name) { return *r::ApprovalIdentity::create(name); }

using Loaded = r::ConfigResult<r::LoadedRiskConfig>;

void expect_refused(const Loaded& res, LoadError error, std::optional<Key> key,
                    std::string_view what)
{
    ++g_stats.parses;
    if (res.has_value()) {
        check(false, std::string{what} + ": refused");
        return;
    }
    ++g_stats.load_errors[static_cast<std::size_t>(res.failure().error)];
    check_lazy(res.failure().error == error, [&] {
        return std::string{what} + ": expected " + std::string{r::to_string(error)} + ", got " +
               std::string{r::to_string(res.failure().error)};
    });
    if (key) {
        check_lazy(res.failure().key == key,
                   [&] { return std::string{what} + ": failure names the key"; });
    }
}

std::vector<std::string> split_lines(const std::string& text)
{
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            lines.push_back(text.substr(start));
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

std::string join_lines(const std::vector<std::string>& lines)
{
    std::string text;
    for (const std::string& line : lines) {
        text += line + "\n";
    }
    return text;
}

void config_case(std::uint64_t seed)
{
    SplitMix64 g{seed};
    const d::Timestamp start = random_start(g, false);
    const r::RiskConfig c = random_config(g, start, true);

    // Checksum: the documented encoding equals the engine's, also with fields missing.
    check(spec_checksum(c) == r::compute_config_checksum(c),
          "checksum equals the documented canonical encoding");
    {
        r::RiskConfig partial = c;
        const int missing = 1 + static_cast<int>(g.below(3));
        for (int i = 0; i < missing; ++i) {
            reset_field(partial, g.below(27));
        }
        check(spec_checksum(partial) == r::compute_config_checksum(partial),
              "checksum encoding with missing fields (presence bytes)");
        check(r::validate_risk_config(partial, record_of(c)) == r::ConfigError::MISSING_FIELD,
              "a missing field is refused (no implicit defaults)");
    }

    const std::int64_t approved_ns =
        (floor_div(c.effective_from->nanoseconds_since_epoch(), ns_per_s) +
         g.between(-3'600, 3'600)) *
        ns_per_s;
    const r::ConfigApprovalRecord approval{*c.version,
                                           *c.checksum,
                                           *c.change_record_id,
                                           who("author-" + std::to_string(g.below(100))),
                                           who("approver-" + std::to_string(g.below(100))),
                                           d::Timestamp{approved_ns}};
    const Fields fields = fields_of(c);
    const std::string text = render(g, fields);

    // A valid text loads to exactly the approved config.
    const Loaded loaded = r::parse_risk_config(text, approval);
    ++g_stats.parses;
    check(loaded.has_value(), "valid config text loads");
    if (!loaded.has_value()) {
        return;
    }
    const r::LoadedRiskConfig& cfg = loaded.value();
    check(cfg.config == c && cfg.record == record_of(c) && cfg.approval == approval &&
              cfg.effective_from == *c.effective_from,
          "loaded config equals the generated one");

    // Activation (risk-limit-schema.md "Effective time", approval time).
    const d::Timestamp usable{std::max(approved_ns, c.effective_from->nanoseconds_since_epoch())};
    for (const std::int64_t delta : {std::int64_t{-1}, std::int64_t{0}, std::int64_t{1},
                                     -g.between(1, ns_per_s), g.between(1, ns_per_s)}) {
        const d::Timestamp at{usable.nanoseconds_since_epoch() + delta};
        const Loaded act = r::activate_risk_config(cfg, at);
        if (at < approval.approved_at) {
            expect_refused(act, LoadError::NOT_YET_APPROVED, std::nullopt,
                           "activation before approval");
        } else if (at < *c.effective_from) {
            expect_refused(act, LoadError::NOT_YET_EFFECTIVE, Key::EFFECTIVE_FROM,
                           "activation before effective_from");
        } else {
            check(act.has_value() && act.value() == cfg, "activation from the usable time");
        }
    }

    // The activated config drives an engine that approves a baseline intent.
    {
        const Setup s{cfg.config, cfg.record,
                      r::EngineIdentity{d::ProducerId{7}, d::ContractId{1}, d::SequenceNumber{1},
                                        d::RiskDecisionId{1}, d::OrderId{1}},
                      spec_config_valid(cfg.config, cfg.record), false};
        check(s.config_ok, "loaded config is valid by the documents");
        Twin t{s, usable};
        check(!t.main_env->engine.config_error().has_value(), "engine accepts the loaded config");
        History h;
        step(t, s, h, baseline(g, cfg.config, usable, 1), usable, std::nullopt);
        verify_journal_contents(t, h);
    }

    // Tampered text (not re-sealed): the checksum no longer matches (INV-04).
    {
        constexpr std::array<std::string_view, 12> numeric{
            "max_open_orders",      "max_orders_per_window",  "decision_ttl_ms",
            "order_rate_window_ms", "max_market_data_age_ms", "max_daily_loss",
            "max_drawdown",         "min_margin_buffer",      "max_gross_exposure",
            "max_order_quantity",   "max_position",           "max_order_notional"};
        const std::string_view key = g.pick(numeric);
        std::string value;
        for (const auto& [k, v] : fields) {
            if (k == key) {
                value = v;
            }
        }
        const std::string bumped = plus_one(value);
        if (bumped != value && value != std::to_string(i64_max)) {
            expect_refused(r::parse_risk_config(render(g, with(fields, key, bumped)), approval),
                           LoadError::CHECKSUM_MISMATCH, Key::CHECKSUM, "tampered value");
        }
    }

    // Missing, duplicate, and unknown keys.
    {
        const std::size_t k = static_cast<std::size_t>(g.below(fields.size()));
        Fields without = fields;
        without.erase(without.begin() + static_cast<std::ptrdiff_t>(k));
        expect_refused(r::parse_risk_config(render(g, without), approval), LoadError::MISSING_FIELD,
                       r::all_config_keys[k], "missing key");
        Fields twice = fields;
        twice.push_back(fields[k]);
        expect_refused(r::parse_risk_config(render(g, twice), approval), LoadError::DUPLICATE_KEY,
                       r::all_config_keys[k], "duplicate key");
        Fields extra = fields;
        extra.emplace_back(
            g.pick(std::array<std::string, 4>{"session_timezone", "kill_switch_cancel_policy",
                                              "per_instrument_overrides", "max_exposure"}),
            "[]");
        expect_refused(r::parse_risk_config(render(g, extra), approval), LoadError::UNKNOWN_KEY,
                       std::nullopt, "unknown key");
    }

    // Approval record mismatches and the two-person rule.
    {
        r::ConfigApprovalRecord other = approval;
        other.version = *d::ConfigVersion::create("OTHER-VERSION");
        expect_refused(r::parse_risk_config(text, other), LoadError::NOT_APPROVED,
                       Key::CONFIG_VERSION, "approval of another version");
        other = approval;
        other.checksum = d::Sha256Digest::zero();
        expect_refused(r::parse_risk_config(text, other), LoadError::NOT_APPROVED, Key::CHECKSUM,
                       "approval of another checksum");
        other = approval;
        other.change_record_id = *r::ChangeRecordId::create("CR-OTHER");
        expect_refused(r::parse_risk_config(text, other), LoadError::NOT_APPROVED,
                       Key::CHANGE_RECORD_ID, "approval of another change record");
        other = approval;
        std::string upper{approval.author.view()};
        for (char& ch : upper) {
            ch = (ch >= 'a' && ch <= 'z') ? static_cast<char>(ch - 'a' + 'A') : ch;
        }
        other.approver = who(upper);
        expect_refused(r::parse_risk_config(text, other), LoadError::SELF_APPROVAL, std::nullopt,
                       "author approves own config (ignoring case)");
    }

    // Sealed and approved but outside the schema's bounds.
    {
        struct Bad {
            std::function<void(r::RiskConfig&)> edit;
            LoadError error;
            bool engine_refuses;
            std::string_view what;
        };
        const std::array<Bad, 10> bad{{
            {[](r::RiskConfig& x) { x.max_price_deviation_bps = 10'001u; }, LoadError::OUT_OF_RANGE,
             true, "price deviation above 10000 bps"},
            {[](r::RiskConfig& x) { x.min_order_quantity = d::Quantity{0}; },
             LoadError::OUT_OF_RANGE, true, "zero minimum quantity"},
            {[](r::RiskConfig& x) { x.lot_size = d::Quantity{0}; }, LoadError::OUT_OF_RANGE, true,
             "zero lot"},
            {[](r::RiskConfig& x) { x.max_open_orders = 0u; }, LoadError::OUT_OF_RANGE, true,
             "zero open orders"},
            {[](r::RiskConfig& x) { x.max_daily_loss = d::Money::from_units(0); },
             LoadError::OUT_OF_RANGE, true, "zero daily loss limit"},
            {[](r::RiskConfig& x) { x.decision_ttl = d::Duration{0}; }, LoadError::OUT_OF_RANGE,
             true, "zero decision TTL"},
            {[](r::RiskConfig& x) {
                 const std::int64_t gross = std::min(x.max_gross_exposure->units(), i64_max - 1);
                 x.max_gross_exposure = d::Money::from_units(gross);
                 x.max_net_exposure = d::Money::from_units(gross + 1);
             },
             LoadError::HIERARCHY_VIOLATION, true, "net exposure above gross"},
            {[](r::RiskConfig& x) {
                 x.max_order_quantity = d::Quantity{x.min_order_quantity->value() - 1};
             },
             LoadError::HIERARCHY_VIOLATION, true, "max quantity below min"},
            {[](r::RiskConfig& x) { x.schema_version = 2u; }, LoadError::UNSUPPORTED_SCHEMA_VERSION,
             true, "unknown schema version"},
            {[](r::RiskConfig& x) {
                 x.allowed_modes =
                     std::vector<State>{*x.mode == State::PAPER ? State::SHADOW : State::PAPER};
             },
             LoadError::MODE_MISMATCH, false, "allowed_modes other than [mode]"},
        }};
        const Bad& b = bad[static_cast<std::size_t>(g.below(bad.size()))];
        r::RiskConfig x = c;
        b.edit(x);
        reseal(x);
        r::ConfigApprovalRecord sealed = approval;
        sealed.checksum = *x.checksum;
        expect_refused(r::parse_risk_config(render(g, fields_of(x)), sealed), b.error, std::nullopt,
                       b.what);
        a::MemoryJournal journal;
        const d::ManualClock clock{start};
        const r::RiskEngine engine{journal, clock, x, record_of(x),
                                   r::EngineIdentity{d::ProducerId{7}, d::ContractId{1},
                                                     d::SequenceNumber{1}, d::RiskDecisionId{1},
                                                     d::OrderId{1}}};
        check(engine.config_error().has_value() == b.engine_refuses &&
                  spec_config_valid(x, record_of(x)) == !b.engine_refuses,
              "engine and documents agree on the sealed config's validity");
    }

    // Random byte and line mutations: refused, or accepted with the approved content.
    for (int run = 0; run < 4; ++run) {
        std::string mutated = text;
        const int edits = 1 + static_cast<int>(g.below(3));
        for (int e = 0; e < edits; ++e) {
            std::vector<std::string> lines = split_lines(mutated);
            switch (g.below(7)) {
            case 0:
                if (!mutated.empty()) {
                    const std::size_t i = static_cast<std::size_t>(g.below(mutated.size()));
                    mutated[i] =
                        static_cast<char>(mutated[i] ^ static_cast<char>(1u << g.below(8)));
                }
                break;
            case 1:
                if (!mutated.empty()) {
                    mutated.erase(static_cast<std::size_t>(g.below(mutated.size())), 1);
                }
                break;
            case 2:
                mutated.insert(static_cast<std::size_t>(g.below(mutated.size() + 1)), 1,
                               static_cast<char>(0x20 + g.below(95)));
                break;
            case 3:
                if (!mutated.empty()) {
                    const std::size_t i = static_cast<std::size_t>(g.below(mutated.size()));
                    if (mutated[i] >= '0' && mutated[i] <= '9') {
                        mutated[i] = static_cast<char>(
                            '0' + (mutated[i] - '0' + 1 + static_cast<int>(g.below(9))) % 10);
                    }
                }
                break;
            case 4:
                if (!lines.empty()) {
                    lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(g.below(lines.size())));
                    mutated = join_lines(lines);
                }
                break;
            case 5:
                if (lines.size() > 1) {
                    std::swap(lines[static_cast<std::size_t>(g.below(lines.size()))],
                              lines[static_cast<std::size_t>(g.below(lines.size()))]);
                    mutated = join_lines(lines);
                }
                break;
            default:
                if (lines.size() > 1) {
                    const std::string from = lines[static_cast<std::size_t>(g.below(lines.size()))];
                    std::string& to = lines[static_cast<std::size_t>(g.below(lines.size()))];
                    const std::size_t fe = from.find(" = ");
                    const std::size_t te = to.find(" = ");
                    if (fe != std::string::npos && te != std::string::npos) {
                        to = to.substr(0, te) + from.substr(fe);
                    }
                    mutated = join_lines(lines);
                }
                break;
            }
        }
        const Loaded res = r::parse_risk_config(mutated, approval);
        const Loaded again = r::parse_risk_config(mutated, approval);
        ++g_stats.parses;
        if (res.has_value()) {
            check(res.value().config == c && res.value().record == record_of(c),
                  "tamper detection: an accepted mutation has exactly the approved content");
            check(again.has_value() && again.value() == res.value(), "parsing is deterministic");
        } else {
            ++g_stats.load_errors[static_cast<std::size_t>(res.failure().error)];
            check(!again.has_value() && again.failure() == res.failure(),
                  "parsing is deterministic");
        }
    }
    g_invariant[4] = true;
}

// ---------------------------------------------------------------------------
// Documents and source scans
// ---------------------------------------------------------------------------

std::string read_text(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    check(static_cast<bool>(in), "open " + file.string());
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

void test_documents(const std::filesystem::path& root)
{
    const std::string invariants = read_text(root / "docs" / "risk" / "rms-invariants.md");
    for (int i = 1; i <= 19; ++i) {
        char row[16];
        std::snprintf(row, sizeof row, "| INV-%02d ", i);
        check(invariants.find(row) != std::string::npos,
              std::string{"rms-invariants.md lists "} + (row + 2));
    }
    for (const std::string_view line : stage_lines) {
        check(invariants.find(line) != std::string::npos,
              "rms-invariants.md section 3 stage line: " + std::string{line});
    }
    check(invariants.find("all failing codes are recorded") != std::string::npos,
          "rms-invariants.md section 3: all failing codes are recorded");
    check(r::check_order == doc_order, "engine check order equals the section 3 order");

    const std::string taxonomy = read_text(root / "docs" / "risk" / "rejection-taxonomy.md");
    std::size_t rows = 0;
    for (std::size_t pos = taxonomy.find("\n| `RMS_"); pos != std::string::npos;
         pos = taxonomy.find("\n| `RMS_", pos + 1)) {
        ++rows;
    }
    check(rows == code_count, "rejection-taxonomy.md has 22 code rows");
    for (const Code code : d::all_rejection_codes) {
        const std::string row = "| `" + std::string{d::to_string(code)} + "` |";
        check(taxonomy.find(row) != std::string::npos, "taxonomy row for " + row);
    }

    const std::string schema = read_text(root / "docs" / "risk" / "risk-limit-schema.md");
    for (const std::string_view phrase :
         {std::string_view{"no implicit defaults for limits"},
          std::string_view{"has a change record: author, reviewer(s), approver"},
          std::string_view{"a child limit (strategy/underlying/instrument) may only be"}}) {
        check(schema.find(phrase) != std::string::npos,
              "risk-limit-schema.md states: " + std::string{phrase});
    }
}

// Ambient time, I/O, environment, randomness, and assert tokens (D6 hygiene).
constexpr std::array<std::string_view, 30> banned_tokens{
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
    "file_clock",
    "<chrono>",
    "<ctime>",
    "<time.h>",
    "std::time(",
    "timespec_get",
    "GetSystemTime",
    "GetTickCount",
    "QueryPerformanceCounter",
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<filesystem>",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "socket",
    "<random>",
    "rand(",
    "random_device",
    "mt19937",
    "<cassert>",
    "<assert.h>",
};

std::string without_whitespace(const std::string& text)
{
    std::string out;
    for (const char ch : text) {
        if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
            out.push_back(ch);
        }
    }
    return out;
}

bool defines_issuer(const std::filesystem::path& file)
{
    const std::string text = without_whitespace(read_text(file));
    return text.find("classExecutionRequestIssuer{") != std::string::npos ||
           text.find("classExecutionRequestIssuerfinal{") != std::string::npos;
}

void test_source_scans(const std::filesystem::path& root)
{
    int scanned = 0;
    for (const auto& dir : {root / "include" / "trading_platform" / "rms", root / "src" / "rms"}) {
        std::error_code ec;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            const std::string text = read_text(it->path());
            for (const std::string_view token : banned_tokens) {
                check(text.find(token) == std::string::npos,
                      "no '" + std::string{token} + "' in " + it->path().string());
            }
        }
        check(!ec, "rms directory scanned: " + dir.string());
    }
    check(scanned == 6, "all six rms headers and sources scanned");
    const std::string adapter =
        read_text(root / "src" / "adapter_file_journal" / "file_journal.cpp");
    check(adapter.find("CreateFile") != std::string::npos,
          "scan detects file I/O in the file adapter (positive control)");

    // ExecutionRequestIssuer is defined only in rms/issuer.hpp (INV-01).
    const auto issuer = root / "include" / "trading_platform" / "rms" / "issuer.hpp";
    int production = 0;
    for (const auto& dir : {root / "include", root / "src"}) {
        std::error_code ec;
        for (std::filesystem::recursive_directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp" && ext != ".h")) {
                continue;
            }
            ++production;
            const bool is_issuer_header = std::filesystem::equivalent(it->path(), issuer, ec);
            check(defines_issuer(it->path()) == is_issuer_header,
                  "ExecutionRequestIssuer defined only in rms/issuer.hpp: " + it->path().string());
        }
        check(!ec, "production tree scanned: " + dir.string());
    }
    check(production >= 20, "every production header and source scanned");
    check(defines_issuer(root / "tests" / "test_domain_contracts.cpp"),
          "matcher finds the test stand-in issuer (positive control)");
}

// ---------------------------------------------------------------------------
// Runner
// ---------------------------------------------------------------------------

template <typename Body>
void run_suite(std::string_view name, std::uint64_t suite, int cases,
               std::optional<std::uint64_t> only, Body body)
{
    g_suite = name;
    g_in_case = true;
    if (only) {
        g_case_seed = *only;
        g_step = -1;
        body(*only);
    } else {
        for (int i = 0; i < cases; ++i) {
            g_case_seed = case_seed(suite, static_cast<std::uint64_t>(i));
            g_step = -1;
            body(g_case_seed);
        }
    }
    g_in_case = false;
}

void test_prng()
{
    SplitMix64 g{master_seed};
    std::array<int, 7> buckets{};
    for (int i = 0; i < 70'000; ++i) {
        ++buckets[static_cast<std::size_t>(g.below(7))];
    }
    for (const int n : buckets) {
        check(n > 9'400 && n < 10'600, "below(7) is close to uniform");
    }
    bool in_range = true;
    for (int i = 0; i < 10'000; ++i) {
        const std::int64_t v = g.between(-3, 3);
        in_range = in_range && v >= -3 && v <= 3;
    }
    check(in_range, "between() stays in its bounds");
    check(g.between(i64_min, i64_max) != g.between(i64_min, i64_max), "full-range draws differ");
    check(case_seed(1, 0) != case_seed(1, 1) && case_seed(1, 0) != case_seed(2, 0),
          "case seeds differ by suite and case");
    check(case_seed(1, 0) == case_seed(1, 0), "case seeds are reproducible");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2 && argc != 3) {
        std::fprintf(stderr, "usage: rms_property_test <repository root> [case seed]\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};
    std::optional<std::uint64_t> only;
    if (argc == 3) {
        char* end = nullptr;
        errno = 0;
        const unsigned long long v = std::strtoull(argv[2], &end, 0);
        if (errno != 0 || end == argv[2] || *end != '\0') {
            std::fprintf(stderr, "rms_property_test: invalid case seed '%s'\n", argv[2]);
            return 2;
        }
        only = static_cast<std::uint64_t>(v);
    }

    test_prng();
    test_documents(root);
    test_source_scans(root);

    // Case counts keep the whole test well within 30 s under MSVC Debug.
    run_suite("single", 1, 6'000, only, single_case);
    run_suite("sequence", 2, 600, only, sequence_case);
    run_suite("config", 3, 1'500, only, config_case);

    if (!only) {
        for (const Code code : d::all_rejection_codes) {
            check(g_recorded[idx(code)],
                  "code recorded at least once: " + std::string{d::to_string(code)});
            check(g_primary[idx(code)],
                  "code emitted as primary at least once: " + std::string{d::to_string(code)});
        }
        for (int inv = 1; inv <= 19; ++inv) {
            if (inv == 15 || inv == 19) {
                continue;  // INV-15: TPLAT-030; INV-19: dependency graph.
            }
            check(g_invariant[static_cast<std::size_t>(inv)],
                  "invariant exercised by a rejected violation: INV-" + std::to_string(inv));
        }
        check(g_stats.approved > g_stats.evaluations / 20,
              "properties are not vacuous: approvals occur");
        for (const LoadError e :
             {LoadError::CHECKSUM_MISMATCH, LoadError::MISSING_FIELD, LoadError::DUPLICATE_KEY,
              LoadError::UNKNOWN_KEY, LoadError::NOT_APPROVED, LoadError::SELF_APPROVAL,
              LoadError::OUT_OF_RANGE, LoadError::HIERARCHY_VIOLATION,
              LoadError::UNSUPPORTED_SCHEMA_VERSION, LoadError::MODE_MISMATCH,
              LoadError::NOT_YET_APPROVED, LoadError::NOT_YET_EFFECTIVE}) {
            check(g_stats.load_errors[static_cast<std::size_t>(e)] > 0,
                  "config fuzz produced " + std::string{r::to_string(e)});
        }
    }

    std::printf(
        "rms_property_test: %lld evaluations (%lld approved, %lld rejected, %lld audit "
        "unavailable, %lld internal failure); %lld sequences, %lld steps; %lld config parses\n",
        static_cast<long long>(g_stats.evaluations), static_cast<long long>(g_stats.approved),
        static_cast<long long>(g_stats.rejected), static_cast<long long>(g_stats.audit_unavailable),
        static_cast<long long>(g_stats.internal_failure), static_cast<long long>(g_stats.sequences),
        static_cast<long long>(g_stats.steps), static_cast<long long>(g_stats.parses));
#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf(
        "rms_property_test: master seed 0x%016llx%s; %lld checks, %d failures (NDEBUG %s)\n",
        static_cast<unsigned long long>(master_seed), only ? " (single case)" : "",
        static_cast<long long>(g_checks), g_failures, ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
