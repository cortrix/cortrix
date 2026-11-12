#include <gtest/gtest.h>

#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "cortrix/query/query_context.h"
#include "cortrix/query/query_context_explain.h"
#include "cortrix/query/crag_stage.h"
#include "cortrix/query/cross_ns_response.h"
#include "cortrix/retrieval/crag_classifier_backend.h"
#include "cortrix/retrieval/crag_config.h"
#include "cortrix/retrieval/crag_error.h"  // CragInferenceError (Throwing mock)
#include "cortrix/retrieval/crag_evaluator.h"
#include "cortrix/retrieval/crag_metrics.h"
#include "cortrix/retrieval/f39_routing_mock.h"
#include "cortrix/retrieval/heuristic_guard_backend.h"
#include "cortrix/retrieval/types.h"

// F37 S4/S5/S7 coverage: EvaluateAndUpdateContext writes the 6 F37 QueryContext
// fields + path handling (§6.3), the explain-endpoint dump (§5.1), and the F39
// ShouldSkipF37 mock (§2 / §4.1). Standalone — heuristic backend, no ONNX.
namespace cortrix::retrieval {
namespace {

RankedChunk Chunk(const std::string& id, float score) {
    return RankedChunk{id, "t", "p", 1.0f / 60.0f, score, {}, {}};
}

query::CrossNsResponse ResponseWithScores(std::initializer_list<float> scores) {
    query::CrossNsResponse resp;
    int idx = 0;
    for (float score : scores) {
        ResultItem item;
        item.child_id = "child-" + std::to_string(idx++);
        item.content = "t";
        item.parent_content = "p";
        item.score = 1.0f / (60.0f + static_cast<float>(idx));
        item.rerank_score = score;
        resp.results.push_back(std::move(item));
    }
    return resp;
}

class CragContextTest : public ::testing::Test {
protected:
    void SetUp() override { CragMetrics::Instance().ResetForTest(); }
    void TearDown() override { CragMetrics::Instance().ResetForTest(); }
};

// ---------------- §6.3 EvaluateAndUpdateContext: field writes + paths ----------

TEST_F(CragContextTest, CorrectVerdictWritesFieldsNoAction) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::QueryContext ctx;
    ctx.query = "a real query";
    ctx.ns_id = "ns-1";
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.95f), Chunk("b", 0.9f)});

    EXPECT_EQ(ctx.crag_verdict, "correct");
    EXPECT_GE(ctx.crag_score, 0.7f);
    EXPECT_FALSE(ctx.f37_signals.empty());
    EXPECT_NE(ctx.f37_signals.find("top1"), ctx.f37_signals.end());
    // Correct path: no ambiguous action, web fallback stays false.
    EXPECT_EQ(ctx.ambiguous_action_taken, "");
    EXPECT_FALSE(ctx.web_fallback_triggered);
    // Metric incremented for `correct`.
    EXPECT_EQ(CragMetrics::Instance().EvaluationCount(CragMetrics::Decision::kCorrect), 1u);
}

TEST_F(CragContextTest, AmbiguousVerdictSetsAction) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::QueryContext ctx;
    ctx.query = "a real query";
    // top1=0.5, ratio=0.5 → 0.5 → ambiguous.
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.5f), Chunk("b", 0.2f)});

    EXPECT_EQ(ctx.crag_verdict, "ambiguous");
    EXPECT_EQ(ctx.ambiguous_action_taken, "filtered_top_n_by_2");
    EXPECT_EQ(CragMetrics::Instance().EvaluationCount(CragMetrics::Decision::kAmbiguous), 1u);
}

TEST_F(CragContextTest, IncorrectVerdictRecordsAndKeepsWebFallbackFalse) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::QueryContext ctx;
    ctx.query = "a real query";
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.1f), Chunk("b", 0.05f)});

    EXPECT_EQ(ctx.crag_verdict, "incorrect");
    EXPECT_FALSE(ctx.web_fallback_triggered);  // Phase 1 always false
    EXPECT_EQ(ctx.ambiguous_action_taken, "");
    EXPECT_EQ(CragMetrics::Instance().EvaluationCount(CragMetrics::Decision::kIncorrect), 1u);
}

