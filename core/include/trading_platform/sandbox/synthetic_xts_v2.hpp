#pragma once

// Synthetic Symphony XTS v2 execution model (TPLAT-054; ADR-0003 D12-D14 as
// amended by ADR-0003 Addendum 1: Symphony XTS is the sole execution venue and
// DhanHQ v2 is a market data source only, so no Dhan execution model exists).
//
// SyntheticXtsV2 is an offline, in-memory stand-in for the venue. It is NOT a
// broker's certified sandbox and does not satisfy TPLAT-044 section 7 item 2.
// It implements execution::ExecutionPort and orchestration::OrderQueryPort and
// is built on adapters::SimulatedMatcher, which it owns (composition). Only
// tests may depend on it (scripts/check_dependency_direction.py, target
// xts_sandbox).
//
// Every broker behaviour below is a hypothesis. Each one is a switchable
// fixture flag labelled UNCONFIRMED that cites its open question in
// docs/compliance/open-questions.md and its item in
// docs/compliance/broker-outreach/symphony-xts-v2-questionnaire.md
// (flag_citations). No value of any flag is the confirmed behaviour; the
// value 0 of each mode is only one possibility.
//
//   response_latency (Q04)  Added to the delay of every scripted venue
//       response (submit and cancel responses).
//   rate_limit (Q03)        At most max_actions_per_window accepted actions
//       (submits and cancels together) in any trailing rate_window. Over the
//       limit, a cancel is always refused; a submit is refused (REFUSE_CALL)
//       or accepted and answered by a REJECT after the response latency
//       (REJECT_ORDER). A refusal is reported as VENUE_UNREACHABLE: nothing
//       was accepted, and it does not latch (ExecutionError has no
//       rate-limit value; the TPLAT-054 gate kept execution_port.hpp
//       unchanged). Refused calls do not count toward the window.
//   fill_ids (Q05, Q07)     PER_FILL gives every fill the synthetic venue fill
//       identifier "XTS-TRD-<client order ID>-<n>", where n counts the
//       order's distinct fills from 1; a redelivered fill (identical event)
//       keeps its identifier. PER_ORDER gives every fill of an order the
//       same identifier ("XTS-TRD-<client order ID>-1"): the identifier is
//       not unique per fill. ABSENT gives no identifier. The format is
//       synthetic, not the venue's.
//   query (Q06)             AUTHORITATIVE answers with the venue's record (the
//       matcher's query, its scripted query faults included). UNSUPPORTED
//       answers every query UNAVAILABLE. LAGGING answers NOT_FOUND until
//       query_visibility_lag after the submit, then as AUTHORITATIVE.
//   cancel (Q08)            The venue's answer to a cancel, after the response
//       latency: CONFIRM (CANCEL_CONFIRMED), REJECT (CANCEL_REJECTED), or
//       SILENT (the venue cancels the order, but the confirmation is lost).
//
// Scripts. The caller scripts each order's venue responses with
// script_order() before its submit, as for the matcher, but without the
// cancel responses: those come from the cancel flag. The sandbox registers
// the script at the matcher when the submit reaches the venue (so an order
// rejected by the rate limit gets a REJECT script instead); a script the
// matcher refuses is therefore reported by submit(), and nothing is
// accepted. A submit the matcher refuses after taking the script (for
// example VENUE_UNREACHABLE while disconnected) may be retried with the same
// script; a retry that would need the other script (the rate-limit decision
// changed) is refused with SCRIPT_DUPLICATE. An order whose request is lost
// (REQUEST_LOST) has no cancel responses: a cancel for it is refused
// (CANCEL_NOT_SCRIPTED).
//
// Events. Every event comes from the matcher, in its order and with its
// identity; the sandbox only adds the venue fill identifier to fills. The
// matcher's digest() therefore covers the events without the identifiers.
//
// Time. The sandbox reads the injected clock once per submit, cancel, and
// query, in addition to the matcher's own reading (use a clock without an
// auto-step). Rate windows and query visibility use that reading.
//
// Fail closed. An allocation failure or an event the domain refuses latches
// the sandbox: every later call fails (ADAPTER_FAILED, or UNAVAILABLE for a
// query). No file or network I/O, no ambient time, no randomness, no
// threads, no assert. Not thread-safe.

