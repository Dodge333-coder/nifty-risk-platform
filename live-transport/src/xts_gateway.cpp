#include <live_transport/xts_gateway.hpp>

#include <live_transport/canary_drill.hpp>
#include <live_transport/endpoint.hpp>
#include <live_transport/iron_condor.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <cctype>
#include <utility>

namespace live_transport {

using std::chrono::milliseconds;
using trading_platform::adapters::http_method_count;
using trading_platform::adapters::HttpHeader;
using trading_platform::adapters::HttpMethod;
using trading_platform::adapters::HttpRequest;
using trading_platform::adapters::HttpResponse;
using trading_platform::adapters::HttpResult;
using trading_platform::adapters::HttpTransportPort;
using trading_platform::adapters::transport_failure_count;
using trading_platform::adapters::TransportFailure;

namespace {

constexpr std::size_t max_headers = 64;

void put(std::string& out, std::string_view field)
{
    const auto n = static_cast<std::uint32_t>(field.size());
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<char>((n >> (8 * i)) & 0xFFU));
    }
    out.append(field);
}

class Reader {
  public:
    explicit Reader(std::string_view s) noexcept : s_{s} {}

    std::optional<std::string_view> next() noexcept
    {
        if (s_.size() - pos_ < 4) {
            return std::nullopt;
        }
        std::uint32_t n = 0;
        for (int i = 0; i < 4; ++i) {
            n |= static_cast<std::uint32_t>(static_cast<unsigned char>(s_[pos_ + i])) << (8 * i);
        }
        pos_ += 4;
        if (s_.size() - pos_ < n) {
            return std::nullopt;
        }
        const std::string_view field = s_.substr(pos_, n);
        pos_ += n;
        return field;
    }

    [[nodiscard]] bool done() const noexcept { return pos_ == s_.size(); }

  private:
    std::string_view s_;
    std::size_t pos_{0};
};

std::optional<std::uint64_t> parse_number(std::string_view text, std::size_t max_digits) noexcept
{
    if (text.empty() || text.size() > max_digits) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

bool same_name(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

void wipe_headers(std::vector<HttpHeader>& headers) noexcept
{
    for (HttpHeader& h : headers) {
        secure_wipe(h.value);
    }
}

HttpResult local_reply(std::uint16_t status, std::string body)
{
    return HttpResponse{status, {HttpHeader{"Content-Type", "application/json"}}, std::move(body)};
}

// "-4520.75", "12", "0.5" -> paise (half up away from zero at the 3rd decimal);
// nullopt for anything else ("NaN", "", exponents). Any number of decimals: the broker
// sends averages such as "1.8833333333333333" (16 digits), which a 15-digit limit turned
// into "no figure" (2026-10-09: two closed rows counted as 0, day MTM off by Rs 232).
std::optional<std::int64_t> parse_signed_paise(std::string_view text) noexcept
{
    bool negative = false;
    if (!text.empty() && (text[0] == '-' || text[0] == '+')) {
        negative = text[0] == '-';
        text.remove_prefix(1);
    }
    // Rounding reads only the 3rd decimal: digits past it are checked, then dropped.
    if (const std::size_t dot = text.find('.'); dot != std::string_view::npos && text.size() - dot - 1 > 3) {
        const std::string_view tail = text.substr(dot + 4);
        if (tail.size() > 64 || !std::all_of(tail.begin(), tail.end(), [](char c) { return c >= '0' && c <= '9'; })) {
            return std::nullopt;
        }
        text = text.substr(0, dot + 4);
    }
    const auto paise = parse_rupees_paise(text);
    if (!paise || *paise > static_cast<std::uint64_t>(INT64_MAX / 4)) {
        return std::nullopt;
    }
    const auto v = static_cast<std::int64_t>(*paise);
    return negative ? -v : v;
}

std::optional<std::int64_t> parse_signed_int(std::string_view text) noexcept
{
    const auto paise = parse_signed_paise(text);
    if (!paise || *paise % 100 != 0) {
        return std::nullopt;
    }
    return *paise / 100;
}

std::uint64_t mix(std::uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

// The price snapshot, only when no older than the stale limit.
std::optional<LtpSnapshot> fresh_ltp(const GatewayRiskConfig& rc, GatewayRiskIo& io)
{
    if (rc.ltp_file.empty()) {
        return std::nullopt;
    }
    // 2026-10-15: the writer replaces the file every 2 s (delete + rename); a read in that gap failed and the whole
    // check fell back to the broker's figures (false -25,925 at 10:44:31). Retry a failed or unparsable read twice.
    std::optional<LtpSnapshot> snapshot;
    for (int attempt = 0; attempt < 3 && !snapshot; ++attempt) {
        if (attempt > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{15});
        }
        const auto text = io.read_file(rc.ltp_file);
        if (text) {
            snapshot = parse_ltp_snapshot(*text);
        }
    }
    const std::uint64_t now = io.utc_now_ns();
    const std::uint64_t limit = static_cast<std::uint64_t>(rc.ltp_stale_limit.count()) * 1000000000ULL;
    if (snapshot && now > snapshot->written_utc_ns && now - snapshot->written_utc_ns > limit) {
        snapshot.reset();
    }
    return snapshot;
}

bool all_digits(std::string_view s) noexcept
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

// ---------------------------------------------------------------------------
// Frames
// ---------------------------------------------------------------------------

std::string encode_gateway_request(const HttpRequest& request)
{
    std::string out;
    put(out, "Q1");
    put(out, request.operation);
    put(out, std::to_string(static_cast<unsigned>(request.method)));
    put(out, request.target);
    put(out, std::to_string(request.headers.size()));
    for (const HttpHeader& h : request.headers) {
        put(out, h.name);
        put(out, h.value);
    }
    put(out, request.body);
    return out;
}

std::optional<HttpRequest> decode_gateway_request(std::string_view payload) noexcept
{
    try {
        Reader r{payload};
        const auto tag = r.next();
        const auto operation = r.next();
        const auto method = r.next();
        const auto target = r.next();
        const auto count = r.next();
        if (!tag || *tag != "Q1" || !operation || !method || !target || !count) {
            return std::nullopt;
        }
        const auto m = parse_number(*method, 3);
        const auto n = parse_number(*count, 3);
        if (!m || *m >= http_method_count || !n || *n > max_headers) {
            return std::nullopt;
        }
        HttpRequest request{std::string{*operation}, static_cast<HttpMethod>(*m),
                            std::string{*target}, {}, {}};
        for (std::uint64_t i = 0; i < *n; ++i) {
            const auto name = r.next();
            const auto value = r.next();
            if (!name || !value) {
                return std::nullopt;
            }
            request.headers.push_back(HttpHeader{std::string{*name}, std::string{*value}});
        }
        const auto body = r.next();
        if (!body || !r.done()) {
            return std::nullopt;
        }
        request.body = std::string{*body};
        return request;
    } catch (...) {
        return std::nullopt;
    }
}

std::string encode_gateway_result(const HttpResult& result)
{
    std::string out;
    put(out, "R1");
    if (!result.has_response()) {
        put(out, "FAIL");
        put(out, std::to_string(static_cast<unsigned>(result.failure())));
        return out;
    }
    const HttpResponse& response = result.response();
    put(out, "OK");
    put(out, std::to_string(response.status));
    put(out, std::to_string(response.headers.size()));
    for (const HttpHeader& h : response.headers) {
        put(out, h.name);
        put(out, h.value);
    }
    put(out, response.body);
    return out;
}

std::optional<HttpResult> decode_gateway_result(std::string_view payload) noexcept
{
    try {
        Reader r{payload};
        const auto tag = r.next();
        const auto kind = r.next();
        if (!tag || *tag != "R1" || !kind) {
            return std::nullopt;
        }
        if (*kind == "FAIL") {
            const auto f = r.next();
            const auto code = f ? parse_number(*f, 3) : std::nullopt;
            if (!code || *code >= transport_failure_count || !r.done()) {
                return std::nullopt;
            }
            return HttpResult{static_cast<TransportFailure>(*code)};
        }
        if (*kind != "OK") {
            return std::nullopt;
        }
        const auto status = r.next();
        const auto count = r.next();
        const auto s = status ? parse_number(*status, 3) : std::nullopt;
        const auto n = count ? parse_number(*count, 3) : std::nullopt;
        if (!s || *s < 100 || *s > 599 || !n || *n > max_headers) {
            return std::nullopt;
        }
        HttpResponse response{static_cast<std::uint16_t>(*s), {}, {}};
        for (std::uint64_t i = 0; i < *n; ++i) {
            const auto name = r.next();
            const auto value = r.next();
            if (!name || !value) {
                return std::nullopt;
            }
            response.headers.push_back(HttpHeader{std::string{*name}, std::string{*value}});
        }
        const auto body = r.next();
        if (!body || !r.done()) {
            return std::nullopt;
        }
        response.body = std::string{*body};
        return HttpResult{std::move(response)};
    } catch (...) {
        return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// Client transport
// ---------------------------------------------------------------------------

GatewayClientTransport::GatewayClientTransport(FrameChannelFactory factory) noexcept
    : factory_{std::move(factory)}
{
}

HttpResult GatewayClientTransport::send(const HttpRequest& request) noexcept
{
    std::string payload;
    try {
        HttpRequest copy = request;
        if (copy.operation.ends_with("_session")) {
            secure_wipe(copy.body);  // The gateway never needs a client's credentials.
            copy.body.clear();
        }
        payload = encode_gateway_request(copy);
        wipe_headers(copy.headers);
        secure_wipe(copy.body);
    } catch (...) {
        return TransportFailure::NOT_SENT;
    }
    if (!channel_) {
        try {
            channel_ = factory_ ? factory_() : nullptr;
        } catch (...) {
            channel_.reset();
        }
        if (!channel_) {
            secure_wipe(payload);
            return TransportFailure::NOT_SENT;
        }
    }
    const bool written = channel_->write_frame(payload);
    secure_wipe(payload);
    if (!written) {
        channel_.reset();
        return TransportFailure::NOT_SENT;
    }
    std::optional<std::string> reply = channel_->read_frame();
    if (!reply) {
        channel_.reset();
        return TransportFailure::OUTCOME_UNKNOWN;
    }
    std::optional<HttpResult> result = decode_gateway_result(*reply);
    secure_wipe(*reply);
    if (!result) {
        channel_.reset();
        return TransportFailure::OUTCOME_UNKNOWN;
    }
    return std::move(*result);
}

// ---------------------------------------------------------------------------
// Gateway core
// ---------------------------------------------------------------------------

std::string_view to_string(GatewayCall v) noexcept
{
    switch (v) {
    case GatewayCall::LOGIN_LOCAL:
        return "LOGIN_LOCAL";
    case GatewayCall::LOGOUT_LOCAL:
        return "LOGOUT_LOCAL";
    case GatewayCall::BOOK:
        return "BOOK";
    case GatewayCall::READ:
        return "READ";
    case GatewayCall::ORDER:
        return "ORDER";
    case GatewayCall::REFUSED_LOCAL:
        return "REFUSED_LOCAL";
    }
    return "INVALID";
}

XtsGateway::XtsGateway(GatewayConfig config, HttpTransportPort& upstream,
                       DrillRestCredentials credentials, DrillClock& clock, LogLine log,
                       std::uint64_t handle_seed) noexcept
    : config_{std::move(config)}, upstream_{upstream}, credentials_{std::move(credentials)},
      clock_{clock}, log_{std::move(log)}, handle_seed_{handle_seed}
{
}

bool XtsGateway::login() noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        last_login_attempt_.reset();  // An explicit login is never rate-limited.
        return login_locked();
    } catch (...) {
        return false;
    }
}

bool XtsGateway::logged_in() const noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        return token_.has_value();
    } catch (...) {
        return false;
    }
}

