#pragma once

// Offline Symphony XTS v2 Socket.IO translation layer (TPLAT-062; ADR-0004
// E1-E3, E5, E6; broker-adapter spec sections 2, 4.2, 5, and 7).
//
// Pure translation between the platform's types and the decoded frames of the
// Interactive order stream: the subscription value for one connection, order
// status events, trade (fill) events, and connection signals. It does nothing
// else: it opens no connection (frames come from a SocketIoTransportPort that
// its caller owns), performs no I/O, reads time only from an injected
// domain::Clock, uses runtime checks only (no assert), journals nothing, and
// writes no text. Every error is an XtsSocketIoError value, so no session
// token or payload can reach an error message.
//
// Everything venue-specific is a hypothesis ([H]). Each wire name and value
// below is UNCONFIRMED and cites its open question
// (docs/compliance/open-questions.md) and questionnaire item
// (docs/compliance/broker-outreach/symphony-xts-v2-questionnaire.md) in
// socketio_wire_citations. A confirmed answer changes a cited item; it never
// silently changes behaviour (ADR-0004 E1). The namespace, the order and trade
// event names, the order-identifier prefix, the producer, the heartbeat
// timeout, and the payload limit are injected through XtsSocketIoConfig at run
// time; none is written here (ADR-0004 E3). The types below are separate from
// the REST layer's (TPLAT-062 Gate 0 B3): neither adapter links the other.
//
// Translation (TPLAT-062 Gate 0 B4, B8):
//   - Order status events: New is ACK, Rejected is REJECT, Cancelled is
//     CANCEL_CONFIRMED, Expired is EXPIRY. PendingNew, PendingCancel,
//     PartiallyFilled, and Filled are informational: no event (fills come
//     from trade events only, so a fill is never counted twice).
//   - Trade events: PARTIAL_FILL when the cumulative quantity is below the
//     order quantity, FULL_FILL when it equals it. The venue fill identifier
//     is copied byte for byte from the trade identifier (ADR-0004 E6); a
//     missing, empty, non-printable, or oversized one fails closed and is never
//     truncated or made up.
//   - Every event gets a header from the configured producer and a translator
//     sequence that starts at the configured first sequence (failing closed
//     on exhaustion); its event time and production
//     time are the injected clock's reading.
//   - The venue order identifier is a JSON integer (Interactive builds before
//     change log 1.160) or a JSON string of canonical decimal digits (1.160
//     and later); both give the same canonical text (TPLAT-087).
//   - Venue times (TPLAT-087) are information only. For an emitted event the
//     exchange time (order and trade events) and the last execution time
//     (trade events) are parsed by parse_xts_venue_time with the configured
//     venue clock offset and carried in FrameTranslation, never in the
//     domain event. A missing or unreadable venue time leaves the event
//     unchanged and is counted (venue_time_counts); it is never a refusal.
//
// Fail closed (broker-adapter spec sections 4.2, 5.1, 5.2):
//   - Parsing is strict JSON (RFC 8259; duplicate member names, trailing
//     data, invalid UTF-8, and nesting deeper than socketio_json_max_depth
//     are malformed). A missing required field, a wrong type, an unknown
//     status, an out-of-range or inexact number, or an inconsistent trade is
//     an error; nothing is guessed. Members that are not read are ignored.
//   - A frame that names a platform order but cannot be read is
//     OUTCOME_UNKNOWN for that order (query or reconciliation required). A
//     frame that names no platform order (unreadable, an unknown event, or an
//     order this platform did not send) is a stream gap.
//   - A disconnect, a heartbeat silence longer than the configured timeout, an
//     unannounced reconnect, or any frame outside an open connection is a
//     stream gap: StreamSignal GAP_RECONCILIATION_REQUIRED. After a gap no
//     frame is translated until the transport reports a new connection.
//   - A clock reading earlier than one already seen, or sequence exhaustion,
//     latches the translator: that call and every later call report a gap.
//
// Not thread-safe. Allocation failure is reported as RESOURCE_EXHAUSTED.

