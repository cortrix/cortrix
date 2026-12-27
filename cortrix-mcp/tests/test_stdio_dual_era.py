"""End-to-end SDK v2 dual-era tests over real stdio subprocesses."""

from __future__ import annotations

import hashlib
import json
import sys
from pathlib import Path

import anyio
import mcp.types as types
import pytest
from mcp import Client, MCPError, StdioServerParameters
from mcp.client.stdio import stdio_client
from cortrix_mcp import __version__
from cortrix_mcp.mcp_server import ADDITIVE_TOOLS, DESTRUCTIVE_TOOLS, READ_ONLY_TOOLS

PACKAGE_ROOT = Path(__file__).resolve().parents[1]
HARNESS = Path(__file__).with_name("stdio_test_server.py")
# list_interactions permits an omitted user_id and describes the server's scope;
# list_documents takes a `view` argument. Schema titles are excluded; see _without_titles.
BASELINE_MANIFEST_SHA256 = "8f1f8fc0c2f1f3ec2193372549fcb29be48a66312b4f8847cc49c2d7b770f401"


def _parameters(*, harness: bool = False, scenario: str = "success") -> StdioServerParameters:
    args = [str(HARNESS)] if harness else ["-m", "cortrix_mcp.server"]
    return StdioServerParameters(
        command=sys.executable,
        args=args,
        cwd=PACKAGE_ROOT,
        env={
            "CORTRIX_MCP_ADMIN": "false",
            "CORTRIX_MCP_TEST_SCENARIO": scenario,
            "CORTRIX_API_KEY": "stdio-secret-value",
        },
    )


# Schema keywords whose values are maps from names to subschemas.
_SUBSCHEMA_MAPS = frozenset({"properties", "patternProperties", "$defs", "definitions"})
# Schema keywords whose values are data, not subschemas.
_DATA_KEYWORDS = frozenset({"default", "const", "enum", "examples"})


def _without_titles(schema):
    """Drop the `title` keyword from a JSON Schema, at every level.

    SDK releases differ on whether generated input schemas carry titles:
    mcp 2.3.0 adds one per argument and per model, mcp 2.4.0 adds none.
    Titles are labels only, so the baseline leaves them out. A property
    that is itself named `title` is kept.
    """
    if isinstance(schema, list):
        return [_without_titles(item) for item in schema]
    if not isinstance(schema, dict):
        return schema
    cleaned = {}
    for key, value in schema.items():
        if key == "title":
            continue
        if key in _DATA_KEYWORDS:
            cleaned[key] = value
        elif key in _SUBSCHEMA_MAPS and isinstance(value, dict):
            cleaned[key] = {name: _without_titles(sub) for name, sub in value.items()}
        else:
            cleaned[key] = _without_titles(value)
    return cleaned


def test_without_titles_keeps_properties_and_data_named_title():
    schema = {
        "title": "exampleArguments",
        "type": "object",
        "properties": {
            "title": {"title": "Title", "type": "string", "default": {"title": "kept"}},
            "mode": {"title": "Mode", "enum": [{"title": "a"}], "anyOf": [{"title": "A"}]},
        },
        "$defs": {"Item": {"title": "Item", "type": "object"}},
    }
    assert _without_titles(schema) == {
        "type": "object",
        "properties": {
            "title": {"type": "string", "default": {"title": "kept"}},
            "mode": {"enum": [{"title": "a"}], "anyOf": [{}]},
        },
        "$defs": {"Item": {"type": "object"}},
    }


def _manifest_hash(tools: list[types.Tool]) -> str:
    manifest = [
        {
            "name": tool.name,
            "description": tool.description,
            "inputSchema": _without_titles(tool.input_schema),
        }
        for tool in sorted(tools, key=lambda item: item.name)
    ]
    canonical = json.dumps(
        manifest,
        sort_keys=True,
        separators=(",", ":"),
        ensure_ascii=False,
    ).encode()
    return hashlib.sha256(canonical).hexdigest()


@pytest.mark.parametrize(
    ("mode", "expected_protocol"),
    [("auto", "2026-07-28"), ("legacy", "2025-11-25")],
)
def test_real_stdio_dual_era_surface_and_admin_denial(mode, expected_protocol):
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode=mode) as client:
            listed = await client.list_tools()
            denied = await client.call_tool(
                "cortrix_admin_db_import_run",
                {"connection_ref": "test", "namespace": "test", "table": "items"},
            )
            assert client.protocol_version == expected_protocol
            assert client.server_info is not None
            assert client.server_info.name == "cortrix"
            assert client.server_info.version == __version__
            assert len(listed.tools) == 32
            assert _manifest_hash(listed.tools) == BASELINE_MANIFEST_SHA256
            interactions = next(t for t in listed.tools if t.name == "cortrix_list_interactions")
            assert interactions.input_schema["required"] == ["namespace"]
            assert interactions.input_schema["properties"]["user_id"]["default"] is None
            assert denied.is_error is True
            assert denied.structured_content["code"] == "CX_ERR_MCP_ADMIN_REQUIRED"
            assert denied.structured_content["category"] == "auth"

    anyio.run(exercise)


@pytest.mark.parametrize("mode", ["auto", "legacy"])
def test_real_stdio_tool_annotations(mode):
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode=mode) as client:
            tools = (await client.list_tools()).tools
            assert len(tools) == 32
            assert all(tool.annotations is not None for tool in tools)
            by_name = {tool.name: tool.annotations for tool in tools}
            assert {n for n, a in by_name.items() if a.read_only_hint is True} == set(READ_ONLY_TOOLS)
            assert {n for n, a in by_name.items() if a.destructive_hint is True} == set(DESTRUCTIVE_TOOLS)
            assert {
                n for n, a in by_name.items() if a.read_only_hint is False and a.destructive_hint is False
            } == set(ADDITIVE_TOOLS)

    anyio.run(exercise)


