#include <live_transport/instrument_mapper.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <vector>

namespace live_transport {

namespace {

// Parses a 1-based column position from string (1..max_master_columns).
std::optional<std::size_t> parse_column_position(std::string_view text) noexcept
{
    if (text.empty() || text.size() > 3) {
        return std::nullopt;
    }
    std::size_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::size_t>(c - '0');
    }
    if (value == 0 || value > max_master_columns) {
        return std::nullopt;
    }
    return value;
}

// Parses delimiter keyword.
std::optional<char> parse_delimiter(std::string_view text) noexcept
{
    if (text == "COMMA") return ',';
    if (text == "PIPE") return '|';
    if (text == "TAB") return '\t';
    if (text == "SEMICOLON") return ';';
    return std::nullopt;
}

// Parses boolean header keyword.
std::optional<bool> parse_header(std::string_view text) noexcept
{
    if (text == "YES") return true;
    if (text == "NO") return false;
    return std::nullopt;
}

// Parses optional split character keyword.
std::optional<char> parse_split_char(std::string_view text) noexcept
{
    if (text == "HYPHEN") return '-';
    if (text == "SPACE") return ' ';
    if (text == "UNDERSCORE") return '_';
    return std::nullopt;
}

// Parses a MasterColumn: if header_row is true, it is a column name; else 1-based position.
std::variant<MasterColumn, ConfigError> read_column(const ConfigSource& source,
                                                    std::string_view prefix,
                                                    std::string_view suffix,
                                                    bool header_row) noexcept
{
    std::string key{prefix};
    key.append(suffix);
    const auto val = source.get(key);
    if (!val || val->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, key};
    }
    if (header_row) {
        return MasterColumn{std::string{*val}, 0};
    }
    const auto pos = parse_column_position(*val);
    if (!pos) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, key};
    }
    return MasterColumn{"", *pos};
}

// Parses an optional MasterColumn.
std::variant<std::optional<MasterColumn>, ConfigError> read_optional_column(const ConfigSource& source,
                                                                            std::string_view prefix,
                                                                            std::string_view suffix,
                                                                            bool header_row) noexcept
{
    std::string key{prefix};
    key.append(suffix);
    const auto val = source.get(key);
    if (!val || val->empty()) {
        return std::optional<MasterColumn>{std::nullopt};
    }
    if (header_row) {
        return std::optional<MasterColumn>{MasterColumn{std::string{*val}, 0}};
    }
    const auto pos = parse_column_position(*val);
    if (!pos) {
        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, key};
    }
    return std::optional<MasterColumn>{MasterColumn{"", *pos}};
}

// RFC 4180 CSV / Delimited field parser for one line or stream.
struct FieldSpan {
    std::size_t start{0};
    std::size_t length{0};
    bool was_quoted{false};
};

}  // namespace

std::string_view to_string(OptionType v) noexcept
{
    switch (v) {
        case OptionType::CALL: return "CALL";
        case OptionType::PUT: return "PUT";
    }
    return "UNKNOWN";
}

std::string_view to_string(MasterLoadErrorKind v) noexcept
{
    switch (v) {
        case MasterLoadErrorKind::TOO_LARGE: return "TOO_LARGE";
        case MasterLoadErrorKind::HEADER_MISSING: return "HEADER_MISSING";
        case MasterLoadErrorKind::HEADER_DUPLICATE: return "HEADER_DUPLICATE";
        case MasterLoadErrorKind::ROW_MALFORMED: return "ROW_MALFORMED";
        case MasterLoadErrorKind::EXPIRY_INVALID: return "EXPIRY_INVALID";
        case MasterLoadErrorKind::STRIKE_INVALID: return "STRIKE_INVALID";
        case MasterLoadErrorKind::OPTION_TYPE_INVALID: return "OPTION_TYPE_INVALID";
        case MasterLoadErrorKind::ID_INVALID: return "ID_INVALID";
        case MasterLoadErrorKind::LOT_SIZE_INVALID: return "LOT_SIZE_INVALID";
        case MasterLoadErrorKind::TICK_SIZE_INVALID: return "TICK_SIZE_INVALID";
        case MasterLoadErrorKind::TOO_MANY_ROWS: return "TOO_MANY_ROWS";
        case MasterLoadErrorKind::OUT_OF_MEMORY: return "OUT_OF_MEMORY";
    }
    return "UNKNOWN";
}

