// Unit and property tests for the risk-config loader (TPLAT-021): the text
// format, every ConfigLoadError, the approval record and the two-person rule,
// checksum binding of every field including the metadata (INV-04),
// activation times, the CONFIG_LIFECYCLE audit payload, the path from a bad
// config to DISABLED in the TradingStateMachine, and source scans.
// Self-contained and offline; no external test framework.
//
// Usage: config_loader_test <repository root>
// The repository root is used to read risk-limit-schema.md and to scan the
// sources; the test writes no files. All config values are synthetic
// placeholders. Checks are runtime code and are unaffected by NDEBUG
// (ADR-0002 decision 7).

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
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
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

using Error = r::ConfigLoadError;
using Key = r::ConfigKey;
using State = d::ReachableTradingState;
using Loaded = r::ConfigResult<r::LoadedRiskConfig>;

// ---------------------------------------------------------------------------
// Minimal test harness
// ---------------------------------------------------------------------------

int g_failures = 0;
int g_checks = 0;
std::array<bool, r::all_config_load_errors.size()> g_error_seen{};

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

std::string str(std::string_view a, std::string_view b)
{
    std::string s{a};
    s += ": ";
    s += b;
    return s;
}

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

constexpr bool keys_are_dense()
{
    for (std::size_t i = 0; i < r::all_config_keys.size(); ++i) {
        if (static_cast<std::size_t>(r::all_config_keys[i]) != i ||
            r::config_key_text(r::all_config_keys[i]) == "INVALID") {
            return false;
        }
    }
    return true;
}

constexpr bool errors_are_dense()
{
    for (std::size_t i = 0; i < r::all_config_load_errors.size(); ++i) {
        if (static_cast<std::size_t>(r::all_config_load_errors[i]) != i ||
            r::to_string(r::all_config_load_errors[i]) == "INVALID") {
            return false;
        }
    }
    return true;
}

static_assert(keys_are_dense());
static_assert(errors_are_dense());
static_assert(r::all_config_keys.size() == 27);
// Journaled numeric values never move.
static_assert(static_cast<int>(Error::MALFORMED_VALUE) == 6);
static_assert(static_cast<int>(Error::RESOURCE_EXHAUSTED) == 19);
static_assert(static_cast<int>(Key::DECISION_TTL_MS) == 26);
static_assert(static_cast<int>(a::ConfigLifecycleStage::ACTIVATION) == 2);
static_assert(static_cast<int>(a::ConfigLifecycleOutcome::REJECTED) == 1);
static_assert(a::config_lifecycle_format_version == 1);
static_assert(r::risk_config_schema_version == 1);
static_assert(r::max_config_text_bytes == 65'536);
static_assert(noexcept(r::parse_risk_config(std::string_view{},
                                            std::declval<const r::ConfigApprovalRecord&>())));
static_assert(noexcept(r::activate_risk_config(std::declval<const r::LoadedRiskConfig&>(),
                                               d::Timestamp{0})));

// ---------------------------------------------------------------------------
// Test data (synthetic placeholders only; no real limits)
// ---------------------------------------------------------------------------

// 1'700'000'000 s after the epoch is 2023-11-14T22:13:20Z.
constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t base_time = 1'700'000'000 * second;
constexpr std::int64_t effective_time = base_time - 3'600 * second;  // 21:13:20Z
constexpr std::int64_t approval_time = base_time - 7'200 * second;   // 20:13:20Z
constexpr std::string_view effective_text = "2023-11-14T21:13:20Z";

d::Money money(std::string_view text) { return *d::Money::parse(text); }
d::Price px(std::string_view text) { return *d::Price::parse(text); }

// The config the base text describes, built independently of the loader.
r::RiskConfig expected_config()
{
    r::RiskConfig c;
    c.version = d::ConfigVersion::create("RISK-PAPER-7");
    c.schema_version = 1u;
    c.mode = State::PAPER;
    c.effective_from = d::Timestamp{effective_time};
    c.change_record_id = r::ChangeRecordId::create("CR-2026-0042");
    c.allowed_modes = std::vector<State>{State::PAPER};
    c.allowed_instruments =
        std::vector<d::InstrumentId>{d::InstrumentId{101}, d::InstrumentId{102}};
    c.allowed_strategies = std::vector<d::StrategyId>{d::StrategyId{5}, d::StrategyId{6}};
    c.allowed_order_types = std::vector<d::OrderType>{d::OrderType::LIMIT, d::OrderType::MARKET};
    c.max_market_data_age = d::Duration{1'500 * (second / 1'000)};
    c.max_price_deviation_bps = 250u;
    c.min_order_quantity = d::Quantity{1};
    c.max_order_quantity = d::Quantity{1'000};
    c.lot_size = d::Quantity{1};
    c.max_order_notional = money("50000.5");
    c.max_open_orders = 10u;
    c.max_orders_per_window = 3u;
    c.order_rate_window = d::Duration{1'000 * (second / 1'000)};
    c.max_position = d::Quantity{500};
    c.max_gross_exposure = money("200000");
    c.max_net_exposure = money("100000");
    c.max_daily_loss = money("10000");
    c.max_drawdown = money("20000");
    c.loss_breach_policy = r::LossBreachPolicy::REDUCE_ONLY;
    c.min_margin_buffer = money("100.25");
    c.decision_ttl = d::Duration{5'000 * (second / 1'000)};
    c.checksum = r::compute_config_checksum(c);
    return c;
}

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

using Fields = std::vector<std::pair<std::string, std::string>>;

// The base text's keys and values, in canonical key order.
Fields base_fields()
{
    return Fields{
        {"schema_version", "1"},
        {"config_version", "RISK-PAPER-7"},
        {"checksum", hex(*expected_config().checksum)},
        {"mode", "PAPER"},
        {"effective_from", std::string{effective_text}},
        {"change_record_id", "CR-2026-0042"},
        {"allowed_modes", "[PAPER]"},
        {"allowed_instruments", "[101, 102]"},
        {"allowed_strategies", "[5, 6]"},
        {"allowed_order_types", "[LIMIT, MARKET]"},
        {"max_market_data_age_ms", "1500"},
        {"max_price_deviation_bps", "250"},
        {"min_order_quantity", "1"},
        {"max_order_quantity", "1000"},
        {"lot_size", "1"},
        {"max_order_notional", "50000.5"},
        {"max_open_orders", "10"},
        {"max_orders_per_window", "3"},
        {"order_rate_window_ms", "1000"},
        {"max_position", "500"},
        {"max_gross_exposure", "200000"},
        {"max_net_exposure", "100000"},
        {"max_daily_loss", "10000"},
        {"max_drawdown", "20000"},
        {"loss_breach_policy", "REDUCE_ONLY"},
        {"min_margin_buffer", "100.25"},
        {"decision_ttl_ms", "5000"},
    };
}

// A comment line, the metadata, a blank line, then the limits.
std::string render(const Fields& fields)
{
    std::string text = "# Synthetic test config; placeholder values only.\n";
    for (std::size_t i = 0; i < fields.size(); ++i) {
        text += fields[i].first + " = " + fields[i].second + "\n";
        if (fields[i].first == "change_record_id") {
            text += "\n";
        }
    }
    return text;
}

Fields with(Fields fields, std::string_view key, std::string value)
{
    for (auto& [k, v] : fields) {
        if (k == key) {
            v = std::move(value);
        }
    }
    return fields;
}

Fields without(Fields fields, std::string_view key)
{
    fields.erase(std::remove_if(fields.begin(), fields.end(),
                                [&](const auto& kv) { return kv.first == key; }),
                 fields.end());
    return fields;
}

// 1-based line of `key` in a rendered text; 0 if absent.
std::uint32_t line_of(const std::string& text, std::string_view key)
{
    std::uint32_t number = 0;
    std::size_t start = 0;
    const std::string prefix = std::string{key} + " = ";
    while (start < text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        ++number;
        if (text.compare(start, prefix.size(), prefix) == 0) {
            return number;
        }
        start = end + 1;
    }
    return 0;
}

// Number of LF-terminated lines, so an appended line has this number plus one.
std::uint32_t line_count(const std::string& text)
{
    return static_cast<std::uint32_t>(std::count(text.begin(), text.end(), '\n'));
}

r::ApprovalIdentity who(std::string_view name) { return *r::ApprovalIdentity::create(name); }

// The approval of `c`: authored by one person, approved by another.
r::ConfigApprovalRecord approval_for(const r::RiskConfig& c, std::string_view author = "author-a",
                                     std::string_view approver = "approver-b")
{
    return r::ConfigApprovalRecord{*c.version,  *c.checksum,   *c.change_record_id,
                                   who(author), who(approver), d::Timestamp{approval_time}};
}

// A text edit and the matching config edit, re-sealed: the checksum field is
// recomputed for the edited config (a correctly re-approved version).
struct Sealed {
    Fields fields;
    r::RiskConfig config;
    std::string text() const { return render(fields); }
    r::ConfigApprovalRecord approval() const { return approval_for(config); }
};

