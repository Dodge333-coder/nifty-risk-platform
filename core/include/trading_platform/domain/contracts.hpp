#pragma once

// Immutable domain contracts (TPLAT-010; component-boundaries.md section 1).
//
// Every contract is a value object: all fields are private, set once by a
// validating factory, and exposed only through const accessors. There are no
// setters. Copying and moving are allowed; assigning a whole contract replaces
// the value but can never change a single field.
//
// Every contract carries a ContractHeader (unique ID, producer, per-producer
// sequence number, producer timestamp). Factories return Result<T>; invalid
// input yields a ContractError and no object.
//
// ExecutionRequest is authority-bearing (INV-01, rule R2): it has no public
// constructor, can only be issued with an ExecutionIssuanceKey that only
// trading_platform::rms::ExecutionRequestIssuer can create, requires an
// APPROVED, unexpired RiskDecision, and copies the approved order terms from
// that decision verbatim. It takes no order-term parameters of its own.
//
// No I/O, no clock reads, no domain logic (RMS checks, state transitions).

#include <trading_platform/domain/primitives.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace trading_platform::rms {

// Defined only by the RMS component, in rms/issuer.hpp (TPLAT-020). It is the
// sole class allowed to create an ExecutionIssuanceKey. rms_test and
// execution_port_test check that no other production file defines it, names
// it as a friend, or creates the key (TPLAT-030).
class ExecutionRequestIssuer;

}  // namespace trading_platform::rms

namespace trading_platform::domain {

// ---------------------------------------------------------------------------
// Construction results
// ---------------------------------------------------------------------------

enum class ContractError : std::uint8_t {
    INVALID_CONTRACT_ID = 0,
    INVALID_PRODUCER_ID = 1,
    INVALID_SEQUENCE = 2,
    INVALID_INSTRUMENT = 3,
    INVALID_STRATEGY = 4,
    INVALID_INTENT_ID = 5,
    INVALID_ORDER_ID = 6,
    INVALID_DECISION_ID = 7,
    INVALID_MARKET_STATE_REF = 8,
    INVALID_SOURCE = 9,
    NEGATIVE_AGE = 10,
    MISSING_VALID_PRICE = 11,
    DIRECTION_EXPOSURE_MISMATCH = 12,
    NON_POSITIVE_QUANTITY = 13,
    MISSING_LIMIT_PRICE = 14,
    UNEXPECTED_LIMIT_PRICE = 15,
    DUPLICATE_REJECTION_CODE = 16,
    EXPIRY_NOT_AFTER_DECISION = 17,
    DECISION_NOT_APPROVED = 18,
    DECISION_EXPIRED = 19,
    ISSUED_BEFORE_DECISION = 20,
    FILL_FIELDS_INCONSISTENT = 21,
    STATUS_DETAILS_INCONSISTENT = 22,
    MISSING_PAYLOAD_HASH = 23,
    INVALID_KILL_SWITCH_EPOCH = 24,  // TPLAT-052: zero epoch at request issuance.
};

constexpr std::string_view to_string(ContractError v) noexcept
{
    switch (v) {
    case ContractError::INVALID_CONTRACT_ID:
        return "INVALID_CONTRACT_ID";
    case ContractError::INVALID_PRODUCER_ID:
        return "INVALID_PRODUCER_ID";
    case ContractError::INVALID_SEQUENCE:
        return "INVALID_SEQUENCE";
    case ContractError::INVALID_INSTRUMENT:
        return "INVALID_INSTRUMENT";
    case ContractError::INVALID_STRATEGY:
        return "INVALID_STRATEGY";
    case ContractError::INVALID_INTENT_ID:
        return "INVALID_INTENT_ID";
    case ContractError::INVALID_ORDER_ID:
        return "INVALID_ORDER_ID";
    case ContractError::INVALID_DECISION_ID:
        return "INVALID_DECISION_ID";
    case ContractError::INVALID_MARKET_STATE_REF:
        return "INVALID_MARKET_STATE_REF";
    case ContractError::INVALID_SOURCE:
        return "INVALID_SOURCE";
    case ContractError::NEGATIVE_AGE:
        return "NEGATIVE_AGE";
    case ContractError::MISSING_VALID_PRICE:
        return "MISSING_VALID_PRICE";
    case ContractError::DIRECTION_EXPOSURE_MISMATCH:
        return "DIRECTION_EXPOSURE_MISMATCH";
    case ContractError::NON_POSITIVE_QUANTITY:
        return "NON_POSITIVE_QUANTITY";
    case ContractError::MISSING_LIMIT_PRICE:
        return "MISSING_LIMIT_PRICE";
    case ContractError::UNEXPECTED_LIMIT_PRICE:
        return "UNEXPECTED_LIMIT_PRICE";
    case ContractError::DUPLICATE_REJECTION_CODE:
        return "DUPLICATE_REJECTION_CODE";
    case ContractError::EXPIRY_NOT_AFTER_DECISION:
        return "EXPIRY_NOT_AFTER_DECISION";
    case ContractError::DECISION_NOT_APPROVED:
        return "DECISION_NOT_APPROVED";
    case ContractError::DECISION_EXPIRED:
        return "DECISION_EXPIRED";
    case ContractError::ISSUED_BEFORE_DECISION:
        return "ISSUED_BEFORE_DECISION";
    case ContractError::FILL_FIELDS_INCONSISTENT:
        return "FILL_FIELDS_INCONSISTENT";
    case ContractError::STATUS_DETAILS_INCONSISTENT:
        return "STATUS_DETAILS_INCONSISTENT";
    case ContractError::MISSING_PAYLOAD_HASH:
        return "MISSING_PAYLOAD_HASH";
    case ContractError::INVALID_KILL_SWITCH_EPOCH:
        return "INVALID_KILL_SWITCH_EPOCH";
    }
    return "INVALID";
}

// Either a constructed value or the reason construction failed. Reading the
// value of a failed result (or the error of a successful one) is a programming
// error and aborts in every build mode; callers must check has_value().
template <typename T> class Result {
  public:
    Result(T value) : state_{std::move(value)} {}
    Result(ContractError error) : state_{error} {}

    bool has_value() const noexcept { return std::holds_alternative<T>(state_); }

    const T& value() const
    {
        const T* v = std::get_if<T>(&state_);
        if (v == nullptr) {
            std::abort();
        }
        return *v;
    }

    ContractError error() const
    {
        const ContractError* e = std::get_if<ContractError>(&state_);
        if (e == nullptr) {
            std::abort();
        }
        return *e;
    }

  private:
    std::variant<T, ContractError> state_;
};

// ---------------------------------------------------------------------------
// Envelope and shared value types
// ---------------------------------------------------------------------------

// Fields every contract carries (component-boundaries.md section 1).
class ContractHeader {
  public:
    static Result<ContractHeader> create(ContractId id, ProducerId producer,
                                         SequenceNumber sequence, Timestamp produced_at)
    {
        if (!id.is_valid()) {
            return ContractError::INVALID_CONTRACT_ID;
        }
        if (!producer.is_valid()) {
            return ContractError::INVALID_PRODUCER_ID;
        }
        if (!sequence.is_valid()) {
            return ContractError::INVALID_SEQUENCE;
        }
        return ContractHeader{id, producer, sequence, produced_at};
    }

