#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include <unistd.h>

#include "cortrix/spc/docling_parser.h"
#include "cortrix/spc/parser.h"
#include "cortrix/spc/parser_subprocess.h"

// F06 S2 coverage: DoclingParser subprocess wrapper + ParseBridgeJson (§3.1).
//
// Standalone strategy (briefing): the dev machine has python3 but not
// necessarily docling, so the wrapper logic is exercised against *mock* bridge
// scripts (canned JSON / sleep / crash / bad output). Real docling end-to-end
// is D3.5. ParseBridgeJson is also tested directly with no subprocess.
namespace cortrix::spc {
namespace {

// Write `content` to a unique temp file with `suffix`; returns its path. The
// file is left for the test process lifetime (cleaned in TearDown via paths_).
class ScriptEnv : public ::testing::Test {
protected:
    std::string Write(const std::string& suffix, const std::string& content,
                      bool executable = false) {
        char tmpl[] = "/tmp/cortrix_f06s2_XXXXXX";
        int fd = ::mkstemp(tmpl);
        if (fd >= 0) ::close(fd);
        std::string path = std::string(tmpl) + suffix;
        std::rename(tmpl, path.c_str());
        std::ofstream f(path);
        f << content;
        f.close();
        if (executable) ::chmod(path.c_str(), 0755);
        paths_.push_back(path);
        return path;
    }

    // A python mock bridge that ignores args and prints `json_literal` verbatim.
    std::string MockEmitting(const std::string& json_literal) {
        std::string body =
            "import sys\n"
            "print('''" + json_literal + "''')\n";
        return Write(".py", body);
    }

    void TearDown() override {
        for (const auto& p : paths_) std::remove(p.c_str());
    }

    DoclingParserConfig CfgFor(const std::string& script) {
        DoclingParserConfig cfg;
        cfg.python_path = "python3";
        cfg.script_path = script;
        cfg.subprocess_timeout_ms = 5000;
        return cfg;
    }

    std::vector<std::string> paths_;
};

// A realistic §3.1 success payload (single text page).
const char* kSuccessJson = R"JSON({
  "status": 0, "parser": "docling",
  "metadata": {"filename": "report.pdf", "doc_title": "Q1 Report",
               "mime_type": "application/pdf", "file_size_bytes": 2048576,
               "page_count": 1, "doc_language": "en",
               "upload_timestamp": 1716220800000, "parse_time_ms": 1850},
  "pages": [{"page_num": 1, "page_text": "Hello world",
             "page_metadata": {"page_num": 1, "parser_used": "docling",
                               "page_confidence": 0.93, "is_scan_page": false,
                               "char_count": 11},
             "paragraphs": [{"text": "Hello world", "page": 1, "section": "Intro",
                             "type": "TEXT", "confidence": 0.95, "language": "en",
                             "char_offset": 0, "char_length": 11}]}],
  "failed_pages": [], "error_msg": "", "retryable": false,
  "category": "NONE", "retry_after_ms": 0, "structured_data": {}
})JSON";

// --- subprocess wrapper success ---

TEST_F(ScriptEnv, Docling_Parse_Success) {
    DoclingParser p(CfgFor(MockEmitting(kSuccessJson)));
    ParsedDoc doc = p.Parse("/tmp/report.pdf");
    EXPECT_TRUE(doc.ok());
    EXPECT_EQ(doc.parser_name, "docling");
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_EQ(doc.pages[0].page_num, 1);
    ASSERT_EQ(doc.pages[0].paragraphs.size(), 1u);
    EXPECT_EQ(doc.pages[0].paragraphs[0].text, "Hello world");
    EXPECT_EQ(doc.pages[0].paragraphs[0].section, "Intro");
    EXPECT_EQ(doc.pages[0].paragraphs[0].type, ChunkType::TEXT);
    EXPECT_FLOAT_EQ(doc.pages[0].page_metadata.page_confidence, 0.93f);
    EXPECT_EQ(doc.metadata.doc_title, "Q1 Report");
    EXPECT_EQ(doc.metadata.doc_language, "en");
    EXPECT_EQ(doc.metadata.page_count, 1);
}

TEST_F(ScriptEnv, Docling_Parse_ReadsContentTitleAndKeepsDocTitle) {
    std::string json = kSuccessJson;
    const std::string key = "\"doc_title\": \"Q1 Report\",";
    json.replace(json.find(key), key.size(),
                 key + " \"content_title\": \"Quarterly Report\",");
    DoclingParser p(CfgFor(MockEmitting(json.c_str())));
    ParsedDoc doc = p.Parse("/tmp/report.pdf");
    ASSERT_TRUE(doc.ok());
    EXPECT_EQ(doc.metadata.content_title, "Quarterly Report");
    EXPECT_EQ(doc.metadata.doc_title, "Q1 Report");
}