Sealed sealed(const std::function<void(Fields&, r::RiskConfig&)>& edit)
{
    Sealed s{base_fields(), expected_config()};
    edit(s.fields, s.config);
    s.config.checksum = r::compute_config_checksum(s.config);
    s.fields = with(s.fields, "checksum", hex(*s.config.checksum));
    return s;
}

std::string error_name(Error e) { return std::string{r::to_string(e)}; }

void expect_failure(const Loaded& res, Error error, std::uint32_t line, std::optional<Key> key,
                    std::string_view what)
{
    check(!res.has_value(), str(what, "refused"));
    if (res.has_value()) {
        return;
    }
    const r::ConfigLoadFailure& f = res.failure();
    check(f.error == error,
          str(what, "error " + error_name(error) + ", got " + error_name(f.error)));
    check(f.line == line,
          str(what, "line " + std::to_string(line) + ", got " + std::to_string(f.line)));
    check(f.key == key,
          str(what, "key " + std::string{key ? r::config_key_text(*key) : "none"} + ", got " +
                        std::string{f.key ? r::config_key_text(*f.key) : "none"}));
    if (f.error == error) {
        g_error_seen[static_cast<std::size_t>(error)] = true;
    }
}

void expect_loaded(const Loaded& res, const r::RiskConfig& config, std::string_view what)
{
    check(res.has_value(), str(what, "accepted"));
    if (!res.has_value()) {
        std::fprintf(stderr, "  (%s line %u)\n", r::to_string(res.failure().error).data(),
                     res.failure().line);
        return;
    }
    const r::LoadedRiskConfig& l = res.value();
    check(l.config == config, str(what, "config equals the expected config field by field"));
    check(l.record == d::ConfigRecord{*config.version, *config.checksum},
          str(what, "record is {version, checksum}"));
    check(l.effective_from == *config.effective_from, str(what, "effective_from"));
}

// ---------------------------------------------------------------------------
// Valid configs
// ---------------------------------------------------------------------------

void test_valid()
{
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const std::string text = render(base_fields());
    const Loaded res = r::parse_risk_config(text, approval);
    expect_loaded(res, expected, "base config");
    if (res.has_value()) {
        check(res.value().approval == approval, "loaded config carries its approval record");
        const Loaded again = r::parse_risk_config(text, approval);
        check(again.has_value() && again.value() == res.value(), "parsing is deterministic");
        const Loaded active = r::activate_risk_config(res.value(), d::Timestamp{base_time});
        check(active.has_value() && active.value() == res.value(),
              "activation returns the config unchanged");
        // The loader's output is exactly what RiskEngine accepts (INV-04).
        check(!r::validate_risk_config(res.value().config, res.value().record).has_value(),
              "RiskEngine validation accepts the loaded config and record");
    }

    // Key order is free; comments and blank lines are ignored.
    Fields reversed = base_fields();
    std::reverse(reversed.begin(), reversed.end());
    expect_loaded(r::parse_risk_config(render(reversed), approval), expected,
                  "keys in reverse order");
    std::string bare;
    for (const auto& [k, v] : base_fields()) {
        bare += k + " = " + v + "\n";
    }
    expect_loaded(r::parse_risk_config(bare, approval), expected, "no comments or blank lines");
    expect_loaded(r::parse_risk_config("#\n\n# more\n" + bare + "\n#end\n", approval), expected,
                  "extra comments and blank lines");

    // Size boundary: exactly max_config_text_bytes is accepted.
    const std::size_t pad = r::max_config_text_bytes - text.size();
    const std::string padded = "#" + std::string(pad - 2, 'x') + "\n" + text;
    check(padded.size() == r::max_config_text_bytes, "padded text is exactly the maximum size");
    expect_loaded(r::parse_risk_config(padded, approval), expected, "text of exactly maximum size");

    // Boundary values that are allowed, each correctly re-sealed.
    const std::vector<std::pair<std::string_view, std::function<void(Fields&, r::RiskConfig&)>>>
        allowed{
            {"net == gross",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_net_exposure", "200000");
                 c.max_net_exposure = money("200000");
             }},
            {"max qty == min qty",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_order_quantity", "1");
                 c.max_order_quantity = d::Quantity{1};
             }},
            {"age 0",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_market_data_age_ms", "0");
                 c.max_market_data_age = d::Duration{0};
             }},
            {"bps 0",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_price_deviation_bps", "0");
                 c.max_price_deviation_bps = 0u;
             }},
            {"bps 10000",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_price_deviation_bps", "10000");
                 c.max_price_deviation_bps = 10'000u;
             }},
            {"margin buffer 0",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "min_margin_buffer", "0");
                 c.min_margin_buffer = money("0");
             }},
            {"empty allow-lists (deny all)",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(with(with(f, "allowed_instruments", "[]"), "allowed_strategies", "[]"),
                          "allowed_order_types", "[]");
                 c.allowed_instruments->clear();
                 c.allowed_strategies->clear();
                 c.allowed_order_types->clear();
             }},
            {"SHADOW limit set",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(with(f, "mode", "SHADOW"), "allowed_modes", "[SHADOW]");
                 c.mode = State::SHADOW;
                 c.allowed_modes = std::vector<State>{State::SHADOW};
             }},
            {"HALT policy",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "loss_breach_policy", "HALT");
                 c.loss_breach_policy = r::LossBreachPolicy::HALT;
             }},
            {"largest u64 instrument ID",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "allowed_instruments", "[18446744073709551615]");
                 c.allowed_instruments = std::vector<d::InstrumentId>{
                     d::InstrumentId{std::numeric_limits<std::uint64_t>::max()}};
             }},
            {"leap day 2024",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "effective_from", "2024-02-29T00:00:00Z");
                 // 19'782 days from 1970-01-01 to 2024-02-29.
                 c.effective_from = d::Timestamp{19'782LL * 86'400 * second};
             }},
            {"epoch",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "effective_from", "1970-01-01T00:00:00Z");
                 c.effective_from = d::Timestamp{0};
             }},
            {"before the epoch",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "effective_from", "1969-12-31T23:59:59Z");
                 c.effective_from = d::Timestamp{-second};
             }},
            {"latest representable second",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "effective_from", "2262-04-11T23:47:16Z");
                 c.effective_from = d::Timestamp{9'223'372'036 * second};
             }},
            {"money with four decimals",
             [](Fields& f, r::RiskConfig& c) {
                 f = with(f, "max_daily_loss", "9999.9999");
                 c.max_daily_loss = money("9999.9999");
             }},
        };
    for (const auto& [name, edit] : allowed) {
        const Sealed s = sealed(edit);
        expect_loaded(r::parse_risk_config(s.text(), s.approval()), s.config, name);
    }
    // The leap-day constant is also checked against the civil-date formula
    // used by an independent computation: 2024-01-01 is 19'723 days after the
    // epoch (54 years, 13 leap days), plus 31 + 28 days.
    check(19'723 + 31 + 28 == 19'782, "leap-day day count");
    check((54 * 365 + 13) == 19'723, "2024-01-01 day count");
}

// ---------------------------------------------------------------------------
// Text errors (stage LOAD)
// ---------------------------------------------------------------------------

