// Unit tests for domain primitives and immutable contracts (TPLAT-010).
// Self-contained and offline; no external test framework.
//
// Usage: domain_contracts_test <repository docs directory>
// The docs directory is used to compare enum names with the documented tables
// (rejection-taxonomy.md, order-state-machine.md, trading-state-machine.md).
// Checks are runtime code and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace d = trading_platform::domain;

// Test stand-in for the future RMS issuer, the only class allowed to create an
// ExecutionIssuanceKey. The real definition will live in the RMS component.
namespace trading_platform::rms {

class ExecutionRequestIssuer {
  public:
    // The latch epoch defaults to 1; the real issuer takes RMS's input.
    static d::Result<d::ExecutionRequest> issue(d::ContractHeader header,
                                                d::OrderId client_order_id,
                                                const d::RiskDecision& decision, d::Timestamp now,
                                                d::KillSwitchEpoch epoch = d::KillSwitchEpoch{1})
    {
        return d::ExecutionRequest::issue(d::ExecutionIssuanceKey{}, std::move(header),
                                          client_order_id, decision, epoch, now);
    }
};

}  // namespace trading_platform::rms

namespace {

using trading_platform::rms::ExecutionRequestIssuer;

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// No default construction, full value semantics, nothrow move.
template <typename T>
constexpr bool is_immutable_value_type =
    !std::is_default_constructible_v<T> && std::is_copy_constructible_v<T> &&
    std::is_nothrow_move_constructible_v<T> && std::is_copy_assignable_v<T> &&
    std::is_nothrow_move_assignable_v<T>;

static_assert(is_immutable_value_type<d::ContractHeader>);
static_assert(is_immutable_value_type<d::MarketEvent>);
static_assert(is_immutable_value_type<d::MarketState>);
static_assert(is_immutable_value_type<d::StrategyIntent>);
static_assert(is_immutable_value_type<d::OrderTerms>);
static_assert(is_immutable_value_type<d::OrderIntent>);
static_assert(is_immutable_value_type<d::RiskDecision>);
static_assert(is_immutable_value_type<d::ExecutionRequest>);
static_assert(is_immutable_value_type<d::OrderEvent>);
static_assert(is_immutable_value_type<d::PositionSnapshot>);
static_assert(is_immutable_value_type<d::ReconciliationResult>);
static_assert(is_immutable_value_type<d::AuditEvent>);

// Reference accessors return const references (no mutable access to fields).
template <typename T>
constexpr bool is_const_ref =
    std::is_lvalue_reference_v<T> && std::is_const_v<std::remove_reference_t<T>>;

static_assert(is_const_ref<decltype(std::declval<d::RiskDecision&>().secondary_codes())>);
static_assert(is_const_ref<decltype(std::declval<d::RiskDecision&>().terms())>);
static_assert(is_const_ref<decltype(std::declval<d::RiskDecision&>().config())>);
static_assert(is_const_ref<decltype(std::declval<d::ExecutionRequest&>().terms())>);
static_assert(is_const_ref<decltype(std::declval<d::ReconciliationResult&>().details())>);
static_assert(is_const_ref<decltype(std::declval<d::OrderIntent&>().header())>);
static_assert(is_const_ref<decltype(std::declval<d::AuditEvent&>().payload_hash())>);
static_assert(!std::is_reference_v<decltype(std::declval<d::OrderTerms&>().quantity())>);
static_assert(!std::is_reference_v<decltype(std::declval<d::MarketEvent&>().price())>);

// ExecutionRequest: no public construction path and an unforgeable key.
static_assert(!std::is_default_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_copy_constructible_v<d::ExecutionIssuanceKey>);
static_assert(!std::is_move_constructible_v<d::ExecutionIssuanceKey>);
static_assert(
    !std::is_constructible_v<d::ExecutionRequest, d::ContractHeader, d::OrderId, d::RiskDecisionId,
                             d::IntentId, d::ConfigRecord, d::Timestamp, d::OrderTerms>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::RiskDecision>);
static_assert(!std::is_constructible_v<d::ExecutionRequest, d::OrderIntent>);

// Strong types: no implicit or cross-type conversions, no floating point.
static_assert(!std::is_constructible_v<d::Price, double>);
static_assert(!std::is_constructible_v<d::Price, std::int64_t>);
static_assert(!std::is_default_constructible_v<d::Price>);
static_assert(!std::is_constructible_v<d::Money, d::Price>);
static_assert(!std::is_constructible_v<d::Price, d::Money>);
static_assert(!std::is_constructible_v<d::Quantity, double>);
static_assert(!std::is_constructible_v<d::Quantity, float>);
static_assert(!std::is_convertible_v<std::int64_t, d::Quantity>);
static_assert(std::is_constructible_v<d::Quantity, std::int64_t>);
static_assert(!std::is_constructible_v<d::Timestamp, double>);
static_assert(!std::is_constructible_v<d::Duration, double>);
static_assert(!std::is_constructible_v<d::SequenceNumber, double>);
static_assert(!std::is_constructible_v<d::OrderId, double>);
static_assert(!std::is_convertible_v<std::uint64_t, d::OrderId>);
static_assert(!std::is_constructible_v<d::OrderId, d::IntentId>);
static_assert(!std::is_constructible_v<d::IntentId, d::OrderId>);
static_assert(!std::is_constructible_v<d::StrategyId, d::InstrumentId>);
static_assert(!std::is_constructible_v<d::RiskDecisionId, d::ContractId>);
static_assert(!std::is_default_constructible_v<d::Symbol>);

// Fixed-point parsing and arithmetic are usable at compile time.
static_assert(d::Price::parse("1.25")->units() == 12'500);
static_assert(d::Price::parse("-0.0001")->units() == -1);
static_assert(!d::Price::parse("1.00001").has_value());
static_assert(!d::Price::from_units(std::numeric_limits<std::int64_t>::max())
                   .checked_add(d::Price::from_units(1))
                   .has_value());

// Enum tables have the documented sizes.
static_assert(d::all_rejection_codes.size() == 22);
static_assert(d::all_order_states.size() == 14);
static_assert(d::all_global_trading_states.size() == 11);

// ---------------------------------------------------------------------------
// Runtime harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

template <typename T>
void check_error(const d::Result<T>& result, d::ContractError expected, std::string_view what)
{
    const bool ok = !result.has_value() && result.error() == expected;
    check(ok, what);
    if (!ok && !result.has_value()) {
        const std::string_view got = d::to_string(result.error());
        std::fprintf(stderr, "      got %.*s\n", static_cast<int>(got.size()), got.data());
    }
}

constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t i64_min = std::numeric_limits<std::int64_t>::min();

d::Price px(std::string_view text)
{
    const auto p = d::Price::parse(text);
    check(p.has_value(), "test price literal parses");
    return p.value_or(d::Price::from_units(0));
}

d::ContractHeader header(std::uint64_t n)
{
    const auto h =
        d::ContractHeader::create(d::ContractId{n}, d::ProducerId{7}, d::SequenceNumber{n},
                                  d::Timestamp{static_cast<std::int64_t>(1'000 + 10 * n)});
    check(h.has_value(), "test header is valid");
    return h.value();
}

d::Sha256Digest digest(std::uint8_t fill)
{
    d::Sha256Digest::Bytes bytes{};
    bytes.fill(fill);
    return d::Sha256Digest{bytes};
}

d::ConfigRecord config_record()
{
    return d::ConfigRecord{d::ConfigVersion::create("cfg-2026-09-30-a").value(), digest(0xAB)};
}

d::OrderTerms limit_terms()
{
    return d::OrderTerms::create(d::InstrumentId{101}, d::StrategyId{5}, d::Side::BUY,
                                 d::Quantity{50}, d::OrderType::LIMIT, px("245.5000"),
                                 d::TimeInForce::DAY)
        .value();
}

d::OrderIntent limit_intent()
{
    return d::OrderIntent::create(header(1), d::IntentId{9001}, limit_terms()).value();
}

constexpr d::Timestamp decided_at{5'000};
constexpr d::Timestamp expires_at{6'000};

d::RiskDecision approved_decision()
{
    return d::RiskDecision::approve(header(2), d::RiskDecisionId{77}, limit_intent(),
                                    config_record(), decided_at, expires_at)
        .value();
}

d::RiskDecision rejected_decision()
{
    return d::RiskDecision::reject(
               header(3), d::RiskDecisionId{78}, limit_intent(), d::RejectionCode::RMS_PRICE_BAND,
               {d::RejectionCode::RMS_NOTIONAL_LIMIT}, config_record(), decided_at)
        .value();
}

// ---------------------------------------------------------------------------
// Primitives
// ---------------------------------------------------------------------------

void test_price_parse_and_format()
{
    check(px("0").units() == 0, "parse 0");
    check(px("1").units() == 10'000, "parse 1");
    check(px("123.4567").units() == 1'234'567, "parse 123.4567");
    check(px("1.5").units() == 15'000, "parse 1.5 (padded, not rounded)");
    check(px("-0.0001").units() == -1, "parse -0.0001");
    check(px("007.0100").units() == 70'100, "parse leading zeros");
    check(px("922337203685477.5807").units() == i64_max, "parse INT64_MAX units");
    check(px("-922337203685477.5808").units() == i64_min, "parse INT64_MIN units");

    for (const std::string_view bad :
         {"", "-", "1.", ".5", "1.23456", "+1", " 1", "1 ", "1e3", "1,5", "--1", "0x10", "1.2.3",
          "922337203685477.5808", "-922337203685477.5809", "99999999999999999999", "1.-5", "NaN",
          "inf"}) {
        check(!d::Price::parse(bad).has_value(),
              std::string("reject price text '") + std::string(bad) + "'");
    }

    check(d::Price::from_units(0).to_string() == "0.0000", "format zero");
    check(d::Price::from_units(-1).to_string() == "-0.0001", "format -0.0001");
    check(d::Price::from_units(1'234'567).to_string() == "123.4567", "format 123.4567");
    check(d::Price::from_units(i64_max).to_string() == "922337203685477.5807", "format max");
    check(d::Price::from_units(i64_min).to_string() == "-922337203685477.5808", "format min");

    for (const std::int64_t units :
         {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1}, std::int64_t{9'999},
          std::int64_t{-10'000}, std::int64_t{123'456'789}, i64_max, i64_min}) {
        const auto p = d::Price::from_units(units);
        const auto back = d::Price::parse(p.to_string());
        check(back.has_value() && *back == p, "price text round-trips exactly");
    }
}

void test_price_arithmetic()
{
    const auto max = d::Price::from_units(i64_max);
    const auto min = d::Price::from_units(i64_min);
    const auto one = d::Price::from_units(1);

    check(!max.checked_add(one).has_value(), "max + 1 unit overflows");
    check(max.checked_add(d::Price::from_units(0)) == max, "max + 0 is max");
    check(!min.checked_sub(one).has_value(), "min - 1 unit overflows");
    check(!max.checked_sub(d::Price::from_units(-1)).has_value(), "max - (-1) overflows");
    check(min.checked_add(max) == d::Price::from_units(-1), "min + max = -1 unit");
    check(!min.checked_negate().has_value(), "negate min overflows");
    check(max.checked_negate() == d::Price::from_units(-i64_max), "negate max");
    check(px("100.25").checked_add(px("0.7500")) == px("101"), "exact decimal addition");
    check(px("0.1").checked_add(px("0.2")) == px("0.3"), "0.1 + 0.2 == 0.3 exactly");
    check(px("1.0001") > px("1.0000") && px("-1") < px("0"), "price ordering");

    // Notional = price x quantity, checked.
    check(d::checked_notional(px("100"), d::Quantity{3}) == d::Money::parse("300"),
          "notional 100 x 3");
    check(d::checked_notional(px("245.5"), d::Quantity{-2}) == d::Money::parse("-491"),
          "notional with negative quantity");
    check(!d::checked_notional(max, d::Quantity{2}).has_value(), "notional overflow max x 2");
    check(!d::checked_notional(one.checked_negate().value(), d::Quantity{i64_min}).has_value(),
          "notional overflow -1 x min");
    check(!d::checked_notional(min, d::Quantity{-1}).has_value(), "notional overflow min x -1");
    check(d::checked_notional(min, d::Quantity{1}) == d::Money::from_units(i64_min),
          "notional min x 1");
    check(d::checked_notional(max, d::Quantity{-1}) == d::Money::from_units(-i64_max),
          "notional max x -1");
    const auto root = d::Price::from_units(3'037'000'499);
    check(d::checked_notional(root, d::Quantity{3'037'000'499}).has_value(),
          "notional just below overflow");
    check(!d::checked_notional(d::Price::from_units(3'037'000'500), d::Quantity{3'037'000'500})
               .has_value(),
          "notional just above overflow");
    check(!d::checked_notional(d::Price::from_units(-3'037'000'500), d::Quantity{3'037'000'500})
               .has_value(),
          "negative notional just above overflow");

    // Exhaustive agreement with plain multiplication over a small range.
    bool all_equal = true;
    for (std::int64_t a = -60; a <= 60; ++a) {
        for (std::int64_t b = -60; b <= 60; ++b) {
            const auto n = d::checked_notional(d::Price::from_units(a), d::Quantity{b});
            all_equal = all_equal && n.has_value() && n->units() == a * b;
        }
    }
    check(all_equal, "checked multiplication matches a*b on [-60, 60]^2");
}

void test_quantity_time_ids()
{
    const d::Quantity max{i64_max};
    check(!max.checked_add(d::Quantity{1}).has_value(), "quantity add overflow");
    check(!d::Quantity{i64_min}.checked_sub(d::Quantity{1}).has_value(), "quantity sub overflow");
    check(!d::Quantity{i64_min}.checked_negate().has_value(), "quantity negate overflow");
    check(d::Quantity{5}.checked_sub(d::Quantity{8}) == d::Quantity{-3}, "quantity subtraction");
    check(d::Quantity{1}.is_positive() && d::Quantity{0}.is_zero() && d::Quantity{-1}.is_negative(),
          "quantity sign predicates");

    const d::Timestamp t{1'000};
    check(t.checked_add(d::Duration{500}) == d::Timestamp{1'500}, "timestamp + duration");
    check(!d::Timestamp{i64_max}.checked_add(d::Duration{1}).has_value(), "timestamp overflow");
    check(d::Timestamp{1'500}.checked_since(t) == d::Duration{500}, "timestamp difference");
    check(!d::Timestamp{i64_min}.checked_since(d::Timestamp{1}).has_value(),
          "timestamp difference overflow");
    check(d::Duration{-1}.is_negative() && !d::Duration{0}.is_negative(), "duration sign");

    check(!d::SequenceNumber{0}.is_valid() && d::SequenceNumber{1}.is_valid(), "sequence validity");
    check(d::SequenceNumber{1}.next() == d::SequenceNumber{2}, "sequence next");
    check(!d::SequenceNumber{std::numeric_limits<std::uint64_t>::max()}.next().has_value(),
          "sequence next does not wrap");
    check(!d::OrderId{0}.is_valid() && d::OrderId{1}.is_valid(), "id zero is invalid");

    check(d::Symbol::create("NIFTY-FUT").has_value(), "symbol accepts printable ASCII");
    check(d::Symbol::create("NIFTY-FUT")->view() == "NIFTY-FUT", "symbol round-trips");
    check(!d::Symbol::create("").has_value(), "symbol rejects empty");
    check(d::Symbol::create(std::string(32, 'A')).has_value(), "symbol accepts 32 chars");
    check(!d::Symbol::create(std::string(33, 'A')).has_value(), "symbol rejects 33 chars");
    check(!d::Symbol::create("NIFTY FUT").has_value(), "symbol rejects space");
    check(!d::Symbol::create("A\tB").has_value(), "symbol rejects control character");
    check(!d::Symbol::create("\xC3\xA9").has_value(), "symbol rejects non-ASCII");
    check(d::Symbol::create("ABC") == d::Symbol::create("ABC") &&
              d::Symbol::create("ABC") != d::Symbol::create("ABD"),
          "symbol equality");

    check(d::Sha256Digest::zero().is_zero() && !digest(1).is_zero(), "digest zero detection");
}

// ---------------------------------------------------------------------------
// Contracts
// ---------------------------------------------------------------------------

void test_header()
{
    const d::Timestamp t{1};
    check_error(
        d::ContractHeader::create(d::ContractId{0}, d::ProducerId{1}, d::SequenceNumber{1}, t),
        d::ContractError::INVALID_CONTRACT_ID, "header rejects zero contract id");
    check_error(
        d::ContractHeader::create(d::ContractId{1}, d::ProducerId{0}, d::SequenceNumber{1}, t),
        d::ContractError::INVALID_PRODUCER_ID, "header rejects zero producer");
    check_error(
        d::ContractHeader::create(d::ContractId{1}, d::ProducerId{1}, d::SequenceNumber{0}, t),
        d::ContractError::INVALID_SEQUENCE, "header rejects zero sequence");
    const auto h = header(4);
    check(h.id() == d::ContractId{4} && h.producer() == d::ProducerId{7} &&
              h.sequence() == d::SequenceNumber{4} && h.produced_at() == d::Timestamp{1'040},
          "header accessors");
}

void test_market_contracts()
{
    const auto event = d::MarketEvent::create(
        header(10), d::InstrumentId{101}, d::MarketEventType::TRADE, px("-1"), d::Quantity{0},
        d::Timestamp{100}, d::Timestamp{120}, d::SequenceNumber{55});
    check(event.has_value(), "market event carries raw values (validity judged by RMS)");
    check(event.value().price() == px("-1") &&
              event.value().feed_sequence() == d::SequenceNumber{55} &&
              event.value().exchange_time() == d::Timestamp{100} &&
              event.value().receive_time() == d::Timestamp{120},
          "market event accessors");
    check_error(d::MarketEvent::create(header(10), d::InstrumentId{0}, d::MarketEventType::TRADE,
                                       px("1"), d::Quantity{1}, d::Timestamp{1}, d::Timestamp{1},
                                       d::SequenceNumber{1}),
                d::ContractError::INVALID_INSTRUMENT, "market event rejects zero instrument");
    check_error(d::MarketEvent::create(header(10), d::InstrumentId{1}, d::MarketEventType::BEST_BID,
                                       px("1"), d::Quantity{1}, d::Timestamp{1}, d::Timestamp{1},
                                       d::SequenceNumber{0}),
                d::ContractError::INVALID_SEQUENCE, "market event rejects zero feed sequence");

    const d::MarketValidity valid{true, true, true};
    const d::MarketValidity no_price{false, true, true};
    const auto state = d::MarketState::create(header(11), d::InstrumentId{101}, px("245"),
                                              d::Timestamp{200}, d::Duration{0}, valid);
    check(state.has_value() && state.value().validity().all_valid() &&
              state.value().last_valid_price() == px("245"),
          "market state valid");
    check(d::MarketState::create(header(11), d::InstrumentId{101}, std::nullopt, d::Timestamp{200},
                                 d::Duration{5}, no_price)
              .has_value(),
          "market state without price when price is not valid");
    check_error(d::MarketState::create(header(11), d::InstrumentId{101}, std::nullopt,
                                       d::Timestamp{200}, d::Duration{0}, valid),
                d::ContractError::MISSING_VALID_PRICE, "market state valid flag needs a price");
    check_error(d::MarketState::create(header(11), d::InstrumentId{101}, px("1"), d::Timestamp{200},
                                       d::Duration{-1}, valid),
                d::ContractError::NEGATIVE_AGE, "market state rejects negative age");
}

void test_strategy_intent()
{
    const auto tag = d::RationaleTag::create("mean-revert").value();
    auto make = [&](d::ExposureDirection dir, std::int64_t qty) {
        return d::StrategyIntent::create(header(12), d::StrategyId{5}, d::InstrumentId{101}, dir,
                                         d::Quantity{qty}, tag, d::ContractId{11});
    };
    check(make(d::ExposureDirection::LONG, 10).has_value(), "strategy intent long");
    check(make(d::ExposureDirection::FLAT, 0).has_value(), "strategy intent flat");
    check_error(make(d::ExposureDirection::FLAT, 5), d::ContractError::DIRECTION_EXPOSURE_MISMATCH,
                "flat with exposure rejected");
    check_error(make(d::ExposureDirection::LONG, 0), d::ContractError::DIRECTION_EXPOSURE_MISMATCH,
                "long with zero exposure rejected");
    check_error(make(d::ExposureDirection::SHORT, -3),
                d::ContractError::DIRECTION_EXPOSURE_MISMATCH, "negative magnitude rejected");
    check_error(d::StrategyIntent::create(header(12), d::StrategyId{5}, d::InstrumentId{101},
                                          d::ExposureDirection::LONG, d::Quantity{1}, tag,
                                          d::ContractId{0}),
                d::ContractError::INVALID_MARKET_STATE_REF,
                "strategy intent needs market state id");
    check_error(d::StrategyIntent::create(header(12), d::StrategyId{0}, d::InstrumentId{101},
                                          d::ExposureDirection::LONG, d::Quantity{1}, tag,
                                          d::ContractId{11}),
                d::ContractError::INVALID_STRATEGY, "strategy intent needs strategy id");
    check(make(d::ExposureDirection::LONG, 10).value().input_market_state() == d::ContractId{11},
          "strategy intent references its market state");
}

void test_order_terms_and_intent()
{
    auto terms = [](d::OrderType type, std::optional<d::Price> limit, std::int64_t qty) {
        return d::OrderTerms::create(d::InstrumentId{101}, d::StrategyId{5}, d::Side::SELL,
                                     d::Quantity{qty}, type, limit, d::TimeInForce::IOC);
    };
    check(terms(d::OrderType::LIMIT, px("10"), 1).has_value(), "limit terms valid");
    check(terms(d::OrderType::MARKET, std::nullopt, 1).has_value(), "market terms valid");
    check_error(terms(d::OrderType::LIMIT, std::nullopt, 1), d::ContractError::MISSING_LIMIT_PRICE,
                "limit order needs a limit price");
    check_error(terms(d::OrderType::MARKET, px("10"), 1), d::ContractError::UNEXPECTED_LIMIT_PRICE,
                "market order must not carry a limit price");
    check_error(terms(d::OrderType::LIMIT, px("10"), 0), d::ContractError::NON_POSITIVE_QUANTITY,
                "zero quantity rejected");
    check_error(terms(d::OrderType::LIMIT, px("10"), -5), d::ContractError::NON_POSITIVE_QUANTITY,
                "negative quantity rejected");
    check_error(d::OrderTerms::create(d::InstrumentId{0}, d::StrategyId{5}, d::Side::BUY,
                                      d::Quantity{1}, d::OrderType::MARKET, std::nullopt,
                                      d::TimeInForce::DAY),
                d::ContractError::INVALID_INSTRUMENT, "terms need instrument");
    check_error(d::OrderTerms::create(d::InstrumentId{1}, d::StrategyId{0}, d::Side::BUY,
                                      d::Quantity{1}, d::OrderType::MARKET, std::nullopt,
                                      d::TimeInForce::DAY),
                d::ContractError::INVALID_STRATEGY, "terms need strategy");

    check_error(d::OrderIntent::create(header(1), d::IntentId{0}, limit_terms()),
                d::ContractError::INVALID_INTENT_ID, "intent needs intent id");
    const auto intent = limit_intent();
    const auto& t = intent.terms();
    check(intent.intent_id() == d::IntentId{9001} && t.instrument() == d::InstrumentId{101} &&
              t.strategy() == d::StrategyId{5} && t.side() == d::Side::BUY &&
              t.quantity() == d::Quantity{50} && t.type() == d::OrderType::LIMIT &&
              t.limit_price() == px("245.5") && t.time_in_force() == d::TimeInForce::DAY,
          "intent accessors");
}

void test_risk_decision()
{
    const auto intent = limit_intent();
    const auto approved = approved_decision();
    check(approved.is_approved() && approved.type() == d::RiskDecisionType::APPROVED,
          "approved decision type");
    check(!approved.primary_code().has_value() && approved.secondary_codes().empty(),
          "approved decision has no rejection codes");
    check(approved.config() == config_record(), "approved decision records config (INV-04)");
    check(approved.intent_id() == intent.intent_id() && approved.terms() == intent.terms(),
          "decision copies intent id and terms");
    check(approved.decided_at() == decided_at && approved.expires_at() == expires_at,
          "decision times");
    check_error(d::RiskDecision::approve(header(2), d::RiskDecisionId{77}, intent, config_record(),
                                         decided_at, decided_at),
                d::ContractError::EXPIRY_NOT_AFTER_DECISION,
                "approval expiry must follow decision");
    check_error(d::RiskDecision::approve(header(2), d::RiskDecisionId{0}, intent, config_record(),
                                         decided_at, expires_at),
                d::ContractError::INVALID_DECISION_ID, "decision needs id");

    const auto rejected = rejected_decision();
    check(!rejected.is_approved() && rejected.primary_code() == d::RejectionCode::RMS_PRICE_BAND,
          "rejected decision primary code");
    check(rejected.secondary_codes() ==
              std::vector<d::RejectionCode>{d::RejectionCode::RMS_NOTIONAL_LIMIT},
          "rejected decision secondary codes");
    check(rejected.expires_at() == rejected.decided_at(), "rejected decision is expired at once");
    check(d::RiskDecision::reject(header(3), d::RiskDecisionId{79}, intent,
                                  d::RejectionCode::RMS_CONFIG_INVALID, {}, std::nullopt,
                                  decided_at)
              .has_value(),
          "rejection without config record (config could not load)");
    check_error(d::RiskDecision::reject(
                    header(3), d::RiskDecisionId{78}, intent, d::RejectionCode::RMS_PRICE_BAND,
                    {d::RejectionCode::RMS_PRICE_BAND}, config_record(), decided_at),
                d::ContractError::DUPLICATE_REJECTION_CODE, "secondary must exclude primary");
    check_error(d::RiskDecision::reject(
                    header(3), d::RiskDecisionId{78}, intent, d::RejectionCode::RMS_PRICE_BAND,
                    {d::RejectionCode::RMS_MARGIN, d::RejectionCode::RMS_MARGIN}, config_record(),
                    decided_at),
                d::ContractError::DUPLICATE_REJECTION_CODE, "secondary codes must be distinct");
}

void test_execution_request()
{
    const auto intent = limit_intent();
    const auto approved = approved_decision();
    const d::Timestamp in_window{5'500};

    const auto request =
        ExecutionRequestIssuer::issue(header(20), d::OrderId{3001}, approved, in_window);
    check(request.has_value(), "issue from approved, unexpired decision");
    const auto& r = request.value();
    check(r.terms() == approved.terms() && r.terms() == intent.terms(),
          "request terms are the approved terms verbatim");
    check(r.terms().quantity() == d::Quantity{50} && r.terms().limit_price() == px("245.5") &&
              r.terms().side() == d::Side::BUY && r.terms().instrument() == d::InstrumentId{101} &&
              r.terms().type() == d::OrderType::LIMIT &&
              r.terms().time_in_force() == d::TimeInForce::DAY &&
              r.terms().strategy() == d::StrategyId{5},
          "request terms field by field");
    check(r.decision_id() == approved.decision_id() && r.intent_id() == approved.intent_id() &&
              r.config() == config_record() && r.expires_at() == expires_at &&
              r.client_order_id() == d::OrderId{3001},
          "request links decision, intent, config, expiry, client order id");

    // Kill-switch latch epoch (TPLAT-052): carried as given, zero refused.
    check(r.kill_switch_epoch() == d::KillSwitchEpoch{1}, "request carries the latch epoch");
    const auto epoch_7 = ExecutionRequestIssuer::issue(header(22), d::OrderId{3003}, approved,
                                                       in_window, d::KillSwitchEpoch{7});
    check(epoch_7.has_value() && epoch_7.value().kill_switch_epoch() == d::KillSwitchEpoch{7},
          "request carries the epoch it was issued with");
    check(epoch_7.has_value() && !(epoch_7.value() == ExecutionRequestIssuer::issue(
                                                          header(22), d::OrderId{3003}, approved,
                                                          in_window, d::KillSwitchEpoch{8})
                                                          .value()),
          "requests that differ only in epoch are not equal");
    check_error(ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved, in_window,
                                              d::KillSwitchEpoch{0}),
                d::ContractError::INVALID_KILL_SWITCH_EPOCH, "request needs a valid latch epoch");
    check_error(ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, rejected_decision(),
                                              in_window, d::KillSwitchEpoch{0}),
                d::ContractError::INVALID_KILL_SWITCH_EPOCH,
                "the epoch is checked before the decision");
    check(d::to_string(d::ContractError::INVALID_KILL_SWITCH_EPOCH) == "INVALID_KILL_SWITCH_EPOCH",
          "new contract error has its name");

    check_error(
        ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, rejected_decision(), in_window),
        d::ContractError::DECISION_NOT_APPROVED, "no request from a rejected decision");
    check_error(ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved, expires_at),
                d::ContractError::DECISION_EXPIRED, "no request at expiry instant");
    check_error(
        ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved, d::Timestamp{9'999}),
        d::ContractError::DECISION_EXPIRED, "no request after expiry");
    check(ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved,
                                        d::Timestamp{expires_at.nanoseconds_since_epoch() - 1})
              .has_value(),
          "request one nanosecond before expiry");
    check(ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved, decided_at)
              .has_value(),
          "request at decision instant");
    check_error(
        ExecutionRequestIssuer::issue(header(21), d::OrderId{3002}, approved, d::Timestamp{4'999}),
        d::ContractError::ISSUED_BEFORE_DECISION, "no request before decision time");
    check_error(ExecutionRequestIssuer::issue(header(21), d::OrderId{0}, approved, in_window),
                d::ContractError::INVALID_ORDER_ID, "request needs client order id");
}

void test_order_event_position_reconciliation_audit()
{
    const auto ext = d::ExternalOrderId::create("SIM-000123").value();
    auto event = [&](d::OrderEventType type, std::int64_t qty, std::optional<d::Price> price) {
        return d::OrderEvent::create(header(30), d::OrderId{3001}, ext, type, d::Quantity{qty},
                                     price, d::Timestamp{7'000});
    };
    check(event(d::OrderEventType::PARTIAL_FILL, 10, px("245.5")).has_value(), "partial fill");
    check(event(d::OrderEventType::ACK, 0, std::nullopt).has_value(), "ack");
    check(d::OrderEvent::create(header(30), d::OrderId{3001}, std::nullopt,
                                d::OrderEventType::SEND_UNKNOWN, d::Quantity{0}, std::nullopt,
                                d::Timestamp{7'000})
              .has_value(),
          "event without external order id");
    check_error(event(d::OrderEventType::FULL_FILL, 0, px("1")),
                d::ContractError::FILL_FIELDS_INCONSISTENT, "fill needs positive quantity");
    check_error(event(d::OrderEventType::FULL_FILL, 5, std::nullopt),
                d::ContractError::FILL_FIELDS_INCONSISTENT, "fill needs price");
    check_error(event(d::OrderEventType::ACK, 5, std::nullopt),
                d::ContractError::FILL_FIELDS_INCONSISTENT, "non-fill has no quantity");
    check_error(event(d::OrderEventType::CANCEL_CONFIRMED, 0, px("1")),
                d::ContractError::FILL_FIELDS_INCONSISTENT, "non-fill has no price");
    check_error(d::OrderEvent::create(header(30), d::OrderId{0}, ext, d::OrderEventType::ACK,
                                      d::Quantity{0}, std::nullopt, d::Timestamp{1}),
                d::ContractError::INVALID_ORDER_ID, "event needs client order id");

    const auto position = d::PositionSnapshot::create(
        header(31), d::InstrumentId{101}, d::PositionSource::INTERNAL, d::Quantity{-25}, 2,
        d::Money::parse("-120.5").value(), d::Money::parse("33.25").value(), d::Timestamp{8'000});
    check(position.has_value() && position.value().net_position() == d::Quantity{-25} &&
              position.value().open_order_count() == 2 &&
              position.value().realized_pnl() == d::Money::parse("-120.5"),
          "position snapshot");
    check_error(d::PositionSnapshot::create(
                    header(31), d::InstrumentId{0}, d::PositionSource::INTERNAL, d::Quantity{0}, 0,
                    d::Money::from_units(0), d::Money::from_units(0), d::Timestamp{1}),
                d::ContractError::INVALID_INSTRUMENT, "position needs instrument");

    const d::Discrepancy diff{d::InstrumentId{101}, d::DiscrepancyKind::POSITION_MISMATCH,
                              d::Quantity{-25}, d::Quantity{-20}};
    const d::ProducerId internal{40};
    const d::ProducerId external{41};
    check(d::ReconciliationResult::create(header(32), d::ReconciliationStatus::MATCH, {}, internal,
                                          external, d::Timestamp{9'000})
              .has_value(),
          "reconciliation match");
    const auto mismatch =
        d::ReconciliationResult::create(header(32), d::ReconciliationStatus::MISMATCH, {diff, diff},
                                        internal, external, d::Timestamp{9'000});
    check(mismatch.has_value() && mismatch.value().discrepancy_count() == 2,
          "reconciliation mismatch counts details");
    check_error(d::ReconciliationResult::create(header(32), d::ReconciliationStatus::MATCH, {diff},
                                                internal, external, d::Timestamp{9'000}),
                d::ContractError::STATUS_DETAILS_INCONSISTENT, "match cannot have discrepancies");
    check_error(d::ReconciliationResult::create(header(32), d::ReconciliationStatus::MISMATCH, {},
                                                internal, external, d::Timestamp{9'000}),
                d::ContractError::STATUS_DETAILS_INCONSISTENT, "mismatch needs discrepancies");
    check_error(d::ReconciliationResult::create(header(32), d::ReconciliationStatus::MATCH, {},
                                                internal, internal, d::Timestamp{9'000}),
                d::ContractError::INVALID_SOURCE, "reconciliation compares two sources");

    const auto audit = d::AuditEvent::create(header(33), d::AuditEventType::RISK_DECISION,
                                             digest(0x11), d::Sha256Digest::zero());
    check(audit.has_value() && audit.value().producer() == d::ProducerId{7} &&
              audit.value().sequence() == d::SequenceNumber{33} &&
              audit.value().timestamp() == d::Timestamp{1'330} &&
              audit.value().payload_hash() == digest(0x11) &&
              audit.value().previous_event_hash().is_zero(),
          "audit event envelope");
    check_error(d::AuditEvent::create(header(33), d::AuditEventType::ALERT, d::Sha256Digest::zero(),
                                      digest(0x22)),
                d::ContractError::MISSING_PAYLOAD_HASH, "audit event needs payload hash");
}

void test_copy_move_semantics()
{
    const auto original = rejected_decision();
    auto copy = original;
    check(copy == original, "copy equals original");

    auto moved = std::move(copy);
    check(moved == original, "move preserves value");

    // Assignment replaces the whole value; the source object is unaffected.
    auto target = approved_decision();
    target = original;
    check(target == original && !target.is_approved(), "copy assignment replaces whole value");
    target = approved_decision();
    check(original == rejected_decision(), "original unchanged after target reassigned");

    const auto request = ExecutionRequestIssuer::issue(header(20), d::OrderId{3001},
                                                       approved_decision(), d::Timestamp{5'500})
                             .value();
    const auto request_copy = request;
    check(request_copy == request && request_copy.terms() == request.terms(),
          "execution request copies are identical");

    const auto result =
        d::MarketState::create(header(11), d::InstrumentId{101}, std::nullopt, d::Timestamp{1},
                               d::Duration{-1}, d::MarketValidity{false, false, false});
    check(!result.has_value(), "failed construction yields no object");
}

// ---------------------------------------------------------------------------
// Enum completeness against the documents
// ---------------------------------------------------------------------------

struct TableRow {
    std::string name;
    std::vector<std::string> cells;
};

std::string trim(std::string s)
{
    const auto first = s.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    return s.substr(first, s.find_last_not_of(' ') - first + 1);
}

// Rows of the table under `heading` whose first cell is a backticked name.
std::vector<TableRow> read_table(const std::string& path, std::string_view heading)
{
    std::vector<TableRow> rows;
    std::ifstream in(path);
    if (!in) {
        check(false, "open " + path);
        return rows;
    }
    bool in_section = false;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("## ", 0) == 0) {
            in_section = line == heading;
            continue;
        }
        if (!in_section || line.rfind("| `", 0) != 0) {
            continue;
        }
        TableRow row;
        std::size_t start = 1;
        for (std::size_t bar = line.find('|', start); bar != std::string::npos;
             bar = line.find('|', start)) {
            row.cells.push_back(trim(line.substr(start, bar - start)));
            start = bar + 1;
        }
        const std::string& first = row.cells.empty() ? std::string{} : row.cells.front();
        if (first.size() >= 2 && first.front() == '`' && first.back() == '`') {
            row.name = first.substr(1, first.size() - 2);
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

template <typename Enum, std::size_t N>
void check_names(const std::vector<TableRow>& rows, const std::array<Enum, N>& table,
                 const std::string& what)
{
    bool same = rows.size() == N;
    for (std::size_t i = 0; same && i < N; ++i) {
        same = rows[i].name == d::to_string(table[i]);
    }
    check(same, what + ": enum names equal the documented table, in order");
    if (!same) {
        std::fprintf(stderr, "      documented %zu names, enum has %zu\n", rows.size(), N);
    }
}

void test_enum_completeness(const std::string& docs)
{
    const auto codes = read_table(docs + "/risk/rejection-taxonomy.md", "## 2. Codes");
    check(codes.size() == 22, "rejection taxonomy documents 22 codes");
    check_names(codes, d::all_rejection_codes, "RejectionCode");

    const auto order_states =
        read_table(docs + "/architecture/order-state-machine.md", "## 1. States");
    check(order_states.size() == 14, "order state machine documents 14 states");
    check_names(order_states, d::all_order_states, "OrderState");
    bool terminal_matches = order_states.size() == d::all_order_states.size();
    for (std::size_t i = 0; terminal_matches && i < order_states.size(); ++i) {
        const auto& cells = order_states[i].cells;
        terminal_matches =
            cells.size() >= 3 && (cells[2] == "Yes") == d::is_terminal(d::all_order_states[i]);
    }
    check(terminal_matches, "is_terminal equals the documented Terminal column");

    const auto global_states =
        read_table(docs + "/architecture/trading-state-machine.md", "## 1. States");
    check(global_states.size() == 11, "trading state machine documents 11 states");
    check_names(global_states, d::all_global_trading_states, "GlobalTradingState");
    int future = 0;
    for (const auto s : d::all_global_trading_states) {
        future += d::is_future_unauthorized(s) ? 1 : 0;
    }
    check(future == 2 && d::is_future_unauthorized(d::GlobalTradingState::LIMITED_LIVE) &&
              d::is_future_unauthorized(d::GlobalTradingState::LIVE),
          "only LIMITED_LIVE and LIVE are marked future/unauthorized");

    check(d::to_string(d::Side::BUY) == "BUY" && d::to_string(d::Side::SELL) == "SELL" &&
              d::to_string(d::OrderType::LIMIT) == "LIMIT" &&
              d::to_string(d::OrderType::MARKET) == "MARKET" &&
              d::to_string(d::TimeInForce::DAY) == "DAY" &&
              d::to_string(d::TimeInForce::IOC) == "IOC" &&
              d::to_string(d::TimeInForce::GTC) == "GTC" &&
              d::to_string(d::RiskDecisionType::APPROVED) == "APPROVED" &&
              d::to_string(d::RiskDecisionType::REJECTED) == "REJECTED",
          "ticket enum names");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: domain_contracts_test <docs directory>\n");
        return 2;
    }
    const std::string docs = argv[1];

    test_price_parse_and_format();
    test_price_arithmetic();
    test_quantity_time_ids();
    test_header();
    test_market_contracts();
    test_strategy_intent();
    test_order_terms_and_intent();
    test_risk_decision();
    test_execution_request();
    test_order_event_position_reconciliation_audit();
    test_copy_move_semantics();
    test_enum_completeness(docs);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("domain_contracts_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