    ContractId id() const noexcept { return id_; }
    ProducerId producer() const noexcept { return producer_; }
    SequenceNumber sequence() const noexcept { return sequence_; }
    Timestamp produced_at() const noexcept { return produced_at_; }

    friend bool operator==(const ContractHeader&, const ContractHeader&) = default;

  private:
    ContractHeader(ContractId id, ProducerId producer, SequenceNumber sequence,
                   Timestamp produced_at)
        : id_{id}, producer_{producer}, sequence_{sequence}, produced_at_{produced_at}
    {
    }

    ContractId id_;
    ProducerId producer_;
    SequenceNumber sequence_;
    Timestamp produced_at_;
};

// Risk-configuration identity recorded by decisions (INV-04).
struct ConfigRecord {
    ConfigVersion version;
    Sha256Digest checksum;

    friend bool operator==(const ConfigRecord&, const ConfigRecord&) = default;
};

// ---------------------------------------------------------------------------
// MarketEvent
// ---------------------------------------------------------------------------

enum class MarketEventType : std::uint8_t {
    TRADE = 0,
    BEST_BID = 1,
    BEST_ASK = 2,
};

// One market-data observation. Price and size are carried as received;
// validity (zero, negative, crossed, out of sequence) is judged downstream
// (RMS_MARKET_INVALID), so it is not rejected here.
class MarketEvent {
  public:
    static Result<MarketEvent> create(ContractHeader header, InstrumentId instrument,
                                      MarketEventType type, Price price, Quantity size,
                                      Timestamp exchange_time, Timestamp receive_time,
                                      SequenceNumber feed_sequence)
    {
        if (!instrument.is_valid()) {
            return ContractError::INVALID_INSTRUMENT;
        }
        if (!feed_sequence.is_valid()) {
            return ContractError::INVALID_SEQUENCE;
        }
        return MarketEvent{std::move(header), instrument,   type,         price, size,
                           exchange_time,     receive_time, feed_sequence};
    }

    const ContractHeader& header() const noexcept { return header_; }
    InstrumentId instrument() const noexcept { return instrument_; }
    MarketEventType type() const noexcept { return type_; }
    Price price() const noexcept { return price_; }
    Quantity size() const noexcept { return size_; }
    Timestamp exchange_time() const noexcept { return exchange_time_; }
    Timestamp receive_time() const noexcept { return receive_time_; }
    SequenceNumber feed_sequence() const noexcept { return feed_sequence_; }

    friend bool operator==(const MarketEvent&, const MarketEvent&) = default;