void test_text_errors()
{
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const std::string text = render(base_fields());
    const auto parse = [&](const std::string& t) { return r::parse_risk_config(t, approval); };

    // Size.
    const std::string too_large =
        "#" + std::string(r::max_config_text_bytes - text.size() - 1, 'x') + "\n" + text;
    check(too_large.size() == r::max_config_text_bytes + 1, "text one byte over the maximum");
    expect_failure(parse(too_large), Error::TEXT_TOO_LARGE, 0, std::nullopt, "one byte too large");

    // Line endings.
    {
        std::string crlf = text;
        crlf.insert(crlf.find('\n'), "\r");
        expect_failure(parse(crlf), Error::INVALID_LINE_ENDING, 1, std::nullopt, "CRLF on line 1");
        std::string all_crlf;
        for (const char c : text) {
            if (c == '\n') {
                all_crlf += "\r\n";
            } else {
                all_crlf.push_back(c);
            }
        }
        expect_failure(parse(all_crlf), Error::INVALID_LINE_ENDING, 1, std::nullopt,
                       "CRLF throughout");
        std::string lone_cr = text;
        const std::uint32_t line = line_of(text, "lot_size");
        lone_cr.insert(lone_cr.find("lot_size = 1") + 10, "\r");
        expect_failure(parse(lone_cr), Error::INVALID_LINE_ENDING, line, std::nullopt,
                       "CR inside a value");
        std::string no_final_lf = text;
        no_final_lf.pop_back();
        expect_failure(parse(no_final_lf), Error::INVALID_LINE_ENDING, line_count(text),
                       std::nullopt, "last line without LF");
    }

    // Characters outside 0x20-0x7E.
    {
        const std::uint32_t line = line_of(text, "max_position");
        const std::size_t at = text.find("max_position = 500") + 15;
        for (const char bad : {'\t', '\0', '\x7F', '\x80', '\xC3', '\xFF', '\x1B', '\v', '\f'}) {
            std::string t = text;
            t.insert(at, 1, bad);
            expect_failure(parse(t), Error::INVALID_CHARACTER, line, std::nullopt,
                           "byte " + std::to_string(static_cast<unsigned char>(bad)));
        }
    }

    // Malformed lines, each appended as a new last line.
    const std::vector<std::string> malformed_lines{
        " schema_version = 1",
        "schema_version=1",
        "schema_version  = 1",
        "schema_version =  1",
        "schema_version = 1 ",
        "schema_version =",
        "schema_version = ",
        "= 1",
        " = 1",
        " ",
        "   ",
        "Schema_version = 1",
        "SCHEMA_VERSION = 1",
        "[global]",
        "global:",
        "  max_gross_exposure: 1",
        "global.max_gross_exposure = 1",
        "max-open-orders = 10",
        "schema_version: 1",
        "schema_version\t= 1",
        "\"schema_version\" = 1",
        "-",
        " # indented comment",
    };
    for (const std::string& bad : malformed_lines) {
        const std::string t = text + bad + "\n";
        // The tab is an invalid character before it is a malformed line.
        const Error expected_error =
            bad.find('\t') != std::string::npos ? Error::INVALID_CHARACTER : Error::MALFORMED_LINE;
        expect_failure(parse(t), expected_error, line_count(text) + 1, std::nullopt,
                       "malformed line '" + bad + "'");
    }

    // Unknown keys: schema sections this build does not support, and names
    // that differ from the loader's (risk-limit-schema.md section 2).
    const std::vector<std::string> unknown{
        "strategies = [5]",
        "strategy_id = 5",
        "underlying_key = X",
        "per_instrument_overrides = []",
        "allow_list_ref = V1",
        "require_two_sided_quote = true",
        "trading_windows = [0915-1530]",
        "timezone = UTC",
        "max_clock_offset_ms = 5",
        "kill_switch_cancel_policy = CANCEL_ALL",
        "auto_halt_on = [RMS_KILL_SWITCH]",
        "on_breach = HALT",
        "min_qty = 1",
        "max_qty = 1000",
        "max_notional = 1",
        "min_buffer = 1",
        "max_data_age_ms = 1",
        "lot_rules = X",
        "source = X",
        "max_exposure = 1",
        "decision_ttl = 5000",
        "order_rate_window = 1000",
        "config_checksum = 00",
        "schema_version2 = 1",
    };
    for (const std::string& bad : unknown) {
        expect_failure(parse(text + bad + "\n"), Error::UNKNOWN_KEY, line_count(text) + 1,
                       std::nullopt, "unknown key '" + bad + "'");
    }

    // Every key, repeated (same value) and missing.
    for (const auto& [k, v] : base_fields()) {
        const auto key = *std::find_if(r::all_config_keys.begin(), r::all_config_keys.end(),
                                       [&](Key x) { return r::config_key_text(x) == k; });
        expect_failure(parse(text + k + " = " + v + "\n"), Error::DUPLICATE_KEY,
                       line_count(text) + 1, key, "duplicate " + k);
        expect_failure(parse(render(without(base_fields(), k))), Error::MISSING_FIELD, 0, key,
                       "missing " + k);
    }
    expect_failure(parse(""), Error::MISSING_FIELD, 0, Key::SCHEMA_VERSION, "empty text");
    expect_failure(parse("# only a comment\n\n"), Error::MISSING_FIELD, 0, Key::SCHEMA_VERSION,
                   "comments only");

    // The first problem in the text wins, even with a bad approval record.
    const r::ConfigApprovalRecord self = approval_for(expected, "same", "same");
    expect_failure(r::parse_risk_config(text + "bogus = 1\n", self), Error::UNKNOWN_KEY,
                   line_count(text) + 1, std::nullopt, "text error before approval error");
}

// ---------------------------------------------------------------------------
// Value errors (stage LOAD)
// ---------------------------------------------------------------------------

void test_value_errors()
{
    const r::ConfigApprovalRecord approval = approval_for(expected_config());
    struct Case {
        std::string key;
        std::string value;
        Error error;
    };
    const Error mv = Error::MALFORMED_VALUE;
    const Error oor = Error::OUT_OF_RANGE;
    const std::vector<Case> cases{
        {"schema_version", "01", mv},
        {"schema_version", "+1", mv},
        {"schema_version", "-1", mv},
        {"schema_version", "1.0", mv},
        {"schema_version", "0x1", mv},
        {"schema_version", "1e0", mv},
        {"schema_version", "one", mv},
        {"schema_version", "4294967296", oor},
        {"schema_version", "99999999999999999999999", oor},
        {"config_version", "RISK PAPER", mv},
        {"config_version", std::string(65, 'V'), mv},
        {"checksum", std::string(64, 'A'), mv},
        {"checksum", std::string(63, 'a'), mv},
        {"checksum", std::string(65, 'a'), mv},
        {"checksum", std::string(63, 'a') + "g", mv},
        {"checksum", "0x" + std::string(62, 'a'), mv},
        {"mode", "paper", mv},
        {"mode", "Paper", mv},
        {"mode", "LIVE", mv},
        {"mode", "LIMITED_LIVE", mv},
        {"mode", "4", mv},
        {"effective_from", "2023-11-14 21:13:20Z", mv},
        {"effective_from", "2023-11-14T21:13:20", mv},
        {"effective_from", "2023-11-14T21:13:20+05:30", mv},
        {"effective_from", "2023-11-14T21:13:20.000Z", mv},
        {"effective_from", "2023-11-14t21:13:20z", mv},
        {"effective_from", "2023-11-14T21:13:20z", mv},
        {"effective_from", "23-11-14T21:13:20Z", mv},
        {"effective_from", "2023-1-14T21:13:20Z", mv},
        {"effective_from", "2023-13-01T00:00:00Z", mv},
        {"effective_from", "2023-00-01T00:00:00Z", mv},
        {"effective_from", "2023-01-00T00:00:00Z", mv},
        {"effective_from", "2023-02-29T00:00:00Z", mv},
        {"effective_from", "2100-02-29T00:00:00Z", mv},
        {"effective_from", "2023-04-31T00:00:00Z", mv},
        {"effective_from", "2023-11-14T24:00:00Z", mv},
        {"effective_from", "2023-11-14T23:60:00Z", mv},
        {"effective_from", "2023-11-14T23:59:60Z", mv},
        {"effective_from", "1700000000000000000", mv},
        {"effective_from", "2262-04-11T23:47:17Z", oor},
        {"effective_from", "9999-12-31T23:59:59Z", oor},
        {"effective_from", "1677-09-21T00:12:43Z", oor},
        {"effective_from", "0000-01-01T00:00:00Z", oor},
        {"change_record_id", "CR 42", mv},
        {"change_record_id", std::string(65, 'C'), mv},
        {"allowed_modes", "PAPER", mv},
        {"allowed_modes", "[PAPER", mv},
        {"allowed_modes", "PAPER]", mv},
        {"allowed_modes", "[ PAPER]", mv},
        {"allowed_modes", "[PAPER ]", mv},
        {"allowed_modes", "[PAPER,SHADOW]", mv},
        {"allowed_modes", "[PAPER,  SHADOW]", mv},
        {"allowed_modes", "[PAPER, ]", mv},
        {"allowed_modes", "[, PAPER]", mv},
        {"allowed_modes", "[PAPER, PAPER]", mv},
        {"allowed_modes", "[paper]", mv},
        {"allowed_modes", "[LIVE]", mv},
        {"allowed_modes", "[[PAPER]]", mv},
        {"allowed_instruments", "[101, 101]", mv},
        {"allowed_instruments", "[101,102]", mv},
        {"allowed_instruments", "[101, x]", mv},
        {"allowed_instruments", "[-1]", mv},
        {"allowed_instruments", "[01]", mv},
        {"allowed_instruments", "[18446744073709551616]", mv},
        {"allowed_instruments", "101", mv},
        {"allowed_strategies", "[5, 5]", mv},
        {"allowed_strategies", "[5.0]", mv},
        {"allowed_order_types", "[LIMIT, STOP]", mv},
        {"allowed_order_types", "[limit]", mv},
        {"allowed_order_types", "[LIMIT, LIMIT]", mv},
        {"max_market_data_age_ms", "1.5", mv},
        {"max_market_data_age_ms", "-1", mv},
        {"max_market_data_age_ms", "1500ms", mv},
        {"max_market_data_age_ms", "9223372036855", oor},
        {"max_market_data_age_ms", "9223372036854775808", oor},
        {"max_price_deviation_bps", "4294967296", oor},
        {"max_price_deviation_bps", "2.5", mv},
        {"min_order_quantity", "1.0", mv},
        {"min_order_quantity", "-1", mv},
        {"min_order_quantity", "9223372036854775808", oor},
        {"max_order_quantity", "1e3", mv},
        {"lot_size", "0x1", mv},
        {"max_order_notional", "50000.00001", mv},
        {"max_order_notional", "5e4", mv},
        {"max_order_notional", "50,000", mv},
        {"max_order_notional", "abc", mv},
        {"max_order_notional", ".5", mv},
        {"max_order_notional", "5.", mv},
        {"max_order_notional", "+5", mv},
        {"max_order_notional", "922337203685477.5808", mv},
        {"max_open_orders", "10 # ten", mv},
        {"max_open_orders", "ten", mv},
        {"max_orders_per_window", "4294967296", oor},
        {"order_rate_window_ms", "1s", mv},
        {"max_position", "500.0", mv},
        {"max_gross_exposure", "1_000", mv},
        {"max_net_exposure", "--1", mv},
        {"max_daily_loss", "10000.0.0", mv},
        {"max_drawdown", "INF", mv},
        {"loss_breach_policy", "halt", mv},
        {"loss_breach_policy", "REDUCE-ONLY", mv},
        {"loss_breach_policy", "STOP", mv},
        {"loss_breach_policy", "0", mv},
        {"min_margin_buffer", "NaN", mv},
        {"decision_ttl_ms", "5s", mv},
        {"decision_ttl_ms", "9223372036855", oor},
    };
    for (const Case& c : cases) {
        const std::string text = render(with(base_fields(), c.key, c.value));
        const auto key = *std::find_if(r::all_config_keys.begin(), r::all_config_keys.end(),
                                       [&](Key x) { return r::config_key_text(x) == c.key; });
        expect_failure(r::parse_risk_config(text, approval), c.error, line_of(text, c.key), key,
                       c.key + " = '" + c.value + "'");
    }
}

