// Self-contained offline smoke test (TPLAT-004). No external test framework.
//
// Checks are runtime code that executes in every build mode; they do not use
// assert() and are unaffected by NDEBUG (ADR-0002 decision 7).

#include <trading_platform/version.hpp>

#include <cstdint>
#include <cstdio>
#include <limits>
#include <string_view>

namespace {

int g_failures = 0;
int g_checks = 0;

void check(bool condition, std::string_view description)
{
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %.*s\n", static_cast<int>(description.size()),
                     description.data());
    }
}

// Appends the decimal digits of a non-negative value to buf; returns new length.
constexpr std::size_t append_decimal(char* buf, std::size_t len, int value)
{
    char digits[16]{};
    std::size_t count = 0;
    do {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value > 0 && count < sizeof(digits));
    while (count > 0) {
        buf[len++] = digits[--count];
    }
    return len;
}

// True when version_string equals "<major>.<minor>.<patch>".
constexpr bool version_string_matches_components()
{
    namespace v = trading_platform::version;
    char buf[64]{};
    std::size_t len = 0;
    len = append_decimal(buf, len, v::major);
    buf[len++] = '.';
    len = append_decimal(buf, len, v::minor);
    buf[len++] = '.';
    len = append_decimal(buf, len, v::patch);
    return std::string_view(buf, len) == v::version_string;
}

// Overflow-checked addition; reports failure instead of wrapping.
constexpr bool checked_add(std::int64_t a, std::int64_t b, std::int64_t& out)
{
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    if ((b > 0 && a > max - b) || (b < 0 && a < min - b)) {
        return false;
    }
    out = a + b;
    return true;
}

}  // namespace

static_assert(version_string_matches_components(), "version_string must equal major.minor.patch");
static_assert(trading_platform::version::cxx_standard_baseline == 202002L,
              "C++20 is the ratified baseline");

int main()
{
    namespace v = trading_platform::version;

    check(v::project_name == "TradingPlatform", "project name");
    check(v::major == 0 && v::minor == 1 && v::patch == 0, "version components");
    check(version_string_matches_components(), "version string matches components");

    check(2 + 2 == 4, "basic arithmetic");

    std::int64_t sum = 0;
    check(checked_add(40, 2, sum) && sum == 42, "checked_add in range");
    check(!checked_add(std::numeric_limits<std::int64_t>::max(), 1, sum),
          "checked_add rejects positive overflow");
    check(!checked_add(std::numeric_limits<std::int64_t>::min(), -1, sum),
          "checked_add rejects negative overflow");

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("smoke_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");

    return g_failures == 0 ? 0 : 1;
}
