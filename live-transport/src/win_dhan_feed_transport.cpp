#include <live_transport/win_dhan_feed_transport.hpp>

#include <iterator>

namespace live_transport {

using trading_platform::adapters::dhan_feed_mode_count;
using trading_platform::adapters::DhanFeedFrame;
using trading_platform::adapters::DhanFeedFrameKind;
using trading_platform::adapters::DhanFeedInstrument;
using trading_platform::adapters::DhanFeedMode;
using trading_platform::adapters::DhanFeedOpenStatus;
using trading_platform::adapters::DhanFeedSubscription;

namespace {

void append_json_key(std::string& out, std::string_view key)
{
    // Keys are protocol identifiers ([A-Za-z0-9_]): no escaping needed.
    out.push_back('"');
    out.append(key);
    out.append("\":");
}

}  // namespace

// ---------------------------------------------------------------------------
// DhanFeedProtocol
// ---------------------------------------------------------------------------

DhanFeedProtocol::DhanFeedProtocol(DhanVocabulary vocabulary) noexcept
    : vocabulary_{std::move(vocabulary)}
{}

std::optional<std::vector<std::string>>
DhanFeedProtocol::encode(const DhanFeedSubscription& subscription) const noexcept
{
    try {
        if (subscription.instruments.empty() ||
            static_cast<std::uint8_t>(subscription.mode) >= dhan_feed_mode_count ||
            vocabulary_.batch_max == 0) {
            return std::nullopt;
        }
        std::uint8_t code = 0;
        switch (subscription.mode) {
        case DhanFeedMode::TICKER:
            code = vocabulary_.code_ticker;
            break;
        case DhanFeedMode::QUOTE:
            code = vocabulary_.code_quote;
            break;
        case DhanFeedMode::FULL:
            code = vocabulary_.code_full;
            break;
        }
        for (const DhanFeedInstrument& instrument : subscription.instruments) {
            if (instrument.security_id < 0 ||
                vocabulary_.segment_names.count(instrument.exchange_segment) == 0) {
                return std::nullopt;
            }
        }

        std::vector<std::string> messages;
        const std::size_t total = subscription.instruments.size();
        for (std::size_t first = 0; first < total; first += vocabulary_.batch_max) {
            const std::size_t last = std::min<std::size_t>(total, first + vocabulary_.batch_max);
            std::string m = "{";
            append_json_key(m, vocabulary_.field_request_code);
            m.append(std::to_string(code));
            m.push_back(',');
            append_json_key(m, vocabulary_.field_instrument_count);
            m.append(std::to_string(last - first));
            m.push_back(',');
            append_json_key(m, vocabulary_.field_instrument_list);
            m.push_back('[');
            for (std::size_t i = first; i < last; ++i) {
                const DhanFeedInstrument& instrument = subscription.instruments[i];
                if (i != first) {
                    m.push_back(',');
                }
                m.push_back('{');
                append_json_key(m, vocabulary_.field_exchange_segment);
                m.push_back('"');
                m.append(vocabulary_.segment_names.at(instrument.exchange_segment));
                m.append("\",");
                append_json_key(m, vocabulary_.field_security_id);
                const std::string id = std::to_string(instrument.security_id);
                if (vocabulary_.security_id_format == SecurityIdFormat::STRING) {
                    m.push_back('"');
                    m.append(id);
                    m.push_back('"');
                } else {
                    m.append(id);
                }
                m.push_back('}');
            }
            m.append("]}");
            messages.push_back(std::move(m));
        }
        return messages;
    } catch (...) {
        return std::nullopt;
    }
}

bool DhanFeedProtocol::configure(const DhanFeedSubscription& subscription) noexcept
{
    std::optional<std::vector<std::string>> encoded = encode(subscription);
    if (!encoded) {
        return false;
    }
    messages_ = std::move(*encoded);
    return true;
}

bool DhanFeedProtocol::configure(std::span<const DhanFeedSubscription> subscriptions) noexcept
{
    if (subscriptions.empty()) {
        return false;
    }
    try {
        std::vector<std::string> all;
        for (const DhanFeedSubscription& subscription : subscriptions) {
            std::optional<std::vector<std::string>> encoded = encode(subscription);
            if (!encoded) {
                return false;
            }
            all.insert(all.end(), std::make_move_iterator(encoded->begin()),
                       std::make_move_iterator(encoded->end()));
        }
        messages_ = std::move(all);
        return true;
    } catch (...) {
        return false;
    }
}

void DhanFeedProtocol::reset() noexcept {}

bool DhanFeedProtocol::on_link_up(detail::StreamLink& link,
                                  detail::FrameEmitter<Frame>& out) noexcept
{
    // The subscription is the protocol's own handshake; it is sent again on
    // every connection, which is not a re-send of a trading request.
    for (const std::string& message : messages_) {
        if (!link.send_text(message)) {
            return false;
        }
    }
    return out.emit(Frame{DhanFeedFrameKind::CONNECTED, {}});
}

bool DhanFeedProtocol::on_message(detail::StreamLink& /*link*/, detail::LinkMessageKind kind,
                                  const std::string& message,
                                  detail::FrameEmitter<Frame>& out) noexcept
{
    if (kind != detail::LinkMessageKind::BINARY) {
        return false;
    }
    try {
        return out.emit(Frame{DhanFeedFrameKind::PACKET,
                              std::vector<std::uint8_t>(message.begin(), message.end())});
    } catch (...) {
        return false;
    }
}

// ---------------------------------------------------------------------------
// WinDhanFeedTransport
// ---------------------------------------------------------------------------

struct WinDhanFeedTransport::Impl {
    StreamConfig config;
    Credentials credentials;
    TelemetrySink* sink;
    std::unique_ptr<detail::StreamConnector> connector;
    std::unique_ptr<RandomSource> random;
    FrameQueue<DhanFeedFrame> queue;
    DhanFeedProtocol protocol;
    std::unique_ptr<detail::StreamSupervisor<DhanFeedFrame>> supervisor;