TEST_F(ScriptEnv, Docling_Parse_MissingContentTitleReadsAsEmpty) {
    DoclingParser p(CfgFor(MockEmitting(kSuccessJson)));
    ParsedDoc doc = p.Parse("/tmp/report.pdf");
    ASSERT_TRUE(doc.ok());
    EXPECT_EQ(doc.metadata.content_title, "");
}

TEST_F(ScriptEnv, Docling_BuildArgv_MatchesProtocol) {
    DoclingParser p(CfgFor("/path/docling_bridge.py"));
    ParserOptions opts;
    opts.max_pages = 42;
    opts.subprocess_timeout_ms = 30000;
    opts.language_hint = "zh";
    auto argv = p.BuildArgv("/tmp/x.pdf", opts);
    // python3 script --filepath x --timeout 30 --max-pages 42 --language-hint zh
    // --output-format json
    ASSERT_GE(argv.size(), 12u);
    EXPECT_EQ(argv[0], "python3");
    EXPECT_EQ(argv[1], "/path/docling_bridge.py");
    auto has = [&](const std::string& flag, const std::string& val) {
        for (size_t i = 0; i + 1 < argv.size(); ++i)
            if (argv[i] == flag && argv[i + 1] == val) return true;
        return false;
    };
    EXPECT_TRUE(has("--filepath", "/tmp/x.pdf"));
    EXPECT_TRUE(has("--timeout", "30"));
    EXPECT_TRUE(has("--max-pages", "42"));
    EXPECT_TRUE(has("--language-hint", "zh"));
    EXPECT_TRUE(has("--output-format", "json"));
}

// --- subprocess wrapper error mapping (§4.2) ---

TEST_F(ScriptEnv, Docling_SubprocessFailed_BadPython) {
    DoclingParserConfig cfg = CfgFor("/nonexistent/script.py");
    cfg.python_path = "/nonexistent/python_binary_xyz";
    DoclingParser p(cfg);
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kSubprocessFailed);
    EXPECT_FALSE(doc.retryable);
    EXPECT_EQ(doc.structured_data["code"], "CX_ERR_SUBPROCESS_FAILED");
    EXPECT_EQ(doc.structured_data["python_path"], cfg.python_path);
    EXPECT_EQ(doc.structured_data["launch_failed"], true);
}

TEST_F(ScriptEnv, Docling_SubprocessCrashed_NonZeroExit) {
    std::string script = Write(".py", "import sys\nsys.exit(3)\n");
    DoclingParser p(CfgFor(script));
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kSubprocessCrashed);
    EXPECT_TRUE(doc.retryable);
    EXPECT_EQ(doc.category, agent_friendly::ErrorCategory::kTransient);
    EXPECT_EQ(doc.structured_data["exit_code"], 3);
}

TEST_F(ScriptEnv, Docling_CrashCapturesStderrTail) {
    std::string script = Write(".py",
        "import sys\nsys.stderr.write('traceback boom\\n')\nsys.exit(1)\n");
    DoclingParser p(CfgFor(script));
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kSubprocessCrashed);
    EXPECT_NE(doc.structured_data["stderr_tail"].get<std::string>().find("boom"),
              std::string::npos);
}

TEST_F(ScriptEnv, Docling_InvalidJSON) {
    std::string script = Write(".py", "print('not json at all <<<')\n");
    DoclingParser p(CfgFor(script));
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kInvalidOutput);
    EXPECT_TRUE(doc.retryable);  // §5.2: INVALID_OUTPUT is transient
}

TEST_F(ScriptEnv, Docling_Timeout) {
    std::string script = Write(".py", "import time\ntime.sleep(10)\n");
    DoclingParserConfig cfg = CfgFor(script);
    cfg.subprocess_timeout_ms = 300;  // kill well before the 10s sleep
    DoclingParser p(cfg);
    ParserOptions opts;
    opts.subprocess_timeout_ms = 300;
    ParsedDoc doc = p.Parse("/tmp/x.pdf", opts);
    EXPECT_EQ(doc.status, ParserErrorCode::kParseTimeout);
    EXPECT_TRUE(doc.retryable);
    EXPECT_EQ(doc.category, agent_friendly::ErrorCategory::kTimeout);
    EXPECT_EQ(doc.retry_after_ms, 1000);
}