  private:
    MarketEvent(ContractHeader header, InstrumentId instrument, MarketEventType type, Price price,
                Quantity size, Timestamp exchange_time, Timestamp receive_time,
                SequenceNumber feed_sequence)
        : header_{std::move(header)}, instrument_{instrument}, type_{type}, price_{price},
          size_{size}, exchange_time_{exchange_time}, receive_time_{receive_time},
          feed_sequence_{feed_sequence}
    {
    }

    ContractHeader header_;
    InstrumentId instrument_;
    MarketEventType type_;
    Price price_;
    Quantity size_;
    Timestamp exchange_time_;
    Timestamp receive_time_;
    SequenceNumber feed_sequence_;
};

// ---------------------------------------------------------------------------
// MarketState
// ---------------------------------------------------------------------------

struct MarketValidity {
    bool price_valid;
    bool in_sequence;
    bool not_crossed;

    constexpr bool all_valid() const noexcept { return price_valid && in_sequence && not_crossed; }

    friend constexpr bool operator==(const MarketValidity&, const MarketValidity&) = default;
};

// Per-instrument snapshot. The ContractHeader ID is the MarketState ID that a
// StrategyIntent references.
class MarketState {
  public:
    static Result<MarketState> create(ContractHeader header, InstrumentId instrument,
                                      std::optional<Price> last_valid_price, Timestamp as_of,
                                      Duration age, MarketValidity validity)
    {
        if (!instrument.is_valid()) {
            return ContractError::INVALID_INSTRUMENT;
        }
        if (age.is_negative()) {
            return ContractError::NEGATIVE_AGE;
        }
        if (validity.price_valid && !last_valid_price.has_value()) {
            return ContractError::MISSING_VALID_PRICE;
        }
        return MarketState{std::move(header), instrument, last_valid_price, as_of, age, validity};
    }

    const ContractHeader& header() const noexcept { return header_; }
    InstrumentId instrument() const noexcept { return instrument_; }
    std::optional<Price> last_valid_price() const noexcept { return last_valid_price_; }
    Timestamp as_of() const noexcept { return as_of_; }
    Duration age() const noexcept { return age_; }
    MarketValidity validity() const noexcept { return validity_; }

    friend bool operator==(const MarketState&, const MarketState&) = default;

  private:
    MarketState(ContractHeader header, InstrumentId instrument,
                std::optional<Price> last_valid_price, Timestamp as_of, Duration age,
                MarketValidity validity)
        : header_{std::move(header)}, instrument_{instrument}, last_valid_price_{last_valid_price},
          as_of_{as_of}, age_{age}, validity_{validity}
    {
    }

    ContractHeader header_;
    InstrumentId instrument_;
    std::optional<Price> last_valid_price_;
    Timestamp as_of_;
    Duration age_;
    MarketValidity validity_;
};

// ---------------------------------------------------------------------------
// StrategyIntent
// ---------------------------------------------------------------------------

enum class ExposureDirection : std::uint8_t {
    LONG = 0,
    SHORT = 1,
    FLAT = 2,
};

// Desired exposure for one instrument. target_exposure is a magnitude: zero
// exactly when direction is FLAT, positive otherwise.
class StrategyIntent {
  public:
    static Result<StrategyIntent> create(ContractHeader header, StrategyId strategy,
                                         InstrumentId instrument, ExposureDirection direction,
                                         Quantity target_exposure, RationaleTag rationale,
                                         ContractId input_market_state)
    {
        if (!strategy.is_valid()) {
            return ContractError::INVALID_STRATEGY;
        }
        if (!instrument.is_valid()) {
            return ContractError::INVALID_INSTRUMENT;
        }
        if (!input_market_state.is_valid()) {
            return ContractError::INVALID_MARKET_STATE_REF;
        }
        const bool flat = direction == ExposureDirection::FLAT;
        if (flat ? !target_exposure.is_zero() : !target_exposure.is_positive()) {
            return ContractError::DIRECTION_EXPOSURE_MISMATCH;
        }
        return StrategyIntent{std::move(header), strategy,  instrument,        direction,
                              target_exposure,   rationale, input_market_state};
    }

    const ContractHeader& header() const noexcept { return header_; }
    StrategyId strategy() const noexcept { return strategy_; }
    InstrumentId instrument() const noexcept { return instrument_; }
    ExposureDirection direction() const noexcept { return direction_; }
    Quantity target_exposure() const noexcept { return target_exposure_; }
    const RationaleTag& rationale() const noexcept { return rationale_; }
    ContractId input_market_state() const noexcept { return input_market_state_; }

    friend bool operator==(const StrategyIntent&, const StrategyIntent&) = default;

  private:
    StrategyIntent(ContractHeader header, StrategyId strategy, InstrumentId instrument,
                   ExposureDirection direction, Quantity target_exposure, RationaleTag rationale,
                   ContractId input_market_state)
        : header_{std::move(header)}, strategy_{strategy}, instrument_{instrument},
          direction_{direction}, target_exposure_{target_exposure}, rationale_{rationale},
          input_market_state_{input_market_state}
    {
    }