std::variant<MasterFormat, ConfigError> load_master_format(const ConfigSource& source,
                                                           std::string_view prefix) noexcept
{
    MasterFormat fmt;

    // Delimiter
    std::string key_del{prefix};
    key_del.append(master_key_delimiter);
    const auto raw_del = source.get(key_del);
    if (!raw_del || raw_del->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, key_del};
    }
    const auto del = parse_delimiter(*raw_del);
    if (!del) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, key_del};
    }
    fmt.delimiter = *del;

    // Header
    std::string key_hdr{prefix};
    key_hdr.append(master_key_header);
    const auto raw_hdr = source.get(key_hdr);
    if (!raw_hdr || raw_hdr->empty()) {
        return ConfigError{ConfigErrorKind::MISSING, key_hdr};
    }
    const auto hdr = parse_header(*raw_hdr);
    if (!hdr) {
        return ConfigError{ConfigErrorKind::INVALID_VALUE, key_hdr};
    }
    fmt.header_row = *hdr;

    // Required columns
    auto r_id = read_column(source, prefix, master_key_col_id, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_id)) return *e;
    fmt.id = std::get<MasterColumn>(r_id);

    auto r_und = read_column(source, prefix, master_key_col_underlying, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_und)) return *e;
    fmt.underlying = std::get<MasterColumn>(r_und);

    auto r_kind = read_column(source, prefix, master_key_col_kind, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_kind)) return *e;
    fmt.kind = std::get<MasterColumn>(r_kind);

    auto r_exp = read_column(source, prefix, master_key_col_expiry, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_exp)) return *e;
    fmt.expiry = std::get<MasterColumn>(r_exp);

    auto r_strk = read_column(source, prefix, master_key_col_strike, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_strk)) return *e;
    fmt.strike = std::get<MasterColumn>(r_strk);

    auto r_opt = read_column(source, prefix, master_key_col_option_type, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_opt)) return *e;
    fmt.option_type = std::get<MasterColumn>(r_opt);

    auto r_lot = read_column(source, prefix, master_key_col_lot_size, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_lot)) return *e;
    fmt.lot_size = std::get<MasterColumn>(r_lot);

    // Optional columns
    auto r_tick = read_optional_column(source, prefix, master_key_col_tick_size, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_tick)) return *e;
    fmt.tick_size = std::get<std::optional<MasterColumn>>(r_tick);

    auto r_exch = read_optional_column(source, prefix, master_key_col_exchange, fmt.header_row);
    if (const auto* e = std::get_if<ConfigError>(&r_exch)) return *e;
    fmt.exchange = std::get<std::optional<MasterColumn>>(r_exch);

    // Underlying split
    std::string key_split{prefix};
    key_split.append(master_key_underlying_split);
    const auto raw_split = source.get(key_split);
    if (raw_split && !raw_split->empty()) {
        const auto sc = parse_split_char(*raw_split);
        if (!sc) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, key_split};
        }
        fmt.underlying_split = sc;
    }

    // Fixed values
    auto get_req_val = [&](std::string_view suffix) -> std::variant<std::string, ConfigError> {
        std::string k{prefix};
        k.append(suffix);
        const auto v = source.get(k);
        if (!v || v->empty()) {
            return ConfigError{ConfigErrorKind::MISSING, k};
        }
        return std::string{*v};
    };

    auto r_und_val = get_req_val(master_key_underlying_value);
    if (const auto* e = std::get_if<ConfigError>(&r_und_val)) return *e;
    fmt.underlying_value = std::get<std::string>(r_und_val);

    auto r_kind_val = get_req_val(master_key_kind_value);
    if (const auto* e = std::get_if<ConfigError>(&r_kind_val)) return *e;
    fmt.kind_value = std::get<std::string>(r_kind_val);

    auto r_call_val = get_req_val(master_key_call_value);
    if (const auto* e = std::get_if<ConfigError>(&r_call_val)) return *e;
    fmt.call_value = std::get<std::string>(r_call_val);

    auto r_put_val = get_req_val(master_key_put_value);
    if (const auto* e = std::get_if<ConfigError>(&r_put_val)) return *e;
    fmt.put_value = std::get<std::string>(r_put_val);

    if (fmt.call_value == fmt.put_value) {
        std::string k{prefix};
        k.append(master_key_put_value);
        return ConfigError{ConfigErrorKind::INVALID_VALUE, k};
    }

    // Exchange value required if exchange column set
    if (fmt.exchange.has_value()) {
        auto r_exch_val = get_req_val(master_key_exchange_value);
        if (const auto* e = std::get_if<ConfigError>(&r_exch_val)) return *e;
        fmt.exchange_value = std::get<std::string>(r_exch_val);
    }

    return fmt;
}

