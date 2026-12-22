// query_wiring.cpp — behavioral coverage of the F39/F36 wiring contracts.
//
// Scope note: DecisionOf / ReadRouteOverride / ResolveRagFusionConfig /
// RecordQueryTrace live in an anonymous namespace inside query_wiring.cpp. The
// focused tests below pin the contracts at the real components the closure delegates
// to. The final fixture also assembles CrossNsQueryWiring itself behind an ephemeral
// loopback HTTP server, using a temporary store, stub embedder, deterministic index,
// and scripted LLM double; it requires no external service, model, or network access.
//
//   * ReadRouteOverride -> CX_ERR_F39_FORCE_ROUTE_INVALID : the override flows into
//     QueryComplexityClassifier::RouteAndUpdateContext(ctx, route); a bad token
//     returns the F39 permanent error and leaves ctx untouched (exactly what the
//     closure surfaces as a 400).
//   * DecisionOf(routing_path, source) : RouteAndUpdateContext writes the
//     routing_path + routing_decision_source the closure maps to a
//     QueryRouterMetrics::Decision, and itself records that decision. We assert the
//     written fields + the metric the closure reads from them.
//   * ResolveRagFusionConfig : the resolved RagFusionConfig defaults to
//     enabled=false (topic 3) and only the per-request opt-in flips it on — the
//     exact gate the closure's use_rag_fusion computes.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "httplib.h"

#include "cortrix/auth/api_key_auth.h"
#include "cortrix/common/block_header.h"
#include "cortrix/common/block_types.h"
#include "cortrix/id/hash.h"
#include "cortrix/llm/i_llm_client.h"
#include "cortrix/memory/memory_block_adapter.h"
#include "cortrix/query/complexity_config.h"
#include "cortrix/query/heuristic_complexity_backend.h"
#include "cortrix/query/query_complexity_classifier.h"
#include "cortrix/query/query_context.h"
#include "cortrix/query/query_router_metrics.h"
#include "cortrix/query/query_wiring.h"
#include "cortrix/query/rag_fusion_types.h"
#include "cortrix/query/rrf_fusion.h"
#include "cortrix/query/router_error.h"
#include "cortrix/resource/namespace_facade.h"
#include "cortrix/spc/onnx_embedder.h"
#include "cortrix/tenant/permission_service.h"

#include "fake_doc_discovery_deps.h"
#include "mock_llm_client.h"
#include "unit/namespace_authz_test_helper.h"

namespace cortrix::query {
namespace {

using json = nlohmann::json;
using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;

QueryComplexityClassifier MakeClassifier(const ComplexityConfig& cfg = {}) {
    return QueryComplexityClassifier(
        std::make_shared<HeuristicComplexityBackend>(/*reported_confidence=*/0.9f),
        cfg);
}

class QueryWiringTest : public ::testing::Test {
protected:
    void SetUp() override { QueryRouterMetrics::Instance().ResetForTest(); }
};

// ===========================================================================
// ReadRouteOverride -> CX_ERR_F39_FORCE_ROUTE_INVALID
// ===========================================================================

// A bad ?route= override is the F39 permanent error; ctx is left untouched so the
// closure can surface the Agent-friendly 400 without a half-written routing_path.
TEST_F(QueryWiringTest, InvalidRouteOverrideYieldsF39Error) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "anything";
    Status s = classifier.RouteAndUpdateContext(ctx, std::optional<std::string>("banana"));
    ASSERT_FALSE(s.ok());
    EXPECT_EQ(s.code(), StatusCode::kInvalidArgument);
    EXPECT_NE(s.message().find("CX_ERR_F39_FORCE_ROUTE_INVALID"), std::string::npos);
    // ctx untouched on the invalid-override path.
    EXPECT_TRUE(ctx.routing_path.empty());
    EXPECT_TRUE(ctx.routing_decision_source.empty());
}

// Each valid override token is honored verbatim with source = "force_route"
// (the §6.1 step 1 path the closure relies on).
TEST_F(QueryWiringTest, ValidRouteOverridesHonored) {
    for (const char* route : {"simple", "complex", "chat"}) {
        auto classifier = MakeClassifier();
        QueryContext ctx;
        ctx.query = "what is the revenue";
        Status s = classifier.RouteAndUpdateContext(
            ctx, std::optional<std::string>(route));
        ASSERT_TRUE(s.ok()) << route;
        EXPECT_EQ(ctx.routing_path, route);
        EXPECT_EQ(ctx.routing_decision_source, "force_route");
    }
}

// route="auto" is NOT an override — it falls through to the classifier, so the
// resolved path comes from the heuristic, not "force_route".
TEST_F(QueryWiringTest, RouteAutoFallsThroughToClassifier) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "short query";  // < complex threshold, not a greeting -> simple
    Status s = classifier.RouteAndUpdateContext(ctx, std::optional<std::string>("auto"));
    ASSERT_TRUE(s.ok());
    EXPECT_NE(ctx.routing_decision_source, "force_route");
    EXPECT_EQ(ctx.routing_path, "simple");
}

// No override supplied (nullopt) also falls through to the classifier.
TEST_F(QueryWiringTest, NoOverrideUsesClassifier) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "hi";  // greeting -> chat via rule guard
    Status s = classifier.RouteAndUpdateContext(ctx, std::nullopt);
    ASSERT_TRUE(s.ok());
    EXPECT_EQ(ctx.routing_path, "chat");
    EXPECT_EQ(ctx.routing_decision_source, "rule");
}

// The F39 error carries the structured-data key the closure's 400 body needs.
TEST_F(QueryWiringTest, ForceRouteInvalidErrorHasStructuredKey) {
    const auto& keys = RequiredStructuredDataKeys(RouterErrorCode::kForceRouteInvalid);
    ASSERT_EQ(keys.size(), 1u);
    EXPECT_EQ(keys[0], "invalid_route_value");
    EXPECT_STREQ(RouterErrorCodeString(RouterErrorCode::kForceRouteInvalid),
                 "CX_ERR_F39_FORCE_ROUTE_INVALID");
}

// ===========================================================================
// DecisionOf : routing_path/source -> QueryRouterMetrics::Decision
// ===========================================================================
//
// These reproduce the DecisionOf truth table at the source of truth: the values
// RouteAndUpdateContext writes, plus the metric it records. The closure calls
// DecisionOf(qctx.routing_path, qctx.routing_decision_source) on exactly these.

// A force_route="simple" => routing_path "simple", which DecisionOf maps to kSimple
// (and RouteAndUpdateContext records it).
TEST_F(QueryWiringTest, DecisionSimpleRecorded) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "q";
    ASSERT_TRUE(classifier.RouteAndUpdateContext(
                    ctx, std::optional<std::string>("simple")).ok());
    EXPECT_EQ(ctx.routing_path, "simple");
    EXPECT_EQ(QueryRouterMetrics::Instance().DecisionCount(
                  QueryRouterMetrics::Decision::kSimple), 1u);
}

// A greeting routes to chat (source "rule") => DecisionOf maps to kChat.
TEST_F(QueryWiringTest, DecisionChatRecorded) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "thanks";
    ASSERT_TRUE(classifier.RouteAndUpdateContext(ctx, std::nullopt).ok());
    EXPECT_EQ(ctx.routing_path, "chat");
    EXPECT_EQ(QueryRouterMetrics::Instance().DecisionCount(
                  QueryRouterMetrics::Decision::kChat), 1u);
}

// A force_route="complex" => routing_path "complex" => kComplex.
TEST_F(QueryWiringTest, DecisionComplexRecorded) {
    auto classifier = MakeClassifier();
    QueryContext ctx;
    ctx.query = "q";
    ASSERT_TRUE(classifier.RouteAndUpdateContext(
                    ctx, std::optional<std::string>("complex")).ok());
    EXPECT_EQ(ctx.routing_path, "complex");
    EXPECT_EQ(QueryRouterMetrics::Instance().DecisionCount(
                  QueryRouterMetrics::Decision::kComplex), 1u);
}

// A fail-safe source (classifier unavailable) => DecisionOf returns kFallback. We
// force the L2 path by injecting a NULL backend (IsAvailable()==false).
TEST_F(QueryWiringTest, DecisionFallbackOnUnavailableBackend) {
    QueryComplexityClassifier classifier(/*backend=*/nullptr, ComplexityConfig{});
    QueryContext ctx;
    ctx.query = "some retrievable question text";
    ASSERT_TRUE(classifier.RouteAndUpdateContext(ctx, std::nullopt).ok());
    EXPECT_EQ(ctx.routing_path, "complex");  // fail-safe to Complex
    EXPECT_EQ(ctx.routing_decision_source, "classifier_unavailable");
    // DecisionOf maps this source -> kFallback (the §10 fallback bucket).
    EXPECT_EQ(QueryRouterMetrics::Instance().DecisionCount(
                  QueryRouterMetrics::Decision::kFallback), 1u);
}

// The Decision enum label strings the metric renderer uses (the closure's bucket
// names) are stable.
TEST_F(QueryWiringTest, DecisionLabelStringsStable) {
    EXPECT_STREQ(ToString(QueryRouterMetrics::Decision::kSimple), "simple");
    EXPECT_STREQ(ToString(QueryRouterMetrics::Decision::kComplex), "complex");
    EXPECT_STREQ(ToString(QueryRouterMetrics::Decision::kChat), "chat");
    EXPECT_STREQ(ToString(QueryRouterMetrics::Decision::kFallback), "fallback");
}

// ===========================================================================
// ResolveRagFusionConfig : default-off + per-request opt-in semantics
// ===========================================================================

// The closure's ResolveRagFusionConfig starts from a default RagFusionConfig
// (enabled=false, topic 3) and only flips enabled when the request opts in. We pin
// the default the resolver builds on.
TEST_F(QueryWiringTest, RagFusionConfigDefaultsDisabled) {
    RagFusionConfig cfg;  // exactly what ResolveRagFusionConfig starts with
    EXPECT_FALSE(cfg.enabled);
    EXPECT_EQ(cfg.variant_count, 3);  // topic 1 N=3 default kept
    EXPECT_EQ(cfg.rrf_k, 60);
    EXPECT_EQ(cfg.candidate_multiplier, 1);
    EXPECT_EQ(cfg.max_candidates, 50);
    EXPECT_FALSE(cfg.final_rerank);
    EXPECT_EQ(cfg.activation_policy, "always");
    EXPECT_NEAR(cfg.activation_score_margin, 0.0f, 1e-6f);
    EXPECT_EQ(cfg.activation_min_results, 2);
}

// (Removed: RagFusionGateOffWhenConfigDisabled + RagFusionGateOnWhenEnabledComplexAndLlm
// re-implemented the closure's gate expression on string/bool literals inside
// the test — `std::string("complex") == "complex"` cannot fail and the real
// closure never ran. The gate is now pinned on the PRODUCTION closure by the
// QueryWiringHttpCoverage live tests below: gate-on inside
// RequestMatrixExercisesProductionClosure (rag_fusion.active=true), gate-off
// per leg in RagFusionGateStaysOffOnSimpleRouteAndWithoutOptIn, and the [R7]
// null-LLM leg in RagFusionGateOffWithoutLlm.)