    ContractHeader header_;
    StrategyId strategy_;
    InstrumentId instrument_;
    ExposureDirection direction_;
    Quantity target_exposure_;
    RationaleTag rationale_;
    ContractId input_market_state_;
};

// ---------------------------------------------------------------------------
// OrderTerms and OrderIntent
// ---------------------------------------------------------------------------

// Economic terms of an order. Validated once here, then copied unchanged from
// OrderIntent into RiskDecision and from there into ExecutionRequest.
class OrderTerms {
  public:
    static Result<OrderTerms> create(InstrumentId instrument, StrategyId strategy, Side side,
                                     Quantity quantity, OrderType type,
                                     std::optional<Price> limit_price, TimeInForce time_in_force)
    {
        if (!instrument.is_valid()) {
            return ContractError::INVALID_INSTRUMENT;
        }
        if (!strategy.is_valid()) {
            return ContractError::INVALID_STRATEGY;
        }
        if (!quantity.is_positive()) {
            return ContractError::NON_POSITIVE_QUANTITY;
        }
        if (type == OrderType::LIMIT && !limit_price.has_value()) {
            return ContractError::MISSING_LIMIT_PRICE;
        }
        if (type == OrderType::MARKET && limit_price.has_value()) {
            return ContractError::UNEXPECTED_LIMIT_PRICE;
        }
        return OrderTerms{instrument, strategy, side, quantity, type, limit_price, time_in_force};
    }

    InstrumentId instrument() const noexcept { return instrument_; }
    StrategyId strategy() const noexcept { return strategy_; }
    Side side() const noexcept { return side_; }
    Quantity quantity() const noexcept { return quantity_; }
    OrderType type() const noexcept { return type_; }
    std::optional<Price> limit_price() const noexcept { return limit_price_; }
    TimeInForce time_in_force() const noexcept { return time_in_force_; }

    friend bool operator==(const OrderTerms&, const OrderTerms&) = default;

  private:
    OrderTerms(InstrumentId instrument, StrategyId strategy, Side side, Quantity quantity,
               OrderType type, std::optional<Price> limit_price, TimeInForce time_in_force)
        : instrument_{instrument}, strategy_{strategy}, side_{side}, quantity_{quantity},
          type_{type}, limit_price_{limit_price}, time_in_force_{time_in_force}
    {
    }

    InstrumentId instrument_;
    StrategyId strategy_;
    Side side_;
    Quantity quantity_;
    OrderType type_;
    std::optional<Price> limit_price_;
    TimeInForce time_in_force_;
};

// Order proposal submitted to RMS only.
class OrderIntent {
  public:
    static Result<OrderIntent> create(ContractHeader header, IntentId intent_id, OrderTerms terms)
    {
        if (!intent_id.is_valid()) {
            return ContractError::INVALID_INTENT_ID;
        }
        return OrderIntent{std::move(header), intent_id, std::move(terms)};
    }

    const ContractHeader& header() const noexcept { return header_; }
    IntentId intent_id() const noexcept { return intent_id_; }
    const OrderTerms& terms() const noexcept { return terms_; }

    friend bool operator==(const OrderIntent&, const OrderIntent&) = default;

  private:
    OrderIntent(ContractHeader header, IntentId intent_id, OrderTerms terms)
        : header_{std::move(header)}, intent_id_{intent_id}, terms_{std::move(terms)}
    {
    }

    ContractHeader header_;
    IntentId intent_id_;
    OrderTerms terms_;
};

// ---------------------------------------------------------------------------
// RiskDecision
// ---------------------------------------------------------------------------

// RMS verdict on one OrderIntent. It stores the evaluated terms so that an
// ExecutionRequest can copy them verbatim.
//
// APPROVED: no rejection codes, a config record, and expires_at > decided_at.
// REJECTED: one primary code, distinct secondary codes that exclude the
// primary, an optional config record (absent when the config itself could not
// be loaded, RMS_CONFIG_INVALID), and expires_at == decided_at, so a rejected
// decision never authorizes anything.
class RiskDecision {
  public:
    static Result<RiskDecision> approve(ContractHeader header, RiskDecisionId decision_id,
                                        const OrderIntent& intent, ConfigRecord config,
                                        Timestamp decided_at, Timestamp expires_at)
    {
        if (!decision_id.is_valid()) {
            return ContractError::INVALID_DECISION_ID;
        }
        if (!(expires_at > decided_at)) {
            return ContractError::EXPIRY_NOT_AFTER_DECISION;
        }
        return RiskDecision{std::move(header),  decision_id,
                            intent.intent_id(), RiskDecisionType::APPROVED,
                            std::nullopt,       {},
                            std::move(config),  decided_at,
                            expires_at,         intent.terms()};
    }

