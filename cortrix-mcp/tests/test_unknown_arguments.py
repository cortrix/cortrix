from conftest import call_tool_result


def test_list_documents_rejects_plural_namespace(mock_request, monkeypatch):
    monkeypatch.setattr("cortrix_mcp.tools.core.CORTRIX_NAMESPACE", "*")
    mock_request.set(json_body={"documents": []})

    result = call_tool_result("cortrix_list_documents", namespaces=["docs"])

    mock_request.client.request.assert_not_called()
    assert result.is_error
    payload = result.structured_content
    assert payload["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    assert payload["structured_data"] == {
        "tool": "cortrix_list_documents",
        "tool_name": "cortrix_list_documents",
        "validation_errors": [
            {"field": "namespaces", "problem": "unknown argument", "did_you_mean": "namespace"},
        ],
        "accepted_arguments": ["namespace", "limit", "offset", "view"],
    }
    assert result.content[0].text.splitlines()[0] == (
        "Tool input schema validation failed: unknown argument `namespaces` "
        "(did you mean `namespace`?). cortrix_list_documents accepts: namespace, limit, offset, view"
    )


def test_query_suggests_plural_namespaces(mock_request):
    result = call_tool_result("cortrix_query", query="example", namespace="docs")

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    assert result.structured_content["structured_data"]["validation_errors"] == [
        {"field": "namespace", "problem": "unknown argument", "did_you_mean": "namespaces"},
    ]
    mock_request.client.request.assert_not_called()


def test_find_documents_lists_required_arguments_without_a_suggestion(mock_request):
    result = call_tool_result("cortrix_find_documents", query="example")

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    details = result.structured_content["structured_data"]
    assert details["validation_errors"] == [{"field": "query", "problem": "unknown argument"}]
    assert details["accepted_arguments"] == ["paths", "namespace"]
    assert "cortrix_find_documents accepts: paths (required), namespace" in result.content[0].text
    mock_request.client.request.assert_not_called()


def test_upload_rejects_unknown_argument_without_exposing_its_value(mock_request):
    rejected_value = "distinctive-rejected-value-7ac01d"
    result = call_tool_result("cortrix_upload", content="document", unexpected=rejected_value)

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    assert result.structured_content["structured_data"]["validation_errors"][0]["field"] == "unexpected"
    assert rejected_value not in result.model_dump_json()
    mock_request.client.request.assert_not_called()


def test_health_accepts_no_arguments(mock_request):
    result = call_tool_result("cortrix_health", unexpected=True)

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
    assert result.structured_content["structured_data"]["accepted_arguments"] == []
    assert "cortrix_health accepts no arguments" in result.content[0].text
    mock_request.client.request.assert_not_called()


def test_unknown_arguments_are_reported_in_call_order(mock_request):
    result = call_tool_result("cortrix_list_documents", offest=5, namespaces=["docs"])

    assert result.is_error
    details = result.structured_content["structured_data"]
    assert [error["field"] for error in details["validation_errors"]] == ["offest", "namespaces"]
    mock_request.client.request.assert_not_called()


def test_list_documents_forwards_valid_arguments(mock_request):
    mock_request.set(json_body={"documents": []})

    result = call_tool_result("cortrix_list_documents", namespace="docs", limit=5, offset=2)

    assert not result.is_error
    mock_request.client.request.assert_called_once()
    assert mock_request.last_call.kwargs["params"] == {"namespace": "docs", "limit": 5, "offset": 2}


def test_unknown_tool_with_arguments_keeps_tool_not_found_error(mock_request):
    result = call_tool_result("cortrix_unknown_tool", namespace="docs")

    assert result.is_error
    assert result.structured_content["code"] == "CX_ERR_MCP_TOOL_NOT_FOUND"
    assert result.structured_content["structured_data"] == {
        "tool": "cortrix_unknown_tool",
        "tool_name": "cortrix_unknown_tool",
    }
    mock_request.client.request.assert_not_called()
