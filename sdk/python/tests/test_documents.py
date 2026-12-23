"""Documents resource tests (/documents domain; real-arch wire, async upload)."""

from __future__ import annotations

import io
import json

import httpx
import pytest
import respx

# Imported as a module, not `from cortrix import TimeoutError`: the bare name would
# shadow the builtin here and make the assertion ambiguous to a reader.
import cortrix
from cortrix import Cortrix, CortrixError, InvalidRequestError
from cortrix.types import Document, DocumentList, DocumentTask


@respx.mock
def test_upload_filepath_sends_content_json(api_base: str, client: Cortrix, tmp_path) -> None:
    p = tmp_path / "report.txt"
    p.write_text("hello world", encoding="utf-8")
    route = respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "task_1", "status": "queued"})
    )
    task = client.documents.upload("contracts", str(p), metadata={"src": "legal"})
    assert isinstance(task, DocumentTask) and task.task_id == "task_1"
    body = json.loads(route.calls.last.request.content)
    assert body["namespace"] == "contracts"
    assert body["content"] == "hello world"
    assert body["filename"] == "report.txt"
    assert body["metadata"] == {"src": "legal"}


@respx.mock
def test_upload_binaryio_requires_filename(client: Cortrix) -> None:
    with pytest.raises(InvalidRequestError):
        client.documents.upload("ns", io.BytesIO(b"data"))  # no filename


@respx.mock
def test_upload_binaryio_with_filename(api_base: str, client: Cortrix) -> None:
    route = respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t2", "status": "queued"})
    )
    client.documents.upload("ns", io.BytesIO(b"abc"), filename="a.txt")
    body = json.loads(route.calls.last.request.content)
    assert body["filename"] == "a.txt" and body["content"] == "abc"


@respx.mock
def test_upload_binary_content_base64(api_base: str, client: Cortrix) -> None:
    route = respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t3", "status": "queued"})
    )
    client.documents.upload("ns", io.BytesIO(b"\xff\xfe\x00"), filename="b.bin")
    body = json.loads(route.calls.last.request.content)
    # non-utf8 -> base64, marked so the server decodes it back to the bytes
    import base64

    assert base64.b64decode(body["content"]) == b"\xff\xfe\x00"
    assert body["content_encoding"] == "base64"


@respx.mock
def test_upload_text_content_has_no_encoding_field(api_base: str, client: Cortrix) -> None:
    route = respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t4", "status": "queued"})
    )
    client.documents.upload("ns", io.BytesIO("plain text".encode("utf-8")), filename="c.txt")
    body = json.loads(route.calls.last.request.content)
    assert body["content"] == "plain text"
    assert "content_encoding" not in body


@respx.mock
def test_upload_pdf_path_is_marked_base64(api_base: str, client: Cortrix, tmp_path) -> None:
    pdf = tmp_path / "one-page.pdf"
    pdf.write_bytes(b"%PDF-1.4\n%\xe2\xe3\xcf\xd3\n")
    route = respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t5", "status": "queued"})
    )
    client.documents.upload("ns", pdf)
    body = json.loads(route.calls.last.request.content)
    import base64

    assert body["filename"] == "one-page.pdf"
    assert body["content_encoding"] == "base64"
    assert base64.b64decode(body["content"]) == pdf.read_bytes()


@respx.mock
def test_list_pagination_params(api_base: str, client: Cortrix) -> None:
    route = respx.get(api_base + "/documents").mock(
        return_value=httpx.Response(
            200, json={"documents": [{"document_id": "d1", "status": "ready"}], "total": 1}
        )
    )
    out = client.documents.list("ns", limit=10, offset=20)
    assert isinstance(out, DocumentList) and len(out) == 1
    assert out.documents[0].document_id == "d1"
    req = route.calls.last.request
    assert req.url.params["namespace"] == "ns"
    assert req.url.params["limit"] == "10"
    assert req.url.params["offset"] == "20"