GatewayStats XtsGateway::stats() const noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        return stats_;
    } catch (...) {
        return {};
    }
}

HttpResult XtsGateway::handle(const HttpRequest& request) noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        return handle_locked(request);
    } catch (...) {
        return TransportFailure::NOT_SENT;
    }
}

bool XtsGateway::login_locked()
{
    const auto now = clock_.now();
    if (last_login_attempt_ && now - *last_login_attempt_ < config_.relogin_interval) {
        return false;  // At most one login per interval.
    }
    last_login_attempt_ = now;
    token_.reset();
    book_cache_.reset();
    std::optional<SecretString> body =
        HandshakeDrill::compose_session_body(config_.vocabulary, credentials_);
    if (!body) {
        log_("gateway step=LOGIN result=FAIL error=REQUEST_COMPOSITION_FAILED");
        return false;
    }
    HttpRequest request{"gateway_session", HttpMethod::POST, config_.session_target,
                        {HttpHeader{"Content-Type", "application/json"}}, {}};
    request.body.reserve(body->view().size());
    request.body.append(body->view());
    const auto start = clock_.now();
    HttpResult result = upstream_.send(request);
    secure_wipe(request.body);
    ++stats_.broker_logins;
    std::string line = "gateway step=LOGIN";
    if (!result.has_response()) {
        line += " result=FAIL failure=";
        line += to_string(result.failure());
    } else {
        line += " http_status=" + std::to_string(result.response().status);
        if (result.response().status == 200) {
            auto taken = json_take_credential(result.response().body, config_.vocabulary.token_path);
            if (auto* t = std::get_if<Credential>(&taken)) {
                token_.emplace(std::move(*t));
                line += " result=PASS";
            } else {
                line += " result=FAIL error=";
                line += to_string(std::get<JsonPathError>(taken));
            }
        } else {
            line += " result=FAIL";
        }
        auto& response = const_cast<HttpResponse&>(result.response());
        secure_wipe(response.body);
        wipe_headers(response.headers);
    }
    line += " ms=" + std::to_string(
                         std::chrono::duration_cast<milliseconds>(clock_.now() - start).count());
    log_(line);
    return token_.has_value();
}

std::string XtsGateway::new_handle_locked()
{
    static constexpr char hex[] = "0123456789abcdef";
    std::string h = "GWH";
    std::uint64_t v = mix(handle_seed_ ^ mix(++handle_counter_));
    for (int i = 0; i < 16; ++i) {
        h.push_back(hex[v & 0xFU]);
        v >>= 4;
    }
    return h;
}

std::string XtsGateway::session_reply_locked(const std::string& handle) const
{
    std::string s;
    for (const std::string& member : config_.vocabulary.token_path) {
        s += "{\"" + member + "\":";
    }
    s += "\"" + handle + "\"";
    for (std::size_t i = 0; i < config_.vocabulary.token_path.size(); ++i) {
        s += "}";
    }
    return s;
}

bool XtsGateway::pace_locked(GatewayCall call)
{
    const bool order = call == GatewayCall::ORDER;
    std::chrono::steady_clock::time_point& next = order ? next_order_ : next_read_;
    const milliseconds interval = order ? config_.order_interval : config_.read_interval;
    const auto now = clock_.now();
    if (next > now) {
        const auto wait = std::chrono::duration_cast<milliseconds>(next - now);
        if (wait > config_.queue_limit) {
            return false;
        }
        clock_.sleep_for(wait);
    }
    next = std::max(clock_.now(), next) + interval;
    return true;
}

void XtsGateway::audit_locked(std::string_view client, GatewayCall call, const HttpResult& result,
                              milliseconds latency, std::string_view note)
{
    std::string line = "gateway client=";
    line += client;
    line += " call=";
    line += to_string(call);
    if (result.has_response()) {
        line += " http_status=" + std::to_string(result.response().status);
    } else {
        line += " failure=";
        line += to_string(result.failure());
    }
    line += " ms=" + std::to_string(latency.count());
    if (!note.empty()) {
        line += " ";
        line += note;
    }
    log_(line);
}