// Which limit applied is named: the configured one, or the smaller
// per-document option.
TEST_F(ScriptEnv, Docling_Timeout_NamesTheLimitThatApplied) {
    std::string script = Write(".py", "import time\ntime.sleep(10)\n");
    {
        DoclingParserConfig cfg = CfgFor(script);
        cfg.subprocess_timeout_ms = 300;  // config is the smaller limit
        DoclingParser p(cfg);
        ParsedDoc doc = p.Parse("/tmp/x.pdf");  // no per-document limit by default
        ASSERT_EQ(doc.status, ParserErrorCode::kParseTimeout);
        EXPECT_EQ(doc.error_msg, "Subprocess timeout after 300 ms (spc.parser_timeout_s)");
        EXPECT_EQ(doc.structured_data["timeout_source"], "spc.parser_timeout_s");
    }
    {
        DoclingParserConfig cfg = CfgFor(script);  // config 5000 ms
        DoclingParser p(cfg);
        ParserOptions opts;
        opts.subprocess_timeout_ms = 300;  // the per-document option is smaller
        ParsedDoc doc = p.Parse("/tmp/x.pdf", opts);
        ASSERT_EQ(doc.status, ParserErrorCode::kParseTimeout);
        EXPECT_EQ(doc.error_msg,
                  "Subprocess timeout after 300 ms (per-document parser option "
                  "subprocess_timeout_ms)");
    }
}

// A crash whose stderr tail would start inside a multi-byte character and ends
// in invalid bytes still yields valid UTF-8 that serializes as JSON.
TEST_F(ScriptEnv, Docling_Crash_StderrTailIsValidUtf8) {
    // 1 + 3 + 1021 + 2 = 1027 bytes, so a 1024-byte tail would begin with the
    // second byte of U+4E2D; it ends in two bytes that are never valid UTF-8.
    std::string script = Write(".py",
        "import sys\n"
        "sys.stderr.buffer.write(b'z' + b'\\xe4\\xb8\\xad' + b'y' * 1021 + b'\\xff\\xfe')\n"
        "sys.stderr.flush()\n"
        "sys.exit(3)\n");
    DoclingParser p(CfgFor(script));
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    ASSERT_EQ(doc.status, ParserErrorCode::kSubprocessCrashed);
    const std::string tail = doc.structured_data["stderr_tail"].get<std::string>();
    ASSERT_FALSE(tail.empty());
    EXPECT_NE(static_cast<unsigned char>(tail[0]) & 0xC0, 0x80u);  // starts on a boundary
    EXPECT_EQ(tail.substr(0, 3), "yyy");
    EXPECT_EQ(tail.substr(tail.size() - 6), "\xEF\xBF\xBD\xEF\xBF\xBD");  // two U+FFFD
    EXPECT_NO_THROW((void)doc.structured_data.dump());
}

// The configured limit is what applies by default, however large: a 30-minute
// spc.parser_timeout_s is 30 minutes (it used to be capped at the 5-minute
// per-document default). A smaller positive per-document option still wins.
TEST(EffectiveParseTimeoutTest, ConfiguredLimitAppliesUnlessASmallerPerDocumentLimitIsGiven) {
    EXPECT_EQ(ParserOptions{}.subprocess_timeout_ms, 0);
    bool per_document = true;
    EXPECT_EQ(EffectiveParseTimeoutMs(1800000, ParserOptions{}.subprocess_timeout_ms, &per_document),
              1800000);
    EXPECT_FALSE(per_document);
    EXPECT_EQ(EffectiveParseTimeoutMs(120000, 300000, &per_document), 120000);
    EXPECT_FALSE(per_document);
    EXPECT_EQ(EffectiveParseTimeoutMs(5000, 300, &per_document), 300);
    EXPECT_TRUE(per_document);
    EXPECT_EQ(EffectiveParseTimeoutMs(0, 0, &per_document), 0);  // 0 = no limit
    EXPECT_FALSE(per_document);
    EXPECT_EQ(EffectiveParseTimeoutMs(0, 300, &per_document), 300);
    EXPECT_TRUE(per_document);
}

// The bridge is told the limit that applies, not the per-document option.
TEST_F(ScriptEnv, Docling_PassesTheEffectiveLimitToTheBridge) {
    // The mock prints the value it received after --timeout inside valid output.
    std::string script = Write(".py",
        "import sys, json\n"
        "t = sys.argv[sys.argv.index('--timeout') + 1]\n"
        "print(json.dumps({'status': 13, 'parser': 'docling', 'metadata': {}, 'pages': [],\n"
        "  'failed_pages': [], 'error_msg': 'timeout=' + t, 'retryable': False,\n"
        "  'category': 'PERMANENT', 'retry_after_ms': 0, 'structured_data': {}}))\n");
    DoclingParserConfig cfg = CfgFor(script);
    cfg.subprocess_timeout_ms = 7000;
    DoclingParser p(cfg);
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_NE(doc.error_msg.find("timeout=7"), std::string::npos) << doc.error_msg;
}

