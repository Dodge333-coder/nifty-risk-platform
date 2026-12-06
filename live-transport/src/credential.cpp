#include <live_transport/credential.hpp>

#include <windows.h>

#include <cstdlib>

namespace live_transport {

namespace {

template <typename String> void wipe_buffer(String& s) noexcept
{
    // resize() up to the capacity never reallocates; it makes the whole
    // buffer addressable, so bytes left behind by an earlier move or shorter
    // value are overwritten too.
    s.resize(s.capacity());
    using Char = typename String::value_type;
    volatile Char* p = s.data();
    for (std::size_t i = 0; i < s.size(); ++i) {
        p[i] = Char{};
    }
    s.clear();
}

bool valid_variable_name(std::string_view name) noexcept
{
    if (name.empty() || name.size() > 128) {
        return false;
    }
    for (const char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                        c == '_';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool remove_variable(const std::string& name) noexcept
{
    // _putenv_s with an empty value removes the variable from the C runtime's
    // environment and from the Win32 environment block.
    const bool crt = _putenv_s(name.c_str(), "") == 0;
    const bool win32 = SetEnvironmentVariableA(name.c_str(), nullptr) != 0 ||
                       GetLastError() == ERROR_ENVVAR_NOT_FOUND;
    return crt && win32;
}

}  // namespace

void secure_wipe(std::string& s) noexcept
{
    wipe_buffer(s);
}

void secure_wipe(std::wstring& s) noexcept
{
    wipe_buffer(s);
}

std::optional<Credential> Credential::create(std::string value) noexcept
{
    bool valid = !value.empty() && value.size() <= max_size;
    for (const char c : value) {
        valid = valid && c >= '!' && c <= '~';
    }
    if (!valid) {
        secure_wipe(value);
        return std::nullopt;
    }
    return Credential{std::move(value)};
}

Credential::Credential(std::string value) noexcept : value_{std::move(value)}
{
    secure_wipe(value);
}

Credential::Credential(Credential&& other) noexcept : value_{std::move(other.value_)}
{
    secure_wipe(other.value_);
}

Credential& Credential::operator=(Credential&& other) noexcept
{
    if (this != &other) {
        secure_wipe(value_);
        value_ = std::move(other.value_);
        secure_wipe(other.value_);
    }
    return *this;
}

Credential::~Credential()
{
    secure_wipe(value_);
}

SecretString::SecretString(std::size_t reserve)
{
    value_.reserve(reserve);
}

SecretString::SecretString(SecretString&& other) noexcept : value_{std::move(other.value_)}
{
    secure_wipe(other.value_);
}

SecretString& SecretString::operator=(SecretString&& other) noexcept
{
    if (this != &other) {
        secure_wipe(value_);
        value_ = std::move(other.value_);
        secure_wipe(other.value_);
    }
    return *this;
}

SecretString::~SecretString()
{
    secure_wipe(value_);
}

std::string_view to_string(CredentialLoadError v) noexcept
{
    switch (v) {
    case CredentialLoadError::MISSING:
        return "MISSING";
    case CredentialLoadError::INVALID:
        return "INVALID";
    case CredentialLoadError::ENVIRONMENT_ERROR:
        return "ENVIRONMENT_ERROR";
    }
    return "INVALID_VALUE";
}

std::variant<Credential, CredentialLoadError>
take_environment_credential(std::string_view variable) noexcept
{
    try {
        if (!valid_variable_name(variable)) {
            return CredentialLoadError::ENVIRONMENT_ERROR;
        }
        const std::string name{variable};
        const DWORD needed = GetEnvironmentVariableA(name.c_str(), nullptr, 0);
        if (needed == 0) {
            // Absent from the Win32 block; make sure the C runtime copy is
            // gone too before reporting it missing.
            remove_variable(name);
            return CredentialLoadError::MISSING;
        }
        std::string value;
        value.reserve(needed);
        value.resize(needed);
        const DWORD written = GetEnvironmentVariableA(name.c_str(), value.data(), needed);
        const bool removed = remove_variable(name);
        if (written == 0 || written >= needed) {
            secure_wipe(value);
            return CredentialLoadError::ENVIRONMENT_ERROR;
        }
        value.resize(written);
        if (!removed) {
            secure_wipe(value);
            return CredentialLoadError::ENVIRONMENT_ERROR;
        }
        std::optional<Credential> credential = Credential::create(std::move(value));
        secure_wipe(value);
        if (!credential) {
            return CredentialLoadError::INVALID;
        }
        return std::move(*credential);
    } catch (...) {
        return CredentialLoadError::ENVIRONMENT_ERROR;
    }
}

bool environment_has(std::string_view variable) noexcept
{
    try {
        if (!valid_variable_name(variable)) {
            return false;
        }
        const std::string name{variable};
        if (GetEnvironmentVariableA(name.c_str(), nullptr, 0) != 0) {
            return true;
        }
        std::size_t length = 0;
        return getenv_s(&length, nullptr, 0, name.c_str()) == 0 && length != 0;
    } catch (...) {
        return true;  // Fail closed: report it as still present.
    }
}

}  // namespace live_transport