#include <trading_platform/adapters/simulated_matcher.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>
#include <trading_platform/execution/execution_port.hpp>
#include <trading_platform/orchestration/orchestration.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string_view>
#include <variant>
#include <vector>

namespace trading_platform::sandbox {

// ---------------------------------------------------------------------------
// Fixture flags (every one UNCONFIRMED)
// ---------------------------------------------------------------------------

inline constexpr std::string_view unconfirmed_label = "UNCONFIRMED";

// Numeric values are fixed; never change or reuse them.
enum class RateLimitMode : std::uint8_t {
    NONE = 0,          // No limit.
    REFUSE_CALL = 1,   // A submit over the limit is refused (VENUE_UNREACHABLE).
    REJECT_ORDER = 2,  // A submit over the limit is accepted, then rejected.
};

enum class FillIdMode : std::uint8_t {
    PER_FILL = 0,   // A distinct identifier per fill.
    PER_ORDER = 1,  // One identifier for every fill of an order.
    ABSENT = 2,     // No identifier.
};

enum class QueryMode : std::uint8_t {
    AUTHORITATIVE = 0,  // The venue's record.
    UNSUPPORTED = 1,    // Always UNAVAILABLE.
    LAGGING = 2,        // NOT_FOUND until query_visibility_lag after the submit.
};

enum class CancelMode : std::uint8_t {
    CONFIRM = 0,  // CANCEL_CONFIRMED.
    REJECT = 1,   // CANCEL_REJECTED.
    SILENT = 2,   // Cancelled at the venue; the confirmation is lost.
};

inline constexpr std::uint8_t rate_limit_mode_count = 3;
inline constexpr std::uint8_t fill_id_mode_count = 3;
inline constexpr std::uint8_t query_mode_count = 3;
inline constexpr std::uint8_t cancel_mode_count = 3;

constexpr std::string_view to_string(RateLimitMode v) noexcept
{
    switch (v) {
    case RateLimitMode::NONE:
        return "NONE";
    case RateLimitMode::REFUSE_CALL:
        return "REFUSE_CALL";
    case RateLimitMode::REJECT_ORDER:
        return "REJECT_ORDER";
    }
    return "INVALID";
}

constexpr std::string_view to_string(FillIdMode v) noexcept
{
    switch (v) {
    case FillIdMode::PER_FILL:
        return "PER_FILL";
    case FillIdMode::PER_ORDER:
        return "PER_ORDER";
    case FillIdMode::ABSENT:
        return "ABSENT";
    }
    return "INVALID";
}

constexpr std::string_view to_string(QueryMode v) noexcept
{
    switch (v) {
    case QueryMode::AUTHORITATIVE:
        return "AUTHORITATIVE";
    case QueryMode::UNSUPPORTED:
        return "UNSUPPORTED";
    case QueryMode::LAGGING:
        return "LAGGING";
    }
    return "INVALID";
}

constexpr std::string_view to_string(CancelMode v) noexcept
{
    switch (v) {
    case CancelMode::CONFIRM:
        return "CONFIRM";
    case CancelMode::REJECT:
        return "REJECT";
    case CancelMode::SILENT:
        return "SILENT";
    }
    return "INVALID";
}

// The fixture flags, for their citations.
enum class FixtureFlag : std::uint8_t {
    RESPONSE_LATENCY = 0,
    RATE_LIMIT = 1,
    FILL_IDS = 2,
    QUERY = 3,
    CANCEL = 4,
};

inline constexpr std::uint8_t fixture_flag_count = 5;

// One flag's label and sources: the open questions it stands for and the
// questionnaire items that ask the venue about it.
struct FlagCitation {
    FixtureFlag flag;
    std::string_view name;
    std::string_view label;
    std::array<std::string_view, 2> open_questions;  // An empty second entry is unused.
    std::array<std::string_view, 2> questionnaire_items;
};

inline constexpr std::array<FlagCitation, fixture_flag_count> flag_citations{{
    {FixtureFlag::RESPONSE_LATENCY,
     "response_latency",
     unconfirmed_label,
     {"Q04", ""},
     {"XTS-04", ""}},
    {FixtureFlag::RATE_LIMIT, "rate_limit", unconfirmed_label, {"Q03", ""}, {"XTS-07", ""}},
    {FixtureFlag::FILL_IDS, "fill_ids", unconfirmed_label, {"Q05", "Q07"}, {"XTS-01", "XTS-02"}},
    {FixtureFlag::QUERY, "query", unconfirmed_label, {"Q06", ""}, {"XTS-08", ""}},
    {FixtureFlag::CANCEL, "cancel", unconfirmed_label, {"Q08", ""}, {"XTS-11", "XTS-12"}},
}};

// The venue behaviour of one sandbox. Every field must be given: there are no
// defaults, because no value is confirmed.
struct XtsFixture {
    domain::Duration response_latency;      // Q04; not negative.
    RateLimitMode rate_limit;               // Q03.
    std::uint32_t max_actions_per_window;   // Q03; positive unless NONE, else 0.
    domain::Duration rate_window;           // Q03; positive unless NONE, else 0.
    FillIdMode fill_ids;                    // Q05, Q07.
    QueryMode query;                        // Q06.
    domain::Duration query_visibility_lag;  // Q06; positive if LAGGING, else 0.
    CancelMode cancel;                      // Q08.