TEST(Utf8SafeTailTest, KeepsValidTextAndReplacesInvalidBytes) {
    EXPECT_EQ(Utf8SafeTail("hello", 1024), "hello");
    EXPECT_EQ(Utf8SafeTail("hello", 3), "llo");
    // A cut inside U+4E2D (e4 b8 ad) moves to the next character.
    EXPECT_EQ(Utf8SafeTail("a\xe4\xb8\xad" "b", 3), "b");
    EXPECT_EQ(Utf8SafeTail("a\xe4\xb8\xad" "b", 4), "\xe4\xb8\xad" "b");
    // Invalid bytes, an overlong form and a lone continuation become U+FFFD.
    EXPECT_EQ(Utf8SafeTail("x\xff" "y", 1024), "x\xEF\xBF\xBD" "y");
    EXPECT_EQ(Utf8SafeTail("\xc0\xaf", 1024), "\xEF\xBF\xBD\xEF\xBF\xBD");
    EXPECT_EQ(Utf8SafeTail("ok\x80", 1024), "ok\xEF\xBF\xBD");
}

TEST_F(ScriptEnv, Docling_OutputTooLarge) {
    // Emit ~200KB but cap output at 4KB → killed, OUTPUT_TOO_LARGE.
    std::string script = Write(".py", "print('x' * 200000)\n");
    DoclingParserConfig cfg = CfgFor(script);
    cfg.max_output_size_bytes = 4096;
    DoclingParser p(cfg);
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kOutputTooLarge);
    EXPECT_EQ(doc.category, agent_friendly::ErrorCategory::kQuota);
}

// --- bridge-reported errors are honored (§3.1 error envelope) ---

TEST_F(ScriptEnv, Docling_BridgeReportsPasswordProtected) {
    const char* json = R"JSON({"status": 13, "parser": "docling",
      "error_msg": "Password-protected PDF",
      "structured_data": {"code": "CX_ERR_PASSWORD_PROTECTED",
                          "hint": "provide password"}})JSON";
    DoclingParser p(CfgFor(MockEmitting(json)));
    ParsedDoc doc = p.Parse("/tmp/x.pdf");
    EXPECT_EQ(doc.status, ParserErrorCode::kPasswordProtected);
    EXPECT_FALSE(doc.retryable);
    EXPECT_EQ(doc.category, agent_friendly::ErrorCategory::kPermanent);
    EXPECT_EQ(doc.error_msg, "Password-protected PDF");
    EXPECT_EQ(doc.structured_data["hint"], "provide password");
}

// End-to-end against the *real* docling_bridge.py (not a mock), proving the
// C++↔Python request/response contract. Standalone: docling itself need not be
// installed — the bridge then reports SUBPROCESS_FAILED (CX_ERR_SUBPROCESS_FAILED)
// for a missing dependency, and DoclingParser surfaces it. If docling IS present
// and parses the stub PDF, that's also acceptable (real parse → ok or a doc-level
// error). Real docling parse coverage is D3.5.
TEST_F(ScriptEnv, Docling_RealBridge_ContractHolds) {
    // Locate the repo's docling_bridge.py relative to this test's source tree.
    // tests/unit/ → ../../scripts/docling_bridge.py.
    const char* candidates[] = {
        "scripts/docling_bridge.py",
        "../scripts/docling_bridge.py",
        "../../scripts/docling_bridge.py",
    };
    std::string script;
    for (const char* c : candidates) {
        std::ifstream f(c);
        if (f.good()) { script = c; break; }
    }
    if (script.empty()) {
        GTEST_SKIP() << "docling_bridge.py not found from CWD; skipping real-bridge contract test";
    }

    // A minimal fake PDF (magic bytes); the bridge resolves it as a real path.
    std::string pdf = Write(".pdf", "%PDF-1.4 stub\n");
    DoclingParser p(CfgFor(script));
    ParsedDoc doc = p.Parse(pdf);

    // The bridge always returns a well-formed envelope (exit 0), so the wrapper
    // never sees SUBPROCESS_CRASHED / INVALID_OUTPUT here.
    EXPECT_NE(doc.status, ParserErrorCode::kSubprocessCrashed);
    EXPECT_NE(doc.status, ParserErrorCode::kInvalidOutput);
    if (doc.status == ParserErrorCode::kSubprocessFailed) {
        // docling not installed (the expected standalone path on this machine).
        EXPECT_EQ(doc.structured_data["code"], "CX_ERR_SUBPROCESS_FAILED");
    }
}

