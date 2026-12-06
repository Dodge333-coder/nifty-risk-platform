#pragma once

// Instrument mapper for the short option strategy drill (LIVE-TR-005;
// TPLAT-082 section 2 items 1-4; ADR-0005 H8).
//
// Joins two contract masters, read from local files by the caller, on one
// contract key (underlying, expiry date, strike, call or put):
//   - the market-data master gives the feed security id;
//   - the execution master gives the order instrument id.
// The joined contract is what the drill subscribes to and trades. Nothing
// here opens a file, a socket, or reads a clock: the caller passes the file
// contents and the run date.
//
// Every column name or position, delimiter, and value (the underlying name,
// the instrument kind, the call and put values, the exchange) is injected
// through LT_MAP_* configuration (H8); none of the venues' names is written
// in this repository. Each master is a delimited text file: RFC 4180 quoting,
// LF or CRLF line ends, an optional header row. Columns are selected by
// header name when the master has a header row, else by 1-based position.
//
// Only rows of the configured underlying, instrument kind, and exchange (if
// configured) are kept; every other row is skipped unread. A kept row that
// cannot be read (bad date, strike, option type, or lot size) fails the
// whole load (fail closed). A contract key found twice in one master is
// ambiguous and never resolves.
//
// Strike selection (TPLAT-082 section 2 item 3): the target is the spot price
// moved by otm_basis_points (100 = 1%) away from the money, rounded to the
// nearest strike_step_paise (half up). The expiry is the earliest one on or
// after the run date for which both masters list the underlying and option
// type; the target strike must exist at that expiry (no fallback to another
// strike or expiry). Integer arithmetic only.
//
// Nothing here throws.

