"""Every tool carries MCP annotations that match its read-only / destructive / additive class."""

from __future__ import annotations

import inspect

import anyio
from cortrix_mcp import server
from cortrix_mcp.mcp_server import (
    ADDITIVE_TOOLS,
    DESTRUCTIVE_TOOLS,
    READ_ONLY_TOOLS,
    CortrixMCPServer,
)
from cortrix_mcp.tools import register_all


def _tools(mcp):
    return anyio.run(mcp.list_tools)


def test_every_tool_has_annotations():
    tools = _tools(server.mcp)
    assert len(tools) == 32
    assert all(tool.annotations is not None for tool in tools)


def test_annotation_sets_match_the_classification():
    tools = _tools(server.mcp)
    read_only = {t.name for t in tools if t.annotations.read_only_hint is True}
    destructive = {t.name for t in tools if t.annotations.destructive_hint is True}
    additive = {
        t.name
        for t in tools
        if t.annotations.read_only_hint is False and t.annotations.destructive_hint is False
    }
    assert read_only == set(READ_ONLY_TOOLS)
    assert destructive == set(DESTRUCTIVE_TOOLS)
    assert additive == set(ADDITIVE_TOOLS)
    for tool in tools:
        assert tool.annotations.idempotent_hint is None
        assert tool.annotations.open_world_hint is None
        assert tool.annotations.title is None


def test_classification_sets_are_disjoint_and_cover_every_tool():
    assert not READ_ONLY_TOOLS & DESTRUCTIVE_TOOLS
    assert not READ_ONLY_TOOLS & ADDITIVE_TOOLS
    assert not DESTRUCTIVE_TOOLS & ADDITIVE_TOOLS
    registered = {t.name for t in _tools(server.mcp)}
    assert registered == READ_ONLY_TOOLS | DESTRUCTIVE_TOOLS | ADDITIVE_TOOLS


def test_explicit_annotations_are_kept():
    from mcp.types import ToolAnnotations

    mcp = CortrixMCPServer("cortrix-test", version="0", instructions="")
    explicit = ToolAnnotations(read_only_hint=True)

    @mcp.tool(annotations=explicit)
    def cortrix_upload() -> dict:
        return {}

    assert _tools(mcp)[0].annotations == explicit


def test_read_only_mode_registers_only_read_only_annotated_tools():
    mcp = CortrixMCPServer("cortrix-test", version="0", instructions="", read_only=True)
    register_all(mcp)
    tools = _tools(mcp)
    assert {t.name for t in tools} == set(READ_ONLY_TOOLS)
    assert all(t.annotations.read_only_hint is True for t in tools)


def test_tool_descriptions_are_cleaned_docstrings():
    for tool in _tools(server.mcp):
        assert tool.description, tool.name
        assert tool.description == inspect.cleandoc(tool.description), tool.name
