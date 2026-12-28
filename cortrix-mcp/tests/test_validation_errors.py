import asyncio

import pytest
from conftest import call_tool_result
from cortrix_mcp.mcp_server import _validation_failure
from cortrix_mcp.server import mcp
from pydantic import ValidationError, create_model


def _validation_data(result, mock_request):
    mock_request.client.request.assert_not_called()
    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    return result.structured_content["structured_data"]


def test_missing_required_argument(mock_request):
    result = call_tool_result("cortrix_find_documents", namespace="docs")

    assert _validation_data(result, mock_request) == {
        "tool": "cortrix_find_documents",
        "tool_name": "cortrix_find_documents",
        "validation_errors": [
            {"field": "paths", "problem": "missing required argument", "expected": "array of string"},
        ],
    }
    assert result.content[0].text.splitlines()[0] == (
        "Tool input schema validation failed: missing required argument `paths` (array of string)"
    )


def test_missing_required_arguments_are_reported_in_order(mock_request):
    result = call_tool_result("cortrix_log_interaction")

    fields = ["session_id", "query_text", "response_text"]
    assert _validation_data(result, mock_request)["validation_errors"] == [
        {"field": field, "problem": "missing required argument", "expected": "string"}
        for field in fields
    ]
    details = "; ".join(f"missing required argument `{field}` (string)" for field in fields)
    assert result.content[0].text.splitlines()[0] == f"Tool input schema validation failed: {details}"


def test_wrong_argument_type_names_the_field_and_problem(mock_request):
    result = call_tool_result("cortrix_list_documents", limit="many")

    error, = _validation_data(result, mock_request)["validation_errors"]
    assert error["field"] == "limit"
    assert error["problem"]
    assert "expected" not in error
    assert result.content[0].text.splitlines()[0] == (
        f"Tool input schema validation failed: `limit`: {error['problem']}"
    )


def test_wrong_list_item_type_names_the_index(mock_request):
    result = call_tool_result("cortrix_find_documents", paths=["a.md", 5])

    error, = _validation_data(result, mock_request)["validation_errors"]
    assert error["field"] == "paths[1]"
    assert f"`paths[1]`: {error['problem']}" in result.content[0].text.splitlines()[0]


def test_rejected_value_is_omitted_from_the_result(mock_request):
    rejected = "distinctive-rejected-value"
    result = call_tool_result("cortrix_admin_db_credential_register", dsn={"k": rejected})

    error, = _validation_data(result, mock_request)["validation_errors"]
    assert error["field"] == "dsn"
    assert rejected not in result.model_dump_json()


def test_validation_errors_are_limited_to_ten():
    # MCP SDK 2.4.0 and later stop at the first bad item of a list, so one bad list no longer
    # yields many errors. Thirteen bad fields do, on every supported version.
    model = create_model("Arguments", **{f"f{i}": (int, ...) for i in range(13)})
    with pytest.raises(ValidationError) as caught:
        model.model_validate({f"f{i}": "x" for i in range(13)})

    failure = asyncio.run(_validation_failure(mcp, "cortrix_find_documents", caught.value))

    data = failure.data["structured_data"]
    errors = data["validation_errors"]
    assert [error["field"] for error in errors] == [f"f{i}" for i in range(10)]
    assert data["validation_errors_omitted"] == 3
    details = "; ".join(f"`{error['field']}`: {error['problem']}" for error in errors)
    assert failure.message == f"Tool input schema validation failed: {details}; and 3 more"


def test_valid_arguments_reach_backend(mock_request):
    mock_request.set(json_body={"documents": [], "total": 0})
    result = call_tool_result("cortrix_find_documents", namespace="docs", paths=["a.md"])

    assert not result.is_error
    mock_request.client.request.assert_called_once()
    assert mock_request.last_call.kwargs["params"]["namespace"] == "docs"