#include <live_transport/transport_config.hpp>

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace live_transport {

enum class OptionType : std::uint8_t {
    CALL = 0,
    PUT = 1,
};

std::string_view to_string(OptionType v) noexcept;

struct OptionContractKey {
    std::string underlying;
    std::string expiry_date;  // YYYY-MM-DD
    std::uint64_t strike_paise{0};
    OptionType type{OptionType::CALL};

    friend bool operator==(const OptionContractKey&, const OptionContractKey&) = default;
    friend auto operator<=>(const OptionContractKey&, const OptionContractKey&) = default;
};

struct MappedInstrument {
    OptionContractKey key;
    std::uint64_t dhan_security_id{0};
    std::uint64_t xts_instrument_id{0};
    std::uint32_t lot_size{0};
    std::uint32_t tick_size_paise{0};  // 0 when no master gives a tick size.

    friend bool operator==(const MappedInstrument&, const MappedInstrument&) = default;
};

// ---------------------------------------------------------------------------
// Master formats (injected)
// ---------------------------------------------------------------------------

inline constexpr std::size_t max_master_bytes = 256U * 1024U * 1024U;
inline constexpr std::size_t max_master_columns = 256;
inline constexpr std::size_t max_master_kept_rows = 200000;
inline constexpr std::uint64_t max_master_id = 2147483647;
inline constexpr std::uint64_t max_master_strike_paise = 99999999;  // Rs 999,999.99
inline constexpr std::uint32_t max_master_lot_size = 100000;

// One column selector: a header name, or a 1-based position.
struct MasterColumn {
    std::string name;          // Used when the master has a header row.
    std::size_t position{0};   // Used when it has none (1-based).
};

struct MasterFormat {
    char delimiter{','};
    bool header_row{true};
    MasterColumn id;
    MasterColumn underlying;
    MasterColumn kind;
    MasterColumn expiry;
    MasterColumn strike;
    MasterColumn option_type;
    MasterColumn lot_size;
    std::optional<MasterColumn> tick_size;  // Rupees, e.g. 0.05.
    std::optional<MasterColumn> exchange;
    // The underlying is the text before the first split character, if set.
    std::optional<char> underlying_split;
    std::string underlying_value;
    std::string kind_value;
    std::string call_value;
    std::string put_value;
    std::optional<std::string> exchange_value;  // Set exactly when `exchange` is.
};

// The two masters' key prefixes.
inline constexpr std::string_view master_prefix_dhan = "LT_MAP_DHAN_";
inline constexpr std::string_view master_prefix_xts = "LT_MAP_XTS_";

// Key suffixes, appended to a prefix.
inline constexpr std::string_view master_key_delimiter = "DELIMITER";  // COMMA, PIPE, TAB, SEMICOLON
inline constexpr std::string_view master_key_header = "HEADER";        // YES or NO
inline constexpr std::string_view master_key_col_id = "COL_ID";
inline constexpr std::string_view master_key_col_underlying = "COL_UNDERLYING";
inline constexpr std::string_view master_key_col_kind = "COL_KIND";
inline constexpr std::string_view master_key_col_expiry = "COL_EXPIRY";
inline constexpr std::string_view master_key_col_strike = "COL_STRIKE";
inline constexpr std::string_view master_key_col_option_type = "COL_OPTION_TYPE";
inline constexpr std::string_view master_key_col_lot_size = "COL_LOT_SIZE";
inline constexpr std::string_view master_key_col_tick_size = "COL_TICK_SIZE";  // Optional.
inline constexpr std::string_view master_key_col_exchange = "COL_EXCHANGE";    // Optional.
inline constexpr std::string_view master_key_underlying_split =
    "UNDERLYING_SPLIT";  // Optional: HYPHEN, SPACE, UNDERSCORE
inline constexpr std::string_view master_key_underlying_value = "UNDERLYING_VALUE";
inline constexpr std::string_view master_key_kind_value = "KIND_VALUE";
inline constexpr std::string_view master_key_call_value = "CALL_VALUE";
inline constexpr std::string_view master_key_put_value = "PUT_VALUE";
inline constexpr std::string_view master_key_exchange_value = "EXCHANGE_VALUE";  // With COL_EXCHANGE.

// Reads one master format under `prefix`. Column names and values are
// protocol identifiers; positions are 1..max_master_columns. The call and
// put values differ.
std::variant<MasterFormat, ConfigError> load_master_format(const ConfigSource& source,
                                                           std::string_view prefix) noexcept;

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

// Numeric values may be reported; never change or reuse them.
enum class MasterLoadErrorKind : std::uint8_t {
    TOO_LARGE = 0,
    HEADER_MISSING = 1,      // No header row, or a selected column not in it.
    HEADER_DUPLICATE = 2,    // A selected column name appears twice in the header.
    ROW_MALFORMED = 3,       // Bad quoting, or fewer fields than a selected column.
    EXPIRY_INVALID = 4,
    STRIKE_INVALID = 5,
    OPTION_TYPE_INVALID = 6,
    ID_INVALID = 7,
    LOT_SIZE_INVALID = 8,
    TICK_SIZE_INVALID = 9,
    TOO_MANY_ROWS = 10,
    OUT_OF_MEMORY = 11,
};

std::string_view to_string(MasterLoadErrorKind v) noexcept;

// `line` is the 1-based line number (0 when no single line is at fault).
// Never carries the line's text.
struct MasterLoadError {
    MasterLoadErrorKind kind;
    std::size_t line;

    friend bool operator==(const MasterLoadError&, const MasterLoadError&) = default;
};

// Parses YYYY-MM-DD at the start of `text` (anything after the tenth
// character must start with ' ' or 'T'). Checks the calendar date.
std::optional<std::string> parse_master_date(std::string_view text) noexcept;

// Parses a non-negative decimal amount of rupees ("25000", "25000.00000",
// "0.05") to whole paise; refused if it is not a whole number of paise.
std::optional<std::uint64_t> parse_master_paise(std::string_view text) noexcept;

// The target strike: spot moved otm_basis_points away from the money (up for
// a call, down for a put), rounded half up to the nearest step. nullopt on
// a zero spot or step, or a put moved to zero or below.
std::optional<std::uint64_t> otm_strike_paise(std::uint64_t spot_paise,
                                              std::uint32_t otm_basis_points, OptionType type,
                                              std::uint64_t strike_step_paise) noexcept;

class InstrumentMapper {
  public:
    InstrumentMapper(MasterFormat dhan_format, MasterFormat xts_format) noexcept;

    // Each replaces what that master held before. On failure the master is
    // left empty. Returns the number of rows kept.
    std::variant<std::size_t, MasterLoadError> load_dhan_master(std::string_view content) noexcept;
    std::variant<std::size_t, MasterLoadError> load_xts_master(std::string_view content) noexcept;

    // The contract under `key` if each master lists it exactly once and their
    // lot sizes (and tick sizes, where both give one) agree.
    [[nodiscard]] std::optional<MappedInstrument>
    resolve(const OptionContractKey& key) const noexcept;

    // The earliest expiry on or after `current_date` (YYYY-MM-DD) for which
    // both masters list `underlying` and `type`.
    [[nodiscard]] std::optional<std::string> nearest_expiry(std::string_view underlying,
                                                            OptionType type,
                                                            std::string_view current_date) const noexcept;

    // LIVE-TR-023: the expiry of the given rank among the distinct expiries on or
    // after `current_date` that pass the nearest_expiry() rules (rank 0 = nearest,
    // 1 = the next one). nullopt if fewer than rank + 1 such expiries exist.
    [[nodiscard]] std::optional<std::string> ranked_expiry(std::string_view underlying,
                                                           OptionType type,
                                                           std::string_view current_date,
                                                           std::size_t rank) const noexcept;

    // The contract whose execution master row has order instrument id `id`,
    // joined to the market-data master by resolve() (LIVE-TR-007). nullopt if
    // no kept row or more than one kept row has that id, or resolve() refuses.
    [[nodiscard]] std::optional<MappedInstrument> resolve_xts_id(std::uint64_t id) const noexcept;

    // nearest_expiry() and otm_strike_paise(), then resolve().
    [[nodiscard]] std::optional<MappedInstrument>
    resolve_otm_strike(std::string_view underlying, std::uint64_t spot_paise,
                       std::uint32_t otm_basis_points, std::uint64_t strike_step_paise,
                       OptionType type, std::string_view current_date) const noexcept;

  private:
    struct Row {
        std::uint64_t id{0};
        std::uint32_t lot_size{0};
        std::uint32_t tick_size_paise{0};
        std::uint32_t count{0};  // Rows with this key; more than one is ambiguous.
    };
    using Table = std::map<OptionContractKey, Row>;

    static std::variant<std::size_t, MasterLoadError>
    load(const MasterFormat& format, std::string_view content, Table& out) noexcept;

    MasterFormat dhan_format_;
    MasterFormat xts_format_;
    Table dhan_;
    Table xts_;
};

}  // namespace live_transport