// The real docling_bridge.py over a stand-in `docling` package. Docling merges a
// paragraph that runs over a page break into one element with one provenance entry
// per page, each with the character span of that page's part; the stand-in returns
// such an element, so the bridge's page filing and page limit are tested without
// the docling dependency.
class SpanningParagraphBridge : public ScriptEnv {
protected:
    static std::string RealBridge() {
        for (const char* c : {"scripts/docling_bridge.py", "../scripts/docling_bridge.py",
                              "../../scripts/docling_bridge.py"}) {
            if (std::ifstream(c).good()) return std::filesystem::absolute(c).string();
        }
        return "";
    }

    // `items_py` is Python that defines ITEMS: a list of (text, [(page, start, end), ...]).
    // Returns a wrapper script that runs the real bridge with the stand-in first on sys.path.
    std::string Bridge(const std::string& items_py, int pages) {
        char tmpl[] = "/tmp/cortrix_span_XXXXXX";
        const char* dir = ::mkdtemp(tmpl);
        if (dir == nullptr) return "";
        dirs_.push_back(dir);
        const std::string pkg = std::string(dir) + "/docling";
        std::filesystem::create_directories(pkg);
        std::ofstream(pkg + "/__init__.py") << "";
        std::ofstream(pkg + "/document_converter.py")
            << items_py << "\n"
            << "PAGES = " << pages << "\n"
            << "class _Prov:\n"
               "    def __init__(self, page_no, start, end):\n"
               "        self.page_no = page_no\n"
               "        self.charspan = (start, end)\n"
               "        self.confidence = None\n"
               "class _Item:\n"
               "    label = 'text'\n"
               "    parent = None\n"
               "    def __init__(self, text, spans):\n"
               "        self.text = text\n"
               "        self.prov = [_Prov(*s) for s in spans]\n"
               "class _Doc:\n"
               "    name = 'spanning'\n"
               "    def __init__(self):\n"
               "        self.pages = {p: None for p in range(1, PAGES + 1)}\n"
               "        self._items = [_Item(t, s) for t, s in ITEMS]\n"
               "    def iterate_items(self):\n"
               "        return [(it, 1) for it in self._items]\n"
               "class _Result:\n"
               "    def __init__(self):\n"
               "        self.document = _Doc()\n"
               "class DocumentConverter:\n"
               "    def convert(self, source):\n"
               "        return _Result()\n";
        const std::string bridge = RealBridge();
        return Write(".py", "import runpy, sys\n"
                            "sys.path.insert(0, '" + std::string(dir) + "')\n"
                            "sys.argv[0] = '" + bridge + "'\n"
                            "runpy.run_path('" + bridge + "', run_name='__main__')\n");
    }

    ParsedDoc Run(const std::string& wrapper, int max_pages) {
        DoclingParser p(CfgFor(wrapper));
        ParserOptions opts;
        opts.max_pages = max_pages;
        return p.Parse(Write(".pdf", "%PDF-1.4 stub\n"), opts);
    }

    static std::string TextOf(const ParsedPage& page) {
        std::string all;
        for (const auto& para : page.paragraphs) all += para.text + "\n";
        return all;
    }

    void TearDown() override {
        for (const auto& d : dirs_) std::filesystem::remove_all(d);
        ScriptEnv::TearDown();
    }

    std::vector<std::string> dirs_;
};

// One paragraph, page 1 then page 2, joined by one space as Docling joins them.
const char* kSpanningItem =
    "_A = 'Section one MARKER_PAGE_ONE ends the first page'\n"
    "_B = 'and MARKER_PAGE_TWO continues on the second page'\n"
    "ITEMS = [(_A + ' ' + _B, [(1, 0, len(_A)), (2, len(_A) + 1, len(_A) + 1 + len(_B))])]\n";

TEST_F(SpanningParagraphBridge, PageLimitCutsInsideAParagraphThatRunsOverIt) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    ParsedDoc doc = Run(Bridge(kSpanningItem, 2), /*max_pages=*/1);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_EQ(doc.pages[0].page_num, 1);
    const std::string kept = TextOf(doc.pages[0]);
    EXPECT_NE(kept.find("MARKER_PAGE_ONE"), std::string::npos) << kept;
    EXPECT_EQ(kept.find("MARKER_PAGE_TWO"), std::string::npos) << kept;
    EXPECT_TRUE(doc.metadata.pages_truncated);
    EXPECT_EQ(doc.metadata.page_count_total, 2);
    EXPECT_EQ(doc.metadata.max_pages_applied, 1);
    EXPECT_EQ(doc.metadata.paragraphs_kept_whole_past_limit, 0);
}