@respx.mock
def test_list_sends_include_summary_only_when_true(api_base: str, client: Cortrix) -> None:
    route = respx.get(api_base + "/documents").mock(
        return_value=httpx.Response(200, json={"documents": [], "total": 0})
    )
    client.documents.list("ns")
    assert "include_summary" not in route.calls.last.request.url.params
    client.documents.list("ns", include_summary=False)
    assert "include_summary" not in route.calls.last.request.url.params
    client.documents.list("ns", include_summary=True)
    assert route.calls.last.request.url.params["include_summary"] == "true"


@respx.mock
def test_list_parses_title_and_summary_fields(api_base: str, client: Cortrix) -> None:
    respx.get(api_base + "/documents").mock(
        return_value=httpx.Response(
            200,
            json={
                "documents": [
                    {
                        "document_id": "d1",
                        "status": "ready",
                        "title": "Quarterly Report",
                        "one_liner": "Q1 results",
                        "summary_text": "Revenue grew.",
                        "keywords": ["revenue", "q1"],
                    },
                    {"document_id": "d2", "status": "ready", "title": None},
                ],
                "total": 2,
            },
        )
    )
    out = client.documents.list("ns", include_summary=True)
    first, second = out.documents
    assert (first.title, first.one_liner, first.summary_text) == (
        "Quarterly Report", "Q1 results", "Revenue grew.",
    )
    assert first.keywords == ["revenue", "q1"]
    assert second.title is None and second.one_liner is None and second.keywords is None


@respx.mock
async def test_async_list_sends_include_summary_only_when_true() -> None:
    from cortrix import AsyncCortrix

    base = "http://cortrix.test"
    route = respx.get(base + "/api/v1/documents").mock(
        return_value=httpx.Response(200, json={"documents": [], "total": 0})
    )
    c = AsyncCortrix(base_url=base, api_key="k", max_retries=0)
    await c.documents.list("ns")
    assert "include_summary" not in route.calls.last.request.url.params
    await c.documents.list("ns", include_summary=True)
    assert route.calls.last.request.url.params["include_summary"] == "true"
    await c.close()


@respx.mock
def test_get_document(api_base: str, client: Cortrix) -> None:
    route = respx.get(api_base + "/documents/doc_9").mock(
        return_value=httpx.Response(
            200,
            json={"document_id": "doc_9", "status": "ready", "filename": "x.pdf",
                  "progress": {"stage": "ready", "chunks_total": 4, "chunks_done": 4}},
        )
    )
    doc = client.documents.get("ns1", "doc_9")
    assert isinstance(doc, Document) and doc.document_id == "doc_9"
    # The server rejects GET /documents/{id} without ?namespace= (400).
    assert route.calls.last.request.url.params["namespace"] == "ns1"
    assert doc.progress is not None and doc.progress.stage == "ready"


@respx.mock
def test_task_progress(api_base: str, client: Cortrix) -> None:
    respx.get(api_base + "/documents/tasks/task_5/progress").mock(
        return_value=httpx.Response(200, json={"task_id": "task_5", "status": "processing"})
    )
    t = client.documents.task_progress("task_5")
    assert t.status == "processing"
    assert t.document_id is None


@respx.mock
def test_task_progress_maps_doc_id_to_document_id(api_base: str, client: Cortrix) -> None:
    # The progress body names the document id `doc_id`; the SDK exposes it as
    # DocumentTask.document_id, so a finished upload yields its document id.
    respx.get(api_base + "/documents/tasks/task_6/progress").mock(
        return_value=httpx.Response(
            200, json={"task_id": "task_6", "status": "completed", "doc_id": "doc_42"}
        )
    )
    t = client.documents.task_progress("task_6")
    assert t.status == "completed" and t.document_id == "doc_42"


@pytest.mark.parametrize(
    "coverage",
    [{"total": 8, "ok": 0, "pending_retry": 8, "failed_permanent": 0}, None],
)
@respx.mock
def test_task_progress_carries_enrichment_coverage(api_base: str, client: Cortrix, coverage) -> None:
    respx.get(api_base + "/documents/tasks/task_6/progress").mock(
        return_value=httpx.Response(
            200,
            json={"task_id": "task_6", "status": "completed", "doc_id": "doc_42",
                  "enrichment_coverage": coverage},
        )
    )
    assert client.documents.task_progress("task_6").enrichment_coverage == coverage


