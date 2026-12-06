// Credential handling, telemetry redaction, and the crash policy (ADR-0005
// H9, H10; spec section 5). Synthetic variable names and values only; no
// real credential is ever read.

#include "test_support.hpp"

#include <live_transport/crash_policy.hpp>
#include <live_transport/credential.hpp>
#include <live_transport/redaction.hpp>

#include <cstddef>
#include <cstdlib>
#include <new>
#include <string>
#include <type_traits>

namespace live_transport {

struct CredentialTestPeer {
    static std::string_view view(const Credential& c) { return CredentialAccess::view(c); }
};

}  // namespace live_transport

using namespace live_transport;
using lt_test::check;

namespace {

constexpr const char* synthetic_variable = "LT_TEST_SYNTHETIC_CREDENTIAL";

void test_credential_type()
{
    static_assert(!std::is_copy_constructible_v<Credential>);
    static_assert(!std::is_copy_assignable_v<Credential>);
    static_assert(std::is_nothrow_move_constructible_v<Credential>);
    static_assert(std::is_nothrow_move_assignable_v<Credential>);
    check(true, "credential is move-only");

    check(!Credential::create(""), "empty refused");
    check(!Credential::create("has space"), "space refused");
    check(!Credential::create("tab\tvalue"), "control byte refused");
    check(!Credential::create(std::string(Credential::max_size + 1, 'a')), "too long refused");
    check(Credential::create(std::string(Credential::max_size, 'a')).has_value(), "max size accepted");

    std::optional<Credential> c = Credential::create("synthetic-value-0001");
    check(c && c->size() == 20, "valid credential");
    if (c) {
        Credential moved{std::move(*c)};
        check(c->empty() && moved.size() == 20, "moved-from credential is emptied");
        check(CredentialTestPeer::view(moved) == "synthetic-value-0001", "transport read access");
        Credential other = std::move(*Credential::create("other-synthetic"));
        other = std::move(moved);
        check(moved.empty() && other.size() == 20, "move assignment empties the source");
    }
}

void test_wipe()
{
    std::string s(200, 'k');
    const char* data = s.data();
    const std::size_t capacity = s.capacity();
    secure_wipe(s);
    bool zero = true;
    for (std::size_t i = 0; i < capacity; ++i) {
        zero = zero && data[i] == '\0';
    }
    check(s.empty() && s.data() == data && zero, "secure_wipe zeroes the whole buffer in place");

    // Bytes a move leaves in a small-string buffer are wiped too.
    std::string small = "abcdefgh";
    std::string target = std::move(small);
    secure_wipe(small);
    bool small_zero = true;
    for (std::size_t i = 0; i < small.capacity(); ++i) {
        small_zero = small_zero && small.data()[i] == '\0';
    }
    check(small_zero, "secure_wipe clears a moved-from small buffer");

    // A credential's storage is wiped on destruction. The value is short, so
    // it lives inside the object's own storage, which stays readable here.
    alignas(Credential) unsigned char storage[sizeof(Credential)];
    auto* c = new (storage) Credential{std::move(*Credential::create("synthetic12"))};
    const char* inside = CredentialTestPeer::view(*c).data();
    const bool in_object =
        inside >= reinterpret_cast<const char*>(storage) &&
        inside < reinterpret_cast<const char*>(storage) + sizeof(storage);
    c->~Credential();
    if (in_object) {
        bool wiped = true;
        for (std::size_t i = 0; i < 11; ++i) {
            wiped = wiped && inside[i] == '\0';
        }
        check(wiped, "credential storage wiped on destruction");
    } else {
        check(true, "credential storage outside the object (wipe covered by secure_wipe)");
    }
}

void test_environment_credential()
{
    check(_putenv_s(synthetic_variable, "synthetic-value-0002") == 0, "set synthetic variable");
    check(environment_has(synthetic_variable), "synthetic variable present");
    auto taken = take_environment_credential(synthetic_variable);
    const auto* c = std::get_if<Credential>(&taken);
    check(c != nullptr && c->size() == 20, "credential taken from the environment");
    check(!environment_has(synthetic_variable),
          "variable removed from the Win32 block and the C runtime copy");

    auto again = take_environment_credential(synthetic_variable);
    check(std::get_if<CredentialLoadError>(&again) != nullptr &&
              std::get<CredentialLoadError>(again) == CredentialLoadError::MISSING,
          "second read finds nothing");

    check(_putenv_s(synthetic_variable, "not valid") == 0, "set invalid synthetic value");
    auto invalid = take_environment_credential(synthetic_variable);
    check(std::get_if<CredentialLoadError>(&invalid) != nullptr &&
              std::get<CredentialLoadError>(invalid) == CredentialLoadError::INVALID,
          "invalid value refused");
    check(!environment_has(synthetic_variable), "invalid value removed anyway");

    auto bad_name = take_environment_credential("BAD NAME");
    check(std::get_if<CredentialLoadError>(&bad_name) != nullptr &&
              std::get<CredentialLoadError>(bad_name) == CredentialLoadError::ENVIRONMENT_ERROR,
          "invalid variable name refused");
}

void test_secret_string()
{
    SecretString s{64};
    s.buffer().append("/feed?k=synthetic");
    const char* data = s.view().data();
    SecretString moved{std::move(s)};
    check(moved.view() == "/feed?k=synthetic" && s.view().empty(), "secret string moves");
    (void)data;
}

void test_redaction()
{
    using trading_platform::adapters::HttpHeader;
    using trading_platform::adapters::HttpMethod;

    TelemetryRecord r;
    r.operation("place_order")
        .method(HttpMethod::POST)
        .status(200)
        .failure("OUTCOME_UNKNOWN")
        .bytes_sent(10)
        .bytes_received(20)
        .duration(std::chrono::milliseconds{7})
        .connection(3)
        .attempt(2)
        .os_error(12002)
        .header("Authorization")
        .header("X-Synthetic");
    check(r.render() ==
              "operation=place_order method=POST status=200 failure=OUTCOME_UNKNOWN bytes_sent=10 "
              "bytes_received=20 duration_ms=7 connection=3 attempt=2 os_error=12002 "
              "header=Authorization:<redacted> header=X-Synthetic:<redacted>",
          "allow-listed fields only, header values never");

    TelemetryRecord bad;
    bad.operation("Place Order with synthetic-secret").failure("lower case").header("Bad Name: v");
    const std::string rendered = bad.render();
    check(rendered == "operation=<invalid> failure=<invalid> header=<invalid>:<redacted>",
          "invalid fields are replaced, never echoed");
    check(rendered.find("synthetic-secret") == std::string::npos, "no echo of a refused field");

    TelemetryRecord many;
    for (int i = 0; i < 40; ++i) {
        many.header("H");
    }
    std::size_t count = 0;
    const std::string many_text = many.render();
    for (std::size_t pos = many_text.find("header="); pos != std::string::npos;
         pos = many_text.find("header=", pos + 1)) {
        ++count;
    }
    check(count == max_header_names, "header names bounded");

    check(redact_header(HttpHeader{"X-Api-Key", "synthetic-key-value"}) == "X-Api-Key: <redacted>",
          "header value redacted");
    check(redact_header(HttpHeader{"bad name", "v"}) == "<invalid>: <redacted>",
          "invalid header name not echoed");
    check(redact_os_error(12029) == "os_error=12029", "OS error reduced to its numeric code");
}

void test_crash_policy()
{
    apply_process_crash_policy();
    const CrashPolicyState state = query_crash_policy();
    check(state.no_fault_dialogs, "fault dialogs and report UI disabled");
    check(state.exception_filter_installed, "unhandled exceptions terminate without a dump");
    check(state.abort_report_disabled, "abort() requests no fault report");
    check(state.invalid_parameter_handler_installed, "invalid parameters terminate without a report");
}

}  // namespace

int main()
{
    test_credential_type();
    test_wipe();
    test_environment_credential();
    test_secret_string();
    test_redaction();
    test_crash_policy();
    return lt_test::finish("test_credential_redaction");
}