    static Result<RiskDecision> reject(ContractHeader header, RiskDecisionId decision_id,
                                       const OrderIntent& intent, RejectionCode primary,
                                       std::vector<RejectionCode> secondary,
                                       std::optional<ConfigRecord> config, Timestamp decided_at)
    {
        if (!decision_id.is_valid()) {
            return ContractError::INVALID_DECISION_ID;
        }
        for (std::size_t i = 0; i < secondary.size(); ++i) {
            if (secondary[i] == primary) {
                return ContractError::DUPLICATE_REJECTION_CODE;
            }
            for (std::size_t j = i + 1; j < secondary.size(); ++j) {
                if (secondary[i] == secondary[j]) {
                    return ContractError::DUPLICATE_REJECTION_CODE;
                }
            }
        }
        return RiskDecision{
            std::move(header), decision_id,          intent.intent_id(), RiskDecisionType::REJECTED,
            primary,           std::move(secondary), std::move(config),  decided_at,
            decided_at,        intent.terms()};
    }

    const ContractHeader& header() const noexcept { return header_; }
    RiskDecisionId decision_id() const noexcept { return decision_id_; }
    IntentId intent_id() const noexcept { return intent_id_; }
    RiskDecisionType type() const noexcept { return type_; }
    bool is_approved() const noexcept { return type_ == RiskDecisionType::APPROVED; }
    std::optional<RejectionCode> primary_code() const noexcept { return primary_code_; }
    const std::vector<RejectionCode>& secondary_codes() const noexcept { return secondary_codes_; }
    const std::optional<ConfigRecord>& config() const noexcept { return config_; }
    Timestamp decided_at() const noexcept { return decided_at_; }
    Timestamp expires_at() const noexcept { return expires_at_; }
    const OrderTerms& terms() const noexcept { return terms_; }

    friend bool operator==(const RiskDecision&, const RiskDecision&) = default;

  private:
    RiskDecision(ContractHeader header, RiskDecisionId decision_id, IntentId intent_id,
                 RiskDecisionType type, std::optional<RejectionCode> primary_code,
                 std::vector<RejectionCode> secondary_codes, std::optional<ConfigRecord> config,
                 Timestamp decided_at, Timestamp expires_at, OrderTerms terms)
        : header_{std::move(header)}, decision_id_{decision_id}, intent_id_{intent_id}, type_{type},
          primary_code_{primary_code}, secondary_codes_{std::move(secondary_codes)},
          config_{std::move(config)}, decided_at_{decided_at}, expires_at_{expires_at},
          terms_{std::move(terms)}
    {
    }

    ContractHeader header_;
    RiskDecisionId decision_id_;
    IntentId intent_id_;
    RiskDecisionType type_;
    std::optional<RejectionCode> primary_code_;
    std::vector<RejectionCode> secondary_codes_;
    std::optional<ConfigRecord> config_;
    Timestamp decided_at_;
    Timestamp expires_at_;
    OrderTerms terms_;
};

// ---------------------------------------------------------------------------
// ExecutionRequest (authority-bearing)
// ---------------------------------------------------------------------------

// Passkey (ADR-0002 decision 8). Only rms::ExecutionRequestIssuer can create
// one. It cannot be copied or moved, so it cannot be stored and handed on; it
// can only be passed as a temporary created by the issuer. It is final, so no
// derived class can be used to reach its private constructor (TPLAT-030).
class ExecutionIssuanceKey final {
  public:
    ExecutionIssuanceKey(const ExecutionIssuanceKey&) = delete;
    ExecutionIssuanceKey(ExecutionIssuanceKey&&) = delete;
    ExecutionIssuanceKey& operator=(const ExecutionIssuanceKey&) = delete;
    ExecutionIssuanceKey& operator=(ExecutionIssuanceKey&&) = delete;
    ~ExecutionIssuanceKey() = default;

  private:
    constexpr ExecutionIssuanceKey() noexcept = default;

    friend class ::trading_platform::rms::ExecutionRequestIssuer;
};

// The only thing an execution adapter accepts (rule R3). Issued exactly from
// an APPROVED, unexpired RiskDecision; its terms, intent ID, decision ID,
// config record, and expiry are copied from that decision.
//
// It also carries the kill-switch latch epoch that was current when RMS
// evaluated the intent (RiskInputs::kill_switch_epoch; ADR-0003 D9(c),
// TPLAT-052). The send gate (kill_switch::KillSwitchController::send) refuses
// a request whose epoch is not the current one, so a request issued before a
// trip or a reset can never be sent.
//
// Not enforced here (future tickets): that the decision was durably journaled
// first (R2, INV-14; TPLAT-014/020), that each decision yields at most one
// request (INV-01), and client-order-ID uniqueness (RMS_DUPLICATE_ORDER).
//
// Final, with no public or default constructor and not trivially copyable, so
// it cannot be derived from, aggregate-initialized, or produced with
// std::bit_cast. Copies of an issued request are allowed (results and
// adapters hold them); a resubmitted copy is refused by the adapter as
// DUPLICATE_CLIENT_ORDER_ID (TPLAT-030).
class ExecutionRequest final {
  public:
    static Result<ExecutionRequest> issue(ExecutionIssuanceKey /*key*/, ContractHeader header,
                                          OrderId client_order_id, const RiskDecision& decision,
                                          KillSwitchEpoch kill_switch_epoch, Timestamp now)
    {
        if (!client_order_id.is_valid()) {
            return ContractError::INVALID_ORDER_ID;
        }
        if (!kill_switch_epoch.is_valid()) {
            return ContractError::INVALID_KILL_SWITCH_EPOCH;
        }
        if (!decision.is_approved() || !decision.config().has_value()) {
            return ContractError::DECISION_NOT_APPROVED;
        }
        if (now < decision.decided_at()) {
            return ContractError::ISSUED_BEFORE_DECISION;
        }
        if (!(now < decision.expires_at())) {
            return ContractError::DECISION_EXPIRED;
        }
        return ExecutionRequest{std::move(header),    client_order_id,    decision.decision_id(),
                                decision.intent_id(), *decision.config(), decision.expires_at(),
                                decision.terms(),     kill_switch_epoch};
    }

