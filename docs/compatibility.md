# Compatibility And Known Status

This page defines the public status language for Cortrix docs.

Cortrix is in active pre-release development. Nothing on this page is a production-readiness commitment. Some API surfaces are present in the OpenAPI spec but are still in development.

## Status Labels

| Status | Meaning |
|---|---|
| `Preview` | Available and documented. Cortrix is in pre-release, so verify it against your own runtime before production use. |
| `Off by default` | Implemented, but not active in the shipped configuration (`auth.enabled: false`). Turn on authentication to use it, and read what happens while it is off. |
| `In development` | Present in part or being built; not supported yet. Do not rely on it. |
| `Not provided` | The server in this repository does not serve it on this release line. Do not rely on it. |

## Current Status Matrix

| Area | Status | Public guidance |
|---|---|---|
| OpenAPI spec file | `Preview` | `api/openapi.yaml` is the canonical public contract file. |
| Local health endpoints | `Preview` | Use them for local checks; do not infer full production readiness from health alone. |
| Docker Quick Start | `Preview` | The Compose deployment builds from source, downloads the pinned local models, and serves the loopback API; it is for local evaluation, without authentication. |
| Namespaces, documents, and query | `Preview` | Core surfaces exist and are documented; verify against your runtime before production use. |
| Directory watchers | `Preview` | Adding, listing, and removing a watcher are documented; removing a watcher also purges the documents it imported. `GET /watch/{id}/events` is not implemented on this line and returns 404. |
| Explicit memory write, list, edit, and delete | `Preview` | The four endpoints exist and are documented. `GET /memory` lists explicit memories, and `POST /memory/search` returns them for the same user and namespace. Normal document retrieval through `POST /query` does not include memory records. |
| Self-service memory correction | `Preview` | Manual invalidate (`DELETE /memory/{id}`) and admin revoke (`POST /memory/invalidations/{id}/revoke`) are present, and memory actions are recorded in the operations log; [Agent Memory Correction](agent-memory-correction.md) describes the wider design, and automatic contradiction handling depends on memory extraction, which is `In development`. |
| MCP server | `Preview` | The local stdio adapter supports modern `2026-07-28` (`server/discover`) and legacy `2025-11-25` (initialize); verify it against your target server and API. The admin tool `cortrix_admin_db_credential_register` takes a database connection string, password included, as a tool argument, so the password passes through the model; to avoid that, register the connection with `POST /api/v1/admin/db-connections` yourself and give the agent only the returned `ref_id` (see the [cortrix-mcp README](../cortrix-mcp/README.md#admin-2--require-roleadmin)). |
| Python SDK | `Preview` | The typed models are generated from the published specification, and CI fails when the two drift. The resource methods are tested against mocked responses rather than a live server, so compatibility follows the live API contract. |
| Framework adapters (`cortrix-skills`) | `Preview` | Tool definitions for LangChain, Claude, and OpenAI install from PyPI and are test-covered; a full round trip depends on your LLM provider. |
| pgcortrix | `In development` | The SQL contract and helper exist with standalone tests; loading into a live PostgreSQL and `pg_regress` integration have not been run on this line. |
| Built-in Agent fixed-flow chat | `Preview` | Chat mode is documented; deployment and LLM provider behavior should be verified in your runtime. |
| Account login (email and password) | `Not provided` | The server authenticates with API keys. `POST /auth/register`, `/auth/login`, `/auth/logout`, `/auth/refresh`, `/auth/password-reset`, `/auth/password-reset/confirm`, and `/auth/verify-email` return 404. In the Python SDK, `client.auth.register`, `login`, `logout`, `refresh`, and `password_reset` raise `FeatureNotAvailableError` against this server; `client.auth.me` works. See [Auth and security boundaries](#auth-and-security-boundaries). |
| Tenants, members, and namespace ACLs | `In development` | Not supported yet. |
| Tenant isolation | `In development` | Not supported yet. |
| API key permissions (READ, WRITE, ADMIN) | `Off by default` | Checked on every request to an authenticated endpoint when `auth.enabled: true`. With auth off, every request has all three. |
| Roles (RBAC) | `In development` | Roles are not implemented; access is decided by a key's permission bits. |
| Quotas | `In development` | Quota values can be read and updated through the tenant endpoints, but requests are not checked against them. |
| Memory extraction | `In development` | Not supported yet. |
| OCR / parser paths | `Preview` | Parser and OCR behavior depends on optional configuration and should be verified per deployment. |
| Linux NVIDIA CUDA execution provider | `Preview` | A separate Linux x86_64 image and runbook exist; run a platform capability smoke test in your target deployment. |
| Log redaction / LogSanitizer defaults | `In development` | Not supported yet. |
| Database import | `In development` | Not supported yet. |

## Auth And Security Boundaries

The OpenAPI spec defines both API key and Bearer auth schemes. In local development, auth may be disabled. Do not use an auth-disabled local runtime to claim RBAC, tenant isolation, ACL, or quota enforcement.

API key permissions are `Off by default`: the server checks them only with `auth.enabled: true`. With auth off, every request is treated as an admin of `default_tenant`. It can read and write every namespace, call the tenant, member, and maintenance endpoints, and restore or purge deleted documents. The server accepts auth off only on a loopback `server.host` or an explicit container-internal bind published only to loopback, so anyone who can reach that port has full access. Tenants, members, and namespace ACLs, tenant isolation, roles, quotas, and log redaction defaults are `In development`. Until those are available, deploy Cortrix only on a network you control.

This server authenticates with API keys and does not serve email and password login. With `auth.enabled: false`, as set in `config.yaml.example` and `deploy/cortrix.yaml` (the built-in default without a config file is `true`; it is accepted only on a loopback `server.host` or an explicit container-internal bind published only to loopback), requests need no key. With auth enabled, the first key comes from an `auth.api_keys` entry in the config (see `config.yaml.example`; `permissions: 7` includes ADMIN), or from the one-time setup URL the server prints on first start. That URL is valid for 60 seconds, works once, and accepts loopback clients only by default; opening it shows an admin API key. Create further keys with `POST /api/v1/auth/api-keys` using the admin key from the setup URL. Requests without an admin key are rejected. Every key created this way has full permissions, ADMIN included; the request takes no permission parameter. A read-only (`permissions: 1`) or read-write (`permissions: 3`) key can only be configured as an `auth.api_keys` entry.

### Namespaces, API keys, and isolation today

A namespace is a logical collection for documents, blocks, memory, and queries. It does not provide an isolation boundary between users or tenants.

With `auth.enabled: true`, an authenticated endpoint returns HTTP 401 if the API key is missing, invalid, or expired. For a valid key, the server checks the READ, WRITE, or ADMIN permission the endpoint requires. See [Namespace not found vs. not authorized](#namespace-not-found-vs-not-authorized) for how `POST /api/v1/query` and the single-namespace routes listed there handle namespaces the key cannot read.

With auth off, every request runs as the same caller, `default`, with admin permissions in `default_tenant`. The namespace authorization rule does not apply, and a cross-namespace query reports namespaces it could not query in `meta.namespaces_failed`.

Tenants, members, namespace ACLs, and tenant isolation are `In development`. Until they are supported, do not rely on namespaces or API keys on a shared server to separate parties that do not trust each other. Run a separate Cortrix instance for each party, with its own data directory and credentials.

### Query scope and memory search scope

| Scope | `POST /api/v1/query` | `POST /api/v1/memory/search` |
|---|---|---|
| Namespaces | Requires a non-empty `namespaces` array of non-empty strings. The singular `namespace` field is rejected. | Requires one non-empty `namespace` string and a non-empty `query` string. |
| Wildcard | `["*"]` is the only wildcard form. It expands to every loaded namespace the key can read, or every loaded namespace with auth off. | No wildcard. |
| User | Document results are not filtered by user. | Results are filtered to one `user_id`. |

The OpenAPI spec lists `user_id` as required for memory search. The server currently accepts requests that omit it and uses the calling identity (`default` with auth off). Clients should send `user_id` explicitly. A key without ADMIN permission that names another user receives an empty result. A key with ADMIN permission can name another user.

See the **Explicit memory write, list, edit, and delete** row in the [Current Status Matrix](#current-status-matrix) for what each endpoint returns.

### Namespace not found vs. not authorized

With API-key authentication enabled, a request naming a namespace the key cannot read, including a namespace that does not exist, returns HTTP 403 with `error.code` set to `CX_ERR_NS_UNAUTHORIZED` and `error.category` set to `auth`. This is intentional: the response does not reveal which namespaces exist.

This namespace check applies at every key permission level, including keys with admin permissions. It covers single-namespace routes such as `GET /api/v1/namespaces/{name}` and `GET /api/v1/namespaces/{name}/documents`, as well as `POST /api/v1/query`.

For a cross-namespace query, any failed namespace check rejects the whole request. `error.structured_data.unauthorized_namespaces` lists the requested names that failed the check, which can include both namespaces the key cannot read and namespaces that do not exist. The list only echoes names the caller sent.

Agents should not retry this error with a different or higher-permission key. Call `GET /api/v1/namespaces` with the same key first; it lists only namespaces that key can read. A name missing from that list may be nonexistent or unreadable; the list does not prove nonexistence.

Treat a missing name as a wrong or missing namespace first: fix the name, or create it with `POST /api/v1/namespaces` if that is the intent and the key has admin permission. Only then consider access permissions.

With auth disabled (the Quick Start's loopback default), this namespace authorization rule does not apply. On `GET /api/v1/namespaces/{name}`, a missing or soft-deleted namespace returns HTTP 404 with `error.code` set to `CX_ERR_NS_NOT_FOUND`. The error also carries the requested name in `error.structured_data.ns_id`. Cross-namespace queries instead answer HTTP 200 and list each missing namespace in `meta.namespaces_failed` with `error_code` set to `CX_ERR_NS_NOT_FOUND`, `category` set to `permanent`, and `retryable` set to `false`; a deleted namespace counts as missing. A namespace that exists but could not be loaded is listed there with `CX_ERR_INDEX_CORRUPT` instead. Rows for these two codes carry the requested name in both `structured_data.ns_id` and `structured_data.namespace`. On `CX_ERR_NS_NOT_FOUND`, agents should check the name against `GET /api/v1/namespaces` rather than retry or repair an index. See the [partial success example](../examples/partial-success/README.md).

## API Compatibility Boundaries

OpenAPI presence means an endpoint is part of the documented API surface. It does not prove that the endpoint is verified in the current runtime.

When writing client code:

- prefer the OpenAPI spec for request and response shapes;
- check this status page for areas that are still in development;
- treat `Preview` surfaces as integration candidates, not production-readiness guarantees;
- pin your target server version and rerun smoke tests after updating Cortrix.

## Agent Integration Boundaries

MCP, Python SDK, and the built-in Agent are all documented access paths. They are not interchangeable:

- MCP exposes Cortrix operations as MCP tools over local stdio. It supports
  modern `2026-07-28` discovery and the legacy `2025-11-25` initialize path;
  no remote Streamable HTTP MCP endpoint is a current capability.
- The Python SDK exposes Cortrix resources to Python applications.
- The built-in Agent exposes a fixed-flow chat service over FastAPI.

The built-in Agent offers fixed-flow chat only.

## Benchmark Boundary

Published benchmark numbers must link to immutable measured artifacts and methodology. The current accepted scope is the pinned [four-corpus CPU measurement bundle](https://github.com/cortrix/cortrix-benchmarks/tree/4b94390c1d5f7be95065e7483362ec7f93774ed7/results/published/beir-four-corpus-cpu-2026-08-v1): full-corpus SciFact, NFCorpus, and FiQA with every judged test query, plus full-corpus Quora with the first 2,000 of 10,000 judged queries. It was measured against Core `79a4eb17c62521338d1ac47a9749e6230e87e69b` with public runner commit `9490520c24a96ed97b80073ed3ebab096b80550b`.

The bundle measures retrieval quality at `top_k=10`. It is not evidence of end-to-end answer quality, concurrent production latency or capacity, security or compliance properties, competitive ranking, or business outcomes. Comparisons across independently ingested namespaces carry the bundle's measured variation floor; Quora is the only strictly controlled shared-namespace arm comparison.

## Retrieval Language Boundaries

The retrieval routes do not treat every language alike on this release line:

- **Keyword search matches Chinese, Japanese and Korean text by character pairs.** The
  lexical (BM25) route indexes each run of Han, kana or Hangul characters as its single
  characters plus every overlapping two-character sequence, and splits such runs in the
  query the same way: a query matches a passage that shares a two-character sequence
  with it, and a one-character query matches that character. There is no word
  dictionary, so matching is by character pairs, not by words, and pairs that occur in
  most passages match widely. Text without these characters is tokenized exactly as
  before, by SQLite's `unicode61` tokenizer. Other text written without spaces between
  words, such as Thai, is still one term per run. Simplified and Traditional Chinese
  are not converted into each other: a query matches only text written with the same
  characters.
- **The document-level full-text match is unchanged.** It still uses `unicode61` alone
  and splits the query on whitespace only, so on Chinese text it matches only a whole
  run of characters between two punctuation marks.
- **Sparse retrieval** splits text on whitespace as well; see the sparse retrieval
  row in the [Feature Index](feature-index.md).
- **Reranking** has been measured on English corpora only; see
  [Reranking Applicability](operations/reranking-applicability.md).

### Upgrading a data directory written by an earlier release

A namespace store written before the lexical route matched by character pairs is
re-indexed the first time the namespace is loaded: its full-text index is dropped and
rebuilt from the stored passages, in one transaction, before the namespace serves
requests. The rebuilt index stores single characters and character pairs for Chinese,
Japanese and Korean text, so it is larger than the one it replaces, by several times
when most of the text is in these scripts.

A namespace loaded during startup is re-indexed as part of its load, so the first
start after an upgrade can take a while on large stores. Each rebuild writes a line
to the server log when it starts and another when it ends, with the namespace, the
number of passages and the time taken.

At startup each namespace load is bounded by `namespace.load_timeout_ms_per_ns`
(default 60000 ms), and the rebuild counts toward it. When a rebuild takes longer:

- the server logs `CX_ERR_NS_LOAD_FAILED: load timed out after 60000ms` for that
  namespace and reports ready without it;
- a query naming the namespace lists it in `meta.namespaces_failed[]` with
  `CX_ERR_INDEX_CORRUPT`, although the store is not damaged;
- the rebuild keeps running in the background and finishes, and the end line still
  appears in the log, but the namespace is not loaded afterwards on its own.

Once the end line is in the log, load the namespace with
`POST /api/v1/namespaces/{id}/reload`, or restart the server. A reload sent before
then waits for the background rebuild to finish and then loads the namespace, and
stopping the server while the rebuild runs also waits for it to finish. With auth
enabled, the reload call needs an admin key; an ordinary key is refused. To avoid
the timeout on a large store, raise `namespace.load_timeout_ms_per_ns` for the first
start after the upgrade; a value of 0 or less waits for each load without a limit.

The upgrade is one-way. An earlier release still starts, loads an upgraded store and
answers queries, and reports nothing when it does, but its keyword route then finds
nothing in that store: a query is answered from the other routes, the response carries
no warning, and the only trace is a `no such tokenizer: cortrix_cjk` error in the
server log. It also cannot add, change or delete passages in that store. The delete
calls still answer with success there: `DELETE /api/v1/documents/{id}` returns 204,
because it only marks the document deleted, and `POST /api/v1/gc/purge` returns 202,
but the passages stay in the store and the error appears only in the server log. This
applies to the published release candidates as well. Back up the data directory
before upgrading.

A binary that has the schema check refuses data that is newer than itself. If
`catalog.db` or `platform.db` records a higher schema version than the binary
supports, the server does not start and the log names the feature and both versions.
If one namespace's store does, only that namespace is not loaded; the others are
served as usual, and the server log and `POST /api/v1/namespaces/{id}/reload` report
`CX_ERR_SCHEMA_VERSION_MISMATCH` with the feature, the version in the data and the
highest version the binary supports. Releases published before this check was added
do not have it and behave as described above.

With auth enabled, a memory session that an admin key created without a `user_id` on
an earlier release is stored under the user `default`. This release resolves an
omitted `user_id` to the calling key's principal instead, so pass `user_id=default` to
list, read or delete such a session. With auth disabled the caller is `default`, and
nothing changes.

## Production Boundary

Before production use, verify at least:

- auth mode and credential handling;
- tenant isolation and RBAC behavior;
- namespace ACLs and quotas;
- memory extraction behavior;
- logging and redaction;
- data persistence and backup strategy;
- deployment topology and resource limits;
- API/SDK/MCP compatibility against your target build.

Treat any item you have not verified as not ready.