std::optional<std::string> parse_master_date(std::string_view text) noexcept
{
    if (text.size() < 10) {
        return std::nullopt;
    }
    if (text.size() > 10 && text[10] != ' ' && text[10] != 'T') {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (text[i] != '-') return std::nullopt;
        } else {
            if (text[i] < '0' || text[i] > '9') return std::nullopt;
        }
    }
    const int year = (text[0] - '0') * 1000 + (text[1] - '0') * 100 + (text[2] - '0') * 10 + (text[3] - '0');
    const int month = (text[5] - '0') * 10 + (text[6] - '0');
    const int day = (text[8] - '0') * 10 + (text[9] - '0');

    if (year < 2000 || year > 2100 || month < 1 || month > 12 || day < 1 || day > 31) {
        return std::nullopt;
    }
    if ((month == 4 || month == 6 || month == 9 || month == 11) && day > 30) {
        return std::nullopt;
    }
    if (month == 2) {
        const bool leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
        if (day > (leap ? 29 : 28)) return std::nullopt;
    }
    return std::string{text.substr(0, 10)};
}

std::optional<std::uint64_t> parse_master_paise(std::string_view text) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);

    if (text.empty() || text.size() > 18) {
        return std::nullopt;
    }

    const auto dot = text.find('.');
    if (dot == std::string_view::npos) {
        std::uint64_t rupees = 0;
        for (const char c : text) {
            if (c < '0' || c > '9') return std::nullopt;
            rupees = rupees * 10 + static_cast<std::uint64_t>(c - '0');
        }
        if (rupees > max_master_strike_paise / 100) return std::nullopt;
        return rupees * 100;
    }

    const auto int_part = text.substr(0, dot);
    const auto frac_part = text.substr(dot + 1);

    if (int_part.empty()) return std::nullopt;

    std::uint64_t rupees = 0;
    for (const char c : int_part) {
        if (c < '0' || c > '9') return std::nullopt;
        rupees = rupees * 10 + static_cast<std::uint64_t>(c - '0');
    }

    std::uint64_t paise_frac = 0;
    if (frac_part.size() == 1) {
        if (frac_part[0] < '0' || frac_part[0] > '9') return std::nullopt;
        paise_frac = static_cast<std::uint64_t>(frac_part[0] - '0') * 10;
    } else if (frac_part.size() == 2) {
        if (frac_part[0] < '0' || frac_part[0] > '9' || frac_part[1] < '0' || frac_part[1] > '9') {
            return std::nullopt;
        }
        paise_frac = static_cast<std::uint64_t>(frac_part[0] - '0') * 10 + static_cast<std::uint64_t>(frac_part[1] - '0');
    } else {
        // More than 2 digits: digits beyond 2 must be all '0'
        if (frac_part[0] < '0' || frac_part[0] > '9' || frac_part[1] < '0' || frac_part[1] > '9') {
            return std::nullopt;
        }
        paise_frac = static_cast<std::uint64_t>(frac_part[0] - '0') * 10 + static_cast<std::uint64_t>(frac_part[1] - '0');
        for (std::size_t i = 2; i < frac_part.size(); ++i) {
            if (frac_part[i] != '0') return std::nullopt;
        }
    }

    const std::uint64_t total = rupees * 100 + paise_frac;
    if (total > max_master_strike_paise) return std::nullopt;
    return total;
}