#include <trading_platform/adapters/socketio_transport_port.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/contracts.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace trading_platform::adapters {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class XtsSocketIoError : std::uint8_t {
    CONFIG_NAMESPACE_INVALID = 0,      // Empty, too long, or not printable non-space ASCII.
    CONFIG_EVENT_NAME_INVALID = 1,     // An event name is invalid, or the two are equal.
    CONFIG_PREFIX_INVALID = 2,         // Not 1..max_socketio_prefix_size letters and digits.
    CONFIG_IDENTITY_INVALID = 3,       // The producer ID or the first sequence is zero.
    CONFIG_HEARTBEAT_INVALID = 4,      // The heartbeat timeout is not positive.
    CONFIG_PAYLOAD_LIMIT_INVALID = 5,  // Zero or above max_socketio_payload_limit.
    NOT_CONNECTED = 6,                 // A frame outside an open connection.
    DISCONNECTED = 7,                  // The transport reported the connection lost.
    HEARTBEAT_TIMEOUT = 8,             // Silence longer than the heartbeat timeout.
    RECONNECTED = 9,                   // A new connection without a reported loss.
    FRAME_KIND_INVALID = 10,           // A frame kind outside SocketIoFrameKind.
    EVENT_UNKNOWN = 11,                // An event name other than the two configured.
    PAYLOAD_TOO_LARGE = 12,            // Payload longer than max_payload_bytes.
    PAYLOAD_MALFORMED = 13,            // Not strict JSON, or not a JSON object.
    FIELD_MISSING = 14,                // A required member is absent.
    FIELD_TYPE_MISMATCH = 15,          // A member has the wrong JSON type.
    FIELD_VALUE_INVALID = 16,          // Empty, out of range, inexact, or not printable.
    STATUS_UNKNOWN = 17,               // An order status outside xts_stream_statuses.
    TRADE_INCONSISTENT = 18,           // Trade quantities contradict each other.
    FILL_ID_INVALID = 19,              // Empty, non-printable, or longer than VenueFillId.
    FOREIGN_ORDER = 20,                // The order identifier was not derived by this platform.
    SEQUENCE_EXHAUSTED = 21,           // No further event identity (latches).
    CLOCK_REGRESSION = 22,             // The clock went backwards (latches).
    TRANSLATOR_FAILED = 23,            // An earlier error latched; every call fails.
    RESOURCE_EXHAUSTED = 24,           // Allocation failed.
    CONTRACT_REJECTED = 25,            // The domain refused the event (latches).
    CONFIG_CLOCK_OFFSET_INVALID = 26,  // Venue clock offset absent or beyond 14 hours.
};

inline constexpr std::uint8_t xts_socketio_error_count = 27;

constexpr std::string_view to_string(XtsSocketIoError v) noexcept
{
    switch (v) {
    case XtsSocketIoError::CONFIG_NAMESPACE_INVALID:
        return "CONFIG_NAMESPACE_INVALID";
    case XtsSocketIoError::CONFIG_EVENT_NAME_INVALID:
        return "CONFIG_EVENT_NAME_INVALID";
    case XtsSocketIoError::CONFIG_PREFIX_INVALID:
        return "CONFIG_PREFIX_INVALID";
    case XtsSocketIoError::CONFIG_IDENTITY_INVALID:
        return "CONFIG_IDENTITY_INVALID";
    case XtsSocketIoError::CONFIG_HEARTBEAT_INVALID:
        return "CONFIG_HEARTBEAT_INVALID";
    case XtsSocketIoError::CONFIG_PAYLOAD_LIMIT_INVALID:
        return "CONFIG_PAYLOAD_LIMIT_INVALID";
    case XtsSocketIoError::NOT_CONNECTED:
        return "NOT_CONNECTED";
    case XtsSocketIoError::DISCONNECTED:
        return "DISCONNECTED";
    case XtsSocketIoError::HEARTBEAT_TIMEOUT:
        return "HEARTBEAT_TIMEOUT";
    case XtsSocketIoError::RECONNECTED:
        return "RECONNECTED";
    case XtsSocketIoError::FRAME_KIND_INVALID:
        return "FRAME_KIND_INVALID";
    case XtsSocketIoError::EVENT_UNKNOWN:
        return "EVENT_UNKNOWN";
    case XtsSocketIoError::PAYLOAD_TOO_LARGE:
        return "PAYLOAD_TOO_LARGE";
    case XtsSocketIoError::PAYLOAD_MALFORMED:
        return "PAYLOAD_MALFORMED";
    case XtsSocketIoError::FIELD_MISSING:
        return "FIELD_MISSING";
    case XtsSocketIoError::FIELD_TYPE_MISMATCH:
        return "FIELD_TYPE_MISMATCH";
    case XtsSocketIoError::FIELD_VALUE_INVALID:
        return "FIELD_VALUE_INVALID";
    case XtsSocketIoError::STATUS_UNKNOWN:
        return "STATUS_UNKNOWN";
    case XtsSocketIoError::TRADE_INCONSISTENT:
        return "TRADE_INCONSISTENT";
    case XtsSocketIoError::FILL_ID_INVALID:
        return "FILL_ID_INVALID";
    case XtsSocketIoError::FOREIGN_ORDER:
        return "FOREIGN_ORDER";
    case XtsSocketIoError::SEQUENCE_EXHAUSTED:
        return "SEQUENCE_EXHAUSTED";
    case XtsSocketIoError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case XtsSocketIoError::TRANSLATOR_FAILED:
        return "TRANSLATOR_FAILED";
    case XtsSocketIoError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    case XtsSocketIoError::CONTRACT_REJECTED:
        return "CONTRACT_REJECTED";
    case XtsSocketIoError::CONFIG_CLOCK_OFFSET_INVALID:
        return "CONFIG_CLOCK_OFFSET_INVALID";
    }
    return "INVALID";
}