TEST_F(SpanningParagraphBridge, EachPartOfASpanningParagraphIsFiledUnderItsOwnPage) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    ParsedDoc doc = Run(Bridge(kSpanningItem, 2), /*max_pages=*/0);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 2u);
    EXPECT_EQ(doc.pages[0].page_num, 1);
    EXPECT_EQ(doc.pages[1].page_num, 2);
    EXPECT_EQ(TextOf(doc.pages[0]).find("MARKER_PAGE_TWO"), std::string::npos);
    EXPECT_NE(TextOf(doc.pages[1]).find("MARKER_PAGE_TWO"), std::string::npos);
    ASSERT_EQ(doc.pages[1].paragraphs.size(), 1u);
    EXPECT_EQ(doc.pages[1].paragraphs[0].page, 2);
    EXPECT_FALSE(doc.metadata.pages_truncated);
}

// Spans that do not describe the text: the documented fallback keeps the paragraph
// whole under its first page.
const char* kUnusableSpans =
    "ITEMS = [('Section one MARKER_PAGE_ONE and MARKER_PAGE_TWO', [(1, 0, 0), (2, 0, 0)])]\n";

TEST_F(SpanningParagraphBridge, ParagraphWithoutUsableSpansStaysWholeUnderItsFirstPage) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    ParsedDoc doc = Run(Bridge(kUnusableSpans, 2), /*max_pages=*/0);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_EQ(doc.pages[0].page_num, 1);
    EXPECT_NE(TextOf(doc.pages[0]).find("MARKER_PAGE_TWO"), std::string::npos);
    EXPECT_EQ(doc.metadata.paragraphs_kept_whole_past_limit, 0) << "no limit, nothing to report";
}

// The same fallback under an active limit: the page-2 text is still indexed with the
// page-1 part, and the bridge counts the paragraph so the truncation warning can say so.
TEST_F(SpanningParagraphBridge, ParagraphKeptWholePastAnActiveLimitIsCounted) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    ParsedDoc doc = Run(Bridge(kUnusableSpans, 2), /*max_pages=*/1);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_NE(TextOf(doc.pages[0]).find("MARKER_PAGE_TWO"), std::string::npos);
    EXPECT_TRUE(doc.metadata.pages_truncated);
    EXPECT_EQ(doc.metadata.max_pages_applied, 1);
    EXPECT_EQ(doc.metadata.paragraphs_kept_whole_past_limit, 1);
}

// Without a page list on the document, the page total comes from the provenance, so
// the later page of a paragraph kept whole still counts and the truncation is reported.
TEST_F(SpanningParagraphBridge, PageTotalWithoutAPageListCountsAParagraphKeptWhole) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    ParsedDoc doc = Run(Bridge(kUnusableSpans, /*pages=*/0), /*max_pages=*/1);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_EQ(doc.metadata.page_count_total, 2);
    EXPECT_TRUE(doc.metadata.pages_truncated);
    EXPECT_EQ(doc.metadata.paragraphs_kept_whole_past_limit, 1);
}

// Splitting drops whatever lies outside the spans, so that may only be whitespace.
// Anything else there (an uncovered prefix, an uncovered suffix, or a gap between
// two spans that is not a separator) keeps the paragraph whole and unchanged under
// its first page.
static void ExpectKeptWholeOnPageOne(const ParsedDoc& doc, const std::string& text) {
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 1u);
    EXPECT_EQ(doc.pages[0].page_num, 1);
    ASSERT_EQ(doc.pages[0].paragraphs.size(), 1u);
    EXPECT_EQ(doc.pages[0].paragraphs[0].text, text);
}

TEST_F(SpanningParagraphBridge, UncoveredPrefixKeepsTheParagraphWhole) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    // The minus sign is before the first span; a split would give "100" and "USD".
    ParsedDoc doc = Run(Bridge("ITEMS = [('-100 USD', [(1, 1, 4), (2, 4, 8)])]\n", 2), 0);
    ExpectKeptWholeOnPageOne(doc, "-100 USD");
}