TEST_F(CragContextTest, DegradeVerdictCountsAsFallbackAndTakesCorrectPath) {
    // No backend → not available → heuristic. To force the degrade verdict we use a
    // throwing backend via the evaluator's L3 path.
    class Throwing : public ICragClassifierBackend {
    public:
        CragBackendResult Infer(const std::string&, const std::string&,
                                const std::map<std::string, float>&) override {
            throw CragInferenceError("x");
        }
        std::string Name() const override { return "throwing"; }
        bool IsAvailable() const override { return true; }
    };
    CragConfig cfg;
    cfg.max_inference_retries = 0;
    CragEvaluator ev(std::make_shared<Throwing>(), cfg);
    query::QueryContext ctx;
    ctx.query = "a real query";
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.9f)});

    EXPECT_EQ(ctx.crag_verdict, "correct_fallback_classifier_failed");
    // Folds into the `fallback` metric bucket; takes the correct (no-op) path.
    EXPECT_EQ(CragMetrics::Instance().EvaluationCount(CragMetrics::Decision::kFallback), 1u);
    EXPECT_EQ(ctx.ambiguous_action_taken, "");
}

TEST_F(CragContextTest, DoesNotTouchF39Fields) {
    // §6.2 write-failure isolation: F37 only writes its own fields, never F39's.
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::QueryContext ctx;
    ctx.query = "a real query";
    ctx.routing_path = "complex";
    ctx.complexity_score = 0.83f;
    ctx.routing_decision_source = "llm";
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.95f)});

    // F39 fields untouched.
    EXPECT_EQ(ctx.routing_path, "complex");
    EXPECT_FLOAT_EQ(ctx.complexity_score, 0.83f);
    EXPECT_EQ(ctx.routing_decision_source, "llm");
    // F04 execution fields also untouched (pure-ADD unification).
    EXPECT_EQ(ctx.top_k, 10);
    EXPECT_TRUE(ctx.rerank);
}

// ---------------- §2 / §4.1 ShouldSkipF37 mock --------------------------------

TEST_F(CragContextTest, ShouldSkipF37MockByRoutingPath) {
    query::QueryContext complex;
    complex.routing_path = "complex";
    EXPECT_FALSE(ShouldSkipF37(complex));  // complex → run F37

    query::QueryContext simple;
    simple.routing_path = "simple";
    EXPECT_TRUE(ShouldSkipF37(simple));    // simple → skip

    query::QueryContext chat;
    chat.routing_path = "chat";
    EXPECT_TRUE(ShouldSkipF37(chat));

    query::QueryContext chatFlag;
    chatFlag.chat_path_triggered = true;
    EXPECT_TRUE(ShouldSkipF37(chatFlag));

    query::QueryContext unrouted;  // empty routing_path → default to running (fail-safe)
    EXPECT_FALSE(ShouldSkipF37(unrouted));
}

TEST_F(CragContextTest, CragStageDisabledDoesNotEvaluateOrTruncate) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::CragStage stage(&ev);
    query::QueryContext ctx;
    ctx.query = "a real query";
    ctx.routing_path = "complex";
    ctx.enable_crag = false;
    query::CrossNsResponse resp = ResponseWithScores({0.5f, 0.2f, 0.1f});

    stage.Apply(resp, ctx);

    EXPECT_EQ(resp.results.size(), 3u);
    EXPECT_EQ(ctx.crag_verdict, "");
    EXPECT_EQ(ctx.ambiguous_action_taken, "");
    EXPECT_EQ(CragMetrics::Instance().EvaluationCount(CragMetrics::Decision::kAmbiguous), 0u);
}

TEST_F(CragContextTest, CragStageUsesRerankScoresForCorrectAndIncorrectVerdicts) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::CragStage stage(&ev);
    for (const auto& scores : {std::vector<float>{0.9f, 0.8f},
                               std::vector<float>{0.1f, 0.05f}}) {
        query::QueryContext ctx;
        ctx.query = "a real query";
        ctx.routing_path = "complex";
        auto resp = ResponseWithScores({scores[0], scores[1]});
        stage.Apply(resp, ctx);
        EXPECT_EQ(ctx.crag_verdict, scores[0] > 0.7f ? "correct" : "incorrect");
        EXPECT_EQ(ctx.ambiguous_action_taken, "");
        ASSERT_EQ(resp.results.size(), 2u);
        EXPECT_EQ(resp.results[0].child_id, "child-0");
        EXPECT_FLOAT_EQ(resp.results[0].score, 1.0f / 61.0f);
        EXPECT_FLOAT_EQ(resp.results[0].rerank_score, scores[0]);
    }
}