// ValidateRagFusionConfig accepts the default and rejects an out-of-range count
// (the config the resolver hands downstream must be valid).
TEST_F(QueryWiringTest, RagFusionConfigValidation) {
    RagFusionConfig ok;
    EXPECT_TRUE(ValidateRagFusionConfig(ok));
    RagFusionConfig bad;
    bad.variant_count = 99;  // > [1,10]
    std::string field, range;
    EXPECT_FALSE(ValidateRagFusionConfig(bad, &field, &range));
    EXPECT_EQ(field, "variant_count");
}

TEST_F(QueryWiringTest, RagFusionConfigValidationRejectsExpandedCandidateBounds) {
    RagFusionConfig bad_multiplier;
    bad_multiplier.candidate_multiplier = kRagFusionCandidateMultiplierMax + 1;
    std::string field, range;
    EXPECT_FALSE(ValidateRagFusionConfig(bad_multiplier, &field, &range));
    EXPECT_EQ(field, "candidate_multiplier");

    RagFusionConfig bad_candidates;
    bad_candidates.max_candidates = kRagFusionMaxCandidatesMax + 1;
    EXPECT_FALSE(ValidateRagFusionConfig(bad_candidates, &field, &range));
    EXPECT_EQ(field, "max_candidates");

    RagFusionConfig bad_policy;
    bad_policy.activation_policy = "sometimes";
    EXPECT_FALSE(ValidateRagFusionConfig(bad_policy, &field, &range));
    EXPECT_EQ(field, "activation_policy");
}

// v1.0.13 fusion-policy knobs: bounds enforced, edge values accepted.
TEST_F(QueryWiringTest, RagFusionConfigValidationFusionPolicyBounds) {
    std::string field, range;

    RagFusionConfig bad_original;
    bad_original.fusion_original_weight = 0.0f;  // < 0.1 floor
    EXPECT_FALSE(ValidateRagFusionConfig(bad_original, &field, &range));
    EXPECT_EQ(field, "fusion_original_weight");

    RagFusionConfig bad_variant;
    bad_variant.fusion_variant_weight = kRagFusionFusionWeightMax + 1.0f;
    EXPECT_FALSE(ValidateRagFusionConfig(bad_variant, &field, &range));
    EXPECT_EQ(field, "fusion_variant_weight");

    RagFusionConfig bad_anchor;
    bad_anchor.fusion_anchor_max = kRagFusionAnchorMaxMax + 1;
    EXPECT_FALSE(ValidateRagFusionConfig(bad_anchor, &field, &range));
    EXPECT_EQ(field, "fusion_anchor_max");

    RagFusionConfig edges;  // 0-weight variants + no anchor are both legal
    edges.fusion_variant_weight = 0.0f;
    edges.fusion_anchor_max = 0;
    EXPECT_TRUE(ValidateRagFusionConfig(edges));
}

// Exercise the public production assembly rather than mirroring its anonymous
// helpers. The fixture is fully offline: it uses a stub embedder, a real temporary
// namespace store, deterministic in-memory index hits, and a scripted LLM double.
class QueryWiringHttpCoverage : public ::testing::Test {
protected:
    static constexpr const char* kNamespace = "query-wiring-unit";
    static constexpr const char* kNoAuthUser = "default";

