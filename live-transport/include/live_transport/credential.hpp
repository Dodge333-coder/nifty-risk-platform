#pragma once

// Credentials as opaque, move-only values (ADR-0005 H9; ADR-0004 E5).
//
// The core's adapters::OpaqueValue is copyable and readable only by the
// core's XtsRestTranslator, so a transport that authenticates a connection
// itself (the DhanHQ feed, ADR-0004 E2-A1) cannot use it without working
// around it (ADR-0005 H3 forbids that). This type keeps the same rules and
// adds what H9 asks for: move-only, no formatting or stream operator, no
// comparison, never placed in error text, storage wiped on destruction and
// when moved from. Only the transports read it, through CredentialAccess.
//
// take_environment_credential() reads a variable once from the process
// environment and removes it, from both the Win32 environment block and the
// C runtime's copy, whether or not the value is valid. Reading a real
// credential is a Human-only action (ADR-0001 section 7); tests use synthetic
// variable names and values only.
//
// Nothing here throws.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

namespace live_transport {

// Overwrites every byte of the string's buffer, up to its capacity, then
// empties it. The buffer is kept, so no unwiped copy is released.
void secure_wipe(std::string& s) noexcept;
void secure_wipe(std::wstring& s) noexcept;

class Credential {
  public:
    static constexpr std::size_t max_size = 4096;

    // 1..max_size printable, non-space ASCII characters (0x21-0x7E). The
    // argument is wiped in every case.
    static std::optional<Credential> create(std::string value) noexcept;

    Credential(const Credential&) = delete;
    Credential& operator=(const Credential&) = delete;
    Credential(Credential&& other) noexcept;
    Credential& operator=(Credential&& other) noexcept;
    ~Credential();

    [[nodiscard]] std::size_t size() const noexcept { return value_.size(); }
    [[nodiscard]] bool empty() const noexcept { return value_.empty(); }

  private:
    explicit Credential(std::string value) noexcept;

    friend class CredentialAccess;

    std::string value_;
};

// Read access for the transport implementations only.
class CredentialAccess {
  private:
    static std::string_view view(const Credential& c) noexcept { return c.value_; }

    friend class WinDhanFeedTransport;
    friend class HandshakeDrill;       // Session body and token header (LIVE-TR-002).
    friend class CanaryDrill;          // Token header (LIVE-TR-004).
    friend class StrategyDrill;        // Token header (LIVE-TR-005).
    friend class RiskDashboard;        // Token header (LIVE-TR-007).
    friend class XtsMdFeed;            // Token header and stream parameters (LIVE-TR-008).
    friend class IronCondorRun;        // Token header (LIVE-TR-009).
    friend class TrendingFlyRun;       // Token header (Strategy 2/3, 2026-10-07).
    friend class VolCaptureRun;        // Token header (Strategy 4/5, 2026-10-07).
    friend class XtsGateway;           // Token header (session gateway, 2026-10-07).
    friend class LongProbeRun;         // Token header (gateway test probe, 2026-10-07).
    friend class ItmScalpExecutor;     // Token header (V6 ITM scalp, LIVE-TR-020).
    friend struct CredentialTestPeer;  // Defined in the offline tests only.
};

// A composed string that carries a secret (for example a request target with
// an access token in its query). Move-only and wiped like a Credential, but
// readable, because the transport must hand it to the network stack.
class SecretString {
  public:
    SecretString() = default;
    explicit SecretString(std::size_t reserve);
    SecretString(const SecretString&) = delete;
    SecretString& operator=(const SecretString&) = delete;
    SecretString(SecretString&& other) noexcept;
    SecretString& operator=(SecretString&& other) noexcept;
    ~SecretString();

    // Mutable access for composition. Callers reserve enough capacity first,
    // so the buffer is never reallocated with a secret in it.
    std::string& buffer() noexcept { return value_; }
    [[nodiscard]] std::string_view view() const noexcept { return value_; }

  private:
    std::string value_;
};

enum class CredentialLoadError : std::uint8_t {
    MISSING = 0,
    INVALID = 1,  // Present but not a valid credential (removed anyway).
    ENVIRONMENT_ERROR = 2,
};

std::string_view to_string(CredentialLoadError v) noexcept;

// Reads `variable` from the process environment, removes it, and returns it
// as a Credential. The name is not secret; the value never leaves the result.
std::variant<Credential, CredentialLoadError>
take_environment_credential(std::string_view variable) noexcept;

// True if `variable` is present in the Win32 environment block or in the C
// runtime's copy of the environment.
bool environment_has(std::string_view variable) noexcept;

}  // namespace live_transport
