import asyncio
import time

import httpx
import pytest
from conftest import call_tool_result, make_response
from cortrix_mcp import transport
from cortrix_mcp.errors import tool_error
from cortrix_mcp.mcp_server import CortrixMCPServer


def test_timeout_reports_measured_elapsed_time(mock_request):
    def slow_request(*args, **kwargs):
        time.sleep(0.02)
        raise httpx.TimeoutException("slow")

    mock_request.set_side_effect(slow_request)
    result = call_tool_result("cortrix_health")

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_BACKEND_TIMEOUT"
    data = result.structured_content["structured_data"]
    assert type(data["elapsed_ms"]) is int
    assert data["elapsed_ms"] >= 15
    assert data["tool_name"] == "cortrix_health"
    assert data["original_url"] == mock_request.last_call.args[1]
    assert data["timeout_seconds"] == mock_request.last_call.kwargs["timeout"]
    assert data["detail"] == "slow"
    assert data["trace_id"] == mock_request.last_call.kwargs["headers"]["X-Trace-Id"]
    assert data["session_id"] == mock_request.last_call.kwargs["headers"]["X-Session-Id"]


def test_unavailable_reports_configured_endpoint_and_each_tool_name(mock_request, monkeypatch):
    endpoint = "http://127.0.0.1:8420"
    monkeypatch.setattr(transport, "CORTRIX_URL", endpoint)
    mock_request.set_side_effect(httpx.ConnectError("refused"))

    for name, arguments in [("cortrix_health", {}), ("cortrix_query", {"query": "x"})]:
        result = call_tool_result(name, **arguments)

        assert result.is_error
        assert result.structured_content["code"] == "CX_ERR_MCP_BACKEND_UNAVAILABLE"
        assert result.structured_content["structured_data"] == {
            "tool_name": name,
            "endpoint": endpoint,
            "original_url": mock_request.last_call.args[1],
            "detail": "refused",
            "trace_id": mock_request.last_call.kwargs["headers"]["X-Trace-Id"],
            "session_id": mock_request.last_call.kwargs["headers"]["X-Session-Id"],
        }


@pytest.mark.parametrize("host", ["example.test", "[2001:db8::1]"])
@pytest.mark.parametrize("error", [httpx.ConnectError("refused"), httpx.TimeoutException("slow")])
def test_errors_report_urls_without_user_info_query_and_fragment(
    mock_request, monkeypatch, host, error,
):
    base_url = f"https://user:password@{host}:9443/backend?token=secret#fragment"
    monkeypatch.setattr(transport, "CORTRIX_URL", base_url)
    mock_request.set_side_effect(error)

    result = call_tool_result("cortrix_health")

    assert result.is_error
    data = result.structured_content["structured_data"]
    endpoint = f"https://{host}:9443/backend"
    if isinstance(error, httpx.ConnectError):
        assert data["endpoint"] == endpoint
    sent_url = mock_request.last_call.args[1]
    assert sent_url.startswith(base_url)
    assert data["original_url"] == endpoint + sent_url[len(base_url):]
    assert "password" not in str(result.structured_content)
    assert "secret" not in str(result.structured_content)


@pytest.mark.parametrize("paths", [[], ["file.md"] * 101], ids=["empty", "too-many"])
def test_find_documents_reports_invalid_path_count(mock_request, paths):
    result = call_tool_result("cortrix_find_documents", paths=paths)

    mock_request.client.request.assert_not_called()
    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    assert result.structured_content["structured_data"] == {
        "tool_name": "cortrix_find_documents",
        "field": "paths",
        "detail": "1 to 100 paths",
        "given": len(paths),
        "validation_errors": [{"field": "paths", "problem": "must contain 1 to 100 paths"}],
    }


@pytest.mark.parametrize("code", ["CX_ERR_NS_UNAUTHORIZED", "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"])
def test_backend_4xx_keeps_its_own_structured_data(mock_request, code):
    response = make_response(
        status_code=403,
        json_body={"error": {"code": code, "structured_data": {"namespace": "docs"}}},
    )
    response.raise_for_status.side_effect = httpx.HTTPStatusError(
        "forbidden", request=httpx.Request("POST", "http://example.test"), response=response,
    )
    mock_request.client.request.return_value = response

    result = call_tool_result("cortrix_query", query="x")

    assert result.is_error
    assert result.structured_content["code"] == code
    assert result.structured_content["structured_data"] == {
        "namespace": "docs",
        "trace_id": mock_request.last_call.kwargs["headers"]["X-Trace-Id"],
        "session_id": mock_request.last_call.kwargs["headers"]["X-Session-Id"],
    }


def test_admin_required_keeps_its_hint(mock_request, monkeypatch):
    monkeypatch.setattr(transport, "CORTRIX_MCP_ADMIN", False)
    result = call_tool_result(
        "cortrix_admin_db_import_run", connection_ref="test", namespace="test", table="items",
    )

    mock_request.client.request.assert_not_called()
    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_ADMIN_REQUIRED"
    assert result.structured_content["structured_data"] == {
        "hint": "set CORTRIX_MCP_ADMIN=true or use a role=admin Bearer token",
    }


@pytest.mark.parametrize("existing_name", [{}, {"tool_name": "original_tool"}])
def test_async_wrapper_sets_tool_name_only_when_missing(existing_name):
    server = CortrixMCPServer("test")

    @server.tool(name="test_tool")
    async def fail() -> dict:
        raise tool_error("CX_ERR_MCP_BACKEND_TIMEOUT", structured_data=existing_name.copy())

    result = asyncio.run(server.call_tool("test_tool", {}))

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_BACKEND_TIMEOUT"
    assert result.structured_content["structured_data"]["tool_name"] == existing_name.get(
        "tool_name", "test_tool",
    )