    void SetUp() override {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        harness_ = std::make_unique<cortrix::doc_summary::test::DiscoveryPoolHarness>(
            std::filesystem::temp_directory_path() /
            ("query_wiring_http_" + std::to_string(stamp)));
        ASSERT_TRUE(harness_->Admit(kNamespace).ok());

        embedder_ = std::make_unique<cortrix::OnnxEmbedder>("", 128);
        ASSERT_TRUE(embedder_->Init().ok());
        fusion_ = std::make_unique<RRFFusion>(60);
        permission_ = std::make_unique<cortrix::tenant::PermissionService>(nullptr);

        ASSERT_NO_FATAL_FAILURE(SeedDocuments());
        ASSERT_NO_FATAL_FAILURE(SeedUserFacts());

        llm_ = std::make_shared<NiceMock<cortrix::llm::MockLlmClient>>();
        ON_CALL(*llm_, Chat(_, _))
            .WillByDefault(Invoke([](const std::string& prompt,
                                     const cortrix::llm::LlmCallConfig& config) {
                cortrix::llm::ChatCompletionResponse response;
                response.status = Status::Ok();
                response.model = config.model;
                response.finish_reason = "stop";
                if (prompt.find("degrade path") != std::string::npos) {
                    response.content = "{invalid-json";
                } else if (config.model == "unit-variant-model") {
                    response.content =
                        R"({"variants":[{"strategy":"paraphrase","query":"semantic memory"},{"strategy":"subquery","query":"agent context"}]})";
                } else {
                    response.content = R"({"ranking":[2,1]})";
                }
                response.content_length = static_cast<int>(response.content.size());
                return response;
            }));

        auth_.set_enabled(false);
        server_ = std::make_unique<httplib::Server>();
        wiring_ = std::make_unique<CrossNsQueryWiring>(
            harness_->ipool(), *embedder_, *fusion_, *permission_,
            /*sparse_registry=*/nullptr, llm_, /*engine_instr=*/nullptr,
            /*reranker_model_dir=*/"",
            /*query_complexity_model_dir=*/"/definitely/missing/query-complexity",
            /*candidate_multiplier=*/3, /*max_candidates=*/50,
            /*reranker_execution_provider=*/"cpu");
        ASSERT_TRUE(wiring_->IsReady());
        wiring_->Register(*server_, auth_);

        port_ = server_->bind_to_any_port("127.0.0.1");
        ASSERT_GT(port_, 0);
        server_thread_ = std::thread([this] { server_->listen_after_bind(); });

        httplib::Client client("127.0.0.1", port_);
        bool connected = false;
        for (int i = 0; i < 50; ++i) {
            if (client.Get("/__query_wiring_ready_probe")) {
                connected = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        ASSERT_TRUE(connected);
    }

    void TearDown() override {
        if (server_) server_->stop();
        if (server_thread_.joinable()) server_thread_.join();
    }

    void SeedDocuments() {
        const std::string metadata =
            json{{"status", "generated"},
                 {"keywords", json::array({"semantic", "memory"})},
                 {"topics", json::array({"agent context"})},
                 {"one_liner", "A deterministic query wiring fixture"}}
                .dump();
        const uint64_t first = harness_->SeedDocSummaryBlock(
            kNamespace, "doc-query-wiring-1", "Semantic memory stays near agents.",
            metadata);
        const uint64_t second = harness_->SeedDocSummaryBlock(
            kNamespace, "doc-query-wiring-2", "Agent context supports retrieval.",
            metadata);
        ASSERT_NE(harness_->fake_index(), nullptr);
        harness_->fake_index()->set_search_result({{first, 0.1f}, {second, 0.2f}});
    }

    void SeedUserFacts() {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNamespace);
        ASSERT_TRUE(facade.Acquire().ok());
        cortrix::memory::MemoryBlockAdapter adapter(facade.store(), nullptr, nullptr);
        for (int i = 1; i <= 3; ++i) {
            cortrix::memory::MemoryBlockRecord record;
            record.block_id = "01QUERYFACT" + std::to_string(i);
            record.user_id = kNoAuthUser;
            record.content = "query wiring fact " + std::to_string(i);
            record.metadata_json = {
                {"memory_type", i == 2 ? "preference" : "fact"},
                {"status", "active"},
                {"user_id", kNoAuthUser},
                {"created_at", "2026-07-21T00:00:0" + std::to_string(i) + "Z"},
                {"confidence", 0.8 + 0.01 * i},
            };
            ASSERT_TRUE(adapter.InsertMemoryBlock(record).ok());
        }
    }

    // Two documents, one child block each, each child linked to its OWN parent, all
    // in the real facade store. Separate documents on purpose: under granularity=auto
    // the hybrid fuse keeps one representative per document, which would collapse two
    // children of the same document before the expansion is ever reached.
    //
    // The parents are different sizes so a byte cap can be aimed between them, and
    // their text is distinguishable so the assertions can say WHICH parent arrived.
    void SeedChildBlocksWithParents() {
        cortrix::resource::NamespaceFacade facade(harness_->ipool(), kNamespace);
        ASSERT_TRUE(facade.Acquire().ok());
        cortrix::CortrixStore& store = facade.store();

        for (int i = 1; i <= 2; ++i) {
            const std::string n = std::to_string(i);
            cortrix::CortrixDoc d;
            d.source_type = "unit";
            d.source_path = "parent-expansion-" + n + ".md";
            ASSERT_EQ(store.doc_create(d), 0);

            cortrix::CortrixParent p;
            p.parent_id = "01HXPARENTEXPAND000000000" + n;
            p.doc_id = d.doc_id;
            p.namespace_id = kNamespace;
            // 40 and 80 bytes: a cap of 60 admits the first and refuses the second.
            p.parent_text = std::string(i == 1 ? 40u : 80u, i == 1 ? 'A' : 'B');
            p.token_count = 10 * i;
            p.byte_offset_start = 1000 * i;
            p.byte_offset_end = p.byte_offset_start +
                                static_cast<int64_t>(p.parent_text.size());
            ASSERT_EQ(store.parent_insert(p), 0);

            cortrix::CortrixBlock b;
            b.doc_id = d.doc_id;
            b.chunk_index = 0;
            b.block_type = cortrix::kBlockFile;
            b.processing_level = cortrix::kLevelL2;
            b.child_id = "01HXCHILDEXPAND0000000000" + n;
            // The query path resolves a child by HashChildIdToBlockId(child_id), so the
            // seeded row has to carry that exact block_id rather than a rowid.
            b.block_id = cortrix::id::HashChildIdToBlockId(b.child_id);
            b.parent_id = p.parent_id;
            b.content_text = "semantic memory expansion marker " + n;
            b.data = cortrix::BlockBuild(cortrix::kBlockFile, cortrix::kLevelL2,
                                         b.content_text, "", "", 0, 0);
            ASSERT_EQ(store.block_insert(b), 0);
            seeded_child_ids_.push_back(b.child_id);
        }
    }

    std::vector<std::string> seeded_child_ids_;

    json BaseBody() const {
        return json{{"query", "semantic memory for agents"},
                    {"namespaces", json::array({kNamespace})},
                    {"top_k", 2}};
    }

    httplib::Result PostJson(const std::string& path, const json& body) const {
        httplib::Client client("127.0.0.1", port_);
        return client.Post(path, body.dump(), "application/json");
    }

    std::unique_ptr<cortrix::doc_summary::test::DiscoveryPoolHarness> harness_;
    std::unique_ptr<cortrix::OnnxEmbedder> embedder_;
    std::unique_ptr<RRFFusion> fusion_;
    std::unique_ptr<cortrix::tenant::PermissionService> permission_;
    std::shared_ptr<NiceMock<cortrix::llm::MockLlmClient>> llm_;
    ApiKeyAuth auth_;
    std::unique_ptr<httplib::Server> server_;
    std::unique_ptr<CrossNsQueryWiring> wiring_;
    std::thread server_thread_;
    int port_ = -1;
};

// --- Parent-expansion controls over HTTP ---------------------------------------
//
// These controls are a safety limit, so a malformed value must be REPORTED, never
// quietly coerced. The dangerous coercion is specific: std::stoi stops at the first
// non-digit, so `parent_max_bytes=0.5` would parse as 0 — and 0 means "no byte cap",
// which turns a typo into the cap being switched off.
// --- The expansion must follow the FINAL ordering, over HTTP ---------------------
//
// The defect: expansion used to be chosen inside a namespace, before the LLM listwise
// rerank re-ordered the results. With parent_expand_top_k=1 the caller's top hit could
// therefore arrive with no parent text while the demoted one carried it, and the budget
// pass could not repair it — clearing text is all it can do.
//
// This drives the real route end to end (real store, real blocks and parents, real
// rerank stage) rather than the pure helpers, because what broke was WHERE the
// resolution ran, not what it computed. The fixture's mock LLM answers the listwise
// rerank with {"ranking":[2,1]}, i.e. it swaps the two results.
// Error bodies from the production query route carry the same request_id as the
// X-Request-Id header, plus a timestamp: both the handler's parse-fault body and a
// cross-namespace error raised while authorizing the namespaces.
TEST_F(QueryWiringHttpCoverage, ErrorBodiesCarryRequestIdAndTimestamp) {
    httplib::Client client("127.0.0.1", port_);
    json too_many = json::array();  // over the per-query namespace cap
    for (int i = 0; i < 500; ++i) too_many.push_back("ns-" + std::to_string(i));
    const json bodies[] = {
        json{{"namespaces", json::array({kNamespace})}},  // no query text
        json{{"query", "semantic memory"}, {"namespaces", too_many}},
    };
    for (const auto& body : bodies) {
        auto res = client.Post("/api/v1/query", body.dump(), "application/json");
        ASSERT_TRUE(res);
        ASSERT_GE(res->status, 400) << body.dump() << " -> " << res->body;
        const std::string header = res->get_header_value("X-Request-Id");
        ASSERT_FALSE(header.empty());
        EXPECT_EQ(res->get_header_value_count("X-Request-Id"), 1u) << body.dump();
        const json j = json::parse(res->body);
        ASSERT_TRUE(j.contains("error")) << res->body;
        EXPECT_EQ(j["error"].value("request_id", ""), header) << res->body;
        EXPECT_TRUE(j["error"].contains("timestamp")) << res->body;
    }
}

TEST_F(QueryWiringHttpCoverage, RerankOffReportsCragNotEvaluatedWithoutTrimming) {
    json body = BaseBody();
    body["route"] = "complex";
    body["rerank"] = false;
    body["crag"] = false;
    body["explain"] = true;
    auto baseline = PostJson("/api/v1/query", body);
    ASSERT_TRUE(baseline);
    ASSERT_EQ(baseline->status, 200) << baseline->body;
    const json baseline_json = json::parse(baseline->body);
    ASSERT_EQ(baseline_json["results"].size(), 2u);
    EXPECT_FALSE(baseline_json["meta"].contains("crag_verdict"));
    EXPECT_FALSE(baseline_json["meta"].contains("crag_action"));
    EXPECT_EQ(baseline_json["explain"]["crag_verdict"], "");
    EXPECT_EQ(baseline_json["explain"]["crag_score"], 0.0f);

    body["crag"] = true;
    auto response = PostJson("/api/v1/query", body);
    ASSERT_TRUE(response);
    ASSERT_EQ(response->status, 200) << response->body;
    const json parsed = json::parse(response->body);
    EXPECT_EQ(parsed["meta"]["crag_verdict"], "not_evaluated");
    EXPECT_FALSE(parsed["meta"].contains("crag_action"));
    EXPECT_EQ(parsed["results"], baseline_json["results"]);
    EXPECT_EQ(parsed["explain"]["crag_verdict"], "not_evaluated");
    EXPECT_FALSE(parsed["explain"].contains("crag_score"));

    body["route"] = "simple";
    auto skipped = PostJson("/api/v1/query", body);
    ASSERT_TRUE(skipped);
    ASSERT_EQ(skipped->status, 200) << skipped->body;
    const json skipped_json = json::parse(skipped->body);
    EXPECT_FALSE(skipped_json["meta"].contains("crag_verdict"));
    EXPECT_FALSE(skipped_json["meta"].contains("crag_action"));
    EXPECT_EQ(skipped_json["explain"]["crag_verdict"], "");
    EXPECT_EQ(skipped_json["explain"]["crag_score"], 0.0f);
}

TEST_F(QueryWiringHttpCoverage, ParentExpansionFollowsTheListwiseRerankOrder) {
    ASSERT_NO_FATAL_FAILURE(SeedChildBlocksWithParents());

    auto query = [this](bool llm_rerank, int max_bytes, json* out) {
        json body = BaseBody();
        body["query"] = "semantic memory expansion marker";
        body["granularity"] = "chunk";
        body["rerank"] = false;  // keep the local cross-encoder out of the ordering
        body["top_k"] = 2;
        body["include_parent"] = true;
        body["parent_expand_top_k"] = 1;
        body["parent_max_bytes"] = max_bytes;
        if (llm_rerank) {
            body["llm_rerank"] = true;
            body["llm_rerank_config"] = {{"enabled", true},    {"top_n", 2},
                                         {"max_doc_chars", 200}, {"timeout_ms", 5000},
                                         {"model", "unit-rerank-model"}, {"locale", "en"},
                                         {"consensus_runs", 1}};
        }
        auto response = PostJson("/api/v1/query", body);
        ASSERT_TRUE(response);
        ASSERT_EQ(response->status, 200) << response->body;
        *out = json::parse(response->body, nullptr, /*allow_exceptions=*/false);
        ASSERT_FALSE(out->is_discarded()) << response->body;
    };

    // Exactly one result carries parent text, it is the FIRST one, and the text belongs
    // to that result's own child.
    auto expect_expanded_head_only = [](const json& body, std::string* head_child,
                                        std::string* head_parent_text) {
        ASSERT_TRUE(body.contains("results")) << body.dump();
        ASSERT_EQ(body["results"].size(), 2u) << body.dump();
        const auto& head = body["results"][0];
        const auto& tail = body["results"][1];

        ASSERT_TRUE(head.contains("parent_content")) << body.dump();
        const std::string text = head["parent_content"].get<std::string>();
        ASSERT_FALSE(text.empty()) << "the hit the caller sees first must carry the parent";
        // Which parent arrived is derivable from its own text, so this cannot pass by
        // accidentally reading the other document's span.
        const bool is_first_doc = text == std::string(40, 'A');
        const bool is_second_doc = text == std::string(80, 'B');
        EXPECT_TRUE(is_first_doc || is_second_doc) << text.size();
        // Expansion metadata must describe THAT span, not the other one.
        EXPECT_EQ(head["metadata"]["parent_token_count"], is_first_doc ? "10" : "20");
        EXPECT_EQ(head["metadata"]["parent_byte_start"], is_first_doc ? "1000" : "2000");

        EXPECT_TRUE(!tail.contains("parent_content") ||
                    tail["parent_content"].get<std::string>().empty())
            << "depth 1 must not expand the second result";
        EXPECT_EQ(tail["metadata"].count("parent_byte_start"), 0u)
            << "no span metadata without the span";
        *head_child = head["child_id"].get<std::string>();
        *head_parent_text = text;
    };

    json plain;
    ASSERT_NO_FATAL_FAILURE(query(/*llm_rerank=*/false, /*max_bytes=*/1024, &plain));
    std::string plain_child;
    std::string plain_text;
    ASSERT_NO_FATAL_FAILURE(expect_expanded_head_only(plain, &plain_child, &plain_text));

    json swapped;
    ASSERT_NO_FATAL_FAILURE(query(/*llm_rerank=*/true, /*max_bytes=*/1024, &swapped));
    std::string swapped_child;
    std::string swapped_text;
    ASSERT_NO_FATAL_FAILURE(
        expect_expanded_head_only(swapped, &swapped_child, &swapped_text));

    // The rerank reversed the pair, so a different child leads — and the parent text
    // moved with it. Before the fix the text stayed on the demoted result.
    EXPECT_NE(plain_child, swapped_child)
        << "the mock listwise rerank returns [2,1]; the order should have changed";
    EXPECT_NE(plain_text, swapped_text)
        << "the expansion must follow the promoted hit, not stay on the demoted one";
}

// The byte bound is enforced against the response. A cap below the leading parent
// expands nothing rather than emitting a truncated span.
TEST_F(QueryWiringHttpCoverage, ParentExpansionHonoursTheByteBoundOverHttp) {
    ASSERT_NO_FATAL_FAILURE(SeedChildBlocksWithParents());

    json body = BaseBody();
    body["query"] = "semantic memory expansion marker";
    body["granularity"] = "chunk";
    body["rerank"] = false;
    body["top_k"] = 2;
    body["include_parent"] = true;
    body["parent_expand_top_k"] = 2;
    body["parent_max_bytes"] = 20;  // smaller than either parent (40 and 80 bytes)

    auto response = PostJson("/api/v1/query", body);
    ASSERT_TRUE(response);
    ASSERT_EQ(response->status, 200) << response->body;
    const json parsed = json::parse(response->body);
    ASSERT_EQ(parsed["results"].size(), 2u) << response->body;
    for (const auto& r : parsed["results"]) {
        EXPECT_TRUE(!r.contains("parent_content") ||
                    r["parent_content"].get<std::string>().empty())
            << "no parent fits in 20 bytes, so none may be sent";
        EXPECT_EQ(r["metadata"].count("parent_byte_start"), 0u);
    }
}

// The depth control reaches the server as an unbounded int. INT_MAX is a legal value
// meaning "expand everything you return", so it must be SERVED, not rejected -- and
// serving it must not let the request size an allocation. Over HTTP because that is
// the surface an unbounded value actually arrives on.
TEST_F(QueryWiringHttpCoverage, ParentExpansionDepthAtIntMaxIsServedAndBounded) {
    ASSERT_NO_FATAL_FAILURE(SeedChildBlocksWithParents());

    json body = BaseBody();
    body["query"] = "semantic memory expansion marker";
    body["granularity"] = "chunk";
    body["rerank"] = false;
    body["top_k"] = 2;
    body["include_parent"] = true;
    body["parent_expand_top_k"] = 2147483647;  // INT_MAX
    body["parent_max_bytes"] = 1024;

    auto response = PostJson("/api/v1/query", body);
    ASSERT_TRUE(response);
    ASSERT_EQ(response->status, 200) << response->body;
    const json parsed = json::parse(response->body);
    ASSERT_EQ(parsed["results"].size(), 2u) << response->body;
    // "Expand everything" with both parents inside the byte budget means both carry
    // text; the depth is honoured, it is only the allocation that is bounded.
    for (const auto& r : parsed["results"]) {
        EXPECT_FALSE(r["parent_content"].get<std::string>().empty()) << response->body;
    }
}

// Same boundary with nothing to expand: a response that selects no targets must not
// size anything off the requested depth either.
TEST_F(QueryWiringHttpCoverage, ParentExpansionDepthAtIntMaxWithNoExpandableResults) {
    json body = BaseBody();  // the fixture's doc-summary hits carry no parent_id
    body["granularity"] = "doc";
    body["include_parent"] = true;
    body["parent_expand_top_k"] = 2147483647;  // INT_MAX
    body["parent_max_bytes"] = 1024;

    auto response = PostJson("/api/v1/query", body);
    ASSERT_TRUE(response);
    ASSERT_EQ(response->status, 200) << response->body;
    const json parsed = json::parse(response->body);
    for (const auto& r : parsed["results"]) {
        EXPECT_TRUE(r["parent_content"].get<std::string>().empty()) << response->body;
    }
}

TEST_F(QueryWiringHttpCoverage, ParentExpansionControlsRejectMalformedValues) {
    auto expect_400 = [this](const std::string& path, const json& body) {
        auto response = PostJson(path, body);
        ASSERT_TRUE(response) << path;
        EXPECT_EQ(response->status, 400) << path << "\n" << response->body;
        const json err = json::parse(response->body, nullptr, false);
        ASSERT_FALSE(err.is_discarded()) << response->body;
        ASSERT_TRUE(err.contains("error")) << response->body;
        EXPECT_EQ(err["error"]["code"], "INVALID_ARGUMENT") << response->body;
    };

    json opted_in = BaseBody();
    opted_in["include_parent"] = true;
    opted_in["parent_expand_top_k"] = 1;

    // A fractional byte cap must not degrade to 0 ("no cap").
    expect_400("/api/v1/query?parent_max_bytes=0.5", opted_in);
    // Trailing characters are not a number.
    expect_400("/api/v1/query?parent_max_bytes=100abc", opted_in);
    expect_400("/api/v1/query?parent_expand_top_k=2x", opted_in);
    // A lone sign is not a number either.
    expect_400("/api/v1/query?parent_expand_top_k=-", opted_in);
    // Beyond a 32-bit signed integer: reported, not wrapped into something plausible.
    expect_400("/api/v1/query?parent_max_bytes=99999999999999", opted_in);

    json body_fractional = BaseBody();
    body_fractional["include_parent"] = true;
    body_fractional["parent_expand_top_k"] = 1;
    body_fractional["parent_max_bytes"] = 0.5;  // a JSON number, but not an integer
    expect_400("/api/v1/query", body_fractional);

    json body_out_of_range = BaseBody();
    body_out_of_range["include_parent"] = true;
    body_out_of_range["parent_expand_top_k"] = 99999999999999LL;
    expect_400("/api/v1/query", body_out_of_range);

    json negative = BaseBody();
    negative["include_parent"] = true;
    negative["parent_expand_top_k"] = -1;
    expect_400("/api/v1/query", negative);

    // Opting in without stating the bound: the API asks rather than inventing one.
    json no_bound = BaseBody();
    no_bound["include_parent"] = true;
    expect_400("/api/v1/query", no_bound);

    // The accepted shape still works, so the guards above are not simply rejecting
    // everything.
    json valid = BaseBody();
    valid["include_parent"] = true;
    valid["parent_expand_top_k"] = 1;
    valid["parent_max_bytes"] = 4096;
    auto ok = PostJson("/api/v1/query", valid);
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->status, 200) << ok->body;
}