    Impl(const StreamConfig& c, DhanVocabulary vocabulary, Credentials creds, TelemetrySink* s,
         std::unique_ptr<detail::StreamConnector> conn, std::unique_ptr<RandomSource> r)
        : config{c}, credentials{std::move(creds)}, sink{s}, connector{std::move(conn)},
          random{std::move(r)},
          queue{c.limits.receive_queue_frames, DhanFeedFrame{DhanFeedFrameKind::DISCONNECTED, {}}},
          protocol{std::move(vocabulary)}
    {
        supervisor = std::make_unique<detail::StreamSupervisor<DhanFeedFrame>>(
            *connector, protocol, queue,
            detail::SupervisorTimings{c.limits.keepalive_window,
                                      BackoffPolicy{c.limits.reconnect_base, c.limits.reconnect_cap,
                                                    c.limits.reconnect_attempts}},
            *random, sink);
    }

    ~Impl() { supervisor.reset(); }
};

WinDhanFeedTransport::WinDhanFeedTransport(std::unique_ptr<Impl> impl) noexcept
    : impl_{std::move(impl)}
{}

WinDhanFeedTransport::~WinDhanFeedTransport() = default;

WinDhanFeedTransport::CreateResult WinDhanFeedTransport::create(const StreamConfig& config,
                                                                DhanVocabulary vocabulary,
                                                                Credentials credentials,
                                                                TelemetrySink* sink) noexcept
{
    if (!limits_valid(config.limits) || config.uri.scheme != Scheme::WSS) {
        return StartupError{StartupErrorKind::INVALID_CONFIGURATION, 0};
    }
    std::uint32_t error = 0;
    std::unique_ptr<detail::StreamConnector> connector =
        detail::make_winhttp_stream_connector(config, error);
    if (!connector) {
        return StartupError{StartupErrorKind::SESSION_FAILED, error};
    }
    std::unique_ptr<RandomSource> random = make_system_random_source();
    if (!random) {
        return StartupError{StartupErrorKind::OUT_OF_MEMORY, 0};
    }
    std::unique_ptr<WinDhanFeedTransport> transport =
        create_with(config, std::move(vocabulary), std::move(credentials), std::move(connector),
                    std::move(random), sink);
    if (!transport) {
        return StartupError{StartupErrorKind::OUT_OF_MEMORY, 0};
    }
    return transport;
}

std::unique_ptr<WinDhanFeedTransport>
WinDhanFeedTransport::create_with(const StreamConfig& config, DhanVocabulary vocabulary,
                                  Credentials credentials,
                                  std::unique_ptr<detail::StreamConnector> connector,
                                  std::unique_ptr<RandomSource> random,
                                  TelemetrySink* sink) noexcept
{
    if (!connector || !random || credentials.client_id.empty() ||
        credentials.access_token.empty()) {
        return nullptr;
    }
    try {
        auto impl = std::make_unique<Impl>(config, std::move(vocabulary), std::move(credentials),
                                           sink, std::move(connector), std::move(random));
        return std::unique_ptr<WinDhanFeedTransport>{new WinDhanFeedTransport{std::move(impl)}};
    } catch (...) {
        return nullptr;
    }
}

std::optional<SecretString> WinDhanFeedTransport::compose_target() const noexcept
{
    try {
        const std::string_view client = CredentialAccess::view(impl_->credentials.client_id);
        const std::string_view token = CredentialAccess::view(impl_->credentials.access_token);
        const DhanVocabulary& v = impl_->protocol.vocabulary();
        const Endpoint& uri = impl_->config.uri;
        // Reserved up front: the buffer is never reallocated with a secret in it.
        SecretString target{uri.path_and_query.size() + 8 +
                            3 * (v.auth_token_parameter.size() + v.auth_client_parameter.size() +
                                 client.size() + token.size())};
        std::string& t = target.buffer();
        t.append(uri.path_and_query);
        append_query_parameter(t, v.auth_token_parameter, token);
        append_query_parameter(t, v.auth_client_parameter, client);
        return target;
    } catch (...) {
        return std::nullopt;
    }
}

DhanFeedOpenStatus WinDhanFeedTransport::open(const DhanFeedSubscription& subscription) noexcept
{
    // Every check here runs before anything leaves the process.
    if (impl_->config.uri.scheme != Scheme::WSS || impl_->supervisor->running() ||
        !impl_->protocol.configure(subscription)) {
        return DhanFeedOpenStatus::NOT_STARTED;
    }
    std::optional<SecretString> target = compose_target();
    if (!target || !impl_->supervisor->start(std::move(*target))) {
        return DhanFeedOpenStatus::NOT_STARTED;
    }
    return DhanFeedOpenStatus::STARTED;
}

DhanFeedOpenStatus
WinDhanFeedTransport::open_many(std::span<const DhanFeedSubscription> subscriptions) noexcept
{
    if (impl_->config.uri.scheme != Scheme::WSS || impl_->supervisor->running() ||
        !impl_->protocol.configure(subscriptions)) {
        return DhanFeedOpenStatus::NOT_STARTED;
    }
    std::optional<SecretString> target = compose_target();
    if (!target || !impl_->supervisor->start(std::move(*target))) {
        return DhanFeedOpenStatus::NOT_STARTED;
    }
    return DhanFeedOpenStatus::STARTED;
}

std::optional<DhanFeedFrame> WinDhanFeedTransport::poll() noexcept
{
    return impl_->queue.pop();
}

void WinDhanFeedTransport::close() noexcept
{
    impl_->supervisor->stop();
}

std::variant<WinDhanFeedTransport::Credentials, CredentialLoadError>
take_dhan_credentials_from_environment() noexcept
{
    auto client = take_environment_credential(dhan_client_id_variable);
    auto token = take_environment_credential(dhan_access_token_variable);
    if (auto* e = std::get_if<CredentialLoadError>(&client)) {
        return *e;
    }
    if (auto* e = std::get_if<CredentialLoadError>(&token)) {
        return *e;
    }
    return WinDhanFeedTransport::Credentials{std::get<Credential>(std::move(client)),
                                             std::get<Credential>(std::move(token))};
}

}  // namespace live_transport
