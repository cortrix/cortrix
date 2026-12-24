// S3.4 — single-task exception handling (ONNX exception / OOM / timeout) →
// score=0 + cortrix_reranker_failed_tasks_total{reason} + circuit-breaker
// linkage (F02 §4.2 / §5.1 / Issue 1.3 / 3.4). Failures are injected via a test
// subclass overriding the protected ScoreForTask hook.
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "cortrix/reranker/onnx_reranker.h"
#include "cortrix/reranker/reranker_metrics.h"

namespace cortrix::reranker {
namespace {

using FailedTaskReason = RerankerMetrics::FailedTaskReason;

// Always throws an ONNX-style exception from the per-task inference hook.
class ThrowingReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    // Quiesce workers before this dtor demotes the vptr (header contract).
    ~ThrowingReranker() override { Shutdown(); }

protected:
    float ScoreForTask(const char*, const char*) override {
        throw std::runtime_error("simulated ONNX inference failure");
    }
};

// Throws std::bad_alloc (OOM) from the per-task inference hook.
class OomReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    ~OomReranker() override { Shutdown(); }

protected:
    float ScoreForTask(const char*, const char*) override { throw std::bad_alloc(); }
};

// Sleeps past the task timeout in the per-task hook.
class SlowReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    // The timed-out task is still sleeping on a worker when the test ends —
    // join it before vptr demotion (this was the TSAN-caught vptr race).
    ~SlowReranker() override { Shutdown(); }

protected:
    float ScoreForTask(const char*, const char*) override {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        return 0.9f;
    }
};

// The passage text is its own score, slept on for a while so that tasks overlap.
// Records how many tasks ran at the same time.
class OverlapReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    ~OverlapReranker() override { Shutdown(); }
    int max_running() const { return max_running_.load(); }

protected:
    float ScoreForTask(const char*, const char* passage) override {
        const int running = running_.fetch_add(1) + 1;
        int seen = max_running_.load();
        while (running > seen && !max_running_.compare_exchange_weak(seen, running)) {
        }
        const float score = std::strtof(passage, nullptr);
        // Earlier passages take longer, so completion order differs from passage order.
        std::this_thread::sleep_for(std::chrono::milliseconds(score < 0.5f ? 40 : 10));
        running_.fetch_sub(1);
        return score;
    }

private:
    std::atomic<int> running_{0};
    std::atomic<int> max_running_{0};
};

// Fails for the passage "bad", succeeds otherwise; failures finish last.
class PatternReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    ~PatternReranker() override { Shutdown(); }

protected:
    float ScoreForTask(const char*, const char* passage) override {
        if (std::string(passage) != "bad") return 0.5f;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        throw std::runtime_error("simulated ONNX inference failure");
    }
};

// The passage "stuck" blocks until the test ends; every other passage scores 0.5.
class StuckReranker : public OnnxReranker {
public:
    using OnnxReranker::OnnxReranker;
    ~StuckReranker() override {
        release_.set_value();
        Shutdown();
    }

protected:
    float ScoreForTask(const char*, const char* passage) override {
        if (std::string(passage) == "stuck") released_.wait();
        return 0.5f;
    }

private:
    std::promise<void> release_;
    std::shared_future<void> released_ = release_.get_future().share();
};

RerankerConfig BreakerConfig(int threshold) {
    RerankerConfig c;  // stub mode (empty model_path)
    c.circuit_breaker_threshold = threshold;
    c.circuit_breaker_cooldown_sec = 30;
    return c;
}

std::vector<const char*> Passages(const std::vector<std::string>& v) {
    std::vector<const char*> out;
    out.reserve(v.size());
    for (const auto& s : v) out.push_back(s.c_str());
    return out;
}

// --- ONNX exception → score=0 + onnx_exception metric ---

TEST(RerankerTaskFailureTest, OnnxExceptionScoresZeroAndRecordsMetric) {
    RerankerMetrics::Instance().ResetForTest();
    ThrowingReranker r(BreakerConfig(10), nullptr);
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::string> texts{"a", "b"};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);

    ASSERT_EQ(scores.size(), 2u);
    EXPECT_EQ(scores[0], 0.0f);
    EXPECT_EQ(scores[1], 0.0f);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kOnnxException), 2u);
}