HttpResult XtsGateway::handle_locked(const HttpRequest& request)
{
    const std::size_t underscore = request.operation.find('_');
    const std::string client = underscore == std::string::npos || underscore == 0
                                   ? std::string{"client"}
                                   : request.operation.substr(0, underscore);

    // 1. Session calls never reach the broker.
    if (request.target == config_.session_target) {
        if (request.method == HttpMethod::POST) {
            const std::string handle = new_handle_locked();
            handles_.insert(handle);
            save_handles_locked();
            HttpResult reply = local_reply(200, session_reply_locked(handle));
            audit_locked(client, GatewayCall::LOGIN_LOCAL, reply, milliseconds{0}, {});
            return reply;
        }
        if (request.method == HttpMethod::DELETE_) {
            HttpResult reply = local_reply(200, R"({"type":"success","result":{}})");
            audit_locked(client, GatewayCall::LOGOUT_LOCAL, reply, milliseconds{0}, {});
            return reply;
        }
        ++stats_.local_refusals;
        HttpResult reply = local_reply(405, R"({"type":"error","description":"gateway"})");
        audit_locked(client, GatewayCall::REFUSED_LOCAL, reply, milliseconds{0}, "why=SESSION_METHOD");
        return reply;
    }

    // 2. Only targets under the base, only with a known handle.
    if (!request.target.starts_with(config_.base)) {
        ++stats_.local_refusals;
        HttpResult reply = local_reply(403, R"({"type":"error","description":"gateway target"})");
        audit_locked(client, GatewayCall::REFUSED_LOCAL, reply, milliseconds{0}, "why=TARGET");
        return reply;
    }
    const auto auth = std::find_if(request.headers.begin(), request.headers.end(),
                                   [&](const HttpHeader& h) {
                                       return same_name(h.name, config_.vocabulary.auth_header);
                                   });
    if (auth == request.headers.end() || handles_.count(auth->value) == 0) {
        ++stats_.local_refusals;
        HttpResult reply = local_reply(401, R"({"type":"error","description":"gateway handle"})");
        audit_locked(client, GatewayCall::REFUSED_LOCAL, reply, milliseconds{0}, "why=HANDLE");
        return reply;
    }

    const GatewayCall call = request.method == HttpMethod::GET
                                 ? (request.target == config_.book_target ? GatewayCall::BOOK
                                                                          : GatewayCall::READ)
                                 : GatewayCall::ORDER;

    // Account limit: after a trip only closing orders pass (cancels always do).
    if (config_.risk && risk_io_ && !tripped_ && kill_file_says_today_locked()) {
        tripped_ = true;
        log_("gateway risk event=KILL_SWITCH_SEEN source=KILL_FILE");
    }
    if (tripped_ && (request.method == HttpMethod::POST || request.method == HttpMethod::PUT)) {
        const bool closing = request.method == HttpMethod::POST &&
                             request.target == config_.risk->place_target &&
                             order_is_closing_locked(request);
        if (!closing) {
            ++stats_.local_refusals;
            HttpResult reply = local_reply(
                403, R"({"type":"error","description":"gateway kill switch: opening orders refused"})");
            audit_locked(client, GatewayCall::REFUSED_LOCAL, reply, milliseconds{0}, "why=KILL_SWITCH");
            return reply;
        }
    }

    // 3. Shared order-book cache.
    if (call == GatewayCall::BOOK && book_cache_ &&
        clock_.now() - book_cache_at_ <= config_.book_cache) {
        ++stats_.book_cache_hits;
        return HttpResult{*book_cache_};
    }
    return forward_locked(request, call, client);
}

HttpResult XtsGateway::forward_locked(const HttpRequest& request, GatewayCall call,
                                      std::string_view client)
{
    if (!token_ && !login_locked()) {
        HttpResult failed{TransportFailure::NOT_SENT};
        audit_locked(client, call, failed, milliseconds{0}, "why=NO_SESSION");
        return failed;
    }
    const auto send_once = [&]() -> HttpResult {
        HttpRequest upstream_request = request;
        for (HttpHeader& h : upstream_request.headers) {
            if (same_name(h.name, config_.vocabulary.auth_header)) {
                secure_wipe(h.value);
                h.value.clear();
                const std::string_view token = CredentialAccess::view(*token_);
                h.value.reserve(token.size());
                h.value.append(token);
            }
        }
        if (!pace_locked(call)) {
            wipe_headers(upstream_request.headers);
            return TransportFailure::NOT_SENT;
        }
        ++stats_.broker_calls;
        HttpResult result = upstream_.send(upstream_request);
        wipe_headers(upstream_request.headers);
        return result;
    };

    const auto start = clock_.now();
    HttpResult result = send_once();
    std::string note;
    if (result.has_response() && config_.auth_fail_statuses.count(result.response().status) != 0) {
        note = "auth_fail=YES";
        const bool idempotent =
            request.method == HttpMethod::GET || request.method == HttpMethod::DELETE_;
        if (login_locked()) {
            note += " relogin=PASS";
            if (idempotent) {
                ++stats_.retries;
                result = send_once();
                note += " retried=YES";
            } else {
                note += " retried=NO";  // Never resend an order: the broker refused it.
            }
        } else {
            note += " relogin=SKIPPED_OR_FAILED";
        }
    }
    if (call == GatewayCall::BOOK && result.has_response() && result.response().status == 200) {
        book_cache_ = result.response();
        book_cache_at_ = clock_.now();
    }
    audit_locked(client, call, result,
                 std::chrono::duration_cast<milliseconds>(clock_.now() - start), note);
    return result;
}

// ---------------------------------------------------------------------------
// Account limit
// ---------------------------------------------------------------------------

std::optional<std::int64_t> gateway_day_mtm(std::span<const GatewayPositionRow> rows) noexcept
{
    std::int64_t total = 0;
    for (const GatewayPositionRow& r : rows) {
        if (r.mtm_paise_from_fills_and_ltp) {
            total += *r.mtm_paise_from_fills_and_ltp;
        } else if (r.broker_mtm_paise) {
            total += *r.broker_mtm_paise;
        } else {
            return std::nullopt;
        }
    }
    return total;
}

GatewayLimits gateway_band_limits(const GatewayRiskConfig& config,
                                  std::optional<std::int64_t> margin_used_paise) noexcept
{
    GatewayLimits out{config.loss_cap_paise, config.profit_lock_paise};
    if (!margin_used_paise) {
        return out;
    }
    for (const GatewayLimitBand& b : config.margin_bands) {
        if (*margin_used_paise >= b.from_margin_paise) {
            out.cap_paise = b.limit_paise;
            out.lock_paise = config.profit_lock_paise > 0 ? b.limit_paise : 0;
        }
    }
    return out;
}

GatewayLimits gateway_next_limits(GatewayLimits current, GatewayLimits band,
                                  std::optional<std::int64_t> mtm_paise,
                                  std::int64_t buffer_paise) noexcept
{
    // One side: `used` is the day's loss (cap) or profit (lock), 0 when on the other side.
    const auto next = [&](std::int64_t now, std::int64_t to, std::optional<std::int64_t> used) {
        if (to >= now || to == 0) {
            return to;
        }
        if (!used) {
            return now;  // Lower band, MTM unknown: wait.
        }
        return std::max(to, std::min(now, *used + buffer_paise));
    };
    std::optional<std::int64_t> loss;
    std::optional<std::int64_t> profit;
    if (mtm_paise) {
        loss = std::max<std::int64_t>(0, -*mtm_paise);
        profit = std::max<std::int64_t>(0, *mtm_paise);
    }
    return GatewayLimits{next(current.cap_paise, band.cap_paise, loss),
                         next(current.lock_paise, band.lock_paise, profit)};
}

GatewayLimits XtsGateway::limits_locked() const noexcept
{
    if (limits_) {
        return *limits_;
    }
    return GatewayLimits{config_.risk->loss_cap_paise, config_.risk->profit_lock_paise};
}

void XtsGateway::set_risk_io(GatewayRiskIo io) noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        risk_io_ = std::move(io);
        if (config_.handles_file.empty()) {
            return;
        }
        const std::optional<std::string> text = risk_io_->read_file(config_.handles_file);
        if (!text) {
            return;
        }
        std::string_view rest = *text;
        bool first = true;
        std::size_t loaded = 0;
        while (!rest.empty()) {
            const std::size_t nl = rest.find('\n');
            std::string_view line = rest.substr(0, nl);
            rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);
            if (!line.empty() && line.back() == '\r') {
                line.remove_suffix(1);
            }
            if (first) {
                first = false;
                if (line != risk_io_->today()) {
                    return;  // Another day's handles are never valid.
                }
                continue;
            }
            if (line.size() == 19 && line.starts_with("GWH")) {
                handles_.insert(std::string{line});
                ++loaded;
            }
        }
        log_("gateway handles_loaded=" + std::to_string(loaded));
    } catch (...) {
    }
}

void XtsGateway::save_handles_locked()
{
    if (!risk_io_ || config_.handles_file.empty()) {
        return;
    }
    std::string content = risk_io_->today() + "\n";
    for (const std::string& h : handles_) {
        content += h + "\n";
    }
    if (!risk_io_->write_file(config_.handles_file, content)) {
        log_("gateway handles_file=WRITE_FAILED");
    }
}