TEST_F(QueryWiringHttpCoverage, RequestMatrixExercisesProductionClosure) {
    auto expect_status = [this](const std::string& path, const json& body, int status,
                                const char* expected_code = nullptr) {
        auto response = PostJson(path, body);
        ASSERT_TRUE(response) << path;
        EXPECT_EQ(response->status, status) << path << "\n" << response->body;
        if (status >= 400) {
            const json error_body = json::parse(
                response->body, /*callback=*/nullptr, /*allow_exceptions=*/false);
            ASSERT_FALSE(error_body.is_discarded()) << path << "\n" << response->body;
            ASSERT_TRUE(error_body.contains("error")) << path << "\n" << response->body;
            ASSERT_TRUE(error_body["error"].contains("code"))
                << path << "\n" << response->body;
            ASSERT_TRUE(error_body["error"]["code"].is_string())
                << path << "\n" << response->body;
            const std::string actual_code =
                error_body["error"]["code"].get<std::string>();
            if (expected_code != nullptr) {
                EXPECT_EQ(actual_code, expected_code) << path << "\n" << response->body;
            } else {
                EXPECT_FALSE(actual_code.empty());
            }
        }
    };

    {
        httplib::Client client("127.0.0.1", port_);
        auto response = client.Post("/api/v1/query", "{not-json", "application/json");
        ASSERT_TRUE(response);
        EXPECT_EQ(response->status, 400) << response->body;
        const json error_body = json::parse(response->body);
        ASSERT_TRUE(error_body["error"].contains("code"));
        ASSERT_TRUE(error_body["error"]["code"].is_string());
        EXPECT_EQ(error_body["error"]["code"], "INVALID_ARGUMENT");
    }

    json invalid_granularity = BaseBody();
    invalid_granularity["granularity"] = "invalid";
    expect_status("/api/v1/query", invalid_granularity, 400, "INVALID_ARGUMENT");
    expect_status("/api/v1/query?granularity=invalid", BaseBody(), 400,
                  "INVALID_ARGUMENT");

    json invalid_crag = BaseBody();
    invalid_crag["crag"] = "yes";
    expect_status("/api/v1/query", invalid_crag, 400, "INVALID_ARGUMENT");
    expect_status("/api/v1/query?crag=maybe", BaseBody(), 400,
                  "INVALID_ARGUMENT");

    json invalid_route = BaseBody();
    invalid_route["route"] = "invalid";
    expect_status("/api/v1/query", invalid_route, 400,
                  "CX_ERR_F39_FORCE_ROUTE_INVALID");
    expect_status("/api/v1/query?route=invalid", BaseBody(), 400,
                  "CX_ERR_F39_FORCE_ROUTE_INVALID");

    json chat = BaseBody();
    chat["query"] = "hi";
    chat["route"] = "chat";
    chat["namespaces"] = json::array({kNamespace, "missing-query-wiring-ns"});
    auto chat_response = PostJson("/api/v1/query", chat);
    ASSERT_TRUE(chat_response);
    ASSERT_EQ(chat_response->status, 200) << chat_response->body;
    const json chat_json = json::parse(chat_response->body);
    ASSERT_EQ(chat_json["results"].size(), 2u);
    EXPECT_EQ(chat_json["meta"]["via_path"], "chat_memory_only");
    EXPECT_EQ(chat_json["results"][0]["content"], "query wiring fact 3");
    EXPECT_EQ(chat_json["meta"]["namespaces_failed"].size(), 1u) << chat_response->body;

    json rich = BaseBody();
    rich["query"] = "compare semantic memory and agent context in detail";
    rich["route"] = "complex";
    rich["granularity"] = "both";
    rich["rerank"] = true;
    rich["crag"] = true;
    rich["explain"] = true;
    rich["locale"] = "en";
    rich["search_config"] = {{"enable_vector", true},
                              {"enable_bm25", true},
                              {"enable_sparse", true}};
    rich["filter"] = {{"source", "unit"}, {"ignored_non_string", 7}};
    rich["rag_fusion"] = true;
    rich["rag_fusion_config"] = {
        {"enabled", true},
        {"variant_count", 2},
        {"rrf_k", 60},
        {"timeout_ms", 5000},
        {"locale", "en"},
        {"model", "unit-variant-model"},
        {"candidate_multiplier", 2},
        {"max_candidates", 20},
        {"final_rerank", false},
        {"activation_policy", "always"},
        {"activation_score_margin", 0.1},
        {"activation_min_results", 2},
        {"fusion_original_weight", 1.7},
        {"fusion_variant_weight", 0.5},
        {"fusion_anchor_max", 2},
    };
    rich["llm_rerank"] = true;
    rich["llm_rerank_config"] = {
        {"enabled", true},
        {"top_n", 2},
        {"max_doc_chars", 200},
        {"timeout_ms", 5000},
        {"model", "unit-rerank-model"},
        {"locale", "en"},
        {"consensus_runs", 1},
    };

    const std::string rich_params =
        "/api/v1/query?route=complex&granularity=both&explain=1&crag=true"
        "&rag_fusion=1&locale=zh&rag_fusion_candidate_multiplier=2"
        "&rag_fusion_max_candidates=20&rag_fusion_final_rerank=false"
        "&rag_fusion_activation_policy=always&rag_fusion_activation_score_margin=0.1"
        "&rag_fusion_activation_min_results=2&llm_rerank=1&llm_rerank_top_n=2"
        "&llm_rerank_model=unit-param-model&llm_rerank_timeout_ms=5000"
        "&llm_rerank_consensus_runs=1";
    auto rich_response = PostJson(rich_params, rich);
    ASSERT_TRUE(rich_response);
    ASSERT_EQ(rich_response->status, 200) << rich_response->body;
    const json rich_json = json::parse(rich_response->body);
    ASSERT_TRUE(rich_json.contains("results"));
    ASSERT_FALSE(rich_json["results"].empty()) << rich_response->body;
    EXPECT_LE(rich_json["results"].size(), 2u) << rich_response->body;
    ASSERT_TRUE(rich_json.contains("explain"));
    EXPECT_EQ(rich_json["explain"]["granularity"], "both");
    const auto& rich_features = rich_json["explain"]["llm_dependent_features"];
    const auto& rich_rag_fusion = rich_features["rag_fusion"];
    const auto& rich_llm_rerank = rich_features["llm_rerank"];
    EXPECT_TRUE(rich_rag_fusion["active"].get<bool>());
    EXPECT_FALSE(rich_rag_fusion["degraded"].get<bool>());
    EXPECT_EQ(rich_rag_fusion["variant_count"], 3);
    EXPECT_TRUE(rich_llm_rerank["active"].get<bool>());
    EXPECT_FALSE(rich_llm_rerank["degraded"].get<bool>());
    EXPECT_EQ(rich_llm_rerank["votes_ok"], 1);

    json degraded = rich;
    degraded["query"] = "degrade path";
    auto degraded_response = PostJson(rich_params, degraded);
    ASSERT_TRUE(degraded_response);
    ASSERT_EQ(degraded_response->status, 200) << degraded_response->body;
    const json degraded_json = json::parse(degraded_response->body);
    ASSERT_TRUE(degraded_json.contains("explain"));
    const auto& degraded_features =
        degraded_json["explain"]["llm_dependent_features"];
    const auto& degraded_rag_fusion = degraded_features["rag_fusion"];
    const auto& degraded_llm_rerank = degraded_features["llm_rerank"];
    EXPECT_TRUE(degraded_rag_fusion["active"].get<bool>());
    EXPECT_TRUE(degraded_rag_fusion["degraded"].get<bool>());
    ASSERT_TRUE(degraded_rag_fusion.contains("degrade_reason"));
    EXPECT_FALSE(degraded_rag_fusion["degrade_reason"].get<std::string>().empty());
    EXPECT_TRUE(degraded_llm_rerank["active"].get<bool>());
    EXPECT_TRUE(degraded_llm_rerank["degraded"].get<bool>());
    ASSERT_TRUE(degraded_llm_rerank.contains("degrade_reason"));
    EXPECT_FALSE(degraded_llm_rerank["degrade_reason"].get<std::string>().empty());

    json invalid_rag = BaseBody();
    invalid_rag["route"] = "complex";
    invalid_rag["rag_fusion_config"] = {{"variant_count", 99}};
    expect_status("/api/v1/query", invalid_rag, 400,
                  "CX_ERR_RAG_FUSION_CONFIG_INVALID");

    json invalid_llm = BaseBody();
    invalid_llm["route"] = "complex";
    invalid_llm["llm_rerank_config"] = {{"top_n", 1}};
    expect_status("/api/v1/query", invalid_llm, 400,
                  "CX_ERR_LLM_RERANK_CONFIG_INVALID");

    const std::string bad_numeric_params =
        "/api/v1/query?route=complex&granularity=both&crag=true&explain=1"
        "&rag_fusion=1&llm_rerank=1"
        "&rag_fusion_candidate_multiplier=bad&rag_fusion_max_candidates=bad"
        "&rag_fusion_activation_score_margin=bad"
        "&rag_fusion_activation_min_results=bad&llm_rerank_top_n=bad"
        "&llm_rerank_timeout_ms=bad&llm_rerank_consensus_runs=bad";
    auto bad_numeric_response = PostJson(bad_numeric_params, rich);
    ASSERT_TRUE(bad_numeric_response);
    ASSERT_EQ(bad_numeric_response->status, 200) << bad_numeric_response->body;
    const json bad_numeric_json = json::parse(bad_numeric_response->body);
    ASSERT_TRUE(bad_numeric_json.contains("explain"));
    const auto& bad_numeric_features =
        bad_numeric_json["explain"]["llm_dependent_features"];
    const auto& bad_numeric_rag = bad_numeric_features["rag_fusion"];
    const auto& bad_numeric_llm = bad_numeric_features["llm_rerank"];
    EXPECT_TRUE(bad_numeric_rag["active"].get<bool>());
    EXPECT_FALSE(bad_numeric_rag["degraded"].get<bool>());
    EXPECT_EQ(bad_numeric_rag["variant_count"], 3);
    EXPECT_TRUE(bad_numeric_llm["active"].get<bool>());
    EXPECT_FALSE(bad_numeric_llm["degraded"].get<bool>());
    EXPECT_EQ(bad_numeric_llm["model"], "unit-rerank-model");
    EXPECT_EQ(bad_numeric_llm["votes_ok"], 1);

    json body_precedence = BaseBody();
    body_precedence["route"] = "invalid";
    body_precedence["granularity"] = "invalid";
    body_precedence["crag"] = true;
    auto precedence_response = PostJson(
        "/api/v1/query?route=complex&granularity=doc&crag=0&explain=1",
        body_precedence);
    ASSERT_TRUE(precedence_response);
    ASSERT_EQ(precedence_response->status, 200) << precedence_response->body;
    const json precedence_json = json::parse(precedence_response->body);
    ASSERT_TRUE(precedence_json.contains("explain"));
    EXPECT_EQ(precedence_json["explain"]["routing_path"], "complex");
    EXPECT_EQ(precedence_json["explain"]["granularity"], "doc");
    EXPECT_EQ(precedence_json["explain"]["crag_verdict"], "");
    EXPECT_FALSE(precedence_json["meta"].contains("crag_verdict"));

    json deprecated = BaseBody();
    deprecated["namespace"] = kNamespace;
    expect_status("/api/v1/query", deprecated, 400, "CX_ERR_DEPRECATED_FIELD");

    json too_many = BaseBody();
    too_many["route"] = "complex";
    too_many["namespaces"] = json::array();
    for (int i = 0; i < 101; ++i) {
        too_many["namespaces"].push_back("query-wiring-ns-" + std::to_string(i));
    }
    auto too_many_response = PostJson("/api/v1/query", too_many);
    ASSERT_TRUE(too_many_response);
    ASSERT_EQ(too_many_response->status, 400) << too_many_response->body;
    const json too_many_json = json::parse(too_many_response->body);
    EXPECT_EQ(too_many_json["error"]["code"], "CX_ERR_TOO_MANY_NAMESPACES");

    json wildcard = BaseBody();
    wildcard["route"] = "simple";
    wildcard["namespaces"] = json::array({"*"});
    expect_status("/api/v1/query", wildcard, 200);

    json missing_query = {{"namespaces", json::array({kNamespace})}};
    expect_status("/api/v1/query", missing_query, 400, "CX_ERR_BAD_REQUEST");
}