// ---------------------------------------------------------------------------
// Validation errors (stage VALIDATION)
// ---------------------------------------------------------------------------

void test_validation_errors()
{
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const auto parse_fields = [&](const Fields& f) {
        return r::parse_risk_config(render(f), approval);
    };
    const auto line = [](const Fields& f, std::string_view key) { return line_of(render(f), key); };

    // Schema version.
    for (const std::string v : {"0", "2", "4294967295"}) {
        const Fields f = with(base_fields(), "schema_version", v);
        expect_failure(parse_fields(f), Error::UNSUPPORTED_SCHEMA_VERSION,
                       line(f, "schema_version"), Key::SCHEMA_VERSION, "schema_version " + v);
    }

    // Hierarchy: child limit above parent.
    {
        const Fields f = with(base_fields(), "max_net_exposure", "200000.0001");
        expect_failure(parse_fields(f), Error::HIERARCHY_VIOLATION, line(f, "max_net_exposure"),
                       Key::MAX_NET_EXPOSURE, "net above gross");
        const Fields g = with(base_fields(), "max_order_quantity", "0");
        expect_failure(parse_fields(g), Error::HIERARCHY_VIOLATION, line(g, "max_order_quantity"),
                       Key::MAX_ORDER_QUANTITY, "max qty below min qty");
        const Fields h =
            with(with(base_fields(), "min_order_quantity", "1001"), "max_order_quantity", "1000");
        expect_failure(parse_fields(h), Error::HIERARCHY_VIOLATION, line(h, "max_order_quantity"),
                       Key::MAX_ORDER_QUANTITY, "min qty above max qty");
    }

    // Mode: allowed_modes must be exactly [mode].
    for (const auto& [mode, modes] :
         std::vector<std::pair<std::string, std::string>>{{"PAPER", "[PAPER, SHADOW]"},
                                                          {"PAPER", "[SHADOW, PAPER]"},
                                                          {"PAPER", "[SHADOW]"},
                                                          {"PAPER", "[]"},
                                                          {"SHADOW", "[PAPER]"},
                                                          {"HALTED", "[PAPER]"}}) {
        const Fields f = with(with(base_fields(), "mode", mode), "allowed_modes", modes);
        expect_failure(parse_fields(f), Error::MODE_MISMATCH, line(f, "allowed_modes"),
                       Key::ALLOWED_MODES, "mode " + mode + " with " + modes);
    }

    // Structural bounds (RiskEngine's check). Bounds come before the checksum,
    // so these need no re-seal.
    const std::vector<Fields> out_of_range{
        with(base_fields(), "max_price_deviation_bps", "10001"),
        with(base_fields(), "min_order_quantity", "0"),
        with(base_fields(), "lot_size", "0"),
        with(base_fields(), "max_order_notional", "0"),
        with(base_fields(), "max_order_notional", "-1"),
        with(base_fields(), "max_open_orders", "0"),
        with(base_fields(), "max_orders_per_window", "0"),
        with(base_fields(), "order_rate_window_ms", "0"),
        with(base_fields(), "max_position", "0"),
        with(with(base_fields(), "max_gross_exposure", "0"), "max_net_exposure", "0"),
        with(base_fields(), "max_net_exposure", "0"),
        with(base_fields(), "max_net_exposure", "-5"),
        with(base_fields(), "max_daily_loss", "0"),
        with(base_fields(), "max_drawdown", "0"),
        with(base_fields(), "max_drawdown", "-0.0001"),
        with(base_fields(), "min_margin_buffer", "-0.0001"),
        with(base_fields(), "decision_ttl_ms", "0"),
        with(base_fields(), "allowed_instruments", "[0, 101]"),
        with(base_fields(), "allowed_strategies", "[5, 0]"),
        with(with(base_fields(), "mode", "HALTED"), "allowed_modes", "[HALTED]"),
        with(with(base_fields(), "mode", "REPLAY"), "allowed_modes", "[REPLAY]"),
        with(with(base_fields(), "mode", "BOOT"), "allowed_modes", "[BOOT]"),
        with(with(base_fields(), "mode", "DISABLED"), "allowed_modes", "[DISABLED]"),
    };
    for (std::size_t i = 0; i < out_of_range.size(); ++i) {
        expect_failure(parse_fields(out_of_range[i]), Error::OUT_OF_RANGE, 0, std::nullopt,
                       "bound case " + std::to_string(i));
    }

    // INV-04: every field is bound by the checksum, the metadata included.
    // Each edit uses a valid value and keeps the old checksum.
    const std::vector<std::pair<std::string, std::string>> edits{
        {"config_version", "RISK-PAPER-8"},
        {"effective_from", "2023-11-14T21:13:21Z"},
        {"effective_from", "2023-11-14T20:13:20Z"},
        {"change_record_id", "CR-2026-0043"},
        {"allowed_instruments", "[101, 102, 103]"},
        {"allowed_instruments", "[102, 101]"},
        {"allowed_strategies", "[5]"},
        {"allowed_order_types", "[LIMIT]"},
        {"max_market_data_age_ms", "1501"},
        {"max_price_deviation_bps", "251"},
        {"min_order_quantity", "2"},
        {"max_order_quantity", "999"},
        {"lot_size", "2"},
        {"max_order_notional", "50000.4999"},
        {"max_open_orders", "11"},
        {"max_orders_per_window", "4"},
        {"order_rate_window_ms", "1001"},
        {"max_position", "501"},
        {"max_gross_exposure", "200000.0001"},
        {"max_net_exposure", "99999.9999"},
        {"max_daily_loss", "10000.0001"},
        {"max_drawdown", "19999"},
        {"loss_breach_policy", "HALT"},
        {"min_margin_buffer", "100.2501"},
        {"decision_ttl_ms", "5001"},
    };
    std::vector<bool> key_edited(r::all_config_keys.size(), false);
    for (const auto& [key, value] : edits) {
        const Fields f = with(base_fields(), key, value);
        expect_failure(parse_fields(f), Error::CHECKSUM_MISMATCH, line(f, "checksum"),
                       Key::CHECKSUM, "tampered " + key + " = " + value);
        for (const Key k : r::all_config_keys) {
            if (r::config_key_text(k) == key) {
                key_edited[static_cast<std::size_t>(k)] = true;
            }
        }
    }
    {
        // mode and allowed_modes change together (the mode rule).
        const Fields f = with(with(base_fields(), "mode", "SHADOW"), "allowed_modes", "[SHADOW]");
        expect_failure(parse_fields(f), Error::CHECKSUM_MISMATCH, line(f, "checksum"),
                       Key::CHECKSUM, "tampered mode and allowed_modes");
        key_edited[static_cast<std::size_t>(Key::MODE)] = true;
        key_edited[static_cast<std::size_t>(Key::ALLOWED_MODES)] = true;
        // schema_version is refused before the checksum (above); the checksum
        // field itself is edited below.
        key_edited[static_cast<std::size_t>(Key::SCHEMA_VERSION)] = true;
        key_edited[static_cast<std::size_t>(Key::CHECKSUM)] = true;
    }
    check(std::all_of(key_edited.begin(), key_edited.end(), [](bool b) { return b; }),
          "every key has a tamper case");
    {
        std::string sum = hex(*expected.checksum);
        sum[10] = sum[10] == '0' ? '1' : '0';
        const Fields f = with(base_fields(), "checksum", sum);
        expect_failure(parse_fields(f), Error::CHECKSUM_MISMATCH, line(f, "checksum"),
                       Key::CHECKSUM, "corrupted checksum digit");
    }

    // Approval record mismatches, with correctly sealed text.
    const std::string text = render(base_fields());
    const std::uint32_t checksum_line = line_of(text, "checksum");
    {
        r::ConfigApprovalRecord bad = approval;
        auto bytes = bad.checksum.bytes();
        bytes[31] = static_cast<std::uint8_t>(bytes[31] ^ 0x80u);
        bad.checksum = d::Sha256Digest{bytes};
        expect_failure(r::parse_risk_config(text, bad), Error::NOT_APPROVED, checksum_line,
                       Key::CHECKSUM, "approval checksum differs");
    }
    {
        r::ConfigApprovalRecord bad = approval;
        bad.version = *d::ConfigVersion::create("RISK-PAPER-6");
        expect_failure(r::parse_risk_config(text, bad), Error::NOT_APPROVED,
                       line_of(text, "config_version"), Key::CONFIG_VERSION,
                       "approval version differs");
    }
    {
        r::ConfigApprovalRecord bad = approval;
        bad.change_record_id = *r::ChangeRecordId::create("CR-2026-0041");
        expect_failure(r::parse_risk_config(text, bad), Error::NOT_APPROVED,
                       line_of(text, "change_record_id"), Key::CHANGE_RECORD_ID,
                       "approval change record differs");
    }
    {
        // Loosened and correctly re-sealed, but approved under the old record.
        const Sealed s = sealed([](Fields& f, r::RiskConfig& c) {
            f = with(f, "max_position", "501");
            c.max_position = d::Quantity{501};
        });
        expect_failure(r::parse_risk_config(s.text(), approval), Error::NOT_APPROVED,
                       line_of(s.text(), "checksum"), Key::CHECKSUM,
                       "re-sealed edit without a new approval");
        expect_loaded(r::parse_risk_config(s.text(), s.approval()), s.config,
                      "re-sealed edit with its own approval");
    }

    // The two-person rule.
    for (const auto& [author, approver] : std::vector<std::pair<std::string, std::string>>{
             {"alice", "alice"}, {"Alice", "ALICE"}, {"ops-1", "OPS-1"}, {"x", "x"}}) {
        expect_failure(r::parse_risk_config(text, approval_for(expected, author, approver)),
                       Error::SELF_APPROVAL, 0, std::nullopt,
                       "author " + author + " approves own config as " + approver);
    }
    expect_loaded(r::parse_risk_config(text, approval_for(expected, "alice", "alice2")), expected,
                  "distinct author and approver");
}

