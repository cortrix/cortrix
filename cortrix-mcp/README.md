# cortrix-mcp

<!-- mcp-name: io.github.cortrix/cortrix-mcp -->

Cortrix MCP Server — exposes the Cortrix HTTP API as **30 MCP tools + 2 admin tools**
over the Model Context Protocol (stdio), so IDE agents like **Claude Code**, **Cline**,
and **Cursor** can index documents, run hybrid semantic search, manage conversation
memory, and trigger admin database imports.

> Status: `Preview`. The MCP package and tool groups are documented and
> test-covered. Verify them against your target cortrix-server runtime and API
> before production use. See
> [Agent access](https://cortrix.ai/docs/integrations/overview/) and
> [Compatibility](../docs/compatibility.md).

Built on the official MCP Python SDK v2 `MCPServer` + [httpx](https://www.python-httpx.org/).
It talks HTTP directly to a running `cortrix-server` (no Python SDK in the path).

The current MCP transport is local stdio only. The same server supports modern
MCP `2026-07-28` through `server/discover` and the legacy `2025-11-25`
initialize handshake.

## Why MCP

`cortrix-mcp` is the IDE-oriented path for Agent access. Every tool response
uses a structured data/meta envelope so agents can reason about retries and data
integrity (see [Response schema](#response-schema)).

Use MCP when your client supports Model Context Protocol over stdio. Use the
Python SDK or direct HTTP API when you need application-level control over
transport, retries, deployment, or custom auth handling.

## Install

### pip

```bash
pip install cortrix-mcp
```

This installs the latest pre-release from PyPI and the `cortrix-mcp` console
command (the MCP stdio server entry point). It requires Python 3.10 or later.

### Docker

The image is not published to a container registry yet. Build it from a
checkout of this repository, from the repository root, then run it:

```bash
docker build -t cortrix/mcp:v1.0.0-rc.2 cortrix-mcp
docker run -i --rm \
  -e CORTRIX_URL=http://host.docker.internal:8420 \
  -e CORTRIX_API_KEY=your-cortrix-api-key \
  cortrix/mcp:v1.0.0-rc.2
```

## Configuration

All configuration is via environment variables:

| Variable | Purpose | Default |
|---|---|---|
| `CORTRIX_URL` | cortrix-server base URL | `http://127.0.0.1:8420` |
| `CORTRIX_NAMESPACE` | default namespace | `default` |
| `CORTRIX_API_KEY` | Bearer token or API key for the target server | *(empty)* |
| `CORTRIX_MCP_ADMIN` | Enables admin-only tools when the server accepts the caller as admin | `false` |
| `CORTRIX_MCP_READ_ONLY` | Registers only the tools that search, list or report status; see [Read-only mode](#read-only-mode) | `false` |
| `CORTRIX_MCP_TIMEOUT` | HTTP timeout in seconds | `30` |
| `CORTRIX_AGENT_ID` | Agent identity sent as `X-Agent-Id` on every backend request (charset `[A-Za-z0-9_.:/-]`, max 128 chars; invalid values fall back to the default) | `cortrix-mcp` |

> The server connects to cortrix-server on port **8420** by default.

### Observability

Every backend request carries `X-Session-Id` (a stable process-scoped
correlation id retained under its compatibility header name), a fresh
`X-Trace-Id`, and `X-Agent-Id`. cortrix-server adopts these ids for its
server-side traces, so the `session_id` / `trace_id` returned in each tool's
`meta.structured_data` can be looked up directly via
`GET /api/v1/traces/{session_id}` for cross-agent debugging and provenance
inspection. This correlation id is independent of MCP protocol negotiation.

Use placeholder values in examples. Do not commit real API keys.

## IDE configuration examples

### Claude Code

Register the server with the `claude` CLI from your project directory:

```bash
claude mcp add cortrix --scope project \
  --env CORTRIX_URL=http://127.0.0.1:8420 \
  --env CORTRIX_API_KEY=your-cortrix-api-key \
  -- cortrix-mcp
```

This writes a `.mcp.json` file in the project. Claude Code asks you to approve a
project-scoped server the first time you start it; run `/mcp` to check the
connection. `cortrix-mcp` must be on the `PATH` that Claude Code starts with, or
be given as an absolute path.

### Claude Desktop

Add the server to `claude_desktop_config.json`:

- macOS: `~/Library/Application Support/Claude/claude_desktop_config.json`
- Windows: `%APPDATA%\Claude\claude_desktop_config.json`

```json
{
  "mcpServers": {
    "cortrix": {
      "command": "cortrix-mcp",
      "env": {
        "CORTRIX_URL": "http://127.0.0.1:8420",
        "CORTRIX_API_KEY": "your-cortrix-api-key"
      }
    }
  }
}
```

Docker variant, using the image built in [Install](#docker):

```json
{
  "mcpServers": {
    "cortrix": {
      "command": "docker",
      "args": [
        "run", "-i", "--rm",
        "-e", "CORTRIX_URL=http://host.docker.internal:8420",
        "-e", "CORTRIX_API_KEY=your-cortrix-api-key",
        "cortrix/mcp:v1.0.0-rc.2"
      ]
    }
  }
}
```

### Cline (VS Code extension)

`cline_mcp_settings.json` (in your VS Code user directory):

```json
{
  "mcpServers": {
    "cortrix": {
      "command": "cortrix-mcp",
      "env": {
        "CORTRIX_URL": "http://127.0.0.1:8420",
        "CORTRIX_API_KEY": "your-cortrix-api-key"
      },
      "disabled": false
    }
  }
}
```

### Cursor

`~/.cursor/mcp.json`:

```json
{
  "mcpServers": {
    "cortrix": {
      "command": "cortrix-mcp",
      "env": {
        "CORTRIX_URL": "http://127.0.0.1:8420",
        "CORTRIX_API_KEY": "your-cortrix-api-key"
      }
    }
  }
}
```

## Tell your agent how to use Cortrix

The server's instructions tell the agent to search with `cortrix_query` before it
reads files, but the agent still doesn't know which of your files are indexed, or
in which namespace. Add a short section like this to your project's agent
instructions (`CLAUDE.md` for Claude Code, `AGENTS.md` for agents that read it)
and fill in the placeholders:

```markdown
## Cortrix

The documents in <which files, for example "docs/ and design/"> are indexed in
Cortrix, namespace `<your-namespace>`. Search them through the `cortrix` MCP server.

- Before you open those files to answer a question, search with `cortrix_query`
  and pass `namespaces: ["<your-namespace>"]`. Start with the question itself, or
  the names and terms you need.
- Open a file only for what the hits leave open, and go to the files the hits point to.
- Cite from each result: its `doc_id` and `source_path`, and the fields this project sets at upload in its `metadata`.
```

Point `CORTRIX_NAMESPACE` at that same namespace when one namespace holds what the
agent needs. With `*`, a query that names no namespace searches every namespace: it
is slower, and a namespace that does not answer in time is left out of the results
and listed in `namespaces_failed`.

### When to turn off the agent's own file tools

An agent that also has its own tools for reading and searching files, such as Claude
Code's Read, Grep and Glob, may search Cortrix and then keep opening files on its own.
Each extra turn sends the whole conversation again, so a long answer can cost several
times more. For a session that only answers questions from the indexed documents,
start Claude Code without those tools:

```bash
claude --disallowedTools "Read Grep Glob"
```

Keep them on in a session that also edits code: Claude Code reads a file before it
edits it.

## Read-only mode

Set `CORTRIX_MCP_READ_ONLY=true` for a session that only answers questions from the
indexed documents, such as an agent that reads a project's design notes. The server then
registers only the 16 tools that search, list or report status (`cortrix_query`,
`cortrix_cross_ns_query`, `cortrix_query_explain`, `cortrix_list_documents`,
`cortrix_find_documents`, `cortrix_list_namespaces`, `cortrix_document_status`,
`cortrix_health`, `cortrix_memory_search`, `cortrix_memory_search_filter`,
`cortrix_memory_list`, `cortrix_memory_get_audit`, `cortrix_list_interactions`,
`cortrix_list_watchers`, `cortrix_list_operations`, `cortrix_task_status`). The others, which upload documents or
change namespaces, watchers, interactions, tasks, memory or database imports, are not
advertised to the client at all, so the agent cannot call them by mistake and the
server instructions say so. Leave it unset for a session that is meant to upload or to
manage memory. Every tool also carries MCP tool annotations (read-only, destructive or
additive), so clients can decide which calls need confirmation.

```json
{
  "mcpServers": {
    "cortrix": {
      "command": "cortrix-mcp",
      "env": { "CORTRIX_NAMESPACE": "docs", "CORTRIX_MCP_READ_ONLY": "true" }
    }
  }
}
```

## Tools

### Core (12)

`cortrix_health` · `cortrix_query` · `cortrix_upload` · `cortrix_list_documents` ·
`cortrix_list_namespaces` · `cortrix_create_namespace` · `cortrix_memory_search` ·
`cortrix_log_interaction` · `cortrix_list_interactions` · `cortrix_document_status` ·
`cortrix_add_watcher` · `cortrix_list_watchers`

`cortrix_add_watcher.data_dir` is an absolute directory path on the Cortrix
**server**, not on the machine running the MCP client or `cortrix-mcp`.
For a server in Docker, use the path inside the container (for example,
`/data/documents` for a directory mounted there). The server validates the
path; if it does not exist there, its not-found error is returned to the caller.

### Lookup (1)

`cortrix_find_documents`: find indexed documents by path, many at once (exact `filename`
first, then the last segment), with each one's `metadata`, `content_hash` and its kind.
A basename match lists at most 20 documents per path (`truncated` is true when more
exist, `match_count` gives the real number). A path in `not_found` may still be in the
store when the scan was incomplete (`scan_complete` false) or the document has no
recorded source name.

### Extended (4)

`cortrix_cross_ns_query` · `cortrix_async_upload` · `cortrix_memory_search_filter` ·
`cortrix_memory_extract_trigger`

### New (4)

`cortrix_memory_extract` · `cortrix_task_status` · `cortrix_cancel_task` ·
`cortrix_query_explain`

### Memory & operations (9)

`cortrix_memory_get_audit` · `cortrix_memory_revoke_fact` · `cortrix_memory_opt_out` ·
`cortrix_batch_submit` · `cortrix_list_operations` · `cortrix_memory_list` ·
`cortrix_memory_create` · `cortrix_memory_edit` · `cortrix_memory_invalidate`

### Admin (2 — require `role=admin`)

`cortrix_admin_db_credential_register` · `cortrix_admin_db_import_run`

> `cortrix_admin_db_credential_register` takes the database connection string, password included, as a tool argument.
> The password therefore passes through the model and stays in the agent's conversation. To keep it out, register the
> connection yourself with `POST /api/v1/admin/db-connections` (by default the server accepts this only from the
> server host), then give the agent only the returned `ref_id` to pass as `connection_ref` to
> `cortrix_admin_db_import_run`.

## Response schema

Every tool returns a structured two-layer envelope:

```json
{
  "data": { "...": "business data" },
  "meta": {
    "retryable": false,
    "category": "success",
    "retry_after_ms": null,
    "structured_data": { "trace_id": "...", "session_id": "...", "coverage_ratio": 1.0 }
  }
}
```

Tool, backend, auth, timeout, and validation failures return a model-visible
`CallToolResult` with `isError=true`. Both its text content and
`structuredContent` retain `code`, `retryable`, `category`, `retry_after_ms`,
and `structured_data`. `MCPError` is reserved for JSON-RPC and protocol
failures handled by the MCP host.

When a required argument is missing or has the wrong type, `structured_data.validation_errors` lists up to 10 failing field paths and describes each problem without including rejected values. If there are more errors, `structured_data.validation_errors_omitted` gives the remaining count. With MCP SDK 2.4.0 or later, only the first invalid item of a list is reported.

The adapter defines 6 stable tool error codes:

| Code | retryable | category | retry_after_ms |
|---|:--:|---|:--:|
| `CX_ERR_MCP_BACKEND_TIMEOUT` | true | transient | 1000 |
| `CX_ERR_MCP_BACKEND_UNAVAILABLE` | true | transient | 5000 |
| `CX_ERR_MCP_SCHEMA_VALIDATION_FAIL` | false | permanent | — |
| `CX_ERR_MCP_TOOL_NOT_FOUND` | false | permanent | — |
| `CX_ERR_MCP_AUTH_MISSING` | false | auth | — |
| `CX_ERR_MCP_ADMIN_REQUIRED` | false | auth | — |

`structured_data` includes `tool_name` for backend timeouts, unavailable backends, schema validation failures, and unknown tools. A timeout also includes `elapsed_ms`, the time in milliseconds spent on the backend request that timed out. An unavailable backend error includes `endpoint`, the configured backend base URL with user credentials, query string, and fragment removed. `original_url`, the URL of the failed request in both errors, leaves out the same parts of the configured URL.

Schema validation failures include `validation_errors`, which lists the fields and their problems. Validation errors detected before the tool runs and tool-not-found errors also include the older `tool` key with the same value as `tool_name`.

A call with an argument the tool does not define returns `CX_ERR_MCP_SCHEMA_VALIDATION_FAIL` before sending a backend request. `structured_data.validation_errors` names each unknown argument and suggests the closest accepted name when there is a match. `structured_data.accepted_arguments` lists the arguments the tool accepts.

Business errors from cortrix-server (`CX_ERR_NS_*`, `CX_ERR_MEM03_*`, …) pass through
unchanged.

## Compatibility Notes

- Python dependency: `mcp>=2.3.0,<3.0.0`.
- Modern protocol: `2026-07-28` via `server/discover`.
- Legacy protocol: `2025-11-25` via the initialize handshake.
- Transport: local stdio. Cortrix does not currently expose a remote or
  loopback Streamable HTTP MCP endpoint.
- Memory extraction is `In development`.
- Auth, tenant/member/ACL/quota, RBAC, and tenant isolation behavior must be
  checked against [Compatibility](../docs/compatibility.md) before making a
  production or security claim.
- Tool count and tool names describe this package surface. They do not prove that
  every backend route is verified in every runtime.

## Development

```bash
python3 -m venv .venv && source .venv/bin/activate
pip install -e '.[test]'
pytest --cov=cortrix_mcp
```

## License

Apache-2.0. Historical `v1.0.0-rc.1` release artifacts remain under `AGPL-3.0-only`.