// A value, or why there is none. Reading the value of a failure (or the error
// of a value) is a programming error and aborts in every build mode.
template <typename T> class XtsSocketIoResult {
  public:
    XtsSocketIoResult(T value) : state_{std::move(value)} {}
    XtsSocketIoResult(XtsSocketIoError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    XtsSocketIoError error() const
    {
        const XtsSocketIoError* e = std::get_if<XtsSocketIoError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, XtsSocketIoError> state_;
};

// ---------------------------------------------------------------------------
// Opaque session token (ADR-0004 E5)
// ---------------------------------------------------------------------------

class XtsSocketIoTranslator;

// The Interactive session token, passed in by the caller. It has no accessor,
// no conversion to text, and no comparison: only XtsSocketIoTranslator reads
// it, to place it in a subscription. Its storage is overwritten on
// destruction and when moved from. This class never reads a token from
// anywhere; obtaining a real one is live work (ADR-0004 E5; TPLAT-044
// section 7).
class XtsSocketIoSessionToken {
  public:
    static constexpr std::size_t max_size = 4096;

    // 1..max_size printable, non-space ASCII characters (0x21-0x7E).
    static std::optional<XtsSocketIoSessionToken> create(std::string value) noexcept
    {
        bool valid = !value.empty() && value.size() <= max_size;
        for (const char c : value) {
            valid = valid && c >= '!' && c <= '~';
        }
        if (!valid) {
            wipe(value);
            return std::nullopt;
        }
        return XtsSocketIoSessionToken{std::move(value)};
    }

    XtsSocketIoSessionToken(const XtsSocketIoSessionToken&) = default;
    XtsSocketIoSessionToken& operator=(const XtsSocketIoSessionToken& other)
    {
        if (this != &other) {
            wipe(value_);
            value_ = other.value_;
        }
        return *this;
    }
    XtsSocketIoSessionToken(XtsSocketIoSessionToken&& other) noexcept
        : value_{std::move(other.value_)}
    {
        wipe(other.value_);
    }
    XtsSocketIoSessionToken& operator=(XtsSocketIoSessionToken&& other) noexcept
    {
        if (this != &other) {
            wipe(value_);
            value_ = std::move(other.value_);
            wipe(other.value_);
        }
        return *this;
    }
    ~XtsSocketIoSessionToken() { wipe(value_); }

  private:
    explicit XtsSocketIoSessionToken(std::string value) noexcept : value_{std::move(value)} {}

    static void wipe(std::string& s) noexcept
    {
        volatile char* p = s.data();
        for (std::size_t i = 0; i < s.size(); ++i) {
            p[i] = '\0';
        }
        s.clear();
    }

    friend class XtsSocketIoTranslator;

    std::string value_;
};

// ---------------------------------------------------------------------------
// Wire hypotheses (every one UNCONFIRMED)
// ---------------------------------------------------------------------------

inline constexpr std::string_view socketio_unconfirmed_label = "UNCONFIRMED";

namespace xts_stream_wire {

// Connection authentication parameter (Q01, Q02; XTS-20, XTS-21).
inline constexpr std::string_view token_parameter = "token";
// Order status event members (Q05, Q07; XTS-08, XTS-09, XTS-10).
inline constexpr std::string_view app_order_id = "AppOrderID";
inline constexpr std::string_view order_unique_identifier = "OrderUniqueIdentifier";
inline constexpr std::string_view order_status = "OrderStatus";
// Order status vocabulary (Q07; XTS-09).
inline constexpr std::string_view status_pending_new = "PendingNew";
inline constexpr std::string_view status_new = "New";
inline constexpr std::string_view status_partially_filled = "PartiallyFilled";
inline constexpr std::string_view status_filled = "Filled";
inline constexpr std::string_view status_rejected = "Rejected";
inline constexpr std::string_view status_pending_cancel = "PendingCancel";
inline constexpr std::string_view status_cancelled = "Cancelled";
inline constexpr std::string_view status_expired = "Expired";
// Trade event members: the fill identifier (Q05, Q07; XTS-01, XTS-02) and
// the fill and order quantities and fill price (Q07; XTS-03).
inline constexpr std::string_view execution_id = "ExecutionID";
inline constexpr std::string_view last_traded_quantity = "LastTradedQuantity";
inline constexpr std::string_view last_traded_price = "LastTradedPrice";
inline constexpr std::string_view cumulative_quantity = "CumulativeQuantity";
inline constexpr std::string_view order_quantity = "OrderQuantity";
// Venue times, information only (Q04, Q07; XTS-04, XTS-03; change log
// 1.160-1.162 sections 1.2 and 1.6): the exchange time on order and trade
// events, and the last execution time on trade events.
inline constexpr std::string_view exchange_transact_time = "ExchangeTransactTime";
inline constexpr std::string_view last_execution_transact_time = "LastExecutionTransactTime";

}  // namespace xts_stream_wire

// One wire name or value, its label, the open questions it stands for, and
// the questionnaire items that ask the venue about it. An empty second entry
// is unused.
struct SocketIoWireCitation {
    std::string_view name;
    std::string_view label;
    std::array<std::string_view, 2> open_questions;
    std::array<std::string_view, 2> questionnaire_items;
};

inline constexpr std::size_t socketio_wire_citation_count = 19;

inline constexpr std::array<SocketIoWireCitation, socketio_wire_citation_count>
    socketio_wire_citations{{
        {xts_stream_wire::token_parameter,
         socketio_unconfirmed_label,
         {"Q01", "Q02"},
         {"XTS-20", "XTS-21"}},
        {xts_stream_wire::app_order_id,
         socketio_unconfirmed_label,
         {"Q05", "Q07"},
         {"XTS-08", "XTS-12"}},
        {xts_stream_wire::order_unique_identifier,
         socketio_unconfirmed_label,
         {"Q05", "Q07"},
         {"XTS-10", ""}},
        {xts_stream_wire::order_status, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
        {xts_stream_wire::status_pending_new,
         socketio_unconfirmed_label,
         {"Q07", ""},
         {"XTS-09", ""}},
        {xts_stream_wire::status_new, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
        {xts_stream_wire::status_partially_filled,
         socketio_unconfirmed_label,
         {"Q07", ""},
         {"XTS-09", ""}},
        {xts_stream_wire::status_filled, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
        {xts_stream_wire::status_rejected, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
        {xts_stream_wire::status_pending_cancel,
         socketio_unconfirmed_label,
         {"Q07", "Q08"},
         {"XTS-09", "XTS-12"}},
        {xts_stream_wire::status_cancelled,
         socketio_unconfirmed_label,
         {"Q07", "Q08"},
         {"XTS-09", "XTS-12"}},
        {xts_stream_wire::status_expired, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
        {xts_stream_wire::execution_id,
         socketio_unconfirmed_label,
         {"Q05", "Q07"},
         {"XTS-01", "XTS-02"}},
        {xts_stream_wire::last_traded_quantity,
         socketio_unconfirmed_label,
         {"Q07", ""},
         {"XTS-03", ""}},
        {xts_stream_wire::last_traded_price,
         socketio_unconfirmed_label,
         {"Q07", ""},
         {"XTS-03", ""}},
        {xts_stream_wire::cumulative_quantity,
         socketio_unconfirmed_label,
         {"Q07", ""},
         {"XTS-03", ""}},
        {xts_stream_wire::order_quantity, socketio_unconfirmed_label, {"Q07", ""}, {"XTS-03", ""}},
        {xts_stream_wire::exchange_transact_time,
         socketio_unconfirmed_label,
         {"Q04", "Q07"},
         {"XTS-04", "XTS-03"}},
        {xts_stream_wire::last_execution_transact_time,
         socketio_unconfirmed_label,
         {"Q04", "Q07"},
         {"XTS-03", "XTS-04"}},
    }};

// Venue order status on the stream and the order event it is translated to,
// if any (Q07; XTS-09; TPLAT-062 Gate 0 B4). A status not listed is
// STATUS_UNKNOWN. Modification statuses have no hypothesis (Q20; XTS-15) and
// are therefore unknown; so is any cancel outcome not listed (no cancel
// rejection status is hypothesised: Q08; XTS-11, XTS-13).
struct XtsStreamStatusMapping {
    std::string_view wire;
    bool emits_event;
    domain::OrderEventType event;  // Meaningful only when emits_event.
};

inline constexpr std::size_t xts_stream_status_count = 8;

inline constexpr std::array<XtsStreamStatusMapping, xts_stream_status_count> xts_stream_statuses{{
    {xts_stream_wire::status_pending_new, false, domain::OrderEventType::ACK},
    {xts_stream_wire::status_new, true, domain::OrderEventType::ACK},
    {xts_stream_wire::status_partially_filled, false, domain::OrderEventType::ACK},
    {xts_stream_wire::status_filled, false, domain::OrderEventType::ACK},
    {xts_stream_wire::status_rejected, true, domain::OrderEventType::REJECT},
    {xts_stream_wire::status_pending_cancel, false, domain::OrderEventType::ACK},
    {xts_stream_wire::status_cancelled, true, domain::OrderEventType::CANCEL_CONFIRMED},
    {xts_stream_wire::status_expired, true, domain::OrderEventType::EXPIRY},
}};

// Strict-JSON nesting limit.
inline constexpr std::size_t socketio_json_max_depth = 16;

// ---------------------------------------------------------------------------
// Injected configuration (ADR-0004 E3)
// ---------------------------------------------------------------------------

// Limits on configuration values.
inline constexpr std::int64_t max_venue_clock_offset_ns = 14LL * 3'600 * 1'000'000'000;
inline constexpr std::size_t max_socketio_name_size = 256;
inline constexpr std::size_t max_socketio_prefix_size = 16;
inline constexpr std::size_t max_socketio_payload_limit = 1024u * 1024u;
// Decimal digits of the largest domain::OrderId.
inline constexpr std::size_t socketio_order_id_max_digits = 20;

// Every field is required; there are no defaults, because no value is
// confirmed. Values are filled at run time (for example from environment
// variables named in broker-adapter spec section 7); tests use synthetic
// names only.
struct XtsSocketIoConfig {
    // Printable non-space ASCII, 1..max_socketio_name_size (Q04; XTS-30).
    std::string namespace_name;
    // The event names of order status and trade events; printable non-space
    // ASCII, 1..max_socketio_name_size, and distinct (Q04, Q07; XTS-01,
    // XTS-09).
    std::string order_event;
    std::string trade_event;
    // 1..max_socketio_prefix_size letters and digits: the same prefix the REST
    // layer derives order identifiers with (prefix followed by the decimal
    // client order ID; Q05; XTS-10). An identifier without it, or not in
    // canonical form, is an order this platform did not send.
    std::string order_identifier_prefix;
    // Producer named in every event header, and the sequence (and contract
    // ID) of the first event. Each later event takes the next value. After a
    // restart the caller injects a value above every one already used for
    // this producer, so no identity is reused.
    domain::ProducerId producer;
    domain::SequenceNumber first_sequence;
    // Longest silence (no frame of any kind) before the stream is treated as
    // lost (Q04; XTS-22). Must be positive.
    domain::Duration heartbeat_timeout;
    // Longest event payload read; longer payloads are PAYLOAD_TOO_LARGE.
    std::size_t max_payload_bytes;
    // Offset of the venue wall clock from UTC, used for venue times written
    // without a zone (TPLAT-087; India: 19,800 seconds). Required: an absent
    // value, or one beyond max_venue_clock_offset either way, is
    // CONFIG_CLOCK_OFFSET_INVALID.
    std::optional<domain::Duration> venue_clock_offset;
};

// ---------------------------------------------------------------------------
// Outcomes
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class SignalType : std::uint8_t {
    GAP_RECONCILIATION_REQUIRED = 0,  // Events may have been missed: query and reconcile.
};

inline constexpr std::uint8_t signal_type_count = 1;

constexpr std::string_view to_string(SignalType v) noexcept
{
    switch (v) {
    case SignalType::GAP_RECONCILIATION_REQUIRED:
        return "GAP_RECONCILIATION_REQUIRED";
    }
    return "INVALID";
}

// A stream-level signal for the caller (the runner, TPLAT-064), which applies
// the fail-closed handling (broker-adapter spec section 4.2:
// EXECUTION_DISCONNECT and reconciliation before trading resumes). The
// translator itself has no path to orchestration.
struct StreamSignal {
    SignalType type;
    XtsSocketIoError reason;

    friend bool operator==(const StreamSignal&, const StreamSignal&) = default;
};

// What one frame (or one liveness check) means. Numeric values may be
// reported; never change or reuse them.
enum class FrameOutcome : std::uint8_t {
    ORDER_EVENT = 0,                  // `event` holds the translated order event.
    NO_EVENT = 1,                     // Nothing to apply (informational or keep-alive).
    OUTCOME_UNKNOWN = 2,              // A platform order's frame could not be read.
    GAP_RECONCILIATION_REQUIRED = 3,  // The stream can no longer be trusted.
};

inline constexpr std::uint8_t frame_outcome_count = 4;

constexpr std::string_view to_string(FrameOutcome v) noexcept
{
    switch (v) {
    case FrameOutcome::ORDER_EVENT:
        return "ORDER_EVENT";
    case FrameOutcome::NO_EVENT:
        return "NO_EVENT";
    case FrameOutcome::OUTCOME_UNKNOWN:
        return "OUTCOME_UNKNOWN";
    case FrameOutcome::GAP_RECONCILIATION_REQUIRED:
        return "GAP_RECONCILIATION_REQUIRED";
    }
    return "INVALID";
}

// The translation of one frame. `event` is present exactly when ORDER_EVENT.
// `client_order_id` is present when the frame names a platform order (always
// for ORDER_EVENT and OUTCOME_UNKNOWN). `fault` is present exactly when
// OUTCOME_UNKNOWN; `signal` exactly when GAP_RECONCILIATION_REQUIRED.
// `observed_at` is the injected clock's reading, absent only when the clock
// could not be used (the signal says why). `exchange_time` and
// `last_execution_time` (TPLAT-087) are the venue's times in UTC, present
// only for ORDER_EVENT when the frame carried a readable one
// (`last_execution_time` for trade events only). They are information: they
// never change whether or how the event is emitted.
struct FrameTranslation {
    FrameOutcome outcome;
    std::optional<domain::OrderEvent> event;
    std::optional<domain::OrderId> client_order_id;
    std::optional<XtsSocketIoError> fault;
    std::optional<StreamSignal> signal;
    std::optional<domain::Timestamp> observed_at;
    std::optional<domain::Timestamp> exchange_time;
    std::optional<domain::Timestamp> last_execution_time;

    friend bool operator==(const FrameTranslation&, const FrameTranslation&) = default;
};

// ---------------------------------------------------------------------------
// Venue times and the fill-lag report (TPLAT-087; information only)
// ---------------------------------------------------------------------------

// Reads one venue time as UTC. Exactly three forms are accepted (change log
// 1.160-1.162 sections 1.2 and 1.6), every field zero-padded to its width:
//   DD-MM-YYYY HH:MM:SS.mmm     1.160 and later; exactly three fraction
//                               digits; venue wall clock
//   YYYY-MM-DDTHH:MM:SS         before 1.160; venue wall clock
//   YYYY-MM-DDTHH:MM:SS+HH:MM   before 1.160; the written offset (+ or -,
//                               at most 14:00) is used instead of
//                               venue_offset
// A wall-clock time is converted with venue_offset (UTC = wall clock minus
// offset). The date is calendar-checked (Gregorian, leap years); hours are
// 00-23, minutes and seconds 00-59 (no leap second); the year is 1970-2261
// and the result must not be before the epoch. Anything else, or a
// venue_offset beyond max_venue_clock_offset_ns either way, is nullopt:
// nothing is guessed.
[[nodiscard]] std::optional<domain::Timestamp>
parse_xts_venue_time(std::string_view text, domain::Duration venue_offset) noexcept;

// Counts of venue-time members examined on emitted events (saturating).
struct VenueTimeCounts {
    std::uint64_t read = 0;        // Present and readable.
    std::uint64_t missing = 0;     // Absent.
    std::uint64_t unreadable = 0;  // Not a JSON string, or not an accepted form.

    friend bool operator==(const VenueTimeCounts&, const VenueTimeCounts&) = default;
};

// Numeric values may be reported; never change or reuse them.
enum class FillLagVerdict : std::uint8_t {
    OK = 0,             // Lag at most the warning threshold.
    WARN = 1,           // Lag above the warning threshold, at most the breach threshold.
    BREACH = 2,         // Lag above the breach threshold.
    CLOCK_SKEW = 3,     // The venue time is more than max_negative after the receive time.
    NO_VENUE_TIME = 4,  // The fill carried no readable last execution time.
};

inline constexpr std::uint8_t fill_lag_verdict_count = 5;

constexpr std::string_view to_string(FillLagVerdict v) noexcept
{
    switch (v) {
    case FillLagVerdict::OK:
        return "OK";
    case FillLagVerdict::WARN:
        return "WARN";
    case FillLagVerdict::BREACH:
        return "BREACH";
    case FillLagVerdict::CLOCK_SKEW:
        return "CLOCK_SKEW";
    case FillLagVerdict::NO_VENUE_TIME:
        return "NO_VENUE_TIME";
    }
    return "INVALID";
}

// Injected thresholds; there are no defaults in code. Valid when
// 0 < warn <= breach and max_negative >= 0.
class FillLagThresholds {
  public:
    [[nodiscard]] static std::optional<FillLagThresholds>
    create(domain::Duration warn, domain::Duration breach, domain::Duration max_negative) noexcept
    {
        if (warn.nanoseconds() <= 0 || breach < warn || max_negative.is_negative()) {
            return std::nullopt;
        }
        return FillLagThresholds{warn, breach, max_negative};
    }

    domain::Duration warn() const noexcept { return warn_; }
    domain::Duration breach() const noexcept { return breach_; }
    domain::Duration max_negative() const noexcept { return max_negative_; }

  private:
    FillLagThresholds(domain::Duration warn, domain::Duration breach,
                      domain::Duration max_negative) noexcept
        : warn_{warn}, breach_{breach}, max_negative_{max_negative}
    {
    }

    domain::Duration warn_;
    domain::Duration breach_;
    domain::Duration max_negative_;
};

// One fill's lag: the local receive time minus the venue's last execution
// time. `lag` is absent for NO_VENUE_TIME and when the difference does not
// fit (reported CLOCK_SKEW). The lag includes the difference between the
// local clock and the exchange clock; the report states it and never acts on
// it (no halt, no risk input).
struct FillLagAssessment {
    FillLagVerdict verdict;
    std::optional<domain::Duration> lag;

    friend bool operator==(const FillLagAssessment&, const FillLagAssessment&) = default;
};

[[nodiscard]] FillLagAssessment
assess_fill_lag(std::optional<domain::Timestamp> last_execution_time,
                domain::Timestamp receive_time, const FillLagThresholds& thresholds) noexcept;

// A bounded running summary of assessments: a count per verdict
// (saturating), and the largest and the sum of the lags of OK, WARN, and
// BREACH fills. A sum that would overflow stops and sets lag_sum_saturated.
struct FillLagSummary {
    std::array<std::uint64_t, fill_lag_verdict_count> counts{};
    std::uint64_t lag_samples = 0;
    std::optional<domain::Duration> max_lag;
    std::int64_t lag_sum_ns = 0;
    bool lag_sum_saturated = false;

    void add(const FillLagAssessment& assessment) noexcept;
};

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------

class XtsSocketIoTranslator {
  public:
    // Validates the configuration. The clock must outlive the translator.
    [[nodiscard]] static XtsSocketIoResult<XtsSocketIoTranslator>
    create(XtsSocketIoConfig config, const domain::Clock& clock) noexcept;

    // The subscription for one Interactive stream connection: the configured
    // namespace, the order and trade event names, and the session token as
    // the token parameter (Q01, Q02; XTS-20, XTS-21). Building it does not
    // change the connection state; the transport's CONNECTED frame does.
    [[nodiscard]] XtsSocketIoResult<SocketIoSubscription>
    subscription(const XtsSocketIoSessionToken& session) const noexcept;

    // Translates one frame received from the transport. A CONNECTED frame
    // opens the stream; any frame refreshes the heartbeat deadline; a
    // DISCONNECTED frame, an expired deadline, or a CONNECTED frame on an open
    // stream is a gap.
    [[nodiscard]] FrameTranslation translate(const SocketIoFrame& frame) noexcept;

    // Checks the heartbeat deadline without a frame. NO_EVENT while the stream
    // is open and within the deadline; otherwise a gap. The caller must call
    // it while no frames arrive.
    [[nodiscard]] FrameTranslation check_liveness() noexcept;

    // True between a CONNECTED frame and the next gap.
    bool connected() const noexcept { return connected_; }

    // True once an error has latched (CLOCK_REGRESSION, SEQUENCE_EXHAUSTED,
    // CONTRACT_REJECTED).
    bool failed() const noexcept { return failed_; }

    // Venue-time members examined on emitted events so far (TPLAT-087).
    VenueTimeCounts venue_time_counts() const noexcept { return venue_time_counts_; }

  private:
    XtsSocketIoTranslator(XtsSocketIoConfig config, const domain::Clock& clock) noexcept
        : config_{std::move(config)}, clock_{&clock}, next_sequence_{config_.first_sequence}
    {
    }

    // The injected clock's reading, or the error that latches.
    XtsSocketIoResult<domain::Timestamp> observe() noexcept;
    // A gap: the stream is closed until the next CONNECTED frame.
    FrameTranslation gap(XtsSocketIoError reason, std::optional<domain::Timestamp> at) noexcept;
    // Latches the translator and reports a gap.
    FrameTranslation latch(XtsSocketIoError reason, std::optional<domain::Timestamp> at) noexcept;
    bool heartbeat_expired(domain::Timestamp now) const noexcept;
    std::optional<domain::OrderId> client_order_id_of(std::string_view identifier) const noexcept;
    FrameTranslation translate_event(const SocketIoFrame& frame, domain::Timestamp now);
    FrameTranslation emit(domain::OrderId client_order_id, domain::ExternalOrderId app_order_id,
                          domain::OrderEventType type, domain::Quantity fill_quantity,
                          std::optional<domain::Price> fill_price,
                          std::optional<domain::VenueFillId> venue_fill_id, domain::Timestamp now);

    XtsSocketIoConfig config_;
    const domain::Clock* clock_;
    std::optional<domain::Timestamp> last_reading_;
    std::optional<domain::Timestamp> last_alive_;
    // Identity of the next event; nullopt once the last value was used.
    std::optional<domain::SequenceNumber> next_sequence_;
    VenueTimeCounts venue_time_counts_;
    bool connected_ = false;
    bool failed_ = false;
};

}  // namespace trading_platform::adapters