    friend bool operator==(const XtsFixture&, const XtsFixture&) = default;
};

// Why a fixture or identity was refused. Numeric values are fixed.
enum class FixtureError : std::uint8_t {
    NEGATIVE_LATENCY = 0,   // response_latency is negative.
    UNDEFINED_MODE = 1,     // A mode is not one of its enumerators.
    RATE_LIMIT_FIELDS = 2,  // Limit fields do not fit the rate-limit mode.
    VISIBILITY_FIELDS = 3,  // query_visibility_lag does not fit the query mode.
    INVALID_IDENTITY = 4,   // An identity field is not valid.
};

inline constexpr std::uint8_t fixture_error_count = 5;

constexpr std::string_view to_string(FixtureError v) noexcept
{
    switch (v) {
    case FixtureError::NEGATIVE_LATENCY:
        return "NEGATIVE_LATENCY";
    case FixtureError::UNDEFINED_MODE:
        return "UNDEFINED_MODE";
    case FixtureError::RATE_LIMIT_FIELDS:
        return "RATE_LIMIT_FIELDS";
    case FixtureError::VISIBILITY_FIELDS:
        return "VISIBILITY_FIELDS";
    case FixtureError::INVALID_IDENTITY:
        return "INVALID_IDENTITY";
    }
    return "INVALID";
}

// nullopt if the fixture is usable; otherwise the first problem, in the order
// of FixtureError.
std::optional<FixtureError> check_fixture(const XtsFixture& fixture) noexcept;

// ---------------------------------------------------------------------------
// Scripts and counters
// ---------------------------------------------------------------------------

// The venue's responses to one order's submit, as adapters::OrderScript
// without the cancel responses (they come from the cancel flag). Delays are
// before the response latency.
struct XtsOrderScript {
    std::vector<adapters::ScriptedEvent> on_submit;
    adapters::SubmitFate fate = adapters::SubmitFate::DELIVERED;
    std::vector<adapters::ScriptedQuery> on_query;
    bool adversarial = false;
};

// Running totals since the sandbox was created.
struct XtsCounters {
    std::uint64_t submits_accepted = 0;
    std::uint64_t submits_refused_by_rate_limit = 0;
    std::uint64_t orders_rejected_by_rate_limit = 0;
    std::uint64_t cancels_accepted = 0;
    std::uint64_t cancels_refused_by_rate_limit = 0;
    std::uint64_t fills_delivered = 0;
    std::uint64_t fill_ids_attached = 0;
    std::uint64_t queries = 0;
    std::uint64_t queries_unsupported = 0;  // Answered UNAVAILABLE by the query flag.
    std::uint64_t queries_not_visible = 0;  // Answered NOT_FOUND by the visibility lag.

