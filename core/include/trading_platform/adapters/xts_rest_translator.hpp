#pragma once

// Offline Symphony XTS v2 REST translation layer (TPLAT-061; ADR-0004 E1-E3,
// E5, E6; broker-adapter spec sections 2, 4, 5, and 7).
//
// Pure translation between the platform's types and HTTP request and response
// values for four Interactive API calls: session login, order placement,
// order cancellation, and the order book query. It does nothing else: it
// opens no connection (requests go through an HttpTransportPort that its
// caller owns), performs no I/O, reads time only from an injected
// domain::Clock, uses runtime checks only (no assert), journals nothing, and
// writes no text. Every error is an XtsRestError value, so no credential,
// session token, or response body can reach an error message.
//
// Everything venue-specific is a hypothesis ([H]). Each wire name and value
// below is UNCONFIRMED and cites its open question
// (docs/compliance/open-questions.md) and questionnaire item
// (docs/compliance/broker-outreach/symphony-xts-v2-questionnaire.md) in
// wire_citations. A confirmed answer changes a cited item; it never silently
// changes behaviour (ADR-0004 E1). The base URI, every endpoint path, the
// exchange segment, the product type, the order-identifier prefix and
// length limit, and the instrument mapping are injected through XtsRestConfig
// at run time; none is written here (ADR-0004 E3).
//
// Fail closed (broker-adapter spec sections 2.3, 5.1, 5.2):
//   - Parsing is strict JSON (RFC 8259; duplicate member names, trailing
//     data, invalid UTF-8, and nesting deeper than json_max_depth are
//     malformed). A missing required field, a wrong type, an unknown status,
//     an out-of-range or inexact number, or an inconsistent record is an
//     error; nothing is guessed. Members that are not read are ignored.
//   - A placement or cancel response that is not a well-formed success is
//     OUTCOME_UNKNOWN, never "rejected" and never "not sent". Only a
//     transport NOT_SENT failure means not sent. Venue reject codes are not
//     mapped (open item, spec section 5.2; Q10, XTS-24); the order goes to
//     SEND_UNKNOWN handling and reconciliation.
//   - An order book that cannot be read is an error (the caller reports the
//     query UNAVAILABLE), never "not found".
//   - The venue order identifier is a JSON integer (Interactive builds before
//     change log 1.160) or a JSON string of canonical decimal digits (1.160
//     and later); both give the same canonical text (TPLAT-087).
//   - A clock reading earlier than one already seen latches the translator:
//     that call and every later call fail.
//
// Venue fill identifiers (ADR-0004 E6) are not read by these REST calls; the
// trade events that carry them belong to the Socket.IO layer (TPLAT-062).
//
// Not thread-safe. Allocation failure is reported as RESOURCE_EXHAUSTED.

#include <trading_platform/adapters/http_transport_port.hpp>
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
#include <vector>