std::optional<std::uint64_t> otm_strike_paise(std::uint64_t spot_paise,
                                              std::uint32_t otm_basis_points, OptionType type,
                                              std::uint64_t strike_step_paise) noexcept
{
    if (spot_paise == 0 || strike_step_paise == 0 || otm_basis_points == 0) {
        return std::nullopt;
    }

    // Move away from money:
    // delta = round(spot * otm_basis_points / 10000)
    const std::uint64_t delta = (spot_paise * otm_basis_points + 5000) / 10000;
    std::uint64_t target = 0;
    if (type == OptionType::CALL) {
        target = spot_paise + delta;
    } else {
        if (delta >= spot_paise) {
            return std::nullopt;
        }
        target = spot_paise - delta;
    }

    // Round half-up to strike_step_paise:
    const std::uint64_t rounded = ((target + strike_step_paise / 2) / strike_step_paise) * strike_step_paise;
    if (rounded == 0) {
        return std::nullopt;
    }
    return rounded;
}

InstrumentMapper::InstrumentMapper(MasterFormat dhan_format, MasterFormat xts_format) noexcept
    : dhan_format_{std::move(dhan_format)}, xts_format_{std::move(xts_format)}
{
}

std::variant<std::size_t, MasterLoadError>
InstrumentMapper::load(const MasterFormat& format, std::string_view content, Table& out) noexcept
{
    out.clear();
    if (content.size() > max_master_bytes) {
        return MasterLoadError{MasterLoadErrorKind::TOO_LARGE, 0};
    }

    std::size_t idx = 0;
    std::size_t line_num = 0;

    // Header column indices (0-based)
    std::size_t col_id_idx = format.id.position > 0 ? format.id.position - 1 : 0;
    std::size_t col_und_idx = format.underlying.position > 0 ? format.underlying.position - 1 : 0;
    std::size_t col_kind_idx = format.kind.position > 0 ? format.kind.position - 1 : 0;
    std::size_t col_exp_idx = format.expiry.position > 0 ? format.expiry.position - 1 : 0;
    std::size_t col_strk_idx = format.strike.position > 0 ? format.strike.position - 1 : 0;
    std::size_t col_opt_idx = format.option_type.position > 0 ? format.option_type.position - 1 : 0;
    std::size_t col_lot_idx = format.lot_size.position > 0 ? format.lot_size.position - 1 : 0;
    std::optional<std::size_t> col_tick_idx = format.tick_size && format.tick_size->position > 0
                                                  ? std::optional<std::size_t>{format.tick_size->position - 1}
                                                  : std::nullopt;
    std::optional<std::size_t> col_exch_idx = format.exchange && format.exchange->position > 0
                                                  ? std::optional<std::size_t>{format.exchange->position - 1}
                                                  : std::nullopt;

    auto parse_record = [&](std::vector<std::string_view>& fields) -> bool {
        fields.clear();
        if (idx >= content.size()) return false;
        ++line_num;

        bool in_quotes = false;
        std::size_t field_start = idx;
        std::string current_field;
        bool field_has_quotes = false;

        while (idx < content.size()) {
            const char c = content[idx];
            if (in_quotes) {
                if (c == '"') {
                    if (idx + 1 < content.size() && content[idx + 1] == '"') {
                        idx += 2;
                        field_has_quotes = true;
                    } else {
                        in_quotes = false;
                        ++idx;
                    }
                } else {
                    ++idx;
                }
            } else {
                if (c == '"') {
                    in_quotes = true;
                    field_has_quotes = true;
                    ++idx;
                } else if (c == format.delimiter) {
                    // End of field
                    fields.push_back(content.substr(field_start, idx - field_start));
                    ++idx;
                    field_start = idx;
                } else if (c == '\n' || c == '\r') {
                    // End of line
                    fields.push_back(content.substr(field_start, idx - field_start));
                    if (c == '\r' && idx + 1 < content.size() && content[idx + 1] == '\n') {
                        idx += 2;
                    } else {
                        ++idx;
                    }
                    return true;
                } else {
                    ++idx;
                }
            }
        }
        if (field_start <= content.size()) {
            fields.push_back(content.substr(field_start, content.size() - field_start));
        }
        return true;
    };

    auto unquote = [](std::string_view s) -> std::string {
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
        if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
            s.remove_prefix(1);
            s.remove_suffix(1);
            std::string res;
            res.reserve(s.size());
            for (std::size_t i = 0; i < s.size(); ++i) {
                if (s[i] == '"' && i + 1 < s.size() && s[i + 1] == '"') {
                    res.push_back('"');
                    ++i;
                } else {
                    res.push_back(s[i]);
                }
            }
            return res;
        }
        return std::string{s};
    };

    std::vector<std::string_view> row_fields;

    // Header row processing
    if (format.header_row) {
        if (!parse_record(row_fields)) {
            return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        }
        std::map<std::string, std::size_t> header_map;
        for (std::size_t col = 0; col < row_fields.size(); ++col) {
            std::string name = unquote(row_fields[col]);
            if (header_map.contains(name)) {
                return MasterLoadError{MasterLoadErrorKind::HEADER_DUPLICATE, line_num};
            }
            header_map[name] = col;
        }

        auto find_col = [&](const std::string& name) -> std::optional<std::size_t> {
            auto it = header_map.find(name);
            return it != header_map.end() ? std::optional<std::size_t>{it->second} : std::nullopt;
        };

        auto c_id = find_col(format.id.name);
        if (!c_id) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_id_idx = *c_id;

        auto c_und = find_col(format.underlying.name);
        if (!c_und) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_und_idx = *c_und;

        auto c_kind = find_col(format.kind.name);
        if (!c_kind) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_kind_idx = *c_kind;

        auto c_exp = find_col(format.expiry.name);
        if (!c_exp) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_exp_idx = *c_exp;

        auto c_strk = find_col(format.strike.name);
        if (!c_strk) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_strk_idx = *c_strk;

        auto c_opt = find_col(format.option_type.name);
        if (!c_opt) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_opt_idx = *c_opt;

        auto c_lot = find_col(format.lot_size.name);
        if (!c_lot) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
        col_lot_idx = *c_lot;

        if (format.tick_size) {
            auto c_tick = find_col(format.tick_size->name);
            if (!c_tick) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
            col_tick_idx = *c_tick;
        }
        if (format.exchange) {
            auto c_exch = find_col(format.exchange->name);
            if (!c_exch) return MasterLoadError{MasterLoadErrorKind::HEADER_MISSING, line_num};
            col_exch_idx = *c_exch;
        }
    }

    std::size_t kept_count = 0;

    // Process data rows
    while (parse_record(row_fields)) {
        if (row_fields.empty() || (row_fields.size() == 1 && row_fields[0].empty())) {
            continue;  // Skip empty lines
        }

        const std::size_t max_needed_col = std::max({col_id_idx, col_und_idx, col_kind_idx, col_exp_idx,
                                                     col_strk_idx, col_opt_idx, col_lot_idx,
                                                     col_tick_idx.value_or(0), col_exch_idx.value_or(0)});
        if (row_fields.size() <= max_needed_col) {
            return MasterLoadError{MasterLoadErrorKind::ROW_MALFORMED, line_num};
        }

        // Check exchange filter if configured
        if (col_exch_idx && format.exchange_value) {
            const std::string exch_val = unquote(row_fields[*col_exch_idx]);
            if (exch_val != *format.exchange_value) {
                continue;
            }
        }

        // Check kind filter
        const std::string kind_val = unquote(row_fields[col_kind_idx]);
        if (kind_val != format.kind_value) {
            continue;
        }

        // Check underlying filter
        std::string und_val = unquote(row_fields[col_und_idx]);
        if (format.underlying_split) {
            const auto split_pos = und_val.find(*format.underlying_split);
            if (split_pos != std::string::npos) {
                und_val = und_val.substr(0, split_pos);
            }
        }
        if (und_val != format.underlying_value) {
            continue;
        }

        // Parse option type
        const std::string opt_val = unquote(row_fields[col_opt_idx]);
        OptionType opt_type;
        if (opt_val == format.call_value) {
            opt_type = OptionType::CALL;
        } else if (opt_val == format.put_value) {
            opt_type = OptionType::PUT;
        } else {
            return MasterLoadError{MasterLoadErrorKind::OPTION_TYPE_INVALID, line_num};
        }

        // Parse expiry
        const std::string exp_raw = unquote(row_fields[col_exp_idx]);
        const auto exp_date = parse_master_date(exp_raw);
        if (!exp_date) {
            return MasterLoadError{MasterLoadErrorKind::EXPIRY_INVALID, line_num};
        }

        // Parse strike
        const std::string strk_raw = unquote(row_fields[col_strk_idx]);
        const auto strk_paise = parse_master_paise(strk_raw);
        if (!strk_paise || *strk_paise == 0) {
            return MasterLoadError{MasterLoadErrorKind::STRIKE_INVALID, line_num};
        }

        // Parse ID
        const std::string id_raw = unquote(row_fields[col_id_idx]);
        std::uint64_t id_val = 0;
        auto conv_id = std::from_chars(id_raw.data(), id_raw.data() + id_raw.size(), id_val);
        if (conv_id.ec != std::errc{} || conv_id.ptr != id_raw.data() + id_raw.size() || id_val == 0 || id_val > max_master_id) {
            return MasterLoadError{MasterLoadErrorKind::ID_INVALID, line_num};
        }

        // Parse Lot Size
        const std::string lot_raw = unquote(row_fields[col_lot_idx]);
        std::string_view lot_sv{lot_raw};
        const auto lot_dot = lot_sv.find('.');
        if (lot_dot != std::string_view::npos) {
            for (std::size_t i = lot_dot + 1; i < lot_sv.size(); ++i) {
                if (lot_sv[i] != '0') {
                    return MasterLoadError{MasterLoadErrorKind::LOT_SIZE_INVALID, line_num};
                }
            }
            lot_sv = lot_sv.substr(0, lot_dot);
        }
        std::uint32_t lot_val = 0;
        auto conv_lot = std::from_chars(lot_sv.data(), lot_sv.data() + lot_sv.size(), lot_val);
        if (conv_lot.ec != std::errc{} || conv_lot.ptr != lot_sv.data() + lot_sv.size() || lot_val == 0 || lot_val > max_master_lot_size) {
            return MasterLoadError{MasterLoadErrorKind::LOT_SIZE_INVALID, line_num};
        }

        // Parse Tick Size (optional)
        std::uint32_t tick_paise = 0;
        if (col_tick_idx) {
            const std::string tick_raw = unquote(row_fields[*col_tick_idx]);
            const auto p = parse_master_paise(tick_raw);
            if (!p || *p == 0 || *p > 100000) {
                return MasterLoadError{MasterLoadErrorKind::TICK_SIZE_INVALID, line_num};
            }
            tick_paise = static_cast<std::uint32_t>(*p);
        }

        if (out.size() >= max_master_kept_rows) {
            return MasterLoadError{MasterLoadErrorKind::TOO_MANY_ROWS, line_num};
        }

        OptionContractKey key{und_val, *exp_date, *strk_paise, opt_type};
        auto& row = out[key];
        row.id = id_val;
        row.lot_size = lot_val;
        row.tick_size_paise = tick_paise;
        ++row.count;
        ++kept_count;
    }

    return kept_count;
}