bool XtsGateway::tripped() const noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        return tripped_;
    } catch (...) {
        return true;
    }
}

bool XtsGateway::kill_file_says_today_locked()
{
    if (!config_.risk || !risk_io_ || config_.risk->kill_file.empty()) {
        return false;
    }
    const std::optional<std::string> text = risk_io_->read_file(config_.risk->kill_file);
    if (!text) {
        return false;
    }
    const std::string path[] = {"date"};
    const auto date = read_json_scalar(*text, path);
    return std::holds_alternative<std::string>(date) && std::get<std::string>(date) == risk_io_->today();
}

bool XtsGateway::trip_locked(std::string_view reason, std::optional<std::int64_t> mtm_paise)
{
    const bool first = !tripped_;
    tripped_ = true;
    if (!config_.risk || !risk_io_) {
        return false;
    }
    if (first) {
        tripped_utc_ns_ = risk_io_->utc_now_ns();
    }
    const GatewayLimits limits = limits_locked();
    std::string content = "{\"date\":\"" + risk_io_->today() + "\",\"reason\":\"" + std::string{reason} +
                          "\",\"cap_paise\":" + std::to_string(limits.cap_paise);
    if (limits.lock_paise > 0) {
        content += ",\"profit_lock_paise\":" + std::to_string(limits.lock_paise);
    }
    if (mtm_paise) {
        content += ",\"mtm_paise\":" + std::to_string(*mtm_paise);
    }
    content += ",\"utc_ns\":" + std::to_string(risk_io_->utc_now_ns()) + "}\n";
    const bool written = risk_io_->write_file(config_.risk->kill_file, content);
    std::string line = "gateway risk event=KILL_SWITCH reason=";
    line += reason;
    if (mtm_paise) {
        line += " mtm_paise=" + std::to_string(*mtm_paise);
    }
    line += written ? " kill_file=WRITTEN" : " kill_file=WRITE_FAILED";
    line += first ? "" : " already=YES";
    log_(line);
    return written;
}

bool XtsGateway::trip(std::string_view reason) noexcept
{
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        return trip_locked(reason, std::nullopt);
    } catch (...) {
        return false;
    }
}

std::optional<XtsGateway::PositionsRead> XtsGateway::read_positions_locked(const std::string& target)
{
    const GatewayRiskConfig& rc = *config_.risk;
    HttpRequest request{"gateway_positions", HttpMethod::GET, target,
                        {HttpHeader{config_.vocabulary.auth_header, {}}}, {}};
    HttpResult result = forward_locked(request, GatewayCall::READ, "gateway");
    if (!result.has_response() || result.response().status != 200) {
        return std::nullopt;
    }
    std::vector<std::string> fields = {rc.field_instrument, rc.field_buy_qty,  rc.field_sell_qty,
                                       rc.field_buy_avg,    rc.field_sell_avg, rc.field_net_qty,
                                       rc.field_realized,   rc.field_unrealized};
    if (rc.flatten) {
        fields.push_back(rc.flatten->field_product);
        fields.push_back(rc.flatten->field_segment);
    }
    const bool amounts = !rc.field_buy_amount.empty();
    const std::size_t amount_at = fields.size();
    if (amounts) {
        fields.push_back(rc.field_buy_amount);
        fields.push_back(rc.field_sell_amount);
    }
    auto rows = read_json_object_rows(result.response().body, rc.positions_array_path, fields);
    if (std::holds_alternative<JsonPathError>(rows)) {
        // An empty list may come back as a missing array: only a parse failure is an error.
        if (std::get<JsonPathError>(rows) == JsonPathError::NOT_FOUND) {
            return PositionsRead{};
        }
        return std::nullopt;
    }

    // Live prices (only a fresh snapshot is used).
    const std::optional<LtpSnapshot> snapshot = risk_io_ ? fresh_ltp(rc, *risk_io_) : std::nullopt;

    PositionsRead out;
    for (const auto& row : std::get<0>(rows)) {
        const auto get = [&](std::size_t i) -> std::string_view {
            return row[i] ? std::string_view{*row[i]} : std::string_view{};
        };
        const auto id = parse_signed_int(get(0));
        if (!id || *id <= 0) {
            return std::nullopt;  // A row the gateway cannot place: do not guess.
        }
        GatewayPositionRow p;
        p.instrument = static_cast<std::uint64_t>(*id);
        const auto buy_qty = parse_signed_int(get(1));
        const auto sell_qty = parse_signed_int(get(2));
        const auto buy_avg = parse_signed_paise(get(3));
        const auto sell_avg = parse_signed_paise(get(4));
        const auto net = parse_signed_int(get(5));
        const auto realized = parse_signed_paise(get(6));
        const auto unrealized = parse_signed_paise(get(7));
        p.net_qty = net.value_or(buy_qty && sell_qty ? *buy_qty - *sell_qty : 0);
        if (rc.flatten) {
            p.product = std::string{get(8)};
            p.segment = std::string{get(9)};
        }
        if (realized || unrealized) {
            p.broker_mtm_paise = realized.value_or(0) + unrealized.value_or(0);
        }
        // Exact traded values when configured and readable; else qty x average.
        const auto buy_amount = amounts ? parse_signed_paise(get(amount_at)) : std::nullopt;
        const auto sell_amount = amounts ? parse_signed_paise(get(amount_at + 1)) : std::nullopt;
        if (buy_qty && sell_qty) {
            const bool exact = buy_amount && sell_amount;
            const std::int64_t fills = exact ? *sell_amount - *buy_amount
                                             : *sell_qty * sell_avg.value_or(0) - *buy_qty * buy_avg.value_or(0);
            const bool avgs_ok = exact || ((*buy_qty == 0 || buy_avg) && (*sell_qty == 0 || sell_avg));
            if (avgs_ok && p.net_qty == 0) {
                p.mtm_paise_from_fills_and_ltp = fills;
            } else if (avgs_ok && snapshot) {
                const auto found = snapshot->ltp_paise.find(p.instrument);
                if (found != snapshot->ltp_paise.end()) {
                    p.mtm_paise_from_fills_and_ltp =
                        fills + p.net_qty * static_cast<std::int64_t>(found->second);
                }
            }
        }
        out.net[p.instrument] += p.net_qty;
        out.rows.push_back(p);
    }
    return out;
}

std::optional<std::int64_t> XtsGateway::read_margin_used_locked()
{
    const GatewayRiskConfig& rc = *config_.risk;
    HttpRequest request{"gateway_balance", HttpMethod::GET, rc.balance_target,
                        {HttpHeader{config_.vocabulary.auth_header, {}}}, {}};
    HttpResult result = forward_locked(request, GatewayCall::READ, "gateway");
    if (!result.has_response() || result.response().status != 200) {
        return std::nullopt;
    }
    const auto text = read_json_scalar(result.response().body, rc.margin_used_path);
    if (!std::holds_alternative<std::string>(text)) {
        return std::nullopt;
    }
    const auto paise = parse_signed_paise(std::get<std::string>(text));
    if (!paise || *paise < 0) {
        return std::nullopt;
    }
    return paise;
}