namespace trading_platform::adapters {

// ---------------------------------------------------------------------------
// Errors
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class XtsRestError : std::uint8_t {
    CONFIG_BASE_URI_INVALID = 0,           // Empty, too long, or not printable non-space ASCII.
    CONFIG_PATH_INVALID = 1,               // An endpoint path is empty, too long, or has ? or #.
    CONFIG_VALUE_INVALID = 2,              // Source, segment, product, or prefix invalid.
    CONFIG_IDENTIFIER_LENGTH_INVALID = 3,  // Every order identifier cannot fit the limit.
    CONFIG_INSTRUMENTS_INVALID = 4,        // Empty, invalid, or not one-to-one.
    CONFIG_BODY_LIMIT_INVALID = 5,         // Zero or above max_body_limit.
    INSTRUMENT_UNMAPPED = 6,               // The request's instrument has no mapping.
    ORDER_TERMS_UNSUPPORTED = 7,           // A limit price that is not positive.
    TIME_IN_FORCE_UNSUPPORTED = 8,         // GTC has no hypothesis.
    TRANSPORT_NOT_SENT = 9,                // The transport refused before sending.
    TRANSPORT_OUTCOME_UNKNOWN = 10,        // The transport failed after the send began.
    HTTP_STATUS_UNEXPECTED = 11,           // A status other than http_status_success.
    BODY_TOO_LARGE = 12,                   // Body longer than max_body_bytes.
    BODY_MALFORMED = 13,                   // Not strict JSON.
    ENVELOPE_NOT_SUCCESS = 14,             // The envelope type is not the success value.
    FIELD_MISSING = 15,                    // A required member is absent.
    FIELD_TYPE_MISMATCH = 16,              // A member has the wrong JSON type.
    FIELD_VALUE_INVALID = 17,              // Empty, out of range, inexact, or not printable.
    STATUS_UNKNOWN = 18,                   // An order status outside xts_order_statuses.
    RECORD_INCONSISTENT = 19,              // Quantities contradict each other or the status.
    IDENTIFIER_MISMATCH = 20,              // An echoed identifier differs from the one sent.
    DUPLICATE_ORDER_RECORD = 21,           // Two book records for one order.
    CLOCK_REGRESSION = 22,                 // The clock went backwards (latches).
    TRANSLATOR_FAILED = 23,                // An earlier error latched; every call fails.
    RESOURCE_EXHAUSTED = 24,               // Allocation failed.
};

inline constexpr std::uint8_t xts_rest_error_count = 25;

constexpr std::string_view to_string(XtsRestError v) noexcept
{
    switch (v) {
    case XtsRestError::CONFIG_BASE_URI_INVALID:
        return "CONFIG_BASE_URI_INVALID";
    case XtsRestError::CONFIG_PATH_INVALID:
        return "CONFIG_PATH_INVALID";
    case XtsRestError::CONFIG_VALUE_INVALID:
        return "CONFIG_VALUE_INVALID";
    case XtsRestError::CONFIG_IDENTIFIER_LENGTH_INVALID:
        return "CONFIG_IDENTIFIER_LENGTH_INVALID";
    case XtsRestError::CONFIG_INSTRUMENTS_INVALID:
        return "CONFIG_INSTRUMENTS_INVALID";
    case XtsRestError::CONFIG_BODY_LIMIT_INVALID:
        return "CONFIG_BODY_LIMIT_INVALID";
    case XtsRestError::INSTRUMENT_UNMAPPED:
        return "INSTRUMENT_UNMAPPED";
    case XtsRestError::ORDER_TERMS_UNSUPPORTED:
        return "ORDER_TERMS_UNSUPPORTED";
    case XtsRestError::TIME_IN_FORCE_UNSUPPORTED:
        return "TIME_IN_FORCE_UNSUPPORTED";
    case XtsRestError::TRANSPORT_NOT_SENT:
        return "TRANSPORT_NOT_SENT";
    case XtsRestError::TRANSPORT_OUTCOME_UNKNOWN:
        return "TRANSPORT_OUTCOME_UNKNOWN";
    case XtsRestError::HTTP_STATUS_UNEXPECTED:
        return "HTTP_STATUS_UNEXPECTED";
    case XtsRestError::BODY_TOO_LARGE:
        return "BODY_TOO_LARGE";
    case XtsRestError::BODY_MALFORMED:
        return "BODY_MALFORMED";
    case XtsRestError::ENVELOPE_NOT_SUCCESS:
        return "ENVELOPE_NOT_SUCCESS";
    case XtsRestError::FIELD_MISSING:
        return "FIELD_MISSING";
    case XtsRestError::FIELD_TYPE_MISMATCH:
        return "FIELD_TYPE_MISMATCH";
    case XtsRestError::FIELD_VALUE_INVALID:
        return "FIELD_VALUE_INVALID";
    case XtsRestError::STATUS_UNKNOWN:
        return "STATUS_UNKNOWN";
    case XtsRestError::RECORD_INCONSISTENT:
        return "RECORD_INCONSISTENT";
    case XtsRestError::IDENTIFIER_MISMATCH:
        return "IDENTIFIER_MISMATCH";
    case XtsRestError::DUPLICATE_ORDER_RECORD:
        return "DUPLICATE_ORDER_RECORD";
    case XtsRestError::CLOCK_REGRESSION:
        return "CLOCK_REGRESSION";
    case XtsRestError::TRANSLATOR_FAILED:
        return "TRANSLATOR_FAILED";
    case XtsRestError::RESOURCE_EXHAUSTED:
        return "RESOURCE_EXHAUSTED";
    }
    return "INVALID";
}

// A value, or why there is none. Reading the value of a failure (or the error
// of a value) is a programming error and aborts in every build mode.
template <typename T> class XtsResult {
  public:
    XtsResult(T value) : state_{std::move(value)} {}
    XtsResult(XtsRestError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    XtsRestError error() const
    {
        const XtsRestError* e = std::get_if<XtsRestError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, XtsRestError> state_;
};

// ---------------------------------------------------------------------------
// Opaque credentials and session token (ADR-0004 E5)
// ---------------------------------------------------------------------------

class XtsRestTranslator;

struct AppKeyTag;
struct SecretKeyTag;
struct SessionTokenTag;

// A credential or session token passed in by the caller. It has no accessor,
// no conversion to text, and no comparison: only XtsRestTranslator reads it,
// to place it in a request. Its storage is overwritten on destruction and
// when moved from. This class never reads a credential from anywhere;
// reading a real one is live work (ADR-0004 E5; TPLAT-044 section 7).
template <typename Tag> class OpaqueValue {
  public:
    static constexpr std::size_t max_size = 4096;

    // 1..max_size printable, non-space ASCII characters (0x21-0x7E).
    static std::optional<OpaqueValue> create(std::string value) noexcept
    {
        bool valid = !value.empty() && value.size() <= max_size;
        for (const char c : value) {
            valid = valid && c >= '!' && c <= '~';
        }
        if (!valid) {
            wipe(value);
            return std::nullopt;
        }
        return OpaqueValue{std::move(value)};
    }

    OpaqueValue(const OpaqueValue&) = default;
    OpaqueValue& operator=(const OpaqueValue& other)
    {
        if (this != &other) {
            wipe(value_);
            value_ = other.value_;
        }
        return *this;
    }
    OpaqueValue(OpaqueValue&& other) noexcept : value_{std::move(other.value_)}
    {
        wipe(other.value_);
    }
    OpaqueValue& operator=(OpaqueValue&& other) noexcept
    {
        if (this != &other) {
            wipe(value_);
            value_ = std::move(other.value_);
            wipe(other.value_);
        }
        return *this;
    }
    ~OpaqueValue() { wipe(value_); }

  private:
    explicit OpaqueValue(std::string value) noexcept : value_{std::move(value)} {}

    static void wipe(std::string& s) noexcept
    {
        volatile char* p = s.data();
        for (std::size_t i = 0; i < s.size(); ++i) {
            p[i] = '\0';
        }
        s.clear();
    }

    friend class XtsRestTranslator;

    std::string value_;
};

using XtsAppKey = OpaqueValue<AppKeyTag>;
using XtsSecretKey = OpaqueValue<SecretKeyTag>;
using XtsSessionToken = OpaqueValue<SessionTokenTag>;

// ---------------------------------------------------------------------------
// Wire hypotheses (every one UNCONFIRMED)
// ---------------------------------------------------------------------------

inline constexpr std::string_view unconfirmed_label = "UNCONFIRMED";

namespace xts_wire {

// Response envelope and content type (Q04; XTS-30).
inline constexpr std::string_view envelope_type = "type";
inline constexpr std::string_view envelope_result = "result";
inline constexpr std::string_view envelope_success = "success";
inline constexpr std::string_view content_type_header = "Content-Type";
inline constexpr std::string_view content_type_json = "application/json";
// Session login (Q01, Q02; XTS-20, XTS-21).
inline constexpr std::string_view app_key_field = "appKey";
inline constexpr std::string_view secret_key_field = "secretKey";
inline constexpr std::string_view source = "source";
inline constexpr std::string_view token = "token";
inline constexpr std::string_view authorization_header = "authorization";
// Order placement terms (Q09; XTS-23).
inline constexpr std::string_view exchange_segment = "exchangeSegment";
inline constexpr std::string_view exchange_instrument_id = "exchangeInstrumentID";
inline constexpr std::string_view product_type = "productType";
inline constexpr std::string_view order_type = "orderType";
inline constexpr std::string_view order_side = "orderSide";
inline constexpr std::string_view time_in_force = "timeInForce";
inline constexpr std::string_view disclosed_quantity = "disclosedQuantity";
inline constexpr std::string_view order_quantity = "orderQuantity";
inline constexpr std::string_view limit_price = "limitPrice";
inline constexpr std::string_view stop_price = "stopPrice";
inline constexpr std::string_view order_type_limit = "LIMIT";
inline constexpr std::string_view order_type_market = "MARKET";
inline constexpr std::string_view side_buy = "BUY";
inline constexpr std::string_view side_sell = "SELL";
inline constexpr std::string_view time_in_force_day = "DAY";
inline constexpr std::string_view time_in_force_ioc = "IOC";
// Client order identifier (Q05; XTS-10).
inline constexpr std::string_view order_unique_identifier = "orderUniqueIdentifier";
// Venue order identifier, in responses and the cancel query (Q05, Q08;
// XTS-08, XTS-12).
inline constexpr std::string_view app_order_id_response = "AppOrderID";
inline constexpr std::string_view app_order_id_query = "appOrderID";
// Order book record (Q06, Q07; XTS-08, XTS-03).
inline constexpr std::string_view book_order_unique_identifier = "OrderUniqueIdentifier";
inline constexpr std::string_view book_order_status = "OrderStatus";
inline constexpr std::string_view book_order_quantity = "OrderQuantity";
inline constexpr std::string_view book_cumulative_quantity = "CumulativeQuantity";
inline constexpr std::string_view book_average_price = "OrderAverageTradedPrice";
// Order status vocabulary (Q07; XTS-09).
inline constexpr std::string_view status_pending_new = "PendingNew";
inline constexpr std::string_view status_new = "New";
inline constexpr std::string_view status_partially_filled = "PartiallyFilled";
inline constexpr std::string_view status_filled = "Filled";
inline constexpr std::string_view status_rejected = "Rejected";
inline constexpr std::string_view status_pending_cancel = "PendingCancel";
inline constexpr std::string_view status_cancelled = "Cancelled";
inline constexpr std::string_view status_expired = "Expired";

}  // namespace xts_wire

// The only HTTP status read as success (Q04; XTS-30).
inline constexpr std::uint16_t http_status_success = 200;

// One wire name or value, its label, the open questions it stands for, and
// the questionnaire items that ask the venue about it. An empty second entry
// is unused.
struct WireCitation {
    std::string_view name;
    std::string_view label;
    std::array<std::string_view, 2> open_questions;
    std::array<std::string_view, 2> questionnaire_items;
};

inline constexpr std::size_t wire_citation_count = 42;

inline constexpr std::array<WireCitation, wire_citation_count> wire_citations{{
    {xts_wire::envelope_type, unconfirmed_label, {"Q04", ""}, {"XTS-30", ""}},
    {xts_wire::envelope_result, unconfirmed_label, {"Q04", ""}, {"XTS-30", ""}},
    {xts_wire::envelope_success, unconfirmed_label, {"Q04", ""}, {"XTS-30", ""}},
    {xts_wire::content_type_header, unconfirmed_label, {"Q04", ""}, {"XTS-30", ""}},
    {xts_wire::content_type_json, unconfirmed_label, {"Q04", ""}, {"XTS-30", ""}},
    {xts_wire::app_key_field, unconfirmed_label, {"Q01", ""}, {"XTS-20", ""}},
    {xts_wire::secret_key_field, unconfirmed_label, {"Q01", ""}, {"XTS-20", ""}},
    {xts_wire::source, unconfirmed_label, {"Q01", ""}, {"XTS-20", ""}},
    {xts_wire::token, unconfirmed_label, {"Q01", "Q02"}, {"XTS-20", "XTS-21"}},
    {xts_wire::authorization_header, unconfirmed_label, {"Q01", "Q02"}, {"XTS-20", "XTS-21"}},
    {xts_wire::exchange_segment, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::exchange_instrument_id, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::product_type, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_type, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_side, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::time_in_force, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::disclosed_quantity, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_quantity, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::limit_price, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::stop_price, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_type_limit, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_type_market, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::side_buy, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::side_sell, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::time_in_force_day, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::time_in_force_ioc, unconfirmed_label, {"Q09", ""}, {"XTS-23", ""}},
    {xts_wire::order_unique_identifier, unconfirmed_label, {"Q05", ""}, {"XTS-10", ""}},
    {xts_wire::app_order_id_response, unconfirmed_label, {"Q05", "Q08"}, {"XTS-08", "XTS-12"}},
    {xts_wire::app_order_id_query, unconfirmed_label, {"Q05", "Q08"}, {"XTS-08", "XTS-12"}},
    {xts_wire::book_order_unique_identifier, unconfirmed_label, {"Q05", "Q06"}, {"XTS-08", ""}},
    {xts_wire::book_order_status, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::book_order_quantity, unconfirmed_label, {"Q07", ""}, {"XTS-03", ""}},
    {xts_wire::book_cumulative_quantity, unconfirmed_label, {"Q07", ""}, {"XTS-03", ""}},
    {xts_wire::book_average_price, unconfirmed_label, {"Q07", ""}, {"XTS-03", ""}},
    {xts_wire::status_pending_new, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::status_new, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::status_partially_filled, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::status_filled, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::status_rejected, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
    {xts_wire::status_pending_cancel, unconfirmed_label, {"Q07", "Q08"}, {"XTS-09", "XTS-12"}},
    {xts_wire::status_cancelled, unconfirmed_label, {"Q07", "Q08"}, {"XTS-09", "XTS-12"}},
    {xts_wire::status_expired, unconfirmed_label, {"Q07", ""}, {"XTS-09", ""}},
}};

// Venue order status to the order state it reports (Q07; XTS-09). A status
// not listed is STATUS_UNKNOWN. Modification statuses have no hypothesis
// (Q20; XTS-15) and are therefore unknown.
struct XtsStatusMapping {
    std::string_view wire;
    domain::OrderState state;
};

inline constexpr std::size_t xts_order_status_count = 8;

inline constexpr std::array<XtsStatusMapping, xts_order_status_count> xts_order_statuses{{
    {xts_wire::status_pending_new, domain::OrderState::SUBMISSION_PENDING},
    {xts_wire::status_new, domain::OrderState::ACKNOWLEDGED},
    {xts_wire::status_partially_filled, domain::OrderState::PARTIALLY_FILLED},
    {xts_wire::status_filled, domain::OrderState::FILLED},
    {xts_wire::status_rejected, domain::OrderState::REJECTED},
    {xts_wire::status_pending_cancel, domain::OrderState::CANCEL_PENDING},
    {xts_wire::status_cancelled, domain::OrderState::CANCELLED},
    {xts_wire::status_expired, domain::OrderState::EXPIRED},
}};

// Transport operation keys (not wire values).
namespace xts_operation {
inline constexpr std::string_view session = "session";
inline constexpr std::string_view place_order = "place_order";
inline constexpr std::string_view cancel_order = "cancel_order";
inline constexpr std::string_view order_book = "order_book";
}  // namespace xts_operation

// Strict-JSON nesting limit.
inline constexpr std::size_t json_max_depth = 16;

// ---------------------------------------------------------------------------
// Injected configuration (ADR-0004 E3)
// ---------------------------------------------------------------------------

// One platform instrument and the venue instrument it is sent as (Q09;
// XTS-23). The mapping must be one-to-one.
struct XtsInstrumentMapping {
    domain::InstrumentId instrument;
    std::uint64_t exchange_instrument_id;
};

// Limits on configuration values.
inline constexpr std::size_t max_base_uri_size = 2048;
inline constexpr std::size_t max_path_size = 512;
inline constexpr std::size_t max_plain_value_size = 32;
inline constexpr std::size_t max_prefix_size = 16;
inline constexpr std::size_t max_identifier_length = 64;
inline constexpr std::size_t max_body_limit = 16u * 1024u * 1024u;
// Decimal digits of the largest domain::OrderId.
inline constexpr std::size_t order_id_max_digits = 20;

// Every field is required; there are no defaults, because no value is
// confirmed. Values are filled at run time (for example from environment
// variables named in broker-adapter spec section 7); tests use RFC 2606
// reserved names only.
struct XtsRestConfig {
    // Printable non-space ASCII; concatenated verbatim with each path.
    std::string base_uri;
    // Printable non-space ASCII without '?' or '#'.
    std::string session_path;
    std::string place_order_path;
    std::string cancel_order_path;
    std::string order_book_path;
    // Letters, digits, '_' or '-' (Q01, XTS-20; Q09, XTS-23).
    std::string session_source;
    std::string exchange_segment;
    std::string product_type;
    // 1..max_prefix_size letters and digits. The order identifier sent is
    // this prefix followed by the decimal client order ID (Q05; XTS-10). The
    // prefix is required so that a book record whose identifier this
    // platform did not derive is recognised as a ghost order.
    std::string order_identifier_prefix;
    // The venue's identifier length limit (Q05; XTS-10). It must hold the
    // prefix plus order_id_max_digits: an identifier is never truncated
    // (broker-adapter spec section 4.5).
    std::size_t order_identifier_max_length;
    std::vector<XtsInstrumentMapping> instruments;
    // Longest response body read; longer bodies are BODY_TOO_LARGE.
    std::size_t max_body_bytes;
};

// ---------------------------------------------------------------------------
// Outcomes
// ---------------------------------------------------------------------------

// What a placement or cancel response says about the request. Numeric values
// may be reported; never change or reuse them.
enum class SendOutcome : std::uint8_t {
    ACCEPTED = 0,         // A well-formed success naming the expected order.
    NOT_SENT = 1,         // The transport refused before sending (certain).
    OUTCOME_UNKNOWN = 2,  // Anything else: the request may have taken effect.
};

inline constexpr std::uint8_t send_outcome_count = 3;

constexpr std::string_view to_string(SendOutcome v) noexcept
{
    switch (v) {
    case SendOutcome::ACCEPTED:
        return "ACCEPTED";
    case SendOutcome::NOT_SENT:
        return "NOT_SENT";
    case SendOutcome::OUTCOME_UNKNOWN:
        return "OUTCOME_UNKNOWN";
    }
    return "INVALID";
}

// A placement response. app_order_id is present exactly when ACCEPTED; fault
// is present exactly when not ACCEPTED. observed_at is the injected clock's
// reading, absent only when the clock could not be used (the fault says why).
// OUTCOME_UNKNOWN is the order-state-machine SEND_OUTCOME_UNKNOWN case.
struct PlaceOrderResult {
    SendOutcome outcome;
    std::optional<domain::ExternalOrderId> app_order_id;
    std::optional<XtsRestError> fault;
    std::optional<domain::Timestamp> observed_at;

    friend bool operator==(const PlaceOrderResult&, const PlaceOrderResult&) = default;
};

// A cancel response. ACCEPTED means the venue accepted the cancel request,
// not that the order is cancelled; the outcome arrives as an order event or
// a later order book. fault and observed_at as for PlaceOrderResult.
struct CancelOrderResult {
    SendOutcome outcome;
    std::optional<XtsRestError> fault;
    std::optional<domain::Timestamp> observed_at;

    friend bool operator==(const CancelOrderResult&, const CancelOrderResult&) = default;
};

// One order book record. client_order_id is absent when the record's
// identifier was not derived by this platform (a manual or broker order: a
// ghost order for reconciliation, spec section 5.3). average_price is present
// exactly when cumulative_quantity is positive.
struct XtsOrderRecord {
    domain::ExternalOrderId app_order_id;
    std::optional<domain::OrderId> client_order_id;
    domain::OrderState venue_state;
    domain::Quantity order_quantity;
    domain::Quantity cumulative_quantity;
    std::optional<domain::Price> average_price;

    friend bool operator==(const XtsOrderRecord&, const XtsOrderRecord&) = default;
};

// The order book as of the injected clock's reading.
struct XtsOrderBook {
    domain::Timestamp as_of;
    std::vector<XtsOrderRecord> records;

    friend bool operator==(const XtsOrderBook&, const XtsOrderBook&) = default;
};

enum class XtsLookupStatus : std::uint8_t {
    FOUND = 0,
    NOT_FOUND = 1,
};

// One order's record in a book, if any. NOT_FOUND only means this book has no
// record; whether that resolves anything is the caller's decision (order
// query windows, ADR-0003 D6; spec section 5.1).
struct XtsOrderLookup {
    XtsLookupStatus status;
    std::optional<XtsOrderRecord> record;
};

[[nodiscard]] XtsOrderLookup find_order(const XtsOrderBook& book,
                                        domain::OrderId client_order_id) noexcept;

// ---------------------------------------------------------------------------
// Translator
// ---------------------------------------------------------------------------

class XtsRestTranslator {
  public:
    // Validates the configuration. The clock must outlive the translator.
    [[nodiscard]] static XtsResult<XtsRestTranslator> create(XtsRestConfig config,
                                                             const domain::Clock& clock) noexcept;

    // The order identifier sent for a client order ID (prefix + decimal ID).
    [[nodiscard]] XtsResult<std::string> order_identifier(domain::OrderId id) const noexcept;

    // Session login request (Q01, Q02; XTS-20, XTS-21).
    [[nodiscard]] XtsResult<HttpRequest> session_request(const XtsAppKey& app_key,
                                                         const XtsSecretKey& secret_key) noexcept;

    // The session token of a login response.
    [[nodiscard]] XtsResult<XtsSessionToken>
    parse_session_response(const HttpResult& result) noexcept;

    // Placement request for an RMS-issued request (rule R3). The request's
    // expiry is not sent; the execution port refuses an expired request.
    [[nodiscard]] XtsResult<HttpRequest>
    place_order_request(const domain::ExecutionRequest& request,
                        const XtsSessionToken& session) noexcept;

    [[nodiscard]] PlaceOrderResult parse_place_order_response(domain::OrderId client_order_id,
                                                              const HttpResult& result) noexcept;

    // Cancel request for an accepted order (Q08; XTS-11, XTS-12).
    [[nodiscard]] XtsResult<HttpRequest>
    cancel_order_request(domain::OrderId client_order_id,
                         const domain::ExternalOrderId& app_order_id,
                         const XtsSessionToken& session) noexcept;

    [[nodiscard]] CancelOrderResult
    parse_cancel_order_response(const domain::ExternalOrderId& app_order_id,
                                const HttpResult& result) noexcept;

    // Order book query (Q06; XTS-08).
    [[nodiscard]] XtsResult<HttpRequest>
    order_book_request(const XtsSessionToken& session) noexcept;

    [[nodiscard]] XtsResult<XtsOrderBook>
    parse_order_book_response(const HttpResult& result) noexcept;

    // True once an error has latched (CLOCK_REGRESSION).
    bool failed() const noexcept { return failed_; }

  private:
    XtsRestTranslator(XtsRestConfig config, const domain::Clock& clock) noexcept
        : config_{std::move(config)}, clock_{&clock}
    {
    }

    // The injected clock's reading, or the error that latches.
    XtsResult<domain::Timestamp> observe() noexcept;
    std::optional<std::uint64_t> exchange_instrument(domain::InstrumentId id) const noexcept;
    std::optional<domain::OrderId> client_order_id_of(std::string_view identifier) const noexcept;

    XtsRestConfig config_;
    const domain::Clock* clock_;
    std::optional<domain::Timestamp> last_reading_;
    bool failed_ = false;
};

}  // namespace trading_platform::adapters