TEST_F(CragContextTest, CragStageAmbiguousTruncatesToCeilingHalfInExistingOrder) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::CragStage stage(&ev);
    for (const std::size_t count : {4u, 5u}) {
        query::QueryContext ctx;
        ctx.query = "a real query";
        ctx.routing_path = "complex";
        auto resp = ResponseWithScores({0.2f, 0.5f, 0.4f, 0.1f, 0.3f});
        resp.results.resize(count);
        const auto original = resp.results;
        stage.Apply(resp, ctx);
        EXPECT_EQ(ctx.crag_verdict, "ambiguous");
        EXPECT_EQ(ctx.ambiguous_action_taken, "filtered_top_n_by_2");
        EXPECT_FLOAT_EQ(ctx.f37_signals.at("top1"), 0.5f);
        ASSERT_EQ(resp.results.size(), (count + 1) / 2);
        for (std::size_t i = 0; i < resp.results.size(); ++i) {
            EXPECT_EQ(resp.results[i].child_id, original[i].child_id);
            EXPECT_FLOAT_EQ(resp.results[i].score, original[i].score);
            EXPECT_FLOAT_EQ(resp.results[i].rerank_score, original[i].rerank_score);
        }
    }
}

TEST_F(CragContextTest, CragStageRerankOffDoesNotEvaluateOrTruncate) {
    class CountingBackend : public HeuristicGuardBackend {
    public:
        int calls = 0;
        CragBackendResult Infer(const std::string& query, const std::string& text,
                               const std::map<std::string, float>& signals) override {
            ++calls;
            return HeuristicGuardBackend::Infer(query, text, signals);
        }
    };
    auto backend = std::make_shared<CountingBackend>();
    CragEvaluator ev(backend, CragConfig{});
    query::CragStage stage(&ev);
    // The request flag governs skipping even when scores would yield any verdict.
    for (const float score : {0.9f, 0.5f, 0.1f, 0.0f, 1.0f / 60.0f}) {
        query::QueryContext ctx;
        ctx.query = "a real query";
        ctx.routing_path = "complex";
        ctx.rerank = false;
        auto resp = ResponseWithScores({score, score, score, score, score});
        stage.Apply(resp, ctx);
        EXPECT_EQ(ctx.crag_verdict, "not_evaluated");
        EXPECT_EQ(ctx.ambiguous_action_taken, "");
        EXPECT_TRUE(ctx.f37_signals.empty());
        ASSERT_EQ(resp.results.size(), 5u);
        for (std::size_t i = 0; i < resp.results.size(); ++i) {
            EXPECT_EQ(resp.results[i].child_id, "child-" + std::to_string(i));
            EXPECT_FLOAT_EQ(resp.results[i].rerank_score, score);
            EXPECT_FLOAT_EQ(resp.results[i].score, 1.0f / (61.0f + static_cast<float>(i)));
        }
        for (const auto& explain : {query::ToExplainJson(ctx),
                                    query::BuildExplainNode(ctx, false),
                                    query::BuildExplainNode(ctx, true)}) {
            EXPECT_EQ(explain["crag_verdict"], "not_evaluated");
            EXPECT_FALSE(explain.contains("crag_score"));
        }
    }
    EXPECT_EQ(backend->calls, 0);
    for (const auto decision : {CragMetrics::Decision::kCorrect,
                                CragMetrics::Decision::kAmbiguous,
                                CragMetrics::Decision::kIncorrect,
                                CragMetrics::Decision::kFallback}) {
        EXPECT_EQ(CragMetrics::Instance().EvaluationCount(decision), 0u);
    }
}