GatewayRiskStatus XtsGateway::check_risk() noexcept
{
    GatewayRiskStatus status;
    try {
        const std::lock_guard<std::mutex> lock{mutex_};
        if (!config_.risk || !risk_io_) {
            return status;
        }
        if (!tripped_ && kill_file_says_today_locked()) {
            tripped_ = true;
            tripped_utc_ns_ = risk_io_->utc_now_ns();
            log_("gateway risk event=KILL_SWITCH_SEEN source=KILL_FILE");
        }
        const auto read = read_positions_locked(config_.risk->positions_target);
        status.positions_read = read.has_value();
        if (read) {
            status.mtm_paise = gateway_day_mtm(read->rows);
            for (const GatewayPositionRow& r : read->rows) {
                status.open_positions += r.net_qty != 0 ? 1 : 0;
                status.priced_from_ltp += r.net_qty != 0 && r.mtm_paise_from_fills_and_ltp ? 1 : 0;
            }
        }
        // 2026-10-15: an open leg without a live price is valued at the broker's own figure, which can be far off
        // (10:44:31: -25,925 against a real +3,900, one check). Such a check does not count for the limits unless the
        // leg has stayed unpriced for gateway_unpriced_checks checks in a row (a leg the price file never carries).
        const bool all_priced = status.priced_from_ltp >= status.open_positions;
        if (read) {
            unpriced_checks_ = all_priced ? 0 : unpriced_checks_ + 1;
        }
        const bool usable = read && status.mtm_paise &&
                            (all_priced || config_.risk->ltp_file.empty() || unpriced_checks_ >= gateway_unpriced_checks);
        status.limits_checked = usable;
        const std::optional<std::int64_t> limit_mtm = usable ? status.mtm_paise : std::nullopt;
        // Margin bands: the limits follow the margin in use before this check's MTM is tested.
        const bool bands = !config_.risk->balance_target.empty();
        const std::uint64_t now_ns = risk_io_->utc_now_ns();
        const auto margin_text = [&] {
            if (!margin_paise_) {
                return std::string{" margin=UNREAD"};
            }
            const std::uint64_t age_s = now_ns >= margin_read_ns_ ? (now_ns - margin_read_ns_) / 1000000000ULL : 0;
            return " margin_paise=" + std::to_string(*margin_paise_) + " margin_age_s=" + std::to_string(age_s) +
                   (margin_failed_ ? " margin_read=FAILED" : "");
        };
        if (bands) {
            // The balance is read at most once per interval (a failed read waits too).
            const std::uint64_t interval_ns =
                static_cast<std::uint64_t>(config_.risk->margin_read_interval.count()) * 1000000000ULL;
            if (margin_attempt_ns_ == 0 || now_ns < margin_attempt_ns_ || now_ns - margin_attempt_ns_ >= interval_ns) {
                margin_attempt_ns_ = now_ns;
                const auto margin = read_margin_used_locked();
                margin_failed_ = !margin;
                if (margin) {
                    margin_paise_ = margin;
                    margin_read_ns_ = now_ns;
                    band_ = gateway_band_limits(*config_.risk, margin);
                }
            }
            status.margin_used_paise = margin_paise_;
            const GatewayLimits before = limits_locked();
            const GatewayLimits band = band_.value_or(gateway_band_limits(*config_.risk, std::nullopt));
            limits_ = gateway_next_limits(before, band, limit_mtm, config_.risk->band_drop_buffer_paise);
            if (!(*limits_ == before)) {
                std::string event = "gateway risk event=LIMITS cap_paise=-" + std::to_string(limits_->cap_paise);
                if (limits_->lock_paise > 0) {
                    event += " lock_paise=+" + std::to_string(limits_->lock_paise);
                }
                event += margin_text();
                event += *limits_ == band ? " held=NO" : " held=YES";
                log_(event);
            }
        }
        const GatewayLimits limits = limits_locked();
        status.limits = limits;
        // 2026-10-15: a limit acts on gateway_confirm_checks consecutive breaching checks; a check that does not
        // count (failed read, transient unpriced leg) neither confirms nor clears a breach.
        if (usable) {
            cap_breaches_ = *limit_mtm <= -limits.cap_paise ? cap_breaches_ + 1 : 0;
            lock_breaches_ = limits.lock_paise > 0 && *limit_mtm >= limits.lock_paise ? lock_breaches_ + 1 : 0;
            if (!tripped_ && cap_breaches_ >= gateway_confirm_checks) {
                trip_locked("MTM_CAP", limit_mtm);
            }
            if (!tripped_ && lock_breaches_ >= gateway_confirm_checks) {
                trip_locked("PROFIT_LOCK", limit_mtm);
            }
        }
        status.tripped = tripped_;
        std::string line = "gateway risk";
        line += status.positions_read ? " positions=OK" : " positions=UNREAD";
        line += status.mtm_paise ? " mtm_paise=" + std::to_string(*status.mtm_paise) : " mtm_paise=UNKNOWN";
        line += " cap_paise=-" + std::to_string(limits.cap_paise);
        if (limits.lock_paise > 0) {
            line += " lock_paise=+" + std::to_string(limits.lock_paise);
        }
        if (bands) {
            line += margin_text();
        }
        line += " open=" + std::to_string(status.open_positions) +
                " priced=" + std::to_string(status.priced_from_ltp);
        line += status.tripped ? " tripped=YES" : " tripped=NO";
        if (read && !all_priced) {
            line += " unpriced_checks=" + std::to_string(unpriced_checks_);
            line += usable ? " limits=BROKER_FIGURES" : " limits=SKIPPED_UNPRICED";
        }
        if (!status.tripped && usable && (cap_breaches_ > 0 || lock_breaches_ > 0)) {
            line += " breach=" + std::to_string(std::max(cap_breaches_, lock_breaches_)) + "_of_" +
                    std::to_string(gateway_confirm_checks);
        }
        log_(line);
        if (read && unpriced_checks_ == gateway_unpriced_checks) {
            log_("gateway risk ALERT=UNPRICED_LEGS open=" + std::to_string(status.open_positions) +
                 " priced=" + std::to_string(status.priced_from_ltp) + " action=LIMITS_USE_BROKER_FIGURES");
        }
        // The gateway never closes positions itself: if any are still open 30 s after the
        // trip (manual trades, or a strategy that did not close), say so on every check.
        const std::uint64_t now = risk_io_->utc_now_ns();
        if (status.tripped && status.open_positions > 0 && tripped_utc_ns_ != 0 && now >= tripped_utc_ns_ &&
            now - tripped_utc_ns_ >= 30000000000ULL) {
            log_("gateway risk ALERT=STILL_OPEN open=" + std::to_string(status.open_positions) +
                 " since_trip_s=" + std::to_string((now - tripped_utc_ns_) / 1000000000ULL) +
                 " action=SQUARE_OFF_BY_HAND");
        }
        if (status.tripped && config_.risk->flatten) {
            flatten_locked();
        }
        return status;
    } catch (...) {
        return status;
    }
}

bool XtsGateway::order_is_closing_locked(const HttpRequest& request)
{
    const GatewayRiskConfig& rc = *config_.risk;
    const auto ins = read_json_scalar(request.body, rc.place_instrument_path);
    const auto side = read_json_scalar(request.body, rc.place_side_path);
    const auto qty = read_json_scalar(request.body, rc.place_quantity_path);
    if (!std::holds_alternative<std::string>(ins) || !std::holds_alternative<std::string>(side) ||
        !std::holds_alternative<std::string>(qty)) {
        return false;
    }
    const auto id = parse_signed_int(std::get<std::string>(ins));
    const auto q = parse_signed_int(std::get<std::string>(qty));
    if (!id || *id <= 0 || !q || *q <= 0) {
        return false;
    }
    if (flatten_working_.count(static_cast<std::uint64_t>(*id)) != 0) {
        log_("gateway flatten refused_client_order=YES why=GATEWAY_ORDER_WORKING ins=" + std::to_string(*id));
        return false;
    }
    const auto positions = read_positions_locked(rc.net_positions_target);
    if (!positions) {
        return false;  // Unknown position: fail closed.
    }
    const auto found = positions->net.find(static_cast<std::uint64_t>(*id));
    const std::int64_t net = found == positions->net.end() ? 0 : found->second;
    const bool buy = std::get<std::string>(side) == rc.side_buy_value;
    return buy ? (net < 0 && *q <= -net) : (net > 0 && *q <= net);
}

std::uint64_t gateway_flatten_limit_paise(std::uint64_t ltp_paise, bool buy,
                                          const GatewayFlattenConfig& config) noexcept
{
    const std::uint64_t tick = config.tick_paise == 0 ? 1 : config.tick_paise;
    const std::uint64_t buffer = std::max(ltp_paise * config.buffer_pct / 100, config.buffer_min_paise);
    if (buy) {
        const std::uint64_t raw = ltp_paise + buffer;
        return (raw + tick - 1) / tick * tick;
    }
    if (ltp_paise <= buffer + tick) {
        return tick;
    }
    return (ltp_paise - buffer) / tick * tick;
}