    const ContractHeader& header() const noexcept { return header_; }
    OrderId client_order_id() const noexcept { return client_order_id_; }
    RiskDecisionId decision_id() const noexcept { return decision_id_; }
    IntentId intent_id() const noexcept { return intent_id_; }
    const ConfigRecord& config() const noexcept { return config_; }
    Timestamp expires_at() const noexcept { return expires_at_; }
    const OrderTerms& terms() const noexcept { return terms_; }
    // The latch epoch current at RMS evaluation; always valid.
    KillSwitchEpoch kill_switch_epoch() const noexcept { return kill_switch_epoch_; }

    friend bool operator==(const ExecutionRequest&, const ExecutionRequest&) = default;

  private:
    ExecutionRequest(ContractHeader header, OrderId client_order_id, RiskDecisionId decision_id,
                     IntentId intent_id, ConfigRecord config, Timestamp expires_at,
                     OrderTerms terms, KillSwitchEpoch kill_switch_epoch)
        : header_{std::move(header)}, client_order_id_{client_order_id}, decision_id_{decision_id},
          intent_id_{intent_id}, config_{std::move(config)}, expires_at_{expires_at},
          terms_{std::move(terms)}, kill_switch_epoch_{kill_switch_epoch}
    {
    }

    // Makes ExecutionRequest not trivially copyable, so std::bit_cast cannot
    // produce one from raw bytes (TPLAT-030). Copying a seal copies nothing,
    // and all seals compare equal.
    struct Seal {
        Seal() noexcept = default;
        Seal(const Seal& /*other*/) noexcept {}
        Seal& operator=(const Seal& /*other*/) noexcept { return *this; }
        ~Seal() = default;
        friend bool operator==(const Seal&, const Seal&) noexcept { return true; }
    };

    ContractHeader header_;
    OrderId client_order_id_;
    RiskDecisionId decision_id_;
    IntentId intent_id_;
    ConfigRecord config_;
    Timestamp expires_at_;
    OrderTerms terms_;
    KillSwitchEpoch kill_switch_epoch_;
    Seal seal_;
};

// ---------------------------------------------------------------------------
// OrderEvent
// ---------------------------------------------------------------------------

// Event kinds from order-state-machine.md section 2. Venue-specific event
// semantics are CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
enum class OrderEventType : std::uint8_t {
    ACK = 0,
    REJECT = 1,
    PARTIAL_FILL = 2,
    FULL_FILL = 3,
    CANCEL_CONFIRMED = 4,
    CANCEL_REJECTED = 5,
    EXPIRY = 6,
    SEND_UNKNOWN = 7,  // Timeout, disconnect, or error after send.
};

constexpr bool is_fill(OrderEventType type) noexcept
{
    return type == OrderEventType::PARTIAL_FILL || type == OrderEventType::FULL_FILL;
}

struct VenueFillIdTag;

// Identifier the venue gives one fill (trade or execution report), unique per
// order, used to drop redelivered fills (ADR-0003 D2; TPLAT-053). Whether
// Symphony XTS v2 provides one, and its format, are
// CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
using VenueFillId = BoundedString<VenueFillIdTag, 64>;

// Execution-side event for one client order. Fill events carry this event's
// positive fill quantity and a fill price; other events carry neither. A fill
// may carry the venue's fill identifier; no other event carries one. A fill
// without an identifier is never applied by orchestration (ADR-0003 D2).
class OrderEvent {
  public:
    static Result<OrderEvent> create(ContractHeader header, OrderId client_order_id,
                                     std::optional<ExternalOrderId> external_order_id,
                                     OrderEventType type, Quantity fill_quantity,
                                     std::optional<Price> fill_price, Timestamp event_time,
                                     std::optional<VenueFillId> venue_fill_id = std::nullopt)
    {
        if (!client_order_id.is_valid()) {
            return ContractError::INVALID_ORDER_ID;
        }
        const bool consistent =
            is_fill(type)
                ? fill_quantity.is_positive() && fill_price.has_value()
                : fill_quantity.is_zero() && !fill_price.has_value() && !venue_fill_id.has_value();
        if (!consistent) {
            return ContractError::FILL_FIELDS_INCONSISTENT;
        }
        return OrderEvent{std::move(header), client_order_id, external_order_id, type,
                          fill_quantity,     fill_price,      event_time,        venue_fill_id};
    }