std::variant<std::size_t, MasterLoadError>
InstrumentMapper::load_dhan_master(std::string_view content) noexcept
{
    return load(dhan_format_, content, dhan_);
}

std::variant<std::size_t, MasterLoadError>
InstrumentMapper::load_xts_master(std::string_view content) noexcept
{
    return load(xts_format_, content, xts_);
}

std::optional<MappedInstrument>
InstrumentMapper::resolve(const OptionContractKey& key) const noexcept
{
    const auto it_d = dhan_.find(key);
    const auto it_x = xts_.find(key);
    if (it_d == dhan_.end() || it_x == xts_.end()) {
        return std::nullopt;
    }

    const auto& row_d = it_d->second;
    const auto& row_x = it_x->second;

    // Ambiguity check
    if (row_d.count != 1 || row_x.count != 1) {
        return std::nullopt;
    }

    // Agreement on lot size
    if (row_d.lot_size != row_x.lot_size || row_d.lot_size == 0) {
        return std::nullopt;
    }

    // Agreement on tick size if both provided
    std::uint32_t tick_size = row_x.tick_size_paise > 0 ? row_x.tick_size_paise : row_d.tick_size_paise;
    if (row_d.tick_size_paise > 0 && row_x.tick_size_paise > 0 && row_d.tick_size_paise != row_x.tick_size_paise) {
        return std::nullopt;
    }

    return MappedInstrument{key, row_d.id, row_x.id, row_d.lot_size, tick_size};
}