@respx.mock
def test_task_progress_exposes_the_failure_reason(api_base: str, client: Cortrix) -> None:
    # A failed task carries error_code / error_msg / structured_data; the SDK keeps
    # them so callers can see why (here: both parsers timed out).
    detail = {"errors": [{"parser": "docling", "code": "CX_ERR_PARSE_TIMEOUT"}]}
    respx.get(api_base + "/documents/tasks/task_7/progress").mock(
        return_value=httpx.Response(
            200,
            json={
                "task_id": "task_7",
                "status": "failed",
                "error_code": "CX_ERR_PARSE_FAILED",
                "error_msg": "All parsers failed (primary + OCR fallback): docling: timeout",
                "structured_data": {"parser_detail": detail},
            },
        )
    )
    t = client.documents.task_progress("task_7")
    assert t.status == "failed"
    assert t.error_code == "CX_ERR_PARSE_FAILED"
    assert "docling: timeout" in t.error_msg
    assert t.structured_data["parser_detail"] == detail


@respx.mock
def test_status_sends_namespace(api_base: str, client: Cortrix) -> None:
    route = respx.get(api_base + "/documents/doc_9").mock(
        return_value=httpx.Response(200, json={"document_id": "doc_9", "status": "ready"})
    )
    assert client.documents.status("ns1", "doc_9").status == "ready"
    assert route.calls.last.request.url.params["namespace"] == "ns1"


@respx.mock
def test_cancel_task(api_base: str, client: Cortrix) -> None:
    respx.delete(api_base + "/documents/tasks/task_5").mock(
        return_value=httpx.Response(200, json={"task_id": "task_5", "status": "cancelled"})
    )
    t = client.documents.cancel_task("task_5")
    assert t.status == "cancelled"


@respx.mock
def test_delete_returns_none(api_base: str, client: Cortrix) -> None:
    route = respx.delete(api_base + "/documents/doc_9").mock(return_value=httpx.Response(204))
    assert client.documents.delete("ns1", "doc_9") is None
    assert route.calls.last.request.method == "DELETE"
    assert route.calls.last.request.url.params["namespace"] == "ns1"


@respx.mock
def test_upload_and_wait_polls_to_terminal(api_base: str, client: Cortrix, tmp_path) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    prog = respx.get(api_base + "/documents/tasks/t1/progress")
    prog.side_effect = [
        httpx.Response(200, json={"task_id": "t1", "status": "processing"}),
        httpx.Response(200, json={"task_id": "t1", "status": "completed"}),
    ]
    task = client.documents.upload_and_wait("ns", str(p), poll_interval=0.0)
    assert task.status == "completed"
    assert prog.call_count == 2


@respx.mock
def test_upload_and_wait_stops_on_completed(api_base: str, client: Cortrix, tmp_path) -> None:
    # "completed" is the status a running server reports for a finished task.
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    prog = respx.get(api_base + "/documents/tasks/t1/progress")
    prog.side_effect = [
        httpx.Response(200, json={"task_id": "t1", "status": "processing"}),
        httpx.Response(200, json={"task_id": "t1", "status": "completed"}),
    ]
    task = client.documents.upload_and_wait("ns", str(p), poll_interval=0.0)
    assert task.status == "completed"
    assert prog.call_count == 2


@respx.mock
def test_upload_and_wait_timeout_raises(api_base: str, client: Cortrix, tmp_path) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    respx.get(api_base + "/documents/tasks/t1/progress").mock(
        return_value=httpx.Response(200, json={"task_id": "t1", "status": "processing"})
    )
    with pytest.raises(CortrixError) as ei:
        client.documents.upload_and_wait("ns", str(p), poll_interval=0.0, timeout=0.0)
    assert ei.value.category == "timeout"