TEST_F(SpanningParagraphBridge, UncoveredSuffixKeepsTheParagraphWhole) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    // The full stop is after the last span.
    ParsedDoc doc = Run(Bridge("ITEMS = [('100 USD.', [(1, 0, 3), (2, 3, 7)])]\n", 2), 0);
    ExpectKeptWholeOnPageOne(doc, "100 USD.");
}

TEST_F(SpanningParagraphBridge, NonSeparatorGapKeepsTheParagraphWhole) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    // The hyphen between the two spans is text, not a separator.
    ParsedDoc doc = Run(Bridge("ITEMS = [('100-200 USD', [(1, 0, 3), (2, 4, 11)])]\n", 2), 0);
    ExpectKeptWholeOnPageOne(doc, "100-200 USD");
}

TEST_F(SpanningParagraphBridge, WhitespaceOutsideTheSpansDoesNotStopTheSplit) {
    if (RealBridge().empty()) GTEST_SKIP() << "docling_bridge.py not found from CWD";
    // Leading and trailing blanks and a gap of several whitespace characters.
    ParsedDoc doc = Run(
        Bridge("ITEMS = [('  100 \\n\\t 200 USD  ', [(1, 2, 5), (2, 9, 16)])]\n", 2), 0);
    ASSERT_TRUE(doc.ok()) << doc.error_msg;
    ASSERT_EQ(doc.pages.size(), 2u);
    ASSERT_EQ(doc.pages[0].paragraphs.size(), 1u);
    ASSERT_EQ(doc.pages[1].paragraphs.size(), 1u);
    EXPECT_EQ(doc.pages[0].paragraphs[0].text, "100");
    EXPECT_EQ(doc.pages[1].paragraphs[0].text, "200 USD");
}

// --- ParseBridgeJson unit tests (no subprocess) ---

TEST(ParseBridgeJsonTest, ReadsTruncationFields) {
    const char* json = R"JSON({"status": 0, "parser": "docling",
      "metadata": {"filename": "book.pdf", "page_count": 200, "page_count_total": 498,
                   "truncated": true, "max_pages": 200, "paragraphs_kept_whole_past_limit": 3},
      "pages": [{"page_num": 1, "page_text": "x", "page_metadata": {"page_num": 1},
                 "paragraphs": [{"text": "x", "page": 1, "type": "TEXT", "confidence": 1.0}]}]})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/tmp/book.pdf", "docling");
    ASSERT_TRUE(doc.ok());
    EXPECT_EQ(doc.metadata.page_count_total, 498);
    EXPECT_TRUE(doc.metadata.pages_truncated);
    EXPECT_EQ(doc.metadata.max_pages_applied, 200);
    EXPECT_EQ(doc.metadata.paragraphs_kept_whole_past_limit, 3);
    // An older bridge without the fields: unknown total, not truncated, nothing kept whole.
    ParsedDoc old = ParseBridgeJson(R"JSON({"status": 9, "parser": "docling", "pages": [],
      "metadata": {"filename": "blank.pdf", "page_count": 0}})JSON", "/tmp/b.pdf", "docling");
    EXPECT_EQ(old.metadata.page_count_total, -1);
    EXPECT_FALSE(old.metadata.pages_truncated);
    EXPECT_EQ(old.metadata.paragraphs_kept_whole_past_limit, 0);
}

TEST(ParseBridgeJsonTest, EmptyDocumentIsOkNotError) {
    const char* json = R"JSON({"status": 9, "parser": "docling", "pages": [],
      "metadata": {"filename": "blank.pdf", "page_count": 0},
      "structured_data": {"empty_reason": "all_pages_blank"}})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/tmp/blank.pdf", "docling");
    EXPECT_TRUE(doc.ok());  // §5.1: empty doc => OK, pages=[]
    EXPECT_EQ(doc.status, ParserErrorCode::kEmptyDocument);
    EXPECT_TRUE(doc.pages.empty());
}

TEST(ParseBridgeJsonTest, TableAndImageCaptionTypes) {
    const char* json = R"JSON({"status": 0, "parser": "docling",
      "metadata": {"filename": "t.pdf", "page_count": 1},
      "pages": [{"page_num": 3, "page_text": "tbl",
                 "page_metadata": {"page_num": 3, "parser_used": "docling",
                                   "page_confidence": 0.88, "char_count": 10},
                 "paragraphs": [
                   {"text": "| A | B |", "page": 3, "section": "Data",
                    "type": "TABLE", "confidence": 0.88, "language": "zh"},
                   {"text": "[chart]", "page": 3, "section": "Data",
                    "type": "IMAGE_CAPTION", "confidence": 0.65, "language": "zh",
                    "char_offset": -1, "char_length": -1}]}]})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/tmp/t.pdf", "docling");
    ASSERT_TRUE(doc.ok());
    ASSERT_EQ(doc.pages.size(), 1u);
    ASSERT_EQ(doc.pages[0].paragraphs.size(), 2u);
    EXPECT_EQ(doc.pages[0].paragraphs[0].type, ChunkType::TABLE);
    EXPECT_EQ(doc.pages[0].paragraphs[1].type, ChunkType::IMAGE_CAPTION);
    EXPECT_EQ(doc.pages[0].page_num, 3);
}