// --- OOM → score=0 + oom metric ---

TEST(RerankerTaskFailureTest, OomScoresZeroAndRecordsOomMetric) {
    RerankerMetrics::Instance().ResetForTest();
    OomReranker r(BreakerConfig(10), nullptr);
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::string> texts{"a"};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);

    ASSERT_EQ(scores.size(), 1u);
    EXPECT_EQ(scores[0], 0.0f);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kOom), 1u);
}

// --- timeout → score=0 + timeout metric ---

TEST(RerankerTaskFailureTest, TimeoutScoresZeroAndRecordsTimeoutMetric) {
    RerankerMetrics::Instance().ResetForTest();
    RerankerConfig c = BreakerConfig(10);
    c.task_timeout_ms = 10;  // far below the 120ms ScoreForTask sleep
    SlowReranker r(c, nullptr);
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::string> texts{"slow"};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);

    ASSERT_EQ(scores.size(), 1u);
    EXPECT_EQ(scores[0], 0.0f);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kTimeout), 1u);
}

// --- consecutive failures trip the breaker (closed → open) ---

TEST(RerankerTaskFailureTest, ConsecutiveFailuresTripBreaker) {
    RerankerMetrics::Instance().ResetForTest();
    ThrowingReranker r(BreakerConfig(3), nullptr);  // trips after 3 consecutive
    ASSERT_TRUE(r.Init().ok());
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kClosed);

    // 3 failing passages in one batch → 3 consecutive RecordFailure → OPEN.
    std::vector<std::string> texts{"a", "b", "c"};
    auto p = Passages(texts);
    r.ScoreBatch("q", p);

    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kOpen);
    EXPECT_GE(RerankerMetrics::Instance().CircuitBreakerTripsCount(), 1u);
}

// --- once open, ScoreBatch short-circuits to all-zeros (RRF fallback) ---

TEST(RerankerTaskFailureTest, OpenBreakerReturnsAllZerosWithoutScoring) {
    RerankerMetrics::Instance().ResetForTest();
    ThrowingReranker r(BreakerConfig(2), nullptr);
    ASSERT_TRUE(r.Init().ok());

    // Trip it.
    std::vector<std::string> trip{"a", "b"};
    auto pt = Passages(trip);
    r.ScoreBatch("q", pt);
    ASSERT_EQ(r.circuit_state(), CircuitBreakerState::kOpen);

    uint64_t failed_before =
        RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kOnnxException);

    // Next batch while OPEN: returns all zeros and does NOT invoke inference (so
    // the onnx_exception counter must not advance).
    std::vector<std::string> texts{"x", "y", "z"};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);
    ASSERT_EQ(scores.size(), 3u);
    for (float s : scores) EXPECT_EQ(s, 0.0f);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kOnnxException),
              failed_before);
}

// --- a success resets the consecutive-failure count (no premature trip) ---

TEST(RerankerTaskFailureTest, SuccessResetsConsecutiveCount) {
    RerankerMetrics::Instance().ResetForTest();
    // Default OnnxReranker (stub mode) always succeeds → breaker stays closed.
    OnnxReranker r(BreakerConfig(3), nullptr);
    ASSERT_TRUE(r.Init().ok());
    std::vector<std::string> texts{"a", "b", "c", "d", "e"};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);
    ASSERT_EQ(scores.size(), 5u);
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kClosed);
    EXPECT_EQ(RerankerMetrics::Instance().CircuitBreakerTripsCount(), 0u);
}

// --- EXTREMELY_LONG (data quality) does NOT count as a task failure ---

