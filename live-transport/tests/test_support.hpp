#pragma once

// Minimal check helpers shared by the offline harness tests.

#include <live_transport/transport_config.hpp>

#include <cstdio>
#include <string>
#include <string_view>

namespace lt_test {

inline int& failures()
{
    static int value = 0;
    return value;
}

inline int& checks()
{
    static int value = 0;
    return value;
}

inline void check(bool ok, std::string_view what)
{
    ++checks();
    if (!ok) {
        ++failures();
        std::printf("FAIL: %.*s\n", static_cast<int>(what.size()), what.data());
    }
}

inline int finish(std::string_view suite)
{
    std::printf("%.*s: %d checks, %d failures\n", static_cast<int>(suite.size()), suite.data(),
                checks(), failures());
    return failures() == 0 ? 0 : 1;
}

// Every limit at its recommended value (spec section 6.2).
inline void set_recommended_limits(live_transport::MapConfigSource& source)
{
    for (const live_transport::LimitSpec& spec : live_transport::limit_specs) {
        source.set(std::string{spec.key}, std::to_string(spec.recommended));
    }
}

inline live_transport::MapConfigSource valid_rest_source()
{
    live_transport::MapConfigSource source;
    set_recommended_limits(source);
    source.set(std::string{live_transport::key_rest_base_uri}, "https://api.example.com/v1");
    return source;
}

inline live_transport::MapConfigSource valid_stream_source(std::string_view key)
{
    live_transport::MapConfigSource source;
    set_recommended_limits(source);
    source.set(std::string{key}, "wss://stream.example.net/feed?v=4");
    return source;
}

// Synthetic DhanHQ feed vocabulary: none of these names or codes is the
// venue's (they are injected at run time in production).
inline live_transport::MapConfigSource synthetic_dhan_source()
{
    using namespace live_transport;
    MapConfigSource source;
    source.set(std::string{key_dhan_auth_token_parameter}, "tk");
    source.set(std::string{key_dhan_auth_client_parameter}, "cid");
    source.set(std::string{key_dhan_code_ticker}, "11");
    source.set(std::string{key_dhan_code_quote}, "12");
    source.set(std::string{key_dhan_code_full}, "13");
    source.set(std::string{key_dhan_field_request_code}, "rc");
    source.set(std::string{key_dhan_field_instrument_count}, "n");
    source.set(std::string{key_dhan_field_instrument_list}, "list");
    source.set(std::string{key_dhan_field_exchange_segment}, "seg");
    source.set(std::string{key_dhan_field_security_id}, "sid");
    source.set(std::string{key_dhan_security_id_format}, "string");
    source.set(std::string{key_dhan_batch_max}, "2");
    source.set(std::string{key_dhan_segments}, "1:SEG_A,2:SEG_B");
    return source;
}

}  // namespace lt_test