// The production gate (use_rag_fusion = complex && enabled && llm_available)
// stays OFF on its first two legs, asserted through the live closure via
// ?explain: (a) simple route + opt-in → inactive; (b) complex route without
// opt-in (config default disabled) → inactive. The gate-ON case is pinned by
// RequestMatrixExercisesProductionClosure above (rag_fusion.active=true).
TEST_F(QueryWiringHttpCoverage, RagFusionGateStaysOffOnSimpleRouteAndWithoutOptIn) {
    // (a) simple route, rag_fusion opted in → gate off (F36 only on Complex).
    json simple = BaseBody();
    simple["route"] = "simple";
    simple["explain"] = true;
    simple["rag_fusion"] = true;
    auto simple_res = PostJson("/api/v1/query", simple);
    ASSERT_TRUE(simple_res);
    ASSERT_EQ(simple_res->status, 200) << simple_res->body;
    const json simple_json = json::parse(simple_res->body);
    EXPECT_EQ(simple_json["explain"]["routing_path"], "simple");
    // Gate off → the route never runs the rag-fusion stage, so the explain
    // carries NO rag_fusion feature block (the block appears only when
    // use_rag_fusion is true — the serializer-contract decision on the
    // inactive-state tests).
    EXPECT_FALSE(simple_json["explain"].contains("llm_dependent_features"))
        << simple_res->body;

    // (b) complex route, no opt-in → default-disabled config keeps the gate off.
    json complex_no_optin = BaseBody();
    complex_no_optin["route"] = "complex";
    complex_no_optin["explain"] = true;
    auto complex_res = PostJson("/api/v1/query", complex_no_optin);
    ASSERT_TRUE(complex_res);
    ASSERT_EQ(complex_res->status, 200) << complex_res->body;
    const json complex_json = json::parse(complex_res->body);
    EXPECT_EQ(complex_json["explain"]["routing_path"], "complex");
    EXPECT_FALSE(complex_json["explain"].contains("llm_dependent_features"))
        << complex_res->body;
}