    friend constexpr bool operator==(const XtsCounters&, const XtsCounters&) = default;
};

// ---------------------------------------------------------------------------
// SyntheticXtsV2
// ---------------------------------------------------------------------------

class SyntheticXtsV2 final : public execution::ExecutionPort, public orchestration::OrderQueryPort {
  public:
    // The fixture's problem, or INVALID_IDENTITY, or the sandbox. The clock
    // must outlive the sandbox; it is only read.
    static std::variant<SyntheticXtsV2, FixtureError>
    create(const domain::Clock& clock, adapters::SimulatedMatcherIdentity identity,
           const XtsFixture& fixture) noexcept;

    // Registers the venue's responses for one client order ID, before its
    // submit. UNKNOWN_ORDER if the ID is invalid; SCRIPT_DUPLICATE if it
    // already has a script or was submitted; TIME_OVERFLOW if a delay plus
    // the response latency overflows; ADAPTER_FAILED once latched.
    [[nodiscard]] std::optional<execution::ExecutionError>
    script_order(domain::OrderId client_order_id, XtsOrderScript script) noexcept;

    [[nodiscard]] std::optional<execution::ExecutionError>
    submit(const domain::ExecutionRequest& request) noexcept override;

    [[nodiscard]] std::optional<execution::ExecutionError>
    request_cancel(domain::OrderId client_order_id) noexcept override;

    [[nodiscard]] execution::EventBatch advance_to(domain::Timestamp now) noexcept override;

    [[nodiscard]] orchestration::OrderQueryAnswer
    query_order(domain::OrderId client_order_id) noexcept override;

    // The matcher's connection controls and venue view, unchanged.
    [[nodiscard]] std::optional<execution::ExecutionError> disconnect() noexcept;
    [[nodiscard]] std::optional<execution::ExecutionError> reconnect() noexcept;
    [[nodiscard]] std::optional<execution::ExecutionError> restart() noexcept;
    [[nodiscard]] std::variant<adapters::VenueView, execution::ExecutionError>
    query_venue() noexcept;

    const XtsFixture& fixture() const noexcept { return fixture_; }
    const XtsCounters& counters() const noexcept { return counters_; }
    const adapters::SimulatedMatcher& matcher() const noexcept { return matcher_; }
    bool failed() const noexcept { return failure_.has_value(); }
    std::optional<execution::ExecutionError> failure() const noexcept { return failure_; }

  private:
    SyntheticXtsV2(const domain::Clock& clock, adapters::SimulatedMatcher matcher,
                   const XtsFixture& fixture) noexcept;

    execution::ExecutionError latch(execution::ExecutionError error) noexcept;
    // Drops actions older than the window and says whether one more is over
    // the limit. May throw std::bad_alloc.
    bool over_limit(domain::Timestamp now);
    // The matcher script for an order: the caller's responses, or a REJECT if
    // `rejected`, with the cancel responses of the cancel flag.
    adapters::OrderScript matcher_script(const XtsOrderScript& script, bool rejected) const;
    // The fill's event with the venue fill identifier of the fill-ID flag.
    // May throw std::bad_alloc.
    std::optional<domain::OrderEvent> with_fill_id(const domain::OrderEvent& event);

    const domain::Clock* clock_;
    adapters::SimulatedMatcher matcher_;
    XtsFixture fixture_;

    std::map<std::uint64_t, XtsOrderScript> scripts_;
    std::map<std::uint64_t, domain::Timestamp> submitted_at_;
    // Orders whose script the matcher holds, and whether it is the REJECT one.
    std::map<std::uint64_t, bool> registered_;
    std::deque<domain::Timestamp> actions_;
    // Per order: the fill number given to each fill event ID.
    std::map<std::uint64_t, std::map<std::uint64_t, std::uint64_t>> fill_numbers_;
    XtsCounters counters_;
    std::optional<execution::ExecutionError> failure_;
};

}  // namespace trading_platform::sandbox