    const ContractHeader& header() const noexcept { return header_; }
    OrderId client_order_id() const noexcept { return client_order_id_; }
    const std::optional<ExternalOrderId>& external_order_id() const noexcept
    {
        return external_order_id_;
    }
    OrderEventType type() const noexcept { return type_; }
    Quantity fill_quantity() const noexcept { return fill_quantity_; }
    std::optional<Price> fill_price() const noexcept { return fill_price_; }
    Timestamp event_time() const noexcept { return event_time_; }
    const std::optional<VenueFillId>& venue_fill_id() const noexcept { return venue_fill_id_; }

    friend bool operator==(const OrderEvent&, const OrderEvent&) = default;

  private:
    OrderEvent(ContractHeader header, OrderId client_order_id,
               std::optional<ExternalOrderId> external_order_id, OrderEventType type,
               Quantity fill_quantity, std::optional<Price> fill_price, Timestamp event_time,
               std::optional<VenueFillId> venue_fill_id)
        : header_{std::move(header)}, client_order_id_{client_order_id},
          external_order_id_{external_order_id}, type_{type}, fill_quantity_{fill_quantity},
          fill_price_{fill_price}, event_time_{event_time}, venue_fill_id_{venue_fill_id}
    {
    }

    ContractHeader header_;
    OrderId client_order_id_;
    std::optional<ExternalOrderId> external_order_id_;
    OrderEventType type_;
    Quantity fill_quantity_;
    std::optional<Price> fill_price_;
    Timestamp event_time_;
    std::optional<VenueFillId> venue_fill_id_;
};

// ---------------------------------------------------------------------------
// PositionSnapshot
// ---------------------------------------------------------------------------

enum class PositionSource : std::uint8_t {
    INTERNAL = 0,
    EXTERNAL = 1,  // Future external truth; semantics CONFIRM_WITH_BROKER_OR_API_DOCUMENTATION.
};

// Position for one instrument as of a point in time. net_position is signed
// (negative is short).
class PositionSnapshot {
  public:
    static Result<PositionSnapshot> create(ContractHeader header, InstrumentId instrument,
                                           PositionSource source, Quantity net_position,
                                           std::uint32_t open_order_count, Money realized_pnl,
                                           Money unrealized_pnl, Timestamp as_of)
    {
        if (!instrument.is_valid()) {
            return ContractError::INVALID_INSTRUMENT;
        }
        return PositionSnapshot{std::move(header), instrument,   source,         net_position,
                                open_order_count,  realized_pnl, unrealized_pnl, as_of};
    }

    const ContractHeader& header() const noexcept { return header_; }
    InstrumentId instrument() const noexcept { return instrument_; }
    PositionSource source() const noexcept { return source_; }
    Quantity net_position() const noexcept { return net_position_; }
    std::uint32_t open_order_count() const noexcept { return open_order_count_; }
    Money realized_pnl() const noexcept { return realized_pnl_; }
    Money unrealized_pnl() const noexcept { return unrealized_pnl_; }
    Timestamp as_of() const noexcept { return as_of_; }

    friend bool operator==(const PositionSnapshot&, const PositionSnapshot&) = default;

  private:
    PositionSnapshot(ContractHeader header, InstrumentId instrument, PositionSource source,
                     Quantity net_position, std::uint32_t open_order_count, Money realized_pnl,
                     Money unrealized_pnl, Timestamp as_of)
        : header_{std::move(header)}, instrument_{instrument}, source_{source},
          net_position_{net_position}, open_order_count_{open_order_count},
          realized_pnl_{realized_pnl}, unrealized_pnl_{unrealized_pnl}, as_of_{as_of}
    {
    }

    ContractHeader header_;
    InstrumentId instrument_;
    PositionSource source_;
    Quantity net_position_;
    std::uint32_t open_order_count_;
    Money realized_pnl_;
    Money unrealized_pnl_;
    Timestamp as_of_;
};

// ---------------------------------------------------------------------------
// ReconciliationResult
// ---------------------------------------------------------------------------

enum class ReconciliationStatus : std::uint8_t {
    MATCH = 0,
    MISMATCH = 1,
};

enum class DiscrepancyKind : std::uint8_t {
    POSITION_MISMATCH = 0,
    ORDER_MISSING_INTERNALLY = 1,
    ORDER_MISSING_EXTERNALLY = 2,
    ORDER_STATE_MISMATCH = 3,
    FILL_MISMATCH = 4,
};

struct Discrepancy {
    InstrumentId instrument;
    DiscrepancyKind kind;
    Quantity internal_quantity;
    Quantity external_quantity;

