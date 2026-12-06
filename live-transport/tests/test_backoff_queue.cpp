// Reconnection backoff and the bounded frame queue with its generation fence
// (ADR-0005 H4, H6, H7; spec section 6.2). Pure tests: no socket, no WinHTTP.

#include "test_support.hpp"

#include <live_transport/backoff.hpp>
#include <live_transport/frame_queue.hpp>

#include <cstdint>
#include <limits>
#include <vector>

using namespace live_transport;
using lt_test::check;
using std::chrono::milliseconds;

namespace {

class ScriptedRandom final : public RandomSource {
  public:
    explicit ScriptedRandom(std::vector<std::uint64_t> values) : values_{std::move(values)} {}
    std::uint64_t next() noexcept override
    {
        const std::uint64_t v = values_[index_ % values_.size()];
        ++index_;
        return v;
    }
    std::size_t draws() const { return index_; }

  private:
    std::vector<std::uint64_t> values_;
    std::size_t index_{0};
};

struct TestFrame {
    int kind;  // 9 = disconnected.
    int value;
    bool operator==(const TestFrame&) const = default;
};

constexpr TestFrame disconnected_frame{9, 0};

void test_backoff_ceiling()
{
    const BackoffPolicy p{milliseconds{250}, milliseconds{5000}, 5};
    check(!backoff_ceiling(p, 0), "attempt 0 has no delay");
    check(backoff_ceiling(p, 1) == milliseconds{250}, "attempt 1: base");
    check(backoff_ceiling(p, 2) == milliseconds{500}, "attempt 2: 2 x base");
    check(backoff_ceiling(p, 3) == milliseconds{1000}, "attempt 3: 4 x base");
    check(backoff_ceiling(p, 4) == milliseconds{2000}, "attempt 4: 8 x base");
    check(backoff_ceiling(p, 5) == milliseconds{4000}, "attempt 5: 16 x base");
    check(!backoff_ceiling(p, 6), "no attempt after the last: stay disconnected");

    const BackoffPolicy capped{milliseconds{1000}, milliseconds{3000}, 5};
    check(backoff_ceiling(capped, 2) == milliseconds{2000} &&
              backoff_ceiling(capped, 3) == milliseconds{3000} &&
              backoff_ceiling(capped, 5) == milliseconds{3000},
          "ceiling capped");

    const BackoffPolicy huge{milliseconds{1000}, milliseconds{5000}, 64};
    check(backoff_ceiling(huge, 64) == milliseconds{5000}, "no overflow for late attempts");
}

void test_backoff_delay()
{
    const BackoffPolicy p{milliseconds{250}, milliseconds{5000}, 5};
    {
        ScriptedRandom r{{0}};
        check(backoff_delay(p, 1, r) == milliseconds{0}, "full jitter reaches 0");
    }
    {
        ScriptedRandom r{{250}};
        check(backoff_delay(p, 1, r) == milliseconds{250}, "full jitter reaches the ceiling");
    }
    {
        ScriptedRandom r{{251}};
        check(backoff_delay(p, 1, r) == milliseconds{0}, "draw wraps into [0, ceiling]");
    }
    {
        // 2^64 - 1 sits in the biased tail for a range of 4: it is redrawn.
        const BackoffPolicy four{milliseconds{3}, milliseconds{3}, 1};
        ScriptedRandom r{{std::numeric_limits<std::uint64_t>::max(), 6}};
        check(backoff_delay(four, 1, r) == milliseconds{2} && r.draws() == 2,
              "biased draws are redrawn");
    }
    {
        ScriptedRandom r{{7}};
        check(!backoff_delay(p, 6, r) && r.draws() == 0, "no draw after the last attempt");
    }

    std::unique_ptr<RandomSource> system = make_system_random_source();
    check(system != nullptr, "system random source");
    if (system) {
        bool bounded = true;
        for (std::uint32_t attempt = 1; attempt <= 5; ++attempt) {
            for (int i = 0; i < 200; ++i) {
                const auto d = backoff_delay(p, attempt, *system);
                bounded = bounded && d && d->count() >= 0 && *d <= *backoff_ceiling(p, attempt);
            }
        }
        check(bounded, "random delays stay within [0, ceiling]");
    }
}

void test_queue_order_and_fence()
{
    FrameQueue<TestFrame> q{8, disconnected_frame};
    check(!q.pop(), "empty queue: poll returns nothing at once");
    check(q.push(0, TestFrame{1, 1}) == PushResult::FENCED, "push before any generation is fenced");

    const std::uint64_t g1 = q.begin_generation();
    check(g1 == 1 && q.generation_open(), "generation 1 open");
    check(q.push(g1, TestFrame{1, 10}) == PushResult::ACCEPTED, "push 1");
    check(q.push(g1, TestFrame{1, 11}) == PushResult::ACCEPTED, "push 2");
    check(q.close_generation(g1), "close generation 1");
    check(!q.close_generation(g1), "a generation closes once (one DISCONNECTED)");
    check(q.push(g1, TestFrame{1, 12}) == PushResult::FENCED, "late frame of a closed generation fenced");

    const std::uint64_t g2 = q.begin_generation();
    check(q.push(g1, TestFrame{1, 13}) == PushResult::FENCED, "old generation fenced");
    check(q.push(g2, TestFrame{2, 20}) == PushResult::ACCEPTED, "new generation accepted");

    // begin_generation() closes an open generation first.
    const std::uint64_t g3 = q.begin_generation();
    check(g3 == 3, "generation 3");
    check(q.push(g3, TestFrame{3, 30}) == PushResult::ACCEPTED, "generation 3 frame");
    check(!q.close_generation(g2), "closing a stale generation does nothing");
    check(q.close_generation(g3), "close generation 3");

    const std::vector<TestFrame> expected = {{1, 10}, {1, 11}, disconnected_frame, {2, 20},
                                             disconnected_frame, {3, 30}, disconnected_frame};
    std::vector<TestFrame> got;
    while (auto f = q.pop()) {
        got.push_back(*f);
    }
    check(got == expected, "arrival order; exactly one DISCONNECTED after each generation");
}

void test_queue_full()
{
    FrameQueue<TestFrame> q{2, disconnected_frame};
    const std::uint64_t g = q.begin_generation();
    check(q.push(g, TestFrame{1, 1}) == PushResult::ACCEPTED, "fits 1");
    check(q.push(g, TestFrame{1, 2}) == PushResult::ACCEPTED, "fits 2");
    check(q.push(g, TestFrame{1, 3}) == PushResult::FULL, "third does not fit");
    check(!q.generation_open(), "a full queue closes the generation");
    check(q.push(g, TestFrame{1, 4}) == PushResult::FENCED, "nothing after the overflow");
    check(q.size() == 3, "DISCONNECTED does not count against the capacity");
    std::vector<TestFrame> got;
    while (auto f = q.pop()) {
        got.push_back(*f);
    }
    check(got == std::vector<TestFrame>{{1, 1}, {1, 2}, disconnected_frame},
          "overflow is reported by DISCONNECTED, never dropped silently");

    const std::uint64_t g2 = q.begin_generation();
    check(q.push(g2, TestFrame{1, 5}) == PushResult::ACCEPTED, "capacity freed after poll");
}

}  // namespace

int main()
{
    test_backoff_ceiling();
    test_backoff_delay();
    test_queue_order_and_fence();
    test_queue_full();
    return lt_test::finish("test_backoff_queue");
}