void XtsGateway::flatten_locked()
{
    const GatewayRiskConfig& rc = *config_.risk;
    const GatewayFlattenConfig& fc = *rc.flatten;
    const CanaryVocabulary& v = fc.orders.vocabulary.order;
    const std::uint64_t now = risk_io_->utc_now_ns();
    const std::uint64_t grace_ns = static_cast<std::uint64_t>(fc.grace.count()) * 1000000000ULL;
    const std::uint64_t reprice_ns = static_cast<std::uint64_t>(fc.reprice.count()) * 1000000000ULL;
    if (tripped_utc_ns_ == 0 || now < tripped_utc_ns_ || now - tripped_utc_ns_ < grace_ns) {
        return;  // The strategies close their own positions first.
    }
    const auto positions = read_positions_locked(rc.net_positions_target);
    if (!positions) {
        log_("gateway flatten positions=UNREAD");
        return;
    }

    // Working orders per instrument, from a fresh book (never the cache).
    HttpRequest book_request{"gateway_book", HttpMethod::GET, config_.book_target,
                             {HttpHeader{config_.vocabulary.auth_header, {}}}, {}};
    const HttpResult book = forward_locked(book_request, GatewayCall::BOOK, "gateway");
    if (!book.has_response() || book.response().status != 200) {
        log_("gateway flatten book=UNREAD");
        return;
    }
    const std::string book_fields[] = {fc.book_instrument_field, v.book_tag_field, v.book_order_id_field,
                                       v.book_status_field};
    auto book_rows = read_json_object_rows(book.response().body, config_.vocabulary.orders_array_path,
                                           book_fields);
    if (std::holds_alternative<JsonPathError>(book_rows) &&
        std::get<JsonPathError>(book_rows) != JsonPathError::NOT_FOUND) {
        log_("gateway flatten book=UNPARSED");
        return;
    }
    const auto listed = [](const std::vector<std::string>& values, const std::string& s) {
        return std::find(values.begin(), values.end(), s) != values.end();
    };
    struct Working {
        std::string tag;
        std::string id;
    };
    std::map<std::uint64_t, std::vector<Working>> working;
    std::map<std::string, std::string> status_by_tag;
    if (const auto* list = std::get_if<0>(&book_rows)) {
        for (const auto& row : *list) {
            const auto ins = row[0] ? parse_signed_int(*row[0]) : std::nullopt;
            if (!ins || *ins <= 0) {
                log_("gateway flatten book=UNPARSED why=INSTRUMENT");
                return;  // An order the gateway cannot place: do not guess.
            }
            const std::string status = row[3].value_or(std::string{});
            if (row[1]) {
                status_by_tag[*row[1]] = status;
            }
            if (listed(v.status_cancelled, status) || listed(v.status_rejected, status) ||
                listed(v.status_filled, status)) {
                continue;  // Anything else (also an unknown status) counts as working.
            }
            working[static_cast<std::uint64_t>(*ins)].push_back(
                Working{row[1].value_or(std::string{}), row[2].value_or(std::string{})});
        }
    }
    flatten_working_.clear();
    for (const auto& [ins, orders] : working) {
        for (const Working& w : orders) {
            if (w.tag.starts_with(gateway_flatten_tag_prefix)) {
                flatten_working_.insert(ins);
            }
        }
    }

    std::map<std::tuple<std::uint64_t, std::string, std::string>, std::int64_t> open;
    for (const GatewayPositionRow& r : positions->rows) {
        if (r.net_qty != 0) {
            open[{r.instrument, r.product, r.segment}] += r.net_qty;
        }
    }
    const std::optional<LtpSnapshot> snapshot = fresh_ltp(rc, *risk_io_);
    std::map<std::tuple<std::uint64_t, std::string, std::string>, std::int64_t> current;
    std::size_t still_open = 0;
    for (const auto& [key, net] : open) {
        if (net == 0) {
            continue;
        }
        ++still_open;
        current[key] = net;
        const auto& [ins, product, segment] = key;
        std::string line = "gateway flatten ins=" + std::to_string(ins) + " net=" + std::to_string(net);
        if (product != fc.product_value || segment != fc.segment_value) {
            log_(line + " ALERT=CANNOT_FLATTEN why=PRODUCT_OR_SEGMENT action=SQUARE_OFF_BY_HAND");
            continue;
        }
        if (const auto w = working.find(ins); w != working.end()) {
            bool others = false;
            for (const Working& o : w->second) {
                if (!o.tag.starts_with(gateway_flatten_tag_prefix)) {
                    others = true;
                    continue;
                }
                const auto at = flatten_orders_.find(o.tag);
                const std::uint64_t since = at == flatten_orders_.end() ? 0 : at->second;
                if (now >= since && now - since >= reprice_ns && !o.id.empty()) {
                    const auto cancel = StrategyDrill::compose_cancel(
                        fc.orders, CanaryOrderId{o.id, all_digits(o.id)}, o.tag);
                    if (cancel) {
                        std::vector<HttpHeader> headers{HttpHeader{config_.vocabulary.auth_header, {}}};
                        if (!cancel->second.empty()) {
                            headers.push_back(HttpHeader{"Content-Type", "application/json"});
                        }
                        HttpRequest request{"gateway_cancel", v.cancel_method, cancel->first,
                                            std::move(headers), cancel->second};
                        const HttpResult r = forward_locked(request, GatewayCall::ORDER, "gateway");
                        log_(line + " event=CANCEL_FOR_REPRICE result=" +
                             (r.has_response() ? "HTTP_" + std::to_string(r.response().status)
                                               : std::string{to_string(r.failure())}));
                    }
                    flatten_orders_[o.tag] = now;  // Next cancel no sooner than `reprice` from now.
                }
            }
            log_(line + (others ? " wait=WORKING_ORDER" : " wait=OWN_ORDER"));
            continue;
        }
        if (const auto prev = flatten_prev_net_.find(key); prev == flatten_prev_net_.end() || prev->second != net) {
            log_(line + " wait=STABLE");  // A strategy may still be closing it.
            continue;
        }
        if (const auto last = flatten_last_.find(key); last != flatten_last_.end() && last->second.second == net) {
            // Our last order was placed against this same net: a fill may not show in the
            // positions yet. Only a confirmed cancel or reject frees it.
            const auto st = status_by_tag.find(last->second.first);
            const bool retired = st != status_by_tag.end() && (listed(v.status_cancelled, st->second) ||
                                                               listed(v.status_rejected, st->second));
            if (!retired) {
                log_(line + " wait=SETTLING");
                continue;
            }
        }
        std::optional<std::uint64_t> ltp;
        if (snapshot) {
            if (const auto it = snapshot->ltp_paise.find(ins); it != snapshot->ltp_paise.end()) {
                ltp = it->second;
            }
        }
        if (!ltp) {
            log_(line + " ALERT=CANNOT_FLATTEN why=NO_PRICE action=SQUARE_OFF_BY_HAND");
            continue;
        }
        const bool buy = net < 0;
        const std::uint64_t qty =
            std::min(static_cast<std::uint64_t>(buy ? -net : net), fc.max_qty);
        const std::uint64_t limit = gateway_flatten_limit_paise(*ltp, buy, fc);
        const std::optional<std::string> tag =
            make_canary_tag(gateway_flatten_tag_prefix, (now / 1000000000ULL) * 100 + (++flatten_seq_ % 100));
        std::optional<std::string> body;
        if (tag) {
            StrategyPlan plan = fc.orders;
            plan.instrument.xts_instrument_id = ins;
            body = StrategyDrill::compose_place_body(
                plan, buy ? std::string_view{v.side_buy_value} : std::string_view{fc.orders.vocabulary.side_sell_value},
                qty, limit, *tag);
        }
        line += std::string{" event=PLACE side="} + (buy ? "BUY" : "SELL") + " qty=" + std::to_string(qty) +
                " limit_paise=" + std::to_string(limit);
        if (!body) {
            log_(line + " result=NOT_SENT");
            continue;
        }
        HttpRequest request{"gateway_place", HttpMethod::POST, fc.orders.place_target,
                            {HttpHeader{"Content-Type", "application/json"},
                             HttpHeader{config_.vocabulary.auth_header, {}}},
                            std::move(*body)};
        const HttpResult r = forward_locked(request, GatewayCall::ORDER, "gateway");
        const bool maybe_sent =
            r.has_response() ? r.response().status == 200 : r.failure() == TransportFailure::OUTCOME_UNKNOWN;
        if (maybe_sent) {
            // Working until the book says otherwise (an unknown outcome too: never place twice).
            flatten_orders_[*tag] = now;
            flatten_working_.insert(ins);
            flatten_last_[key] = {*tag, net};
        }
        log_(line + " result=" +
             (r.has_response() ? "HTTP_" + std::to_string(r.response().status) : std::string{to_string(r.failure())}));
    }
    flatten_prev_net_ = std::move(current);
    if (still_open == 0) {
        if (!flatten_flat_logged_) {
            log_("gateway flatten state=FLAT");
        }
        flatten_flat_logged_ = true;
    } else {
        flatten_flat_logged_ = false;
    }
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

std::variant<GatewayRiskConfig, ConfigError> load_gateway_risk_config(const ConfigSource& source,
                                                                      std::string_view base) noexcept
{
    try {
        GatewayRiskConfig r;
        const auto need = [&](std::string_view key) -> std::variant<std::string, ConfigError> {
            const auto v = source.get(key);
            if (!v || v->empty()) {
                return ConfigError{ConfigErrorKind::MISSING, std::string{key}};
            }
            return *v;
        };
        const auto dotted = [](const std::string& v) {
            std::vector<std::string> parts;
            std::string_view rest = v;
            while (!rest.empty()) {
                const std::size_t dot = rest.find('.');
                parts.emplace_back(rest.substr(0, dot));
                rest = dot == std::string_view::npos ? std::string_view{} : rest.substr(dot + 1);
            }
            return parts;
        };
        struct Item {
            std::string_view key;
            std::string* text;
            std::vector<std::string>* path;
            bool target;
        };
        std::string day_path, net_path, place_path, array_path, ins_f, side_f, qty_f, cap;
        const Item items[] = {
            {"LT_GW_RISK_DAY_POSITIONS_PATH", &day_path, nullptr, true},
            {"LT_GW_RISK_NET_POSITIONS_PATH", &net_path, nullptr, true},
            {"LT_GW_RISK_PLACE_PATH", &place_path, nullptr, true},
            {"LT_GW_RISK_POSITIONS_ARRAY_PATH", &array_path, &r.positions_array_path, false},
            {"LT_GW_RISK_FIELD_INSTRUMENT", &r.field_instrument, nullptr, false},
            {"LT_GW_RISK_FIELD_BUY_QTY", &r.field_buy_qty, nullptr, false},
            {"LT_GW_RISK_FIELD_SELL_QTY", &r.field_sell_qty, nullptr, false},
            {"LT_GW_RISK_FIELD_BUY_AVG", &r.field_buy_avg, nullptr, false},
            {"LT_GW_RISK_FIELD_SELL_AVG", &r.field_sell_avg, nullptr, false},
            {"LT_GW_RISK_FIELD_NET_QTY", &r.field_net_qty, nullptr, false},
            {"LT_GW_RISK_FIELD_REALIZED", &r.field_realized, nullptr, false},
            {"LT_GW_RISK_FIELD_UNREALIZED", &r.field_unrealized, nullptr, false},
            {"LT_GW_RISK_PLACE_INSTRUMENT_FIELD", &ins_f, &r.place_instrument_path, false},
            {"LT_GW_RISK_PLACE_SIDE_FIELD", &side_f, &r.place_side_path, false},
            {"LT_GW_RISK_PLACE_QUANTITY_FIELD", &qty_f, &r.place_quantity_path, false},
            {"LT_GW_RISK_SIDE_BUY_VALUE", &r.side_buy_value, nullptr, false},
            {"LT_GW_RISK_LOSS_CAP", &cap, nullptr, false},
            {"LT_GW_RISK_KILL_FILE", &r.kill_file, nullptr, false},
            {"LT_GW_RISK_LTP_FILE", &r.ltp_file, nullptr, false},
        };
        for (const Item& it : items) {
            auto v = need(it.key);
            if (auto* e = std::get_if<ConfigError>(&v)) {
                return *e;
            }
            *it.text = std::get<std::string>(std::move(v));
            if (it.target && (!it.text->starts_with('/'))) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, std::string{it.key}};
            }
            if (it.path != nullptr) {
                *it.path = dotted(*it.text);
            }
        }
        r.positions_target = std::string{base} + day_path;
        r.net_positions_target = std::string{base} + net_path;
        r.place_target = std::string{base} + place_path;
        const auto cap_paise = parse_rupees_paise(cap);
        if (!cap_paise || *cap_paise < 100000 || *cap_paise > 50000000) {
            return ConfigError{ConfigErrorKind::OUT_OF_RANGE, "LT_GW_RISK_LOSS_CAP"};
        }
        r.loss_cap_paise = static_cast<std::int64_t>(*cap_paise);
        if (const auto lock = source.get("LT_GW_RISK_PROFIT_LOCK"); lock && !lock->empty()) {
            const auto lock_paise = parse_rupees_paise(*lock);
            if (!lock_paise || *lock_paise < 100000 || *lock_paise > 50000000) {
                return ConfigError{ConfigErrorKind::OUT_OF_RANGE, "LT_GW_RISK_PROFIT_LOCK"};
            }
            r.profit_lock_paise = static_cast<std::int64_t>(*lock_paise);
        }
        {
            const auto buy = source.get("LT_GW_RISK_FIELD_BUY_AMOUNT");
            const auto sell = source.get("LT_GW_RISK_FIELD_SELL_AMOUNT");
            const bool has_buy = buy && !buy->empty();
            const bool has_sell = sell && !sell->empty();
            if (has_buy != has_sell) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE,
                                   has_buy ? "LT_GW_RISK_FIELD_SELL_AMOUNT" : "LT_GW_RISK_FIELD_BUY_AMOUNT"};
            }
            if (has_buy) {
                r.field_buy_amount = *buy;
                r.field_sell_amount = *sell;
            }
        }
        {
            // Margin bands: all three keys or none.
            const char* const band_keys[] = {"LT_GW_RISK_BALANCE_PATH", "LT_GW_RISK_MARGIN_USED_PATH",
                                             "LT_GW_RISK_MARGIN_BANDS"};
            int present = 0;
            for (const char* k : band_keys) {
                const auto v = source.get(k);
                present += v && !v->empty() ? 1 : 0;
            }
            if (present != 0 && present != 3) {
                for (const char* k : band_keys) {
                    const auto v = source.get(k);
                    if (!v || v->empty()) {
                        return ConfigError{ConfigErrorKind::MISSING, k};
                    }
                }
            }
            if (present == 3) {
                const std::string balance_path = *source.get("LT_GW_RISK_BALANCE_PATH");
                if (!balance_path.starts_with('/')) {
                    return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_RISK_BALANCE_PATH"};
                }
                r.balance_target = std::string{base} + balance_path;
                r.margin_used_path = dotted(*source.get("LT_GW_RISK_MARGIN_USED_PATH"));
                // e.g. "1000000:20000,2000000:30000" (rupees): margin from, limit.
                const std::string bands_text = *source.get("LT_GW_RISK_MARGIN_BANDS");
                std::string_view rest = bands_text;
                while (!rest.empty()) {
                    const std::size_t comma = rest.find(',');
                    const std::string_view item = rest.substr(0, comma);
                    rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
                    const std::size_t colon = item.find(':');
                    const auto from = colon == std::string_view::npos ? std::nullopt
                                                                      : parse_rupees_paise(item.substr(0, colon));
                    const auto limit = colon == std::string_view::npos ? std::nullopt
                                                                       : parse_rupees_paise(item.substr(colon + 1));
                    const std::int64_t floor = std::max(r.loss_cap_paise, r.profit_lock_paise);
                    const GatewayLimitBand* prev = r.margin_bands.empty() ? nullptr : &r.margin_bands.back();
                    if (!from || !limit || *from == 0 || *from > 100000000000ULL || *limit < 100000 ||
                        *limit > 50000000 || static_cast<std::int64_t>(*limit) < floor ||
                        (prev && (static_cast<std::int64_t>(*from) <= prev->from_margin_paise ||
                                  static_cast<std::int64_t>(*limit) < prev->limit_paise))) {
                        return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_RISK_MARGIN_BANDS"};
                    }
                    r.margin_bands.push_back(
                        GatewayLimitBand{static_cast<std::int64_t>(*from), static_cast<std::int64_t>(*limit)});
                }
                if (r.margin_bands.empty()) {
                    return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_RISK_MARGIN_BANDS"};
                }
                if (const auto buf = source.get("LT_GW_RISK_BAND_DROP_BUFFER"); buf && !buf->empty()) {
                    const auto buf_paise = parse_rupees_paise(*buf);
                    if (!buf_paise || *buf_paise < 50000 || *buf_paise > 5000000) {
                        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, "LT_GW_RISK_BAND_DROP_BUFFER"};
                    }
                    r.band_drop_buffer_paise = static_cast<std::int64_t>(*buf_paise);
                }
                if (const auto every = source.get("LT_GW_RISK_MARGIN_READ_S"); every && !every->empty()) {
                    const auto s = parse_signed_int(*every);
                    if (!s || *s < 5 || *s > 600) {
                        return ConfigError{ConfigErrorKind::OUT_OF_RANGE, "LT_GW_RISK_MARGIN_READ_S"};
                    }
                    r.margin_read_interval = std::chrono::seconds{*s};
                }
            }
        }
        if (const auto on = source.get("LT_GW_FLATTEN"); on && !on->empty()) {
            if (*on != "ON") {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_FLATTEN"};
            }
            GatewayFlattenConfig f;
            auto vocabulary = load_strategy_vocabulary(source);
            if (auto* e = std::get_if<ConfigError>(&vocabulary)) {
                return *e;
            }
            f.orders.vocabulary = std::get<StrategyVocabulary>(std::move(vocabulary));
            f.orders.place_target = r.place_target;
            std::string cancel_path;
            const std::pair<std::string_view, std::string*> texts[] = {
                {"LT_GW_FLATTEN_CANCEL_PATH", &cancel_path},
                {"LT_GW_RISK_FIELD_PRODUCT", &f.field_product},
                {"LT_GW_RISK_FIELD_SEGMENT", &f.field_segment},
                {"LT_GW_FLATTEN_PRODUCT", &f.product_value},
                {"LT_GW_FLATTEN_SEGMENT", &f.segment_value},
                {"LT_GW_FLATTEN_BOOK_INSTRUMENT_FIELD", &f.book_instrument_field}};
            for (const auto& [key, text] : texts) {
                auto value = need(key);
                if (auto* e = std::get_if<ConfigError>(&value)) {
                    return *e;
                }
                *text = std::get<std::string>(std::move(value));
            }
            if (!cancel_path.starts_with('/') || cancel_path.find('?') != std::string::npos) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_FLATTEN_CANCEL_PATH"};
            }
            f.orders.cancel_target = std::string{base} + cancel_path;
            // The closing order carries the vocabulary's product and segment: close only those rows.
            const auto& statics = f.orders.vocabulary.order.static_strings;
            const auto carried = [&](const std::string& value) {
                return std::any_of(statics.begin(), statics.end(),
                                   [&](const auto& p) { return p.second == value; });
            };
            if (!carried(f.product_value)) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_FLATTEN_PRODUCT"};
            }
            if (!carried(f.segment_value)) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, "LT_GW_FLATTEN_SEGMENT"};
            }
            const auto number = [&](std::string_view key, std::int64_t lo,
                                    std::int64_t hi) -> std::variant<std::int64_t, ConfigError> {
                auto value = need(key);
                if (auto* e = std::get_if<ConfigError>(&value)) {
                    return *e;
                }
                const auto n = parse_signed_int(std::get<std::string>(value));
                if (!n || *n < lo || *n > hi) {
                    return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key}};
                }
                return *n;
            };
            const std::tuple<std::string_view, std::int64_t, std::int64_t> ranges[] = {
                {"LT_GW_FLATTEN_GRACE_S", 5, 300},
                {"LT_GW_FLATTEN_REPRICE_S", 5, 120},
                {"LT_GW_FLATTEN_MAX_QTY", 1, 100000},
                {"LT_GW_FLATTEN_BUFFER_PCT", 1, 50}};
            std::int64_t values[4] = {};
            for (std::size_t i = 0; i < 4; ++i) {
                auto n = number(std::get<0>(ranges[i]), std::get<1>(ranges[i]), std::get<2>(ranges[i]));
                if (auto* e = std::get_if<ConfigError>(&n)) {
                    return *e;
                }
                values[i] = std::get<std::int64_t>(n);
            }
            f.grace = std::chrono::seconds{values[0]};
            f.reprice = std::chrono::seconds{values[1]};
            f.max_qty = static_cast<std::uint64_t>(values[2]);
            f.buffer_pct = static_cast<std::uint64_t>(values[3]);
            auto buffer_min = need("LT_GW_FLATTEN_BUFFER_MIN");
            if (auto* e = std::get_if<ConfigError>(&buffer_min)) {
                return *e;
            }
            const auto min_paise = parse_rupees_paise(std::get<std::string>(buffer_min));
            if (!min_paise || *min_paise < 5 || *min_paise > 10000) {
                return ConfigError{ConfigErrorKind::OUT_OF_RANGE, "LT_GW_FLATTEN_BUFFER_MIN"};
            }
            f.buffer_min_paise = *min_paise;
            r.flatten = std::move(f);
        }
        return r;
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