# Every terminal state ends the wait, and the success one is `completed`.
#
# This replaces a guard that parametrized ["completed", "ready"] and claimed that
# pinning both meant "a change on one side cannot quietly reintroduce the hang".
# It could not: `ready` was never a task status, so the pair pinned a real value
# against a fictional one, and the guard stayed green through the very change it
# was written to catch. Pinning the real set is what actually guards it.
@respx.mock
@pytest.mark.parametrize("terminal", ["completed", "failed", "cancelled"])
def test_upload_and_wait_stops_on_every_terminal_state(
    api_base: str, client: Cortrix, tmp_path, terminal: str
) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    prog = respx.get(api_base + "/documents/tasks/t1/progress")
    prog.side_effect = [
        httpx.Response(200, json={"task_id": "t1", "status": "processing"}),
        httpx.Response(200, json={"task_id": "t1", "status": terminal}),
    ]
    task = client.documents.upload_and_wait("ns", str(p), poll_interval=0.0)
    assert task.status == terminal
    assert prog.call_count == 2


# The terminal set pinned directly, in both directions.
#
# A behavioural test cannot catch a value being added back: no server sends `ready`,
# so re-adding it to the set breaks nothing a mock can show. Only asserting the set
# itself catches that -- which is the same hole that let the previous guard here stay
# green while the declaration it was guarding changed underneath it.
def test_terminal_task_states_is_exactly_the_servers_terminal_set() -> None:
    from cortrix.resources.documents import _TERMINAL_TASK_STATES

    assert _TERMINAL_TASK_STATES == {"completed", "failed", "cancelled"}
    assert "ready" not in _TERMINAL_TASK_STATES, "`ready` is Document.status, not a task state"
    assert "cancelling" not in _TERMINAL_TASK_STATES, "`cancelling` is transient, not terminal"
    assert "queued" not in _TERMINAL_TASK_STATES and "processing" not in _TERMINAL_TASK_STATES


# `cancelling` must NOT end the wait. It is the window between a cancel request and
# the worker stopping at its next checkpoint, so a helper that treated it as terminal
# would hand back a task that is still running and still writing. Nothing pinned this
# before; the status was simply absent from the declaration it was being checked
# against, so the correct behaviour held by accident rather than by assertion.
@respx.mock
def test_upload_and_wait_keeps_waiting_through_cancelling(
    api_base: str, client: Cortrix, tmp_path
) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    prog = respx.get(api_base + "/documents/tasks/t1/progress")
    prog.side_effect = [
        httpx.Response(200, json={"task_id": "t1", "status": "processing"}),
        httpx.Response(200, json={"task_id": "t1", "status": "cancelling"}),
        httpx.Response(200, json={"task_id": "t1", "status": "cancelled"}),
    ]
    task = client.documents.upload_and_wait("ns", str(p), poll_interval=0.0)
    assert task.status == "cancelled", "the wait must resolve past cancelling"
    assert prog.call_count == 3, "cancelling must not short-circuit the poll"


# The unhappy terminal states end the wait too, and are RETURNED rather than raised:
# a document that failed to process is an outcome the caller inspects, not an error
# in the call. Previously only the success and timeout paths were covered, so a
# regression that left "failed" out of the terminal set would have hung until the
# timeout with no test noticing.
@respx.mock
@pytest.mark.parametrize("terminal", ["failed", "cancelled"])
def test_upload_and_wait_returns_on_unhappy_terminal_states(
    api_base: str, client: Cortrix, tmp_path, terminal: str
) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    prog = respx.get(api_base + "/documents/tasks/t1/progress")
    prog.side_effect = [
        httpx.Response(200, json={"task_id": "t1", "status": "processing"}),
        httpx.Response(200, json={"task_id": "t1", "status": terminal}),
    ]
    task = client.documents.upload_and_wait("ns", str(p), poll_interval=0.0)
    assert task.status == terminal
    assert prog.call_count == 2


