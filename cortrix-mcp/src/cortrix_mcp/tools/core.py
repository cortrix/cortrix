"""MVP 12 tools — migrated from mcp-server/cortrix_mcp_server.py and adapted to the
GEN-Agent two-layer 4-field schema, calling the frozen P04 endpoints.

Endpoint reconciliation vs the MVP single-file server (verified against the live backend
route table in src/server, not just api/paths/*.yaml):
  * health           -> GET  /system/health/live    (deploy/health_routes.cpp; the backend
                        exposes /system/health/{live,ready} + a bare /health, but no bare
                        /system/health — the prior "/system/health" call 404'd)
  * query            -> POST /query  body {query, namespaces:[...], top_k, rerank}
                        (MVP used single `namespace` + search_config — P04 uses a namespaces array)
  * upload           -> POST /documents body {namespace, content, filename} async -> task_id
                        (JSON content-upload entry. The multipart POST /namespaces/{ns}/documents
                        is a *second, equally live* entry — file uploads — not stale; both routes
                        are served, double-track by design.)
  * list_documents   -> GET  /documents?namespace&limit&offset[&include_summary]
  * list_namespaces  -> GET  /namespaces
  * create_namespace -> POST /namespaces
  * memory_search    -> POST /memory/search
  * document_status  -> GET  /documents/{id}?namespace=...
                        (P04 getDocument; live storage is namespace-scoped)
  * add_watcher      -> POST /watch  body {path, target_namespaces:[...]}
                        (MVP used /connector/watchers {data_dir, namespace_name} — stale)
  * list_watchers    -> GET  /watch
  * log_interaction  -> POST /memory/sessions/{session_id}/interactions
                        (session_id in the path; MVP-era POST /interactions did not exist)
  * list_interactions-> GET  /interactions          (live; renamed from MVP cortrix_list_sessions
                        per feature section 4.5.quater 5-layer alignment; namespace -> namespace_id)
"""

from __future__ import annotations

from typing import Literal, Optional

from .. import lookup
from ..errors import tool_error
from ..results import compact_query_data
from ..transport import CORTRIX_NAMESPACE, request

# Parent expansion defaults, measured by replaying recorded agent queries: one
# section for the top hit carried most of what more sections added, at a fraction
# of the size, and 16 KiB keeps a raised parent_expand_top_k within one response.
PARENT_EXPAND_TOP_K = 1
PARENT_MAX_BYTES = 16384


_SUMMARY_VIEW_FIELDS = ("document_id", "filename", "title", "status")


def _summary_view(doc: dict) -> dict:
    """One document as the "summary" view shows it. A server that does not return the
    summary keys yet (an older one) gives null / an empty list for them."""
    row = {name: doc.get(name) for name in _SUMMARY_VIEW_FIELDS}
    row["one_liner"] = doc.get("one_liner")
    row["summary_text"] = doc.get("summary_text")
    row["keywords"] = doc.get("keywords") or []
    return row