// Posts `body` to a wiring built WITHOUT an LLM client on its own port and returns the
// parsed response; `status` receives the HTTP status.
class QueryWiringNoLlm : public QueryWiringHttpCoverage {
protected:
    json PostNoLlm(const json& body, int& status) {
        httplib::Server no_llm_server;
        CrossNsQueryWiring no_llm_wiring(
            harness_->ipool(), *embedder_, *fusion_, *permission_,
            /*sparse_registry=*/nullptr, /*llm=*/nullptr, /*engine_instr=*/nullptr,
            /*reranker_model_dir=*/"",
            /*query_complexity_model_dir=*/"/definitely/missing/query-complexity",
            /*candidate_multiplier=*/3, /*max_candidates=*/50,
            /*reranker_execution_provider=*/"cpu");
        EXPECT_TRUE(no_llm_wiring.IsReady());
        no_llm_wiring.Register(no_llm_server, auth_);
        const int port = no_llm_server.bind_to_any_port("127.0.0.1");
        EXPECT_GT(port, 0);
        std::thread listen_thread([&] { no_llm_server.listen_after_bind(); });
        for (int i = 0; i < 50 && !no_llm_server.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        httplib::Client client("127.0.0.1", port);
        auto res = client.Post("/api/v1/query", body.dump(), "application/json");
        no_llm_server.stop();
        listen_thread.join();
        if (!res) {
            status = 0;
            return json::object();
        }
        status = res->status;
        return json::parse(res->body, nullptr, /*allow_exceptions=*/false);
    }
};

// Third gate leg ([R7]): rag_fusion opted in on the complex route but the
// wiring has NO LLM client → the gate stays off and the request degrades to
// plain scatter (200) instead of crashing on a null LLM. With explain on, the
// skipped stage is reported as inactive with reason no_llm_configured.
TEST_F(QueryWiringNoLlm, RagFusionGateOffWithoutLlm) {
    json body = BaseBody();
    body["route"] = "complex";
    body["explain"] = true;
    body["rag_fusion"] = true;
    int status = 0;
    const json j = PostNoLlm(body, status);

    ASSERT_EQ(status, 200) << j.dump();
    EXPECT_EQ(j["explain"]["routing_path"], "complex");
    // Gate off (no LLM) → plain scatter ran; the stage did not run and says why.
    ASSERT_TRUE(j["explain"].contains("llm_dependent_features")) << j.dump();
    const json& rf = j["explain"]["llm_dependent_features"]["rag_fusion"];
    EXPECT_EQ(rf["active"], false);
    EXPECT_EQ(rf["reason"], "no_llm_configured");
    EXPECT_EQ(rf["variant_count"], 0);
    EXPECT_FALSE(j["explain"]["llm_dependent_features"].contains("llm_rerank"));
    // No warning is added for a configuration-level skip.
    EXPECT_TRUE(j["meta"]["warnings"].empty()) << j["meta"].dump();
}

TEST_F(QueryWiringNoLlm, LlmRerankAskedWithoutLlmReportsSkippedInExplain) {
    json body = BaseBody();
    body["explain"] = true;
    body["llm_rerank"] = true;
    int status = 0;
    const json j = PostNoLlm(body, status);

    ASSERT_EQ(status, 200) << j.dump();
    ASSERT_TRUE(j["explain"].contains("llm_dependent_features")) << j.dump();
    const json& lr = j["explain"]["llm_dependent_features"]["llm_rerank"];
    EXPECT_EQ(lr["active"], false);
    EXPECT_EQ(lr["reason"], "no_llm_configured");
    EXPECT_EQ(lr["order_changed"], false);
    EXPECT_TRUE(j["meta"]["warnings"].empty()) << j["meta"].dump();
}

TEST_F(QueryWiringNoLlm, AskedWithoutLlmAndWithoutExplainLeavesResponseUnchanged) {
    json body = BaseBody();
    body["route"] = "complex";
    body["rag_fusion"] = true;
    body["llm_rerank"] = true;
    int status = 0;
    const json j = PostNoLlm(body, status);

    ASSERT_EQ(status, 200) << j.dump();
    EXPECT_FALSE(j.contains("explain")) << j.dump();
    EXPECT_TRUE(j["meta"]["warnings"].empty()) << j["meta"].dump();
}

TEST_F(QueryWiringNoLlm, NotAskedWithoutLlmAddsNoFeatureBlock) {
    json body = BaseBody();
    body["route"] = "complex";
    body["explain"] = true;
    int status = 0;
    const json j = PostNoLlm(body, status);

    ASSERT_EQ(status, 200) << j.dump();
    EXPECT_FALSE(j["explain"].contains("llm_dependent_features")) << j.dump();
}

// --- ValidateParentExpansion (RETRIEVAL_TYPES_SPEC §2 v1.2) ---------------------
//
// The rule that matters is "opting in requires stating the bound". Expanding the
// whole result set is the failure mode the controls exist to prevent, so the API
// must not invent a bound when the caller omits one.

TEST(ParentExpansionControlsTest, AbsentControlsAreValidAndMeanOff) {
    EXPECT_TRUE(ValidateParentExpansion(false, 0, 0).ok());
}

TEST(ParentExpansionControlsTest, OptInWithoutABoundIsRejected) {
    const Status s = ValidateParentExpansion(true, 0, 0);
    ASSERT_FALSE(s.ok());
    EXPECT_NE(s.message().find("parent_expand_top_k"), std::string::npos) << s.message();
}

TEST(ParentExpansionControlsTest, OptInWithABoundIsAccepted) {
    EXPECT_TRUE(ValidateParentExpansion(true, 1, 0).ok());
    EXPECT_TRUE(ValidateParentExpansion(true, 4, 8192).ok());
}

// A bound supplied WITHOUT opting in is accepted and inert — it lets a caller
// park the value in a config template without changing behavior.
TEST(ParentExpansionControlsTest, BoundWithoutOptInIsInertNotAnError) {
    EXPECT_TRUE(ValidateParentExpansion(false, 4, 8192).ok());
}

TEST(ParentExpansionControlsTest, NegativeBoundsAreRejected) {
    EXPECT_FALSE(ValidateParentExpansion(true, -1, 0).ok());
    EXPECT_FALSE(ValidateParentExpansion(false, -1, 0).ok());
    EXPECT_FALSE(ValidateParentExpansion(true, 2, -1).ok());
}


// --- Teardown while a namespace task is still running ---------------------------
//
// The multi-namespace join stops waiting for a namespace after its wait limit, but the
// task keeps running on the wiring's workers and goes on to use the executor and the
// reranker. Destroying the wiring must wait for it with all of those still alive. The
// old destructor deleted the reranker first and joined the workers last, so the task
// read freed memory once it continued; under AddressSanitizer this test then fails.
TEST(QueryWiringShutdownTest, TeardownWaitsForATaskTheJoinStoppedWaitingFor) {
    using cortrix::doc_summary::test::DiscoveryPoolHarness;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    auto harness = std::make_unique<DiscoveryPoolHarness>(
        std::filesystem::temp_directory_path() /
        ("query_wiring_teardown_" + std::to_string(stamp)));
    const std::string kHeld = "teardown-held-ns";
    const std::string kOther = "teardown-other-ns";
    ASSERT_TRUE(harness->Admit(kOther).ok());
    ASSERT_TRUE(harness->Admit(kHeld).ok());

    // Two chunks in the held namespace, so its task reaches the rerank after the hold.
    std::vector<std::pair<uint64_t, float>> hits;
    harness->WithStore(kHeld, [&](cortrix::CortrixStore& store) {
        for (int i = 1; i <= 2; ++i) {
            const std::string n = std::to_string(i);
            cortrix::CortrixDoc d;
            d.source_type = "unit";
            d.source_path = "teardown-" + n + ".md";
            ASSERT_EQ(store.doc_create(d), 0);
            cortrix::CortrixBlock b;
            b.doc_id = d.doc_id;
            b.chunk_index = 0;
            b.block_type = cortrix::kBlockFile;
            b.processing_level = cortrix::kLevelL2;
            b.child_id = "01HXTEARDOWNHELD000000000" + n;
            b.block_id = cortrix::id::HashChildIdToBlockId(b.child_id);
            b.content_text = "semantic memory teardown marker " + n;
            b.data = cortrix::BlockBuild(cortrix::kBlockFile, cortrix::kLevelL2,
                                         b.content_text, "", "", 0, 0);
            ASSERT_EQ(store.block_insert(b), 0);
            hits.push_back({b.block_id, 0.1f * i});
        }
    });
    auto* held_index = harness->fake_index();
    ASSERT_NE(held_index, nullptr);
    held_index->set_search_result(hits);
    std::atomic<bool> hold{true};
    std::atomic<int> entered{0};
    held_index->set_search_hold(&hold, &entered);

    cortrix::OnnxEmbedder embedder("", 128);
    ASSERT_TRUE(embedder.Init().ok());
    RRFFusion fusion(60);
    cortrix::tenant::PermissionService permission(nullptr);
    auto llm = std::make_shared<NiceMock<cortrix::llm::MockLlmClient>>();
    ApiKeyAuth auth;
    auth.set_enabled(false);
    httplib::Server server;
    auto wiring = std::make_unique<CrossNsQueryWiring>(
        harness->ipool(), embedder, fusion, permission, /*sparse_registry=*/nullptr, llm,
        /*engine_instr=*/nullptr, /*reranker_model_dir=*/"",
        /*query_complexity_model_dir=*/"/definitely/missing/query-complexity",
        /*candidate_multiplier=*/3, /*max_candidates=*/50,
        /*reranker_execution_provider=*/"cpu");
    ASSERT_TRUE(wiring->IsReady());
    wiring->Register(server, auth);
    const int port = server.bind_to_any_port("127.0.0.1");
    ASSERT_GT(port, 0);
    std::thread listen_thread([&] { server.listen_after_bind(); });

    // The held namespace comes first, so the join waits out its limit on it and then
    // answers without it.
    httplib::Client client("127.0.0.1", port);
    client.set_read_timeout(60, 0);
    const json body = {{"query", "semantic memory teardown marker"},
                       {"namespaces", json::array({kHeld, kOther})},
                       {"granularity", "chunk"},
                       {"top_k", 2}};
    auto res = client.Post("/api/v1/query", body.dump(), "application/json");
    ASSERT_TRUE(res);
    EXPECT_EQ(entered.load(), 1) << "the held namespace's search must be the one waiting";

    // As in production: the server stops, then the wiring is destroyed while the task
    // the join stopped waiting for is still held.
    server.stop();
    listen_thread.join();
    std::atomic<bool> destroyed{false};
    std::thread destroyer([&] {
        wiring.reset();
        destroyed = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    EXPECT_FALSE(destroyed.load()) << "teardown must wait for the running task";
    hold = false;
    destroyer.join();
    EXPECT_TRUE(destroyed.load());
}

// --- #173: the request's budget at the served route --------------------------------
//
// The served query route over two namespaces, the first of which can hold its search.
// Torn down in production's order: the hold is released, the server stops, and the
// wiring is destroyed, which joins any task the join stopped waiting for.
class BudgetRoute {
public:
    static constexpr const char* kHeld = "budget-held-ns";
    static constexpr const char* kOther = "budget-other-ns";

    explicit BudgetRoute(ScatterConfig scatter_config = {}) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        harness_ = std::make_unique<cortrix::doc_summary::test::DiscoveryPoolHarness>(
            std::filesystem::temp_directory_path() /
            ("query_budget_route_" + std::to_string(stamp)));
        EXPECT_TRUE(harness_->Admit(kOther).ok());
        EXPECT_TRUE(harness_->Admit(kHeld).ok());  // the most recently opened index
        std::vector<std::pair<uint64_t, float>> hits;
        harness_->WithStore(kHeld, [&](cortrix::CortrixStore& store) {
            for (int i = 1; i <= 2; ++i) {
                const std::string n = std::to_string(i);
                cortrix::CortrixDoc d;
                d.source_type = "unit";
                d.source_path = "budget-" + n + ".md";
                EXPECT_EQ(store.doc_create(d), 0);
                cortrix::CortrixBlock b;
                b.doc_id = d.doc_id;
                b.chunk_index = 0;
                b.block_type = cortrix::kBlockFile;
                b.processing_level = cortrix::kLevelL2;
                b.child_id = "01HXBUDGETROUTEHELD000000" + n;
                b.block_id = cortrix::id::HashChildIdToBlockId(b.child_id);
                b.content_text = "semantic memory budget marker " + n;
                b.data = cortrix::BlockBuild(cortrix::kBlockFile, cortrix::kLevelL2,
                                             b.content_text, "", "", 0, 0);
                EXPECT_EQ(store.block_insert(b), 0);
                hits.push_back({b.block_id, 0.1f * i});
            }
        });
        harness_->fake_index()->set_search_result(hits);
        EXPECT_TRUE(embedder_.Init().ok());
        auth_.set_enabled(false);
        wiring_ = std::make_unique<CrossNsQueryWiring>(
            harness_->ipool(), embedder_, fusion_, permission_, /*sparse_registry=*/nullptr,
            llm_, /*engine_instr=*/nullptr, /*reranker_model_dir=*/"",
            /*query_complexity_model_dir=*/"/definitely/missing/query-complexity",
            /*candidate_multiplier=*/3, /*max_candidates=*/50,
            /*reranker_execution_provider=*/"cpu", scatter_config);
        EXPECT_TRUE(wiring_->IsReady());
        wiring_->Register(server_, auth_);
        port_ = server_.bind_to_any_port("127.0.0.1");
        EXPECT_GT(port_, 0);
        listen_ = std::thread([this] { server_.listen_after_bind(); });
    }

    ~BudgetRoute() {
        hold_ = false;
        server_.stop();
        if (listen_.joinable()) listen_.join();
        wiring_.reset();
    }

    void HoldTheFirstNamespacesSearch() {
        harness_->fake_index()->set_search_hold(&hold_, &entered_);
    }
    int held_searches() const { return entered_.load(); }

    httplib::Result Post(const json& body) {
        httplib::Client client("127.0.0.1", port_);
        client.set_read_timeout(60, 0);
        return client.Post("/api/v1/query", body.dump(), "application/json");
    }

private:
    std::unique_ptr<cortrix::doc_summary::test::DiscoveryPoolHarness> harness_;
    cortrix::OnnxEmbedder embedder_{"", 128};
    RRFFusion fusion_{60};
    cortrix::tenant::PermissionService permission_{nullptr};
    std::shared_ptr<NiceMock<cortrix::llm::MockLlmClient>> llm_ =
        std::make_shared<NiceMock<cortrix::llm::MockLlmClient>>();
    ApiKeyAuth auth_;
    httplib::Server server_;
    std::unique_ptr<CrossNsQueryWiring> wiring_;
    std::thread listen_;
    int port_ = 0;
    std::atomic<bool> hold_{true};
    std::atomic<int> entered_{0};
};

// A budget of 100 ms with the first namespace's search held: 200 with the partial
// result signal, well before the 5000 ms per-namespace limit would have answered, and
// the held search is the one the join stopped waiting for. "chunk" keeps the document
// branch, which would reach the hold a second time, out of it.
TEST(QueryWiringBudgetTest, BudgetCutsAHeldNamespaceAndAnswersWithThePartialSignal) {
    BudgetRoute route;
    route.HoldTheFirstNamespacesSearch();
    const auto t0 = std::chrono::steady_clock::now();
    auto res = route.Post({{"query", "semantic memory budget marker"},
                           {"namespaces", json::array({BudgetRoute::kHeld, BudgetRoute::kOther})},
                           {"granularity", "chunk"},
                           {"top_k", 2},
                           {"timeout_ms", 100}});
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0)
                            .count();
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    EXPECT_LT(waited, 3000) << "the join waited for the per-namespace limit, not the budget";
    const json j = json::parse(res->body);
    ASSERT_TRUE(j.contains("error")) << res->body;
    EXPECT_EQ(j["error"]["code"], "CX_ERR_SCATTER_TIMEOUT");
    bool held_failed = false;
    for (const auto& f : j["meta"]["namespaces_failed"]) {
        if (f["namespace"] == BudgetRoute::kHeld) {
            held_failed = true;
            EXPECT_EQ(f["error_code"], "CX_ERR_NS_TIMEOUT");
        }
    }
    EXPECT_TRUE(held_failed) << res->body;
    EXPECT_EQ(route.held_searches(), 1);
}

TEST(QueryWiringBudgetTest, ConfiguredNamespaceTimeoutCutsAHeldNamespaceWithoutABudget) {
    ScatterConfig scatter_config;
    scatter_config.ns_query_timeout_ms = 1000;
    BudgetRoute route(scatter_config);
    route.HoldTheFirstNamespacesSearch();
    const auto start = std::chrono::steady_clock::now();
    auto res = route.Post({{"query", "semantic memory budget marker"},
                           {"namespaces", json::array({BudgetRoute::kHeld, BudgetRoute::kOther})},
                           {"granularity", "chunk"},
                           {"top_k", 2}});
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    EXPECT_LT(waited.count(), 4000);
    const json body = json::parse(res->body);
    bool held_failed = false;
    for (const auto& failure : body.at("meta").at("namespaces_failed")) {
        if (failure.at("namespace") == BudgetRoute::kHeld) {
            held_failed = true;
            EXPECT_EQ(failure.at("error_code"), "CX_ERR_NS_TIMEOUT");
        }
    }
    EXPECT_TRUE(held_failed) << res->body;
    EXPECT_EQ(route.held_searches(), 1);
}

TEST(QueryWiringBudgetTest, ConfiguredTotalTimeoutCanExpireBeforeTheRequestBudget) {
    ScatterConfig scatter_config;
    scatter_config.total_timeout_ms = 200;
    BudgetRoute route(scatter_config);
    route.HoldTheFirstNamespacesSearch();
    const auto start = std::chrono::steady_clock::now();
    auto res = route.Post({{"query", "semantic memory budget marker"},
                           {"namespaces", json::array({BudgetRoute::kHeld, BudgetRoute::kOther})},
                           {"granularity", "chunk"},
                           {"top_k", 2},
                           {"timeout_ms", 5000}});
    const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    EXPECT_LT(waited.count(), 3000);
    const json body = json::parse(res->body);
    ASSERT_TRUE(body.contains("error")) << res->body;
    EXPECT_EQ(body.at("error").at("code"), "CX_ERR_SCATTER_TIMEOUT");
}

// An out-of-range budget is a 400 with the code the specification names, at the route.
TEST(QueryWiringBudgetTest, OutOfRangeBudgetIsABadRequestAtTheRoute) {
    BudgetRoute route;
    for (const json& value : {json(4294967396LL), json(99), json("2000")}) {
        SCOPED_TRACE(value.dump());
        auto res = route.Post({{"query", "semantic memory budget marker"},
                               {"namespaces", json::array({BudgetRoute::kOther})},
                               {"timeout_ms", value}});
        ASSERT_TRUE(res);
        EXPECT_EQ(res->status, 400) << res->body;
        const json j = json::parse(res->body);
        EXPECT_EQ(j["error"]["code"], "CX_ERR_BAD_REQUEST") << res->body;
    }
}

// --- A missing namespace in a cross-namespace query, at the served route --------
//
// Over a real catalog: "demo" exists and is loaded; "broken" exists in the catalog
// but is not loaded in the pool; "gone" was deleted (the catalog keeps the row,
// marked deleted); "nope" was never created. With auth disabled the query answers
// 200, the missing namespaces are CX_ERR_NS_NOT_FOUND and the unloaded one stays
// CX_ERR_INDEX_CORRUPT. With auth enabled, authorization rejects a missing
// namespace before the query runs, as before.
class MissingNamespaceRoute {
public:
    static constexpr const char* kLoaded = "demo";
    static constexpr const char* kUnloaded = "broken";
    static constexpr const char* kDeleted = "gone";
    static constexpr const char* kNeverCreated = "nope";
    static constexpr const char* kTenant = "owner-tenant";
    static constexpr const char* kKey = "missing-ns-route-key";
    static constexpr const char* kOtherTenantNamespace = "other-tenant-memory";
    static constexpr const char* kCallerFact = "The caller prefers short answers.";

