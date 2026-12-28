# Contributing to Cortrix

Thanks for your interest in Cortrix — an Agent-Native Semantic Storage Engine. This guide covers how to set up a dev environment, the project layout, and the workflow for landing a change.

Cortrix does not require a Contributor License Agreement. Contributions to Cortrix-authored material are accepted under the [Apache License 2.0](LICENSE), the same license under which the current development line is made available, and must be certified under the [Developer Certificate of Origin 1.1](DCO). Third-party material remains under the license identified in its file or directory and must not be relicensed by a contribution. Historical `v1.0.0-rc.1` release objects remain under `AGPL-3.0-only`.

---

## Ways to Contribute

- **Report bugs** — use the [Bug report form](https://github.com/cortrix/cortrix/issues/new?template=bug.yml) with steps to reproduce, expected vs. actual behavior, and your environment.
- **Propose features or integrations** — use the [Feature or integration form](https://github.com/cortrix/cortrix/issues/new?template=feature-integration.yml) before opening a large PR so maintainers can confirm scope and evidence requirements.
- **Improve docs** — use the [Documentation form](https://github.com/cortrix/cortrix/issues/new?template=documentation.yml), or send a focused documentation PR.
- **Send code** — see the workflow below.

Once a pull request you wrote is merged, you are a Cortrix Contributor. [MAINTAINERS.md](MAINTAINERS.md#roles) describes the roles and who merges and releases.

---

## Contribution Certification

Every new commit must include a `Signed-off-by` trailer certifying the [Developer Certificate of Origin 1.1](DCO). Create it with:

```bash
git commit -s
```

For an existing local commit, add the trailer and update the branch before review:

```bash
git commit --amend --signoff --no-edit
```

For a multi-commit contribution, every commit must be signed off. Existing repository history before the policy effective date of 2026-07-20 is not retroactively re-signed. Maintainers verify sign-offs before merge; no GitHub App, required check, or branch-protection enforcement is claimed by this repository policy.

Contributors retain copyright in their contributions. No separate CLA grant is required. A different license for a contribution requires separate permission from the applicable copyright holder or holders.

---

## Repository Layout

Cortrix is a C++ server with a Python SDK, a PostgreSQL extension, and an MCP server.

```
cortrix/
├── src/                  # C++ server implementation
├── include/cortrix/      # Public C++ headers (auth, common, config, memory, query, server, spc, store)
├── api/                  # OpenAPI 3.0 spec (openapi.yaml), components, paths, examples
├── sdk/python/           # Python SDK (the `cortrix` PyPI package)
├── sql-extensions/       # pgcortrix — PostgreSQL extension (plpython3u + HTTP)
├── cortrix-mcp/          # MCP server for IDE agents and MCP-compatible clients
├── web/                  # Web UI (static)
├── cortrix-agent/        # Cortrix built-in Agent (F48, FastAPI + P03 SDK)
├── deploy/               # docker-compose.yml, Dockerfile, configs
├── tests/                # C++ unit / integration / security / stability / benchmark suites
└── docs/                 # Documentation
```

Comments and identifiers throughout the tree — `F13`, `MEM02`, `P08`,
`GEN-Agent`, `D3`, `§` section marks — come from Cortrix's internal
design-tracking vocabulary. [docs/feature-index.md](docs/feature-index.md) is
the versioned public index that explains all of them.

---

## Development Setup

For the shortest first-value path, use the [Docker Quick Start](https://cortrix.ai/docs/get-started/quickstart/). The manual source build below is intended for contributors working on Cortrix itself.

### Prerequisites

- **OS**: macOS (arm64/x86_64) or Linux (x86_64)
- **Compiler**: C++17 (Clang 14+ or GCC 10+)
- **CMake**: 3.27+
- **OpenSSL**: via your system package manager
- **Python**: 3.9+ (for the SDK and MCP server)
- **Disk**: allow space for the build tree and model assets; the Docker Quick Start downloads about 1.17 GB of pinned embedding and reranker assets

All C++ dependencies (cpp-httplib, yaml-cpp, nlohmann/json, spdlog, hnswlib, SQLite+FTS5, ONNX Runtime, GoogleTest, Google Benchmark) are fetched automatically via CMake `FetchContent`.
GoogleTest, Google Benchmark, and rapidcheck are fetched only when `BUILD_TESTS` is `ON` (the default), and `-DBUILD_TESTS=OFF` skips them.

### Build the Server

```bash
git clone https://github.com/cortrix/cortrix
cd cortrix

mkdir build && cd build
cmake -DCMAKE_BUILD_TYPE=Release ..
cmake --build . --parallel

# Run it (defaults to http://localhost:8420)
./cortrix-server --config ../deploy/cortrix.yaml
```

To build without ONNX (uses a stub embedder with random vectors — handy for fast iteration):

```bash
cmake -DCMAKE_BUILD_TYPE=Release -DCORTRIX_USE_ONNX=OFF ..
```

### Python SDK

```bash
cd sdk/python
pip install -e ".[dev]"
pytest
```

### pgcortrix (PostgreSQL extension)

Built independently with PGXS — it is deliberately **not** part of the main CMake build:

```bash
cd sql-extensions/pgcortrix
make && make install      # requires pg_config on PATH (PostgreSQL 13–17)
```

---

## Running Tests

C++ tests run via `ctest` from the `build/` directory:

```bash
cd build
ctest --output-on-failure

# Or run a suite directly:
./cortrix_unit_tests
./cortrix_integration_tests
./cortrix_security_tests
./cortrix_stability_tests

# Benchmarks
./cortrix_benchmarks --benchmark_format=json
```

Python SDK tests:

```bash
cd sdk/python
pytest --cov=cortrix
```

---

## Coding Standards

- **C++17**, namespaced under `cortrix::<module>`. Match the style of the surrounding code.
- **English only** in all source — comments, log messages, identifiers, and error strings.
- **Agent-friendly by design**: new endpoints must return the 4-field error schema (`code` / `retryable` / `category` / `retry_after_ms`) and carry the relevant `x-cortrix-*` OpenAPI hints. The OpenAPI spec ([`api/openapi.yaml`](api/openapi.yaml)) is the source of truth for the wire contract — keep it and the SDK in sync.
- **Errors** use the project's `CX_ERR_*` code convention (see [`api/openapi.yaml`](api/openapi.yaml)).

## Release Version

The root [`VERSION`](VERSION) file is the only manually edited source for the Cortrix release version. After changing it, synchronize the derived C++, Docker, OpenAPI, Web, and Python package surfaces:

```bash
python3 scripts/sync_version.py
python3 scripts/sync_version.py --check
```

Do not edit a derived version field by itself. CI runs the check command and rejects version drift. Human-facing releases use the `v` prefix, SemVer and API fields omit it, and Python package metadata uses the equivalent PEP 440 spelling.

## Generated SDK Types

`sdk/python/cortrix/types/_generated.py` is produced by `sdk/python/scripts/generate_types.py` from `api/openapi.yaml`, and CI checks both against a recorded baseline:

```bash
python3 sdk/python/scripts/check_generated_types.py
```

The committed file and the generator's output currently differ (see the baseline's `drift_reason`), so the check freezes that difference rather than requiring equality. If you change `api/components/schemas.yaml` or the generator, either regenerate the file and commit it, or record the new state with `python3 sdk/python/scripts/check_generated_types.py --update --reason "<why>"` and explain it in the PR. Do not edit `_generated.py` by hand. When you regenerate, also update `tests/test_types.py` (`test_generated_module_exports_34_models`).

---

## Pull Request Workflow

1. **Open an issue first** for anything non-trivial.
2. **Branch** from the intended base using a short-lived name such as `feat/<issue-or-topic>`, `fix/<issue-or-topic>`, `docs/<issue-or-topic>`, `security/<issue-or-topic>`, or `legal/<issue-or-topic>`. See [Branching and release lines](docs/BRANCHING.md).
3. **Keep it focused** — one logical change per PR.
4. **Add tests** for new behavior and keep existing tests green.
5. **Update docs** — if you change the API, update both `api/openapi.yaml` and the affected docs.
6. **Sign off every commit** under DCO 1.1.
7. **Run the full test suite locally** before pushing.
8. **Open the PR** against `main` with a clear description: what changed, why, and how it was tested.

### Writing for the public record

Commits, pull requests, issues, and review comments in this repository are public and permanent. Write them so that a reader with access to this repository alone can follow them:

- **Write in English.** This applies to commit messages, pull request titles and descriptions, issues, and review comments.
- **Cite only what a reader can check here.** Give reasons and evidence from this repository: code, tests, documentation, CI results, and public issues or pull requests. Don't refer to private repositories, internal tracking numbers, or unpublished discussions.
- **Leave out AI tool attribution.** Don't add a `Co-Authored-By` trailer that names an AI assistant, or a "Generated with" footer. You may use any tools you like. The `Signed-off-by` line names the person who certifies the contribution and answers for it.

After a pull request is merged or closed, delete its remote topic branch. Published versions are preserved by annotated tags and GitHub Releases, not by keeping one branch per release candidate.

### PR Checklist

- [ ] Builds cleanly (`cmake` + `make`) with no new warnings.
- [ ] `ctest --output-on-failure` passes; SDK `pytest` passes if the SDK changed.
- [ ] New code has tests.
- [ ] API changes are reflected in `api/openapi.yaml` and the Python SDK, and `sdk/python/scripts/check_generated_types.py` passes.
- [ ] Source is English-only and follows the surrounding style.
- [ ] Commit messages are clear and imperative ("Add cross-namespace filter", not "added stuff").
- [ ] Every new commit contains a valid `Signed-off-by` trailer.
- [ ] Commit messages and the PR description are in English, cite only public evidence, and carry no AI tool attribution.

---

## Reporting Security Issues

Please do **not** open public issues for security vulnerabilities. Follow [SECURITY.md](SECURITY.md) and email [security@cortrix.ai](mailto:security@cortrix.ai). The acknowledgment target is within 5 business days; it is not a remediation deadline.

## Conduct

Participation is governed by the [Contributor Covenant Code of Conduct](CODE_OF_CONDUCT.md). Send conduct reports privately to [devrel@cortrix.ai](mailto:devrel@cortrix.ai), not through a public issue. Ownership and recusal rules are documented in [MAINTAINERS.md](MAINTAINERS.md).

---

## License

Cortrix-authored material in the current development line is licensed under the [Apache License 2.0](LICENSE). Contributions use the applicable license, are certified under [DCO 1.1](DCO), and do not require a CLA. Historical `v1.0.0-rc.1` release objects remain under `AGPL-3.0-only`; third-party material retains its own license. See [NOTICE.md](NOTICE.md) for copyright and exception boundaries.