TEST(RerankerTaskFailureTest, ExtremelyLongDoesNotTripBreaker) {
    RerankerMetrics::Instance().ResetForTest();
    OnnxReranker r(BreakerConfig(2), nullptr);  // would trip after 2 real failures
    ASSERT_TRUE(r.Init().ok());

    // Build 3 extremely-long passages (> 4×512 tokens). They force score=0 as a
    // data-quality fallback but must NOT advance the breaker / failed_tasks.
    std::string huge(4 * 512 * 4 + 4096, 'x');  // bytes → well over 2048 tokens
    std::vector<std::string> texts{huge, huge, huge};
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);

    ASSERT_EQ(scores.size(), 3u);
    for (float s : scores) EXPECT_EQ(s, 0.0f);
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kClosed);
    EXPECT_EQ(RerankerMetrics::Instance().ExtremelyLongCount(), 3u);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kOnnxException), 0u);
}

// --- one query's passages are scored in parallel, results stay in passage order ---

TEST(RerankerTaskFailureTest, ScoreBatchRunsPassagesInParallelAndKeepsOrder) {
    RerankerMetrics::Instance().ResetForTest();
    OverlapReranker r(BreakerConfig(10), nullptr);  // default workers = 4
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::string> texts;
    for (int i = 0; i < 20; ++i) texts.push_back(std::to_string(i / 20.0));
    auto p = Passages(texts);
    std::vector<float> scores = r.ScoreBatch("q", p);

    ASSERT_EQ(scores.size(), texts.size());
    for (size_t i = 0; i < texts.size(); ++i) {
        EXPECT_FLOAT_EQ(scores[i], std::strtof(texts[i].c_str(), nullptr)) << i;
    }
    EXPECT_GT(r.max_running(), 1);
    EXPECT_LE(r.max_running(), 4);
    // The gauge must not stay at the last queued count once the pool is idle.
    EXPECT_EQ(RerankerMetrics::Instance().QueueDepth(), 0);
}

// --- concurrent queries share the pool instead of queueing behind each other ---

TEST(RerankerTaskFailureTest, InFlightLimitSplitsThePoolBetweenQueries) {
    EXPECT_EQ(OnnxReranker::InFlightLimit(4, 1), 8u);
    EXPECT_EQ(OnnxReranker::InFlightLimit(4, 2), 4u);
    EXPECT_EQ(OnnxReranker::InFlightLimit(4, 3), 2u);
    EXPECT_EQ(OnnxReranker::InFlightLimit(4, 4), 1u);
    EXPECT_EQ(OnnxReranker::InFlightLimit(4, 100), 1u);
    EXPECT_EQ(OnnxReranker::InFlightLimit(1, 1), 1u);
}

TEST(RerankerTaskFailureTest, ConcurrentScoreBatchesKeepTheirOwnScores) {
    RerankerMetrics::Instance().ResetForTest();
    OverlapReranker r(BreakerConfig(10), nullptr);
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::thread> callers;
    std::atomic<int> wrong{0};
    for (int c = 0; c < 6; ++c) {
        callers.emplace_back([&r, &wrong, c] {
            std::vector<std::string> texts;
            for (int i = 0; i < 12; ++i) texts.push_back(std::to_string((c * 12 + i) / 72.0));
            const std::vector<float> scores = r.ScoreBatch("q", Passages(texts));
            for (size_t i = 0; i < texts.size(); ++i) {
                if (scores[i] != std::strtof(texts[i].c_str(), nullptr)) wrong.fetch_add(1);
            }
        });
    }
    for (std::thread& t : callers) t.join();
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_LE(r.max_running(), 4);
}

// --- "consecutive" follows passage order, whatever order the workers finish in ---

TEST(RerankerTaskFailureTest, BreakerCountsConsecutiveFailuresInPassageOrder) {
    RerankerMetrics::Instance().ResetForTest();
    PatternReranker r(BreakerConfig(3), nullptr);
    ASSERT_TRUE(r.Init().ok());

    // Never three failures in a row by position, although every success finishes
    // before the failures around it.
    std::vector<std::string> texts{"bad", "bad", "ok", "bad", "bad", "ok", "bad", "bad"};
    r.ScoreBatch("q", Passages(texts));
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kClosed);
    EXPECT_EQ(RerankerMetrics::Instance().CircuitBreakerTripsCount(), 0u);

    // The batch above ended on two failures; one more in a row trips the breaker.
    std::vector<std::string> one_more{"bad"};
    r.ScoreBatch("q", Passages(one_more));
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kOpen);
}

