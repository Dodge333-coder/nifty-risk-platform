// Tests for the InstrumentMapper (LIVE-TR-005; ADR-0005 H8).

#include "test_support.hpp"

#include <live_transport/instrument_mapper.hpp>

using namespace live_transport;
using lt_test::check;

namespace {

void test_date_parsing()
{
    check(parse_master_date("2026-10-08") == std::optional<std::string>{"2026-10-08"}, "date: valid 2026-10-08");
    check(parse_master_date("2026-10-08 00:00:00") == std::optional<std::string>{"2026-10-08"}, "date: with space time");
    check(parse_master_date("2026-10-08T09:15:00") == std::optional<std::string>{"2026-10-08"}, "date: with ISO T time");
    check(!parse_master_date("2026/10/08").has_value(), "date: slash invalid");
    check(!parse_master_date("2026-13-01").has_value(), "date: month 13 invalid");
    check(!parse_master_date("2026-04-31").has_value(), "date: April 31 invalid");
    check(!parse_master_date("2026-02-29").has_value(), "date: 2026 Feb 29 non-leap invalid");
    check(parse_master_date("2028-02-29") == std::optional<std::string>{"2028-02-29"}, "date: 2028 Feb 29 leap valid");
    check(!parse_master_date("short").has_value(), "date: short invalid");
}

void test_paise_parsing()
{
    check(parse_master_paise("25000") == std::optional<std::uint64_t>{2500000}, "paise: whole rupees 25000");
    check(parse_master_paise("25000.5") == std::optional<std::uint64_t>{2500050}, "paise: one decimal 25000.5");
    check(parse_master_paise("25000.50") == std::optional<std::uint64_t>{2500050}, "paise: two decimals 25000.50");
    check(parse_master_paise("0.05") == std::optional<std::uint64_t>{5}, "paise: tick 0.05 -> 5 paise");
    check(parse_master_paise("25000.00000") == std::optional<std::uint64_t>{2500000}, "paise: trailing zero decimals");
    check(!parse_master_paise("25000.005").has_value(), "paise: fractional paise invalid");
    check(!parse_master_paise("abc").has_value(), "paise: text invalid");
    check(!parse_master_paise("").has_value(), "paise: empty invalid");
}

void test_otm_strike()
{
    // Spot 25000 (2,500,000 paise). 1% = 100 bps. 1% of 25000 is 250. Strike step 50 (5,000 paise).
    // Call: 25000 + 250 = 25250 (exact multiple of 50).
    const auto call_strike = otm_strike_paise(2500000, 100, OptionType::CALL, 5000);
    check(call_strike == std::optional<std::uint64_t>{2525000}, "otm: 25000 1% call -> 25250");

    // Put: 25000 - 250 = 24750 (exact multiple of 50).
    const auto put_strike = otm_strike_paise(2500000, 100, OptionType::PUT, 5000);
    check(put_strike == std::optional<std::uint64_t>{2475000}, "otm: 25000 1% put -> 24750");

    // Spot 25080 (2,508,000 paise). 1% of 25080 is 250.80.
    // Call target: 25080 + 250.80 = 25330.80. Nearest 50 multiple is 25350.
    const auto call_rounded = otm_strike_paise(2508000, 100, OptionType::CALL, 5000);
    check(call_rounded == std::optional<std::uint64_t>{2535000}, "otm: 25080 1% call rounded -> 25350");

    // Put target: 25080 - 250.80 = 24829.20. Nearest 50 multiple is 24850.
    const auto put_rounded = otm_strike_paise(2508000, 100, OptionType::PUT, 5000);
    check(put_rounded == std::optional<std::uint64_t>{2485000}, "otm: 25080 1% put rounded -> 24850");

    // Edge cases
    check(!otm_strike_paise(0, 100, OptionType::CALL, 5000).has_value(), "otm: zero spot");
    check(!otm_strike_paise(2500000, 100, OptionType::CALL, 0).has_value(), "otm: zero step");
    check(!otm_strike_paise(2500000, 0, OptionType::CALL, 5000).has_value(), "otm: zero bps");
}

void test_format_config()
{
    MapConfigSource src;
    src.set("LT_MAP_DHAN_DELIMITER", "COMMA");
    src.set("LT_MAP_DHAN_HEADER", "YES");
    src.set("LT_MAP_DHAN_COL_ID", "SEM_ID");
    src.set("LT_MAP_DHAN_COL_UNDERLYING", "SEM_SYMBOL");
    src.set("LT_MAP_DHAN_COL_KIND", "SEM_TYPE");
    src.set("LT_MAP_DHAN_COL_EXPIRY", "SEM_EXPIRY");
    src.set("LT_MAP_DHAN_COL_STRIKE", "SEM_STRIKE");
    src.set("LT_MAP_DHAN_COL_OPTION_TYPE", "SEM_OPT");
    src.set("LT_MAP_DHAN_COL_LOT_SIZE", "SEM_LOT");
    src.set("LT_MAP_DHAN_UNDERLYING_VALUE", "NIFTY");
    src.set("LT_MAP_DHAN_KIND_VALUE", "OPTIDX");
    src.set("LT_MAP_DHAN_CALL_VALUE", "CE");
    src.set("LT_MAP_DHAN_PUT_VALUE", "PE");

    const auto res = load_master_format(src, master_prefix_dhan);
    check(std::holds_alternative<MasterFormat>(res), "config: load dhan format");
    if (const auto* fmt = std::get_if<MasterFormat>(&res)) {
        check(fmt->delimiter == ',', "config: delimiter comma");
        check(fmt->header_row, "config: header yes");
        check(fmt->underlying_value == "NIFTY", "config: underlying NIFTY");
        check(fmt->call_value == "CE", "config: call CE");
        check(fmt->put_value == "PE", "config: put PE");
    }
}

void test_mapper_end_to_end()
{
    MapConfigSource src;
    // Dhan format (CSV with headers)
    src.set("LT_MAP_DHAN_DELIMITER", "COMMA");
    src.set("LT_MAP_DHAN_HEADER", "YES");
    src.set("LT_MAP_DHAN_COL_ID", "ID");
    src.set("LT_MAP_DHAN_COL_UNDERLYING", "SYMBOL");
    src.set("LT_MAP_DHAN_COL_KIND", "TYPE");
    src.set("LT_MAP_DHAN_COL_EXPIRY", "EXPIRY");
    src.set("LT_MAP_DHAN_COL_STRIKE", "STRIKE");
    src.set("LT_MAP_DHAN_COL_OPTION_TYPE", "OPT");
    src.set("LT_MAP_DHAN_COL_LOT_SIZE", "LOT");
    src.set("LT_MAP_DHAN_COL_TICK_SIZE", "TICK");
    src.set("LT_MAP_DHAN_UNDERLYING_VALUE", "NIFTY");
    src.set("LT_MAP_DHAN_KIND_VALUE", "OPTIDX");
    src.set("LT_MAP_DHAN_CALL_VALUE", "CE");
    src.set("LT_MAP_DHAN_PUT_VALUE", "PE");

    // XTS format (Pipe-delimited with headers)
    src.set("LT_MAP_XTS_DELIMITER", "PIPE");
    src.set("LT_MAP_XTS_HEADER", "YES");
    src.set("LT_MAP_XTS_COL_ID", "InstId");
    src.set("LT_MAP_XTS_COL_UNDERLYING", "Name");
    src.set("LT_MAP_XTS_COL_KIND", "Series");
    src.set("LT_MAP_XTS_COL_EXPIRY", "Expiry");
    src.set("LT_MAP_XTS_COL_STRIKE", "StrikePrice");
    src.set("LT_MAP_XTS_COL_OPTION_TYPE", "OptionType");
    src.set("LT_MAP_XTS_COL_LOT_SIZE", "LotSize");
    src.set("LT_MAP_XTS_COL_TICK_SIZE", "TickSize");
    src.set("LT_MAP_XTS_UNDERLYING_VALUE", "NIFTY");
    src.set("LT_MAP_XTS_KIND_VALUE", "OPT");
    src.set("LT_MAP_XTS_CALL_VALUE", "CALL");
    src.set("LT_MAP_XTS_PUT_VALUE", "PUT");

    auto r_d = load_master_format(src, master_prefix_dhan);
    auto r_x = load_master_format(src, master_prefix_xts);
    check(std::holds_alternative<MasterFormat>(r_d), "fmt dhan ok");
    check(std::holds_alternative<MasterFormat>(r_x), "fmt xts ok");

    InstrumentMapper mapper(std::get<MasterFormat>(r_d), std::get<MasterFormat>(r_x));

    std::string_view dhan_csv =
        "ID,SYMBOL,TYPE,EXPIRY,STRIKE,OPT,LOT,TICK\n"
        "101,NIFTY,OPTIDX,2026-10-08,25250,CE,65.0,0.05\n"
        "102,NIFTY,OPTIDX,2026-10-08,24750,PE,65,0.05\n"
        "103,NIFTY,OPTIDX,2026-10-15,25300,CE,65,0.05\n"
        "999,BANKNIFTY,OPTIDX,2026-10-08,50000,CE,15,0.05\n";  // should be skipped

    std::string_view xts_pipe =
        "InstId|Name|Series|Expiry|StrikePrice|OptionType|LotSize|TickSize\n"
        "5001|NIFTY|OPT|2026-10-08 00:00:00|25250.00|CALL|65|0.05\n"
        "5002|NIFTY|OPT|2026-10-08|24750|PUT|65|0.05\n"
        "5003|NIFTY|OPT|2026-10-15|25300|CALL|65|0.05\n";

    auto ld_d = mapper.load_dhan_master(dhan_csv);
    check(std::holds_alternative<std::size_t>(ld_d) && std::get<std::size_t>(ld_d) == 3, "load dhan: 3 kept rows");

    auto ld_x = mapper.load_xts_master(xts_pipe);
    check(std::holds_alternative<std::size_t>(ld_x) && std::get<std::size_t>(ld_x) == 3, "load xts: 3 kept rows");

    // Exact resolution
    OptionContractKey key{"NIFTY", "2026-10-08", 2525000, OptionType::CALL};
    auto resolved = mapper.resolve(key);
    check(resolved.has_value(), "resolve 25250 CE found");
    if (resolved) {
        check(resolved->dhan_security_id == 101, "resolved dhan id 101");
        check(resolved->xts_instrument_id == 5001, "resolved xts id 5001");
        check(resolved->lot_size == 65, "resolved lot size 65");
        check(resolved->tick_size_paise == 5, "resolved tick 5 paise");
    }

    // Nearest expiry
    auto exp = mapper.nearest_expiry("NIFTY", OptionType::CALL, "2026-10-05");
    check(exp == std::optional<std::string>{"2026-10-08"}, "nearest expiry is 2026-10-08");

    // LIVE-TR-023: ranked_expiry. CALL rows list 2026-10-08 and 2026-10-15 in both masters; PUT only
    // 2026-10-08. Rank 0 equals nearest_expiry(), rank 1 is the next one, beyond that none.
    check(mapper.ranked_expiry("NIFTY", OptionType::CALL, "2026-10-05", 0) == exp,
          "ranked expiry 0 equals nearest expiry");
    check(mapper.ranked_expiry("NIFTY", OptionType::CALL, "2026-10-05", 1) ==
              std::optional<std::string>{"2026-10-15"},
          "ranked expiry 1 is the next expiry (2026-10-15)");
    check(!mapper.ranked_expiry("NIFTY", OptionType::CALL, "2026-10-05", 2).has_value(),
          "ranked expiry 2: none");
    check(!mapper.ranked_expiry("NIFTY", OptionType::PUT, "2026-10-05", 1).has_value(),
          "ranked expiry 1 PUT: only one PUT expiry");
    check(mapper.ranked_expiry("NIFTY", OptionType::CALL, "2026-10-09", 0) ==
              std::optional<std::string>{"2026-10-15"},
          "ranked expiry: on a later date rank 0 moves to the next expiry");

    // OTM strike resolution: spot 25000, 100 bps (1%), step 50 (5000 paise) -> 25250 CE
    auto otm_res = mapper.resolve_otm_strike("NIFTY", 2500000, 100, 5000, OptionType::CALL, "2026-10-05");
    check(otm_res.has_value(), "resolve_otm_strike found");
    if (otm_res) {
        check(otm_res->key.strike_paise == 2525000, "otm resolved strike 25250");
        check(otm_res->dhan_security_id == 101, "otm dhan id 101");
        check(otm_res->xts_instrument_id == 5001, "otm xts id 5001");
    }
}

}  // namespace

int main()
{
    test_date_parsing();
    test_paise_parsing();
    test_otm_strike();
    test_format_config();
    test_mapper_end_to_end();

    return lt_test::finish("test_instrument_mapper");
}