    // `catalog_lookup_fails`: the server's permission service reads a database
    // without a namespaces table, so every existence lookup returns no answer.
    explicit MissingNamespaceRoute(bool auth_enabled, bool catalog_lookup_fails = false) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        harness_ = std::make_unique<cortrix::doc_summary::test::DiscoveryPoolHarness>(
            std::filesystem::temp_directory_path() /
            ("query_missing_ns_route_" + std::to_string(stamp)));
        EXPECT_TRUE(harness_->Admit(kLoaded).ok());

        auth_.set_enabled(auth_enabled);
        if (auth_enabled) {
            ApiKeyConfig kc;
            kc.key_hash = ApiKeyAuth::HashKey(kKey);
            kc.tenant_id = kTenant;
            kc.permissions = kPermRead;
            auth_.LoadKeys({kc});
        }
        // The catalog the server's permission service reads; every seeded namespace
        // is owned by kTenant, so the auth-enabled key can read all of them.
        authz_ = std::make_unique<cortrix::test::NamespaceAuthzHarness>(
            auth_, &harness_->ipool(), kTenant,
            std::vector<std::string>{kLoaded, kUnloaded, kDeleted});
        // What DELETE /api/v1/namespaces/{name} leaves behind.
        EXPECT_EQ(sqlite3_exec(authz_->catalog_db(),
                               "UPDATE namespaces SET status='deleted' WHERE ns_id='gone'",
                               nullptr, nullptr, nullptr),
                  SQLITE_OK);

        cortrix::tenant::PermissionService* perm = &authz_->service();
        if (catalog_lookup_fails) {
            EXPECT_EQ(sqlite3_open(":memory:", &empty_db_), SQLITE_OK);
            failing_perm_ = std::make_unique<cortrix::tenant::PermissionService>(empty_db_);
            perm = failing_perm_.get();
        }

        EXPECT_TRUE(embedder_.Init().ok());
        wiring_ = std::make_unique<CrossNsQueryWiring>(
            harness_->ipool(), embedder_, fusion_, *perm,
            /*sparse_registry=*/nullptr, /*llm=*/nullptr, /*engine_instr=*/nullptr,
            /*reranker_model_dir=*/"",
            /*query_complexity_model_dir=*/"/definitely/missing/query-complexity",
            /*candidate_multiplier=*/3, /*max_candidates=*/50,
            /*reranker_execution_provider=*/"cpu");
        EXPECT_TRUE(wiring_->IsReady());
        wiring_->Register(server_, auth_);
        port_ = server_.bind_to_any_port("127.0.0.1");
        EXPECT_GT(port_, 0);
        listen_ = std::thread([this] { server_.listen_after_bind(); });
        for (int i = 0; i < 50 && !server_.is_running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    ~MissingNamespaceRoute() {
        server_.stop();
        if (listen_.joinable()) listen_.join();
        wiring_.reset();
        failing_perm_.reset();
        if (empty_db_ != nullptr) sqlite3_close(empty_db_);
    }

    httplib::Result Query(const std::vector<std::string>& namespaces,
                          const std::string& granularity = "auto",
                          const std::string& route = "complex") {
        httplib::Client client("127.0.0.1", port_);
        client.set_read_timeout(60, 0);
        // "complex" keeps the classifier from sending the query down the chat path,
        // which answers from memory and never runs the per-namespace retrieval.
        const json body = {{"query", "which documents describe semantic memory"},
                           {"namespaces", namespaces},
                           {"granularity", granularity},
                           {"route", route},
                           {"top_k", 2}};
        httplib::Headers headers;
        if (auth_.enabled()) headers.emplace("Authorization", std::string("Bearer ") + kKey);
        return client.Post("/api/v1/query", headers, body.dump(), "application/json");
    }

    void SeedChatFacts() {
        ASSERT_TRUE(harness_->Admit(kOtherTenantNamespace).ok());
        authz_->AddOwned(kOtherTenantNamespace, "other-tenant");
        const char* caller = auth_.enabled() ? kTenant : "default";
        SeedFact(kLoaded, "01CHATCALLER", caller, kCallerFact);
        SeedFact(kLoaded, "01CHATOTHERUSER", "other-user", "Another user's fact.");
        SeedFact(kOtherTenantNamespace, "01CHATOTHERNAMESPACE", caller,
                 "A fact in another tenant's namespace.");
    }

    // The namespace stays loaded, but reading its user facts fails.
    void BreakFactStore(const char* ns) {
        harness_->WithStore(ns, [](cortrix::CortrixStore& store) {
            ASSERT_EQ(sqlite3_exec(store.db_handle(), "ALTER TABLE blocks RENAME TO blocks_gone",
                                   nullptr, nullptr, nullptr),
                      SQLITE_OK);
        });
    }

private:
    void SeedFact(const char* ns, const char* id, const char* user, const char* content) {
        harness_->WithStore(ns, [&](cortrix::CortrixStore& store) {
            cortrix::memory::MemoryBlockRecord record;
            record.block_id = id;
            record.user_id = user;
            record.content = content;
            record.metadata_json = {
                {"memory_type", "fact"},
                {"status", "active"},
                {"user_id", user},
                {"created_at", "2026-07-21T00:00:01Z"},
                {"confidence", 0.9},
            };
            cortrix::memory::MemoryBlockAdapter adapter(store, nullptr, nullptr);
            ASSERT_TRUE(adapter.InsertMemoryBlock(record).ok());
        });
    }

    std::unique_ptr<cortrix::doc_summary::test::DiscoveryPoolHarness> harness_;
    ApiKeyAuth auth_;
    std::unique_ptr<cortrix::test::NamespaceAuthzHarness> authz_;
    sqlite3* empty_db_ = nullptr;
    std::unique_ptr<cortrix::tenant::PermissionService> failing_perm_;
    cortrix::OnnxEmbedder embedder_{"", 128};
    RRFFusion fusion_{60};
    httplib::Server server_;
    std::unique_ptr<CrossNsQueryWiring> wiring_;
    std::thread listen_;
    int port_ = 0;
};

// The failed entry for `ns`, or null when the namespace is not listed as failed.
json FailedEntry(const json& response, const std::string& ns) {
    for (const auto& f : response["meta"]["namespaces_failed"]) {
        if (f.value("namespace", "") == ns) return f;
    }
    return json();
}

// The case from the report: one real namespace and one misspelt one.
TEST(QueryWiringMissingNamespaceTest, AuthDisabledReportsAMissingNamespaceAsNotFound) {
    MissingNamespaceRoute route(/*auth_enabled=*/false);
    auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kNeverCreated});
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["meta"]["namespaces_succeeded"], json::array({MissingNamespaceRoute::kLoaded}))
        << res->body;
    EXPECT_FLOAT_EQ(j["meta"]["coverage_ratio"].get<float>(), 0.5f);
    ASSERT_EQ(j["meta"]["namespaces_failed"].size(), 1u) << res->body;
    const json f = FailedEntry(j, MissingNamespaceRoute::kNeverCreated);
    ASSERT_TRUE(f.is_object()) << res->body;
    EXPECT_EQ(f["error_code"], "CX_ERR_NS_NOT_FOUND");
    EXPECT_EQ(f["category"], "permanent");
    EXPECT_FALSE(f["retryable"].get<bool>());
    EXPECT_TRUE(f["retry_after_ms"].is_null());
    EXPECT_EQ(f["structured_data"], (json{{"ns_id", MissingNamespaceRoute::kNeverCreated},
                                         {"namespace", MissingNamespaceRoute::kNeverCreated}}));
}