std::optional<MappedInstrument> InstrumentMapper::resolve_xts_id(std::uint64_t id) const noexcept
{
    const OptionContractKey* found = nullptr;
    for (const auto& [key, row] : xts_) {
        if (row.id != id) {
            continue;
        }
        if (found != nullptr) {
            return std::nullopt;  // Two contracts carry the id.
        }
        found = &key;
    }
    if (found == nullptr) {
        return std::nullopt;
    }
    return resolve(*found);
}

std::optional<std::string>
InstrumentMapper::nearest_expiry(std::string_view underlying, OptionType type,
                                 std::string_view current_date) const noexcept
{
    std::optional<std::string> best;

    // Iterate over Dhan table, find candidates matching underlying and type with expiry >= current_date
    for (const auto& [k, row] : dhan_) {
        if (k.underlying == underlying && k.type == type && k.expiry_date >= current_date) {
            // Check if XTS also lists this key and both are unique
            const auto it_x = xts_.find(k);
            if (it_x != xts_.end() && row.count == 1 && it_x->second.count == 1) {
                if (!best || k.expiry_date < *best) {
                    best = k.expiry_date;
                }
            }
        }
    }
    return best;
}

std::optional<std::string>
InstrumentMapper::ranked_expiry(std::string_view underlying, OptionType type,
                                std::string_view current_date, std::size_t rank) const noexcept
{
    try {
        std::vector<std::string> found;
        for (const auto& [k, row] : dhan_) {
            if (k.underlying == underlying && k.type == type && k.expiry_date >= current_date) {
                const auto it_x = xts_.find(k);
                if (it_x != xts_.end() && row.count == 1 && it_x->second.count == 1 &&
                    std::find(found.begin(), found.end(), k.expiry_date) == found.end()) {
                    found.push_back(k.expiry_date);
                }
            }
        }
        if (rank >= found.size()) {
            return std::nullopt;
        }
        std::sort(found.begin(), found.end());
        return found[rank];
    } catch (...) {
        return std::nullopt;
    }
}

std::optional<MappedInstrument>
InstrumentMapper::resolve_otm_strike(std::string_view underlying, std::uint64_t spot_paise,
                                     std::uint32_t otm_basis_points, std::uint64_t strike_step_paise,
                                     OptionType type, std::string_view current_date) const noexcept
{
    const auto expiry = nearest_expiry(underlying, type, current_date);
    if (!expiry) {
        return std::nullopt;
    }

    const auto target_strike = otm_strike_paise(spot_paise, otm_basis_points, type, strike_step_paise);
    if (!target_strike) {
        return std::nullopt;
    }

    OptionContractKey key{std::string{underlying}, *expiry, *target_strike, type};
    return resolve(key);
}

}  // namespace live_transport