// ---------------------------------------------------------------------------
// Activation
// ---------------------------------------------------------------------------

void test_activation()
{
    const r::RiskConfig expected = expected_config();
    const Loaded parsed = r::parse_risk_config(render(base_fields()), approval_for(expected));
    check(parsed.has_value(), "activation fixture parses");
    if (!parsed.has_value()) {
        return;
    }
    const r::LoadedRiskConfig& loaded = parsed.value();
    const auto activate = [](const r::LoadedRiskConfig& l, std::int64_t t) {
        return r::activate_risk_config(l, d::Timestamp{t});
    };

    check(activate(loaded, effective_time).has_value(), "usable exactly at effective_from");
    check(activate(loaded, base_time).has_value(), "usable after effective_from");
    expect_failure(activate(loaded, effective_time - 1), Error::NOT_YET_EFFECTIVE, 0,
                   Key::EFFECTIVE_FROM, "one nanosecond before effective_from");
    expect_failure(activate(loaded, std::numeric_limits<std::int64_t>::min()),
                   Error::NOT_YET_APPROVED, 0, std::nullopt, "earliest clock reading");

    // A config effective before its approval: usable only from approved_at.
    const Sealed early = sealed([](Fields& f, r::RiskConfig& c) {
        f = with(f, "effective_from", "2023-11-14T19:13:20Z");
        c.effective_from = d::Timestamp{approval_time - 3'600 * second};
    });
    const Loaded early_loaded = r::parse_risk_config(early.text(), early.approval());
    check(early_loaded.has_value(), "early-effective config parses");
    if (early_loaded.has_value()) {
        expect_failure(activate(early_loaded.value(), approval_time - 1), Error::NOT_YET_APPROVED,
                       0, std::nullopt, "one nanosecond before approved_at");
        check(activate(early_loaded.value(), approval_time).has_value(),
              "usable exactly at approved_at");
    }

    // The loaded struct is re-checked in full.
    {
        r::LoadedRiskConfig l = loaded;
        l.config.max_position = d::Quantity{5'000};
        expect_failure(activate(l, base_time), Error::CHECKSUM_MISMATCH, 0, Key::CHECKSUM,
                       "limit loosened after loading");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.config.max_drawdown.reset();
        expect_failure(activate(l, base_time), Error::MISSING_FIELD, 0, Key::MAX_DRAWDOWN,
                       "field removed after loading");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.config.effective_from = d::Timestamp{0};
        l.config.checksum = r::compute_config_checksum(l.config);
        expect_failure(activate(l, base_time), Error::NOT_APPROVED, 0, Key::CHECKSUM,
                       "effective_from moved and re-sealed without approval");
    }
    {
        r::LoadedRiskConfig l = loaded;
        auto bytes = l.record.checksum.bytes();
        bytes[0] = static_cast<std::uint8_t>(bytes[0] ^ 1u);
        l.record.checksum = d::Sha256Digest{bytes};
        expect_failure(activate(l, base_time), Error::INCONSISTENT_LOADED_CONFIG, 0, std::nullopt,
                       "record edited after loading");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.effective_from = d::Timestamp{0};
        expect_failure(activate(l, base_time - 7'000 * second), Error::INCONSISTENT_LOADED_CONFIG,
                       0, std::nullopt, "effective_from copy edited after loading");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.approval.approver = l.approval.author;
        expect_failure(activate(l, base_time), Error::SELF_APPROVAL, 0, std::nullopt,
                       "approver edited to the author");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.approval.change_record_id = *r::ChangeRecordId::create("CR-OTHER");
        expect_failure(activate(l, base_time), Error::NOT_APPROVED, 0, Key::CHANGE_RECORD_ID,
                       "approval change record edited");
    }
    {
        r::LoadedRiskConfig l = loaded;
        l.config.allowed_modes->push_back(State::SHADOW);
        l.config.checksum = r::compute_config_checksum(l.config);
        l.record.checksum = *l.config.checksum;
        expect_failure(activate(l, base_time), Error::MODE_MISMATCH, 0, Key::ALLOWED_MODES,
                       "mode rule re-checked on activation");
    }
}

// ---------------------------------------------------------------------------
// Trading state (trading-state-machine.md section 2; INV-04)
// ---------------------------------------------------------------------------

d::ContractHeader header(std::uint64_t n, d::Timestamp at)
{
    return d::ContractHeader::create(d::ContractId{n}, d::ProducerId{900}, d::SequenceNumber{n}, at)
        .value();
}

// One plain limit order that passes every check with the base config.
r::RiskEvaluationResult evaluate(r::RiskEngine& engine, d::Timestamp now, State state,
                                 std::uint64_t intent_id)
{
    const auto terms =
        d::OrderTerms::create(d::InstrumentId{101}, d::StrategyId{5}, d::Side::BUY, d::Quantity{10},
                              d::OrderType::LIMIT, px("100"), d::TimeInForce::DAY);
    const auto intent =
        d::OrderIntent::create(header(intent_id, now), d::IntentId{intent_id}, terms.value());
    const auto market = d::MarketState::create(header(2, now), d::InstrumentId{101}, px("100"), now,
                                               d::Duration{0}, d::MarketValidity{true, true, true});
    const auto position = d::PositionSnapshot::create(header(3, now), d::InstrumentId{101},
                                                      d::PositionSource::INTERNAL, d::Quantity{0},
                                                      0u, money("0"), money("0"), now);
    const std::vector<d::OrderId> live;
    const r::RiskInputs inputs{
        .intent = intent.value(),
        .market = market.value(),
        .position = position.value(),
        .working_buy_quantity = d::Quantity{0},
        .working_sell_quantity = d::Quantity{0},
        .open_order_count = 0u,
        .unresolved_order_count = 0u,
        .live_client_order_ids = std::span<const d::OrderId>{live},
        .gross_exposure = money("0"),
        .net_exposure = money("0"),
        .daily_loss = money("0"),
        .drawdown = money("0"),
        .margin = r::MarginView{money("1000000"), money("1000")},
        .kill_switch_active = false,
        .kill_switch_epoch = d::KillSwitchEpoch{1},
        .execution_health = r::ExecutionHealth::HEALTHY,
        .time_health = d::TimeHealth::RELIABLE,
    };
    return engine.evaluate_order(inputs, state);
}

r::EngineIdentity identity()
{
    return r::EngineIdentity{d::ProducerId{77}, d::ContractId{1'000}, d::SequenceNumber{1},
                             d::RiskDecisionId{5'000}, d::OrderId{9'000}};
}

void test_trading_state()
{
    const d::Timestamp t{base_time};
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const auto apply = [&](d::TradingStateMachine& m, d::TradingEvent e) {
        (void)m.apply(d::TradingInput::signal(e, t));
    };

    // A refused config at BOOT: BOOT_FAILED -> DISABLED, and it stays there.
    const std::vector<std::pair<std::string, std::string>> bad_texts{
        {"missing field", render(without(base_fields(), "max_drawdown"))},
        {"tampered limit", render(with(base_fields(), "max_position", "5000"))},
        {"unknown section", render(base_fields()) + "strategies = [5]\n"},
        {"CRLF",
         [] {
             std::string s = render(base_fields());
             s.insert(s.find('\n'), "\r");
             return s;
         }()},
        {"empty", ""},
    };
    for (const auto& [name, text] : bad_texts) {
        auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, t);
        const Loaded res = r::parse_risk_config(text, approval);
        check(!res.has_value(), str(name, "refused"));
        apply(machine,
              res.has_value() ? d::TradingEvent::CONFIG_LOADED : d::TradingEvent::BOOT_FAILED);
        check(machine.reachable_state() == State::DISABLED, str(name, "BOOT -> DISABLED"));
        apply(machine, d::TradingEvent::CONFIG_LOADED);
        apply(machine, d::TradingEvent::SELF_TESTS_PASSED);
        apply(machine, d::TradingEvent::WARMUP_COMPLETE);
        apply(machine, d::TradingEvent::RECONCILIATION_MATCH);
        (void)machine.apply(d::TradingInput::mode_request(
            d::TradingEvent::HUMAN_ENABLE, d::OperatorId{1}, d::GlobalTradingState::PAPER, t));
        check(machine.reachable_state() == State::DISABLED,
              str(name, "stays DISABLED; no trading state is reached"));
    }
    {
        // Self-approval is refused the same way.
        auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, t);
        const Loaded res =
            r::parse_risk_config(render(base_fields()), approval_for(expected, "bob", "BOB"));
        apply(machine,
              res.has_value() ? d::TradingEvent::CONFIG_LOADED : d::TradingEvent::BOOT_FAILED);
        check(!res.has_value() && machine.reachable_state() == State::DISABLED,
              "self-approved config: BOOT -> DISABLED");
    }

    // Parsed, then refused on activation in SELF_TEST: SELF_TEST_FAILED -> DISABLED.
    const Loaded parsed = r::parse_risk_config(render(base_fields()), approval);
    check(parsed.has_value(), "trading-state fixture parses");
    if (!parsed.has_value()) {
        return;
    }
    {
        auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, t);
        apply(machine, d::TradingEvent::CONFIG_LOADED);
        check(machine.reachable_state() == State::SELF_TEST, "parsed config: BOOT -> SELF_TEST");
        const Loaded active =
            r::activate_risk_config(parsed.value(), d::Timestamp{effective_time - 1});
        apply(machine, active.has_value() ? d::TradingEvent::SELF_TESTS_PASSED
                                          : d::TradingEvent::SELF_TEST_FAILED);
        check(!active.has_value() && machine.reachable_state() == State::DISABLED,
              "not yet effective: SELF_TEST -> DISABLED");
    }

    // Accepted and activated: the RiskEngine takes it and approves in PAPER.
    auto machine = d::TradingStateMachine::start(d::StartupMode::MARKET_DATA, t);
    apply(machine, d::TradingEvent::CONFIG_LOADED);
    const Loaded active = r::activate_risk_config(parsed.value(), t);
    apply(machine, active.has_value() ? d::TradingEvent::SELF_TESTS_PASSED
                                      : d::TradingEvent::SELF_TEST_FAILED);
    apply(machine, d::TradingEvent::WARMUP_COMPLETE);
    apply(machine, d::TradingEvent::RECONCILIATION_MATCH);
    (void)machine.apply(d::TradingInput::mode_request(
        d::TradingEvent::HUMAN_ENABLE, d::OperatorId{1}, d::GlobalTradingState::PAPER, t));
    check(active.has_value() && machine.reachable_state() == State::PAPER,
          "valid config: reaches PAPER after MATCH and human enable");
    if (!active.has_value()) {
        return;
    }
    {
        a::MemoryJournal journal;
        d::ManualClock clock{t};
        r::RiskEngine engine{journal, clock, active.value().config, active.value().record,
                             identity()};
        check(!engine.config_error().has_value(), "engine accepts the activated config");
        const auto res = evaluate(engine, t, machine.reachable_state(), 1);
        check(res.status == r::EvaluationStatus::APPROVED && res.decision &&
                  res.decision->config() == active.value().record,
              "engine approves in PAPER; the decision carries the loaded record");
    }
    {
        // Loosened after activation: the engine refuses it and signals
        // CONFIG_MISMATCH, which disables the trading state.
        r::RiskConfig tampered = active.value().config;
        tampered.max_position = d::Quantity{5'000};
        a::MemoryJournal journal;
        d::ManualClock clock{t};
        r::RiskEngine engine{journal, clock, tampered, active.value().record, identity()};
        check(engine.config_error() == r::ConfigError::CHECKSUM_MISMATCH,
              "engine refuses a config edited after activation");
        const auto res = evaluate(engine, t, machine.reachable_state(), 2);
        check(res.status == r::EvaluationStatus::REJECTED && !res.request &&
                  res.fail_closed == d::FailClosedCause::CONFIG_MISMATCH,
              "tampered config: rejected with CONFIG_MISMATCH");
        if (res.fail_closed) {
            (void)machine.apply(d::TradingInput::trigger(*res.fail_closed, t));
        }
        check(machine.reachable_state() == State::DISABLED, "CONFIG_MISMATCH: PAPER -> DISABLED");
    }
}

// ---------------------------------------------------------------------------
// CONFIG_LIFECYCLE audit records
// ---------------------------------------------------------------------------

struct Reader {
    std::span<const std::uint8_t> bytes;
    std::size_t pos = 0;
    bool ok = true;

    std::uint64_t u(std::size_t width)
    {
        if (pos + width > bytes.size()) {
            ok = false;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < width; ++i) {
            v |= std::uint64_t{bytes[pos + i]} << (8u * i);
        }
        pos += width;
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(u(1)); }
    std::int64_t i64() { return static_cast<std::int64_t>(u(8)); }
    bool text(std::string_view expected)
    {
        if (u8() != expected.size()) {
            return false;
        }
        for (const char c : expected) {
            if (u8() != static_cast<std::uint8_t>(c)) {
                return false;
            }
        }
        return true;
    }
    bool digest(const d::Sha256Digest& expected)
    {
        bool same = true;
        for (const std::uint8_t b : expected.bytes()) {
            same = u8() == b && same;
        }
        return same;
    }
};

// Checks every field of a CONFIG_LIFECYCLE payload against the record,
// independently of the encoder.
bool payload_matches(std::span<const std::uint8_t> payload, const a::ConfigLifecycleRecord& rec)
{
    Reader in{payload};
    bool ok = in.u8() == a::config_lifecycle_format_version;
    ok = in.u8() == static_cast<std::uint8_t>(rec.stage) && ok;
    ok = in.u8() == static_cast<std::uint8_t>(rec.outcome) && ok;
    ok = in.u8() == (rec.reason ? 1 : 0) && ok;
    ok = in.u8() == rec.reason.value_or(0) && ok;
    ok = in.u8() == (rec.key ? 1 : 0) && ok;
    ok = in.u8() == rec.key.value_or(0) && ok;
    ok = in.u(4) == rec.line && ok;
    ok = in.digest(rec.text_sha256) && ok;
    ok = in.u8() == (rec.config ? 1 : 0) && ok;
    if (rec.config) {
        ok = in.text(rec.config->version.view()) && ok;
        ok = in.digest(rec.config->checksum) && ok;
    }
    ok = in.u8() == (rec.effective_from ? 1 : 0) && ok;
    ok = in.i64() == (rec.effective_from ? rec.effective_from->nanoseconds_since_epoch() : 0) && ok;
    ok = in.text(rec.approved_version.view()) && ok;
    ok = in.digest(rec.approved_checksum) && ok;
    ok = in.text(rec.change_record_id) && ok;
    ok = in.text(rec.author) && ok;
    ok = in.text(rec.approver) && ok;
    ok = in.i64() == rec.approved_at.nanoseconds_since_epoch() && ok;
    return ok && in.ok && in.pos == payload.size();
}

void test_lifecycle_audit()
{
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const std::string text = render(base_fields());
    const auto text_hash = r::config_text_sha256(text);
    check(text_hash.has_value() && text_hash == a::sha256(std::string_view{text}),
          "text hash is SHA-256 of the raw text");
    check(r::config_text_sha256(text + "\n") != text_hash, "text hash changes with the text");
    if (!text_hash) {
        return;
    }

    // Stage of each parse failure.
    for (const Error e : r::all_config_load_errors) {
        const auto n = static_cast<int>(e);
        const bool load =
            n <= static_cast<int>(Error::MALFORMED_VALUE) || e == Error::RESOURCE_EXHAUSTED;
        check(r::parse_failure_stage(e) ==
                  (load ? a::ConfigLifecycleStage::LOAD : a::ConfigLifecycleStage::VALIDATION),
              "parse failure stage of " + error_name(e));
    }

    // A full accepted sequence: LOAD, VALIDATION, ACTIVATION.
    a::MemoryJournal journal;
    std::vector<a::ConfigLifecycleRecord> written;
    const auto write = [&](const a::ConfigLifecycleRecord& rec, std::int64_t at) {
        const auto entry = a::config_lifecycle_entry(rec, d::Timestamp{at}, d::ProducerId{88});
        check(entry.has_value() && entry.value().type == d::AuditEventType::CONFIG_LIFECYCLE &&
                  entry.value().producer == d::ProducerId{88} &&
                  entry.value().timestamp == d::Timestamp{at},
              "config_lifecycle_entry fields");
        if (entry.has_value()) {
            check(journal.append(entry.value()).has_value(), "lifecycle record appended");
            written.push_back(rec);
        }
    };
    const Loaded parsed = r::parse_risk_config(text, approval);
    for (const auto stage : {a::ConfigLifecycleStage::LOAD, a::ConfigLifecycleStage::VALIDATION}) {
        const auto rec = r::config_lifecycle_record(stage, *text_hash, approval, parsed);
        check(rec.has_value() && rec->outcome == a::ConfigLifecycleOutcome::ACCEPTED &&
                  !rec->reason &&
                  rec->config == d::ConfigRecord{*expected.version, *expected.checksum} &&
                  rec->effective_from == d::Timestamp{effective_time},
              "accepted parse record");
        if (rec) {
            write(*rec, base_time);
        }
    }
    if (parsed.has_value()) {
        const Loaded active = r::activate_risk_config(parsed.value(), d::Timestamp{base_time});
        const auto rec = r::config_lifecycle_record(a::ConfigLifecycleStage::ACTIVATION, *text_hash,
                                                    approval, active);
        check(rec.has_value() && rec->outcome == a::ConfigLifecycleOutcome::ACCEPTED,
              "accepted activation record");
        if (rec) {
            write(*rec, base_time + 1);
        }
    }

    // Refusals: a text error, a validation error, an activation error.
    {
        const std::string bad = text + "bogus = 1\n";
        const Loaded res = r::parse_risk_config(bad, approval);
        const auto hash = r::config_text_sha256(bad);
        check(!res.has_value() &&
                  parse_failure_stage(res.failure().error) == a::ConfigLifecycleStage::LOAD,
              "unknown key is a LOAD failure");
        const auto rec =
            r::config_lifecycle_record(a::ConfigLifecycleStage::LOAD, *hash, approval, res);
        check(rec && rec->outcome == a::ConfigLifecycleOutcome::REJECTED &&
                  rec->reason == static_cast<std::uint8_t>(Error::UNKNOWN_KEY) && !rec->key &&
                  rec->line == line_count(text) + 1 && !rec->config && !rec->effective_from &&
                  rec->text_sha256 == *hash,
              "rejected LOAD record fields");
        if (rec) {
            write(*rec, base_time + 2);
        }
    }
    {
        const std::string bad = render(with(base_fields(), "max_position", "501"));
        const Loaded res = r::parse_risk_config(bad, approval);
        const auto stage = res.has_value() ? a::ConfigLifecycleStage::LOAD
                                           : r::parse_failure_stage(res.failure().error);
        check(stage == a::ConfigLifecycleStage::VALIDATION,
              "checksum mismatch is a VALIDATION failure");
        const auto rec =
            r::config_lifecycle_record(stage, *r::config_text_sha256(bad), approval, res);
        check(rec && rec->reason == static_cast<std::uint8_t>(Error::CHECKSUM_MISMATCH) &&
                  rec->key == static_cast<std::uint8_t>(Key::CHECKSUM) &&
                  rec->line == line_of(bad, "checksum"),
              "rejected VALIDATION record fields");
        if (rec) {
            write(*rec, base_time + 3);
        }
    }
    if (parsed.has_value()) {
        const Loaded res =
            r::activate_risk_config(parsed.value(), d::Timestamp{effective_time - 1});
        const auto rec = r::config_lifecycle_record(a::ConfigLifecycleStage::ACTIVATION, *text_hash,
                                                    approval, res);
        check(rec && rec->reason == static_cast<std::uint8_t>(Error::NOT_YET_EFFECTIVE) &&
                  rec->key == static_cast<std::uint8_t>(Key::EFFECTIVE_FROM) && rec->line == 0 &&
                  rec->author == "author-a" && rec->approver == "approver-b" &&
                  rec->change_record_id == "CR-2026-0042" &&
                  rec->approved_at == d::Timestamp{approval_time},
              "rejected ACTIVATION record fields");
        if (rec) {
            write(*rec, base_time + 4);
        }
    }

    // The journal verifies and every payload decodes field by field.
    const auto records = journal.read_all();
    check(records.has_value() && records.value().size() == written.size() && written.size() == 6,
          "six lifecycle records journaled and verified");
    if (records.has_value() && records.value().size() == written.size()) {
        for (std::size_t i = 0; i < written.size(); ++i) {
            const a::JournalRecord& rec = records.value()[i];
            check(rec.type == d::AuditEventType::CONFIG_LIFECYCLE, "record type CONFIG_LIFECYCLE");
            check(payload_matches(rec.payload, written[i]),
                  "lifecycle payload " + std::to_string(i) + " decodes field by field");
            const auto encoded = a::encode_config_lifecycle(written[i]);
            check(encoded.has_value() && encoded.value() == rec.payload,
                  "payload equals encode_config_lifecycle");
        }
    }

    // Encoder rules.
    const auto base_rec =
        r::config_lifecycle_record(a::ConfigLifecycleStage::LOAD, *text_hash, approval, parsed);
    if (!base_rec) {
        check(false, "base lifecycle record");
        return;
    }
    const auto invalid = [&](a::ConfigLifecycleRecord rec, std::string_view what) {
        const auto res = a::encode_config_lifecycle(rec);
        check(!res.has_value() && res.failure().error == a::JournalError::INVALID_ENTRY,
              str(what, "INVALID_ENTRY"));
        const auto entry = a::config_lifecycle_entry(rec, d::Timestamp{0}, d::ProducerId{88});
        check(!entry.has_value(), str(what, "no journal entry"));
    };
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.reason = std::uint8_t{3};
        invalid(rec, "ACCEPTED with a reason");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.outcome = a::ConfigLifecycleOutcome::REJECTED;
        invalid(rec, "REJECTED without a reason");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.stage = static_cast<a::ConfigLifecycleStage>(3);
        invalid(rec, "undefined stage");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.outcome = static_cast<a::ConfigLifecycleOutcome>(2);
        invalid(rec, "undefined outcome");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.author = std::string(256, 'a');
        invalid(rec, "author of 256 bytes");
        rec.author = std::string(255, 'a');
        const auto ok = a::encode_config_lifecycle(rec);
        check(ok.has_value() && payload_matches(ok.value(), rec), "author of 255 bytes encodes");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.approver = std::string(256, 'b');
        invalid(rec, "approver of 256 bytes");
        rec = *base_rec;
        rec.change_record_id = std::string(256, 'c');
        invalid(rec, "change record of 256 bytes");
    }
    {
        a::ConfigLifecycleRecord rec = *base_rec;
        rec.effective_from.reset();
        rec.config.reset();
        rec.key = static_cast<std::uint8_t>(Key::MODE);
        const auto ok = a::encode_config_lifecycle(rec);
        check(ok.has_value() && payload_matches(ok.value(), rec),
              "record without config or effective time encodes");
    }
}

// ---------------------------------------------------------------------------
// Randomized mutations (INV-04 property)
// ---------------------------------------------------------------------------

// Deterministic generator (splitmix64); no ambient randomness.
struct SplitMix {
    std::uint64_t state;
    std::uint64_t next()
    {
        std::uint64_t z = (state += 0x9E3779B97F4A7C15ull);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    std::size_t below(std::size_t n) { return static_cast<std::size_t>(next() % n); }
};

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

void test_randomized_mutations()
{
    const r::RiskConfig expected = expected_config();
    const r::ConfigApprovalRecord approval = approval_for(expected);
    const std::string base = render(base_fields());
    SplitMix rng{0x5EED'0021ull};
    int accepted = 0;
    int refused = 0;
    int violations = 0;
    int nondeterministic = 0;
    std::array<int, r::all_config_load_errors.size()> by_error{};
    constexpr int runs = 10'000;
    for (int run = 0; run < runs; ++run) {
        std::string text = base;
        const int mutations = 1 + static_cast<int>(rng.below(3));
        for (int m = 0; m < mutations; ++m) {
            std::vector<std::string> lines = split_lines(text);
            switch (rng.below(8)) {
            case 0:  // Flip one bit.
                if (!text.empty()) {
                    const std::size_t i = rng.below(text.size());
                    text[i] = static_cast<char>(text[i] ^ static_cast<char>(1u << rng.below(8)));
                }
                break;
            case 1:  // Delete one byte.
                if (!text.empty()) {
                    text.erase(rng.below(text.size()), 1);
                }
                break;
            case 2:  // Insert one printable byte.
                text.insert(rng.below(text.size() + 1), 1, static_cast<char>(0x20 + rng.below(95)));
                break;
            case 3:  // Replace a digit with another digit.
                if (!text.empty()) {
                    const std::size_t i = rng.below(text.size());
                    if (text[i] >= '0' && text[i] <= '9') {
                        text[i] = static_cast<char>('0' + (text[i] - '0' + 1 + rng.below(9)) % 10);
                    }
                }
                break;
            case 4:  // Duplicate a line.
                if (!lines.empty()) {
                    const std::size_t i = rng.below(lines.size());
                    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(i), lines[i]);
                    text = join_lines(lines);
                }
                break;
            case 5:  // Delete a line.
                if (!lines.empty()) {
                    lines.erase(lines.begin() +
                                static_cast<std::ptrdiff_t>(rng.below(lines.size())));
                    text = join_lines(lines);
                }
                break;
            case 6:  // Swap two lines.
                if (lines.size() > 1) {
                    std::swap(lines[rng.below(lines.size())], lines[rng.below(lines.size())]);
                    text = join_lines(lines);
                }
                break;
            default:  // Copy a value from one line to another.
                if (lines.size() > 1) {
                    const std::string& from = lines[rng.below(lines.size())];
                    std::string& to = lines[rng.below(lines.size())];
                    const std::size_t fe = from.find(" = ");
                    const std::size_t te = to.find(" = ");
                    if (fe != std::string::npos && te != std::string::npos) {
                        to = to.substr(0, te) + from.substr(fe);
                    }
                    text = join_lines(lines);
                }
                break;
            }
        }
        const Loaded res = r::parse_risk_config(text, approval);
        const Loaded again = r::parse_risk_config(text, approval);
        if (res.has_value()) {
            ++accepted;
            // Anything accepted is exactly the approved content.
            if (!(res.value().config == expected) ||
                !(res.value().record == d::ConfigRecord{*expected.version, *expected.checksum})) {
                ++violations;
            }
            if (!again.has_value() || !(again.value() == res.value())) {
                ++nondeterministic;
            }
        } else {
            ++refused;
            ++by_error[static_cast<std::size_t>(res.failure().error)];
            if (again.has_value() || !(again.failure() == res.failure())) {
                ++nondeterministic;
            }
        }
    }
    check(violations == 0, "no mutated text is accepted with content other than the approved one");
    check(nondeterministic == 0, "every mutated text gives the same result twice");
    check(accepted + refused == runs, "every mutation evaluated");
    check(accepted > 0, "some mutations are harmless (comments, blank lines, line order)");
    check(refused > runs / 2, "most mutations are refused");
    std::printf("config_loader_test: mutations %d accepted, %d refused;", accepted, refused);
    for (std::size_t i = 0; i < by_error.size(); ++i) {
        if (by_error[i] != 0) {
            std::printf(" %s=%d", r::to_string(r::all_config_load_errors[i]).data(), by_error[i]);
        }
    }
    std::printf("\n");
}

// ---------------------------------------------------------------------------
// Documents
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
    // Keys whose names are the same in risk-limit-schema.md section 2.
    const std::string schema = read_text(root / "docs" / "risk" / "risk-limit-schema.md");
    for (const std::string_view key :
         {"schema_version", "config_version", "checksum", "effective_from", "change_record_id",
          "mode", "max_gross_exposure", "max_net_exposure", "max_open_orders",
          "max_orders_per_window", "order_rate_window_ms", "max_price_deviation_bps",
          "max_daily_loss", "max_drawdown"}) {
        check(schema.find(std::string{key} + ":") != std::string::npos,
              "risk-limit-schema.md section 2 has " + std::string{key});
    }
    check(schema.find("| Fail closed | Missing field") != std::string::npos &&
              schema.find("no implicit defaults for limits") != std::string::npos,
          "risk-limit-schema.md states the no-defaults rule");
    check(schema.find("child limit (strategy/underlying/instrument) may only be") !=
              std::string::npos,
          "risk-limit-schema.md states the hierarchy rule");
}

// ---------------------------------------------------------------------------
// Source scans (no I/O or ambient time in rms and audit_api)
// ---------------------------------------------------------------------------

constexpr std::array<std::string_view, 37> banned_tokens{
    // Ambient time.
    "system_clock",
    "steady_clock",
    "high_resolution_clock",
    "utc_clock",
    "tai_clock",
    "gps_clock",
    "file_clock",
    "<chrono>",
    "<ctime>",
    "<time.h>",
    "std::time(",
    "timespec_get",
    "gettimeofday",
    "clock_gettime",
    "GetSystemTime",
    "GetTickCount",
    "QueryPerformanceCounter",
    // I/O, environment, randomness.
    "<windows.h>",
    "<fstream>",
    "<iostream>",
    "<cstdio>",
    "<stdio.h>",
    "<filesystem>",
    "<io.h>",
    "<unistd.h>",
    "fopen",
    "CreateFile",
    "WriteFile",
    "ReadFile",
    "getenv",
    "printf",
    "std::cout",
    "<random>",
    "rand(",
    // No strategy, execution, or adapter code in RMS (INV-19, rule 3).
    "trading_platform/strategy",
    "trading_platform/execution",
    "trading_platform/adapters",
};

std::vector<std::string> banned_tokens_in(const std::filesystem::path& file)
{
    std::vector<std::string> found;
    const std::string text = read_text(file);
    for (const std::string_view token : banned_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

void test_source_scans(const std::filesystem::path& root)
{
    const auto loader_header = root / "include" / "trading_platform" / "rms" / "config_loader.hpp";
    const auto loader_source = root / "src" / "rms" / "config_loader.cpp";
    std::error_code ec;
    check(std::filesystem::is_regular_file(loader_header, ec), "config_loader.hpp exists");
    check(std::filesystem::is_regular_file(loader_source, ec), "config_loader.cpp exists");

    int scanned = 0;
    bool saw_header = false;
    bool saw_source = false;
    for (const auto& dir : {root / "include" / "trading_platform" / "rms", root / "src" / "rms"}) {
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const auto ext = it->path().extension();
            if (!it->is_regular_file() || (ext != ".hpp" && ext != ".cpp")) {
                continue;
            }
            ++scanned;
            saw_header = saw_header || std::filesystem::equivalent(it->path(), loader_header, ec);
            saw_source = saw_source || std::filesystem::equivalent(it->path(), loader_source, ec);
            for (const std::string& token : banned_tokens_in(it->path())) {
                check(false, "banned token '" + token + "' in " + it->path().string());
            }
        }
        check(!ec, "rms directory scanned without error");
    }
    check(scanned == 6 && saw_header && saw_source, "rms sources, loader included, scanned");
    for (const auto& file : {root / "include" / "trading_platform" / "audit" / "journal.hpp",
                             root / "src" / "audit_api" / "journal.cpp"}) {
        for (const std::string& token : banned_tokens_in(file)) {
            check(false, "banned token '" + token + "' in " + file.string());
        }
    }
    check(!banned_tokens_in(root / "src" / "adapter_file_journal" / "file_journal.cpp").empty(),
          "scan detects file I/O in the adapter (positive control)");

    // The loader includes only domain, audit_api, and rms headers.
    for (const auto& file : {loader_header, loader_source}) {
        const std::string text = read_text(file);
        std::size_t pos = 0;
        while ((pos = text.find("#include <trading_platform/", pos)) != std::string::npos) {
            const std::size_t start = pos + 27;
            const std::string component = text.substr(start, text.find('/', start) - start);
            check(component == "domain" || component == "audit" || component == "rms",
                  "loader includes only domain, audit, rms: " + component);
            pos = start;
        }
    }
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: config_loader_test <repository root>\n");
        return 2;
    }
    const std::filesystem::path root{argv[1]};

    test_valid();
    test_text_errors();
    test_value_errors();
    test_validation_errors();
    test_activation();
    test_trading_state();
    test_lifecycle_audit();
    test_randomized_mutations();
    test_documents(root);
    test_source_scans(root);

    // Every error has a test, except the two that need memory exhaustion.
    for (const Error e : r::all_config_load_errors) {
        if (e == Error::CHECKSUM_UNAVAILABLE || e == Error::RESOURCE_EXHAUSTED) {
            continue;
        }
        check(g_error_seen[static_cast<std::size_t>(e)], "a test produces " + error_name(e));
    }

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("config_loader_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