// Missing, deleted and present-but-unloaded side by side, at every granularity.
TEST(QueryWiringMissingNamespaceTest, AuthDisabledTellsMissingFromUnloaded) {
    MissingNamespaceRoute route(/*auth_enabled=*/false);
    for (const char* granularity : {"chunk", "doc", "auto", "both"}) {
        SCOPED_TRACE(granularity);
        auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kUnloaded,
                                MissingNamespaceRoute::kDeleted,
                                MissingNamespaceRoute::kNeverCreated},
                               granularity);
        ASSERT_TRUE(res);
        ASSERT_EQ(res->status, 200) << res->body;
        const json j = json::parse(res->body);
        EXPECT_EQ(j["meta"]["namespaces_succeeded"],
                  json::array({MissingNamespaceRoute::kLoaded}))
            << res->body;
        ASSERT_EQ(j["meta"]["namespaces_failed"].size(), 3u) << res->body;

        const json unloaded = FailedEntry(j, MissingNamespaceRoute::kUnloaded);
        ASSERT_TRUE(unloaded.is_object()) << res->body;
        EXPECT_EQ(unloaded["error_code"], "CX_ERR_INDEX_CORRUPT");
        EXPECT_EQ(unloaded["structured_data"]["index_state"], "unavailable");

        for (const char* missing :
             {MissingNamespaceRoute::kDeleted, MissingNamespaceRoute::kNeverCreated}) {
            const json f = FailedEntry(j, missing);
            ASSERT_TRUE(f.is_object()) << missing << ": " << res->body;
            EXPECT_EQ(f["error_code"], "CX_ERR_NS_NOT_FOUND") << missing;
            EXPECT_EQ(f["category"], "permanent") << missing;
            EXPECT_FALSE(f["retryable"].get<bool>()) << missing;
            EXPECT_EQ(f["structured_data"], (json{{"ns_id", missing}, {"namespace", missing}}))
                << missing;
        }
    }
}

// The catalog cannot answer whether a namespace exists: never claim the name is
// wrong. Every namespace the pool cannot hand out keeps CX_ERR_INDEX_CORRUPT /
// unavailable, the row it had before the existence check existed.
TEST(QueryWiringMissingNamespaceTest, AuthDisabledCatalogLookupErrorKeepsIndexUnavailable) {
    MissingNamespaceRoute route(/*auth_enabled=*/false, /*catalog_lookup_fails=*/true);
    auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kUnloaded,
                            MissingNamespaceRoute::kDeleted, MissingNamespaceRoute::kNeverCreated});
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["meta"]["namespaces_succeeded"], json::array({MissingNamespaceRoute::kLoaded}))
        << res->body;
    ASSERT_EQ(j["meta"]["namespaces_failed"].size(), 3u) << res->body;
    for (const char* ns : {MissingNamespaceRoute::kUnloaded, MissingNamespaceRoute::kDeleted,
                           MissingNamespaceRoute::kNeverCreated}) {
        const json f = FailedEntry(j, ns);
        ASSERT_TRUE(f.is_object()) << ns << ": " << res->body;
        EXPECT_EQ(f["error_code"], "CX_ERR_INDEX_CORRUPT") << ns;
        EXPECT_EQ(f["structured_data"]["index_state"], "unavailable") << ns;
    }
    EXPECT_EQ(res->body.find("CX_ERR_NS_NOT_FOUND"), std::string::npos) << res->body;
}

// With auth enabled nothing changes: a missing namespace rejects the whole request
// with 403 CX_ERR_NS_UNAUTHORIZED, so the response never says whether it exists.
TEST(QueryWiringMissingNamespaceTest, AuthEnabledStillRejectsAMissingNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    auto ok = route.Query({MissingNamespaceRoute::kLoaded});
    ASSERT_TRUE(ok);
    EXPECT_EQ(ok->status, 200) << ok->body;

    auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kNeverCreated});
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 403) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["error"]["code"], "CX_ERR_NS_UNAUTHORIZED") << res->body;
    EXPECT_EQ(j["error"]["category"], "auth") << res->body;
    EXPECT_EQ(j["error"]["structured_data"]["unauthorized_namespaces"],
              json::array({MissingNamespaceRoute::kNeverCreated}))
        << res->body;
    EXPECT_EQ(res->body.find("CX_ERR_NS_NOT_FOUND"), std::string::npos) << res->body;
}

TEST(QueryWiringMissingNamespaceTest, AuthEnabledRejectsASoftDeletedNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kDeleted});
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 403) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["error"]["code"], "CX_ERR_NS_UNAUTHORIZED");
    EXPECT_EQ(j["error"]["structured_data"]["unauthorized_namespaces"],
              json::array({MissingNamespaceRoute::kDeleted}));
}

// With auth enabled the existence check is not installed, so a readable namespace
// that is not loaded keeps the row it always had.
TEST(QueryWiringMissingNamespaceTest, AuthEnabledKeepsTheUnloadedRowUnchanged) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    auto res = route.Query({MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kUnloaded});
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const json j = json::parse(res->body);
    const json f = FailedEntry(j, MissingNamespaceRoute::kUnloaded);
    ASSERT_TRUE(f.is_object()) << res->body;
    EXPECT_EQ(f["error_code"], "CX_ERR_INDEX_CORRUPT");
    EXPECT_EQ(f["structured_data"]["index_state"], "unavailable");
}

void ExpectChatNamespaceRejected(MissingNamespaceRoute& route, const char* ns) {
    auto res = route.Query({MissingNamespaceRoute::kLoaded, ns}, "auto", "chat");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 403) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["error"]["code"], "CX_ERR_NS_UNAUTHORIZED");
    EXPECT_EQ(j["error"]["structured_data"]["unauthorized_namespaces"], json::array({ns}));
    const std::string request_id = res->get_header_value("X-Request-Id");
    EXPECT_FALSE(request_id.empty());
    EXPECT_EQ(j["error"]["request_id"], request_id);
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthEnabledRejectsNeverCreatedNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    ExpectChatNamespaceRejected(route, MissingNamespaceRoute::kNeverCreated);
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthEnabledRejectsSoftDeletedNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    ExpectChatNamespaceRejected(route, MissingNamespaceRoute::kDeleted);
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthEnabledRejectsAnotherTenantsNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    ExpectChatNamespaceRejected(route, MissingNamespaceRoute::kOtherTenantNamespace);
}

void ExpectChatCallerFact(const httplib::Result& res) {
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["meta"]["via_path"], "chat_memory_only");
    EXPECT_EQ(j["meta"]["namespaces_succeeded"],
              json::array({MissingNamespaceRoute::kLoaded}));
    ASSERT_EQ(j["results"].size(), 1u) << res->body;
    EXPECT_EQ(j["results"][0]["content"], MissingNamespaceRoute::kCallerFact);
}

// A chat query and a retrieval query over the same names list the same failed rows.
void ExpectChatFailedRowsMatchRetrieval(MissingNamespaceRoute& route,
                                        const std::vector<std::string>& names,
                                        const httplib::Result& chat) {
    auto retrieval = route.Query(names);
    ASSERT_TRUE(retrieval);
    ASSERT_EQ(retrieval->status, 200) << retrieval->body;
    EXPECT_EQ(json::parse(chat->body)["meta"]["namespaces_failed"],
              json::parse(retrieval->body)["meta"]["namespaces_failed"]);
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthEnabledReturnsCallerFactsAndListsUnloadedNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    const std::vector<std::string> names{MissingNamespaceRoute::kLoaded,
                                         MissingNamespaceRoute::kUnloaded};
    auto res = route.Query(names, "auto", "chat");
    ASSERT_NO_FATAL_FAILURE(ExpectChatCallerFact(res));
    const json j = json::parse(res->body);
    EXPECT_FLOAT_EQ(j["meta"]["coverage_ratio"].get<float>(), 0.5f);
    ASSERT_EQ(j["meta"]["namespaces_failed"].size(), 1u) << res->body;
    const json f = FailedEntry(j, MissingNamespaceRoute::kUnloaded);
    ASSERT_TRUE(f.is_object()) << res->body;
    EXPECT_EQ(f["error_code"], "CX_ERR_INDEX_CORRUPT");
    EXPECT_EQ(f["structured_data"]["index_state"], "unavailable");
    ExpectChatFailedRowsMatchRetrieval(route, names, res);
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthEnabledWildcardQueriesOnlyReadableActiveNamespaces) {
    MissingNamespaceRoute route(/*auth_enabled=*/true);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    auto res = route.Query({"*"}, "auto", "chat");
    ASSERT_NO_FATAL_FAILURE(ExpectChatCallerFact(res));
    const json j = json::parse(res->body);
    EXPECT_EQ(j["meta"]["namespaces_queried"], json::array({MissingNamespaceRoute::kLoaded}));
    EXPECT_EQ(j["meta"]["namespaces_failed"], json::array());
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthDisabledListsMissingNamespace) {
    MissingNamespaceRoute route(/*auth_enabled=*/false);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    const std::vector<std::string> names{MissingNamespaceRoute::kNeverCreated,
                                         MissingNamespaceRoute::kLoaded};
    auto res = route.Query(names, "auto", "chat");
    ASSERT_NO_FATAL_FAILURE(ExpectChatCallerFact(res));
    const json j = json::parse(res->body);
    ASSERT_EQ(j["meta"]["namespaces_failed"].size(), 1u) << res->body;
    const json f = FailedEntry(j, MissingNamespaceRoute::kNeverCreated);
    ASSERT_TRUE(f.is_object()) << res->body;
    EXPECT_EQ(f["error_code"], "CX_ERR_NS_NOT_FOUND");
    ExpectChatFailedRowsMatchRetrieval(route, names, res);
}

TEST(QueryWiringMissingNamespaceTest, ChatListsANamespaceWhoseFactsCannotBeRead) {
    MissingNamespaceRoute route(/*auth_enabled=*/false);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    ASSERT_NO_FATAL_FAILURE(route.BreakFactStore(MissingNamespaceRoute::kOtherTenantNamespace));
    auto res = route.Query(
        {MissingNamespaceRoute::kLoaded, MissingNamespaceRoute::kOtherTenantNamespace}, "auto",
        "chat");
    ASSERT_NO_FATAL_FAILURE(ExpectChatCallerFact(res));
    const json j = json::parse(res->body);
    const json f = FailedEntry(j, MissingNamespaceRoute::kOtherTenantNamespace);
    ASSERT_TRUE(f.is_object()) << res->body;
    EXPECT_EQ(f["error_code"], "CX_ERR_INDEX_CORRUPT");
    EXPECT_EQ(f["structured_data"]["index_state"], "query_failed");
}

TEST(QueryWiringMissingNamespaceTest, ChatAuthDisabledWildcardReturnsFacts) {
    MissingNamespaceRoute route(/*auth_enabled=*/false);
    ASSERT_NO_FATAL_FAILURE(route.SeedChatFacts());
    auto res = route.Query({"*"}, "auto", "chat");
    ASSERT_TRUE(res);
    ASSERT_EQ(res->status, 200) << res->body;
    const json j = json::parse(res->body);
    EXPECT_EQ(j["meta"]["via_path"], "chat_memory_only");
    EXPECT_EQ(j["meta"]["namespaces_failed"], json::array());
    ASSERT_EQ(j["results"].size(), 2u) << res->body;
    std::vector<std::string> fact_ids;
    for (const auto& fact : j["results"]) {
        fact_ids.push_back(fact["child_id"].get<std::string>());
    }
    EXPECT_THAT(fact_ids, ::testing::UnorderedElementsAre("01CHATCALLER", "01CHATOTHERNAMESPACE"));
}

}  // namespace
}  // namespace cortrix::query
