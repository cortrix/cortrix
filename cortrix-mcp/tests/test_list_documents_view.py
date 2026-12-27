"""cortrix_list_documents: the `view` argument ("full" and "summary")."""

import asyncio
import json

from conftest import call_tool_result, mcp

FULL_DOC = {
    "document_id": "d1",
    "namespace": "docs",
    "filename": "a.md",
    "title": "Alpha",
    "source_type": "http_upload",
    "source_ref": "",
    "status": "ready",
    "content_hash": "abc",
    "metadata": {"k": "v"},
    "created_at": "2026-01-01T00:00:00Z",
    "warnings": [],
    "one_liner": "About alpha",
    "summary_text": "Alpha is the first letter.",
    "keywords": ["alpha", "letter"],
}


def _payload(result):
    assert not result.is_error, result
    return json.loads(result.content[0].text)


def test_full_view_is_the_default_and_returns_the_server_body_unchanged(mock_request):
    body = {"documents": [dict(FULL_DOC)], "total": 1}
    mock_request.set(json_body=body)

    result = call_tool_result("cortrix_list_documents", namespace="docs", limit=5, offset=2)

    assert mock_request.last_call.kwargs["params"] == {"namespace": "docs", "limit": 5, "offset": 2}
    assert _payload(result)["data"] == body


def test_full_view_given_explicitly_sends_no_summary_parameter(mock_request):
    mock_request.set(json_body={"documents": [], "total": 0})

    call_tool_result("cortrix_list_documents", namespace="docs", view="full")

    assert "include_summary" not in mock_request.last_call.kwargs["params"]


def test_summary_view_asks_for_summaries_and_returns_exactly_the_summary_fields(mock_request):
    mock_request.set(json_body={"documents": [dict(FULL_DOC)], "total": 7})

    result = call_tool_result("cortrix_list_documents", namespace="docs", view="summary")

    assert mock_request.last_call.kwargs["params"] == {
        "namespace": "docs", "limit": 50, "offset": 0, "include_summary": "true",
    }
    payload = _payload(result)
    assert payload["data"]["total"] == 7
    assert "meta" in payload
    assert payload["data"]["documents"] == [{
        "document_id": "d1",
        "filename": "a.md",
        "title": "Alpha",
        "status": "ready",
        "one_liner": "About alpha",
        "summary_text": "Alpha is the first letter.",
        "keywords": ["alpha", "letter"],
    }]


def test_summary_view_fills_missing_summary_keys_for_an_older_server(mock_request):
    older = {"document_id": "d2", "filename": "b.md", "status": "ready", "namespace": "docs"}
    mock_request.set(json_body={"documents": [older], "total": 1})

    result = call_tool_result("cortrix_list_documents", namespace="docs", view="summary")

    assert _payload(result)["data"]["documents"] == [{
        "document_id": "d2",
        "filename": "b.md",
        "title": None,
        "status": "ready",
        "one_liner": None,
        "summary_text": None,
        "keywords": [],
    }]


def test_summary_view_turns_null_keywords_into_an_empty_list(mock_request):
    doc = dict(FULL_DOC, one_liner=None, summary_text=None, keywords=None)
    mock_request.set(json_body={"documents": [doc], "total": 1})

    result = call_tool_result("cortrix_list_documents", namespace="docs", view="summary")

    row, = _payload(result)["data"]["documents"]
    assert row["keywords"] == [] and row["one_liner"] is None and row["summary_text"] is None


def test_invalid_view_is_a_schema_validation_error_naming_the_field(mock_request):
    result = call_tool_result("cortrix_list_documents", namespace="docs", view="brief")

    mock_request.client.request.assert_not_called()
    assert result.is_error
    payload = result.structured_content
    assert payload["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    error, = payload["structured_data"]["validation_errors"]
    assert error["field"] == "view"
    assert payload["structured_data"]["tool"] == "cortrix_list_documents"


def test_description_names_what_the_summary_view_leaves_out():
    tool = next(t for t in asyncio.run(mcp.list_tools()) if t.name == "cortrix_list_documents")
    for word in ("summary", "metadata", "content_hash", "smaller `limit`"):
        assert word in tool.description
    assert tool.input_schema["properties"]["view"]["default"] == "full"
