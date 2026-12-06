// Unit tests for the Clock port, ManualClock, TimeReliabilityMonitor, and the
// SystemClock adapter (TPLAT-011). Self-contained and offline; no external
// test framework.
//
// Usage: clock_test <repository include directory>
// The include directory is used to scan the domain headers for ambient time
// calls. Checks are runtime code and are unaffected by NDEBUG (ADR-0002
// decision 7).

#include <trading_platform/adapters/system_clock.hpp>
#include <trading_platform/domain/clock.hpp>
#include <trading_platform/domain/primitives.hpp>

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace d = trading_platform::domain;
namespace a = trading_platform::adapters;

namespace {

// ---------------------------------------------------------------------------
// Compile-time properties
// ---------------------------------------------------------------------------

// The port is abstract and cannot be copied or moved through the base.
static_assert(std::is_abstract_v<d::Clock>);
static_assert(std::has_virtual_destructor_v<d::Clock>);
static_assert(!std::is_copy_constructible_v<d::Clock>);
static_assert(!std::is_move_constructible_v<d::Clock>);
static_assert(
    std::is_nothrow_invocable_r_v<d::Timestamp, decltype(&d::Clock::now), const d::Clock&>);

// ManualClock has no default (ambient) start time and no float construction.
static_assert(std::is_base_of_v<d::Clock, d::ManualClock>);
static_assert(std::is_final_v<d::ManualClock>);
static_assert(!std::is_default_constructible_v<d::ManualClock>);
static_assert(!std::is_constructible_v<d::ManualClock, std::int64_t>);
static_assert(!std::is_constructible_v<d::ManualClock, double>);
static_assert(!std::is_convertible_v<d::Timestamp, d::ManualClock>);
static_assert(
    std::is_same_v<decltype(std::declval<d::ManualClock&>().advance(d::Duration{1})), bool>);

// The monitor is created only through its validating factory.
static_assert(!std::is_default_constructible_v<d::TimeReliabilityMonitor>);
static_assert(!std::is_constructible_v<d::TimeReliabilityMonitor, d::Duration>);

// SystemClock implements the port but is not part of the domain namespace.
static_assert(std::is_base_of_v<d::Clock, a::SystemClock>);
static_assert(std::is_final_v<a::SystemClock>);

// ManualClock and the monitor are usable at compile time (fully deterministic).
constexpr bool compile_time_scenario()
{
    d::ManualClock clock{d::Timestamp{100}};
    if (!clock.advance(d::Duration{50}) || clock.peek() != d::Timestamp{150}) {
        return false;
    }
    auto monitor = d::TimeReliabilityMonitor::create(d::Duration{100});
    if (!monitor || monitor->observe(clock.peek()) != d::TimeHealth::RELIABLE) {
        return false;
    }
    clock.set_time(d::Timestamp{149});
    return monitor->observe(clock.peek()) == d::TimeHealth::BACKWARD_JUMP &&
           monitor->rejection() == d::RejectionCode::RMS_TIME_UNRELIABLE;
}
static_assert(compile_time_scenario());

// ---------------------------------------------------------------------------
// Runtime harness
// ---------------------------------------------------------------------------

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

constexpr std::int64_t i64_max = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t i64_min = std::numeric_limits<std::int64_t>::min();

// 2026-01-01T00:00:00Z in nanoseconds; an arbitrary fixed start for fakes.
constexpr d::Timestamp t0{1'767'225'600'000'000'000};

d::TimeReliabilityMonitor monitor(std::int64_t max_forward_jump_ns)
{
    auto m = d::TimeReliabilityMonitor::create(d::Duration{max_forward_jump_ns});
    check(m.has_value(), "test monitor limit is valid");
    return m.value_or(*d::TimeReliabilityMonitor::create(d::Duration{1}));
}

// Reads the clock through the port, as injected domain code would.
d::Timestamp read_via_port(const d::Clock& clock) { return clock.now(); }

// ---------------------------------------------------------------------------
// ManualClock
// ---------------------------------------------------------------------------

void test_manual_clock_determinism()
{
    // Independent instances with the same start and the same operations give
    // identical readings.
    d::ManualClock a1{t0};
    d::ManualClock a2{t0};
    check(a1.now() == t0 && a2.now() == t0, "manual clock starts at the given time");
    check(read_via_port(a1) == read_via_port(a2), "identical instances read identically");
    check(a1.now() == a1.now(), "reading does not move a manual clock");

    const std::array<std::int64_t, 5> steps{1, 0, 1'000, 999'999'999, 7};
    std::vector<std::int64_t> trace1;
    std::vector<std::int64_t> trace2;
    std::int64_t total = 0;
    for (const std::int64_t step : steps) {
        total += step;
        check(a1.advance(d::Duration{step}), "advance by a valid step");
        check(a2.advance(d::Duration{step}), "advance by a valid step (second instance)");
        trace1.push_back(read_via_port(a1).nanoseconds_since_epoch());
        trace2.push_back(read_via_port(a2).nanoseconds_since_epoch());
    }
    check(trace1 == trace2, "identical operation sequences give identical traces");
    check(total == 1'000'001'007, "step total");
    check(a1.now() == d::Timestamp{t0.nanoseconds_since_epoch() + total},
          "advance moves by the exact sum of steps");

    // Auto-stepping clocks are deterministic too.
    auto s1 = d::ManualClock::with_auto_step(t0, d::Duration{10});
    auto s2 = d::ManualClock::with_auto_step(t0, d::Duration{10});
    check(s1.has_value() && s2.has_value(), "auto-step clocks created");
    if (s1 && s2) {
        bool same = true;
        for (int i = 0; i < 100; ++i) {
            same = same && read_via_port(*s1) == read_via_port(*s2);
        }
        check(same, "auto-step clocks produce identical sequences");
    }
}

void test_manual_clock_advance_and_overflow()
{
    d::ManualClock clock{t0};
    check(clock.advance(d::Duration{0}), "advance by zero is allowed");
    check(clock.now() == t0, "advance by zero leaves the time unchanged");
    check(clock.advance(d::Duration{1}), "advance by one nanosecond");
    check(clock.now() == d::Timestamp{t0.nanoseconds_since_epoch() + 1}, "advanced by one");

    check(!clock.advance(d::Duration{-1}), "advance rejects a negative delta");
    check(clock.now() == d::Timestamp{t0.nanoseconds_since_epoch() + 1},
          "rejected negative advance leaves the time unchanged");

    d::ManualClock top{d::Timestamp{i64_max - 5}};
    check(top.advance(d::Duration{5}), "advance to exactly INT64_MAX");
    check(top.now() == d::Timestamp{i64_max}, "clock at INT64_MAX");
    check(!top.advance(d::Duration{1}), "advance past INT64_MAX is rejected");
    check(top.now() == d::Timestamp{i64_max}, "overflow leaves the time unchanged");

    d::ManualClock mid{d::Timestamp{0}};
    check(!mid.advance(d::Duration{-i64_max}), "large negative advance rejected");
    check(mid.advance(d::Duration{i64_max}), "advance by INT64_MAX from zero");
    check(!mid.advance(d::Duration{i64_max}), "second INT64_MAX advance overflows");
    check(mid.now() == d::Timestamp{i64_max}, "time unchanged after overflow");

    d::ManualClock low{d::Timestamp{i64_min}};
    check(low.advance(d::Duration{i64_max}), "advance from INT64_MIN");
    check(low.now() == d::Timestamp{-1}, "INT64_MIN + INT64_MAX == -1");

    // set_time moves anywhere, including backward.
    clock.set_time(d::Timestamp{5});
    check(clock.now() == d::Timestamp{5}, "set_time moves backward");
    clock.set_time(d::Timestamp{i64_max});
    check(clock.now() == d::Timestamp{i64_max}, "set_time moves to INT64_MAX");
}

void test_manual_clock_auto_step()
{
    check(!d::ManualClock::with_auto_step(t0, d::Duration{0}).has_value(),
          "zero auto-step rejected");
    check(!d::ManualClock::with_auto_step(t0, d::Duration{-1}).has_value(),
          "negative auto-step rejected");

    auto clock = d::ManualClock::with_auto_step(t0, d::Duration{1'000});
    check(clock.has_value(), "positive auto-step accepted");
    if (!clock) {
        return;
    }
    check(clock->auto_step() == d::Duration{1'000}, "auto-step recorded");
    check(clock->peek() == t0, "peek does not step");
    check(clock->peek() == t0, "peek is repeatable");
    check(read_via_port(*clock) == t0, "first reading is the start");
    check(read_via_port(*clock) == d::Timestamp{t0.nanoseconds_since_epoch() + 1'000},
          "second reading is one step later");
    check(clock->peek() == d::Timestamp{t0.nanoseconds_since_epoch() + 2'000},
          "clock stands one step ahead after two reads");
    check(clock->advance(d::Duration{5}), "manual advance on an auto-step clock");
    check(read_via_port(*clock) == d::Timestamp{t0.nanoseconds_since_epoch() + 2'005},
          "manual advance combines with auto-step");
    check(!d::ManualClock{t0}.auto_step().has_value(), "plain manual clock has no auto-step");

    // Near the end of the range the clock stops instead of overflowing.
    auto edge = d::ManualClock::with_auto_step(d::Timestamp{i64_max - 15}, d::Duration{10});
    check(edge.has_value(), "edge auto-step clock created");
    if (!edge) {
        return;
    }
    check(edge->now() == d::Timestamp{i64_max - 15}, "edge first reading");
    check(!edge->auto_step_exhausted(), "not exhausted after one step");
    check(edge->now() == d::Timestamp{i64_max - 5}, "edge second reading");
    check(edge->auto_step_exhausted(), "exhausted when the next step would overflow");
    check(edge->now() == d::Timestamp{i64_max - 5}, "exhausted clock holds its time");
    check(edge->now() == d::Timestamp{i64_max - 5}, "exhausted clock stays put");
}

// ---------------------------------------------------------------------------
// TimeReliabilityMonitor
// ---------------------------------------------------------------------------

void test_monitor_creation_and_initial_state()
{
    check(!d::TimeReliabilityMonitor::create(d::Duration{0}).has_value(), "zero limit rejected");
    check(!d::TimeReliabilityMonitor::create(d::Duration{-1}).has_value(),
          "negative limit rejected");
    check(!d::TimeReliabilityMonitor::create(d::Duration{i64_min}).has_value(),
          "INT64_MIN limit rejected");

    const auto m = monitor(1'000);
    check(m.max_forward_jump() == d::Duration{1'000}, "limit recorded");
    check(m.status() == d::TimeHealth::NO_OBSERVATION, "starts with no observation");
    check(!m.is_reliable(), "unreliable before the first reading (fail closed)");
    check(m.rejection() == d::RejectionCode::RMS_TIME_UNRELIABLE,
          "no observation maps to RMS_TIME_UNRELIABLE");
    check(!m.last_good().has_value() && !m.anomalous_reading().has_value(), "no evidence yet");
}

void test_monitor_normal_progression()
{
    auto m = monitor(1'000);
    d::ManualClock clock{t0};
    check(m.observe(clock) == d::TimeHealth::RELIABLE, "first reading establishes reliability");
    check(m.is_reliable() && !m.rejection().has_value(), "reliable monitor has no rejection");
    check(m.observe(clock) == d::TimeHealth::RELIABLE, "equal reading is allowed");
    check(clock.advance(d::Duration{1'000}), "advance by exactly the limit");
    check(m.observe(clock) == d::TimeHealth::RELIABLE, "jump equal to the limit is allowed");
    for (int i = 0; i < 1'000; ++i) {
        (void)clock.advance(d::Duration{999});
        m.observe(clock);
    }
    check(m.is_reliable(), "steady progression stays reliable");
    check(m.last_good() == clock.now(), "last good reading tracked");
    check(!m.anomalous_reading().has_value(), "no anomaly recorded");

    // Negative timestamps (before 1970) are valid readings.
    auto early = monitor(10);
    check(early.observe(d::Timestamp{-100}) == d::TimeHealth::RELIABLE, "negative first reading");
    check(early.observe(d::Timestamp{-95}) == d::TimeHealth::RELIABLE, "negative progression");
}

void test_monitor_backward_jump()
{
    auto m = monitor(1'000'000);
    d::ManualClock clock{t0};
    check(m.observe(clock) == d::TimeHealth::RELIABLE, "baseline reading");
    clock.set_time(d::Timestamp{t0.nanoseconds_since_epoch() - 1});
    check(m.observe(clock) == d::TimeHealth::BACKWARD_JUMP, "one-nanosecond backward jump found");
    check(!m.is_reliable(), "backward jump makes time unreliable");
    check(m.rejection() == d::RejectionCode::RMS_TIME_UNRELIABLE,
          "backward jump raises RMS_TIME_UNRELIABLE");
    check(m.last_good() == t0, "last good reading kept as evidence");
    check(m.anomalous_reading() == d::Timestamp{t0.nanoseconds_since_epoch() - 1},
          "anomalous reading kept as evidence");

    // Latched: returning to normal time does not clear the anomaly.
    clock.set_time(t0);
    check(clock.advance(d::Duration{10}), "clock moves forward again");
    check(m.observe(clock) == d::TimeHealth::BACKWARD_JUMP, "anomaly is latched");
    check(m.anomalous_reading() == d::Timestamp{t0.nanoseconds_since_epoch() - 1},
          "first anomaly is not overwritten");
    check(m.last_good() == t0, "latched monitor ignores later readings");

    // A larger backward jump, e.g. a clock reset to the epoch.
    auto m2 = monitor(1'000);
    m2.observe(t0);
    check(m2.observe(d::Timestamp{0}) == d::TimeHealth::BACKWARD_JUMP, "reset to epoch found");
}

void test_monitor_forward_jump()
{
    auto m = monitor(1'000);
    d::ManualClock clock{t0};
    m.observe(clock);
    check(clock.advance(d::Duration{1'001}), "advance one past the limit");
    check(m.observe(clock) == d::TimeHealth::FORWARD_JUMP, "jump over the limit found");
    check(m.rejection() == d::RejectionCode::RMS_TIME_UNRELIABLE,
          "forward jump raises RMS_TIME_UNRELIABLE");
    check(m.last_good() == t0, "last good reading is the one before the jump");
    check(m.anomalous_reading() == d::Timestamp{t0.nanoseconds_since_epoch() + 1'001},
          "jump reading kept as evidence");

    // Latched: a later backward reading does not change the recorded anomaly.
    clock.set_time(d::Timestamp{0});
    check(m.observe(clock) == d::TimeHealth::FORWARD_JUMP, "first anomaly stays latched");

    // An auto-stepping clock whose step exceeds the limit is caught on the
    // second reading.
    auto fast = d::ManualClock::with_auto_step(t0, d::Duration{2'000});
    auto m2 = monitor(1'000);
    check(fast.has_value(), "fast auto-step clock created");
    if (fast) {
        check(m2.observe(*fast) == d::TimeHealth::RELIABLE, "first auto-step reading");
        check(m2.observe(*fast) == d::TimeHealth::FORWARD_JUMP, "oversized auto-step caught");
    }

    // An auto-stepping clock within the limit stays reliable.
    auto steady = d::ManualClock::with_auto_step(t0, d::Duration{1'000});
    auto m3 = monitor(1'000);
    if (steady) {
        for (int i = 0; i < 100; ++i) {
            m3.observe(*steady);
        }
    }
    check(m3.is_reliable(), "auto-step within the limit stays reliable");
}

void test_monitor_interval_overflow()
{
    auto m = monitor(i64_max);
    check(m.observe(d::Timestamp{i64_min}) == d::TimeHealth::RELIABLE, "INT64_MIN reading");
    check(m.observe(d::Timestamp{i64_max}) == d::TimeHealth::INTERVAL_OVERFLOW,
          "interval that does not fit in int64 is an anomaly");
    check(m.rejection() == d::RejectionCode::RMS_TIME_UNRELIABLE,
          "interval overflow raises RMS_TIME_UNRELIABLE");

    auto m2 = monitor(i64_max);
    m2.observe(d::Timestamp{i64_max});
    check(m2.observe(d::Timestamp{i64_min}) == d::TimeHealth::INTERVAL_OVERFLOW,
          "negative interval overflow is an anomaly");

    // The largest representable forward interval is accepted when allowed.
    auto m3 = monitor(i64_max);
    m3.observe(d::Timestamp{0});
    check(m3.observe(d::Timestamp{i64_max}) == d::TimeHealth::RELIABLE,
          "INT64_MAX interval within an INT64_MAX limit");
}

void test_monitor_determinism()
{
    // The same readings give the same status sequence (replay property).
    const std::array<std::int64_t, 8> readings{0, 10, 10, 25, 30, 29, 40, 50};
    std::vector<d::TimeHealth> run1;
    std::vector<d::TimeHealth> run2;
    auto m1 = monitor(20);
    auto m2 = monitor(20);
    for (const std::int64_t r : readings) {
        run1.push_back(m1.observe(d::Timestamp{r}));
        run2.push_back(m2.observe(d::Timestamp{r}));
    }
    check(run1 == run2, "identical readings give identical statuses");
    check(run1[4] == d::TimeHealth::RELIABLE && run1[5] == d::TimeHealth::BACKWARD_JUMP,
          "anomaly appears at the expected reading");
    check(run1.back() == d::TimeHealth::BACKWARD_JUMP, "anomaly remains latched to the end");
}

void test_time_health_names()
{
    const std::array<std::pair<d::TimeHealth, std::string_view>, 5> names{{
        {d::TimeHealth::NO_OBSERVATION, "NO_OBSERVATION"},
        {d::TimeHealth::RELIABLE, "RELIABLE"},
        {d::TimeHealth::BACKWARD_JUMP, "BACKWARD_JUMP"},
        {d::TimeHealth::FORWARD_JUMP, "FORWARD_JUMP"},
        {d::TimeHealth::INTERVAL_OVERFLOW, "INTERVAL_OVERFLOW"},
    }};
    for (std::size_t i = 0; i < names.size(); ++i) {
        check(d::to_string(names[i].first) == names[i].second, "TimeHealth name");
        check(static_cast<std::size_t>(names[i].first) == i, "TimeHealth values are dense");
    }
}

// ---------------------------------------------------------------------------
// SystemClock (wall-clock adapter smoke test)
// ---------------------------------------------------------------------------

void test_system_clock_smoke()
{
    const a::SystemClock system_clock;
    const d::Clock& port = system_clock;

    // Plausibility: between 2020-01-01 and 2100-01-01 UTC.
    const d::Timestamp first = read_via_port(port);
    check(first > d::Timestamp{1'577'836'800'000'000'000}, "wall clock after 2020-01-01");
    check(first < d::Timestamp{4'102'444'800'000'000'000}, "wall clock before 2100-01-01");

    // Non-decreasing across a short spin loop, and the monitor agrees.
    auto m = monitor(60'000'000'000);  // 60 s: far above any spin-loop gap.
    d::Timestamp previous = first;
    bool non_decreasing = true;
    m.observe(previous);
    for (int i = 0; i < 10'000; ++i) {
        const d::Timestamp current = read_via_port(port);
        non_decreasing = non_decreasing && current >= previous;
        previous = current;
        m.observe(current);
    }
    check(non_decreasing, "wall clock non-decreasing over a spin loop");
    check(m.is_reliable(), "monitor reports wall clock reliable over a spin loop");
    check(previous >= first, "wall clock did not end before it started");
}

// ---------------------------------------------------------------------------
// Ambient time scan of the domain headers
// ---------------------------------------------------------------------------

// Identifiers that read the operating-system clock or include time APIs.
constexpr std::array<std::string_view, 23> banned_time_tokens{
    "system_clock", "steady_clock",  "high_resolution_clock",
    "utc_clock",    "tai_clock",     "gps_clock",
    "file_clock",   "<chrono>",      "<ctime>",
    "<time.h>",     "<sys/time.h>",  "<windows.h>",
    "std::time(",   "std::clock(",   "timespec_get",
    "gettimeofday", "clock_gettime", "GetSystemTime",
    "GetLocalTime", "GetTickCount",  "QueryPerformanceCounter",
    "localtime",    "gmtime",
};

std::vector<std::string> banned_tokens_in(const std::filesystem::path& file)
{
    std::vector<std::string> found;
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        check(false, "open " + file.string());
        return found;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    const std::string text = buffer.str();
    for (const std::string_view token : banned_time_tokens) {
        if (text.find(token) != std::string::npos) {
            found.emplace_back(token);
        }
    }
    return found;
}

void test_no_ambient_time_in_domain(const std::filesystem::path& include_dir)
{
    const std::filesystem::path domain_dir = include_dir / "trading_platform" / "domain";
    std::error_code ec;
    check(std::filesystem::is_directory(domain_dir, ec), "domain header directory exists");

    int headers = 0;
    bool saw_clock_header = false;
    for (std::filesystem::recursive_directory_iterator it(domain_dir, ec), end; !ec && it != end;
         it.increment(ec)) {
        if (!it->is_regular_file() || it->path().extension() != ".hpp") {
            continue;
        }
        ++headers;
        saw_clock_header = saw_clock_header || it->path().filename() == "clock.hpp";
        for (const std::string& token : banned_tokens_in(it->path())) {
            check(false, "ambient time token '" + token + "' in " + it->path().string());
        }
    }
    check(!ec, "domain header directory scanned without error");
    check(headers >= 3, "at least primitives, contracts, and clock headers scanned");
    check(saw_clock_header, "clock.hpp included in the scan");

    // Positive control: the scan does detect the wall-clock adapter.
    const auto adapter_hits =
        banned_tokens_in(include_dir / "trading_platform" / "adapters" / "system_clock.hpp");
    check(!adapter_hits.empty(), "scan detects the clock read in the adapter (positive control)");
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc != 2) {
        std::fprintf(stderr, "usage: clock_test <include directory>\n");
        return 2;
    }
    const std::filesystem::path include_dir = argv[1];

    test_manual_clock_determinism();
    test_manual_clock_advance_and_overflow();
    test_manual_clock_auto_step();
    test_monitor_creation_and_initial_state();
    test_monitor_normal_progression();
    test_monitor_backward_jump();
    test_monitor_forward_jump();
    test_monitor_interval_overflow();
    test_monitor_determinism();
    test_time_health_names();
    test_system_clock_smoke();
    test_no_ambient_time_in_domain(include_dir);

#ifdef NDEBUG
    const bool ndebug_defined = true;
#else
    const bool ndebug_defined = false;
#endif
    std::printf("clock_test: %d checks, %d failures (NDEBUG %s)\n", g_checks, g_failures,
                ndebug_defined ? "defined" : "not defined");
    return g_failures == 0 ? 0 : 1;
}