// Chinese kept intentionally: verifies CJK page_text + doc_language="zh" parse.
TEST(ParseBridgeJsonTest, ChineseTextAndDocLanguage) {
    const char* json = R"JSON({"status": 0, "parser": "docling",
      "metadata": {"filename": "cn.pdf", "doc_language": "zh", "page_count": 1},
      "pages": [{"page_num": 1, "page_text": "中文文档",
                 "page_metadata": {"page_num": 1, "parser_used": "docling",
                                   "page_confidence": 0.9, "char_count": 4},
                 "paragraphs": [{"text": "中文文档", "page": 1,
                                 "type": "TEXT", "confidence": 0.9,
                                 "language": "zh"}]}]})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/tmp/cn.pdf", "docling");
    ASSERT_TRUE(doc.ok());
    EXPECT_EQ(doc.metadata.doc_language, "zh");
    EXPECT_EQ(doc.pages[0].paragraphs[0].text, "\xe4\xb8\xad\xe6\x96\x87\xe6\x96\x87\xe6\xa1\xa3");
}

TEST(ParseBridgeJsonTest, FilenameFallsBackToBasename) {
    // metadata.filename missing → basename of input path.
    const char* json = R"JSON({"status": 0, "parser": "docling",
      "metadata": {"page_count": 0}, "pages": []})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/var/uploads/deck.pptx", "docling");
    EXPECT_EQ(doc.metadata.filename, "deck.pptx");
}

TEST(ParseBridgeJsonTest, MalformedJsonYieldsInvalidOutput) {
    ParsedDoc doc = ParseBridgeJson("{ this is not json", "/tmp/x.pdf", "docling");
    EXPECT_EQ(doc.status, ParserErrorCode::kInvalidOutput);
    EXPECT_FALSE(doc.ok());
}

TEST(ParseBridgeJsonTest, NonObjectTopLevelYieldsInvalidOutput) {
    ParsedDoc doc = ParseBridgeJson("[1,2,3]", "/tmp/x.pdf", "docling");
    EXPECT_EQ(doc.status, ParserErrorCode::kInvalidOutput);
}

TEST(ParseBridgeJsonTest, FailedPagesParsed) {
    const char* json = R"JSON({"status": 0, "parser": "docling",
      "metadata": {"filename": "p.pdf", "page_count": 2},
      "pages": [{"page_num": 1, "page_text": "a",
                 "page_metadata": {"page_num": 1, "char_count": 1},
                 "paragraphs": [{"text": "a", "page": 1, "type": "TEXT"}]}],
      "failed_pages": [3, 17, 42]})JSON";
    ParsedDoc doc = ParseBridgeJson(json, "/tmp/p.pdf", "docling");
    ASSERT_TRUE(doc.ok());
    EXPECT_EQ(doc.failed_pages, (std::vector<int>{3, 17, 42}));
}

// --- RunParserSubprocess primitive (used by the wrapper) ---

TEST(RunParserSubprocessTest, CapturesStdoutAndExitCode) {
    SubprocessResult r = RunParserSubprocess(
        {"/bin/sh", "-c", "printf hello; exit 0"}, 5000, 1 << 20);
    EXPECT_TRUE(r.launched);
    EXPECT_FALSE(r.timed_out);
    EXPECT_EQ(r.exit_code, 0);
    EXPECT_EQ(r.stdout_data, "hello");
}

TEST(RunParserSubprocessTest, LaunchFailureReported) {
    SubprocessResult r = RunParserSubprocess(
        {"/nonexistent/cmd_xyz"}, 5000, 1 << 20);
    EXPECT_FALSE(r.launched);
}

TEST(RunParserSubprocessTest, TimeoutKillsChild) {
    SubprocessResult r = RunParserSubprocess(
        {"/bin/sh", "-c", "sleep 10"}, 200, 1 << 20, /*kill_grace_ms=*/200);
    EXPECT_TRUE(r.launched);
    EXPECT_TRUE(r.timed_out);
}

}  // namespace
}  // namespace cortrix::spc