    friend bool operator==(const Discrepancy&, const Discrepancy&) = default;
};

// Outcome of comparing two sources. MATCH exactly when there are no
// discrepancies; the discrepancy count is the number of details.
class ReconciliationResult {
  public:
    static Result<ReconciliationResult> create(ContractHeader header, ReconciliationStatus status,
                                               std::vector<Discrepancy> details,
                                               ProducerId internal_source,
                                               ProducerId external_source, Timestamp as_of)
    {
        if (!internal_source.is_valid() || !external_source.is_valid() ||
            internal_source == external_source) {
            return ContractError::INVALID_SOURCE;
        }
        if ((status == ReconciliationStatus::MATCH) != details.empty()) {
            return ContractError::STATUS_DETAILS_INCONSISTENT;
        }
        return ReconciliationResult{std::move(header), status,          std::move(details),
                                    internal_source,   external_source, as_of};
    }

    const ContractHeader& header() const noexcept { return header_; }
    ReconciliationStatus status() const noexcept { return status_; }
    std::size_t discrepancy_count() const noexcept { return details_.size(); }
    const std::vector<Discrepancy>& details() const noexcept { return details_; }
    ProducerId internal_source() const noexcept { return internal_source_; }
    ProducerId external_source() const noexcept { return external_source_; }
    Timestamp as_of() const noexcept { return as_of_; }

    friend bool operator==(const ReconciliationResult&, const ReconciliationResult&) = default;

  private:
    ReconciliationResult(ContractHeader header, ReconciliationStatus status,
                         std::vector<Discrepancy> details, ProducerId internal_source,
                         ProducerId external_source, Timestamp as_of)
        : header_{std::move(header)}, status_{status}, details_{std::move(details)},
          internal_source_{internal_source}, external_source_{external_source}, as_of_{as_of}
    {
    }

    ContractHeader header_;
    ReconciliationStatus status_;
    std::vector<Discrepancy> details_;
    ProducerId internal_source_;
    ProducerId external_source_;
    Timestamp as_of_;
};

// ---------------------------------------------------------------------------
// AuditEvent
// ---------------------------------------------------------------------------

enum class AuditEventType : std::uint8_t {
    MARKET_EVENT = 0,
    MARKET_STATE = 1,
    STRATEGY_INTENT = 2,
    ORDER_INTENT = 3,
    RISK_DECISION = 4,
    EXECUTION_REQUEST = 5,
    ORDER_EVENT = 6,
    POSITION_SNAPSHOT = 7,
    RECONCILIATION_RESULT = 8,
    TRADING_STATE_TRANSITION = 9,
    ORDER_STATE_TRANSITION = 10,
    INVALID_TRANSITION = 11,
    CONFIG_LIFECYCLE = 12,
    OPERATOR_ACTION = 13,
    ALERT = 14,
    // Everything RMS evaluated one intent against, journaled before the
    // decision so that replay can re-evaluate it (TPLAT-022).
    RISK_EVALUATION_INPUT = 15,
    // A request the kill-switch send gate refused: the latch was set, or the
    // request's latch epoch was not the current one (ADR-0003 D10; TPLAT-052).
    BLOCKED_BY_KILL_SWITCH = 16,
    // A fill that orchestration did not apply because its venue fill
    // identifier was already seen for the order (ADR-0003 D2, D4; TPLAT-053).
    // The fill itself is journaled as ORDER_EVENT before this record.
    DUPLICATE_SUPPRESSED = 17,
    // Evidence of a backward clock step: the caller's time was lower than the
    // previous record's, so the journal writer recorded this record and then
    // the caller's record, both at the previous record's time (TPLAT-067).
    CLOCK_REGRESSION = 18,
};

// Journal envelope. Producer ID, sequence number, and timestamp are the
// header's. Hashing and chain verification belong to the journal (TPLAT-014);
// a zero previous-event hash is accepted here (for example, a first entry).
class AuditEvent {
  public:
    static Result<AuditEvent> create(ContractHeader header, AuditEventType type,
                                     Sha256Digest payload_hash, Sha256Digest previous_event_hash)
    {
        if (payload_hash.is_zero()) {
            return ContractError::MISSING_PAYLOAD_HASH;
        }
        return AuditEvent{std::move(header), type, payload_hash, previous_event_hash};
    }

    const ContractHeader& header() const noexcept { return header_; }
    AuditEventType type() const noexcept { return type_; }
    ProducerId producer() const noexcept { return header_.producer(); }
    SequenceNumber sequence() const noexcept { return header_.sequence(); }
    Timestamp timestamp() const noexcept { return header_.produced_at(); }
    const Sha256Digest& payload_hash() const noexcept { return payload_hash_; }
    const Sha256Digest& previous_event_hash() const noexcept { return previous_event_hash_; }

    friend bool operator==(const AuditEvent&, const AuditEvent&) = default;

  private:
    AuditEvent(ContractHeader header, AuditEventType type, Sha256Digest payload_hash,
               Sha256Digest previous_event_hash)
        : header_{std::move(header)}, type_{type}, payload_hash_{payload_hash},
          previous_event_hash_{previous_event_hash}
    {
    }

    ContractHeader header_;
    AuditEventType type_;
    Sha256Digest payload_hash_;
    Sha256Digest previous_event_hash_;
};

}  // namespace trading_platform::domain