@pytest.mark.parametrize("mode", ["auto", "legacy"])
def test_real_stdio_advertises_no_list_changed_notifications(mode):
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode=mode) as client:
            capabilities = client.server_capabilities
            assert capabilities.tools is not None
            assert capabilities.tools.list_changed is False
            for capability in (capabilities.prompts, capabilities.resources):
                assert capability is None or capability.list_changed is False
            if capabilities.resources is not None:
                assert capabilities.resources.subscribe is False

    anyio.run(exercise)


@pytest.mark.parametrize("mode", ["auto", "legacy"])
def test_real_stdio_representative_success_and_identity(mode):
    async def exercise() -> None:
        async with Client(stdio_client(_parameters(harness=True)), mode=mode) as client:
            first_health = await client.call_tool("cortrix_health", {})
            second_health = await client.call_tool("cortrix_health", {})
            query = await client.call_tool("cortrix_query", {"query": "stdio"})
            memory = await client.call_tool("cortrix_memory_search", {"query": "remember"})
            task = await client.call_tool("cortrix_task_status", {"task_id": "task-1"})

            assert not any(
                result.is_error
                for result in (first_health, second_health, query, memory, task)
            )
            first = json.loads(first_health.content[0].text)
            second = json.loads(second_health.content[0].text)
            first_identity = first["data"]["observed_identity"]
            second_identity = second["data"]["observed_identity"]
            first_structured = first["meta"]["structured_data"]
            second_structured = second["meta"]["structured_data"]

            assert first_identity["X-Session-Id"] == second_identity["X-Session-Id"]
            assert first_identity["X-Trace-Id"] != second_identity["X-Trace-Id"]
            assert first_identity["X-Agent-Id"] == second_identity["X-Agent-Id"] == "cortrix-mcp"
            assert first_structured["session_id"] == first_identity["X-Session-Id"]
            assert first_structured["trace_id"] == first_identity["X-Trace-Id"]
            assert second_structured["trace_id"] == second_identity["X-Trace-Id"]
            assert first["data"]["authorization_present"] is True

            rendered = json.dumps(
                [
                    result.model_dump(by_alias=True, exclude_none=True)
                    for result in (first_health, second_health, query, memory, task)
                ]
            )
            assert "stdio-secret-value" not in rendered

    anyio.run(exercise)


@pytest.mark.parametrize(
    ("scenario", "code", "category", "retryable"),
    [
        ("timeout", "CX_ERR_MCP_BACKEND_TIMEOUT", "transient", True),
        ("connect", "CX_ERR_MCP_BACKEND_UNAVAILABLE", "transient", True),
        ("4xx", "CX_ERR_NS_UNAUTHORIZED", "auth", False),
        ("5xx", "CX_ERR_BACKEND_BUSY", "transient", True),
    ],
)
def test_real_stdio_model_visible_backend_errors(scenario, code, category, retryable):
    async def exercise() -> None:
        async with Client(
            stdio_client(_parameters(harness=True, scenario=scenario)),
            mode="auto",
        ) as client:
            result = await client.call_tool("cortrix_health", {})
            assert result.is_error is True
            assert result.structured_content["code"] == code
            assert result.structured_content["category"] == category
            assert result.structured_content["retryable"] is retryable
            if scenario in ("timeout", "connect"):
                assert result.structured_content["structured_data"]["tool_name"] == "cortrix_health"
            assert code in result.content[0].text
            assert "stdio-secret-value" not in json.dumps(
                result.model_dump(by_alias=True, exclude_none=True)
            )

    anyio.run(exercise)


def test_real_stdio_schema_error_is_model_visible():
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode="auto") as client:
            result = await client.call_tool("cortrix_query", {})
            assert result.is_error is True
            assert result.structured_content == {
                "code": "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL",
                "retryable": False,
                "category": "permanent",
                "retry_after_ms": None,
                "structured_data": {
                    "tool": "cortrix_query",
                    "tool_name": "cortrix_query",
                    "validation_errors": [
                        {"field": "query", "problem": "missing required argument", "expected": "string"},
                    ],
                },
            }

    anyio.run(exercise)


def test_real_stdio_unknown_argument_is_model_visible():
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode="auto") as client:
            result = await client.call_tool("cortrix_list_documents", {"namespaces": ["docs"]})
            assert result.is_error is True
            assert result.structured_content["code"] == "CX_ERR_MCP_SCHEMA_VALIDATION_FAIL"
            errors = result.structured_content["structured_data"]["validation_errors"]
            assert errors[0]["field"] == "namespaces"

    anyio.run(exercise)


def test_real_stdio_unknown_tool_is_model_visible():
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode="auto") as client:
            result = await client.call_tool("cortrix_unknown_tool", {})
            assert result.is_error is True
            assert result.structured_content == {
                "code": "CX_ERR_MCP_TOOL_NOT_FOUND",
                "retryable": False,
                "category": "permanent",
                "retry_after_ms": None,
                "structured_data": {
                    "tool": "cortrix_unknown_tool",
                    "tool_name": "cortrix_unknown_tool",
                },
            }

    anyio.run(exercise)


def test_real_stdio_unknown_protocol_method_is_host_visible():
    async def exercise() -> None:
        async with Client(stdio_client(_parameters()), mode="auto") as client:
            with pytest.raises(MCPError) as error:
                await client.session.send_request(
                    types.Request(
                        method="cortrix/unknown-protocol-method",
                        params={},
                    ),
                    types.EmptyResult,
                )
            assert error.value.code == types.METHOD_NOT_FOUND

    anyio.run(exercise)