TEST_F(CragContextTest, CragStageExistingGatesTakePrecedenceOverRerankOff) {
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    for (const bool rerank : {true, false}) {
        for (const std::string gate : {"disabled", "no_evaluator", "simple", "chat", "chat_flag"}) {
            SCOPED_TRACE(gate + (rerank ? " rerank on" : " rerank off"));
            query::QueryContext ctx;
            ctx.query = "a real query";
            ctx.routing_path = "complex";
            ctx.rerank = rerank;
            if (gate == "disabled") ctx.enable_crag = false;
            if (gate == "simple" || gate == "chat") ctx.routing_path = gate;
            if (gate == "chat_flag") ctx.chat_path_triggered = true;
            query::CragStage stage(gate == "no_evaluator" ? nullptr : &ev);
            auto resp = ResponseWithScores({0.5f, 0.2f, 0.1f});
            stage.Apply(resp, ctx);
            EXPECT_EQ(resp.results.size(), 3u);
            EXPECT_EQ(ctx.crag_verdict, "");
            EXPECT_EQ(ctx.ambiguous_action_taken, "");
            EXPECT_TRUE(ctx.f37_signals.empty());
            for (const auto& explain : {query::ToExplainJson(ctx),
                                        query::BuildExplainNode(ctx, false),
                                        query::BuildExplainNode(ctx, true)}) {
                EXPECT_EQ(explain["crag_verdict"], "");
                EXPECT_EQ(explain["crag_score"], 0.0f);
            }
        }
    }
    for (const auto decision : {CragMetrics::Decision::kCorrect,
                                CragMetrics::Decision::kAmbiguous,
                                CragMetrics::Decision::kIncorrect,
                                CragMetrics::Decision::kFallback}) {
        EXPECT_EQ(CragMetrics::Instance().EvaluationCount(decision), 0u);
    }
}

// ---------------- §5.1 explain-endpoint dump ----------------------------------

TEST_F(CragContextTest, ExplainJsonContainsAll13FieldsSnakeCase) {
    query::QueryContext ctx;
    ctx.query = "q";
    ctx.ns_id = "ns-1";
    ctx.routing_path = "complex";
    ctx.complexity_score = 0.78f;
    ctx.routing_decision_source = "llm";
    ctx.crag_verdict = "correct";
    ctx.crag_score = 0.92f;
    ctx.f37_signals = {{"top1", 0.95f}, {"median", 0.45f}};

    nlohmann::json j = query::ToExplainJson(ctx);

    // All 13 SPEC fields present (none omitted — SPEC §6.3).
    for (const char* key : {"query", "ns_id", "multi_turn_context_warning",
                            "web_fallback_triggered", "routing_path", "complexity_score",
                            "routing_decision_source", "chat_path_triggered", "crag_verdict",
                            "crag_score", "ambiguous_action_taken", "f37_signals",
                            "routing_misclassified"}) {
        EXPECT_TRUE(j.contains(key)) << "missing key: " << key;
    }
    EXPECT_EQ(j["crag_verdict"], "correct");
    EXPECT_NEAR(j["crag_score"].get<float>(), 0.92f, 1e-4);
    EXPECT_EQ(j["routing_path"], "complex");
    EXPECT_NEAR(j["f37_signals"]["top1"].get<float>(), 0.95f, 1e-4);
    // Default-valued fields are emitted, not omitted.
    EXPECT_EQ(j["ambiguous_action_taken"], "");
    EXPECT_EQ(j["web_fallback_triggered"], false);
}

TEST_F(CragContextTest, ExplainJsonRoundTripsAfterEvaluation) {
    // End-to-end: evaluate then dump → the verdict shows up in the explain node.
    CragEvaluator ev(std::make_shared<HeuristicGuardBackend>(), CragConfig{});
    query::QueryContext ctx;
    ctx.query = "a real query";
    ev.EvaluateAndUpdateContext(ctx, {Chunk("a", 0.5f), Chunk("b", 0.2f)});

    nlohmann::json j = query::ToExplainJson(ctx);
    EXPECT_EQ(j["crag_verdict"], "ambiguous");
    EXPECT_EQ(j["ambiguous_action_taken"], "filtered_top_n_by_2");
    EXPECT_TRUE(j["f37_signals"].contains("top1"));
}

}  // namespace
}  // namespace cortrix::retrieval