// --- the timeout covers running, not waiting behind other queries ---

TEST(RerankerTaskFailureTest, PassageQueuedLongerThanTheTimeoutIsStillScored) {
    RerankerMetrics::Instance().ResetForTest();
    RerankerConfig c = BreakerConfig(10);
    c.workers = 1;
    c.task_timeout_ms = 400;
    OverlapReranker r(c, nullptr);
    ASSERT_TRUE(r.Init().ok());

    // One worker, 20 queries, 40ms per passage: the last passage waits about 760ms
    // for its turn, longer than the timeout, but no inference runs longer than 40ms.
    std::vector<std::thread> callers;
    std::atomic<int> wrong{0};
    std::atomic<int> waited_past_timeout{0};
    for (int i = 0; i < 20; ++i) {
        callers.emplace_back([&] {
            const auto start = std::chrono::steady_clock::now();
            const std::vector<float> scores = r.ScoreBatch("q", {"0.25"});
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (scores != std::vector<float>{0.25f}) wrong.fetch_add(1);
            // More than the timeout plus the inference itself, so the queue alone exceeded it.
            if (elapsed > std::chrono::milliseconds(400 + 40)) waited_past_timeout.fetch_add(1);
        });
    }
    for (std::thread& t : callers) t.join();

    EXPECT_GT(waited_past_timeout.load(), 0);
    EXPECT_EQ(wrong.load(), 0);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kTimeout), 0u);
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kClosed);
}

TEST(RerankerTaskFailureTest, StuckInferenceTimesOutAndTheOtherPassagesAreScored) {
    RerankerMetrics::Instance().ResetForTest();
    RerankerConfig c = BreakerConfig(1);  // a single counted failure opens the breaker
    c.task_timeout_ms = 300;
    StuckReranker r(c, nullptr);
    ASSERT_TRUE(r.Init().ok());

    std::vector<std::string> texts(11, "ok");
    texts.push_back("stuck");
    const std::vector<float> scores = r.ScoreBatch("q", Passages(texts));

    ASSERT_EQ(scores.size(), 12u);
    for (size_t i = 0; i < 11; ++i) EXPECT_FLOAT_EQ(scores[i], 0.5f) << i;
    EXPECT_FLOAT_EQ(scores[11], 0.0f);
    EXPECT_EQ(RerankerMetrics::Instance().FailedTasksCount(FailedTaskReason::kTimeout), 1u);
    EXPECT_EQ(r.circuit_state(), CircuitBreakerState::kOpen);
}

// --- a query that arrives late still gets its share of the pool ---

TEST(RerankerTaskFailureTest, LateQueryFinishesWhileEarlierQueriesHoldThePool) {
    RerankerMetrics::Instance().ResetForTest();
    OverlapReranker r(BreakerConfig(10), nullptr);  // default workers = 4
    ASSERT_TRUE(r.Init().ok());

    // Six long queries, more than there are workers: 6 x 80 passages x 10ms on four
    // workers is at least 1.2s of work.
    const std::vector<std::string> long_texts(80, "0.75");
    std::vector<std::thread> earlier;
    std::atomic<int> earlier_done{0};
    for (int q = 0; q < 6; ++q) {
        earlier.emplace_back([&] {
            r.ScoreBatch("q", Passages(long_texts));
            earlier_done.fetch_add(1);
        });
    }
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (r.max_running() < 4 && std::chrono::steady_clock::now() < give_up) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const std::vector<float> scores = r.ScoreBatch("q", {"0.6", "0.7", "0.8"});
    const int done_before_late_query = earlier_done.load();
    for (std::thread& t : earlier) t.join();

    EXPECT_EQ(scores, (std::vector<float>{0.6f, 0.7f, 0.8f}));
    EXPECT_EQ(done_before_late_query, 0);
}

}  // namespace
}  // namespace cortrix::reranker