# The docstring promises TimeoutError. A caller who follows it and writes
# `except cortrix.TimeoutError` must actually catch the timeout -- and because that
# class subclasses CortrixError, a caller who catches the base class still does too.
@respx.mock
def test_upload_and_wait_timeout_raises_the_documented_type(
    api_base: str, client: Cortrix, tmp_path
) -> None:
    p = tmp_path / "a.txt"
    p.write_text("hi", encoding="utf-8")
    respx.post(api_base + "/documents").mock(
        return_value=httpx.Response(202, json={"task_id": "t1", "status": "queued"})
    )
    respx.get(api_base + "/documents/tasks/t1/progress").mock(
        return_value=httpx.Response(200, json={"task_id": "t1", "status": "processing"})
    )
    with pytest.raises(cortrix.TimeoutError) as ei:
        client.documents.upload_and_wait("ns", str(p), poll_interval=0.0, timeout=0.0)
    assert isinstance(ei.value, CortrixError), "must stay catchable as the base class"
    assert ei.value.category == "timeout"
    assert ei.value.retryable is True


# --- batch_submit (TD-F42-BULK) ---


@respx.mock
def test_batch_submit_posts_partial_success_schema(api_base: str, client: Cortrix) -> None:
    resp_body = {
        "results": [
            {"doc_id": "doc_001", "task_id": "task_1", "status": "submitted"},
        ],
        "meta": {
            "succeeded": ["doc_001"],
            "failed": [
                {
                    "doc_id": "doc_002",
                    "error_code": "CX_ERR_NS_QUOTA_EXCEEDED",
                    "category": "quota",
                    "retryable": False,
                    "retry_after_ms": None,
                    "structured_data": {"ns_quota_used": 1000, "ns_quota_limit": 1000},
                },
            ],
            "coverage_ratio": 0.5,
            "total_submitted": 2,
        },
    }
    route = respx.post(api_base + "/documents/batch").mock(
        return_value=httpx.Response(200, json=resp_body)
    )
    out = client.documents.batch_submit(
        "contracts",
        [
            {"doc_id": "doc_001", "content": "a", "metadata": {"src": "web"}},
            {"doc_id": "doc_002", "content": "b"},
        ],
    )
    # Raw partial-success envelope returned verbatim (no model coercion).
    assert out["meta"]["coverage_ratio"] == 0.5
    assert out["meta"]["failed"][0]["error_code"] == "CX_ERR_NS_QUOTA_EXCEEDED"
    body = json.loads(route.calls.last.request.content)
    assert body["namespace"] == "contracts"
    assert len(body["documents"]) == 2
    assert body["documents"][0]["doc_id"] == "doc_001"
    # Defaults: async=True, on_duplicate=skip.
    assert body["options"] == {"async": True, "on_duplicate": "skip"}


@respx.mock
def test_batch_submit_options_passthrough(api_base: str, client: Cortrix) -> None:
    route = respx.post(api_base + "/documents/batch").mock(
        return_value=httpx.Response(200, json={"results": [], "meta": {}})
    )
    client.documents.batch_submit(
        "ns", [{"doc_id": "d1", "content": "x"}], on_duplicate="overwrite"
    )
    body = json.loads(route.calls.last.request.content)
    assert body["options"]["on_duplicate"] == "overwrite"
    assert body["options"]["async"] is True


def test_batch_submit_rejects_bad_on_duplicate(client: Cortrix) -> None:
    with pytest.raises(InvalidRequestError):
        client.documents.batch_submit(
            "ns", [{"doc_id": "d1", "content": "x"}], on_duplicate="merge"
        )


@respx.mock
def test_batch_submit_batch_level_error_raises(api_base: str, client: Cortrix) -> None:
    respx.post(api_base + "/documents/batch").mock(
        return_value=httpx.Response(
            422,
            json={
                "error": {
                    "code": "CX_ERR_BATCH_SIZE_EXCEEDED",
                    "message": "documents exceeds 100",
                    "category": "permanent",
                    "retryable": False,
                }
            },
        )
    )
    with pytest.raises(CortrixError) as ei:
        client.documents.batch_submit("ns", [{"doc_id": "d1", "content": "x"}])
    assert ei.value.error_code == "CX_ERR_BATCH_SIZE_EXCEEDED"