def register(mcp) -> None:
    @mcp.tool()
    def cortrix_health() -> dict:
        """Check that the Cortrix backend is running and reachable (GET /system/health/live)."""
        return request("GET", "/system/health/live", timeout=5.0)

    @mcp.tool()
    def cortrix_query(
        query: str,
        top_k: int = 5,
        namespaces: Optional[list[str]] = None,
        rerank: bool = True,
        include_parent: bool = True,
        parent_expand_top_k: int = PARENT_EXPAND_TOP_K,
        parent_max_bytes: int = PARENT_MAX_BYTES,
        compact: bool = True,
        granularity: Optional[str] = None,
    ) -> dict:
        """Search the indexed documents and return the best matches, grouped by document.

        Search before you read: start with the question, or the names, terms and IDs
        you need. Each result is one document: `doc_id`, `source_path` (the name it was
        indexed under, which cortrix_list_documents returns as `filename`), `metadata`
        with the fields set at upload, a score, and `evidence`. The best hit comes with
        the section around it (`kind: "parent"`); the others with the matching chunk.
        Cite from each result: its `doc_id` and `source_path`, and the fields set at
        upload in its `metadata`. Read the original only for what the evidence leaves
        open, without looking the document up again for citation fields.

        Args:
            query: what to look for, as a question or as key terms.
            top_k: number of hits to return (default 5).
            namespaces: target namespaces; single / multiple / ["*"] for all (hard cap 100).
                Defaults to the configured CORTRIX_NAMESPACE when omitted.
            rerank: enable reranking of fused results (default True).
            include_parent: send the section around the top hits (default True).
            parent_expand_top_k: how many of the top hits get their section (default 1);
                raise it when one section is not enough.
            parent_max_bytes: cap on the section text in one response (default 16384).
            compact: group by document and drop the server's ranking fields (default
                True); False returns the /query result unchanged.
            granularity: auto (default), chunk, doc or both. Use chunk when you need
                several passages from the same document, for example every clause of
                one kind; doc returns one entry per document (its summary, title or
                source path), never passage text.

        Partial failures return data + structured_data.namespaces_failed (degraded path).
        """
        ns = namespaces if namespaces else [CORTRIX_NAMESPACE]
        body = {"query": query, "namespaces": ns, "top_k": top_k, "rerank": rerank}
        if include_parent:
            body.update(include_parent=True, parent_expand_top_k=parent_expand_top_k,
                        parent_max_bytes=parent_max_bytes)
        if granularity is not None:
            body["granularity"] = granularity
        out = request("POST", "/query", json_body=body)
        if compact:
            out["data"] = compact_query_data(out["data"])
        return out

    @mcp.tool()
    def cortrix_upload(
        content: str,
        namespace: str = "",
        filename: str = "",
        metadata: Optional[dict] = None,
        content_encoding: str = "",
    ) -> dict:
        """Upload a document for indexing (async; POST /documents -> task_id).

        Args:
            content: document text, or a binary file's bytes in base64 together
                with content_encoding="base64" (use async_upload for large files).
            namespace: target namespace (uses default if empty).
            filename: optional original filename; its extension picks the parser.
            metadata: optional custom metadata.
            content_encoding: "base64" when content is base64-encoded bytes (the
                server decodes it before parsing); leave empty for text.

        Returns a DocumentTask with task_id; poll cortrix_task_status for progress.
        """
        ns = namespace or CORTRIX_NAMESPACE
        body: dict = {"namespace": ns, "content": content}
        if filename:
            body["filename"] = filename
        if metadata:
            body["metadata"] = metadata
        if content_encoding:
            body["content_encoding"] = content_encoding
        return request("POST", "/documents", json_body=body, timeout=120.0)

    @mcp.tool()
    def cortrix_list_documents(
        namespace: str = "",
        limit: int = 50,
        offset: int = 0,
        view: Literal["full", "summary"] = "full",
    ) -> dict:
        """List indexed documents in a namespace, one page at a time (GET /documents).

        Use it to see what a namespace holds; use cortrix_query to find content in it.
        Every document has a `title` (null when it has none).

        Args:
            namespace: target namespace. Defaults to the configured CORTRIX_NAMESPACE.
            limit: documents per page.
            offset: documents to skip.
            view: "full" (default) returns what the server returns for each document.
                "summary" also asks for the summary made at ingest and returns each
                document with only document_id, filename, title, status, one_liner,
                summary_text and keywords (null / empty when the document has no
                summary); it leaves out namespace, source_type, source_ref,
                content_hash, metadata, created_at and warnings. Summaries make the
                page larger, so use a smaller `limit` with "summary".
        """
        ns = namespace or CORTRIX_NAMESPACE
        params: dict = {"namespace": ns, "limit": limit, "offset": offset}
        if view == "summary":
            params["include_summary"] = "true"
        out = request("GET", "/documents", params=params, timeout=10.0)
        if view == "summary":
            data = out.get("data")
            if isinstance(data, dict) and isinstance(data.get("documents"), list):
                data["documents"] = [_summary_view(doc) for doc in data["documents"]]
        return out

    @mcp.tool()
    def cortrix_find_documents(paths: list[str], namespace: str = "") -> dict:
        """Find indexed documents by path, many at once (read-only; GET /documents only).

        Pass the names the documents were indexed under: the `source_path` of a
        cortrix_query hit, which is the same value cortrix_list_documents returns as
        `filename`. Each path is matched first exactly, then by its last segment
        (`match: "basename"`); a path with neither match is in `not_found`. Every
        result carries `match_count`, the real number of matching documents. An exact
        match lists all of its documents; a basename match lists at most 20 documents
        per path, and `truncated` is true when more exist, so retry with a more
        specific path. Nothing is normalized, so case, a leading `./` and the separator
        must be as indexed. Each document comes with its fields from the list
        endpoint, its `metadata` as stored, and `content_hash_kind`: "sha256" is the
        full digest of an uploaded file's bytes; "sha256_prefix128" is `sha256:` plus
        the first 128 bits of the digest of submitted text, not the original file's
        digest; "unknown" is anything else. The call scans the whole namespace, at
        most 10,000 documents. A path in `not_found` is not necessarily missing from
        the store: the scan may be incomplete (`scan_complete` false; call again or
        narrow the namespace), or that document has no recorded source name (empty
        `filename`), so it cannot be found by path.

        Args:
            paths: 1 to 100 paths as indexed; duplicates are looked up once.
            namespace: target namespace. Defaults to the configured CORTRIX_NAMESPACE.
        """
        if not paths or len(paths) > lookup.MAX_PATHS:
            detail = f"1 to {lookup.MAX_PATHS} paths"
            raise tool_error(
                "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL",
                structured_data={
                    "field": "paths",
                    "detail": detail,
                    "given": len(paths),
                    "validation_errors": [{"field": "paths", "problem": f"must contain {detail}"}],
                },
            )
        ns = namespace or CORTRIX_NAMESPACE
        documents: list[dict] = []
        seen: set[str] = set()
        offset, total, pages, complete, out = 0, None, 0, False, None
        while pages < lookup.MAX_PAGES:
            out = request("GET", "/documents", params={"namespace": ns, "limit": lookup.PAGE_SIZE, "offset": offset},
                          timeout=10.0)
            page_data = out.get("data") or {}
            page = page_data.get("documents") or []
            raw_total = page_data.get("total")
            total = None if raw_total is None else int(raw_total)
            pages += 1
            for doc in page:
                key = doc.get("document_id")
                if key in seen:
                    continue
                seen.add(key)
                documents.append(doc)
            offset += lookup.PAGE_SIZE
            if total is None:
                if len(page) < lookup.PAGE_SIZE:
                    complete = True
                    break
            elif offset >= total:
                complete = True
                break
            elif not page:
                break  # the list ended before ``total``: the store changed during the scan
        out["data"] = lookup.find_documents_data(ns, paths, documents, total, len(documents), complete)
        return out

    @mcp.tool()
    def cortrix_list_namespaces(limit: int = 50, offset: int = 0) -> dict:
        """List authorized namespaces (GET /namespaces)."""
        return request(
            "GET", "/namespaces", params={"limit": limit, "offset": offset}, timeout=10.0
        )

    @mcp.tool()
    def cortrix_create_namespace(name: str) -> dict:
        """Create a new namespace for data isolation (POST /namespaces)."""
        return request("POST", "/namespaces", json_body={"name": name}, timeout=10.0)

    @mcp.tool()
    def cortrix_memory_search(
        query: str,
        namespace: str = "",
        top_k: int = 5,
    ) -> dict:
        """Semantic search over conversation memory (POST /memory/search).

        user_id ownership is enforced server-side.
        """
        ns = namespace or CORTRIX_NAMESPACE
        body = {"namespace": ns, "query": query, "top_k": top_k}
        return request("POST", "/memory/search", json_body=body, timeout=10.0)

    @mcp.tool()
    def cortrix_log_interaction(
        session_id: str,
        query_text: str,
        response_text: str,
        namespace: str = "",
    ) -> dict:
        """Save a conversation turn (user query + assistant response) to memory.

        Backed by POST /memory/sessions/{session_id}/interactions (memory_routes.cpp): the
        session id is carried in the URL path; the body holds namespace + query_text +
        response_text (all required server-side). Append is gated by session ownership.
        """
        ns = namespace or CORTRIX_NAMESPACE
        body = {
            "namespace": ns,
            "query_text": query_text,
            "response_text": response_text,
        }
        path = f"/memory/sessions/{session_id}/interactions"
        try:
            return request("POST", path, json_body=body, timeout=10.0)
        except Exception as exc:  # noqa: BLE001 - retry only for the live session precondition.
            if "Session not found" not in str(exc) and "CX_ERR_MEM04_SESSION_NOT_FOUND" not in str(exc):
                raise
            request(
                "POST",
                "/memory/sessions",
                json_body={"session_id": session_id, "namespace": ns},
                timeout=10.0,
            )
            return request("POST", path, json_body=body, timeout=10.0)

    @mcp.tool()
    def cortrix_list_interactions(
        namespace: str,
        user_id: Optional[str] = None,  # noqa: UP045
        filter: Optional[dict] = None,
        limit: int = 50,
        offset: int = 0,
    ) -> dict:
        """List interactions (GET /interactions).

        Backed by the live GET /interactions route (observability_routes.cpp); per-NS
        storage, so the namespace selects the store (sent as namespace_id).
        A non-admin only sees their own interactions. An admin who omits user_id
        sees the interactions of all users in the namespace; on a server without
        authentication the caller is an admin named ``default``, so omitting
        user_id lists everyone. To see only your own, pass your user_id
        (``default`` without authentication).

        ``filter`` is a convenience sub-object whose whitelisted keys (session_id /
        namespace_id / from_ts / to_ts / sort_order) are flattened onto the HTTP query
        string, since the backend reads them as flat params (from_ts -> from_timestamp,
        to_ts -> to_timestamp). Out-of-whitelist keys are dropped here rather than sent.
        """
        params: dict = {
            "namespace_id": namespace,
            "limit": limit,
            "offset": offset,
        }
        if user_id is not None:
            params["user_id"] = user_id
        if filter:
            key_map = {
                "session_id": "session_id",
                "namespace_id": "namespace_id",
                "from_ts": "from_timestamp",
                "to_ts": "to_timestamp",
                "sort_order": "sort_order",
            }
            for k, backend_key in key_map.items():
                if filter.get(k) is not None:
                    params[backend_key] = filter[k]
        return request("GET", "/interactions", params=params, data_key="interactions", timeout=10.0)

    @mcp.tool()
    def cortrix_document_status(doc_id: str, namespace: str = "") -> dict:
        """Get a document's processing status / details (GET /documents/{id}?namespace=...).

        Args:
            doc_id: document id returned from upload.
            namespace: target namespace (uses default if empty).
        """
        ns = namespace or CORTRIX_NAMESPACE
        return request("GET", f"/documents/{doc_id}", params={"namespace": ns}, timeout=10.0)

    @mcp.tool()
    def cortrix_add_watcher(
        data_dir: str,
        namespace: str = "",
        recursive: bool = True,
    ) -> dict:
        """Add a directory watcher to auto-index files (POST /watch).

        Args:
            data_dir: absolute path of the directory to watch.
            namespace: target namespace (uses default if empty).
            recursive: watch subdirectories (default True).

        New/modified files fan out to all namespaces subscribed to the directory.
        """
        ns = namespace or CORTRIX_NAMESPACE
        # Watch paths belong to the backend filesystem, which may be remote or in Docker.
        body = {"path": data_dir, "target_namespaces": [ns], "recursive": recursive}
        return request("POST", "/watch", json_body=body, timeout=10.0)

    @mcp.tool()
    def cortrix_list_watchers() -> dict:
        """List all configured directory watchers (GET /watch)."""
        return request("GET", "/watch", data_key="watchers", timeout=10.0)