std::variant<GatewayConfig, ConfigError> load_gateway_config(const ConfigSource& source,
                                                             std::string_view base,
                                                             std::string_view session_path,
                                                             std::string_view book_path) noexcept
{
    try {
        GatewayConfig c;
        const EndpointResult parsed = parse_endpoint(base, Scheme::HTTPS);
        if (!std::holds_alternative<Endpoint>(parsed) || base.find('?') != std::string_view::npos ||
            base.ends_with('/')) {
            return ConfigError{ConfigErrorKind::INVALID_VALUE, "--base"};
        }
        for (const auto& [path, flag] : {std::pair{session_path, "--session-path"},
                                         std::pair{book_path, "--book-path"}}) {
            if (!path.starts_with('/') || path.find('?') != std::string_view::npos) {
                return ConfigError{ConfigErrorKind::INVALID_VALUE, flag};
            }
        }
        c.base = std::string{base};
        c.session_target = c.base + std::string{session_path};
        c.book_target = c.base + std::string{book_path};
        auto vocabulary = load_drill_rest_vocabulary(source);
        if (auto* e = std::get_if<ConfigError>(&vocabulary)) {
            return *e;
        }
        c.vocabulary = std::get<DrillRestVocabulary>(std::move(vocabulary));

        const auto read_ms = [&](std::string_view key, milliseconds& out, std::uint64_t lo,
                                 std::uint64_t hi) -> std::optional<ConfigError> {
            const auto v = source.get(key);
            if (!v) {
                return std::nullopt;
            }
            const auto n = parse_number(*v, 6);
            if (!n) {
                return ConfigError{ConfigErrorKind::NOT_A_NUMBER, std::string{key}};
            }
            if (*n < lo || *n > hi) {
                return ConfigError{ConfigErrorKind::OUT_OF_RANGE, std::string{key}};
            }
            out = milliseconds{static_cast<long long>(*n)};
            return std::nullopt;
        };
        if (auto e = read_ms(key_gateway_book_cache_ms, c.book_cache, 0, 5000)) {
            return *e;
        }
        if (auto e = read_ms(key_gateway_order_interval_ms, c.order_interval, 50, 2000)) {
            return *e;
        }
        if (auto e = read_ms(key_gateway_read_interval_ms, c.read_interval, 50, 2000)) {
            return *e;
        }
        if (auto e = read_ms(key_gateway_queue_limit_ms, c.queue_limit, 100, 30000)) {
            return *e;
        }
        if (auto e = read_ms(key_gateway_relogin_interval_ms, c.relogin_interval, 1000, 600000)) {
            return *e;
        }
        if (const auto v = source.get("LT_GW_HANDLES_FILE")) {
            c.handles_file = *v;
        }
        if (const auto v = source.get(key_gateway_auth_fail_statuses)) {
            c.auth_fail_statuses.clear();
            std::string_view rest = *v;
            while (!rest.empty()) {
                const std::size_t comma = rest.find(',');
                const std::string_view item = rest.substr(0, comma);
                const auto n = parse_number(item, 3);
                if (!n || *n < 400 || *n > 599) {
                    return ConfigError{ConfigErrorKind::INVALID_VALUE,
                                       std::string{key_gateway_auth_fail_statuses}};
                }
                c.auth_fail_statuses.insert(static_cast<std::uint16_t>(*n));
                rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            }
        }
        return c;
    } catch (...) {
        return ConfigError{ConfigErrorKind::OUT_OF_MEMORY, {}};
    }
}

}  // namespace live_transport
